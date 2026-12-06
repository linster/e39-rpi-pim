#include "contactstore.h"

#include "akonadiutil.h"
#include "contacts.h"

#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/CollectionFetchJob>
#include <Akonadi/CollectionFetchScope>
#include <Akonadi/ItemCreateJob>
#include <Akonadi/ItemDeleteJob>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/ItemModifyJob>
#include <Akonadi/Monitor>
#include <Akonadi/ServerManager>

#include <KContacts/Addressee>

#include <QLoggingCategory>

#include <algorithm>
#include <memory>

Q_LOGGING_CATEGORY(lcContacts, "e39pim.contacts")

namespace e39pim {

namespace {

// Changes come in bursts (an account's first sync).
constexpr int ReloadMs = 500;
// How long the bridge's own deletes are remembered, at most.
constexpr qint64 KeepDeletedMs = 10 * 60 * 1000;
// Akonadi's error text for a revision conflict.
constexpr QLatin1StringView RevisionConflictMarker("[LLCONFLICT]");

// API revisions are Akonadi's + 1: Akonadi's start at 0, and 0 in the API
// means "don't check".
qint64 apiRevision(const Akonadi::Item &item)
{
    return item.revision() + 1;
}

grpc::Status aborted(qint64 revision)
{
    return grpc::Status(grpc::StatusCode::ABORTED,
                        QStringLiteral("The contact changed meanwhile (revision %1 is outdated)").arg(revision).toStdString());
}

QString contactMimeType()
{
    return KContacts::Addressee::mimeType();
}

} // namespace

ContactStore::ContactStore(QObject *parent)
    : QObject(parent)
    , m_monitor(new Akonadi::Monitor(this))
{
    m_reload.setSingleShot(true);
    m_reload.setInterval(ReloadMs);
    connect(&m_reload, &QTimer::timeout, this, &ContactStore::startLoad);

    m_monitor->setObjectName(QStringLiteral("e39pim-contacts-monitor"));
    m_monitor->setMimeTypeMonitored(contactMimeType());
    m_monitor->fetchCollection(true);
    m_monitor->itemFetchScope().fetchFullPayload();
    m_monitor->itemFetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);

    connect(m_monitor, &Akonadi::Monitor::itemAdded, this, [this](const Akonadi::Item &item, const Akonadi::Collection &collection) {
        if (item.mimeType() == contactMimeType() && m_addressBookIndex.contains(collection.id())) {
            store(item, collection.id());
            updateCounts();
            Q_EMIT contactsChanged(collection.id());
        }
    });
    connect(m_monitor, &Akonadi::Monitor::itemChanged, this, [this](const Akonadi::Item &item) {
        const qint64 book = item.parentCollection().id();
        if (item.mimeType() == contactMimeType() && m_addressBookIndex.contains(book)) {
            store(item, book);
            Q_EMIT contactsChanged(book);
        }
    });
    connect(m_monitor, &Akonadi::Monitor::itemsRemoved, this, [this](const Akonadi::Item::List &items) {
        QSet<qint64> books;
        for (const auto &item : items) {
            m_deleted.remove(item.id());
            if (const auto it = m_contacts.constFind(item.id()); it != m_contacts.cend()) {
                books.insert(it->addressBookId);
                forget(item.id());
            }
        }
        updateCounts();
        for (const qint64 book : std::as_const(books)) {
            Q_EMIT contactsChanged(book);
        }
    });
    connect(m_monitor, &Akonadi::Monitor::itemsMoved, this, [this](const Akonadi::Item::List &, const Akonadi::Collection &, const Akonadi::Collection &) {
        reloadSoon();
    });
    for (auto signal : {&Akonadi::Monitor::collectionAdded}) {
        connect(m_monitor, signal, this, &ContactStore::reloadSoon);
    }
    connect(m_monitor, qOverload<const Akonadi::Collection &>(&Akonadi::Monitor::collectionChanged), this, &ContactStore::reloadSoon);
    connect(m_monitor, &Akonadi::Monitor::collectionRemoved, this, &ContactStore::reloadSoon);
    connect(m_monitor, &Akonadi::Monitor::collectionMoved, this, &ContactStore::reloadSoon);

    // Watching by mime type alone, new address books (an account's first
    // sync) aren't reported (AKONADI_BUGS.md): watch the accounts too.
    auto *agents = Akonadi::AgentManager::self();
    const auto instances = agents->instances();
    for (const auto &instance : instances) {
        watchIfContactAccount(instance);
    }
    connect(agents, &Akonadi::AgentManager::instanceAdded, this, &ContactStore::watchIfContactAccount);
    connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stopped, this, &ContactStore::onAkonadiStopped);
}

