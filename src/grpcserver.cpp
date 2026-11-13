#include "grpcserver.h"

#include "qtcall.h"

#include <grpcpp/ext/proto_server_reflection_plugin.h>

#include <QLoggingCategory>

#include <chrono>

Q_LOGGING_CATEGORY(lcGrpc, "e39pim.grpc")

namespace e39pim {

namespace {
// How long running calls (e.g. Watch* streams) get to end by themselves
// before they're cancelled.
constexpr auto ShutdownGrace = std::chrono::seconds(2);
} // namespace

GrpcServer::GrpcServer(QObject *parent)
    : QObject(parent)
{
}

GrpcServer::~GrpcServer()
{
    if (m_shutdownThread.joinable()) {
        m_shutdownThread.join();
    }
}

void GrpcServer::addService(grpc::Service *service)
{
    m_services.push_back(service);
}

bool GrpcServer::start(const QString &listenAddress)
{
    // Lets grpcurl and similar tools list and call services without the
    // .proto files. The bridge only listens on localhost by default.
    grpc::reflection::InitProtoReflectionServerBuilderPlugin();

    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort(listenAddress.toStdString(), grpc::InsecureServerCredentials(), &port);
    for (auto *service : m_services) {
        builder.RegisterService(service);
    }
    m_server = builder.BuildAndStart();
    if (!m_server || port == 0) {
        qCCritical(lcGrpc) << "Can't listen on" << listenAddress;
        m_server.reset();
        return false;
    }
    m_port = port;
    qCInfo(lcGrpc) << "Listening on" << listenAddress << "port" << port;
    return true;
}

void GrpcServer::shutdown()
{
    if (!m_server) {
        postToQt([this] {
            Q_EMIT stopped();
        });
        return;
    }
    qCInfo(lcGrpc) << "Shutting down";
    // Shutdown() blocks until every call has finished, and calls finish on
    // the Qt thread, so it runs on a thread of its own.
    m_shutdownThread = std::thread([this] {
        m_server->Shutdown(std::chrono::system_clock::now() + ShutdownGrace);
        m_server->Wait();
        postToQt([this] {
            qCInfo(lcGrpc) << "Stopped";
            Q_EMIT stopped();
        });
    });
}

} // namespace e39pim
