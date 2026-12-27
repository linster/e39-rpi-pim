// Mail accounts over real gRPC, against an isolated Akonadi (akonaditest):
// a local Dovecot (IMAP) and an SMTP server that wants a login
// (tests/smtp_auth_server.py), mail settings from a local ISPDB directory.
// Adding (login checks, nothing left behind on failure), reading the
// account's mail, sending through it, removing it with its SMTP server,
// identity and passwords. The slots run in order and build on each other.

#include "mailaccounts.h"
#include "mailtext.h"
#include "secrets.h"
#include "testbridge.h"

#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <KIdentityManagementCore/Identity>
#include <KIdentityManagementCore/IdentityManager>
#include <MailTransport/TransportManager>

#include <QDir>
#include <QDirIterator>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>

#include <pwd.h>
#include <unistd.h>

using namespace e39pim;
using namespace e39pim::test;
using Accounts = v1::AccountService::Stub;
using Mail = v1::MailService::Stub;

namespace {

constexpr int SyncTimeoutMs = 90000;
const QString Domain = QStringLiteral("example.test");
const QString Stefan = QStringLiteral("stefan@example.test");
const QString Anna = QStringLiteral("anna@example.test");
const QString Password = QStringLiteral("secret");

quint16 freePort()
{
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost)) {
        return 0;
    }
    return probe.serverPort();
}

bool waitForPort(quint16 port)
{
    return QTest::qWaitFor([port] {
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, port);
        return socket.waitForConnected(200);
    }, 15000);
}

QString writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        return {};
    }
    f.write(data);
    return path;
}

// Dovecot as this user, without TLS, users Stefan and Anna (Password);
// Stefan's inbox starts with testdata/mail/eml.
class Dovecot
{
public:
    bool start()
    {
        m_port = freePort();
        const QString dir = m_dir.path();
        const QString user = QString::fromLocal8Bit(getpwuid(getuid())->pw_name);
        writeFile(dir + QStringLiteral("/users"), (Stefan + QStringLiteral(":{PLAIN}") + Password + u'\n' + Anna + QStringLiteral(":{PLAIN}") + Password + u'\n').toUtf8());
        const QString config = writeFile(dir + QStringLiteral("/dovecot.conf"), QStringLiteral(R"(dovecot_config_version = 2.4.0
dovecot_storage_version = 2.4.0
base_dir = %1/run
state_dir = %1/state
log_path = /dev/stderr
protocols = imap
listen = 127.0.0.1
default_internal_user = %2
default_internal_group = %3
default_login_user = %2
ssl = no
auth_allow_cleartext = yes
auth_mechanisms = plain login
passdb passwd-file {
  passwd_file_path = %1/users
}
userdb static {
  fields {
    uid = %2
    gid = %3
    home = %1/home/%{user}
  }
}
mail_driver = maildir
mail_path = ~/Maildir
namespace inbox {
  inbox = yes
  mailbox Drafts {
    special_use = \Drafts
    auto = create
  }
  mailbox Sent {
    special_use = \Sent
    auto = create
  }
  mailbox Trash {
    special_use = \Trash
    auto = create
  }
}
service imap-login {
  inet_listener imap {
    port = %4
  }
  inet_listener imaps {
    port = 0
  }
  chroot =
}
service anvil {
  chroot =
}
service stats {
  chroot =
}
)")
                                                                                 .arg(dir, user, QString::fromLocal8Bit(getpwuid(getuid())->pw_name))
                                                                                 .arg(m_port)
                                                                                 .toUtf8());
        // Stefan's mail, as if delivered (read, except the first two).
        const QString inbox = dir + QStringLiteral("/home/") + Stefan + QStringLiteral("/Maildir");
        for (const char *sub : {"cur", "new", "tmp"}) {
            QDir().mkpath(inbox + u'/' + QLatin1StringView(sub));
        }
        int i = 0;
        QDirIterator it(QStringLiteral(E39PIM_TESTDATA "/mail/eml"), {QStringLiteral("*.eml")}, QDir::Files);
        QStringList files;
        while (it.hasNext()) {
            files << it.next();
        }
        files.sort();
        for (const QString &file : std::as_const(files)) {
            ++i;
            const QString flags = i <= 2 ? QStringLiteral(":2,") : QStringLiteral(":2,S");
            QFile::copy(file, QStringLiteral("%1/cur/1763000000.%2.test%3").arg(inbox).arg(i).arg(flags));
        }
        m_process.setProcessChannelMode(QProcess::ForwardedChannels);
        m_process.start(QStringLiteral("dovecot"), {QStringLiteral("-F"), QStringLiteral("-c"), config});
        return m_process.waitForStarted() && waitForPort(m_port);
    }

