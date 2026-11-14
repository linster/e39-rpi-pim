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

// IDs: Akonadi item and collection IDs; revision: the item's.
v1::Contact contactOf(const KContacts::Addressee &addressee, qint64 itemId, qint64 addressBookId, const phone::Numbers &numbers, qint64 revision = 0);

// The fields UpdateContact can change (ContactFields' names).
const QStringList &editableFields();

// Writes the named fields (all if `fields` is empty) of `in` into
// `addressee`, leaving everything else as it is. Empty string, or a
// description of the bad field (INVALID_ARGUMENT).
QString applyFields(KContacts::Addressee &addressee, const v1::ContactFields &in, const QStringList &fields = {});

// Whether a contact has something to call it by: a name, organization,
// number or e-mail address.
bool hasIdentity(const KContacts::Addressee &addressee);

// SearchContacts: `folded` (fold() of the search text) in the names,
// organization or e-mail addresses, or `digits` (3 or more) in a number.
bool matches(const v1::Contact &contact, const QString &folded, const QString &digits);

// Sorting: by sort key, then display name, then ID (stable).
bool lessThan(const v1::ContactSummary &a, const v1::ContactSummary &b);

} // namespace e39pim::contacts
