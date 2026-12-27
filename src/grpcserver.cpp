#include "grpcserver.h"

#include "qtcall.h"

#include <grpcpp/ext/proto_server_reflection_plugin.h>

#include <QHostAddress>
#include <QLoggingCategory>

#include <chrono>
#include <mutex>

Q_LOGGING_CATEGORY(lcGrpc, "e39pim.grpc")

namespace e39pim {

namespace {
// How long running calls (e.g. Watch* streams) get to end by themselves
// before they're cancelled.
constexpr auto ShutdownGrace = std::chrono::seconds(2);
} // namespace

bool isLoopbackListenAddress(const QString &listenAddress)
{
    const QString trimmed = listenAddress.trimmed();
    if (trimmed.startsWith(QLatin1StringView("unix:"), Qt::CaseInsensitive)
        || trimmed.startsWith(QLatin1StringView("unix-abstract:"), Qt::CaseInsensitive)) {
        return true;
    }
    QString hostPort = trimmed;
    if (hostPort.startsWith(QLatin1StringView("ipv4:"), Qt::CaseInsensitive)
        || hostPort.startsWith(QLatin1StringView("ipv6:"), Qt::CaseInsensitive)) {
        hostPort = hostPort.mid(5);
    }
    QString host;
    if (hostPort.startsWith(u'[')) {
        const qsizetype close = hostPort.indexOf(u']');
        if (close < 0) {
            return false;
        }
        host = hostPort.mid(1, close - 1);
    } else {
        const qsizetype colon = hostPort.lastIndexOf(u':');
        host = colon >= 0 ? hostPort.left(colon) : hostPort;
    }
    if (host.compare(QLatin1StringView("localhost"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    const QHostAddress address(host);
    return !address.isNull() && address.isLoopback();
}

GrpcServer::GrpcServer(QObject *parent)
    : QObject(parent)
{
}

GrpcServer::~GrpcServer()
{
    if (m_shutdownThread.joinable()) {
        m_shutdownThread.join();
    } else if (m_server) {
        m_server->Shutdown(std::chrono::system_clock::now() + ShutdownGrace);
        m_server->Wait();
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
    static std::once_flag reflectionInit;
    std::call_once(reflectionInit, [] {
        grpc::reflection::InitProtoReflectionServerBuilderPlugin();
    });

    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(MaxMessageSizeBytes);
    builder.SetMaxSendMessageSize(MaxMessageSizeBytes);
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
    if (!isLoopbackListenAddress(listenAddress)) {
        qCWarning(lcGrpc) << "Listening on non-loopback address" << listenAddress
                          << "without TLS or authentication; anyone on the network can access mail, contacts, calendars and accounts";
    }
    return true;
}

void GrpcServer::shutdown()
{
    if (m_shutdownThread.joinable()) {
        return;
    }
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