    ~Dovecot()
    {
        m_process.terminate();
        m_process.waitForFinished(5000);
    }

    quint16 port() const
    {
        return m_port;
    }

    // Messages in one of a user's folders ("" = the inbox, ".Sent", ...).
    int count(const QString &user, const QString &folder) const
    {
        int n = 0;
        for (const char *sub : {"cur", "new"}) {
            n += QDir(QStringLiteral("%1/home/%2/Maildir/%3/%4").arg(m_dir.path(), user, folder, QLatin1StringView(sub))).entryList(QDir::Files).size();
        }
        return n;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    quint16 m_port = 0;
};

// tests/smtp_auth_server.py: login Stefan / Password.
class SmtpServer
{
public:
    bool start()
    {
        m_port = freePort();
        m_process.setProcessChannelMode(QProcess::ForwardedChannels);
        m_process.start(QStringLiteral("python3"), {QStringLiteral(E39PIM_SOURCE_DIR "/tests/smtp_auth_server.py"), QString::number(m_port), Stefan, Password, received()});
        return m_process.waitForStarted() && waitForPort(m_port);
    }

    ~SmtpServer()
    {
        m_process.terminate();
        m_process.waitForFinished(5000);
    }

    quint16 port() const
    {
        return m_port;
    }

    QString received() const
    {
        return m_dir.filePath(QStringLiteral("received"));
    }

    QList<QByteArray> rawMessages() const
    {
        QList<QByteArray> result;
        for (const char *sub : {"new", "cur"}) {
            QDirIterator it(received() + u'/' + QLatin1StringView(sub), QDir::Files);
            while (it.hasNext()) {
                QFile f(it.next());
                if (f.open(QIODevice::ReadOnly)) {
                    result << f.readAll();
                }
            }
        }
        return result;
    }

    QStringList messages() const
    {
        QStringList result;
        for (const QByteArray &raw : rawMessages()) {
            result << QString::fromUtf8(raw);
        }
        return result;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    quint16 m_port = 0;
};

v1::MailServer server(quint16 port, const QString &username = {})
{
    v1::MailServer s;
    s.set_host("127.0.0.1");
    s.set_port(port);
    s.set_security(v1::MAIL_SECURITY_NONE);
    s.set_username(username.toStdString());
    return s;
}

grpc::Status secretRead(const QString &service, const QString &key)
{
    std::optional<grpc::Status> result;
    secrets::read(service, key, [&](grpc::Status status, const QByteArray &) {
        result = status;
    });
    QTest::qWaitFor([&] { return result.has_value(); }, 10000);
    return result.value_or(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "no answer"));
}

int identityCount()
{
    int n = 0;
    auto *manager = KIdentityManagementCore::IdentityManager::self();
    for (auto it = manager->begin(); it != manager->end(); ++it) {
        ++n;
    }
    return n;
}

} // namespace

class MailAccountsTest : public QObject
{
    Q_OBJECT

    TestBridge m_bridge;
    Dovecot m_dovecot;
    SmtpServer m_smtp;
    QTemporaryDir m_ispdb;
    std::string m_accountId;

    std::pair<grpc::Status, v1::DiscoverMailSettingsResponse> discover(const QString &email)
    {
        v1::DiscoverMailSettingsRequest request;
        request.set_email(email.toStdString());
        return call(m_bridge.accounts.get(), &Accounts::DiscoverMailSettings, request);
    }

    v1::AddMailAccountRequest addRequest(const QString &email, const QString &password)
    {
        v1::AddMailAccountRequest request;
        request.set_email(email.toStdString());
        request.set_password(password.toStdString());
        request.set_sender_name("Stefan Test");
        *request.mutable_settings()->mutable_imap() = server(m_dovecot.port());
        *request.mutable_settings()->mutable_smtp() = server(m_smtp.port());
        return request;
    }

