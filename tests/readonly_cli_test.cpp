// Plain unit + process test (no Akonadi): verifies parseBoolEnv(), CLI
// --read-only, E39PIM_READ_ONLY env var, --listen-readonly dual listener,
// StatusService.GetStatus().read_only(), and that all 22 mutation RPCs return
// FAILED_PRECONDITION ("Bridge is running in read-only mode") without touching
// Akonadi.

#include "akonadiutil.h"
#include "e39pim_api/v1/account.grpc.pb.h"
#include "e39pim_api/v1/auth.grpc.pb.h"
#include "e39pim_api/v1/calendar.grpc.pb.h"
#include "e39pim_api/v1/contacts.grpc.pb.h"
#include "e39pim_api/v1/mail.grpc.pb.h"
#include "e39pim_api/v1/status.grpc.pb.h"
#include "e39pim_api/v1/todo.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <QProcess>
#include <QProcessEnvironment>
#include <QTcpServer>
#include <QTest>

#include <csignal>
#include <memory>

using namespace e39pim;

namespace {

constexpr auto ExpectedMessage = "Bridge is running in read-only mode";

quint16 freePort()
{
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0)) {
        return 0;
    }
    const quint16 port = probe.serverPort();
    probe.close();
    return port;
}

class BridgeProcess
{
public:
    bool start(const QStringList &args, const QMap<QString, QString> &extraEnv = {})
    {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove(QStringLiteral("E39PIM_READ_ONLY"));
        env.remove(QStringLiteral("E39PIM_GRPC_BIND"));
        env.remove(QStringLiteral("E39PIM_GRPC_BIND_READONLY"));
        // Disconnect from the test session bus so Akonadi isn't auto-started
        // over D-Bus; this keeps Akonadi genuinely NOT_RUNNING and proves
        // read-only rejections never touch Akonadi.
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("unix:path=/nonexistent-e39pim-readonly-test-bus"));
        for (auto it = extraEnv.cbegin(); it != extraEnv.cend(); ++it) {
            env.insert(it.key(), it.value());
        }
        m_proc.setProcessEnvironment(env);
        m_proc.setProcessChannelMode(QProcess::MergedChannels);
        m_proc.start(QStringLiteral(E39PIM_BRIDGE_BIN), args);
        return m_proc.waitForStarted(5000);
    }

    bool waitForStatus(quint16 port, v1::BridgeStatus *out, int timeoutMs = 10000)
    {
        auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
        auto stub = v1::StatusService::NewStub(channel);
        return QTest::qWaitFor([&] {
            if (m_proc.state() != QProcess::Running) {
                return false;
            }
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(500));
            v1::BridgeStatus resp;
            if (stub->GetStatus(&ctx, v1::GetStatusRequest(), &resp).ok()) {
                *out = resp;
                return true;
            }
            return false;
        }, timeoutMs);
    }

    QString stopAndReadOutput()
    {
        if (m_proc.state() == QProcess::Running) {
            m_proc.terminate();
            if (!m_proc.waitForFinished(10000)) {
                m_proc.kill();
                m_proc.waitForFinished(3000);
            }
        }
        return QString::fromUtf8(m_proc.readAll());
    }

    ~BridgeProcess()
    {
        stopAndReadOutput();
    }

private:
    QProcess m_proc;
};

template<typename Stub, typename Req, typename Resp>
void expectReadOnlyFailure(Stub *stub, grpc::Status (Stub::*method)(grpc::ClientContext *, const Req &, Resp *), const char *name)
{
    grpc::ClientContext ctx;
    Req req;
    Resp resp;
    const grpc::Status status = (stub->*method)(&ctx, req, &resp);
    QVERIFY2(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
             qPrintable(QStringLiteral("%1: expected FAILED_PRECONDITION, got %2 (%3)")
                            .arg(QLatin1StringView(name))
                            .arg(int(status.error_code()))
                            .arg(QString::fromStdString(status.error_message()))));
    QCOMPARE(status.error_message(), ExpectedMessage);
}

