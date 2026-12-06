#include "googlelogin.h"

#include "resources.h"
#include "secrets.h"

#include <KGAPI/Account>
#include <KGAPI/AuthJob>
#include <KGAPI/Calendar/Calendar>
#include <KGAPI/Calendar/CalendarFetchJob>
#include <KGAPI/Tasks/TaskList>
#include <KGAPI/Tasks/TaskListFetchJob>

#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcGoogle, "e39pim.google")

namespace e39pim {

namespace {

// A login nobody finishes keeps a port open for the redirect.
constexpr int LoginTimeoutMs = 15 * 60 * 1000;

} // namespace

GoogleLogins::GoogleLogins(AuthService &auth, QObject *parent)
    : QObject(parent)
    , m_auth(auth)
{
}

GoogleLogins::~GoogleLogins()
{
    const auto ids = m_logins.keys();
    for (const QString &id : ids) {
        cancelLogin(id, QStringLiteral("The bridge is stopping"));
    }
}

bool GoogleLogins::isLoggingIn(const QString &accountId) const
{
    return m_logins.contains(accountId);
}

void GoogleLogins::startLogin(const Akonadi::AgentInstance &instance, const QString &loginHint, Started started)
{
    const QString id = instance.identifier();
    if (m_logins.contains(id)) {
        cancelLogin(id, QStringLiteral("Replaced by a new login"));
    }
    auto login = std::make_shared<Login>();
    login->instance = instance;
    login->started = std::move(started);

    auto account = KGAPI2::AccountPtr::create();
    account->setScopes(secrets::googleScopes());
    const QString clientId = qEnvironmentVariable("E39PIM_GOOGLE_CLIENT_ID", QLatin1StringView(ClientId));
    const QString clientSecret = qEnvironmentVariable("E39PIM_GOOGLE_CLIENT_SECRET", QLatin1StringView(ClientSecret));
    // Starts by itself, from the event loop: after the page is expected.
    auto *job = new KGAPI2::AuthJob(account, clientId, clientSecret, this);
    job->setUsername(loginHint);
    login->job = job;
    connect(job, &KGAPI2::Job::finished, this, [this, id](KGAPI2::Job *job) {
        authFinished(id, job);
    });

    std::weak_ptr<Login> weak = login;
    login->pageHandle = m_auth.expectPage(
        id,
        QStringLiteral("Log in to Google"),
        [this, weak](const QString &requestId) {
            auto login = weak.lock();
            if (!login) {
                m_auth.finish(requestId, false, QStringLiteral("The login was stopped"));
                return;
            }
            login->requestId = requestId;
            if (auto started = std::exchange(login->started, {})) {
                started(grpc::Status::OK, requestId);
            }
        },
        [this, id, weak] {
            if (weak.lock() && m_logins.value(id) == weak.lock()) {
                cancelLogin(id, QStringLiteral("Cancelled"));
            }
        },
        QStringLiteral("accounts.google.com"));

    login->timeout = std::make_unique<QTimer>();
    login->timeout->setSingleShot(true);
    connect(login->timeout.get(), &QTimer::timeout, this, [this, id] {
        cancelLogin(id, QStringLiteral("The login took too long"));
    });
    login->timeout->start(LoginTimeoutMs);

    m_logins.insert(id, login);
    qCInfo(lcGoogle) << "Login started for" << id;
}

void GoogleLogins::cancelLogin(const QString &accountId, const QString &message)
{
    endLogin(accountId, grpc::Status(grpc::StatusCode::CANCELLED, message.toStdString()), message);
}

void GoogleLogins::endLogin(const QString &accountId, const grpc::Status &status, const QString &message)
{
    const auto login = m_logins.take(accountId);
    if (!login) {
        return;
    }
    m_auth.forgetPage(login->pageHandle);
    if (login->job) {
        login->job->disconnect(this);
        login->job->deleteLater();
    }
    if (auto started = std::exchange(login->started, {})) {
        // The page never opened.
        started(status.ok() ? grpc::Status(grpc::StatusCode::INTERNAL, "The login page didn't open") : status, {});
    } else {
        m_auth.finish(login->requestId, status.ok(), message);
    }
    qCInfo(lcGoogle) << "Login for" << accountId << (status.ok() ? "done" : "failed:") << message;
}

void GoogleLogins::authFinished(const QString &accountId, KGAPI2::Job *job)
{
    const auto login = m_logins.value(accountId);
    if (!login || login->job != job) {
        return;
    }
    if (job->error() != KGAPI2::NoError) {
        const QString message = job->errorString().isEmpty() ? QStringLiteral("Login failed") : job->errorString();
        endLogin(accountId, grpc::Status(grpc::StatusCode::UNAUTHENTICATED, message.toStdString()), message);
        return;
    }
    const KGAPI2::AccountPtr account = static_cast<KGAPI2::AuthJob *>(job)->account();
    login->job = nullptr;
    job->deleteLater();
    completeLogin(accountId, account);
}

void GoogleLogins::completeLogin(const QString &accountId, const KGAPI2::AccountPtr &account)
{
    const auto login = m_logins.value(accountId);
    auto failed = [this, accountId](const QString &message) {
        endLogin(accountId, grpc::Status(grpc::StatusCode::UNAVAILABLE, message.toStdString()), message);
    };
    auto stillCurrent = [this, accountId, weak = std::weak_ptr<Login>(login)] {
        const auto login = weak.lock();
        return login && m_logins.value(accountId) == login;
    };

    auto *calendarJob = new KGAPI2::CalendarFetchJob(account, this);
    login->job = calendarJob;
    connect(calendarJob, &KGAPI2::Job::finished, this, [=, this](KGAPI2::Job *job) {
        job->deleteLater();
        if (!stillCurrent()) {
            return;
        }
        if (job->error() != KGAPI2::NoError) {
            failed(QStringLiteral("Couldn't list the calendars: %1").arg(job->errorString()));
            return;
        }
        QStringList calendars;
        for (const auto &object : static_cast<KGAPI2::FetchJob *>(job)->items()) {
            if (const auto cal = object.dynamicCast<KGAPI2::Calendar>()) {
                calendars << cal->uid();
            }
        }

        auto *taskListJob = new KGAPI2::TaskListFetchJob(account, this);
        m_logins.value(accountId)->job = taskListJob;
        connect(taskListJob, &KGAPI2::Job::finished, this, [=, this](KGAPI2::Job *job) {
            job->deleteLater();
            if (!stillCurrent()) {
                return;
            }
            if (job->error() != KGAPI2::NoError) {
                failed(QStringLiteral("Couldn't list the task lists: %1").arg(job->errorString()));
                return;
            }
            QStringList taskLists;
            for (const auto &object : static_cast<KGAPI2::FetchJob *>(job)->items()) {
                if (const auto list = object.dynamicCast<KGAPI2::TaskList>()) {
                    taskLists << list->uid();
                }
            }
            const auto login = m_logins.value(accountId);
            login->job = nullptr;
            qCInfo(lcGoogle) << accountId << "is" << account->accountName() << "with" << calendars.size() << "calendars," << taskLists.size() << "task lists";
            storeAccount(login->instance, account->accountName(), account->accessToken(), account->refreshToken(), calendars, taskLists,
                         [this, accountId, stillCurrent](grpc::Status status) {
                             if (stillCurrent()) {
                                 endLogin(accountId, status, QString::fromStdString(status.error_message()));
                             }
                         });
        });
    });
}

void GoogleLogins::storeAccount(const Akonadi::AgentInstance &instance,
                                const QString &email,
                                const QString &accessToken,
                                const QString &refreshToken,
                                const QStringList &calendars,
                                const QStringList &taskLists,
                                std::function<void(grpc::Status)> done)
{
    const QString previous = resourceSetting(instance, QStringLiteral("account")).toString();
    const QByteArray data = secrets::googleAccountData(accessToken, refreshToken, secrets::googleScopes());
    secrets::writeBinary(secrets::GoogleService, email, data, [=](grpc::Status status) {
        if (!status.ok()) {
            done(status);
            return;
        }
        if (!previous.isEmpty() && previous != email) {
            secrets::remove(secrets::GoogleService, previous);
        }
        const QVariantMap settings = {
            {QStringLiteral("Account"), email},
            {QStringLiteral("Calendars"), calendars},
            {QStringLiteral("TaskLists"), taskLists},
        };
        // Reconfiguring makes it read the account from the password store
        // again (GoogleResource::reloadConfig()) and sync.
        configureResource(instance, settings, [done](grpc::Status status, const Akonadi::AgentInstance &) {
            done(status);
        });
    });
}

} // namespace e39pim
