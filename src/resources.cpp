#include "resources.h"

#include "akonadiutil.h"
#include "qtcall.h"

#include <Akonadi/AgentInstanceCreateJob>
#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/ServerManager>

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusReply>
#include <QLoggingCategory>
#include <QTimer>

#include <algorithm>
#include <memory>

Q_LOGGING_CATEGORY(lcResources, "e39pim.resources")

namespace e39pim {

namespace {

// A new agent process registers its D-Bus service a little after the
// instance is created.
constexpr int RegistrationPollMs = 200;
constexpr int RegistrationTimeoutMs = 20000;

grpc::Status applySettings(const Akonadi::AgentInstance &instance, const QVariantMap &settings)
{
    const QString service = Akonadi::ServerManager::agentServiceName(Akonadi::ServerManager::Resource, instance.identifier());
    QDBusInterface iface(service, QStringLiteral("/Settings"), QString(), QDBusConnection::sessionBus());
    if (!iface.isValid()) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            QStringLiteral("%1 has no settings interface on D-Bus").arg(instance.identifier()).toStdString());
    }
    for (auto it = settings.cbegin(); it != settings.cend(); ++it) {
        const QString method = QStringLiteral("set") + it.key();
        const QDBusMessage reply = iface.call(method, it.value());
        if (reply.type() == QDBusMessage::ErrorMessage) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                QStringLiteral("%1.%2: %3").arg(instance.identifier(), method, reply.errorMessage()).toStdString());
        }
    }
    const QDBusMessage reply = iface.call(QStringLiteral("save"));
    if (reply.type() == QDBusMessage::ErrorMessage) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            QStringLiteral("%1.save: %2").arg(instance.identifier(), reply.errorMessage()).toStdString());
    }
    return grpc::Status::OK;
}

// Calls f once the instance's D-Bus service is there (or with an error
// after RegistrationTimeoutMs).
void whenRegistered(const Akonadi::AgentInstance &instance, std::function<void(grpc::Status)> f)
{
    const QString service = Akonadi::ServerManager::agentServiceName(Akonadi::ServerManager::Resource, instance.identifier());
    auto *timer = new QTimer(QCoreApplication::instance());
    auto waited = std::make_shared<int>(0);
    timer->setInterval(RegistrationPollMs);
    auto check = [timer, waited, service, f = std::move(f), id = instance.identifier()]() {
        if (QDBusConnection::sessionBus().interface()->isServiceRegistered(service)) {
            timer->deleteLater();
            f(grpc::Status::OK);
        } else if ((*waited += RegistrationPollMs) >= RegistrationTimeoutMs) {
            timer->deleteLater();
            f(grpc::Status(grpc::StatusCode::INTERNAL, QStringLiteral("%1 didn't start").arg(id).toStdString()));
        }
    };
    QObject::connect(timer, &QTimer::timeout, timer, check);
    timer->start();
}

// Whether AgentManager::self() knows every agent type and instance
// akonadi_control has. Right after Akonadi has started it may not yet: it
// loads them from akonadi_control asynchronously, types before instances.
// Looking for an existing resource then finds nothing and a duplicate gets
// created.
bool agentManagerReady()
{
    auto *manager = Akonadi::AgentManager::self();
    if (manager->types().isEmpty()) {
        return false;
    }
    QDBusInterface control(Akonadi::ServerManager::serviceName(Akonadi::ServerManager::Control),
                           QStringLiteral("/AgentManager"),
                           QStringLiteral("org.freedesktop.Akonadi.AgentManager"),
                           QDBusConnection::sessionBus());
    const QDBusReply<QStringList> instances = control.call(QStringLiteral("agentInstances"));
    if (!instances.isValid()) {
        return false;
    }
    const auto ids = instances.value();
    return std::all_of(ids.cbegin(), ids.cend(), [manager](const QString &id) {
        return manager->instance(id).isValid();
    });
}

