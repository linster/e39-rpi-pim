// Shared by the tests that run against an isolated Akonadi (akonaditest):
// a bridge with its own copy of testdata/calendar.ics as an iCal resource,
// the real gRPC server on a free port, and client stubs.
#pragma once

#include "calendarservice.h"
#include "calendarstore.h"
#include "grpcserver.h"
#include "resources.h"
#include "todoservice.h"

#include <Akonadi/ResourceSynchronizationJob>
#include <Akonadi/ServerManager>

#include <grpcpp/grpcpp.h>

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <future>
#include <memory>

namespace e39pim::test {

constexpr int AkonadiTimeoutMs = 60000;

// Runs a blocking gRPC call on another thread while the Qt event loop (which
// the bridge answers on) keeps running here.
template<typename F>
auto inThread(F f) -> decltype(f())
{
    auto future = std::async(std::launch::async, std::move(f));
    while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return future.get();
}

// Calls `method` on `stub` (e.g. &Stub::ListEvents) on another thread.
template<typename Stub, typename Request, typename Response>
std::pair<grpc::Status, Response> call(Stub *stub, grpc::Status (Stub::*method)(grpc::ClientContext *, const Request &, Response *), const Request &request)
{
    return inThread([&] {
        grpc::ClientContext context;
        Response response;
        const auto status = (stub->*method)(&context, request, &response);
        return std::pair{status, response};
    });
}

inline google::protobuf::Timestamp ts(const char *iso)
{
    google::protobuf::Timestamp t;
    auto dt = QDateTime::fromString(QString::fromLatin1(iso), Qt::ISODate);
    dt.setTimeZone(QTimeZone::UTC);
    t.set_seconds(dt.toSecsSinceEpoch());
    return t;
}

inline QString iso(const google::protobuf::Timestamp &t)
{
    return QDateTime::fromSecsSinceEpoch(t.seconds(), QTimeZone::UTC).toString(Qt::ISODate);
}

class TestBridge
{
public:
    // In initTestCase(): QVERIFY(bridge.start(QStringLiteral("Name"))).
    // The resource is named `name` so tests in one Akonadi don't share it.
    bool start(const QString &name)
    {
        if (!QTest::qWaitFor([] { return Akonadi::ServerManager::isRunning(); }, AkonadiTimeoutMs)) {
            qWarning() << "Akonadi didn't start";
            return false;
        }
        if (!m_dir.isValid()) {
            return false;
        }
        const QString path = m_dir.filePath(QStringLiteral("calendar.ics"));
        if (!QFile::copy(QStringLiteral(E39PIM_TESTDATA "/calendar.ics"), path)) {
            return false;
        }
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);

        bool done = false;
        grpc::Status status;
        ensureIcalResource(name, path, [&](grpc::Status s, const Akonadi::AgentInstance &instance) {
            status = s;
            resource = instance;
            done = true;
        });
        if (!QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs) || !status.ok()) {
            qWarning() << "Resource setup failed:" << status.error_message().c_str();
            return false;
        }
        auto *sync = new Akonadi::ResourceSynchronizationJob(resource);
        if (!sync->exec()) {
            qWarning() << "Sync failed:" << sync->errorString();
            return false;
        }

        store = std::make_unique<CalendarStore>();
        calendarService = std::make_unique<CalendarService>(*store);
        todoService = std::make_unique<TodoService>(*store);
        server = std::make_unique<GrpcServer>();
        server->addService(calendarService.get());
        server->addService(todoService.get());
        if (!server->start(QStringLiteral("127.0.0.1:0"))) {
            return false;
        }
        auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(server->port()), grpc::InsecureChannelCredentials());
        calendars = v1::CalendarService::NewStub(channel);
        todos = v1::TodoService::NewStub(channel);
        return true;
    }

    // In cleanupTestCase().
    bool stop()
    {
        if (!server) {
            return true;
        }
        QSignalSpy stopped(server.get(), &GrpcServer::stopped);
        server->shutdown();
        return stopped.wait(10000);
    }

    // This bridge's calendar (the resource's collection).
    std::string calendarId()
    {
        const auto [status, response] = call(calendars.get(), &v1::CalendarService::Stub::ListCalendars, v1::ListCalendarsRequest());
        for (const auto &c : response.calendars()) {
            if (c.account_id() == resource.identifier().toStdString()) {
                return c.id();
            }
        }
        return {};
    }

    Akonadi::AgentInstance resource;
    std::unique_ptr<CalendarStore> store;
    std::unique_ptr<CalendarService> calendarService;
    std::unique_ptr<TodoService> todoService;
    std::unique_ptr<GrpcServer> server;
    std::unique_ptr<v1::CalendarService::Stub> calendars;
    std::unique_ptr<v1::TodoService::Stub> todos;

private:
    QTemporaryDir m_dir;
};

} // namespace e39pim::test
