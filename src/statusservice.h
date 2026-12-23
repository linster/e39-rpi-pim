#pragma once

#include "e39pim_api/v1/status.grpc.pb.h"
#include "qtcall.h"

#include <Akonadi/ServerManager>

#include <QObject>

#include <atomic>
#include <set>

namespace e39pim {

// StatusService: Akonadi's server state and versions. Works without
// Akonadi (that's what it reports).
class StatusService final : public QObject, public v1::StatusService::CallbackService
{
    Q_OBJECT

public:
    explicit StatusService(bool readOnly = false,
                           std::atomic<bool> *compactingFlag = nullptr,
                           QObject *parent = nullptr);

    grpc::ServerUnaryReactor *GetStatus(grpc::CallbackServerContext *context,
                                        const v1::GetStatusRequest *request,
                                        v1::BridgeStatus *response) override;
    grpc::ServerWriteReactor<v1::BridgeStatus> *WatchStatus(grpc::CallbackServerContext *context,
                                                           const v1::WatchStatusRequest *request) override;
    grpc::ServerUnaryReactor *GetStorageStats(grpc::CallbackServerContext *context,
                                              const v1::GetStorageStatsRequest *request,
                                              v1::StorageStats *response) override;
    grpc::ServerUnaryReactor *CompactLocalCache(grpc::CallbackServerContext *context,
                                                const v1::CompactLocalCacheRequest *request,
                                                v1::CompactLocalCacheResponse *response) override;

    // Qt thread.
    v1::BridgeStatus currentStatus() const;

private:
    v1::BridgeStatus statusFor(Akonadi::ServerManager::State state) const;
    void broadcast(Akonadi::ServerManager::State state);
    void runCompaction(const v1::CompactLocalCacheRequest *request,
                       v1::CompactLocalCacheResponse *response,
                       UnaryCall call);

    bool m_readOnly = false;
    std::atomic<bool> m_localCompacting{false};
    std::atomic<bool> *m_compacting = nullptr;
    std::set<StreamWriter<v1::BridgeStatus> *> m_watchers;
};

} // namespace e39pim
