// Global read-only mode over real gRPC against an isolated Akonadi
// (akonaditest) with real writable calendar (events + to-dos), address book,
// and maildir accounts.
//
// Runs both a read-write server (TestBridge) and a read-only server sharing
// the same Akonadi stores, verifying:
// - StatusService reports read_only = true on the RO listener (false on RW)
// - All read & watch RPCs succeed in read-only mode
// - ListCalendars, ListEvents, GetEvent, ListTodos, ListAddressBooks and
//   ListMailFolders all report read_only = true on RO (false on RW)
// - GetMessage and GetMessageHtml with mark_seen = true succeed and NEVER
//   mark unread messages as read
// - All 22 mutation RPCs across Mail, Calendar, Todo, Contacts, Account and
//   Auth return FAILED_PRECONDITION ("Bridge is running in read-only mode")
//   without mutating Akonadi data.

#include "resources.h"
#include "testbridge.h"

#include <Akonadi/ResourceSynchronizationJob>

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

using namespace e39pim;
using namespace e39pim::test;

namespace {

constexpr auto ExpectedMessage = "Bridge is running in read-only mode";
constexpr int SyncTimeoutMs = 60000;

void makeFolder(const QString &path)
{
    for (const char *sub : {"cur", "new", "tmp"}) {
        QDir().mkpath(path + u'/' + QLatin1StringView(sub));
    }
}

void addMail(const QString &folder, const char *eml, const QString &flags)
{
    const QString name = QUuid::createUuid().toString(QUuid::Id128);
    const QString target = flags.isNull() ? folder + QStringLiteral("/new/") + name
                                          : folder + QStringLiteral("/cur/") + name + QStringLiteral(":2,") + flags;
    QFile::copy(QStringLiteral(E39PIM_TESTDATA "/mail/eml/") + QLatin1StringView(eml), target);
    QFile::setPermissions(target, QFile::ReadOwner | QFile::WriteOwner);
}

void verifyReadOnlyError(const grpc::Status &status, const char *rpc)
{
    QVERIFY2(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION,
             qPrintable(QStringLiteral("%1: expected FAILED_PRECONDITION, got %2 (%3)")
                            .arg(QLatin1StringView(rpc))
                            .arg(int(status.error_code()))
                            .arg(QString::fromStdString(status.error_message()))));
    QCOMPARE(status.error_message(), ExpectedMessage);
}

} // namespace

class ReadOnlyTest : public QObject
{
    Q_OBJECT

    TestBridge m_rw;
    QTemporaryDir m_contactsDir;
    QTemporaryDir m_mailDir;
    Akonadi::AgentInstance m_contactsAccount;
    Akonadi::AgentInstance m_mailAccount;

    // Second gRPC listener in read-only mode sharing m_rw's Akonadi stores.
    std::unique_ptr<StatusService> m_roStatusService;
    std::unique_ptr<CalendarService> m_roCalendarService;
    std::unique_ptr<TodoService> m_roTodoService;
    std::unique_ptr<AuthService> m_roAuthService;
    std::unique_ptr<AccountService> m_roAccountService;
    std::unique_ptr<MailService> m_roMailService;
    std::unique_ptr<ContactService> m_roContactService;
    std::unique_ptr<GrpcServer> m_roServer;

    std::unique_ptr<v1::StatusService::Stub> m_roStatus;
    std::unique_ptr<v1::CalendarService::Stub> m_roCalendars;
    std::unique_ptr<v1::TodoService::Stub> m_roTodos;
    std::unique_ptr<v1::AccountService::Stub> m_roAccounts;
    std::unique_ptr<v1::AuthService::Stub> m_roAuth;
    std::unique_ptr<v1::MailService::Stub> m_roMail;
    std::unique_ptr<v1::ContactService::Stub> m_roContacts;

