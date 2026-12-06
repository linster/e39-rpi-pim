// Contacts without Akonadi: testdata/contacts.vcf through KContacts ->
// contacts.proto (src/contacts.cpp), and phone-number matching
// (src/phonenumbers.cpp).

#include "contacts.h"
#include "phonenumbers.h"

#include <KContacts/VCardConverter>

#include <QFile>
#include <QTest>

using namespace e39pim;

class ContactsTest : public QObject
{
    Q_OBJECT

    QList<v1::Contact> m_contacts;
    phone::Numbers m_numbers{QStringLiteral("CA")};

    const v1::Contact &byUid(const char *name) const
    {
        for (const auto &c : m_contacts) {
            if (c.summary().display_name() == name) {
                return c;
            }
        }
        qFatal("no contact %s", name);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QFile file(QStringLiteral(E39PIM_TESTDATA "/contacts.vcf"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto addressees = KContacts::VCardConverter().parseVCards(file.readAll());
        QCOMPARE(addressees.size(), 6);
        qint64 id = 1;
        for (const auto &a : addressees) {
            m_contacts.append(contacts::contactOf(a, id++, 42, m_numbers));
        }
    }

    void names()
    {
        QStringList names;
        for (const auto &c : m_contacts) {
            names << QString::fromStdString(c.summary().display_name());
        }
        QCOMPARE(names,
                 (QStringList{QStringLiteral("Anna Kowalski"), QStringLiteral("René Lévesque"), QStringLiteral("Prairie Euro Garage"),
                              QStringLiteral("Zoë Adams"), QStringLiteral("someone@example.org"), QStringLiteral("Bob Ng")}));
        const auto &rene = byUid("René Lévesque");
        QCOMPARE(rene.summary().sort_key(), "LEVESQUE RENE");
        QCOMPARE(rene.summary().organization(), "Garage Lévesque");
        QCOMPARE(rene.title(), "Mechanic");
        QCOMPARE(byUid("Prairie Euro Garage").summary().sort_key(), "PRAIRIE EURO GARAGE");
        QCOMPARE(byUid("someone@example.org").summary().sort_key(), "SOMEONE@EXAMPLE.ORG");
        QCOMPARE(byUid("Anna Kowalski").summary().address_book_id(), "42");
    }

    void sorting()
    {
        auto list = m_contacts;
        std::sort(list.begin(), list.end(), [](const v1::Contact &a, const v1::Contact &b) {
            return contacts::lessThan(a.summary(), b.summary());
        });
        QStringList order;
        for (const auto &c : list) {
            order << QString::fromStdString(c.summary().display_name());
        }
        QCOMPARE(order,
                 (QStringList{QStringLiteral("Zoë Adams"), QStringLiteral("Anna Kowalski"), QStringLiteral("René Lévesque"),
                              QStringLiteral("Bob Ng"), QStringLiteral("Prairie Euro Garage"), QStringLiteral("someone@example.org")}));
    }

    void details()
    {
        const auto &anna = byUid("Anna Kowalski");
        QCOMPARE(anna.nickname(), "Annie");
        QCOMPARE(anna.phones_size(), 2);
        QCOMPARE(anna.phones(0).number(), "+1 306 555 0123");
        QCOMPARE(anna.phones(0).e164(), "+13065550123");
        QCOMPARE(anna.phones(0).type(), v1::PHONE_TYPE_MOBILE);
        QCOMPARE(anna.phones(1).e164(), "+13065550177");
        QCOMPARE(anna.phones(1).type(), v1::PHONE_TYPE_HOME);
        QCOMPARE(anna.summary().primary_phone(), "+1 306 555 0123");
        QCOMPARE(anna.summary().primary_email(), "anna@example.com");
        QCOMPARE(anna.emails(0).type(), v1::EMAIL_TYPE_HOME);
        QVERIFY(anna.emails(0).preferred());
        QCOMPARE(anna.addresses_size(), 1);
        const auto &home = anna.addresses(0);
        QCOMPARE(home.type(), v1::ADDRESS_TYPE_HOME);
        QCOMPARE(home.street(), "123 Main St");
        QCOMPARE(home.locality(), "Regina");
        QCOMPARE(home.postal_code(), "S4P 1A1");
        QVERIFY2(QString::fromStdString(home.formatted()).contains(QLatin1StringView("123 Main St")), home.formatted().c_str());
        QVERIFY2(QString::fromStdString(home.formatted()).contains(QLatin1StringView("Regina")), home.formatted().c_str());
        QCOMPARE(anna.birthday().year(), 1990);
        QCOMPARE(anna.birthday().month(), 5);
        QCOMPARE(anna.birthday().day(), 17);
        QVERIFY(anna.summary().has_photo());

        const auto &garage = byUid("Prairie Euro Garage");
        QCOMPARE(garage.phones(0).type(), v1::PHONE_TYPE_WORK);
        // 7 digits: not a whole Canadian number.
        QVERIFY(garage.phones(0).e164().empty());
        QCOMPARE(garage.urls(0), "https://garage.example");
        QVERIFY(!garage.summary().has_photo());

        QCOMPARE(byUid("Zoë Adams").phones(0).e164(), "+447700900123");
        QCOMPARE(byUid("Bob Ng").phones(1).type(), v1::PHONE_TYPE_FAX);
        QCOMPARE(byUid("Bob Ng").note(), "Shares a phone with Anna.");
    }

    void search()
    {
        auto found = [this](const QString &text) {
            const QString folded = contacts::fold(text);
            const QString digits = phone::Numbers::digits(text);
            QStringList names;
            for (const auto &c : m_contacts) {
                if (contacts::matches(c, folded, digits)) {
                    names << QString::fromStdString(c.summary().display_name());
                }
            }
            return names;
        };
        // Accents and case don't matter, either way.
        QCOMPARE(found(QStringLiteral("levesque")), QStringList{QStringLiteral("René Lévesque")});
        QCOMPARE(found(QStringLiteral("ZOE")), QStringList{QStringLiteral("Zoë Adams")});
        QCOMPARE(found(QStringLiteral("annie")), QStringList{QStringLiteral("Anna Kowalski")});
        QCOMPARE(found(QStringLiteral("example.org")), QStringList{QStringLiteral("someone@example.org")});
        QCOMPARE(found(QStringLiteral("garage")), (QStringList{QStringLiteral("René Lévesque"), QStringLiteral("Prairie Euro Garage")}));
        // Digits in numbers, however they're written.
        QCOMPARE(found(QStringLiteral("5550123")), (QStringList{QStringLiteral("Anna Kowalski"), QStringLiteral("Bob Ng")}));
        QCOMPARE(found(QStringLiteral("555-0188")), QStringList{QStringLiteral("René Lévesque")});
        QVERIFY(found(QStringLiteral("nobody")).isEmpty());
    }

    void createFromFields()
    {
        v1::ContactFields in;
        in.set_given_name(" Dana ");
        in.set_family_name("Whitford");
        in.set_organization("Work");
        auto *p = in.add_phones();
        p->set_number("(403) 555-0142");
        p->set_type(v1::PHONE_TYPE_WORK);
        p->set_preferred(true);
        auto *e = in.add_emails();
        e->set_address("dana@work.example.com");
        e->set_type(v1::EMAIL_TYPE_WORK);
        auto *ad = in.add_addresses();
        ad->set_type(v1::ADDRESS_TYPE_WORK);
        ad->set_street("9 Jasper Ave");
        ad->set_locality("Edmonton");
        ad->set_region("AB");
        in.mutable_birthday()->set_year(1985);
        in.mutable_birthday()->set_month(2);
        in.mutable_birthday()->set_day(28);
        in.add_urls("https://work.example.com/dana");
        in.set_note("Manager");

        KContacts::Addressee a;
        QCOMPARE(contacts::applyFields(a, in), QString());
        QVERIFY(contacts::hasIdentity(a));
        const auto c = contacts::contactOf(a, 7, 42, m_numbers, 3);
        QCOMPARE(c.summary().display_name(), "Dana Whitford");
        QCOMPARE(c.summary().sort_key(), "WHITFORD DANA");
        QCOMPARE(c.summary().revision(), 3);
        QCOMPARE(c.phones(0).e164(), "+14035550142");
        QCOMPARE(c.phones(0).type(), v1::PHONE_TYPE_WORK);
        QVERIFY(c.phones(0).preferred());
        QCOMPARE(c.emails(0).type(), v1::EMAIL_TYPE_WORK);
        QCOMPARE(c.addresses(0).type(), v1::ADDRESS_TYPE_WORK);
        QCOMPARE(c.addresses(0).locality(), "Edmonton");
        QCOMPARE(c.birthday().day(), 28);
        QCOMPARE(c.urls(0), "https://work.example.com/dana");
        QCOMPARE(c.note(), "Manager");

        // Survives a round trip through a vCard (what the resource stores).
        const QByteArray vcard = KContacts::VCardConverter().exportVCard(a, KContacts::VCardConverter::v3_0);
        const auto back = contacts::contactOf(KContacts::VCardConverter().parseVCard(vcard), 7, 42, m_numbers);
        QCOMPARE(back.summary().display_name(), "Dana Whitford");
        QCOMPARE(back.phones(0).type(), v1::PHONE_TYPE_WORK);
        QCOMPARE(back.addresses(0).street(), "9 Jasper Ave");

        // Year-less birthday (year = 0) round-trips cleanly.
        v1::ContactFields yearless;
        yearless.set_given_name("Sam");
        yearless.mutable_birthday()->set_year(0);
        yearless.mutable_birthday()->set_month(5);
        yearless.mutable_birthday()->set_day(15);
        KContacts::Addressee b;
        QCOMPARE(contacts::applyFields(b, yearless), QString());
        const auto yearlessOut = contacts::contactOf(b, 8, 42, m_numbers);
        QCOMPARE(yearlessOut.birthday().year(), 0);
        QCOMPARE(yearlessOut.birthday().month(), 5);
        QCOMPARE(yearlessOut.birthday().day(), 15);
        const QByteArray v4 = KContacts::VCardConverter().exportVCard(b, KContacts::VCardConverter::v4_0);
        const auto v4Back = contacts::contactOf(KContacts::VCardConverter().parseVCard(v4), 8, 42, m_numbers);
        QCOMPARE(v4Back.birthday().year(), 0);
        QCOMPARE(v4Back.birthday().month(), 5);
        QCOMPARE(v4Back.birthday().day(), 15);

        // URL-only photo (not embedded) must not report has_photo.
        KContacts::Addressee urlPhoto;
        urlPhoto.setFormattedName(QStringLiteral("Remote Photo"));
        urlPhoto.setPhoto(KContacts::Picture(QStringLiteral("https://example.com/avatar.jpg")));
        QVERIFY(!contacts::contactOf(urlPhoto, 9, 42, m_numbers).summary().has_photo());
    }

    void updateKeepsTheRest()
    {
        QFile file(QStringLiteral(E39PIM_TESTDATA "/contacts.vcf"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        auto anna = KContacts::VCardConverter().parseVCards(file.readAll()).first();

        // Only the phones.
        v1::ContactFields in;
        in.set_given_name("ignored");
        auto *p = in.add_phones();
        p->set_number("+1 306 555 0999");
        p->set_type(v1::PHONE_TYPE_MOBILE);
        QCOMPARE(contacts::applyFields(anna, in, {QStringLiteral("phones")}), QString());
        QCOMPARE(anna.phoneNumbers().size(), 1);
        QCOMPARE(anna.givenName(), QStringLiteral("Anna"));
        QCOMPARE(anna.uid(), QStringLiteral("anna-kowalski"));
        QVERIFY(!anna.photo().isEmpty());
        QCOMPARE(anna.emails(), QStringList{QStringLiteral("anna@example.com")});
        QCOMPARE(anna.nickName(), QStringLiteral("Annie"));

        // The name: the formatted name follows.
        in.set_given_name("Anne");
        in.set_family_name("Kowalska");
        QCOMPARE(contacts::applyFields(anna, in, {QStringLiteral("given_name"), QStringLiteral("family_name")}), QString());
        QCOMPARE(contacts::displayName(anna), QStringLiteral("Anne Kowalska"));
        // Clearing the birthday.
        QCOMPARE(contacts::applyFields(anna, v1::ContactFields(), {QStringLiteral("birthday")}), QString());
        QVERIFY(!anna.birthday().isValid());

        // A formatted name of the account's own is kept.
        anna.setFormattedName(QStringLiteral("Dr. A. Kowalska"));
        in.set_given_name("Ann");
        QCOMPARE(contacts::applyFields(anna, in, {QStringLiteral("given_name")}), QString());
        QCOMPARE(contacts::displayName(anna), QStringLiteral("Dr. A. Kowalska"));
    }

    void badFields()
    {
        KContacts::Addressee a;
        v1::ContactFields in;
        QVERIFY(!contacts::applyFields(a, in, {QStringLiteral("uid")}).isEmpty());
        in.add_phones()->set_number("call me");
        QVERIFY(contacts::applyFields(a, in, {QStringLiteral("phones")}).contains(QLatin1StringView("call me")));
        in.Clear();
        in.add_emails()->set_address("not an address");
        QVERIFY(!contacts::applyFields(a, in, {QStringLiteral("emails")}).isEmpty());
        in.Clear();
        in.mutable_birthday()->set_month(13);
        QVERIFY(!contacts::applyFields(a, in, {QStringLiteral("birthday")}).isEmpty());
        in.Clear();
        in.mutable_birthday()->set_year(-1);
        in.mutable_birthday()->set_month(5);
        in.mutable_birthday()->set_day(15);
        QVERIFY(!contacts::applyFields(a, in, {QStringLiteral("birthday")}).isEmpty());
        in.Clear();
        in.add_urls("no scheme");
        QVERIFY(!contacts::applyFields(a, in, {QStringLiteral("urls")}).isEmpty());

        // Nothing to call it by.
        KContacts::Addressee empty;
        QCOMPARE(contacts::applyFields(empty, v1::ContactFields()), QString());
        QVERIFY(!contacts::hasIdentity(empty));
        v1::ContactFields phoneOnly;
        phoneOnly.add_phones()->set_number("555-0100");
        QCOMPARE(contacts::applyFields(empty, phoneOnly), QString());
        QVERIFY(contacts::hasIdentity(empty));
        QCOMPARE(contacts::displayName(empty), QStringLiteral("555-0100"));
    }

    void phoneNumbers()
    {
        QCOMPARE(m_numbers.e164(QStringLiteral("(306) 555-0123")), QStringLiteral("+13065550123"));
        QCOMPARE(m_numbers.e164(QStringLiteral("1-306-555-0123")), QStringLiteral("+13065550123"));
        QCOMPARE(m_numbers.e164(QStringLiteral("+44 7700 900123")), QStringLiteral("+447700900123"));
        QVERIFY(m_numbers.e164(QStringLiteral("555-0123")).isEmpty());
        QVERIFY(m_numbers.e164(QStringLiteral("12")).isEmpty());
        QVERIFY(m_numbers.e164(QStringLiteral("not a number")).isEmpty());

        using phone::Match;
        QCOMPARE(m_numbers.match(QStringLiteral("+13065550123"), QStringLiteral("(306) 555-0123")), Match::Exact);
        QCOMPARE(m_numbers.match(QStringLiteral("3065550123"), QStringLiteral("+1 306 555 0123")), Match::Exact);
        // Without the area code: the same local number, weaker.
        QCOMPARE(m_numbers.match(QStringLiteral("+13065550199"), QStringLiteral("555-0199")), Match::Weak);
        QCOMPARE(m_numbers.match(QStringLiteral("+13065550123"), QStringLiteral("+13065550124")), Match::None);
        QCOMPARE(m_numbers.match(QStringLiteral("+13065550123"), QStringLiteral("+44 7700 900123")), Match::None);

        QCOMPARE(phone::Numbers::tailKey(QStringLiteral("+1 (306) 555-0123")), QStringLiteral("5550123"));
        QCOMPARE(phone::Numbers::digits(QStringLiteral("+1 (306) 555-0123")), QStringLiteral("13065550123"));
    }
};

QTEST_GUILESS_MAIN(ContactsTest)
#include "contacts_test.moc"