void ContactStore::onAkonadiStopped()
{
    qCInfo(lcContacts) << "Akonadi stopped; clearing the contacts cache";
    ++m_loadGen;
    m_reload.stop();
    m_addressBooks.clear();
    m_addressBookIndex.clear();
    m_contacts.clear();
    m_byE164.clear();
    m_byTail.clear();
    m_deleted.clear();
    m_sorted.clear();
    m_sortedDirty = true;
    m_loaded = false;
    m_loading = false;
    m_reloadAfter = false;
    auto waiting = std::exchange(m_waiting, {});
    const grpc::Status unavailable(grpc::StatusCode::UNAVAILABLE, "Akonadi isn't running");
    for (auto &done : waiting) {
        done(unavailable);
    }
}

void ContactStore::watchIfContactAccount(const Akonadi::AgentInstance &instance)
{
    if (instance.type().mimeTypes().contains(contactMimeType()) && instance.type().capabilities().contains(QLatin1StringView("Resource"))) {
        m_monitor->setResourceMonitored(instance.identifier().toLatin1());
        reloadSoon();
    }
}

void ContactStore::reloadSoon()
{
    // Nothing to reload before anyone asked.
    if (m_loaded || m_loading) {
        m_reload.start();
    }
}

void ContactStore::load(std::function<void(grpc::Status)> done)
{
    if (m_loaded && !m_loading && !m_reload.isActive()) {
        done(grpc::Status::OK);
        return;
    }
    m_waiting.push_back(std::move(done));
    if (!m_loading) {
        startLoad();
    }
}

void ContactStore::startLoad()
{
    m_reload.stop();
    if (m_loading) {
        m_reloadAfter = true;
        return;
    }
    m_loading = true;
    const quint64 gen = m_loadGen;
    auto *job = new Akonadi::CollectionFetchJob(Akonadi::Collection::root(), Akonadi::CollectionFetchJob::Recursive, this);
    job->fetchScope().setContentMimeTypes({contactMimeType()});
    job->fetchScope().setListFilter(Akonadi::CollectionFetchScope::NoFilter);
    connect(job, &KJob::result, this, [this, job, gen] {
        if (gen != m_loadGen) {
            return;
        }
        if (job->error()) {
            finishLoad(jobStatus(job));
            return;
        }
        Akonadi::Collection::List books;
        const auto collections = job->collections();
        for (const auto &c : collections) {
            if (c.contentMimeTypes().contains(contactMimeType())) {
                books.append(c);
            }
        }
        // Sorted by account, then name.
        auto *agents = Akonadi::AgentManager::self();
        std::sort(books.begin(), books.end(), [agents](const Akonadi::Collection &a, const Akonadi::Collection &b) {
            const QString aa = agents->instance(a.resource()).name();
            const QString ba = agents->instance(b.resource()).name();
            if (aa != ba) {
                return QString::compare(aa, ba, Qt::CaseInsensitive) < 0;
            }
            return QString::compare(a.displayName(), b.displayName(), Qt::CaseInsensitive) < 0;
        });

        m_addressBooks.clear();
        m_addressBookIndex.clear();
        m_contacts.clear();
        m_byE164.clear();
        m_byTail.clear();
        m_sortedDirty = true;
        for (const auto &c : std::as_const(books)) {
            v1::AddressBook book;
            book.set_id(toApiId(c.id()));
            book.set_account_id(c.resource().toStdString());
            book.set_account_name(agents->instance(c.resource()).name().toStdString());
            book.set_name(c.displayName().toStdString());
            book.set_read_only(!(c.rights() & Akonadi::Collection::CanCreateItem));
            m_addressBookIndex.insert(c.id(), m_addressBooks.size());
            m_addressBooks.push_back(book);
        }
        if (books.isEmpty()) {
            finishLoad(grpc::Status::OK);
            return;
        }
        auto pending = std::make_shared<int>(books.size());
        auto failed = std::make_shared<grpc::Status>();
        for (const auto &c : std::as_const(books)) {
            auto *items = new Akonadi::ItemFetchJob(c, this);
            items->fetchScope().fetchFullPayload();
            connect(items, &KJob::result, this, [this, items, pending, failed, book = c.id(), gen] {
                if (gen != m_loadGen) {
                    return;
                }
                if (items->error()) {
                    // An address book that can't be read (a resource
                    // that's offline): keep the others.
                    qCWarning(lcContacts) << "Reading address book" << book << "failed:" << items->errorString();
                } else {
                    const auto all = items->items();
                    for (const auto &item : all) {
                        if (item.mimeType() == contactMimeType() && !m_deleted.contains(item.id())) {
                            store(item, book);
                        }
                    }
                }
                if (--*pending == 0) {
                    finishLoad(*failed);
                }
            });
        }
    });
}

