// MailService over real gRPC, against an isolated Akonadi (akonaditest): a
// maildir account built from testdata/mail/eml/, sending through an SMTP
// server the test starts (aiosmtpd). The slots run in order and build on
// each other.

#include "akonadiutil.h"
#include "resources.h"
#include "testbridge.h"

#include <Akonadi/AgentManager>
#include <Akonadi/ErrorAttribute>
#include <Akonadi/ItemCreateJob>
#include <Akonadi/ItemModifyJob>
#include <Akonadi/ResourceSynchronizationJob>

#include <KIdentityManagementCore/Identity>
#include <KIdentityManagementCore/IdentityManager>
#include <MailTransport/Transport>
#include <MailTransport/TransportManager>

#include <QDir>
#include <QDirIterator>
#include <QProcess>
#include <QTcpServer>
#include <QTest>
#include <QUuid>

using namespace e39pim;
using namespace e39pim::test;
using Mail = v1::MailService::Stub;

namespace {

constexpr int SyncTimeoutMs = 60000;

// A maildir file name with flags (S seen, F flagged, R replied, P passed).
void addMail(const QString &folder, const char *eml, const QString &flags)
{
    const QString name = QUuid::createUuid().toString(QUuid::Id128);
    const QString target = flags.isNull() ? folder + QStringLiteral("/new/") + name : folder + QStringLiteral("/cur/") + name + QStringLiteral(":2,") + flags;
    QFile::copy(QStringLiteral(E39PIM_TESTDATA "/mail/eml/") + QLatin1StringView(eml), target);
    QFile::setPermissions(target, QFile::ReadOwner | QFile::WriteOwner);
}

void makeFolder(const QString &path)
{
    for (const char *sub : {"cur", "new", "tmp"}) {
        QDir().mkpath(path + u'/' + QLatin1StringView(sub));
    }
}

// The SMTP server mail goes to: aiosmtpd storing what it gets in a maildir.
class SmtpSink
{
public:
    bool start()
    {
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost)) {
            return false;
        }
        m_port = probe.serverPort();
        probe.close();
        m_process.setProcessChannelMode(QProcess::ForwardedChannels);
        m_process.start(QStringLiteral("python3"), {QStringLiteral("-m"), QStringLiteral("aiosmtpd"), QStringLiteral("-n"),
                                                    QStringLiteral("-l"), QStringLiteral("127.0.0.1:%1").arg(m_port),
                                                    QStringLiteral("-c"), QStringLiteral("aiosmtpd.handlers.Mailbox"), received()});
        if (!m_process.waitForStarted()) {
            return false;
        }
        return QTest::qWaitFor([this] {
            QTcpSocket socket;
            socket.connectToHost(QHostAddress::LocalHost, m_port);
            return socket.waitForConnected(200);
        }, 10000);
    }

    ~SmtpSink()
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

    // Everything received, one string per message.
    QStringList messages() const
    {
        QStringList result;
        QDirIterator it(received(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile f(it.next());
            if (f.open(QIODevice::ReadOnly)) {
                result << QString::fromUtf8(f.readAll());
            }
        }
        return result;
    }

private:
    QTemporaryDir m_dir;
    QProcess m_process;
    quint16 m_port = 0;
};

} // namespace

class MailTest : public QObject
{
    Q_OBJECT

private:
    TestBridge m_bridge;
    QTemporaryDir m_maildir;
    Akonadi::AgentInstance m_account;
    SmtpSink m_smtp;
    std::unique_ptr<StreamReader<v1::MailNotice>> m_notices;
    QHash<QString, std::string> m_folderIds; // name -> id

    QList<v1::MailFolder> folders()
    {
        v1::ListMailFoldersRequest request;
        request.set_account_id(m_account.identifier().toStdString());
        const auto [status, response] = call(m_bridge.mail.get(), &Mail::ListMailFolders, request);
        if (!status.ok()) {
            qWarning() << "ListMailFolders:" << status.error_message().c_str();
        }
        return QList<v1::MailFolder>(response.folders().begin(), response.folders().end());
    }

    std::optional<v1::MailFolder> folder(const char *name)
    {
        for (const auto &f : folders()) {
            if (f.name() == name) {
                return f;
            }
        }
        return std::nullopt;
    }

    std::pair<grpc::Status, v1::ListMessagesResponse> list(const char *folderName, int pageSize = 0, const std::string &token = {}, bool unreadOnly = false)
    {
        v1::ListMessagesRequest request;
        request.set_folder_id(m_folderIds.value(QLatin1StringView(folderName)));
        request.set_page_size(pageSize);
        request.set_page_token(token);
        request.set_unread_only(unreadOnly);
        return call(m_bridge.mail.get(), &Mail::ListMessages, request);
    }

