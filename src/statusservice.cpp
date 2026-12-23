#include "statusservice.h"

#include "akonadiutil.h"
#include "localstorage.h"

#include <Akonadi/ServerManager>
#include <KCoreAddons>
#include <akonadi_version.h>

#include <QLoggingCategory>
#include <QMetaObject>
#include <QSettings>
#include <QThread>
#include <QTimer>

#include <memory>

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

StatusService::StatusService(bool readOnly, std::atomic<bool> *compactingFlag, QObject *parent)
    : QObject(parent)
    , m_readOnly(readOnly)
    , m_compacting(compactingFlag ? compactingFlag : &m_localCompacting)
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

grpc::ServerUnaryReactor *StatusService::GetStorageStats(grpc::CallbackServerContext *context,
                                                         const v1::GetStorageStatsRequest * /*request*/,
                                                         v1::StorageStats *response)
{
    return onQt(context, [response](UnaryCall call) {
        const QString dir = resolveAkonadiDataDir();
        auto *worker = QThread::create([dir, response, call]() mutable {
            v1::StorageStats stats = measureAkonadiStorage(dir);
            *response = std::move(stats);
            call.finish();
        });
        QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
        worker->start();
    });
}

grpc::ServerUnaryReactor *StatusService::CompactLocalCache(grpc::CallbackServerContext *context,
                                                           const v1::CompactLocalCacheRequest *request,
                                                           v1::CompactLocalCacheResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        runCompaction(request, response, call);
    });
}

void StatusService::runCompaction(const v1::CompactLocalCacheRequest *request,
                                  v1::CompactLocalCacheResponse *response,
                                  UnaryCall call)
{
    bool expected = false;
    if (!m_compacting->compare_exchange_strong(expected, true)) {
        call.finish(grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "Akonadi local cache compaction is already running"));
        return;
    }

    CompactLocalCacheOptions opts;
    for (const auto &raw : request->evict_item_ids()) {
        if (const auto id = fromApiId(raw)) {
            opts.evictItemIds.insert(*id);
        }
    }
    for (const auto &raw : request->keep_item_ids()) {
        if (const auto id = fromApiId(raw)) {
            opts.keepItemIds.insert(*id);
        }
    }
    opts.evictDisabledFolders = request->evict_disabled_folders();
    opts.tightenCachePolicy = request->tighten_cache_policy();
    opts.runVacuum = request->run_vacuum();
    opts.evictAllUnprotected = request->evict_all_unprotected();

    const bool wasRunning = Akonadi::ServerManager::state() != Akonadi::ServerManager::NotRunning;
    const QString akonadiDir = resolveAkonadiDataDir();

    auto executeWorker = [this, akonadiDir, opts, wasRunning, response, call]() mutable {
        auto *worker = QThread::create([this, akonadiDir, opts, wasRunning, response, call]() mutable {
            CompactLocalCacheOutcome outcome = compactAkonadiStorage(akonadiDir, opts);
            QMetaObject::invokeMethod(
                this,
                [this, outcome = std::move(outcome), wasRunning, response, call]() mutable {
                    m_compacting->store(false);
                    if (wasRunning && Akonadi::ServerManager::state() == Akonadi::ServerManager::NotRunning) {
                        qCInfo(lcStatus) << "Restarting Akonadi after local cache compaction";
                        Akonadi::ServerManager::start();
                    }
                    if (!outcome.ok) {
                        call.finish(grpc::Status(grpc::StatusCode::INTERNAL, outcome.errorMessage.toStdString()));
                        return;
                    }
                    *response->mutable_before() = outcome.before;
                    *response->mutable_after() = outcome.after;
                    response->set_bytes_reclaimed(outcome.bytesReclaimed);
                    response->set_parts_evicted(outcome.partsEvicted);
                    response->set_files_removed(outcome.filesRemoved);
                    response->set_vacuum_ran(outcome.vacuumRan);
                    response->set_summary(outcome.summary.toStdString());
                    qCInfo(lcStatus) << outcome.summary;
                    call.finish();
                },
                Qt::QueuedConnection);
        });
        QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
        worker->start();
    };

    if (!wasRunning) {
        executeWorker();
        return;
    }

    qCInfo(lcStatus) << "Stopping Akonadi briefly for safe local cache compaction (upstream servers untouched)";
    auto done = std::make_shared<bool>(false);
    auto *guard = new QObject(this);
    auto *timeout = new QTimer(guard);
    timeout->setSingleShot(true);

    QObject::connect(
        Akonadi::ServerManager::self(),
        &Akonadi::ServerManager::stateChanged,
        guard,
        [guard, done, executeWorker](Akonadi::ServerManager::State state) mutable {
            if (*done || state != Akonadi::ServerManager::NotRunning) {
                return;
            }
            *done = true;
            guard->deleteLater();
            executeWorker();
        });

    QObject::connect(timeout, &QTimer::timeout, guard, [this, guard, done, call]() mutable {
        if (*done) {
            return;
        }
        *done = true;
        guard->deleteLater();
        m_compacting->store(false);
        call.finish(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "Timed out waiting for Akonadi to stop for compaction"));
    });

    timeout->start(20000);
    Akonadi::ServerManager::stop();
}

} // namespace e39pim