void ContactStore::finishLoad(const grpc::Status &status)
{
    m_loading = false;
    if (status.ok()) {
        m_loaded = true;
        updateCounts();
        qCInfo(lcContacts) << "Loaded" << m_contacts.size() << "contacts in" << m_addressBooks.size() << "address books";
    } else {
        qCWarning(lcContacts) << "Loading contacts failed:" << status.error_message().c_str();
    }
    if (std::exchange(m_reloadAfter, false)) {
        startLoad();
        return;
    }
    auto waiting = std::exchange(m_waiting, {});
    for (auto &done : waiting) {
        done(status);
    }
    if (status.ok()) {
        // A reload may also have changed what's in them.
        Q_EMIT addressBooksChanged();
        for (const auto &book : m_addressBooks) {
            if (const auto id = fromApiId(book.id())) {
                Q_EMIT contactsChanged(*id);
            }
        }
    }
}

void ContactStore::store(const Akonadi::Item &item, qint64 addressBookId)
{
    if (!item.hasPayload<KContacts::Addressee>() || m_deleted.contains(item.id())) {
        return;
    }
    // Notifications can come late: never replace a newer version.
    if (const auto it = m_contacts.constFind(item.id()); it != m_contacts.cend() && apiRevision(item) < it->contact.summary().revision()) {
        return;
    }
    forget(item.id());
    const auto addressee = item.payload<KContacts::Addressee>();
    Entry entry;
    entry.contact = contacts::contactOf(addressee, item.id(), addressBookId, m_numbers, apiRevision(item));
    entry.photo = addressee.photo();
    entry.addressBookId = addressBookId;
    for (const auto &p : entry.contact.phones()) {
        const QString number = QString::fromStdString(p.number());
        if (!p.e164().empty()) {
            const QString e164 = QString::fromStdString(p.e164());
            m_byE164[e164].insert(item.id());
            // Index E.164 tail too: strips trailing extensions ("ext. 42")
            // that would shift the raw number's tailKey.
            if (const QString e164Tail = phone::Numbers::tailKey(e164); e164Tail.size() >= 4) {
                m_byTail[e164Tail].insert(item.id());
            }
        }
        if (const QString tail = phone::Numbers::tailKey(number); tail.size() >= 4) {
            m_byTail[tail].insert(item.id());
        }
    }
    m_contacts.insert(item.id(), std::move(entry));
    m_sortedDirty = true;
}

void ContactStore::forget(qint64 itemId)
{
    const auto it = m_contacts.constFind(itemId);
    if (it == m_contacts.cend()) {
        return;
    }
    auto eraseFrom = [itemId](QHash<QString, QSet<qint64>> &index, const QString &key) {
        if (const auto bucket = index.find(key); bucket != index.end()) {
            bucket->remove(itemId);
            if (bucket->isEmpty()) {
                index.erase(bucket);
            }
        }
    };
    for (const auto &p : it->contact.phones()) {
        if (!p.e164().empty()) {
            const QString e164 = QString::fromStdString(p.e164());
            eraseFrom(m_byE164, e164);
            eraseFrom(m_byTail, phone::Numbers::tailKey(e164));
        }
        eraseFrom(m_byTail, phone::Numbers::tailKey(QString::fromStdString(p.number())));
    }
    m_contacts.erase(it);
    m_sortedDirty = true;
}

void ContactStore::updateCounts()
{
    QHash<qint64, qint64> counts;
    for (const auto &entry : std::as_const(m_contacts)) {
        ++counts[entry.addressBookId];
    }
    for (auto it = m_addressBookIndex.cbegin(); it != m_addressBookIndex.cend(); ++it) {
        m_addressBooks[*it].set_contact_count(counts.value(it.key()));
    }
}