    QStringList subjects(const char *folderName)
    {
        QStringList result;
        const auto page = list(folderName, 500).second;
        for (const auto &m : page.messages()) {
            result << QString::fromStdString(m.subject());
        }
        return result;
    }

    std::optional<v1::MessageSummary> message(const char *folderName, const char *subject)
    {
        const auto page = list(folderName, 500).second;
        for (const auto &m : page.messages()) {
            if (m.subject() == subject) {
                return m;
            }
        }
        return std::nullopt;
    }

    std::pair<grpc::Status, v1::MailMessage> get(const std::string &id, bool markSeen = false)
    {
        v1::GetMessageRequest request;
        request.set_message_id(id);
        request.set_mark_seen(markSeen);
        return call(m_bridge.mail.get(), &Mail::GetMessage, request);
    }

    std::pair<grpc::Status, v1::SendMessageResponse> send(v1::SendMessageRequest request)
    {
        return call(m_bridge.mail.get(), &Mail::SendMessage, request);
    }

    std::pair<grpc::Status, v1::AttachmentData> getAttachment(const std::string &messageId, int index)
    {
        v1::GetAttachmentRequest request;
        request.set_message_id(messageId);
        request.set_index(index);
        return call(m_bridge.mail.get(), &Mail::GetAttachment, request);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_bridge.start(QStringLiteral("Mail test calendar")));
        m_bridge.mailStore->setNewMailSettleMs(1000);

        // The account: a maildir with inbox, sent-mail, trash, Work.
        const QString root = m_maildir.filePath(QStringLiteral("mail"));
        for (const char *name : {"inbox", "sent-mail", "trash", "Work"}) {
            makeFolder(root + u'/' + QLatin1StringView(name));
        }
        const QString inbox = root + QStringLiteral("/inbox");
        addMail(inbox, "plain.eml", QStringLiteral("S"));
        addMail(inbox, "html-only.eml", QString());
        addMail(inbox, "alternative.eml", QStringLiteral("FS"));
        addMail(inbox, "attachment.eml", QString());
        addMail(inbox, "latin1.eml", QStringLiteral("S"));
        addMail(inbox, "forwarded.eml", QStringLiteral("RS"));
        addMail(root + QStringLiteral("/sent-mail"), "plain.eml", QStringLiteral("S"));

