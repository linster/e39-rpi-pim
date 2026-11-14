#include "phonenumbers.h"

#include <phonenumbers/phonenumber.pb.h>
#include <phonenumbers/phonenumberutil.h>

namespace e39pim::phone {

namespace {

using i18n::phonenumbers::PhoneNumber;
using i18n::phonenumbers::PhoneNumberUtil;

constexpr int TailLength = 7;
// Shorter isn't a phone number anyone calls from (short codes aside).
constexpr int MinDigits = 4;

const PhoneNumberUtil &util()
{
    return *PhoneNumberUtil::GetInstance();
}

bool parse(const QString &number, const std::string &region, PhoneNumber *out)
{
    if (Numbers::digits(number).size() < MinDigits) {
        return false;
    }
    return util().Parse(number.toStdString(), region, out) == PhoneNumberUtil::NO_PARSING_ERROR;
}

} // namespace

QString defaultRegion()
{
    const QString region = qEnvironmentVariable("E39PIM_PHONE_REGION").trimmed().toUpper();
    return region.isEmpty() ? QStringLiteral("CA") : region;
}

Numbers::Numbers(const QString &region)
    : m_regionCode(region.toUpper().toStdString())
    , m_region(region.toUpper())
{
}

QString Numbers::e164(const QString &number) const
{
    PhoneNumber parsed;
    // IS_POSSIBLE, not IS_POSSIBLE_LOCAL_ONLY: "555-0123" isn't a whole
    // number (no area code).
    if (!parse(number, m_regionCode, &parsed) || util().IsPossibleNumberWithReason(parsed) != PhoneNumberUtil::IS_POSSIBLE) {
        return {};
    }
    std::string out;
    util().Format(parsed, PhoneNumberUtil::E164, &out);
    return QString::fromStdString(out);
}

Match Numbers::match(const QString &a, const QString &b) const
{
    PhoneNumber first;
    PhoneNumber second;
    if (!parse(a, m_regionCode, &first) || !parse(b, m_regionCode, &second)) {
        return Match::None;
    }
    switch (util().IsNumberMatch(first, second)) {
    case PhoneNumberUtil::EXACT_MATCH:
        return Match::Exact;
    case PhoneNumberUtil::NSN_MATCH:
    case PhoneNumberUtil::SHORT_NSN_MATCH:
        return Match::Weak;
    default:
        return Match::None;
    }
}

QString Numbers::digits(const QString &number)
{
    QString out;
    out.reserve(number.size());
    for (const QChar c : number) {
        if (c.isDigit()) {
            out += QChar(u'0' + c.digitValue());
        }
    }
    return out;
}

QString Numbers::tailKey(const QString &number)
{
    return digits(number).right(TailLength);
}

} // namespace e39pim::phone
