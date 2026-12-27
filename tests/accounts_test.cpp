// Accounts and logins over real gRPC, against an isolated Akonadi
// (akonaditest): the password store, CalDAV accounts against a local
// Radicale, and the parts of a Google login that don't need Google. The
// slots run in order and build on each other.

#include "resources.h"
#include "secrets.h"
#include "testbridge.h"

#include <Akonadi/AgentManager>

#include <QDBusInterface>
#include <QDBusReply>
#include <QDir>
#include <QDirIterator>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QUrlQuery>

using namespace e39pim;
using namespace e39pim::test;
using Accounts = v1::AccountService::Stub;
using Auth = v1::AuthService::Stub;
using Calendars = v1::CalendarService::Stub;

namespace {

constexpr int SyncTimeoutMs = 60000;
const QString RadicaleUser = QStringLiteral("test");
const QString RadicalePassword = QStringLiteral("secret");

// A CalDAV server for the tests: Radicale on a free port, with one user and
// one calendar ("cal1").
class Radicale
{
public:
    bool start()
    {
        if (!m_dir.isValid()) {
            return false;
        }
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost)) {
            return false;
        }
        m_port = probe.serverPort();
        probe.close();

        QFile users(m_dir.filePath(QStringLiteral("users")));
        QFile config(m_dir.filePath(QStringLiteral("config")));
        if (!users.open(QIODevice::WriteOnly) || !config.open(QIODevice::WriteOnly)) {
            return false;
        }
        users.write((RadicaleUser + u':' + RadicalePassword + u'\n').toUtf8());
        config.write(QStringLiteral("[server]\nhosts = 127.0.0.1:%1\n"
                                    "[auth]\ntype = htpasswd\nhtpasswd_filename = %2\nhtpasswd_encryption = plain\n"
                                    "[storage]\nfilesystem_folder = %3\n"
                                    "[rights]\ntype = owner_only\n")
                         .arg(m_port)
                         .arg(users.fileName(), storage())
                         .toUtf8());
        users.close();
        config.close();

        m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_process.start(QStringLiteral("radicale"), {QStringLiteral("--config"), config.fileName()});
        if (!m_process.waitForStarted()) {
            qWarning() << "radicale didn't start:" << m_process.errorString();
            return false;
        }
        // Up once it answers; then the calendar, and an address book with
        // one contact (extended MKCOL, RFC 5689).
        if (!QTest::qWaitFor([this] { return request("MKCALENDAR", QStringLiteral("/test/cal1/")) == 201; }, 15000)) {
            return false;
        }
        const int book = request("MKCOL", QStringLiteral("/test/contacts1/"),
                                 R"(<?xml version="1.0" encoding="utf-8"?>
<D:mkcol xmlns:D="DAV:" xmlns:C="urn:ietf:params:xml:ns:carddav"><D:set><D:prop>
<D:resourcetype><D:collection/><C:addressbook/></D:resourcetype><D:displayname>Server contacts</D:displayname>
</D:prop></D:set></D:mkcol>)",
                                 "application/xml; charset=utf-8");
        const int card = request("PUT", QStringLiteral("/test/contacts1/server-anna.vcf"),
                                 "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:server-anna\r\nN:Server;Anna;;;\r\nFN:Anna Server\r\n"
                                 "TEL;TYPE=CELL:+1 780 555 0161\r\nEND:VCARD\r\n",
                                 "text/vcard; charset=utf-8");
        if (book != 201 || card != 201) {
            qWarning() << "Radicale address book:" << book << card;
            return false;
        }
        return true;
    }

    ~Radicale()
    {
        m_process.terminate();
        m_process.waitForFinished(5000);
    }

    QString url() const
    {
        return QStringLiteral("http://127.0.0.1:%1/").arg(m_port);
    }

    QString storage() const
    {
        return m_dir.filePath(QStringLiteral("storage"));
    }

    // The events stored in cal1 (iCalendar text of each).
    QStringList calendarFiles() const
    {
        QStringList result;
        QDirIterator it(storage() + QStringLiteral("/collection-root/test/cal1"), {QStringLiteral("*.ics")}, QDir::Files);
        while (it.hasNext()) {
            QFile f(it.next());
            if (f.open(QIODevice::ReadOnly)) {
                result << QString::fromUtf8(f.readAll());
            }
        }
        return result;
    }

    // The contacts stored in contacts1 (vCard text of each).
    QStringList contactFiles() const
    {
        QStringList result;
        QDirIterator it(storage() + QStringLiteral("/collection-root/test/contacts1"), {QStringLiteral("*.vcf")}, QDir::Files);
        while (it.hasNext()) {
            QFile f(it.next());
            if (f.open(QIODevice::ReadOnly)) {
                result << QString::fromUtf8(f.readAll());
            }
        }
        return result;
    }

    // HTTP status of `verb` on `path`, as the test user; 0 if no answer.
    int request(const QByteArray &verb, const QString &path, const QByteArray &body = {}, const QByteArray &contentType = {})
    {
        QNetworkRequest request(QUrl(url() + path.mid(1)));
        request.setRawHeader("Authorization", "Basic " + (RadicaleUser + u':' + RadicalePassword).toUtf8().toBase64());
        if (!contentType.isEmpty()) {
            request.setRawHeader("Content-Type", contentType);
        }
        QNetworkReply *reply = m_network.sendCustomRequest(request, verb, body);
        QSignalSpy finished(reply, &QNetworkReply::finished);
        finished.wait(5000);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();
        return status;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    QNetworkAccessManager m_network;
    quint16 m_port = 0;
};

