// Address books and contacts, kept in memory for ContactService: loaded on
// first use, then kept current by an Akonadi::Monitor. Contacts are few
// (hundreds to a few thousand) and the HMI wants them fast (caller names),
// so all of them are cached, with an index by phone number.
#pragma once

#include "e39pim_api/v1/contacts.pb.h"
#include "phonenumbers.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>
#include <Akonadi/Collection>
#include <Akonadi/Item>

#include <KContacts/Picture>

#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <functional>
#include <vector>

namespace Akonadi {
class Monitor;
}

namespace e39pim {

class ContactStore final : public QObject
{
    Q_OBJECT

public:
    explicit ContactStore(QObject *parent = nullptr);

    struct Entry {
        v1::Contact contact;
        KContacts::Picture photo;
        qint64 addressBookId = 0;
    };

    // Qt thread. Loads everything if it isn't loaded (or is being
    // reloaded), then calls done.
    void load(std::function<void(grpc::Status)> done);

    // Valid after load().
    const std::vector<v1::AddressBook> &addressBooks() const
    {
        return m_addressBooks;
    }
    const v1::AddressBook *addressBook(qint64 id) const;
    const Entry *contact(qint64 id) const;
    // All contacts (or one address book's), sorted (contacts::lessThan).
    QList<const Entry *> sorted(std::optional<qint64> addressBookId = std::nullopt);
    // Contacts with this number, exact matches first, then by name.
    QList<v1::PhoneMatch> findByPhoneNumber(const QString &number) const;

    const phone::Numbers &numbers() const
    {
        return m_numbers;
    }

Q_SIGNALS:
    void addressBooksChanged();
    void contactsChanged(qint64 addressBookId);

private:
    void startLoad();
    void finishLoad(const grpc::Status &status);
    void reloadSoon();
    void watchIfContactAccount(const Akonadi::AgentInstance &instance);
    void store(const Akonadi::Item &item, qint64 addressBookId);
    void forget(qint64 itemId);
    void updateCounts();

    phone::Numbers m_numbers;
    Akonadi::Monitor *m_monitor;
    std::vector<v1::AddressBook> m_addressBooks;
    QHash<qint64, size_t> m_addressBookIndex;
    QHash<qint64, Entry> m_contacts;
    // Phone index: E.164 -> contacts, and the last digits -> contacts (for
    // numbers written without country or area code).
    QHash<QString, QSet<qint64>> m_byE164;
    QHash<QString, QSet<qint64>> m_byTail;
    QList<qint64> m_sorted;
    bool m_sortedDirty = true;

    bool m_loaded = false;
    bool m_loading = false;
    bool m_reloadAfter = false;
    std::vector<std::function<void(grpc::Status)>> m_waiting;
    QTimer m_reload;
};

} // namespace e39pim
