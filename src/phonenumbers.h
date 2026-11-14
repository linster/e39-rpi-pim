// Phone numbers as people write them ("(306) 555-0123", "+1 306 555 0123",
// "555-0123"): normalising to E.164 and deciding whether two are the same
// number, with libphonenumber. For FindByPhoneNumber (caller names).
#pragma once

#include <QString>

namespace e39pim::phone {

// The region numbers without a country code belong to (ISO 3166 code):
// E39PIM_PHONE_REGION, else "CA".
QString defaultRegion();

enum class Match {
    None,
    // The same national number (one side has no country code), or a number
    // written without its area code ("555-0123").
    Weak,
    // The same number.
    Exact,
};

class Numbers
{
public:
    explicit Numbers(const QString &region = defaultRegion());

    QString region() const
    {
        return m_region;
    }

    // "+13065550123", or empty if it isn't a number (or too short to be a
    // whole one).
    QString e164(const QString &number) const;

    Match match(const QString &a, const QString &b) const;

    // Digits only ("+1 (306)" -> "1306").
    static QString digits(const QString &number);
    // The last 7 digits (fewer if there aren't 7): what any two ways of
    // writing the same number share, for finding candidates quickly.
    static QString tailKey(const QString &number);

private:
    std::string m_regionCode;
    QString m_region;
};

} // namespace e39pim::phone
