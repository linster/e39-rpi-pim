#pragma once

#include <grpcpp/grpcpp.h>

#include <QObject>
#include <QString>

#include <memory>
#include <thread>
#include <vector>

namespace e39pim {

// The gRPC server and the services it serves.
class GrpcServer final : public QObject
{
    Q_OBJECT

public:
    explicit GrpcServer(QObject *parent = nullptr);
    ~GrpcServer() override;

    void addService(grpc::Service *service);
    // false if it can't listen (address in use, malformed address).
    bool start(const QString &listenAddress);
    // Stops accepting calls, cancels running ones after a grace period and
    // emits stopped() once every call has finished. Calls finish on the Qt
    // thread, so the event loop must keep running until then.
    void shutdown();

Q_SIGNALS:
    void stopped();

private:
    std::vector<grpc::Service *> m_services;
    std::unique_ptr<grpc::Server> m_server;
    std::thread m_shutdownThread;
};

} // namespace e39pim