void ContactStore::create(qint64 addressBookId, const v1::ContactFields &fields, WriteDone done)
{
    const auto *book = addressBook(addressBookId);
    if (!book) {
        done(notFound(QStringLiteral("No address book %1").arg(addressBookId)), {});
        return;
    }
    if (book->read_only()) {
        done(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, QStringLiteral("%1 is read-only").arg(QString::fromStdString(book->name())).toStdString()),
             {});
        return;
    }
    KContacts::Addressee addressee;
    if (const QString bad = contacts::applyFields(addressee, fields); !bad.isEmpty()) {
        done(invalidArgument(bad), {});
        return;
    }
    if (!contacts::hasIdentity(addressee)) {
        done(invalidArgument(QStringLiteral("A contact needs a name, organization, phone number or e-mail address")), {});
        return;
    }
    Akonadi::Item item(contactMimeType());
    item.setPayload(addressee);
    auto *job = new Akonadi::ItemCreateJob(item, Akonadi::Collection(addressBookId), this);
    connect(job, &KJob::result, this, [this, job, addressBookId, addressee, done = std::move(done)] {
        if (job->error()) {
            qCWarning(lcContacts) << "Creating a contact failed:" << job->errorString();
            done(jobStatus(job), {});
            return;
        }
        Akonadi::Item created = job->item();
        created.setPayload(addressee);
        qCInfo(lcContacts) << "Created contact" << created.id() << "in" << addressBookId;
        store(created, addressBookId);
        updateCounts();
        Q_EMIT contactsChanged(addressBookId);
        done(grpc::Status::OK, contacts::contactOf(addressee, created.id(), addressBookId, m_numbers, apiRevision(created)));
    });
}

void ContactStore::fetchWritable(qint64 itemId, qint64 revision, std::function<void(grpc::Status, Akonadi::Item, qint64)> done)
{
    const auto *entry = contact(itemId);
    if (!entry) {
        done(notFound(QStringLiteral("No contact %1").arg(itemId)), {}, 0);
        return;
    }
    const qint64 bookId = entry->addressBookId;
    if (const auto *book = addressBook(bookId); book && book->read_only()) {
        done(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, QStringLiteral("%1 is read-only").arg(QString::fromStdString(book->name())).toStdString()),
             {}, bookId);
        return;
    }
    auto *job = new Akonadi::ItemFetchJob(Akonadi::Item(itemId), this);
    job->fetchScope().fetchFullPayload();
    connect(job, &KJob::result, this, [job, itemId, revision, bookId, done = std::move(done)] {
        const auto items = job->items();
        if (job->error() || items.isEmpty() || !items.first().hasPayload<KContacts::Addressee>()) {
            done(notFound(QStringLiteral("No contact %1").arg(itemId)), {}, bookId);
            return;
        }
        const Akonadi::Item &item = items.first();
        if (revision > 0 && apiRevision(item) != revision) {
            done(aborted(revision), {}, bookId);
            return;
        }
        done(grpc::Status::OK, item, bookId);
    });
}

void ContactStore::update(qint64 itemId, qint64 revision, const v1::ContactFields &fields, const QStringList &paths, WriteDone done)
{
    fetchWritable(itemId, revision, [this, revision, fields, paths, done = std::move(done)](grpc::Status status, Akonadi::Item item, qint64 bookId) {
        if (!status.ok()) {
            done(status, {});
            return;
        }
        // The stored contact, changed in place: what the API doesn't know
        // about (pictures, custom fields, the account's data) stays.
        auto addressee = item.payload<KContacts::Addressee>();
        if (const QString bad = contacts::applyFields(addressee, fields, paths); !bad.isEmpty()) {
            done(invalidArgument(bad), {});
            return;
        }
        if (!contacts::hasIdentity(addressee)) {
            done(invalidArgument(QStringLiteral("A contact needs a name, organization, phone number or e-mail address")), {});
            return;
        }
        item.setPayload(addressee);
        auto *job = new Akonadi::ItemModifyJob(item, this);
        // No conflict dialog: the client is told (ABORTED).
        job->disableAutomaticConflictHandling();
        connect(job, &KJob::result, this, [this, job, item, addressee, bookId, revision, done] {
            if (job->error()) {
                qCWarning(lcContacts) << "Changing contact" << item.id() << "failed:" << job->errorString();
                done(job->errorString().contains(RevisionConflictMarker) ? aborted(revision ? revision : apiRevision(item)) : jobStatus(job), {});
                return;
            }
            Akonadi::Item stored = job->item();
            stored.setPayload(addressee);
            qCInfo(lcContacts) << "Changed contact" << item.id() << "now revision" << apiRevision(stored);
            store(stored, bookId);
            Q_EMIT contactsChanged(bookId);
            done(grpc::Status::OK, contacts::contactOf(addressee, item.id(), bookId, m_numbers, apiRevision(stored)));
        });
    });
}