grpc::Status secretRead(const QString &service, const QString &key, QByteArray *data = nullptr)
{
    std::optional<grpc::Status> result;
    secrets::read(service, key, [&](grpc::Status status, const QByteArray &d) {
        result = status;
        if (data) {
            *data = d;
        }
    });
    QTest::qWaitFor([&] { return result.has_value(); }, 10000);
    return result.value_or(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "no answer"));
}

grpc::Status waitFor(const std::function<void(secrets::Done)> &f)
{
    std::optional<grpc::Status> result;
    f([&](grpc::Status status) {
        result = status;
    });
    QTest::qWaitFor([&] { return result.has_value(); }, 40000);
    return result.value_or(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "no answer"));
}

// HTTP GET, as a browser following a redirect would; the status code.
int httpGet(const QString &url)
{
    QNetworkAccessManager network;
    QNetworkReply *reply = network.get(QNetworkRequest(QUrl(url)));
    QSignalSpy finished(reply, &QNetworkReply::finished);
    finished.wait(10000);
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();
    return status;
}

} // namespace

class AccountsTest : public QObject
{
    Q_OBJECT

private:
    TestBridge m_bridge;
    Radicale m_radicale;
    std::unique_ptr<StreamReader<v1::AuthEvent>> m_authEvents;
    std::string m_davId;
    std::string m_googleId;

    std::optional<v1::Account> account(const std::string &id)
    {
        const auto [status, response] = call(m_bridge.accounts.get(), &Accounts::ListAccounts, v1::ListAccountsRequest());
        for (const auto &a : response.accounts()) {
            if (a.id() == id) {
                return a;
            }
        }
        return std::nullopt;
    }

    std::optional<v1::Calendar> calendarOf(const std::string &accountId)
    {
        const auto [status, response] = call(m_bridge.calendars.get(), &Calendars::ListCalendars, v1::ListCalendarsRequest());
        for (const auto &c : response.calendars()) {
            if (c.account_id() == accountId && c.has_events()) {
                return c;
            }
        }
        return std::nullopt;
    }

    std::pair<grpc::Status, v1::Account> addDav(const QString &url, const QString &user, const QString &password, const QString &name = {})
    {
        v1::AddCalDavAccountRequest request;
        request.set_name(name.toStdString());
        request.set_url(url.toStdString());
        request.set_username(user.toStdString());
        request.set_password(password.toStdString());
        return call(m_bridge.accounts.get(), &Accounts::AddCalDavAccount, request);
    }

    grpc::Status remove(const std::string &id)
    {
        v1::RemoveAccountRequest request;
        request.set_account_id(id);
        return call(m_bridge.accounts.get(), &Accounts::RemoveAccount, request).first;
    }

    grpc::Status cancelAuth(const std::string &id)
    {
        v1::CancelAuthRequest request;
        request.set_id(id);
        return call(m_bridge.auth.get(), &Auth::CancelAuth, request).first;
    }

