// ContactService over real gRPC, against an isolated Akonadi (akonaditest)
// with a vCard file resource holding testdata/contacts.vcf: address books,
// sorted pages, details, search, caller lookup, photos, change notices. The
// slots run in order.

#include "resources.h"
#include "testbridge.h"

#include <Akonadi/ItemCreateJob>
#include <Akonadi/ResourceSynchronizationJob>

#include <KContacts/Addressee>
#include <KContacts/PhoneNumber>

#include <QImage>
#include <QTest>

using namespace e39pim;
using namespace e39pim::test;
using Contacts = v1::ContactService::Stub;

class ContactServiceTest : public QObject
{
    Q_OBJECT

    TestBridge m_bridge;
    QTemporaryDir m_dir;
    Akonadi::AgentInstance m_resource;
    std::string m_bookId;

    QString vcfPath() const
    {
        return m_dir.filePath(QStringLiteral("contacts.vcf"));
    }

    std::pair<grpc::Status, v1::ListContactsResponse> list(int pageSize = 0, const std::string &token = {}, const std::string &book = {})
    {
        v1::ListContactsRequest request;
        request.set_page_size(pageSize);
        request.set_page_token(token);
        request.set_address_book_id(book);
        return call(m_bridge.contacts.get(), &Contacts::ListContacts, request);
    }

    QStringList names(const v1::ListContactsResponse &response)
    {
        QStringList out;
        for (const auto &c : response.contacts()) {
            out << QString::fromStdString(c.display_name());
        }
        return out;
    }

    std::string idOf(const char *name)
    {
        const auto all = list(500).second;
        for (const auto &c : all.contacts()) {
            if (c.display_name() == name) {
                return c.id();
            }
        }
        return {};
    }