    std::pair<grpc::Status, v1::Account> add(const v1::AddMailAccountRequest &request)
    {
        return call(m_bridge.accounts.get(), &Accounts::AddMailAccount, request);
    }

    v1::ListAccountsResponse accounts()
    {
        return call(m_bridge.accounts.get(), &Accounts::ListAccounts, v1::ListAccountsRequest()).second;
    }

    // The account's folders.
    QList<v1::MailFolder> folders(const std::string &accountId)
    {
        v1::ListMailFoldersRequest request;
        request.set_account_id(accountId);
        const auto list = call(m_bridge.mail.get(), &Mail::ListMailFolders, request).second;
        return {list.folders().begin(), list.folders().end()};
    }

    std::optional<v1::MailFolder> folder(const std::string &accountId, v1::MailFolderRole role)
    {
        for (const auto &f : folders(accountId)) {
            if (f.role() == role) {
                return f;
            }
        }
        return std::nullopt;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dovecot.start());
        QVERIFY(m_smtp.start());
        // The ISPDB: a file per domain.
        const QString xml = QStringLiteral(R"(<?xml version="1.0"?>
<clientConfig version="1.1">
  <emailProvider id="%1">
    <domain>%1</domain>
    <displayName>Example Test Mail</displayName>
    <incomingServer type="pop3">
      <hostname>pop.%1</hostname><port>995</port><socketType>SSL</socketType>
      <username>%EMAILADDRESS%</username><authentication>password-cleartext</authentication>
    </incomingServer>
    <incomingServer type="imap">
      <hostname>127.0.0.1</hostname><port>%2</port><socketType>plain</socketType>
      <username>%EMAILADDRESS%</username><authentication>password-cleartext</authentication>
    </incomingServer>
    <outgoingServer type="smtp">
      <hostname>127.0.0.1</hostname><port>%3</port><socketType>plain</socketType>
      <username>%EMAILADDRESS%</username><authentication>password-cleartext</authentication>
    </outgoingServer>
  </emailProvider>
</clientConfig>
)");
        QVERIFY(!writeFile(m_ispdb.filePath(Domain), xml.arg(Domain).arg(m_dovecot.port()).arg(m_smtp.port()).toUtf8()).isEmpty());
        QString oauth = xml.arg(QStringLiteral("oauth.test")).arg(m_dovecot.port()).arg(m_smtp.port());
        oauth.replace(QStringLiteral("password-cleartext"), QStringLiteral("OAuth2"));
        QVERIFY(!writeFile(m_ispdb.filePath(QStringLiteral("oauth.test")), oauth.toUtf8()).isEmpty());
        qputenv("E39PIM_ISPDB_URL", QUrl::fromLocalFile(m_ispdb.path() + u'/').toString().toUtf8());