    std::optional<v1::AuthEvent> waitForAuthEvent(const std::function<bool(const v1::AuthEvent &)> &matches, int timeoutMs = 10000)
    {
        return m_authEvents->waitFor(matches, timeoutMs);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_bridge.start(QStringLiteral("Accounts test calendar")));
        QVERIFY(m_radicale.start());
        m_authEvents = std::make_unique<StreamReader<v1::AuthEvent>>([this](grpc::ClientContext *context) {
            return m_bridge.auth->WatchAuthRequests(context, {});
        });
    }

    void cleanupTestCase()
    {
        m_authEvents.reset();
        QVERIFY(m_bridge.stop());
    }

    void passwordStore()
    {
        const QString service = QStringLiteral("e39pim test");
        QVERIFY(waitFor([&](auto done) { secrets::writeText(service, QStringLiteral("text"), QStringLiteral("pässword"), done); }).ok());
        QByteArray data;
        QVERIFY(secretRead(service, QStringLiteral("text"), &data).ok());
        QCOMPARE(QString::fromUtf8(data), QStringLiteral("pässword"));
        // Overwriting replaces it.
        QVERIFY(waitFor([&](auto done) { secrets::writeText(service, QStringLiteral("text"), QStringLiteral("second"), done); }).ok());
        QVERIFY(secretRead(service, QStringLiteral("text"), &data).ok());
        QCOMPARE(QString::fromUtf8(data), QStringLiteral("second"));

        const QByteArray binary("\x00\x01\xff binary", 10);
        QVERIFY(waitFor([&](auto done) { secrets::writeBinary(service, QStringLiteral("binary"), binary, done); }).ok());
        QVERIFY(secretRead(service, QStringLiteral("binary"), &data).ok());
        QCOMPARE(data, binary);

        QVERIFY(waitFor([&](auto done) { secrets::remove(service, QStringLiteral("text"), done); }).ok());
        QCOMPARE(secretRead(service, QStringLiteral("text")).error_code(), grpc::StatusCode::NOT_FOUND);
        // Missing entries are fine to remove.
        QVERIFY(waitFor([&](auto done) { secrets::remove(service, QStringLiteral("text"), done); }).ok());
        QVERIFY(waitFor([&](auto done) { secrets::remove(service, QStringLiteral("binary"), done); }).ok());
    }

    void listAccounts()
    {
        const std::string id = m_bridge.resource.identifier().toStdString();
        QTRY_VERIFY_WITH_TIMEOUT(account(id) && account(id)->state() == v1::ACCOUNT_STATE_IDLE, SyncTimeoutMs);
        const auto a = *account(id);
        QCOMPARE(a.type(), v1::ACCOUNT_TYPE_ICAL_FILE);
        QCOMPARE(a.type_name(), "akonadi_ical_resource");
        QCOMPARE(a.name(), "Accounts test calendar");
        QVERIFY(a.online());
        QVERIFY(!a.needs_login());
        QCOMPARE(a.progress_percent(), 0);
    }

    void watchAccounts()
    {
        const std::string id = m_bridge.resource.identifier().toStdString();
        StreamReader<v1::ListAccountsResponse> watch([this](grpc::ClientContext *context) {
            return m_bridge.accounts->WatchAccounts(context, {});
        });
        auto onlineIs = [&id](bool online) {
            return [&id, online](const v1::ListAccountsResponse &list) {
                for (const auto &a : list.accounts()) {
                    if (a.id() == id) {
                        return a.online() == online;
                    }
                }
                return false;
            };
        };
        QVERIFY(watch.waitFor(onlineIs(true)));

        v1::SetAccountOnlineRequest request;
        request.set_account_id(id);
        request.set_online(false);
        auto [status, response] = call(m_bridge.accounts.get(), &Accounts::SetAccountOnline, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!response.online());
        QCOMPARE(response.state(), v1::ACCOUNT_STATE_OFFLINE);
        QVERIFY(watch.waitFor(onlineIs(false)));

        const qsizetype seen = watch.messages().size();
        request.set_online(true);
        std::tie(status, response) = call(m_bridge.accounts.get(), &Accounts::SetAccountOnline, request);
        QVERIFY(status.ok());
        QVERIFY(response.online());
        QVERIFY(watch.waitFor(onlineIs(true), 10000, seen));

        request.set_account_id("no_such_account");
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::SetAccountOnline, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void addCalDavAccountChecks()
    {
        const QString url = m_radicale.url();
        QCOMPARE(addDav(QStringLiteral("ftp://example.com/"), RadicaleUser, RadicalePassword).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(addDav(QStringLiteral("not a url"), RadicaleUser, RadicalePassword).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(addDav(url, QString(), RadicalePassword).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(addDav(url, RadicaleUser, QString()).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        // Nothing was created.
        const auto [status, list] = call(m_bridge.accounts.get(), &Accounts::ListAccounts, v1::ListAccountsRequest());
        for (const auto &a : list.accounts()) {
            QVERIFY(a.type() != v1::ACCOUNT_TYPE_CALDAV);
        }
    }

    void calDavAccount()
    {
        const auto [status, added] = addDav(m_radicale.url(), RadicaleUser, RadicalePassword, QStringLiteral("Radicale"));
        QVERIFY2(status.ok(), status.error_message().c_str());
        m_davId = added.id();
        QCOMPARE(added.type(), v1::ACCOUNT_TYPE_CALDAV);
        QCOMPARE(added.type_name(), "akonadi_davgroupware_resource");
        QCOMPARE(added.name(), "Radicale");
        QVERIFY(added.online());
        QCOMPARE(added.state(), v1::ACCOUNT_STATE_SYNCING);
        QVERIFY2(added.last_error().empty(), added.last_error().c_str());
        QVERIFY(!added.contacts_enabled());

        // Stored the way the resource reads them.
        const auto instance = Akonadi::AgentManager::self()->instance(QString::fromStdString(m_davId));
        QByteArray password;
        QVERIFY(secretRead(secrets::DavService, secrets::davPasswordKey(instance.identifier()), &password).ok());
        QCOMPARE(QString::fromUtf8(password), RadicalePassword);
        QCOMPARE(resourceSetting(instance, QStringLiteral("defaultUsername")).toString(), RadicaleUser);
        QCOMPARE(resourceSetting(instance, QStringLiteral("remoteUrls")).toStringList(), QStringList{QStringLiteral("$default$|CalDav|") + m_radicale.url()});
        QCOMPARE(resourceSetting(instance, QStringLiteral("settingsVersion")).toInt(), 3);

        // It finds the server's calendar.
        QTRY_VERIFY_WITH_TIMEOUT(calendarOf(m_davId).has_value(), SyncTimeoutMs);
        const auto calendar = *calendarOf(m_davId);
        // Radicale gives it no display name: the resource names it by path.
        QVERIFY2(QString::fromStdString(calendar.name()).endsWith(QLatin1StringView("cal1")), calendar.name().c_str());
        QVERIFY(!calendar.read_only());
        QVERIFY(calendar.supports_attachments());
        QTRY_COMPARE_WITH_TIMEOUT(account(m_davId)->state(), v1::ACCOUNT_STATE_IDLE, SyncTimeoutMs);

        // An event with an inline binary attachment made through the bridge reaches Radicale over CalDAV.
        const QByteArray flyerBytes("\xFF\xD8\xFF\xE0\x00\x10JFIF-RADICALE\xFF\xD9", 21);
        v1::CreateEventRequest create;
        create.set_calendar_id(calendar.id());
        auto *event = create.mutable_event();
        event->set_summary("Radicale event");
        *event->mutable_start() = ts("2026-11-20T17:00:00");
        *event->mutable_end() = ts("2026-11-20T18:00:00");
        event->set_time_zone("Europe/Berlin");
        auto *att = create.add_attachments();
        att->set_filename("flyer.jpg");
        att->set_mime_type("image/jpeg");
        att->set_data(flyerBytes.constData(), static_cast<size_t>(flyerBytes.size()));
        const auto created = call(m_bridge.calendars.get(), &Calendars::CreateEvent, create);
        QVERIFY2(created.first.ok(), created.first.error_message().c_str());
        QCOMPARE(created.second.attachments_size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(([this] {
            const QString allIcs = m_radicale.calendarFiles().join(QString());
            return allIcs.contains(QLatin1StringView("SUMMARY:Radicale event"))
                && allIcs.contains(QLatin1StringView("ATTACH"))
                && allIcs.contains(QLatin1StringView("BASE64"));
        }()), SyncTimeoutMs);
        v1::GetEventAttachmentRequest dlReq;
        dlReq.set_event_id(created.second.event_id());
        dlReq.set_index(0);
        const auto [dlSt, dlAtt] = call(m_bridge.calendars.get(), &Calendars::GetEventAttachment, dlReq);
        QVERIFY2(dlSt.ok(), dlSt.error_message().c_str());
        QCOMPARE(dlAtt.filename(), "flyer.jpg");
        QCOMPARE(dlAtt.mime_type(), "image/jpeg");
        QCOMPARE(QByteArray::fromStdString(dlAtt.data()), flyerBytes);

        // The settings survive a restart (an old settingsVersion would make
        // the resource rewrite them).
        QVERIFY(waitFor([&](auto done) { restartResource(instance, done); }).ok());
        QTRY_VERIFY_WITH_TIMEOUT(resourceSetting(instance, QStringLiteral("defaultUsername")).toString() == RadicaleUser, 20000);
        QCOMPARE(resourceSetting(instance, QStringLiteral("settingsVersion")).toInt(), 3);
        // So does its name.
        QTRY_COMPARE_WITH_TIMEOUT(account(m_davId)->name(), "Radicale", 10000);
    }

    // Time zones without transitions since 1970 (America/Regina, Phoenix,
    // Asia/Tokyo): Qt reports none, and unpatched KCalendarCore then writes
    // a VTIMEZONE with no STANDARD/DAYLIGHT, which strict servers
    // (Radicale) refuse (container/patches).
    void calDavZoneWithoutTransitions()
    {
        const auto calendar = *calendarOf(m_davId);
        v1::CreateEventRequest create;
        create.set_calendar_id(calendar.id());
        auto *event = create.mutable_event();
        event->set_summary("Regina event");
        *event->mutable_start() = ts("2026-11-21T17:00:00");
        *event->mutable_end() = ts("2026-11-21T18:00:00");
        event->set_time_zone("America/Regina");
        const auto created = call(m_bridge.calendars.get(), &Calendars::CreateEvent, create);
        QVERIFY2(created.first.ok(), created.first.error_message().c_str());
        QTRY_VERIFY_WITH_TIMEOUT(m_radicale.calendarFiles().join(QString()).contains(QLatin1StringView("SUMMARY:Regina event")), SyncTimeoutMs);
    }

    void calDavLoginChecked()
    {
        auto [status, added] = addDav(m_radicale.url(), RadicaleUser, QStringLiteral("wrong"), QStringLiteral("Wrong password"));
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAUTHENTICATED);
        qInfo() << "Wrong password:" << status.error_message().c_str();

        QTcpServer closed;
        QVERIFY(closed.listen(QHostAddress::LocalHost));
        const QString unreachable = QStringLiteral("http://127.0.0.1:%1/").arg(closed.serverPort());
        closed.close();
        std::tie(status, added) = addDav(unreachable, RadicaleUser, RadicalePassword);
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAVAILABLE);
        qInfo() << "Unreachable:" << status.error_message().c_str();

        // Cross-origin redirect must not forward Basic credentials.
        QTcpServer trap;
        QVERIFY(trap.listen(QHostAddress::LocalHost));
        bool trapHit = false;
        connect(&trap, &QTcpServer::newConnection, &trap, [&] {
            trapHit = true;
            if (auto *s = trap.nextPendingConnection()) {
                s->close();
                s->deleteLater();
            }
        });
        QTcpServer redirector;
        QVERIFY(redirector.listen(QHostAddress::LocalHost));
        connect(&redirector, &QTcpServer::newConnection, &redirector, [&] {
            auto *s = redirector.nextPendingConnection();
            auto replied = std::make_shared<bool>(false);
            connect(s, &QTcpSocket::readyRead, s, [s, &trap, replied] {
                if (*replied) {
                    return;
                }
                *replied = true;
                const QByteArray req = s->readAll();
                if (req.startsWith("PROPFIND /offhost")) {
                    s->write(QStringLiteral("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%1/steal\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                                 .arg(trap.serverPort())
                                 .toLatin1());
                } else if (req.startsWith("PROPFIND /samehost")) {
                    s->write("HTTP/1.1 302 Found\r\nLocation: /target\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                } else {
                    s->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                }
                s->disconnectFromHost();
            });
            connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        });
        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(redirector.serverPort());
        std::tie(status, added) = addDav(base + QStringLiteral("/offhost"), RadicaleUser, RadicalePassword);
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAVAILABLE);
        QVERIFY(!trapHit);

        // Same-origin redirect is followed and still checks the password.
        std::tie(status, added) = addDav(base + QStringLiteral("/samehost"), RadicaleUser, QStringLiteral("wrong"));
        QCOMPARE(status.error_code(), grpc::StatusCode::UNAUTHENTICATED);

        // Loopback check used by GrpcServer::start() to warn on network binds.
        QVERIFY(isLoopbackListenAddress(QStringLiteral("127.0.0.1:50052")));
        QVERIFY(isLoopbackListenAddress(QStringLiteral("localhost:50052")));
        QVERIFY(isLoopbackListenAddress(QStringLiteral("[::1]:50052")));
        QVERIFY(isLoopbackListenAddress(QStringLiteral("unix:/tmp/e39pim.sock")));
        QVERIFY(isLoopbackListenAddress(QStringLiteral("ipv4:127.0.0.1:50052")));
        QVERIFY(isLoopbackListenAddress(QStringLiteral("ipv6:[::1]:50052")));
        QVERIFY(!isLoopbackListenAddress(QStringLiteral("0.0.0.0:50052")));
        QVERIFY(!isLoopbackListenAddress(QStringLiteral("[::]:50052")));
        QVERIFY(!isLoopbackListenAddress(QStringLiteral(":50052")));
        QVERIFY(!isLoopbackListenAddress(QStringLiteral("192.168.1.5:50052")));
        QVERIFY(!isLoopbackListenAddress(QStringLiteral("example.com:50052")));

        // Nothing was created.
        const auto [listed, list] = call(m_bridge.accounts.get(), &Accounts::ListAccounts, v1::ListAccountsRequest());
        int dav = 0;
        for (const auto &a : list.accounts()) {
            dav += a.type() == v1::ACCOUNT_TYPE_CALDAV;
        }
        QCOMPARE(dav, 1);
    }

    // The password changed on the server after the account was added: the
    // account says so (last_error), until a sync goes through again.
    void calDavPasswordChanged()
    {
        const auto instance = Akonadi::AgentManager::self()->instance(QString::fromStdString(m_davId));
        const QString key = secrets::davPasswordKey(instance.identifier());
        v1::SyncNowRequest sync;
        sync.set_account_id(m_davId);

        QVERIFY(waitFor([&](auto done) { secrets::writeText(secrets::DavService, key, QStringLiteral("wrong"), done); }).ok());
        // It caches the password.
        QVERIFY(waitFor([&](auto done) { restartResource(instance, done); }).ok());
        QVERIFY(call(m_bridge.accounts.get(), &Accounts::SyncNow, sync).first.ok());
        // Quickly: no password dialog to wait for (kpasswdserver).
        QTRY_VERIFY_WITH_TIMEOUT(!account(m_davId)->last_error().empty(), 20000);
        qInfo() << "Refused:" << account(m_davId)->state() << account(m_davId)->last_error().c_str();

        QVERIFY(waitFor([&](auto done) { secrets::writeText(secrets::DavService, key, RadicalePassword, done); }).ok());
        QByteArray stored;
        QVERIFY(secretRead(secrets::DavService, key, &stored).ok());
        QCOMPARE(QString::fromUtf8(stored), RadicalePassword);
        // Restarting while it retries the failed sync.
        QVERIFY(waitFor([&](auto done) { restartResource(instance, done); }).ok());
        QVERIFY(call(m_bridge.accounts.get(), &Accounts::SyncNow, sync).first.ok());
        QTRY_VERIFY_WITH_TIMEOUT(account(m_davId)->last_error().empty(), 30000);
        QCOMPARE(account(m_davId)->state(), v1::ACCOUNT_STATE_IDLE);
    }

    // The server's address books (CardDAV), turned on and off for the
    // account.
    void calDavContacts()
    {
        using Contacts = v1::ContactService::Stub;
        auto bookOf = [this](const std::string &accountId) -> std::optional<v1::AddressBook> {
            const auto books = call(m_bridge.contacts.get(), &Contacts::ListAddressBooks, v1::ListAddressBooksRequest()).second;
            for (const auto &b : books.address_books()) {
                if (b.account_id() == accountId) {
                    return b;
                }
            }
            return std::nullopt;
        };
        v1::SetContactsEnabledRequest request;
        request.set_account_id(m_davId);
        request.set_enabled(true);
        auto [status, updated] = call(m_bridge.accounts.get(), &Accounts::SetContactsEnabled, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(updated.contacts_enabled());
        const auto instance = Akonadi::AgentManager::self()->instance(QString::fromStdString(m_davId));
        QCOMPARE(resourceSetting(instance, QStringLiteral("remoteUrls")).toStringList(),
                 (QStringList{QStringLiteral("$default$|CalDav|") + m_radicale.url(), QStringLiteral("$default$|CardDav|") + m_radicale.url()}));
        QTRY_VERIFY_WITH_TIMEOUT(account(m_davId)->contacts_enabled(), 10000);

        // The server's address book and its contact.
        QTRY_VERIFY_WITH_TIMEOUT(bookOf(m_davId) && bookOf(m_davId)->contact_count() == 1, SyncTimeoutMs);
        v1::FindByPhoneNumberRequest find;
        find.set_number("780-555-0161");
        const auto found = call(m_bridge.contacts.get(), &Contacts::FindByPhoneNumber, find).second;
        QCOMPARE(found.matches_size(), 1);
        QCOMPARE(found.matches(0).contact().display_name(), "Anna Server");
        QCOMPARE(found.matches(0).contact().address_book_id(), bookOf(m_davId)->id());

        // A contact made in the car reaches the server.
        v1::CreateContactRequest create;
        create.set_address_book_id(bookOf(m_davId)->id());
        create.mutable_contact()->set_given_name("Bea");
        create.mutable_contact()->set_family_name("Bridge");
        create.mutable_contact()->add_phones()->set_number("+1 780 555 0162");
        const auto [created, bea] = call(m_bridge.contacts.get(), &Contacts::CreateContact, create);
        QVERIFY2(created.ok(), created.error_message().c_str());
        QTRY_VERIFY_WITH_TIMEOUT(m_radicale.contactFiles().join(QString()).contains(QLatin1StringView("Bridge")), SyncTimeoutMs);

        // Off again: gone from the car (the server keeps it).
        request.set_enabled(false);
        std::tie(status, updated) = call(m_bridge.accounts.get(), &Accounts::SetContactsEnabled, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!updated.contacts_enabled());
        QTRY_VERIFY_WITH_TIMEOUT(!bookOf(m_davId), SyncTimeoutMs);
        QCOMPARE(resourceSetting(instance, QStringLiteral("remoteUrls")).toStringList(), QStringList{QStringLiteral("$default$|CalDav|") + m_radicale.url()});
        QVERIFY(!account(m_davId)->contacts_enabled());
        QCOMPARE(m_radicale.request("GET", QStringLiteral("/test/contacts1/server-anna.vcf")), 200);

        // Only for CalDAV accounts.
        request.set_account_id(m_bridge.resource.identifier().toStdString());
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::SetContactsEnabled, request).first.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
        request.set_account_id("nope");
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::SetContactsEnabled, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void removeAccount()
    {
        QVERIFY(!m_davId.empty());
        const QString key = secrets::davPasswordKey(QString::fromStdString(m_davId));
        QVERIFY(remove(m_davId).ok());
        QVERIFY(!account(m_davId));
        QTRY_VERIFY_WITH_TIMEOUT(!calendarOf(m_davId), 10000);
        QCOMPARE(secretRead(secrets::DavService, key).error_code(), grpc::StatusCode::NOT_FOUND);
        // The server keeps its data.
        QVERIFY(m_radicale.calendarFiles().join(QString()).contains(QLatin1StringView("SUMMARY:Radicale event")));

        QCOMPARE(remove(m_davId).error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void syncNow()
    {
        v1::SyncNowRequest request;
        QVERIFY(call(m_bridge.accounts.get(), &Accounts::SyncNow, request).first.ok());
        request.set_account_id(m_bridge.resource.identifier().toStdString());
        QVERIFY(call(m_bridge.accounts.get(), &Accounts::SyncNow, request).first.ok());
        request.set_account_id("no_such_account");
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::SyncNow, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void googleLoginDenied()
    {
        v1::AddGoogleAccountRequest request;
        request.set_login_hint("someone@example.com");
        const auto [status, started] = call(m_bridge.accounts.get(), &Accounts::AddGoogleAccount, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        m_googleId = started.account().id();
        QCOMPARE(started.account().type(), v1::ACCOUNT_TYPE_GOOGLE);
        QVERIFY(started.account().needs_login());
        QVERIFY(started.account().online());
        QVERIFY(!started.auth_request_id().empty());

        const auto opened = waitForAuthEvent([&](const v1::AuthEvent &e) {
            return e.has_opened() && e.opened().id() == started.auth_request_id();
        });
        QVERIFY(opened);
        const auto &page = opened->opened();
        QCOMPARE(page.account_id(), m_googleId);
        QCOMPARE(page.title(), "Log in to Google");
        const QUrl url(QString::fromStdString(page.url()));
        QCOMPARE(url.host(), QStringLiteral("accounts.google.com"));
        const QUrlQuery query(url);
        QCOMPARE(query.queryItemValue(QStringLiteral("client_id")), QLatin1StringView(GoogleLogins::ClientId));
        QCOMPARE(query.queryItemValue(QStringLiteral("login_hint"), QUrl::FullyDecoded), QStringLiteral("someone@example.com"));
        const QString prefix = QString::fromStdString(page.redirect_prefix());
        QVERIFY2(prefix.startsWith(QLatin1StringView("http://127.0.0.1:")) && prefix.endsWith(u'/'), qPrintable(prefix));
        for (const QUrl &scope : secrets::googleScopes()) {
            QVERIFY(query.queryItemValue(QStringLiteral("scope"), QUrl::FullyDecoded).contains(scope.toString()));
        }

        // The user says no: Google redirects with an error.
        QCOMPARE(httpGet(prefix + QStringLiteral("?error=access_denied")), 200);
        const auto finished = waitForAuthEvent([&](const v1::AuthEvent &e) {
            return e.has_finished() && e.finished().id() == started.auth_request_id();
        });
        QVERIFY(finished);
        QVERIFY(!finished->finished().success());
        QCOMPARE(finished->finished().account_id(), m_googleId);
        QCOMPARE(finished->finished().message(), "access_denied");

        // Not logged in.
        QTRY_VERIFY_WITH_TIMEOUT(account(m_googleId) && account(m_googleId)->needs_login(), 20000);
        QVERIFY(!m_bridge.googleLogins->isLoggingIn(QString::fromStdString(m_googleId)));
    }

    void googleLoginCancelled()
    {
        v1::StartLoginRequest request;
        request.set_account_id(m_googleId);
        const auto [status, started] = call(m_bridge.accounts.get(), &Accounts::StartLogin, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(waitForAuthEvent([&](const v1::AuthEvent &e) {
            return e.has_opened() && e.opened().id() == started.auth_request_id();
        }));

        QVERIFY(cancelAuth(started.auth_request_id()).ok());
        const auto finished = waitForAuthEvent([&](const v1::AuthEvent &e) {
            return e.has_finished() && e.finished().id() == started.auth_request_id();
        });
        QVERIFY(finished);
        QVERIFY(!finished->finished().success());
        QCOMPARE(finished->finished().message(), "Cancelled");
        QVERIFY(!m_bridge.googleLogins->isLoggingIn(QString::fromStdString(m_googleId)));
        QCOMPARE(cancelAuth(started.auth_request_id()).error_code(), grpc::StatusCode::NOT_FOUND);

        // A new login replaces a running one.
        const auto first = call(m_bridge.accounts.get(), &Accounts::StartLogin, request).second;
        const auto second = call(m_bridge.accounts.get(), &Accounts::StartLogin, request).second;
        QVERIFY(waitForAuthEvent([&](const v1::AuthEvent &e) {
            return e.has_finished() && e.finished().id() == first.auth_request_id() && !e.finished().success();
        }));
        QVERIFY(cancelAuth(second.auth_request_id()).ok());
    }

    void startLoginChecks()
    {
        v1::StartLoginRequest request;
        request.set_account_id(m_bridge.resource.identifier().toStdString());
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::StartLogin, request).first.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
        request.set_account_id("no_such_account");
        QCOMPARE(call(m_bridge.accounts.get(), &Accounts::StartLogin, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    // What a successful login stores is read back by the resource: catches
    // changes to kdepim-runtime's format.
    void googleStoredAccount()
    {
        const auto instance = Akonadi::AgentManager::self()->instance(QString::fromStdString(m_googleId));
        const QString email = QStringLiteral("e39pim.test@gmail.com");
        QStringList statuses;
        QObject context;
        connect(Akonadi::AgentManager::self(), &Akonadi::AgentManager::instanceStatusChanged, &context, [&](const Akonadi::AgentInstance &i) {
            if (i.identifier() == instance.identifier()) {
                statuses << i.statusMessage();
            }
        });

        const auto status = waitFor([&](auto done) {
            m_bridge.googleLogins->storeAccount(instance, email, QStringLiteral("access"), QStringLiteral("refresh"),
                                                {QStringLiteral("cal@group.calendar.google.com")}, {QStringLiteral("tasks1")}, done);
        });
        QVERIFY2(status.ok(), status.error_message().c_str());
        QByteArray data;
        QVERIFY(secretRead(secrets::GoogleService, email, &data).ok());
        QCOMPARE(data, secrets::googleAccountData(QStringLiteral("access"), QStringLiteral("refresh"), secrets::googleScopes()));

        // Reloading, the resource found a complete account ("Ready";
        // it then tries Google with the made-up tokens, which fails).
        QTRY_VERIFY2_WITH_TIMEOUT(statuses.contains(QStringLiteral("Ready")), qPrintable(statuses.join(QStringLiteral(" | "))), 30000);
        QCOMPARE(resourceSetting(instance, QStringLiteral("account")).toString(), email);
        QCOMPARE(resourceSetting(instance, QStringLiteral("calendars")).toStringList(), QStringList{QStringLiteral("cal@group.calendar.google.com")});
        QCOMPARE(resourceSetting(instance, QStringLiteral("taskLists")).toStringList(), QStringList{QStringLiteral("tasks1")});

        // Removing it removes the tokens.
        QVERIFY(remove(m_googleId).ok());
        QCOMPARE(secretRead(secrets::GoogleService, email).error_code(), grpc::StatusCode::NOT_FOUND);
    }

    // container/xdg-open: anything in the container opening a web page.
    void xdgOpen()
    {
        QProcess xdgOpen;
        xdgOpen.start(QStringLiteral(E39PIM_SOURCE_DIR "/container/xdg-open"), {QStringLiteral("https://example.com/page?x=1")});
        QVERIFY(xdgOpen.waitForStarted());
        // Answered by the bridge on this (the Qt) thread.
        QTRY_VERIFY_WITH_TIMEOUT(xdgOpen.state() == QProcess::NotRunning, 10000);
        QCOMPARE(xdgOpen.exitCode(), 0);

        const auto opened = waitForAuthEvent([](const v1::AuthEvent &e) {
            return e.has_opened() && e.opened().url() == "https://example.com/page?x=1";
        });
        QVERIFY(opened);
        QVERIFY(opened->opened().account_id().empty());
        QCOMPARE(opened->opened().title(), "Web page: example.com");
        QVERIFY(opened->opened().redirect_prefix().empty());
        QVERIFY(cancelAuth(opened->opened().id()).ok());

        // Other URLs aren't for the bridge.
        xdgOpen.start(QStringLiteral(E39PIM_SOURCE_DIR "/container/xdg-open"), {QStringLiteral("file:///etc/passwd")});
        QVERIFY(xdgOpen.waitForFinished(5000));
        QVERIFY(xdgOpen.exitCode() != 0);
    }
};

QTEST_MAIN(AccountsTest)

#include "accounts_test.moc"