        bool done = false;
        grpc::Status status;
        createResource(QStringLiteral("akonadi_maildir_resource"),
                       QStringLiteral("Mail test"),
                       {{QStringLiteral("Path"), root}, {QStringLiteral("TopLevelIsContainer"), true}},
                       [&](grpc::Status s, const Akonadi::AgentInstance &instance) {
                           status = s;
                           m_account = instance;
                           done = true;
                       });
        QVERIFY(QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs));
        QVERIFY2(status.ok(), status.error_message().c_str());
        auto *sync = new Akonadi::ResourceSynchronizationJob(m_account);
        QVERIFY2(sync->exec(), qPrintable(sync->errorString()));

        QTRY_VERIFY_WITH_TIMEOUT(folder("inbox") && folder("inbox")->total_count() == 6, SyncTimeoutMs);
        for (const auto &f : folders()) {
            m_folderIds.insert(QString::fromStdString(f.name()), f.id());
        }

        m_notices = std::make_unique<StreamReader<v1::MailNotice>>([this](grpc::ClientContext *context) {
            return m_bridge.mail->WatchMail(context, {});
        });
        QVERIFY(m_notices->waitFor([](const v1::MailNotice &n) { return n.has_ready(); }));
        QVERIFY(m_smtp.start());
    }

    void cleanupTestCase()
    {
        m_notices.reset();
        QVERIFY(m_bridge.stop());
    }

    void listFolders()
    {
        const auto all = folders();
        QStringList names;
        for (const auto &f : all) {
            names << QString::fromStdString(f.name());
        }
        // Inbox first, then by name.
        QCOMPARE(names, (QStringList{QStringLiteral("inbox"), QStringLiteral("sent-mail"), QStringLiteral("trash"), QStringLiteral("Work")}));
        const auto inbox = all[0];
        QCOMPARE(inbox.role(), v1::MAIL_FOLDER_ROLE_INBOX);
        QCOMPARE(inbox.account_id(), m_account.identifier().toStdString());
        QCOMPARE(inbox.account_name(), "Mail test");
        QCOMPARE(inbox.path_size(), 1);
        QCOMPARE(inbox.path(0), "inbox");
        QVERIFY(inbox.parent_id().empty());
        QVERIFY(inbox.holds_messages());
        QVERIFY(!inbox.read_only());
        QCOMPARE(inbox.total_count(), 6);
        QCOMPARE(inbox.unread_count(), 2);
        QCOMPARE(all[1].role(), v1::MAIL_FOLDER_ROLE_SENT);
        QCOMPARE(all[2].role(), v1::MAIL_FOLDER_ROLE_TRASH);
        QCOMPARE(all[3].role(), v1::MAIL_FOLDER_ROLE_OTHER);

        // All accounts: the same here (the calendar account has no mail).
        const auto [status, everything] = call(m_bridge.mail.get(), &Mail::ListMailFolders, v1::ListMailFoldersRequest());
        QVERIFY(status.ok());
        QCOMPARE(everything.folders_size(), 4);
    }

    void listMessages()
    {
        // Newest first, in pages.
        auto [status, page] = list("inbox", 4);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(page.total_count(), 6);
        QCOMPARE(page.messages_size(), 4);
        QStringList seen;
        for (const auto &m : page.messages()) {
            seen << QString::fromStdString(m.subject());
        }
        QCOMPARE(seen, (QStringList{QStringLiteral("Insurance documents"), QStringLiteral("Road trip plans"),
                                    QStringLiteral("November newsletter"), QStringLiteral("Oil change reminder")}));
        QVERIFY(!page.next_page_token().empty());
        std::tie(status, page) = list("inbox", 4, page.next_page_token());
        QCOMPARE(page.messages_size(), 2);
        QCOMPARE(page.messages(0).subject(), "Café samedi");
        QCOMPARE(page.messages(1).subject(), "Fwd: Parts order");
        QVERIFY(page.next_page_token().empty());

        // Fields.
        const auto trip = *message("inbox", "Road trip plans");
        QCOMPARE(trip.from().name(), "Anna");
        QCOMPARE(trip.from().email(), "anna@example.com");
        QCOMPARE(trip.to_size(), 2);
        QVERIFY(trip.seen());
        QVERIFY(trip.flagged());
        QVERIFY(!trip.answered());
        QCOMPARE(trip.date().seconds(), QDateTime::fromString(QStringLiteral("2026-11-12T13:30:00Z"), Qt::ISODate).toSecsSinceEpoch());
        QVERIFY(message("inbox", "Fwd: Parts order")->answered());
        QVERIFY(!message("inbox", "November newsletter")->seen());

        // Unread only.
        std::tie(status, page) = list("inbox", 0, {}, true);
        QCOMPARE(page.total_count(), 2);

        // Errors.
        v1::ListMessagesRequest bad;
        bad.set_folder_id("999999");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::ListMessages, bad).first.error_code(), grpc::StatusCode::NOT_FOUND);
        bad.set_folder_id(m_folderIds.value(QStringLiteral("inbox")));
        bad.set_page_token("nonsense");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::ListMessages, bad).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void getMessage()
    {
        const auto insurance = *message("inbox", "Insurance documents");
        auto [status, m] = get(insurance.id(), true);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(m.text(), "Your new policy is attached.");
        QVERIFY(!m.text_was_html());
        QCOMPARE(m.attachments_size(), 1);
        QCOMPARE(m.attachments(0).filename(), "policy.pdf");
        QVERIFY(m.summary().has_attachments());
        QCOMPARE(m.message_id(), "ins-1@insurer.example");
        QVERIFY(m.summary().seen());
        // Marked read in Akonadi too.
        QTRY_VERIFY_WITH_TIMEOUT(message("inbox", "Insurance documents")->seen(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(folder("inbox")->unread_count(), 1, 10000);

        std::tie(status, m) = get(message("inbox", "Road trip plans")->id());
        QCOMPARE(m.cc_size(), 1);
        QCOMPARE(m.cc(0).email(), "carol@example.com");
        QCOMPARE(m.reply_to(0).email(), "trips@example.com");
        std::tie(status, m) = get(message("inbox", "November newsletter")->id());
        QVERIFY(m.text_was_html());
        QVERIFY(m.text().find("Spring meet in Regina.") != std::string::npos);
        QVERIFY(!m.summary().seen()); // not asked to mark it

        QCOMPARE(get("999999").first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(get("x").first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void getMessageHtml()
    {
        v1::GetMessageRequest request;
        request.set_message_id(message("inbox", "Road trip plans")->id());
        auto [status, m] = call(m_bridge.mail.get(), &Mail::GetMessageHtml, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        // Everything GetMessage gives ...
        QCOMPARE(m.message().text(), "Leaving Saturday at 8. Bring the cooler.");
        QCOMPARE(m.message().summary().subject(), "Road trip plans");
        QCOMPARE(m.message().cc(0).email(), "carol@example.com");
        // ... and the HTML.
        QCOMPARE(m.html(), "<p>Leaving <b>Saturday</b> at 8. Bring the cooler.</p>");

        request.set_message_id(message("inbox", "Insurance documents")->id());
        std::tie(status, m) = call(m_bridge.mail.get(), &Mail::GetMessageHtml, request);
        QVERIFY(status.ok());
        QVERIFY(m.html().empty()); // plain text only
        QCOMPARE(m.message().attachments_size(), 1);

        request.set_message_id("999999");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::GetMessageHtml, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void flags()
    {
        const qsizetype before = m_notices->messages().size();
        v1::SetMessageFlagsRequest request;
        request.add_message_ids(message("inbox", "Oil change reminder")->id());
        request.set_flagged(true);
        request.set_seen(false);
        QVERIFY(call(m_bridge.mail.get(), &Mail::SetMessageFlags, request).first.ok());
        QTRY_VERIFY_WITH_TIMEOUT(message("inbox", "Oil change reminder")->flagged() && !message("inbox", "Oil change reminder")->seen(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(folder("inbox")->unread_count(), 2, 10000);
        const std::string inbox = m_folderIds.value(QStringLiteral("inbox"));
        QVERIFY(m_notices->waitFor([&](const v1::MailNotice &n) {
            return n.has_messages_changed() && n.messages_changed().folder_id() == inbox;
        }, 10000, before));

        request.clear_seen();
        request.set_flagged(false);
        QVERIFY(call(m_bridge.mail.get(), &Mail::SetMessageFlags, request).first.ok());
        QTRY_VERIFY_WITH_TIMEOUT(!message("inbox", "Oil change reminder")->flagged(), 10000);
        QVERIFY(!message("inbox", "Oil change reminder")->seen()); // unchanged

        request.add_message_ids("999999");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::SetMessageFlags, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void moveMessages()
    {
        v1::MoveMessagesRequest request;
        request.add_message_ids(message("inbox", "Oil change reminder")->id());
        request.set_folder_id(m_folderIds.value(QStringLiteral("Work")));
        const auto status = call(m_bridge.mail.get(), &Mail::MoveMessages, request).first;
        QVERIFY2(status.ok(), status.error_message().c_str());
        QTRY_COMPARE_WITH_TIMEOUT(subjects("Work"), QStringList{QStringLiteral("Oil change reminder")}, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!subjects("inbox").contains(QStringLiteral("Oil change reminder")), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(folder("inbox")->total_count(), 5, 10000);

        request.set_folder_id("999999");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::MoveMessages, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void trashMessages()
    {
        const auto cafe = *message("inbox", "Café samedi");
        v1::TrashMessagesRequest request;
        request.add_message_ids(cafe.id());
        auto status = call(m_bridge.mail.get(), &Mail::TrashMessages, request).first;
        QVERIFY2(status.ok(), status.error_message().c_str());
        QTRY_COMPARE_WITH_TIMEOUT(subjects("trash"), QStringList{QStringLiteral("Café samedi")}, 10000);
        // From the trash: deleted.
        status = call(m_bridge.mail.get(), &Mail::TrashMessages, request).first;
        QVERIFY2(status.ok(), status.error_message().c_str());
        QTRY_VERIFY_WITH_TIMEOUT(subjects("trash").isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(folder("trash")->total_count(), 0, 10000);
    }

    void search()
    {
        v1::SearchMessagesRequest request;
        request.set_text("TRIP");
        auto [status, found] = call(m_bridge.mail.get(), &Mail::SearchMessages, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(found.messages_size(), 1);
        QCOMPARE(found.messages(0).subject(), "Road trip plans");
        // Senders and recipients (Bob is a recipient of the trip mail and
        // the sender of the forward).
        request.set_text("bob@example.com");
        std::tie(status, found) = call(m_bridge.mail.get(), &Mail::SearchMessages, request);
        QCOMPARE(found.messages_size(), 2);
        // One folder.
        request.set_text("garage");
        request.set_folder_id(m_folderIds.value(QStringLiteral("Work")));
        std::tie(status, found) = call(m_bridge.mail.get(), &Mail::SearchMessages, request);
        QCOMPARE(found.messages_size(), 1);
        QCOMPARE(found.messages(0).folder_id(), m_folderIds.value(QStringLiteral("Work")));
        request.set_text("  ");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::SearchMessages, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    // New unread mail arriving in an inbox (as a sync would add it).
    void newMail()
    {
        // The account's first sync was the last thing added to the inbox:
        // let it settle (the quiet time), so this counts as new.
        QTest::qWait(1500);
        // Mail activity must not trigger calendar cache notices.
        QSignalSpy calChanged(&m_bridge.store->cache(), &CalendarCache::calendarsChanged);
        QSignalSpy evChanged(&m_bridge.store->cache(), &CalendarCache::eventsChanged);
        const qsizetype before = m_notices->messages().size();

        auto createInboxMail = [this](const QString &subject, const QDateTime &when) {
            auto message = std::make_shared<KMime::Message>();
            message->from()->addAddress("anna@example.com", QStringLiteral("Anna"));
            message->to()->addAddress("stefan@example.com");
            message->subject()->fromUnicodeString(subject);
            message->date()->setDateTime(when);
            message->contentType()->setMimeType("text/plain");
            message->setBody("Waiting at the gas station.");
            message->assemble();
            Akonadi::Item item;
            item.setMimeType(QStringLiteral("message/rfc822"));
            item.setPayload(message);
            auto *create = new Akonadi::ItemCreateJob(item, Akonadi::Collection(*fromApiId(m_folderIds.value(QStringLiteral("inbox")))));
            QVERIFY2(create->exec(), qPrintable(create->errorString()));
        };
        // Two arrivals back-to-back in the same sync must both be counted,
        // not have the second dropped by the settle window.
        const QDateTime now = QDateTime::currentDateTime();
        createInboxMail(QStringLiteral("Are you close?"), now.addSecs(-60));
        createInboxMail(QStringLiteral("Found parking"), now);

        const auto notice = m_notices->waitFor([](const v1::MailNotice &n) { return n.has_new_mail(); }, 10000, before);
        QVERIFY(notice);
        QCOMPARE(notice->new_mail().count(), 2);
        QCOMPARE(notice->new_mail().folder_id(), m_folderIds.value(QStringLiteral("inbox")));
        QCOMPARE(notice->new_mail().account_id(), m_account.identifier().toStdString());
        QCOMPARE(notice->new_mail().latest().subject(), "Found parking");
        QCOMPARE(notice->new_mail().latest().from().name(), "Anna");
        QCOMPARE(calChanged.count(), 0);
        QCOMPARE(evChanged.count(), 0);
    }

    // Attribute-only updates (no ENVELOPE payload) must not wipe cached headers.
    void attributeOnlyChangeKeepsHeaders()
    {
        const auto found = message("inbox", "Found parking");
        QVERIFY(found);
        const qsizetype before = m_notices->messages().size();
        Akonadi::Item item(*fromApiId(found->id()));
        item.addAttribute(new Akonadi::ErrorAttribute(QStringLiteral("test note")));
        auto *modify = new Akonadi::ItemModifyJob(item);
        modify->setIgnorePayload(true);
        modify->disableRevisionCheck();
        QVERIFY2(modify->exec(), qPrintable(modify->errorString()));

        const std::string inbox = m_folderIds.value(QStringLiteral("inbox"));
        QVERIFY(m_notices->waitFor([&](const v1::MailNotice &n) {
            return n.has_messages_changed() && n.messages_changed().folder_id() == inbox;
        }, 10000, before));
        const auto after = message("inbox", "Found parking");
        QVERIFY(after);
        QCOMPARE(after->from().name(), "Anna");
        QCOMPARE(after->from().email(), "anna@example.com");
    }

    void sendWithoutAccount()
    {
        v1::SendMessageRequest request;
        auto *to = request.add_to();
        to->set_email("anna@example.com");
        // No identity with an address yet.
        QCOMPARE(send(request).first.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    }

    void sendChecks()
    {
        // Set up for sending: an identity and an SMTP server (phase 8 does
        // this when adding an account).
        auto *transports = MailTransport::TransportManager::self();
        auto *transport = transports->createTransport();
        transport->setName(QStringLiteral("Test SMTP"));
        transport->setIdentifier(QStringLiteral("SMTP"));
        transport->setHost(QStringLiteral("127.0.0.1"));
        transport->setPort(m_smtp.port());
        transport->setEncryption(MailTransport::Transport::EnumEncryption::None);
        transport->setRequiresAuthentication(false);
        transports->addTransport(transport);
        transport->save();
        transports->setDefaultTransport(transport->id());

        auto *identities = KIdentityManagementCore::IdentityManager::self();
        auto &identity = identities->newFromScratch(QStringLiteral("Test"));
        identity.setFullName(QStringLiteral("Stefan"));
        identity.setPrimaryEmailAddress(QStringLiteral("stefan@example.com"));
        identity.setTransport(QString::number(transport->id()));
        const uint uoid = identity.uoid();
        identities->commit();
        identities->setAsDefault(uoid);
        identities->commit();

        v1::SendMessageRequest request;
        QCOMPARE(send(request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT); // no recipients
        request.add_to()->set_email("not an address");
        QCOMPARE(send(request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void sendReply()
    {
        const auto trip = *message("inbox", "Road trip plans");
        QVERIFY(!trip.answered());
        const qsizetype before = m_notices->messages().size();
        v1::SendMessageRequest request;
        request.set_account_id(m_account.identifier().toStdString());
        auto *to = request.add_to();
        to->set_name("Anna");
        to->set_email("anna@example.com");
        request.add_bcc()->set_email("hidden@example.com");
        request.set_subject("Re: Road trip plans");
        request.set_text("Running 10 min late. Bringing the cooler. Grüße");
        request.set_in_reply_to_id(trip.id());
        const auto [status, response] = send(request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!response.outbox_message_id().empty());

        // Sent: the notice, the server has it, the copy is in sent-mail,
        // the original is marked answered.
        const auto notice = m_notices->waitFor([&](const v1::MailNotice &n) {
            return (n.has_sent() && n.sent().outbox_message_id() == response.outbox_message_id())
                || (n.has_send_failed() && n.send_failed().outbox_message_id() == response.outbox_message_id());
        }, SyncTimeoutMs, before);
        QVERIFY(notice);
        QVERIFY2(notice->has_sent(), notice->send_failed().reason().c_str());
        QCOMPARE(notice->sent().subject(), "Re: Road trip plans");
        QTRY_COMPARE_WITH_TIMEOUT(m_smtp.messages().size(), 1, 10000);
        const QString received = m_smtp.messages().first();
        QVERIFY2(received.contains(QLatin1StringView("Subject: Re: Road trip plans")), qPrintable(received));
        QVERIFY2(received.contains(QLatin1StringView("In-Reply-To: <trip-1@example.com>")), qPrintable(received));
        QVERIFY2(received.contains(QLatin1StringView("From: Stefan <stefan@example.com>")), qPrintable(received));
        // Bcc: in the envelope (the sink's X-RcptTo), not in the headers.
        const QString headers = received.section(QStringLiteral("X-Peer:"), 0, 0);
        QVERIFY2(!headers.contains(QLatin1StringView("hidden@example.com")) && !headers.contains(QLatin1StringView("Bcc:")), qPrintable(received));
        QVERIFY2(received.section(QStringLiteral("X-RcptTo:"), 1).contains(QLatin1StringView("hidden@example.com")), qPrintable(received));
        QTRY_VERIFY_WITH_TIMEOUT(subjects("sent-mail").contains(QStringLiteral("Re: Road trip plans")), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(message("inbox", "Road trip plans")->answered(), 10000);
        // The local folders the outbox lives in aren't an account.
        const auto accounts = call(m_bridge.accounts.get(), &v1::AccountService::Stub::ListAccounts, v1::ListAccountsRequest()).second;
        QStringList accountNames;
        for (const auto &a : accounts.accounts()) {
            accountNames << QString::fromStdString(a.name());
        }
        QVERIFY2(!accountNames.contains(QStringLiteral("Local Folders")), qPrintable(accountNames.join(u',')));
        QVERIFY(accountNames.contains(QStringLiteral("Mail test")));
        // The text survives (quoted-printable, UTF-8).
        const auto sent = *message("sent-mail", "Re: Road trip plans");
        QCOMPARE(get(sent.id()).second.text(), "Running 10 min late. Bringing the cooler. Grüße");
    }

    void sendForward()
    {
        const auto insurance = *message("inbox", "Insurance documents");
        v1::SendMessageRequest request;
        request.set_account_id(m_account.identifier().toStdString());
        request.add_to()->set_email("bob@example.com");
        request.set_subject("Fwd: Insurance documents");
        request.set_text("FYI");
        request.set_forward_of_id(insurance.id());
        const auto [status, response] = send(request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QTRY_COMPARE_WITH_TIMEOUT(m_smtp.messages().size(), 2, SyncTimeoutMs);
        QString received;
        for (const auto &m : m_smtp.messages()) {
            if (m.contains(QLatin1StringView("Fwd: Insurance documents"))) {
                received = m;
            }
        }
        QVERIFY2(received.contains(QLatin1StringView("multipart/mixed")), qPrintable(received));
        QVERIFY2(received.contains(QLatin1StringView("message/rfc822")), qPrintable(received));
        QVERIFY2(received.contains(QLatin1StringView("ins-1@insurer.example")), qPrintable(received));
        QTRY_VERIFY_WITH_TIMEOUT(message("inbox", "Insurance documents")->forwarded(), 10000);
        const auto sent = *message("sent-mail", "Fwd: Insurance documents");
        const auto m = get(sent.id()).second;
        QCOMPARE(m.text(), "FYI");
        QCOMPARE(m.attachments_size(), 1);
        QCOMPARE(m.attachments(0).mime_type(), "message/rfc822");
    }

    void getAttachmentExistingAndErrors()
    {
        const auto insurance = *message("inbox", "Insurance documents");
        const auto [status, att] = getAttachment(insurance.id(), 0);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(att.filename(), "policy.pdf");
        QCOMPARE(att.mime_type(), "application/pdf");
        QCOMPARE(static_cast<int>(att.data().size()), 82);
        QVERIFY(QByteArray::fromStdString(att.data()).startsWith("%PDF-"));

        // Out-of-range indices and unknown message id -> NOT_FOUND.
        QCOMPARE(getAttachment(insurance.id(), -1).first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(getAttachment(insurance.id(), 1).first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(getAttachment("999999", 0).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void sendWithAttachmentsAndRoundTrip()
    {
        // Validation: empty filename, invalid MIME type, and >25 MiB total size.
        {
            v1::SendMessageRequest bad;
            bad.add_to()->set_email("anna@example.com");
            auto *a = bad.add_attachments();
            a->set_filename("   ");
            a->set_data("hi");
            QCOMPARE(send(bad).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        }
        {
            v1::SendMessageRequest bad;
            bad.add_to()->set_email("anna@example.com");
            auto *a = bad.add_attachments();
            a->set_filename("notes.txt");
            a->set_mime_type("not-a-mime-type");
            a->set_data("hi");
            QCOMPARE(send(bad).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        }
        {
            v1::SendMessageRequest oversized;
            oversized.add_to()->set_email("anna@example.com");
            auto *a = oversized.add_attachments();
            a->set_filename("huge.bin");
            a->set_mime_type("application/octet-stream");
            a->set_data(std::string(static_cast<size_t>(MailService::MaxTotalAttachmentBytes) + 1, 'x'));
            QCOMPARE(send(oversized).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        }

        // Send a reply carrying two attachments (binary + default MIME type, >4 MiB total to verify 32 MiB gRPC cap).
        const auto trip = *message("inbox", "Road trip plans");
        QByteArray binaryPayload;
        binaryPayload.reserve(5 * 1024 * 1024);
        for (int i = 0; i < 5 * 1024 * 1024; ++i) {
            binaryPayload.append(static_cast<char>(i & 0xFF));
        }
        const QByteArray textPayload("Route waypoints\n1. Banff\n2. Jasper\n");

        const qsizetype beforeNotices = m_notices->messages().size();
        const int smtpBefore = m_smtp.messages().size();
        v1::SendMessageRequest request;
        request.set_account_id(m_account.identifier().toStdString());
        request.add_to()->set_email("anna@example.com");
        request.set_subject("Re: Road trip plans with photos");
        request.set_text("Attached the route and photo.");
        request.set_in_reply_to_id(trip.id());
        auto *att0 = request.add_attachments();
        att0->set_filename("waypoints.txt");
        att0->set_mime_type("text/plain");
        att0->set_data(textPayload.constData(), static_cast<size_t>(textPayload.size()));
        auto *att1 = request.add_attachments();
        att1->set_filename("photo.bin");
        // Leave mime_type empty -> should default to application/octet-stream.
        att1->set_data(binaryPayload.constData(), static_cast<size_t>(binaryPayload.size()));

        const auto [status, response] = send(request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!response.outbox_message_id().empty());

        const auto sentNotice = m_notices->waitFor([&](const v1::MailNotice &n) {
            return (n.has_sent() && n.sent().outbox_message_id() == response.outbox_message_id())
                || (n.has_send_failed() && n.send_failed().outbox_message_id() == response.outbox_message_id());
        }, SyncTimeoutMs, beforeNotices);
        QVERIFY(sentNotice);
        QVERIFY2(sentNotice->has_sent(), sentNotice->send_failed().reason().c_str());

        QTRY_COMPARE_WITH_TIMEOUT(m_smtp.messages().size(), smtpBefore + 1, SyncTimeoutMs);
        QString received;
        for (const auto &m : m_smtp.messages()) {
            if (m.contains(QLatin1StringView("Re: Road trip plans with photos"))) {
                received = m;
            }
        }
        QVERIFY2(received.contains(QLatin1StringView("multipart/mixed")), "expected multipart/mixed");
        QVERIFY2(received.contains(QLatin1StringView("In-Reply-To: <trip-1@example.com>")), "expected reply header");
        QVERIFY2(received.contains(QLatin1StringView("Content-Transfer-Encoding: base64")), "expected base64 encoding");

        QTRY_VERIFY_WITH_TIMEOUT(subjects("sent-mail").contains(QStringLiteral("Re: Road trip plans with photos")), 10000);
        const auto sent = *message("sent-mail", "Re: Road trip plans with photos");
        const auto [getSt, sentMsg] = get(sent.id());
        QVERIFY2(getSt.ok(), getSt.error_message().c_str());
        QCOMPARE(sentMsg.text(), "Attached the route and photo.");
        QVERIFY(sentMsg.summary().has_attachments());
        QCOMPARE(sentMsg.attachments_size(), 2);
        QCOMPARE(sentMsg.attachments(0).filename(), "waypoints.txt");
        QCOMPARE(sentMsg.attachments(0).mime_type(), "text/plain");
        QCOMPARE(sentMsg.attachments(0).size_bytes(), textPayload.size());
        QCOMPARE(sentMsg.attachments(1).filename(), "photo.bin");
        QCOMPARE(sentMsg.attachments(1).mime_type(), "application/octet-stream");
        QCOMPARE(sentMsg.attachments(1).size_bytes(), binaryPayload.size());

        // Download both attachments back via GetAttachment and verify exact bytes.
        const auto [dl0St, dl0] = getAttachment(sent.id(), 0);
        QVERIFY2(dl0St.ok(), dl0St.error_message().c_str());
        QCOMPARE(dl0.filename(), "waypoints.txt");
        QCOMPARE(dl0.mime_type(), "text/plain");
        QCOMPARE(QByteArray::fromStdString(dl0.data()), textPayload);

        const auto [dl1St, dl1] = getAttachment(sent.id(), 1);
        QVERIFY2(dl1St.ok(), dl1St.error_message().c_str());
        QCOMPARE(dl1.filename(), "photo.bin");
        QCOMPARE(dl1.mime_type(), "application/octet-stream");
        QCOMPARE(QByteArray::fromStdString(dl1.data()), binaryPayload);

        // Forward + extra file attachment: both the forwarded .eml and the extra file are attached.
        const auto insurance = *message("inbox", "Insurance documents");
        const qsizetype beforeFwd = m_notices->messages().size();
        v1::SendMessageRequest fwdReq;
        fwdReq.set_account_id(m_account.identifier().toStdString());
        fwdReq.add_to()->set_email("bob@example.com");
        fwdReq.set_subject("Fwd: Insurance + receipt");
        fwdReq.set_text("Both attached.");
        fwdReq.set_forward_of_id(insurance.id());
        auto *receipt = fwdReq.add_attachments();
        receipt->set_filename("receipt.txt");
        receipt->set_mime_type("text/plain");
        receipt->set_data("Paid $120");
        const auto [fwdSt, fwdResp] = send(fwdReq);
        QVERIFY2(fwdSt.ok(), fwdSt.error_message().c_str());
        const auto fwdNotice = m_notices->waitFor([&](const v1::MailNotice &n) {
            return (n.has_sent() && n.sent().outbox_message_id() == fwdResp.outbox_message_id())
                || (n.has_send_failed() && n.send_failed().outbox_message_id() == fwdResp.outbox_message_id());
        }, SyncTimeoutMs, beforeFwd);
        QVERIFY(fwdNotice && fwdNotice->has_sent());
        QTRY_VERIFY_WITH_TIMEOUT(subjects("sent-mail").contains(QStringLiteral("Fwd: Insurance + receipt")), 10000);
        const auto sentFwd = *message("sent-mail", "Fwd: Insurance + receipt");
        const auto sentFwdMsg = get(sentFwd.id()).second;
        QCOMPARE(sentFwdMsg.attachments_size(), 2);
        QCOMPARE(sentFwdMsg.attachments(0).mime_type(), "message/rfc822");
        QCOMPARE(sentFwdMsg.attachments(1).filename(), "receipt.txt");
        const auto [recSt, recAtt] = getAttachment(sentFwd.id(), 1);
        QVERIFY2(recSt.ok(), recSt.error_message().c_str());
        QCOMPARE(recAtt.data(), "Paid $120");
    }

    void setFolderSyncAndSyncFolder()
    {
        const std::string workId = m_folderIds.value(QStringLiteral("Work"));
        const std::string inboxId = m_folderIds.value(QStringLiteral("inbox"));
        QVERIFY(!workId.empty() && !inboxId.empty());

        // Account-scoped allowlist: enable ONLY "Work", disable all other folders on this account.
        v1::SetFolderSyncRequest allowReq;
        allowReq.set_account_id(m_account.identifier().toStdString());
        allowReq.add_folder_ids(workId);
        allowReq.set_sync_now(true);
        auto [st, allowResp] = call(m_bridge.mail.get(), &Mail::SetFolderSync, allowReq);
        QVERIFY2(st.ok(), st.error_message().c_str());
        QCOMPARE(allowResp.enabled_count(), 1);
        QVERIFY(allowResp.disabled_count() >= 1);

        QTRY_VERIFY_WITH_TIMEOUT(folder("Work") && folder("Work")->sync_enabled(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(folder("inbox") && !folder("inbox")->sync_enabled(), 5000);

        // Toggle inbox back on individually.
        v1::SetFolderSyncRequest toggleReq;
        toggleReq.add_folder_ids(inboxId);
        toggleReq.set_enabled(true);
        auto [st2, toggleResp] = call(m_bridge.mail.get(), &Mail::SetFolderSync, toggleReq);
        QVERIFY2(st2.ok(), st2.error_message().c_str());
        QCOMPARE(toggleResp.enabled_count(), 1);
        QCOMPARE(toggleResp.disabled_count(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(folder("inbox") && folder("inbox")->sync_enabled(), 5000);

        // SyncFolder succeeds on a valid folder and returns NOT_FOUND on an unknown id.
        v1::SyncFolderRequest syncReq;
        syncReq.set_folder_id(workId);
        auto [st3, _] = call(m_bridge.mail.get(), &Mail::SyncFolder, syncReq);
        QVERIFY2(st3.ok(), st3.error_message().c_str());

        syncReq.set_folder_id("999999");
        QCOMPARE(call(m_bridge.mail.get(), &Mail::SyncFolder, syncReq).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }
};

QTEST_MAIN(MailTest)

#include "mail_test.moc"
