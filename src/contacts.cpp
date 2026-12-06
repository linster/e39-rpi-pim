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

v1::Contact contactOf(const KContacts::Addressee &a, qint64 itemId, qint64 addressBookId, const phone::Numbers &numbers, qint64 revision)
{
    v1::Contact contact;
    auto *summary = contact.mutable_summary();
    summary->set_id(toApiId(itemId));
    summary->set_revision(revision);
    summary->set_address_book_id(toApiId(addressBookId));
    summary->set_display_name(displayName(a).toStdString());
    summary->set_sort_key(sortKey(a).toStdString());
    summary->set_given_name(a.givenName().simplified().toStdString());
    summary->set_family_name(a.familyName().simplified().toStdString());
    summary->set_organization(a.organization().simplified().toStdString());
    // Only embedded pictures can be served by GetContactPhoto (URL photos
    // aren't downloaded yet).
    summary->set_has_photo(a.photo().isIntern() && !a.photo().data().isNull());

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
        const QDate d = birthday.date();
        // KContacts stores year-less birthdays (vCard BDAY:--MMDD) with year -1.
        auto *out = contact.mutable_birthday();
        out->set_year(d.year() < 0 ? 0 : d.year());
        out->set_month(d.month());
        out->set_day(d.day());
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

const QStringList &editableFields()
{
    static const QStringList fields{
        QStringLiteral("given_name"), QStringLiteral("family_name"), QStringLiteral("organization"), QStringLiteral("nickname"),
        QStringLiteral("title"),      QStringLiteral("phones"),      QStringLiteral("emails"),       QStringLiteral("addresses"),
        QStringLiteral("birthday"),   QStringLiteral("note"),        QStringLiteral("urls"),
    };
    return fields;
}

namespace {

KContacts::PhoneNumber::Type phoneFlags(v1::PhoneType type)
{
    using P = KContacts::PhoneNumber;
    switch (type) {
    case v1::PHONE_TYPE_MOBILE:
        return P::Cell;
    case v1::PHONE_TYPE_HOME:
        return P::Home;
    case v1::PHONE_TYPE_WORK:
        return P::Work;
    case v1::PHONE_TYPE_FAX:
        return P::Fax;
    case v1::PHONE_TYPE_PAGER:
        return P::Pager;
    case v1::PHONE_TYPE_CAR:
        return P::Car;
    default:
        // MAIN, OTHER: a voice number (vCard has no "main").
        return P::Voice;
    }
}

QString assembledName(const KContacts::Addressee &a)
{
    return QStringList{a.prefix(), a.givenName(), a.additionalName(), a.familyName(), a.suffix()}
        .filter(QRegularExpression(QStringLiteral("\\S")))
        .join(u' ')
        .simplified();
}

QString text(const std::string &s)
{
    return QString::fromStdString(s).trimmed();
}

} // namespace

QString applyFields(KContacts::Addressee &a, const v1::ContactFields &in, const QStringList &fields)
{
    const QStringList &paths = fields.isEmpty() ? editableFields() : fields;
    for (const QString &path : paths) {
        if (!editableFields().contains(path)) {
            return QStringLiteral("%1 can't be changed").arg(path);
        }
    }
    auto wants = [&paths](const char *field) {
        return paths.contains(QLatin1StringView(field));
    };
    // The formatted name follows the parts, unless someone gave it another
    // one (then it's kept, like the account's own data).
    const bool nameWasAssembled = a.formattedName().simplified().isEmpty() || a.formattedName().simplified() == assembledName(a);
    if (wants("given_name")) {
        a.setGivenName(text(in.given_name()));
    }
    if (wants("family_name")) {
        a.setFamilyName(text(in.family_name()));
    }
    if ((wants("given_name") || wants("family_name")) && nameWasAssembled) {
        a.setFormattedName(assembledName(a));
    }
    if (wants("organization")) {
        a.setOrganization(text(in.organization()));
    }
    if (wants("nickname")) {
        a.setNickName(text(in.nickname()));
    }
    if (wants("title")) {
        a.setTitle(text(in.title()));
    }
    if (wants("phones")) {
        KContacts::PhoneNumber::List phones;
        for (const auto &p : in.phones()) {
            const QString number = text(p.number());
            if (number.isEmpty()) {
                continue;
            }
            if (phone::Numbers::digits(number).isEmpty()) {
                return QStringLiteral("Not a phone number: %1").arg(number);
            }
            auto type = phoneFlags(p.type());
            if (p.preferred()) {
                type |= KContacts::PhoneNumber::Pref;
            }
            phones.append(KContacts::PhoneNumber(number, type));
        }
        a.setPhoneNumbers(phones);
    }
    if (wants("emails")) {
        KContacts::Email::List emails;
        for (const auto &e : in.emails()) {
            const QString address = text(e.address());
            if (address.isEmpty()) {
                continue;
            }
            if (!address.contains(u'@') || address.contains(u' ')) {
                return QStringLiteral("Not an e-mail address: %1").arg(address);
            }
            KContacts::Email email(address);
            email.setType(e.type() == v1::EMAIL_TYPE_HOME   ? KContacts::Email::Home
                              : e.type() == v1::EMAIL_TYPE_WORK ? KContacts::Email::Work
                                                                : KContacts::Email::Other);
            email.setPreferred(e.preferred());
            emails.append(email);
        }
        a.setEmailList(emails);
    }
    if (wants("addresses")) {
        KContacts::Address::List addresses;
        for (const auto &ad : in.addresses()) {
            KContacts::Address address;
            address.setType(ad.type() == v1::ADDRESS_TYPE_HOME   ? KContacts::Address::Home
                                : ad.type() == v1::ADDRESS_TYPE_WORK ? KContacts::Address::Work
                                                                     : KContacts::Address::Type());
            address.setStreet(text(ad.street()));
            address.setLocality(text(ad.locality()));
            address.setRegion(text(ad.region()));
            address.setPostalCode(text(ad.postal_code()));
            address.setCountry(text(ad.country()));
            address.setLabel(text(ad.label()));
            if (!address.isEmpty()) {
                addresses.append(address);
            }
        }
        a.setAddresses(addresses);
    }
    if (wants("birthday")) {
        if (in.has_birthday()) {
            // Year 0 means "year unknown" (contacts.proto); Qt's QDate has no
            // year 0 and KContacts uses -1 for year-less birthdays.
            const int inYear = in.birthday().year();
            const QDate date(inYear == 0 ? -1 : inYear, in.birthday().month(), in.birthday().day());
            if (inYear < 0 || !date.isValid()) {
                return QStringLiteral("Not a date: %1-%2-%3").arg(inYear).arg(in.birthday().month()).arg(in.birthday().day());
            }
            a.setBirthday(date);
        } else {
            a.setBirthday(QDateTime());
        }
    }
    if (wants("note")) {
        a.setNote(QString::fromStdString(in.note()));
    }
    if (wants("urls")) {
        KContacts::ResourceLocatorUrl::List urls;
        for (const auto &u : in.urls()) {
            const QUrl url(text(u), QUrl::StrictMode);
            if (url.isEmpty()) {
                continue;
            }
            if (!url.isValid() || url.scheme().isEmpty()) {
                return QStringLiteral("Not a URL: %1").arg(QString::fromStdString(u));
            }
            KContacts::ResourceLocatorUrl locator;
            locator.setUrl(url);
            urls.append(locator);
        }
        a.setExtraUrlList(urls);
    }
    // vCard 3 needs a formatted name: what the contact is called by.
    if (a.formattedName().simplified().isEmpty() && hasIdentity(a)) {
        a.setFormattedName(displayName(a));
    }
    return {};
}

bool hasIdentity(const KContacts::Addressee &a)
{
    return !assembledName(a).isEmpty() || !a.formattedName().simplified().isEmpty() || !a.organization().simplified().isEmpty()
        || !a.nickName().simplified().isEmpty() || !a.emails().isEmpty() || !a.phoneNumbers().isEmpty();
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