void ContactStore::remove(qint64 itemId, qint64 revision, std::function<void(grpc::Status)> done)
{
    fetchWritable(itemId, revision, [this, itemId, done = std::move(done)](grpc::Status status, const Akonadi::Item &, qint64 bookId) {
        if (!status.ok()) {
            done(status);
            return;
        }
        auto *job = new Akonadi::ItemDeleteJob(Akonadi::Item(itemId), this);
        connect(job, &KJob::result, this, [this, job, itemId, bookId, done] {
            if (job->error()) {
                qCWarning(lcContacts) << "Deleting contact" << itemId << "failed:" << job->errorString();
                done(jobStatus(job));
                return;
            }
            qCInfo(lcContacts) << "Deleted contact" << itemId;
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            m_deleted.removeIf([now](const auto &entry) {
                return now - entry.value() > KeepDeletedMs;
            });
            m_deleted.insert(itemId, now);
            forget(itemId);
            updateCounts();
            Q_EMIT contactsChanged(bookId);
            done(grpc::Status::OK);
        });
    });
}

const v1::AddressBook *ContactStore::addressBook(qint64 id) const
{
    const auto it = m_addressBookIndex.constFind(id);
    return it == m_addressBookIndex.cend() ? nullptr : &m_addressBooks[*it];
}

const ContactStore::Entry *ContactStore::contact(qint64 id) const
{
    const auto it = m_contacts.constFind(id);
    return it == m_contacts.cend() ? nullptr : &*it;
}

QList<const ContactStore::Entry *> ContactStore::sorted(std::optional<qint64> addressBookId)
{
    if (m_sortedDirty) {
        m_sorted = m_contacts.keys();
        std::sort(m_sorted.begin(), m_sorted.end(), [this](qint64 a, qint64 b) {
            return contacts::lessThan(m_contacts[a].contact.summary(), m_contacts[b].contact.summary());
        });
        m_sortedDirty = false;
    }
    QList<const Entry *> out;
    out.reserve(m_sorted.size());
    for (const qint64 id : std::as_const(m_sorted)) {
        const Entry &entry = m_contacts[id];
        if (!addressBookId || entry.addressBookId == *addressBookId) {
            out.append(&entry);
        }
    }
    return out;
}

QList<v1::PhoneMatch> ContactStore::findByPhoneNumber(const QString &number) const
{
    QSet<qint64> candidates;
    const QString e164 = m_numbers.e164(number);
    if (!e164.isEmpty()) {
        candidates.unite(m_byE164.value(e164));
    }
    auto addTails = [&](const QString &s) {
        const QString digits = phone::Numbers::digits(s);
        // Check 4..7-digit suffixes so short local numbers (e.g. 5- or 6-digit)
        // match incoming full numbers, and numbers with extensions match too.
        const qsizetype maxLen = std::min<qsizetype>(7, digits.size());
        for (qsizetype len = 4; len <= maxLen; ++len) {
            candidates.unite(m_byTail.value(digits.right(len)));
        }
    };
    addTails(number);
    if (!e164.isEmpty()) {
        addTails(e164);
    }
    QList<v1::PhoneMatch> matches;
    for (const qint64 id : std::as_const(candidates)) {
        const auto found = m_contacts.constFind(id);
        if (found == m_contacts.cend()) {
            continue;
        }
        const Entry &entry = *found;
        std::optional<v1::PhoneMatch> best;
        for (const auto &p : entry.contact.phones()) {
            const auto quality = m_numbers.match(number, QString::fromStdString(p.number()));
            if (quality == phone::Match::None || (best && best->exact())) {
                continue;
            }
            if (!best || quality == phone::Match::Exact) {
                v1::PhoneMatch match;
                *match.mutable_contact() = entry.contact.summary();
                *match.mutable_phone() = p;
                match.set_exact(quality == phone::Match::Exact);
                best = match;
            }
        }
        if (best) {
            matches.append(*best);
        }
    }
    std::sort(matches.begin(), matches.end(), [](const v1::PhoneMatch &a, const v1::PhoneMatch &b) {
        if (a.exact() != b.exact()) {
            return a.exact();
        }
        return contacts::lessThan(a.contact(), b.contact());
    });
    return matches;
}

} // namespace e39pim