// Calls f once agentManagerReady().
void whenAgentManagerReady(std::function<void(grpc::Status)> f)
{
    if (agentManagerReady()) {
        f(grpc::Status::OK);
        return;
    }
    auto *timer = new QTimer(QCoreApplication::instance());
    auto waited = std::make_shared<int>(0);
    timer->setInterval(RegistrationPollMs);
    QObject::connect(timer, &QTimer::timeout, timer, [timer, waited, f = std::move(f)] {
        if (agentManagerReady()) {
            timer->deleteLater();
            f(grpc::Status::OK);
        } else if ((*waited += RegistrationPollMs) >= RegistrationTimeoutMs) {
            timer->deleteLater();
            f(grpc::Status(grpc::StatusCode::UNAVAILABLE, "Akonadi's agent manager didn't answer"));
        }
    });
    timer->start();
}

} // namespace

// createResource() once AgentManager is ready.
void createResourceNow(const QString &type, const QString &name, const QVariantMap &settings, ResourceDone done);

void configureResource(const Akonadi::AgentInstance &instance, const QVariantMap &settings, ResourceDone done)
{
    whenRegistered(instance, [instance, settings, done = std::move(done)](grpc::Status status) mutable {
        if (status.ok()) {
            status = applySettings(instance, settings);
        }
        if (status.ok()) {
            Akonadi::AgentInstance(instance).reconfigure();
        }
        done(status, instance);
    });
}

void createResource(const QString &type, const QString &name, const QVariantMap &settings, ResourceDone done)
{
    whenAgentManagerReady([type, name, settings, done = std::move(done)](grpc::Status status) mutable {
        if (!status.ok()) {
            done(status, {});
            return;
        }
        createResourceNow(type, name, settings, std::move(done));
    });
}

void createResourceNow(const QString &type, const QString &name, const QVariantMap &settings, ResourceDone done)
{
    const Akonadi::AgentType agentType = Akonadi::AgentManager::self()->type(type);
    if (!agentType.isValid()) {
        done(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, QStringLiteral("agent type %1 isn't installed").arg(type).toStdString()), {});
        return;
    }
    auto *job = new Akonadi::AgentInstanceCreateJob(agentType, QCoreApplication::instance());
    QObject::connect(job, &KJob::result, job, [job, name, settings, done = std::move(done)]() mutable {
        if (job->error()) {
            done(jobStatus(job), {});
            return;
        }
        Akonadi::AgentInstance instance = job->instance();
        qCInfo(lcResources) << "Created" << instance.identifier() << name;
        instance.setName(name);
        configureResource(instance, settings, [done = std::move(done)](grpc::Status status, Akonadi::AgentInstance instance) {
            if (!status.ok()) {
                qCWarning(lcResources) << "Configuring" << instance.identifier() << "failed; removing it:" << status.error_message().c_str();
                Akonadi::AgentManager::self()->removeInstance(instance);
                instance = {};
            }
            done(status, instance);
        });
    });
    job->start();
}

void ensureIcalResource(const QString &name, const QString &path, ResourceDone done)
{
    const QVariantMap settings = {
        {QStringLiteral("Path"), path},
        {QStringLiteral("DisplayName"), name},
        {QStringLiteral("ReadOnly"), false},
        {QStringLiteral("MonitorFile"), true},
    };
    auto sync = [done = std::move(done)](grpc::Status status, Akonadi::AgentInstance instance) {
        if (status.ok()) {
            instance.synchronize();
        }
        done(status, instance);
    };

    whenAgentManagerReady([name, path, settings, sync = std::move(sync)](grpc::Status status) mutable {
        if (!status.ok()) {
            sync(status, {});
            return;
        }
        const auto instances = Akonadi::AgentManager::self()->instances();
        for (const auto &instance : instances) {
            if (instance.type().identifier() == QLatin1StringView("akonadi_ical_resource") && instance.name() == name) {
                qCInfo(lcResources) << "Using" << instance.identifier() << "for" << path;
                configureResource(instance, settings, std::move(sync));
                return;
            }
        }
        createResourceNow(QStringLiteral("akonadi_ical_resource"), name, settings, std::move(sync));
    });
}

} // namespace e39pim
