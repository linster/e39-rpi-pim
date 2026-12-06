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

    // Writing (after load()). done gets the contact as stored, or an error:
    // FAILED_PRECONDITION (read-only), ABORTED (revision), NOT_FOUND,
    // INVALID_ARGUMENT (contacts::applyFields). The cache sees the change
    // right away (read your own writes).
    using WriteDone = std::function<void(grpc::Status, v1::Contact)>;
    void create(qint64 addressBookId, const v1::ContactFields &fields, WriteDone done);
    // revision 0: don't check; fields empty: all.
    void update(qint64 itemId, qint64 revision, const v1::ContactFields &fields, const QStringList &paths, WriteDone done);
    void remove(qint64 itemId, qint64 revision, std::function<void(grpc::Status)> done);

Q_SIGNALS:
    void addressBooksChanged();
    void contactsChanged(qint64 addressBookId);

private:
    void startLoad();
    void finishLoad(const grpc::Status &status);
    void reloadSoon();
    void watchIfContactAccount(const Akonadi::AgentInstance &instance);
    void onAkonadiStopped();
    void store(const Akonadi::Item &item, qint64 addressBookId);
    void forget(qint64 itemId);
    // Fetches the item fresh (payload, revision) and checks it can be
    // written: done(OK, item, address book) or an error.
    void fetchWritable(qint64 itemId, qint64 revision, std::function<void(grpc::Status, Akonadi::Item, qint64)> done);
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
    // The bridge's own deletes not reported yet (item ID -> when, ms):
    // notifications about them are stale.
    QHash<qint64, qint64> m_deleted;
    QList<qint64> m_sorted;
    bool m_sortedDirty = true;

    bool m_loaded = false;
    bool m_loading = false;
    bool m_reloadAfter = false;
    std::vector<std::function<void(grpc::Status)>> m_waiting;
    QTimer m_reload;
    quint64 m_loadGen = 0;
};

} // namespace e39pim