void verifyAll22MutationRpcsBlocked(quint16 port)
{
    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
    auto mail = v1::MailService::NewStub(channel);
    auto cal = v1::CalendarService::NewStub(channel);
    auto todo = v1::TodoService::NewStub(channel);
    auto contacts = v1::ContactService::NewStub(channel);
    auto accounts = v1::AccountService::NewStub(channel);
    auto auth = v1::AuthService::NewStub(channel);

    // Mail (5)
    expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::SetMessageFlags, "SetMessageFlags");
    expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::MoveMessages, "MoveMessages");
    expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::TrashMessages, "TrashMessages");
    expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::SendMessage, "SendMessage");
    expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::SetFolderSync, "SetFolderSync");

    // Calendar (3)
    expectReadOnlyFailure(cal.get(), &v1::CalendarService::Stub::CreateEvent, "CreateEvent");
    expectReadOnlyFailure(cal.get(), &v1::CalendarService::Stub::UpdateEvent, "UpdateEvent");
    expectReadOnlyFailure(cal.get(), &v1::CalendarService::Stub::DeleteEvent, "DeleteEvent");

    // Todo (4)
    expectReadOnlyFailure(todo.get(), &v1::TodoService::Stub::CreateTodo, "CreateTodo");
    expectReadOnlyFailure(todo.get(), &v1::TodoService::Stub::UpdateTodo, "UpdateTodo");
    expectReadOnlyFailure(todo.get(), &v1::TodoService::Stub::SetTodoCompleted, "SetTodoCompleted");
    expectReadOnlyFailure(todo.get(), &v1::TodoService::Stub::DeleteTodo, "DeleteTodo");

    // Contacts (3)
    expectReadOnlyFailure(contacts.get(), &v1::ContactService::Stub::CreateContact, "CreateContact");
    expectReadOnlyFailure(contacts.get(), &v1::ContactService::Stub::UpdateContact, "UpdateContact");
    expectReadOnlyFailure(contacts.get(), &v1::ContactService::Stub::DeleteContact, "DeleteContact");

    // Accounts (7)
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::AddCalDavAccount, "AddCalDavAccount");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::AddGoogleAccount, "AddGoogleAccount");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::AddMailAccount, "AddMailAccount");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::StartLogin, "StartLogin");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::RemoveAccount, "RemoveAccount");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::SetAccountOnline, "SetAccountOnline");
    expectReadOnlyFailure(accounts.get(), &v1::AccountService::Stub::SetContactsEnabled, "SetContactsEnabled");

    // Auth (1)
    expectReadOnlyFailure(auth.get(), &v1::AuthService::Stub::CancelAuth, "CancelAuth");
}

} // namespace

class ReadOnlyCliTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void parseBoolEnvValues()
    {
        QCOMPARE(parseBoolEnv(QStringLiteral("")), std::optional<bool>(false));
        QCOMPARE(parseBoolEnv(QStringLiteral("0")), std::optional<bool>(false));
        QCOMPARE(parseBoolEnv(QStringLiteral("false")), std::optional<bool>(false));
        QCOMPARE(parseBoolEnv(QStringLiteral("FALSE")), std::optional<bool>(false));
        QCOMPARE(parseBoolEnv(QStringLiteral("no")), std::optional<bool>(false));
        QCOMPARE(parseBoolEnv(QStringLiteral(" No ")), std::optional<bool>(false));

        QCOMPARE(parseBoolEnv(QStringLiteral("1")), std::optional<bool>(true));
        QCOMPARE(parseBoolEnv(QStringLiteral("true")), std::optional<bool>(true));
        QCOMPARE(parseBoolEnv(QStringLiteral("TRUE")), std::optional<bool>(true));
        QCOMPARE(parseBoolEnv(QStringLiteral("yes")), std::optional<bool>(true));
        QCOMPARE(parseBoolEnv(QStringLiteral(" Yes ")), std::optional<bool>(true));

        QCOMPARE(parseBoolEnv(QStringLiteral("maybe")), std::nullopt);
        QCOMPARE(parseBoolEnv(QStringLiteral("2")), std::nullopt);
    }

    void defaultIsReadWrite()
    {
        const quint16 port = freePort();
        QVERIFY(port != 0);
        BridgeProcess proc;
        QVERIFY(proc.start({QStringLiteral("--no-start-akonadi"), QStringLiteral("--listen"), QStringLiteral("127.0.0.1:%1").arg(port)}));

        v1::BridgeStatus status;
        QVERIFY(proc.waitForStatus(port, &status));
        QVERIFY(!status.read_only());

        // Without Akonadi running, a mutation RPC in RW mode fails with
        // UNAVAILABLE (Akonadi isn't running), NOT read-only FAILED_PRECONDITION.
        auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
        auto mail = v1::MailService::NewStub(channel);
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        const auto s = mail->SetMessageFlags(&ctx, v1::SetMessageFlagsRequest(), &empty);
        QCOMPARE(s.error_code(), grpc::StatusCode::UNAVAILABLE);
    }

    void cliFlagBlocksAllMutationsWithoutAkonadi()
    {
        const quint16 port = freePort();
        QVERIFY(port != 0);
        BridgeProcess proc;
        QVERIFY(proc.start({QStringLiteral("--no-start-akonadi"), QStringLiteral("--read-only"),
                            QStringLiteral("--listen"), QStringLiteral("127.0.0.1:%1").arg(port)}));

        v1::BridgeStatus status;
        QVERIFY(proc.waitForStatus(port, &status));
        QVERIFY(status.read_only());

        verifyAll22MutationRpcsBlocked(port);

        const QString logs = proc.stopAndReadOutput();
        QVERIFY2(logs.contains(QStringLiteral("Read-only mode active")), qPrintable(logs));
    }

    void envVarEnablesReadOnly()
    {
        for (const char *val : {"1", "true", "yes"}) {
            const quint16 port = freePort();
            QVERIFY(port != 0);
            BridgeProcess proc;
            QVERIFY(proc.start({QStringLiteral("--no-start-akonadi"), QStringLiteral("--listen"), QStringLiteral("127.0.0.1:%1").arg(port)},
                               {{QStringLiteral("E39PIM_READ_ONLY"), QString::fromLatin1(val)}}));

            v1::BridgeStatus status;
            QVERIFY(proc.waitForStatus(port, &status));
            QVERIFY2(status.read_only(), val);

            auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
            auto mail = v1::MailService::NewStub(channel);
            expectReadOnlyFailure(mail.get(), &v1::MailService::Stub::SendMessage, "SendMessage");
        }
    }

    void dualListenerServesRwAndRoSimultaneously()
    {
        const quint16 rwPort = freePort();
        const quint16 roPort = freePort();
        QVERIFY(rwPort != 0 && roPort != 0 && rwPort != roPort);

        BridgeProcess proc;
        QVERIFY(proc.start({QStringLiteral("--no-start-akonadi"),
                            QStringLiteral("--listen"), QStringLiteral("127.0.0.1:%1").arg(rwPort),
                            QStringLiteral("--listen-readonly"), QStringLiteral("127.0.0.1:%1").arg(roPort)}));

        v1::BridgeStatus rwStatus;
        v1::BridgeStatus roStatus;
        QVERIFY(proc.waitForStatus(rwPort, &rwStatus));
        QVERIFY(proc.waitForStatus(roPort, &roStatus));
        QVERIFY(!rwStatus.read_only());
        QVERIFY(roStatus.read_only());

        verifyAll22MutationRpcsBlocked(roPort);

        // Primary listener stays RW (UNAVAILABLE because Akonadi isn't running).
        auto rwChannel = grpc::CreateChannel("127.0.0.1:" + std::to_string(rwPort), grpc::InsecureChannelCredentials());
        auto rwMail = v1::MailService::NewStub(rwChannel);
        grpc::ClientContext ctx;
        google::protobuf::Empty empty;
        const auto s = rwMail->SetMessageFlags(&ctx, v1::SetMessageFlagsRequest(), &empty);
        QCOMPARE(s.error_code(), grpc::StatusCode::UNAVAILABLE);

        const QString logs = proc.stopAndReadOutput();
        QVERIFY2(logs.contains(QStringLiteral("Read-only listener active")), qPrintable(logs));
    }

    void dualListenerEnvVar()
    {
        const quint16 rwPort = freePort();
        const quint16 roPort = freePort();
        QVERIFY(rwPort != 0 && roPort != 0 && rwPort != roPort);

        BridgeProcess proc;
        QVERIFY(proc.start({QStringLiteral("--no-start-akonadi")},
                           {{QStringLiteral("E39PIM_GRPC_BIND"), QStringLiteral("127.0.0.1:%1").arg(rwPort)},
                            {QStringLiteral("E39PIM_GRPC_BIND_READONLY"), QStringLiteral("127.0.0.1:%1").arg(roPort)}}));

        v1::BridgeStatus rwStatus;
        v1::BridgeStatus roStatus;
        QVERIFY(proc.waitForStatus(rwPort, &rwStatus));
        QVERIFY(proc.waitForStatus(roPort, &roStatus));
        QVERIFY(!rwStatus.read_only());
        QVERIFY(roStatus.read_only());

        auto roChannel = grpc::CreateChannel("127.0.0.1:" + std::to_string(roPort), grpc::InsecureChannelCredentials());
        auto roMail = v1::MailService::NewStub(roChannel);
        expectReadOnlyFailure(roMail.get(), &v1::MailService::Stub::TrashMessages, "TrashMessages");
    }
};

QTEST_GUILESS_MAIN(ReadOnlyCliTest)
#include "readonly_cli_test.moc"