    std::string m_calendarId;
    std::string m_addressBookId;
    std::string m_inboxId;
    std::string m_trashId;
    std::string m_unreadMsgId;
    std::string m_eventId;
    qint64 m_eventRevision = 0;
    std::string m_todoId;
    qint64 m_todoRevision = 0;
    std::string m_contactId;
    qint64 m_contactRevision = 0;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_rw.start(QStringLiteral("ReadOnly test calendar")));

        // Add writable vCard contacts account.
        const QString vcf = m_contactsDir.filePath(QStringLiteral("contacts.vcf"));
        QVERIFY(QFile::copy(QStringLiteral(E39PIM_TESTDATA "/contacts.vcf"), vcf));
        QFile::setPermissions(vcf, QFile::ReadOwner | QFile::WriteOwner);
        {
            bool done = false;
            grpc::Status s;
            createResource(QStringLiteral("akonadi_vcard_resource"),
                           QStringLiteral("ReadOnly test contacts"),
                           {{QStringLiteral("Path"), vcf},
                            {QStringLiteral("DisplayName"), QStringLiteral("ReadOnly test contacts")},
                            {QStringLiteral("ReadOnly"), false}},
                           [&](grpc::Status status, const Akonadi::AgentInstance &instance) {
                               s = status;
                               m_contactsAccount = instance;
                               done = true;
                           });
            QVERIFY(QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs));
            QVERIFY2(s.ok(), s.error_message().c_str());
            auto *sync = new Akonadi::ResourceSynchronizationJob(m_contactsAccount);
            QVERIFY2(sync->exec(), qPrintable(sync->errorString()));
        }

        // Add writable maildir mail account with an unread HTML+plain message.
        const QString mailRoot = m_mailDir.filePath(QStringLiteral("mail"));
        for (const char *name : {"inbox", "trash"}) {
            makeFolder(mailRoot + u'/' + QLatin1StringView(name));
        }
        addMail(mailRoot + QStringLiteral("/inbox"), "alternative.eml", QString());
        addMail(mailRoot + QStringLiteral("/inbox"), "plain.eml", QStringLiteral("S"));
        {
            bool done = false;
            grpc::Status s;
            createResource(QStringLiteral("akonadi_maildir_resource"),
                           QStringLiteral("ReadOnly test mail"),
                           {{QStringLiteral("Path"), mailRoot}, {QStringLiteral("TopLevelIsContainer"), true}},
                           [&](grpc::Status status, const Akonadi::AgentInstance &instance) {
                               s = status;
                               m_mailAccount = instance;
                               done = true;
                           });
            QVERIFY(QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs));
            QVERIFY2(s.ok(), s.error_message().c_str());
            auto *sync = new Akonadi::ResourceSynchronizationJob(m_mailAccount);
            QVERIFY2(sync->exec(), qPrintable(sync->errorString()));
        }

        // Start the read-only gRPC server sharing m_rw's stores.
        m_roStatusService = std::make_unique<StatusService>(true);
        m_roCalendarService = std::make_unique<CalendarService>(*m_rw.store, true);
        m_roTodoService = std::make_unique<TodoService>(*m_rw.store, true);
        m_roAuthService = std::make_unique<AuthService>(true, false);
        m_roAccountService = std::make_unique<AccountService>(*m_rw.googleLogins, true);
        m_roMailService = std::make_unique<MailService>(*m_rw.mailStore, true);
        m_roContactService = std::make_unique<ContactService>(*m_rw.contactStore, true);
        m_roServer = std::make_unique<GrpcServer>();
        m_roServer->addService(m_roStatusService.get());
        m_roServer->addService(m_roCalendarService.get());
        m_roServer->addService(m_roTodoService.get());
        m_roServer->addService(m_roAccountService.get());
        m_roServer->addService(m_roAuthService.get());
        m_roServer->addService(m_roMailService.get());
        m_roServer->addService(m_roContactService.get());
        QVERIFY(m_roServer->start(QStringLiteral("127.0.0.1:0")));

        auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(m_roServer->port()), grpc::InsecureChannelCredentials());
        m_roStatus = v1::StatusService::NewStub(channel);
        m_roCalendars = v1::CalendarService::NewStub(channel);
        m_roTodos = v1::TodoService::NewStub(channel);
        m_roAccounts = v1::AccountService::NewStub(channel);
        m_roAuth = v1::AuthService::NewStub(channel);
        m_roMail = v1::MailService::NewStub(channel);
        m_roContacts = v1::ContactService::NewStub(channel);

        // Wait until maildir inbox has both messages synced.
        auto inboxSynced = [&] {
            v1::ListMailFoldersRequest req;
            req.set_account_id(m_mailAccount.identifier().toStdString());
            const auto [s, resp] = call(m_roMail.get(), &v1::MailService::Stub::ListMailFolders, req);
            if (!s.ok()) {
                return false;
            }
            for (const auto &f : resp.folders()) {
                if (f.name() == "inbox" && f.total_count() == 2) {
                    return true;
                }
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(inboxSynced(), SyncTimeoutMs);
    }

    void cleanupTestCase()
    {
        if (m_roServer) {
            QSignalSpy stopped(m_roServer.get(), &GrpcServer::stopped);
            m_roServer->shutdown();
            QVERIFY(stopped.wait(10000));
        }
        QVERIFY(m_rw.stop());
    }

    void statusReportsReadOnly()
    {
        const auto [rwS, rwResp] = call(m_rw.status.get(), &v1::StatusService::Stub::GetStatus, v1::GetStatusRequest());
        QVERIFY2(rwS.ok(), rwS.error_message().c_str());
        QVERIFY(!rwResp.read_only());

        const auto [roS, roResp] = call(m_roStatus.get(), &v1::StatusService::Stub::GetStatus, v1::GetStatusRequest());
        QVERIFY2(roS.ok(), roS.error_message().c_str());
        QVERIFY(roResp.read_only());
        QCOMPARE(roResp.akonadi_state(), v1::AKONADI_STATE_RUNNING);

        StreamReader<v1::BridgeStatus> watcher([&](grpc::ClientContext *c) {
            return m_roStatus->WatchStatus(c, v1::WatchStatusRequest());
        });
        const auto first = watcher.waitFor([](const v1::BridgeStatus &s) { return s.read_only(); });
        QVERIFY(first.has_value());
    }

    void calendarReadsAndBlocksMutations()
    {
        // Underlying calendar is writable on RW, reported read_only on RO.
        const auto [rwS, rwCals] = call(m_rw.calendars.get(), &v1::CalendarService::Stub::ListCalendars, v1::ListCalendarsRequest());
        QVERIFY2(rwS.ok(), rwS.error_message().c_str());
        QVERIFY(rwCals.calendars_size() >= 1);
        bool sawWritable = false;
        for (const auto &c : rwCals.calendars()) {
            if (c.account_id() == m_rw.resource.identifier().toStdString()) {
                QVERIFY(!c.read_only());
                sawWritable = true;
                m_calendarId = c.id();
            }
        }
        QVERIFY(sawWritable);

        const auto [roS, roCals] = call(m_roCalendars.get(), &v1::CalendarService::Stub::ListCalendars, v1::ListCalendarsRequest());
        QVERIFY2(roS.ok(), roS.error_message().c_str());
        QVERIFY(roCals.calendars_size() >= 1);
        for (const auto &c : roCals.calendars()) {
            QVERIFY(c.read_only());
            QVERIFY(!c.supports_attachments());
        }

        v1::ListEventsRequest evReq;
        *evReq.mutable_start() = ts("2026-11-15T00:00:00Z");
        *evReq.mutable_end() = ts("2026-11-25T00:00:00Z");
        evReq.set_time_zone("UTC");
        const auto [evS, evResp] = call(m_roCalendars.get(), &v1::CalendarService::Stub::ListEvents, evReq);
        QVERIFY2(evS.ok(), evS.error_message().c_str());
        QVERIFY(evResp.occurrences_size() > 0);
        for (const auto &occ : evResp.occurrences()) {
            QVERIFY(occ.read_only());
        }
        m_eventId = evResp.occurrences(0).event_id();
        m_eventRevision = evResp.occurrences(0).revision();

        v1::GetEventRequest getReq;
        getReq.set_event_id(m_eventId);
        const auto [getS, event] = call(m_roCalendars.get(), &v1::CalendarService::Stub::GetEvent, getReq);
        QVERIFY2(getS.ok(), getS.error_message().c_str());
        QVERIFY(event.read_only());

        // GetEventAttachment is read-only (allowed; NOT_FOUND since test event has no attachments, not FAILED_PRECONDITION).
        v1::GetEventAttachmentRequest getAttReq;
        getAttReq.set_event_id(m_eventId);
        getAttReq.set_index(0);
        QCOMPARE(call(m_roCalendars.get(), &v1::CalendarService::Stub::GetEventAttachment, getAttReq).first.error_code(), grpc::StatusCode::NOT_FOUND);

        // WatchChanges works.
        StreamReader<v1::ChangeNotice> changes([&](grpc::ClientContext *c) {
            return m_roCalendars->WatchChanges(c, v1::WatchChangesRequest());
        });
        QVERIFY(changes.waitFor([](const v1::ChangeNotice &n) { return n.has_ready(); }).has_value());

        // Mutations fail with FAILED_PRECONDITION.
        v1::CreateEventRequest createReq;
        createReq.set_calendar_id(m_calendarId);
        createReq.mutable_event()->set_summary("Should not be created");
        *createReq.mutable_event()->mutable_start() = ts("2026-11-20T10:00:00Z");
        *createReq.mutable_event()->mutable_end() = ts("2026-11-20T11:00:00Z");
        verifyReadOnlyError(call(m_roCalendars.get(), &v1::CalendarService::Stub::CreateEvent, createReq).first, "CreateEvent");

        v1::UpdateEventRequest updateReq;
        *updateReq.mutable_event() = event;
        updateReq.mutable_event()->set_summary("Should not change");
        verifyReadOnlyError(call(m_roCalendars.get(), &v1::CalendarService::Stub::UpdateEvent, updateReq).first, "UpdateEvent");

        v1::DeleteEventRequest delReq;
        delReq.set_event_id(m_eventId);
        delReq.set_revision(m_eventRevision);
        verifyReadOnlyError(call(m_roCalendars.get(), &v1::CalendarService::Stub::DeleteEvent, delReq).first, "DeleteEvent");

        // Verify event count and summary unchanged.
        const auto [evAfterS, evAfter] = call(m_roCalendars.get(), &v1::CalendarService::Stub::ListEvents, evReq);
        QVERIFY(evAfterS.ok());
        QCOMPARE(evAfter.occurrences_size(), evResp.occurrences_size());
        const auto [getAfterS, eventAfter] = call(m_roCalendars.get(), &v1::CalendarService::Stub::GetEvent, getReq);
        QVERIFY(getAfterS.ok());
        QCOMPARE(eventAfter.summary(), event.summary());
    }

    void todosReadsAndBlocksMutations()
    {
        v1::ListTodosRequest req;
        req.set_include_completed(true);
        const auto [rwS, rwTodos] = call(m_rw.todos.get(), &v1::TodoService::Stub::ListTodos, req);
        QVERIFY2(rwS.ok(), rwS.error_message().c_str());
        QVERIFY(rwTodos.todos_size() > 0);
        QVERIFY(!rwTodos.todos(0).read_only());

        const auto [roS, roTodos] = call(m_roTodos.get(), &v1::TodoService::Stub::ListTodos, req);
        QVERIFY2(roS.ok(), roS.error_message().c_str());
        QCOMPARE(roTodos.todos_size(), rwTodos.todos_size());
        for (const auto &t : roTodos.todos()) {
            QVERIFY(t.read_only());
        }
        m_todoId = roTodos.todos(0).todo_id();
        m_todoRevision = roTodos.todos(0).revision();

        v1::CreateTodoRequest createReq;
        createReq.set_calendar_id(m_calendarId);
        createReq.mutable_todo()->set_summary("Should not be created");
        verifyReadOnlyError(call(m_roTodos.get(), &v1::TodoService::Stub::CreateTodo, createReq).first, "CreateTodo");

        v1::UpdateTodoRequest updateReq;
        *updateReq.mutable_todo() = roTodos.todos(0);
        updateReq.mutable_todo()->set_summary("Should not change");
        verifyReadOnlyError(call(m_roTodos.get(), &v1::TodoService::Stub::UpdateTodo, updateReq).first, "UpdateTodo");

        v1::SetTodoCompletedRequest compReq;
        compReq.set_todo_id(m_todoId);
        compReq.set_revision(m_todoRevision);
        compReq.set_completed(!roTodos.todos(0).completed());
        verifyReadOnlyError(call(m_roTodos.get(), &v1::TodoService::Stub::SetTodoCompleted, compReq).first, "SetTodoCompleted");

        v1::DeleteTodoRequest delReq;
        delReq.set_todo_id(m_todoId);
        delReq.set_revision(m_todoRevision);
        verifyReadOnlyError(call(m_roTodos.get(), &v1::TodoService::Stub::DeleteTodo, delReq).first, "DeleteTodo");

        const auto [afterS, afterTodos] = call(m_roTodos.get(), &v1::TodoService::Stub::ListTodos, req);
        QVERIFY(afterS.ok());
        QCOMPARE(afterTodos.todos_size(), roTodos.todos_size());
    }

    void contactsReadsAndBlocksMutations()
    {
        const auto [rwS, rwBooks] = call(m_rw.contacts.get(), &v1::ContactService::Stub::ListAddressBooks, v1::ListAddressBooksRequest());
        QVERIFY2(rwS.ok(), rwS.error_message().c_str());
        QCOMPARE(rwBooks.address_books_size(), 1);
        QVERIFY(!rwBooks.address_books(0).read_only());

        const auto [roS, roBooks] = call(m_roContacts.get(), &v1::ContactService::Stub::ListAddressBooks, v1::ListAddressBooksRequest());
        QVERIFY2(roS.ok(), roS.error_message().c_str());
        QCOMPARE(roBooks.address_books_size(), 1);
        QVERIFY(roBooks.address_books(0).read_only());
        m_addressBookId = roBooks.address_books(0).id();

        const auto [listS, listed] = call(m_roContacts.get(), &v1::ContactService::Stub::ListContacts, v1::ListContactsRequest());
        QVERIFY2(listS.ok(), listS.error_message().c_str());
        QCOMPARE(listed.total_count(), 6);
        m_contactId = listed.contacts(1).id();
        m_contactRevision = listed.contacts(1).revision();

        v1::GetContactRequest getReq;
        getReq.set_contact_id(m_contactId);
        const auto [getS, contact] = call(m_roContacts.get(), &v1::ContactService::Stub::GetContact, getReq);
        QVERIFY2(getS.ok(), getS.error_message().c_str());

        v1::SearchContactsRequest searchReq;
        searchReq.set_text("Anna");
        QVERIFY(call(m_roContacts.get(), &v1::ContactService::Stub::SearchContacts, searchReq).first.ok());

        v1::FindByPhoneNumberRequest phoneReq;
        phoneReq.set_number("+1 306 555 0123");
        QVERIFY(call(m_roContacts.get(), &v1::ContactService::Stub::FindByPhoneNumber, phoneReq).first.ok());

        v1::GetContactPhotoRequest photoReq;
        photoReq.set_contact_id(m_contactId);
        QVERIFY(call(m_roContacts.get(), &v1::ContactService::Stub::GetContactPhoto, photoReq).first.ok());

        StreamReader<v1::ContactNotice> watcher([&](grpc::ClientContext *c) {
            return m_roContacts->WatchContacts(c, v1::WatchContactsRequest());
        });
        QVERIFY(watcher.waitFor([](const v1::ContactNotice &n) { return n.has_ready(); }).has_value());

        // Mutations blocked.
        v1::CreateContactRequest createReq;
        createReq.set_address_book_id(m_addressBookId);
        createReq.mutable_contact()->set_given_name("Blocked");
        verifyReadOnlyError(call(m_roContacts.get(), &v1::ContactService::Stub::CreateContact, createReq).first, "CreateContact");

        v1::UpdateContactRequest updateReq;
        updateReq.set_contact_id(m_contactId);
        updateReq.set_revision(m_contactRevision);
        updateReq.mutable_contact()->set_given_name("Blocked");
        verifyReadOnlyError(call(m_roContacts.get(), &v1::ContactService::Stub::UpdateContact, updateReq).first, "UpdateContact");

        v1::DeleteContactRequest delReq;
        delReq.set_contact_id(m_contactId);
        delReq.set_revision(m_contactRevision);
        verifyReadOnlyError(call(m_roContacts.get(), &v1::ContactService::Stub::DeleteContact, delReq).first, "DeleteContact");

        const auto [afterS, afterListed] = call(m_roContacts.get(), &v1::ContactService::Stub::ListContacts, v1::ListContactsRequest());
        QVERIFY(afterS.ok());
        QCOMPARE(afterListed.total_count(), 6);
    }

    void mailReadsNeverMarkSeenAndBlocksMutations()
    {
        v1::ListMailFoldersRequest folderReq;
        folderReq.set_account_id(m_mailAccount.identifier().toStdString());

        const auto [rwS, rwFolders] = call(m_rw.mail.get(), &v1::MailService::Stub::ListMailFolders, folderReq);
        QVERIFY2(rwS.ok(), rwS.error_message().c_str());
        QVERIFY(rwFolders.folders_size() >= 2);
        bool sawWritableFolder = false;
        for (const auto &f : rwFolders.folders()) {
            if (f.name() == "inbox") {
                QVERIFY(!f.read_only());
                sawWritableFolder = true;
            }
        }
        QVERIFY(sawWritableFolder);

        const auto [roS, roFolders] = call(m_roMail.get(), &v1::MailService::Stub::ListMailFolders, folderReq);
        QVERIFY2(roS.ok(), roS.error_message().c_str());
        for (const auto &f : roFolders.folders()) {
            QVERIFY(f.read_only());
            if (f.name() == "inbox") {
                m_inboxId = f.id();
            } else if (f.name() == "trash") {
                m_trashId = f.id();
            }
        }
        QVERIFY(!m_inboxId.empty());
        QVERIFY(!m_trashId.empty());

        v1::ListMessagesRequest listReq;
        listReq.set_folder_id(m_inboxId);
        const auto [listS, msgs] = call(m_roMail.get(), &v1::MailService::Stub::ListMessages, listReq);
        QVERIFY2(listS.ok(), listS.error_message().c_str());
        QCOMPARE(msgs.messages_size(), 2);
        for (const auto &m : msgs.messages()) {
            if (!m.seen()) {
                m_unreadMsgId = m.id();
            }
        }
        QVERIFY(!m_unreadMsgId.empty());

        // GetMessage with mark_seen = true MUST succeed AND MUST NOT mark the message seen!
        v1::GetMessageRequest getReq;
        getReq.set_message_id(m_unreadMsgId);
        getReq.set_mark_seen(true);
        const auto [getS, msg] = call(m_roMail.get(), &v1::MailService::Stub::GetMessage, getReq);
        QVERIFY2(getS.ok(), getS.error_message().c_str());
        QVERIFY(!msg.text().empty());
        QVERIFY(!msg.summary().seen());

        // GetMessageHtml with mark_seen = true MUST succeed AND MUST NOT mark the message seen!
        const auto [htmlS, htmlMsg] = call(m_roMail.get(), &v1::MailService::Stub::GetMessageHtml, getReq);
        QVERIFY2(htmlS.ok(), htmlS.error_message().c_str());
        QVERIFY(!htmlMsg.html().empty());
        QVERIFY(!htmlMsg.message().summary().seen());

        // GetAttachment is read-only (allowed; NOT_FOUND here since html-only.eml has no attachments, not FAILED_PRECONDITION).
        v1::GetAttachmentRequest attReq;
        attReq.set_message_id(m_unreadMsgId);
        attReq.set_index(0);
        QCOMPARE(call(m_roMail.get(), &v1::MailService::Stub::GetAttachment, attReq).first.error_code(), grpc::StatusCode::NOT_FOUND);

        // SearchMessages & WatchMail work.
        v1::SearchMessagesRequest searchReq;
        searchReq.set_text(msg.summary().subject());
        const auto [searchS, searchResp] = call(m_roMail.get(), &v1::MailService::Stub::SearchMessages, searchReq);
        QVERIFY2(searchS.ok(), searchS.error_message().c_str());
        QVERIFY(searchResp.total_count() >= 1);

        StreamReader<v1::MailNotice> watcher([&](grpc::ClientContext *c) {
            return m_roMail->WatchMail(c, v1::WatchMailRequest());
        });
        QVERIFY(watcher.waitFor([](const v1::MailNotice &n) { return n.has_ready(); }).has_value());

        // All 4 Mail mutation RPCs fail with FAILED_PRECONDITION.
        v1::SetMessageFlagsRequest flagReq;
        flagReq.add_message_ids(m_unreadMsgId);
        flagReq.set_seen(true);
        verifyReadOnlyError(call(m_roMail.get(), &v1::MailService::Stub::SetMessageFlags, flagReq).first, "SetMessageFlags");

        v1::MoveMessagesRequest moveReq;
        moveReq.add_message_ids(m_unreadMsgId);
        moveReq.set_folder_id(m_trashId);
        verifyReadOnlyError(call(m_roMail.get(), &v1::MailService::Stub::MoveMessages, moveReq).first, "MoveMessages");

        v1::TrashMessagesRequest trashReq;
        trashReq.add_message_ids(m_unreadMsgId);
        verifyReadOnlyError(call(m_roMail.get(), &v1::MailService::Stub::TrashMessages, trashReq).first, "TrashMessages");

        v1::SendMessageRequest sendReq;
        sendReq.add_to()->set_email("nobody@example.com");
        sendReq.set_subject("Blocked");
        sendReq.set_text("Blocked");
        verifyReadOnlyError(call(m_roMail.get(), &v1::MailService::Stub::SendMessage, sendReq).first, "SendMessage");

        // Confirm message is STILL in inbox and STILL unread on RW listener too!
        const auto [afterS, afterMsgs] = call(m_rw.mail.get(), &v1::MailService::Stub::ListMessages, listReq);
        QVERIFY(afterS.ok());
        QCOMPARE(afterMsgs.messages_size(), 2);
        bool stillUnread = false;
        for (const auto &m : afterMsgs.messages()) {
            if (m.id() == m_unreadMsgId) {
                QVERIFY(!m.seen());
                stillUnread = true;
            }
        }
        QVERIFY(stillUnread);
    }

    void accountsAndAuthReadsAndBlocksMutations()
    {
        const auto [listS, accounts] = call(m_roAccounts.get(), &v1::AccountService::Stub::ListAccounts, v1::ListAccountsRequest());
        QVERIFY2(listS.ok(), listS.error_message().c_str());
        QVERIFY(accounts.accounts_size() >= 3);
        const std::string accountId = accounts.accounts(0).id();

        StreamReader<v1::ListAccountsResponse> accWatcher([&](grpc::ClientContext *c) {
            return m_roAccounts->WatchAccounts(c, v1::WatchAccountsRequest());
        });
        QVERIFY(accWatcher.waitFor([](const v1::ListAccountsResponse &r) { return r.accounts_size() >= 3; }).has_value());

        // SyncNow is allowed in read-only mode.
        v1::SyncNowRequest syncReq;
        syncReq.set_account_id(accountId);
        const auto [syncS, syncResp] = call(m_roAccounts.get(), &v1::AccountService::Stub::SyncNow, syncReq);
        QVERIFY2(syncS.ok(), syncS.error_message().c_str());

        // WatchAuthRequests works.
        StreamReader<v1::AuthEvent> authWatcher([&](grpc::ClientContext *c) {
            return m_roAuth->WatchAuthRequests(c, v1::WatchAuthRequestsRequest());
        });

        // All 8 Account/Auth mutation RPCs fail with FAILED_PRECONDITION.
        v1::AddCalDavAccountRequest caldavReq;
        caldavReq.set_url("https://example.com/dav");
        caldavReq.set_username("u");
        caldavReq.set_password("p");
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::AddCalDavAccount, caldavReq).first, "AddCalDavAccount");

        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::AddGoogleAccount, v1::AddGoogleAccountRequest()).first, "AddGoogleAccount");

        v1::AddMailAccountRequest mailReq;
        mailReq.set_email("u@example.com");
        mailReq.set_password("p");
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::AddMailAccount, mailReq).first, "AddMailAccount");

        v1::StartLoginRequest loginReq;
        loginReq.set_account_id(accountId);
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::StartLogin, loginReq).first, "StartLogin");

        v1::RemoveAccountRequest removeReq;
        removeReq.set_account_id(accountId);
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::RemoveAccount, removeReq).first, "RemoveAccount");

        v1::SetAccountOnlineRequest onlineReq;
        onlineReq.set_account_id(accountId);
        onlineReq.set_online(false);
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::SetAccountOnline, onlineReq).first, "SetAccountOnline");

        v1::SetContactsEnabledRequest contactsReq;
        contactsReq.set_account_id(accountId);
        contactsReq.set_enabled(true);
        verifyReadOnlyError(call(m_roAccounts.get(), &v1::AccountService::Stub::SetContactsEnabled, contactsReq).first, "SetContactsEnabled");

        v1::CancelAuthRequest cancelReq;
        cancelReq.set_id("1");
        verifyReadOnlyError(call(m_roAuth.get(), &v1::AuthService::Stub::CancelAuth, cancelReq).first, "CancelAuth");

        // Verify account list is untouched.
        const auto [afterS, afterAccounts] = call(m_roAccounts.get(), &v1::AccountService::Stub::ListAccounts, v1::ListAccountsRequest());
        QVERIFY(afterS.ok());
        QCOMPARE(afterAccounts.accounts_size(), accounts.accounts_size());
    }
};

QTEST_MAIN(ReadOnlyTest)
#include "readonly_test.moc"
