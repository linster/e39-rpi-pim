#pragma once

#include <grpcpp/grpcpp.h>

#include <QObject>
#include <QString>

#include <memory>
#include <thread>
#include <vector>

namespace e39pim {

// True for loopback/local-only gRPC bind targets (127.0.0.0/8, [::1],
// localhost, unix:). Everything else exposes the unauthenticated API on the
// network.
bool isLoopbackListenAddress(const QString &listenAddress);

// The gRPC server and the services it serves.
class GrpcServer final : public QObject
{
    Q_OBJECT

public:
    // Unary gRPC message cap (32 MiB) so mail and calendar attachments up to
    // 25 MiB fit comfortably with protobuf and header overhead.
    static constexpr int MaxMessageSizeBytes = 32 * 1024 * 1024;

    explicit GrpcServer(QObject *parent = nullptr);
    ~GrpcServer() override;

    void addService(grpc::Service *service);
    // false if it can't listen (address in use, malformed address). Port 0
    // picks a free port; see port().
    bool start(const QString &listenAddress);
    // The port it listens on, after start().
    int port() const
    {
        return m_port;
    }
    // Stops accepting calls, cancels running ones after a grace period and
    // emits stopped() once every call has finished. Calls finish on the Qt
    // thread, so the event loop must keep running until then.
    void shutdown();

Q_SIGNALS:
    void stopped();

private:
    std::vector<grpc::Service *> m_services;
    std::unique_ptr<grpc::Server> m_server;
    int m_port = 0;
    std::thread m_shutdownThread;
};

} // namespace e39pim