        QVERIFY(m_bridge.start(QStringLiteral("Mail accounts test calendar")));
        // So the first sync's mail doesn't count as new.
        m_bridge.mailStore->setNewMailSettleMs(1000);
    }

    void cleanupTestCase()
    {
        QVERIFY(m_bridge.stop());
    }

    void discoverFromIspdb()
    {
        const auto [status, found] = discover(QStringLiteral(" Stefan@Example.test "));
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(found.source(), v1::MAIL_SETTINGS_SOURCE_ISPDB);
        QCOMPARE(found.provider_name(), "Example Test Mail");
        QCOMPARE(found.settings().imap().host(), "127.0.0.1");
        QCOMPARE(found.settings().imap().port(), m_dovecot.port());
        QCOMPARE(found.settings().imap().security(), v1::MAIL_SECURITY_NONE);
        QCOMPARE(found.settings().imap().username(), "Stefan@Example.test");
        QCOMPARE(found.settings().imap().auth(), v1::MAIL_AUTH_METHOD_PASSWORD);
        QCOMPARE(found.settings().smtp().port(), m_smtp.port());
        QVERIFY(!found.app_password_needed());
    }

    void discoverNothing()
    {
        QCOMPARE(discover(QStringLiteral("someone@nothing-here.test")).first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(discover(QStringLiteral("not an address")).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(discover(QStringLiteral("x@")).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void addChecks()
    {
        const int accountsBefore = accounts().accounts_size();
        const int identitiesBefore = identityCount();
        const int transportsBefore = MailTransport::TransportManager::self()->transports().size();

        auto request = addRequest(Stefan, QStringLiteral("wrong"));
        auto [status, account] = add(request);
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAUTHENTICATED);
        QVERIFY2(QString::fromStdString(status.error_message()).contains(QLatin1StringView("127.0.0.1")), status.error_message().c_str());

        // IMAP takes the password, SMTP doesn't (another user there).
        request = addRequest(Anna, Password);
        std::tie(status, account) = add(request);
        QVERIFY2(status.error_code() == grpc::StatusCode::UNAUTHENTICATED, status.error_message().c_str());

        request = addRequest(Stefan, Password);
        request.mutable_settings()->mutable_imap()->set_port(freePort());
        std::tie(status, account) = add(request);
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAVAILABLE);

        request = addRequest(Stefan, Password);
        request.mutable_settings()->mutable_smtp()->set_port(freePort());
        std::tie(status, account) = add(request);
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAVAILABLE);

        // Discovered: wants a browser login; the password is tried anyway
        // (app passwords), and refused: FAILED_PRECONDITION.
        request = addRequest(QStringLiteral("someone@oauth.test"), Password);
        request.clear_settings();
        std::tie(status, account) = add(request);
        QVERIFY2(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION, status.error_message().c_str());

        request = addRequest(Stefan, QString());
        QCOMPARE(add(request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request = addRequest(QStringLiteral("nope"), Password);
        QCOMPARE(add(request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request = addRequest(Stefan, Password);
        request.mutable_settings()->mutable_smtp()->set_host("");
        QCOMPARE(add(request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

        // Nothing was left behind.
        QCOMPARE(accounts().accounts_size(), accountsBefore);
        QCOMPARE(identityCount(), identitiesBefore);
        QCOMPARE(MailTransport::TransportManager::self()->transports().size(), transportsBefore);
    }

    void addMailAccount()
    {
        auto request = addRequest(Stefan, Password);
        request.set_name("Test mail");
        const auto [status, account] = add(request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(account.type(), v1::ACCOUNT_TYPE_IMAP);
        QCOMPARE(account.name(), "Test mail");
        QCOMPARE(account.email_address(), Stefan.toStdString());
        QCOMPARE(account.sender_name(), "Stefan Test");
        m_accountId = account.id();

        // Listed with its address.
        QTRY_VERIFY_WITH_TIMEOUT([this] {
            const auto list = accounts();
            for (const auto &a : list.accounts()) {
                if (a.id() == m_accountId) {
                    return a.email_address() == Stefan.toStdString() && a.sender_name() == "Stefan Test" && a.type() == v1::ACCOUNT_TYPE_IMAP;
                }
            }
            return false;
        }(), 10000);

        // Its passwords are where the resource and MailTransport look.
        QVERIFY(secretRead(mailaccounts::ImapSecretService, QString::fromStdString(m_accountId)).ok());
        const auto identity = mailaccounts::resourceIdentity(QString::fromStdString(m_accountId));
        QVERIFY(identity);
        const auto &id = KIdentityManagementCore::IdentityManager::self()->identityForUoid(*identity);
        QCOMPARE(id.primaryEmailAddress(), Stefan);
        auto *transport = MailTransport::TransportManager::self()->transportById(id.transport().toInt(), false);
        QVERIFY(transport);
        QCOMPARE(transport->host(), QStringLiteral("127.0.0.1"));
        QCOMPARE(int(transport->port()), int(m_smtp.port()));
        QVERIFY(transport->requiresAuthentication());
        QCOMPARE(transport->userName(), Stefan);
        QVERIFY(secretRead(mailaccounts::TransportSecretService, QString::number(transport->id())).ok());
        // The first identity with an address sends mail that isn't from an
        // account.
        QCOMPARE(KIdentityManagementCore::IdentityManager::self()->defaultIdentity().uoid(), *identity);
    }

    void readMail()
    {
        // The first sync: the folders, with the server's roles, and the
        // inbox's mail.
        const bool synced = QTest::qWaitFor([this] {
            const auto inbox = folder(m_accountId, v1::MAIL_FOLDER_ROLE_INBOX);
            return inbox && inbox->total_count() == 6;
        }, SyncTimeoutMs);
        if (!synced) {
            QStringList seen;
            for (const auto &f : folders({})) {
                seen << QStringLiteral("%1 %2 %6 role %3: %4/%5").arg(QString::fromStdString(f.id()), QString::fromStdString(f.name())).arg(f.role()).arg(f.unread_count()).arg(f.total_count()).arg(QString::fromStdString(f.account_id()));
            }
            const auto list = accounts();
            for (const auto &a : list.accounts()) {
                if (a.id() == m_accountId) {
                    seen << QStringLiteral("account: online %1 state %2 status '%3' error '%4'")
                                .arg(a.online())
                                .arg(a.state())
                                .arg(QString::fromStdString(a.status_message()), QString::fromStdString(a.last_error()));
                }
            }
            if (const auto inbox = folder(m_accountId, v1::MAIL_FOLDER_ROLE_INBOX)) {
                auto *fetch = new Akonadi::ItemFetchJob(Akonadi::Collection(QString::fromStdString(inbox->id()).toLongLong()));
                fetch->fetchScope().setCacheOnly(true);
                if (fetch->exec()) {
                    seen << QStringLiteral("Akonadi has %1 items").arg(fetch->items().size());
                    for (const auto &item : fetch->items()) {
                        seen << QStringLiteral("item %1 rid %2 gid %3 flags %4").arg(item.id()).arg(item.remoteId(), item.gid(), QString::fromLatin1(item.flags().values().join(',')));
                    }
                } else {
                    seen << QStringLiteral("item fetch failed: ") + fetch->errorString();
                }
            }
            QFAIL(qPrintable(QStringLiteral("Inbox not synced: ") + seen.join(QStringLiteral("; "))));
        }
        QVERIFY(folder(m_accountId, v1::MAIL_FOLDER_ROLE_SENT));
        QVERIFY(folder(m_accountId, v1::MAIL_FOLDER_ROLE_TRASH));
        QVERIFY(folder(m_accountId, v1::MAIL_FOLDER_ROLE_DRAFTS));
        const auto inbox = *folder(m_accountId, v1::MAIL_FOLDER_ROLE_INBOX);
        QCOMPARE(inbox.unread_count(), 2);

        v1::ListMessagesRequest list;
        list.set_folder_id(inbox.id());
        list.set_page_size(10);
        const auto [status, page] = call(m_bridge.mail.get(), &Mail::ListMessages, list);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(page.messages_size(), 6);
        std::string tripId;
        for (const auto &m : page.messages()) {
            if (m.subject() == "Road trip plans") {
                tripId = m.id();
            }
        }
        QVERIFY2(!tripId.empty(), [&page] {
            QStringList all;
            for (const auto &m : page.messages()) {
                all << QStringLiteral("%1 '%2' from %3").arg(QString::fromStdString(m.id()), QString::fromStdString(m.subject()), QString::fromStdString(m.from().email()));
            }
            return qPrintable(all.join(QStringLiteral("; ")));
        }());

        // The body comes from the server (only headers were synced).
        v1::GetMessageRequest get;
        get.set_message_id(tripId);
        get.set_mark_seen(true);
        const auto [getStatus, message] = call(m_bridge.mail.get(), &Mail::GetMessageHtml, get);
        QVERIFY2(getStatus.ok(), getStatus.error_message().c_str());
        QCOMPARE(message.message().text(), "Leaving Saturday at 8. Bring the cooler.");
        QCOMPARE(message.html(), "<p>Leaving <b>Saturday</b> at 8. Bring the cooler.</p>");
        // Read on the server too.
        QTRY_COMPARE_WITH_TIMEOUT(folder(m_accountId, v1::MAIL_FOLDER_ROLE_INBOX)->unread_count(), 1, 20000);

        // On-demand GetAttachment over real IMAP: "Insurance documents" only has
        // headers cached in Akonadi so far; GetAttachment must fetch the full MIME
        // body from Dovecot and decode policy.pdf without marking it seen.
        std::string insuranceId;
        for (const auto &m : page.messages()) {
            if (m.subject() == "Insurance documents") {
                insuranceId = m.id();
            }
        }
        QVERIFY(!insuranceId.empty());
        v1::GetAttachmentRequest attReq;
        attReq.set_message_id(insuranceId);
        attReq.set_index(0);
        const auto [attStatus, att] = call(m_bridge.mail.get(), &Mail::GetAttachment, attReq);
        QVERIFY2(attStatus.ok(), attStatus.error_message().c_str());
        QCOMPARE(att.filename(), "policy.pdf");
        QCOMPARE(att.mime_type(), "application/pdf");
        QCOMPARE(static_cast<int>(att.data().size()), 82);
        QVERIFY(QByteArray::fromStdString(att.data()).startsWith("%PDF-"));
    }

    void sendMail()
    {
        v1::SendMessageRequest request;
        request.set_account_id(m_accountId);
        auto *to = request.add_to();
        to->set_name("Anna");
        to->set_email(Anna.toStdString());
        request.set_subject("From the car");
        request.set_text("On my way.");
        const auto [status, response] = call(m_bridge.mail.get(), &Mail::SendMessage, request);
        QVERIFY2(status.ok(), status.error_message().c_str());

        // Through the account's SMTP server (with its login), from its
        // identity.
        QTRY_COMPARE_WITH_TIMEOUT(m_smtp.messages().size(), 1, 30000);
        const QString sent = m_smtp.messages().constFirst();
        QVERIFY2(sent.contains(QStringLiteral("From: Stefan Test <%1>").arg(Stefan)), qPrintable(sent));
        QVERIFY2(sent.contains(QLatin1StringView("Subject: From the car")), qPrintable(sent));
        // A copy in the account's sent folder, on the server.
        QTRY_COMPARE_WITH_TIMEOUT(m_dovecot.count(Stefan, QStringLiteral(".Sent")), 1, 30000);
    }

    void sendAndReadBackAttachmentsOverImapAndSmtp()
    {
        QByteArray binaryPayload;
        binaryPayload.reserve(4096);
        for (int i = 0; i < 4096; ++i) {
            binaryPayload.append(static_cast<char>((i * 31) & 0xFF));
        }
        const QByteArray textPayload("Meet at the north trailhead at 08:30.\n");

        v1::SendMessageRequest request;
        request.set_account_id(m_accountId);
        auto *to = request.add_to();
        to->set_name("Anna");
        to->set_email(Anna.toStdString());
        request.set_subject("Trailhead photo");
        request.set_text("See attached map and note.");
        auto *att0 = request.add_attachments();
        att0->set_filename("note.txt");
        att0->set_mime_type("text/plain");
        att0->set_data(textPayload.constData(), static_cast<size_t>(textPayload.size()));
        auto *att1 = request.add_attachments();
        att1->set_filename("map.jpg");
        att1->set_mime_type("image/jpeg");
        att1->set_data(binaryPayload.constData(), static_cast<size_t>(binaryPayload.size()));

        const auto [status, response] = call(m_bridge.mail.get(), &Mail::SendMessage, request);
        QVERIFY2(status.ok(), status.error_message().c_str());

        // 1. Authenticated SMTP server received a valid multipart/mixed message
        //    whose decoded attachment bytes match what we sent.
        QTRY_COMPARE_WITH_TIMEOUT(m_smtp.rawMessages().size(), 2, 30000);
        QByteArray receivedWire;
        for (const QByteArray &raw : m_smtp.rawMessages()) {
            if (raw.contains("Subject: Trailhead photo")) {
                receivedWire = raw;
            }
        }
        QVERIFY(!receivedWire.isEmpty());
        auto parsed = std::make_shared<KMime::Message>();
        parsed->setContent(KMime::CRLFtoLF(receivedWire));
        parsed->parse();
        QCOMPARE(mailtext::bodyText(*parsed).text, QStringLiteral("See attached map and note."));
        v1::AttachmentData wireAtt0;
        v1::AttachmentData wireAtt1;
        QVERIFY(mailtext::extractAttachment(*parsed, 0, &wireAtt0));
        QVERIFY(mailtext::extractAttachment(*parsed, 1, &wireAtt1));
        QCOMPARE(wireAtt0.filename(), "note.txt");
        QCOMPARE(wireAtt0.mime_type(), "text/plain");
        QCOMPARE(QByteArray::fromStdString(wireAtt0.data()), textPayload);
        QCOMPARE(wireAtt1.filename(), "map.jpg");
        QCOMPARE(wireAtt1.mime_type(), "image/jpeg");
        QCOMPARE(QByteArray::fromStdString(wireAtt1.data()), binaryPayload);

        // 2. Akonadi APPENDed the copy to Dovecot's .Sent mailbox, and we can
        //    list it and download both attachments back through GetAttachment.
        QTRY_COMPARE_WITH_TIMEOUT(m_dovecot.count(Stefan, QStringLiteral(".Sent")), 2, 30000);
        const auto sentFolder = folder(m_accountId, v1::MAIL_FOLDER_ROLE_SENT);
        QVERIFY(sentFolder);
        std::string sentId;
        QTRY_VERIFY_WITH_TIMEOUT(([this, &sentFolder, &sentId] {
            v1::ListMessagesRequest listReq;
            listReq.set_folder_id(sentFolder->id());
            listReq.set_page_size(20);
            const auto [st, page] = call(m_bridge.mail.get(), &Mail::ListMessages, listReq);
            if (!st.ok()) {
                return false;
            }
            for (const auto &m : page.messages()) {
                if (m.subject() == "Trailhead photo") {
                    sentId = m.id();
                    return true;
                }
            }
            return false;
        }()), 20000);

        v1::GetMessageRequest getReq;
        getReq.set_message_id(sentId);
        const auto [getSt, sentMsg] = call(m_bridge.mail.get(), &Mail::GetMessage, getReq);
        QVERIFY2(getSt.ok(), getSt.error_message().c_str());
        QVERIFY(sentMsg.summary().has_attachments());
        QCOMPARE(sentMsg.attachments_size(), 2);
        QCOMPARE(sentMsg.attachments(0).filename(), "note.txt");
        QCOMPARE(sentMsg.attachments(1).filename(), "map.jpg");
        QCOMPARE(sentMsg.attachments(1).size_bytes(), binaryPayload.size());

        v1::GetAttachmentRequest dlReq;
        dlReq.set_message_id(sentId);
        dlReq.set_index(1);
        const auto [dlSt, dlAtt] = call(m_bridge.mail.get(), &Mail::GetAttachment, dlReq);
        QVERIFY2(dlSt.ok(), dlSt.error_message().c_str());
        QCOMPARE(dlAtt.filename(), "map.jpg");
        QCOMPARE(dlAtt.mime_type(), "image/jpeg");
        QCOMPARE(QByteArray::fromStdString(dlAtt.data()), binaryPayload);
    }

    void addDiscovered()
    {
        // Anna: the servers from the ISPDB. Her SMTP login fails (the
        // server only knows Stefan), so this checks discovery reached the
        // login checks.
        auto request = addRequest(Anna, Password);
        request.clear_settings();
        QCOMPARE(add(request).first.error_code(), grpc::StatusCode::UNAUTHENTICATED);
    }

    void removeMailAccount()
    {
        const QString id = QString::fromStdString(m_accountId);
        const auto identity = mailaccounts::resourceIdentity(id);
        QVERIFY(identity);
        const int transportId = KIdentityManagementCore::IdentityManager::self()->identityForUoid(*identity).transport().toInt();
        const int identitiesBefore = identityCount();

        v1::RemoveAccountRequest request;
        request.set_account_id(m_accountId);
        const auto status = call(m_bridge.accounts.get(), &Accounts::RemoveAccount, request).first;
        QVERIFY2(status.ok(), status.error_message().c_str());

        const auto list = accounts();
        for (const auto &a : list.accounts()) {
            QVERIFY(a.id() != m_accountId);
        }
        QVERIFY(KIdentityManagementCore::IdentityManager::self()->identityForUoid(*identity).isNull());
        QCOMPARE(identityCount(), identitiesBefore - 1);
        QVERIFY(!MailTransport::TransportManager::self()->transportById(transportId, false));
        QCOMPARE(secretRead(mailaccounts::ImapSecretService, id).error_code(), grpc::StatusCode::NOT_FOUND);
        QTRY_COMPARE_WITH_TIMEOUT(secretRead(mailaccounts::TransportSecretService, QString::number(transportId)).error_code(),
                                  grpc::StatusCode::NOT_FOUND,
                                  10000);
        // The mail stays on the server.
        QCOMPARE(m_dovecot.count(Stefan, QString()), 6);
    }
};

QTEST_MAIN(MailAccountsTest)
#include "mailaccounts_test.moc"
