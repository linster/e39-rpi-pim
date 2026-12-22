#include "statusservice.h"

#include <Akonadi/ServerManager>
#include <KCoreAddons>
#include <akonadi_version.h>

#include <QLoggingCategory>
#include <QSettings>

Q_LOGGING_CATEGORY(lcStatus, "e39pim.status")

namespace e39pim {

namespace {

v1::AkonadiState toProto(Akonadi::ServerManager::State state)
{
    switch (state) {
    case Akonadi::ServerManager::NotRunning:
        return v1::AKONADI_STATE_NOT_RUNNING;
    case Akonadi::ServerManager::Starting:
        return v1::AKONADI_STATE_STARTING;
    case Akonadi::ServerManager::Running:
        return v1::AKONADI_STATE_RUNNING;
    case Akonadi::ServerManager::Stopping:
        return v1::AKONADI_STATE_STOPPING;
    case Akonadi::ServerManager::Broken:
        return v1::AKONADI_STATE_BROKEN;
    case Akonadi::ServerManager::Upgrading:
        return v1::AKONADI_STATE_UPGRADING;
    }
    return v1::AKONADI_STATE_UNSPECIFIED;
}

QString databaseDriver()
{
    const QString path = Akonadi::ServerManager::serverConfigFilePath(Akonadi::ServerManager::ReadOnly);
    return QSettings(path, QSettings::IniFormat).value(QStringLiteral("General/Driver")).toString();
}

} // namespace

StatusService::StatusService(bool readOnly, QObject *parent)
    : QObject(parent)
    , m_readOnly(readOnly)
{
    // Use the state the signal carries: by the time we read it again it may
    // have moved on (STARTING would never be seen).
    connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stateChanged, this, [this](Akonadi::ServerManager::State state) {
        qCInfo(lcStatus) << "Akonadi" << v1::AkonadiState_Name(toProto(state)).c_str();
        broadcast(state);
    });
}

v1::BridgeStatus StatusService::currentStatus() const
{
    return statusFor(Akonadi::ServerManager::state());
}

v1::BridgeStatus StatusService::statusFor(Akonadi::ServerManager::State state) const
{
    v1::BridgeStatus status;
    status.set_akonadi_state(toProto(state));
    if (state == Akonadi::ServerManager::Broken) {
        status.set_broken_reason(Akonadi::ServerManager::brokenReason().toStdString());
    }
    status.set_bridge_version(E39PIM_VERSION);
    const QString gear = QStringLiteral(E39PIM_KDE_GEAR_VERSION);
    status.set_akonadi_version((gear.isEmpty() ? QStringLiteral(AKONADI_VERSION_STRING) : gear).toStdString());
    status.set_frameworks_version(KCoreAddons::versionString().toStdString());
    status.set_qt_version(qVersion());
    status.set_database_driver(databaseDriver().toStdString());
    status.set_read_only(m_readOnly);
    return status;
}

void StatusService::broadcast(Akonadi::ServerManager::State state)
{
    const auto status = statusFor(state);
    for (auto *watcher : m_watchers) {
        watcher->send(status);
    }
}

grpc::ServerUnaryReactor *StatusService::GetStatus(grpc::CallbackServerContext *context,
                                                   const v1::GetStatusRequest * /*request*/,
                                                   v1::BridgeStatus *response)
{
    return onQt(context, [this, response](UnaryCall call) {
        *response = currentStatus();
        call.finish();
    });
}

grpc::ServerWriteReactor<v1::BridgeStatus> *StatusService::WatchStatus(grpc::CallbackServerContext * /*context*/,
                                                                      const v1::WatchStatusRequest * /*request*/)
{
    using Writer = StreamWriter<v1::BridgeStatus>;
    return startStream<v1::BridgeStatus>(Writer::Mode::Coalesce, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        writer->send(currentStatus());
    });
}

} // namespace e39pim