    std::pair<grpc::Status, v1::FindByPhoneNumberResponse> find(const char *number)
    {
        v1::FindByPhoneNumberRequest request;
        request.set_number(number);
        return call(m_bridge.contacts.get(), &Contacts::FindByPhoneNumber, request);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_bridge.start(QStringLiteral("Contacts test calendar")));
        QVERIFY(QFile::copy(QStringLiteral(E39PIM_TESTDATA "/contacts.vcf"), vcfPath()));
        QFile::setPermissions(vcfPath(), QFile::ReadOwner | QFile::WriteOwner);
        bool done = false;
        grpc::Status status;
        createResource(QStringLiteral("akonadi_vcard_resource"),
                       QStringLiteral("Test contacts"),
                       {{QStringLiteral("Path"), vcfPath()},
                        {QStringLiteral("DisplayName"), QStringLiteral("Test contacts")},
                        {QStringLiteral("ReadOnly"), false},
                        {QStringLiteral("MonitorFile"), true}},
                       [&](grpc::Status s, const Akonadi::AgentInstance &instance) {
                           status = s;
                           m_resource = instance;
                           done = true;
                       });
        QVERIFY(QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs));
        QVERIFY2(status.ok(), status.error_message().c_str());
        auto *sync = new Akonadi::ResourceSynchronizationJob(m_resource);
        QVERIFY2(sync->exec(), qPrintable(sync->errorString()));
    }

    void cleanupTestCase()
    {
        QVERIFY(m_bridge.stop());
    }

    void addressBooks()
    {
        const auto [status, books] = call(m_bridge.contacts.get(), &Contacts::ListAddressBooks, v1::ListAddressBooksRequest());
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(books.address_books_size(), 1);
        const auto &book = books.address_books(0);
        QCOMPARE(book.account_id(), m_resource.identifier().toStdString());
        QCOMPARE(book.account_name(), "Test contacts");
        QCOMPARE(book.contact_count(), 6);
        QVERIFY(!book.read_only());
        m_bookId = book.id();
    }

    void listContacts()
    {
        auto [status, all] = list();
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(names(all),
                 (QStringList{QStringLiteral("Zoë Adams"), QStringLiteral("Anna Kowalski"), QStringLiteral("René Lévesque"), QStringLiteral("Bob Ng"),
                              QStringLiteral("Prairie Euro Garage"), QStringLiteral("someone@example.org")}));
        QCOMPARE(all.total_count(), 6);
        QVERIFY(all.next_page_token().empty());
        QCOMPARE(all.contacts(1).primary_phone(), "+1 306 555 0123");
        QVERIFY(all.contacts(1).has_photo());

        // Pages of 4: the rest on the second.
        auto [s1, first] = list(4);
        QCOMPARE(first.contacts_size(), 4);
        QVERIFY(!first.next_page_token().empty());
        auto [s2, second] = list(4, first.next_page_token());
        QCOMPARE(names(second), (QStringList{QStringLiteral("Prairie Euro Garage"), QStringLiteral("someone@example.org")}));
        QVERIFY(second.next_page_token().empty());

        QCOMPARE(list(0, {}, m_bookId).second.total_count(), 6);
        QCOMPARE(list(0, {}, "999999").first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(list(501).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(list(0, "x").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void getContact()
    {
        v1::GetContactRequest request;
        request.set_contact_id(idOf("Anna Kowalski"));
        const auto [status, anna] = call(m_bridge.contacts.get(), &Contacts::GetContact, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(anna.summary().address_book_id(), m_bookId);
        QCOMPARE(anna.phones_size(), 2);
        QCOMPARE(anna.phones(0).e164(), "+13065550123");
        QCOMPARE(anna.emails(0).address(), "anna@example.com");
        QCOMPARE(anna.addresses(0).locality(), "Regina");
        QCOMPARE(anna.birthday().year(), 1990);

        request.set_contact_id("999999");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::GetContact, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void search()
    {
        auto search = [this](const char *text) {
            v1::SearchContactsRequest request;
            request.set_text(text);
            return call(m_bridge.contacts.get(), &Contacts::SearchContacts, request);
        };
        QCOMPARE(names(search("lev").second), QStringList{QStringLiteral("René Lévesque")});
        QCOMPARE(names(search("GARAGE").second), (QStringList{QStringLiteral("René Lévesque"), QStringLiteral("Prairie Euro Garage")}));
        // A number: its digits, however the contacts wrote theirs.
        QCOMPARE(names(search("306 555").second),
                 (QStringList{QStringLiteral("Anna Kowalski"), QStringLiteral("René Lévesque"), QStringLiteral("Bob Ng")}));
        QCOMPARE(search("nobody here").second.contacts_size(), 0);
        QCOMPARE(search("  ").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void findByPhoneNumber()
    {
        // Two contacts with that number; exact matches, by name.
        auto [status, both] = find("+13065550123");
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(both.matches_size(), 2);
        QCOMPARE(both.matches(0).contact().display_name(), "Anna Kowalski");
        QCOMPARE(both.matches(0).phone().number(), "+1 306 555 0123");
        QVERIFY(both.matches(0).exact());
        QCOMPARE(both.matches(1).contact().display_name(), "Bob Ng");
        QVERIFY(both.matches(1).exact());

        // Written differently by the phone than in the contact.
        auto rene = find("(306) 555-0188").second;
        QCOMPARE(rene.matches_size(), 1);
        QCOMPARE(rene.matches(0).contact().display_name(), "René Lévesque");
        QVERIFY(rene.matches(0).exact());

        // The contact has the number without its area code: a weak match.
        auto garage = find("+1 306 555 0199").second;
        QCOMPARE(garage.matches_size(), 1);
        QCOMPARE(garage.matches(0).contact().display_name(), "Prairie Euro Garage");
        QVERIFY(!garage.matches(0).exact());

        QCOMPARE(find("+44 7700 900123").second.matches(0).contact().display_name(), "Zoë Adams");
        QCOMPARE(find("+1 306 555 9999").second.matches_size(), 0);
        QCOMPARE(find("private").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void photo()
    {
        v1::GetContactPhotoRequest request;
        request.set_contact_id(idOf("Anna Kowalski"));
        auto [status, photo] = call(m_bridge.contacts.get(), &Contacts::GetContactPhoto, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        // 32 x 24: smaller than the default 128, as is.
        QCOMPARE(photo.width(), 32);
        QCOMPARE(photo.height(), 24);
        QImage image;
        QVERIFY(image.loadFromData(QByteArray::fromStdString(photo.jpeg()), "JPEG"));
        QCOMPARE(image.size(), QSize(32, 24));

        request.set_max_size(16);
        std::tie(status, photo) = call(m_bridge.contacts.get(), &Contacts::GetContactPhoto, request);
        QVERIFY(status.ok());
        QCOMPARE(photo.width(), 16);
        QCOMPARE(photo.height(), 12);

        request.set_max_size(5);
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::GetContactPhoto, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request.set_max_size(0);
        request.set_contact_id(idOf("Prairie Euro Garage"));
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::GetContactPhoto, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void watchContacts()
    {
        StreamReader<v1::ContactNotice> notices([this](grpc::ClientContext *c) {
            return m_bridge.contacts->WatchContacts(c, v1::WatchContactsRequest());
        });
        QVERIFY(notices.waitFor([](const v1::ContactNotice &n) { return n.has_ready(); }));

        // A contact arrives (as from an account's sync).
        KContacts::Addressee carl;
        carl.setUid(QStringLiteral("carl"));
        carl.setGivenName(QStringLiteral("Carl"));
        carl.setFamilyName(QStringLiteral("Carlson"));
        carl.setFormattedName(QStringLiteral("Carl Carlson"));
        carl.insertPhoneNumber(KContacts::PhoneNumber(QStringLiteral("+1 403 555 0142"), KContacts::PhoneNumber::Cell));
        Akonadi::Item item(KContacts::Addressee::mimeType());
        item.setPayload(carl);
        auto *create = new Akonadi::ItemCreateJob(item, Akonadi::Collection(QString::fromStdString(m_bookId).toLongLong()));
        QVERIFY2(create->exec(), qPrintable(create->errorString()));

        const auto changed = notices.waitFor([this](const v1::ContactNotice &n) {
            return n.has_contacts_changed() && n.contacts_changed().address_book_id() == m_bookId;
        }, 30000);
        QVERIFY(changed);
        QTRY_COMPARE_WITH_TIMEOUT(list().second.total_count(), 7, 10000);
        QCOMPARE(find("403-555-0142").second.matches(0).contact().display_name(), "Carl Carlson");
    }

    void createContact()
    {
        v1::CreateContactRequest request;  // no address book: the first writable one
        auto *in = request.mutable_contact();
        in->set_given_name("Dana");
        in->set_family_name("Whitford");
        auto *p = in->add_phones();
        p->set_number("(403) 555-0177");
        p->set_type(v1::PHONE_TYPE_WORK);
        in->add_emails()->set_address("dana@work.example.com");
        auto [status, dana] = call(m_bridge.contacts.get(), &Contacts::CreateContact, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(dana.summary().address_book_id(), m_bookId);
        QCOMPARE(dana.summary().display_name(), "Dana Whitford");
        QCOMPARE(dana.phones(0).e164(), "+14035550177");
        QVERIFY(dana.summary().revision() >= 1);

        // Read your own writes: there right away.
        QVERIFY(names(list().second).contains(QStringLiteral("Dana Whitford")));
        QCOMPARE(find("403 555 0177").second.matches(0).contact().display_name(), "Dana Whitford");
        // The resource writes it to its file.
        QTRY_VERIFY_WITH_TIMEOUT([this] {
            QFile f(vcfPath());
            return f.open(QIODevice::ReadOnly) && f.readAll().contains("Whitford");
        }(), 30000);

        // Nothing to call it by; a bad field; an unknown book.
        request.mutable_contact()->Clear();
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::CreateContact, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request.mutable_contact()->add_emails()->set_address("nope");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::CreateContact, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request.set_address_book_id("999999");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::CreateContact, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void updateContact()
    {
        v1::GetContactRequest get;
        get.set_contact_id(idOf("Anna Kowalski"));
        const auto before = call(m_bridge.contacts.get(), &Contacts::GetContact, get).second;

        // Only the nickname and the numbers; the rest (picture, e-mail,
        // address) stays.
        v1::UpdateContactRequest request;
        request.set_contact_id(before.summary().id());
        request.set_revision(before.summary().revision());
        request.mutable_contact()->set_nickname("Ania");
        request.mutable_contact()->set_given_name("ignored: not in the mask");
        auto *p = request.mutable_contact()->add_phones();
        p->set_number("+1 306 555 0999");
        p->set_type(v1::PHONE_TYPE_MOBILE);
        request.mutable_update_mask()->add_paths("nickname");
        request.mutable_update_mask()->add_paths("phones");
        auto [status, after] = call(m_bridge.contacts.get(), &Contacts::UpdateContact, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(after.nickname(), "Ania");
        QCOMPARE(after.summary().display_name(), "Anna Kowalski");
        QCOMPARE(after.phones_size(), 1);
        QCOMPARE(after.phones(0).e164(), "+13065550999");
        QCOMPARE(after.emails(0).address(), "anna@example.com");
        QCOMPARE(after.addresses(0).locality(), "Regina");
        QVERIFY(after.summary().has_photo());
        QVERIFY(after.summary().revision() > before.summary().revision());

        // Right away: the new number finds her, the old one doesn't.
        QCOMPARE(find("306 555 0999").second.matches(0).contact().display_name(), "Anna Kowalski");
        const auto oldNumber = find("+13065550123").second;
        for (const auto &m : oldNumber.matches()) {
            QVERIFY(m.contact().display_name() != "Anna Kowalski");
        }
        // The picture is still in the file.
        QTRY_VERIFY_WITH_TIMEOUT([this] {
            QFile f(vcfPath());
            const QByteArray data = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
            return data.contains("Ania") && data.contains("PHOTO");
        }(), 30000);

        // Based on the old revision: refused.
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::UpdateContact, request).first.error_code(), grpc::StatusCode::ABORTED);
        request.set_revision(0);
        request.mutable_update_mask()->add_paths("uid");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::UpdateContact, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request.set_contact_id("999999");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::UpdateContact, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void deleteContact()
    {
        const std::string id = idOf("Dana Whitford");
        v1::GetContactRequest get;
        get.set_contact_id(id);
        const auto dana = call(m_bridge.contacts.get(), &Contacts::GetContact, get).second;

        v1::DeleteContactRequest request;
        request.set_contact_id(id);
        request.set_revision(-1);
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::DeleteContact, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        request.set_revision(dana.summary().revision() + 1);
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::DeleteContact, request).first.error_code(), grpc::StatusCode::ABORTED);
        request.set_revision(dana.summary().revision());
        const auto status = call(m_bridge.contacts.get(), &Contacts::DeleteContact, request).first;
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!names(list().second).contains(QStringLiteral("Dana Whitford")));
        QCOMPARE(find("403 555 0177").second.matches_size(), 0);
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::DeleteContact, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void readOnlyAddressBook()
    {
        const QString path = m_dir.filePath(QStringLiteral("readonly.vcf"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("BEGIN:VCARD\nVERSION:3.0\nUID:ro\nN:Only;Read;;;\nFN:Read Only\nEND:VCARD\n");
        file.close();
        bool done = false;
        grpc::Status status;
        Akonadi::AgentInstance resource;
        createResource(QStringLiteral("akonadi_vcard_resource"),
                       QStringLiteral("Read-only contacts"),
                       {{QStringLiteral("Path"), path}, {QStringLiteral("DisplayName"), QStringLiteral("Read-only contacts")}, {QStringLiteral("ReadOnly"), true}},
                       [&](grpc::Status s, const Akonadi::AgentInstance &instance) {
                           status = s;
                           resource = instance;
                           done = true;
                       });
        QVERIFY(QTest::qWaitFor([&] { return done; }, AkonadiTimeoutMs));
        QVERIFY2(status.ok(), status.error_message().c_str());
        auto *sync = new Akonadi::ResourceSynchronizationJob(resource);
        QVERIFY(sync->exec());

        std::string bookId;
        bool readOnly = false;
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            const auto books = call(m_bridge.contacts.get(), &Contacts::ListAddressBooks, v1::ListAddressBooksRequest()).second;
            for (const auto &b : books.address_books()) {
                if (b.account_id() == resource.identifier().toStdString() && b.contact_count() == 1) {
                    bookId = b.id();
                    readOnly = b.read_only();
                    return true;
                }
            }
            return false;
        }(), 30000);
        QVERIFY(readOnly);

        v1::CreateContactRequest create;
        create.set_address_book_id(bookId);
        create.mutable_contact()->set_given_name("Nobody");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::CreateContact, create).first.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
        v1::UpdateContactRequest update;
        update.set_contact_id(idOf("Read Only"));
        update.mutable_contact()->set_nickname("x");
        update.mutable_update_mask()->add_paths("nickname");
        QCOMPARE(call(m_bridge.contacts.get(), &Contacts::UpdateContact, update).first.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    }
};

QTEST_MAIN(ContactServiceTest)
#include "contactservice_test.moc"
