// Shared by the tests that run against an isolated Akonadi (akonaditest):
// a bridge with its own copy of testdata/calendar.ics as an iCal resource,
// the real gRPC server on a free port, and client stubs.
#pragma once

#include "accountservice.h"
#include "authservice.h"
#include "calendarservice.h"
#include "calendarstore.h"
#include "contactservice.h"
#include "contactstore.h"
#include "googlelogin.h"
#include "grpcserver.h"
#include "mailservice.h"
#include "mailstore.h"
#include "resources.h"
#include "statusservice.h"
#include "todoservice.h"

#include <Akonadi/ResourceSynchronizationJob>
#include <Akonadi/ServerManager>

#include <grpcpp/grpcpp.h>

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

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

// Reads a server stream on a thread of its own:
//   StreamReader<v1::AuthEvent> events([&](grpc::ClientContext *c) { return stub->WatchAuthRequests(c, {}); });
//   auto e = events.waitFor([](const v1::AuthEvent &e) { return e.has_opened(); });
template<typename Msg>
class StreamReader
{
public:
    using Start = std::function<std::unique_ptr<grpc::ClientReader<Msg>>(grpc::ClientContext *)>;

    explicit StreamReader(Start start)
    {
        m_thread = std::thread([this, start = std::move(start)] {
            auto reader = start(&m_context);
            Msg msg;
            while (reader->Read(&msg)) {
                std::lock_guard lock(m_mutex);
                m_messages.append(msg);
            }
            reader->Finish();
        });
    }

    ~StreamReader()
    {
        m_context.TryCancel();
        m_thread.join();
    }

    QList<Msg> messages() const
    {
        std::lock_guard lock(m_mutex);
        return m_messages;
    }

    // The first message from index `from` on that matches, waiting for it
    // (with the Qt event loop running) up to timeoutMs.
    std::optional<Msg> waitFor(const std::function<bool(const Msg &)> &matches, int timeoutMs = 10000, qsizetype from = 0) const
    {
        std::optional<Msg> found;
        QTest::qWaitFor(
            [&] {
                const auto all = messages();
                for (qsizetype i = from; i < all.size(); ++i) {
                    if (matches(all[i])) {
                        found = all[i];
                        return true;
                    }
                }
                return false;
            },
            timeoutMs);
        return found;
    }

private:
    grpc::ClientContext m_context;
    mutable std::mutex m_mutex;
    QList<Msg> m_messages;
    std::thread m_thread;
};

class TestBridge
{
public:
    // In initTestCase(): QVERIFY(bridge.start(QStringLiteral("Name"))).
    // The resource is named `name` so tests in one Akonadi don't share it.
    bool start(const QString &name, bool readOnly = false)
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

        statusService = std::make_unique<StatusService>(readOnly);
        store = std::make_unique<CalendarStore>();
        calendarService = std::make_unique<CalendarService>(*store, readOnly);
        todoService = std::make_unique<TodoService>(*store, readOnly);
        authService = std::make_unique<AuthService>(readOnly);
        googleLogins = std::make_unique<GoogleLogins>(*authService);
        accountService = std::make_unique<AccountService>(*googleLogins, readOnly);
        mailStore = std::make_unique<MailStore>();
        mailService = std::make_unique<MailService>(*mailStore, readOnly);
        contactStore = std::make_unique<ContactStore>();
        contactService = std::make_unique<ContactService>(*contactStore, readOnly);
        server = std::make_unique<GrpcServer>();
        server->addService(statusService.get());
        server->addService(calendarService.get());
        server->addService(todoService.get());
        server->addService(accountService.get());
        server->addService(authService.get());
        server->addService(mailService.get());
        server->addService(contactService.get());
        if (!server->start(QStringLiteral("127.0.0.1:0"))) {
            return false;
        }
        grpc::ChannelArguments channelArgs;
        channelArgs.SetMaxReceiveMessageSize(GrpcServer::MaxMessageSizeBytes);
        channelArgs.SetMaxSendMessageSize(GrpcServer::MaxMessageSizeBytes);
        auto channel = grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(server->port()),
                                                 grpc::InsecureChannelCredentials(),
                                                 channelArgs);
        this->status = v1::StatusService::NewStub(channel);
        calendars = v1::CalendarService::NewStub(channel);
        todos = v1::TodoService::NewStub(channel);
        accounts = v1::AccountService::NewStub(channel);
        auth = v1::AuthService::NewStub(channel);
        mail = v1::MailService::NewStub(channel);
        contacts = v1::ContactService::NewStub(channel);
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
    std::unique_ptr<StatusService> statusService;
    std::unique_ptr<CalendarStore> store;
    std::unique_ptr<CalendarService> calendarService;
    std::unique_ptr<TodoService> todoService;
    std::unique_ptr<AuthService> authService;
    std::unique_ptr<GoogleLogins> googleLogins;
    std::unique_ptr<AccountService> accountService;
    std::unique_ptr<MailStore> mailStore;
    std::unique_ptr<MailService> mailService;
    std::unique_ptr<ContactStore> contactStore;
    std::unique_ptr<ContactService> contactService;
    std::unique_ptr<GrpcServer> server;
    std::unique_ptr<v1::StatusService::Stub> status;
    std::unique_ptr<v1::CalendarService::Stub> calendars;
    std::unique_ptr<v1::TodoService::Stub> todos;
    std::unique_ptr<v1::AccountService::Stub> accounts;
    std::unique_ptr<v1::AuthService::Stub> auth;
    std::unique_ptr<v1::MailService::Stub> mail;
    std::unique_ptr<v1::ContactService::Stub> contacts;

private:
    QTemporaryDir m_dir;
};

} // namespace e39pim::test
