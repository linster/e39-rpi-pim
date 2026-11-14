#include "contacts.h"

#include "akonadiutil.h"

#include <KContacts/Address>
#include <KContacts/Email>
#include <KContacts/PhoneNumber>
#include <KContacts/Picture>
#include <KContacts/ResourceLocatorUrl>

#include <QRegularExpression>
#include <QStringList>

namespace e39pim::contacts {

namespace {

v1::PhoneType phoneType(KContacts::PhoneNumber::Type type)
{
    using P = KContacts::PhoneNumber;
    if (type & P::Fax) {
        return v1::PHONE_TYPE_FAX;
    }
    if (type & P::Cell) {
        return v1::PHONE_TYPE_MOBILE;
    }
    if (type & P::Pager) {
        return v1::PHONE_TYPE_PAGER;
    }
    if (type & P::Car) {
        return v1::PHONE_TYPE_CAR;
    }
    if (type & P::Work) {
        return v1::PHONE_TYPE_WORK;
    }
    if (type & P::Home) {
        return v1::PHONE_TYPE_HOME;
    }
    return v1::PHONE_TYPE_OTHER;
}

v1::EmailType emailType(KContacts::Email::Type type)
{
    if (type & KContacts::Email::Home) {
        return v1::EMAIL_TYPE_HOME;
    }
    if (type & KContacts::Email::Work) {
        return v1::EMAIL_TYPE_WORK;
    }
    return v1::EMAIL_TYPE_OTHER;
}

v1::AddressType addressType(KContacts::Address::Type type)
{
    if (type & KContacts::Address::Home) {
        return v1::ADDRESS_TYPE_HOME;
    }
    if (type & KContacts::Address::Work) {
        return v1::ADDRESS_TYPE_WORK;
    }
    return v1::ADDRESS_TYPE_OTHER;
}

QString nameOf(const KContacts::Addressee &a)
{
    if (const QString name = a.formattedName().simplified(); !name.isEmpty()) {
        return name;
    }
    const QString assembled = QStringList{a.prefix(), a.givenName(), a.additionalName(), a.familyName(), a.suffix()}
                                  .filter(QRegularExpression(QStringLiteral("\\S")))
                                  .join(u' ')
                                  .simplified();
    return assembled;
}

void add(QString &haystack, const QString &text)
{
    if (!text.isEmpty()) {
        haystack += fold(text);
        haystack += u'\n';
    }
}

} // namespace

QString displayName(const KContacts::Addressee &a)
{
    for (const QString &candidate : {nameOf(a), a.organization().simplified(), a.nickName().simplified(), a.preferredEmail()}) {
        if (!candidate.isEmpty()) {
            return candidate;
        }
    }
    const auto phones = a.phoneNumbers();
    if (!phones.isEmpty()) {
        return phones.first().number();
    }
    return QStringLiteral("(no name)");
}

QString fold(const QString &text)
{
    const QString decomposed = text.normalized(QString::NormalizationForm_KD);
    QString out;
    out.reserve(decomposed.size());
    for (const QChar c : decomposed) {
        if (c.category() != QChar::Mark_NonSpacing) {
            out += c;
        }
    }
    return out.toCaseFolded();
}

QString sortKey(const KContacts::Addressee &a)
{
    const QString family = a.familyName().simplified();
    const QString key = family.isEmpty() ? displayName(a) : family + u' ' + a.givenName().simplified();
    return fold(key).toUpper().trimmed();
}

v1::Contact contactOf(const KContacts::Addressee &a, qint64 itemId, qint64 addressBookId, const phone::Numbers &numbers)
{
    v1::Contact contact;
    auto *summary = contact.mutable_summary();
    summary->set_id(toApiId(itemId));
    summary->set_address_book_id(toApiId(addressBookId));
    summary->set_display_name(displayName(a).toStdString());
    summary->set_sort_key(sortKey(a).toStdString());
    summary->set_given_name(a.givenName().simplified().toStdString());
    summary->set_family_name(a.familyName().simplified().toStdString());
    summary->set_organization(a.organization().simplified().toStdString());
    summary->set_has_photo(!a.photo().isEmpty());

    contact.set_nickname(a.nickName().simplified().toStdString());
    contact.set_title(a.title().simplified().toStdString());
    contact.set_note(a.note().toStdString());

    const auto phones = a.phoneNumbers();
    QString primaryPhone;
    for (const auto &p : phones) {
        const QString number = p.number().trimmed();
        if (number.isEmpty()) {
            continue;
        }
        auto *out = contact.add_phones();
        out->set_number(number.toStdString());
        out->set_e164(numbers.e164(number).toStdString());
        out->set_type(phoneType(p.type()));
        out->set_preferred(p.isPreferred());
        if (primaryPhone.isEmpty()) {
            primaryPhone = number;
        }
    }
    // The preferred one if there is one, else the first.
    for (const auto &p : contact.phones()) {
        if (p.preferred()) {
            primaryPhone = QString::fromStdString(p.number());
            break;
        }
    }
    summary->set_primary_phone(primaryPhone.toStdString());

    const auto emails = a.emailList();
    for (const auto &e : emails) {
        const QString address = e.mail().trimmed();
        if (address.isEmpty()) {
            continue;
        }
        auto *out = contact.add_emails();
        out->set_address(address.toStdString());
        out->set_type(emailType(e.type()));
        out->set_preferred(e.isPreferred());
    }
    summary->set_primary_email(a.preferredEmail().trimmed().toStdString());

    const auto addresses = a.addresses();
    for (const auto &ad : addresses) {
        if (ad.isEmpty()) {
            continue;
        }
        auto *out = contact.add_addresses();
        out->set_type(addressType(ad.type()));
        out->set_street(ad.street().toStdString());
        out->set_locality(ad.locality().toStdString());
        out->set_region(ad.region().toStdString());
        out->set_postal_code(ad.postalCode().toStdString());
        out->set_country(ad.country().toStdString());
        out->set_label(ad.label().simplified().toStdString());
        QString formatted = ad.formatted(KContacts::AddressFormatStyle::SingleLineInternational).simplified();
        if (formatted.isEmpty()) {
            formatted = QStringList{ad.street(), ad.locality(), ad.region(), ad.postalCode(), ad.country()}
                            .filter(QRegularExpression(QStringLiteral("\\S")))
                            .join(QStringLiteral(", "))
                            .simplified();
        }
        out->set_formatted(formatted.toStdString());
    }

    if (const QDateTime birthday = a.birthday(); birthday.isValid()) {
        setDate(contact.mutable_birthday(), birthday.date());
    }
    const auto urls = a.extraUrlList();
    for (const auto &url : urls) {
        if (!url.url().isEmpty()) {
            contact.add_urls(url.url().toString().toStdString());
        }
    }
    return contact;
}

bool matches(const v1::Contact &contact, const QString &folded, const QString &digits)
{
    if (!folded.isEmpty()) {
        QString haystack;
        const auto &s = contact.summary();
        for (const auto *field : {&s.display_name(), &s.given_name(), &s.family_name(), &s.organization(), &contact.nickname()}) {
            add(haystack, QString::fromStdString(*field));
        }
        for (const auto &e : contact.emails()) {
            add(haystack, QString::fromStdString(e.address()));
        }
        if (haystack.contains(folded)) {
            return true;
        }
    }
    if (digits.size() >= 3) {
        for (const auto &p : contact.phones()) {
            if (phone::Numbers::digits(QString::fromStdString(p.number())).contains(digits)) {
                return true;
            }
        }
    }
    return false;
}

bool lessThan(const v1::ContactSummary &a, const v1::ContactSummary &b)
{
    // Plain comparison: the keys are folded and upper case already, and the
    // order must not depend on the locale (the container has none).
    if (a.sort_key() != b.sort_key()) {
        return a.sort_key() < b.sort_key();
    }
    if (a.display_name() != b.display_name()) {
        return a.display_name() < b.display_name();
    }
    return a.id() < b.id();
}

} // namespace e39pim::contacts
