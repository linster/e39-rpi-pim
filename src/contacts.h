// KContacts::Addressee -> contacts.proto messages, and the text matching
// SearchContacts uses. No Akonadi: unit-tested on vCards
// (tests/contacts_test.cpp).
#pragma once

#include "e39pim_api/v1/contacts.pb.h"
#include "phonenumbers.h"

#include <KContacts/Addressee>

#include <QString>

namespace e39pim::contacts {

// "Anna Kowalski", else the organization, nickname, e-mail or number;
// "(no name)" if there's nothing.
QString displayName(const KContacts::Addressee &addressee);

// Upper case, accents removed, family name first ("KOWALSKI ANNA"); the
// display name if there's no family name.
QString sortKey(const KContacts::Addressee &addressee);

// For case- and accent-insensitive matching: case-folded, accents removed.
QString fold(const QString &text);

// IDs: Akonadi item and collection IDs.
v1::Contact contactOf(const KContacts::Addressee &addressee, qint64 itemId, qint64 addressBookId, const phone::Numbers &numbers);

// SearchContacts: `folded` (fold() of the search text) in the names,
// organization or e-mail addresses, or `digits` (3 or more) in a number.
bool matches(const v1::Contact &contact, const QString &folded, const QString &digits);

// Sorting: by sort key, then display name, then ID (stable).
bool lessThan(const v1::ContactSummary &a, const v1::ContactSummary &b);

} // namespace e39pim::contacts
