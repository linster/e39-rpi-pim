#include "mailstore.h"

#include "akonadiutil.h"
#include "mailtext.h"

#include <Akonadi/AgentInstance>
#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/CollectionFetchJob>
#include <Akonadi/CollectionFetchScope>
#include <Akonadi/EntityDisplayAttribute>
#include <Akonadi/ErrorAttribute>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/MessageFlags>
#include <Akonadi/MessageParts>
#include <Akonadi/Monitor>
#include <Akonadi/ServerManager>
#include <Akonadi/SpecialCollectionAttribute>
#include <Akonadi/SpecialMailCollections>
#include <Akonadi/CollectionStatisticsJob>

#include <KMime/Message>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcMail, "e39pim.mail")

namespace e39pim {

namespace {

// Folder changes come in bursts (an account's first sync).
constexpr int FolderReloadMs = 500;
// Counts are re-read after messages change (statistics notifications only
// come for collections monitored as such, not by mime type).
constexpr int StatisticsRefreshMs = 300;
// How long the bridge's own deletes/moves are remembered so late
// notifications from before the change don't resurrect items.
constexpr qint64 KeepTombstoneMs = 10 * 60 * 1000;

using MessagePtr = std::shared_ptr<KMime::Message>;

bool holdsMail(const Akonadi::Collection &collection)
{
    return collection.contentMimeTypes().contains(QLatin1StringView(MailStore::MailMimeType));
}

void setUpFetchScope(Akonadi::ItemFetchScope &scope)
{
    // Headers only, and only what's stored: listing never downloads mail.
    scope.fetchPayloadPart(Akonadi::MessagePart::Envelope);
    scope.setCacheOnly(true);
    scope.setFetchModificationTime(true);
    // Outbox: why a message couldn't be sent.
    scope.fetchAttribute<Akonadi::ErrorAttribute>();
}

// Names as people sort them: case doesn't matter (the container has no
// locale, so localeAwareCompare alone is plain code-point order).
bool nameLess(const QString &a, const QString &b)
{
    const int folded = QString::localeAwareCompare(a.toCaseFolded(), b.toCaseFolded());
    return folded != 0 ? folded < 0 : a < b;
}

bool newerFirst(const v1::MessageSummary &a, const v1::MessageSummary &b)
{
    if (a.date().seconds() != b.date().seconds()) {
        return a.date().seconds() > b.date().seconds();
    }
    return a.id() > b.id();
}

void updateFlags(v1::MessageSummary &summary, const Akonadi::Item::Flags &flags)
{
    summary.set_seen(flags.contains(Akonadi::MessageFlags::Seen));
    summary.set_flagged(flags.contains(Akonadi::MessageFlags::Flagged));
    summary.set_answered(flags.contains(Akonadi::MessageFlags::Answered) || flags.contains(Akonadi::MessageFlags::Replied));
    summary.set_forwarded(flags.contains(Akonadi::MessageFlags::Forwarded));
    if (flags.contains(Akonadi::MessageFlags::HasAttachment)) {
        summary.set_has_attachments(true);
    }
}

} // namespace

MailStore::MailStore(QObject *parent)
    : QObject(parent)
    , m_monitor(new Akonadi::Monitor(this))
{
    m_folderReload.setSingleShot(true);
    m_folderReload.setInterval(FolderReloadMs);
    connect(&m_folderReload, &QTimer::timeout, this, &MailStore::startFolderLoad);

    m_monitor->setObjectName(QStringLiteral("e39pim-mail-monitor"));
    m_monitor->setMimeTypeMonitored(QLatin1StringView(MailMimeType));
    m_monitor->fetchCollection(true);
    m_monitor->fetchCollectionStatistics(true);
    setUpFetchScope(m_monitor->itemFetchScope());
    m_monitor->itemFetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);

    connect(m_monitor, &Akonadi::Monitor::itemAdded, this, &MailStore::onItemAdded);
    connect(m_monitor, &Akonadi::Monitor::itemChanged, this, [this](const Akonadi::Item &item) {
        onItemChanged(item);
    });
    connect(m_monitor, &Akonadi::Monitor::itemsFlagsChanged, this, [this](const Akonadi::Item::List &items) {
        onItemsFlagsChanged(items);
    });
    // Batches: Monitor emits the single-item signals only when nobody
    // listens to these.
    connect(m_monitor, &Akonadi::Monitor::itemsRemoved, this, [this](const Akonadi::Item::List &items) {
        for (const auto &item : items) {
            onItemRemoved(item);
        }
    });
    connect(m_monitor, &Akonadi::Monitor::itemsMoved, this, [this](const Akonadi::Item::List &items, const Akonadi::Collection &from, const Akonadi::Collection &to) {
        for (const auto &item : items) {
            onItemMoved(item, from, to);
        }
    });
    m_statisticsRefresh.setSingleShot(true);
    m_statisticsRefresh.setInterval(StatisticsRefreshMs);
    connect(&m_statisticsRefresh, &QTimer::timeout, this, &MailStore::refreshStatistics);
    connect(this, &MailStore::messagesChanged, this, [this](qint64 folderId) {
        // Not for the counts' own update (onStatistics); everything else,
        // also while a refresh is running (it may have read too early).
        if (!m_applyingStatistics && m_folderIndex.contains(folderId)) {
            m_statisticsDue.insert(folderId);
            if (!m_statisticsRefresh.isActive()) {
                m_statisticsRefresh.start();
            }
        }
    });
    connect(m_monitor, &Akonadi::Monitor::collectionStatisticsChanged, this, &MailStore::onStatistics);
    auto foldersChanged = [this] {
        reloadFoldersSoon();
    };
    // Watching by mime type, the monitor isn't told about new folders (a
    // new account's first sync): watch mail accounts by resource too.
    auto *agents = Akonadi::AgentManager::self();
    const auto instances = agents->instances();
    for (const auto &instance : instances) {
        watchIfMailAccount(instance);
    }
    connect(agents, &Akonadi::AgentManager::instanceAdded, this, [this](const Akonadi::AgentInstance &instance) {
        watchIfMailAccount(instance);
    });
    connect(m_monitor, &Akonadi::Monitor::collectionAdded, this, foldersChanged);
    connect(m_monitor, qOverload<const Akonadi::Collection &>(&Akonadi::Monitor::collectionChanged), this, foldersChanged);
    connect(m_monitor, &Akonadi::Monitor::collectionMoved, this, foldersChanged);
    connect(m_monitor, &Akonadi::Monitor::collectionRemoved, this, [this](const Akonadi::Collection &collection) {
        m_settled.remove(collection.id());
        m_lastActivity.remove(collection.id());
        m_statisticsDue.remove(collection.id());
        if (const auto it = m_messages.find(collection.id()); it != m_messages.end()) {
            for (const auto &[itemId, summary] : it->byItem) {
                m_itemFolder.remove(itemId);
            }
            auto waiting = std::exchange(it->waiting, {});
            m_messages.erase(it);
            const auto gone = notFound(QStringLiteral("No folder %1").arg(collection.id()));
            for (auto &done : waiting) {
                done(gone);
            }
        }
        reloadFoldersSoon();
    });
    // A restarted Akonadi may have different data; clear caches and unblock
    // any in-flight loads.
    connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stopped, this, &MailStore::onAkonadiStopped);
}

void MailStore::onAkonadiStopped()
{
    qCInfo(lcMail) << "Akonadi stopped; clearing the mail cache";
    ++m_loadGen;
    m_folderReload.stop();
    m_statisticsRefresh.stop();
    m_statisticsDue.clear();
    m_foldersLoaded = false;
    m_foldersLoading = false;
    m_folders.clear();
    m_folderIndex.clear();
    m_itemFolder.clear();
    m_newMail.clear();
    m_lastActivity.clear();
    m_settled.clear();
    m_outbox.clear();
    m_deleted.clear();
    m_leftFolder.clear();

    const grpc::Status unavailable(grpc::StatusCode::UNAVAILABLE, "Akonadi isn't running");
    auto folderWaiting = std::exchange(m_foldersWaiting, {});
    std::vector<std::function<void(grpc::Status)>> messageWaiting;
    for (auto &entry : m_messages) {
        std::move(entry.waiting.begin(), entry.waiting.end(), std::back_inserter(messageWaiting));
    }
    m_messages.clear();
    for (auto &done : folderWaiting) {
        done(unavailable);
    }
    for (auto &done : messageWaiting) {
        done(unavailable);
    }
}

MailStore::~MailStore() = default;

// --- Folders ----------------------------------------------------------------

v1::MailFolderRole MailStore::roleOf(const Akonadi::Collection &collection, const QStringList &path)
{
    if (const auto *special = collection.attribute<Akonadi::SpecialCollectionAttribute>()) {
        const QByteArray type = special->collectionType();
        if (type == "inbox") {
            return v1::MAIL_FOLDER_ROLE_INBOX;
        }
        if (type == "outbox") {
            return v1::MAIL_FOLDER_ROLE_OUTBOX;
        }
        if (type == "sent-mail") {
            return v1::MAIL_FOLDER_ROLE_SENT;
        }
        if (type == "trash") {
            return v1::MAIL_FOLDER_ROLE_TRASH;
        }
        if (type == "drafts") {
            return v1::MAIL_FOLDER_ROLE_DRAFTS;
        }
        if (type == "spam" || type == "junk") {
            return v1::MAIL_FOLDER_ROLE_JUNK;
        }
    }
    // By name, as servers and clients usually call them. Only folders at the
    // top (or under Gmail's "[Gmail]" / "[Google Mail]"): "Work/Sent" is
    // just a folder.
    const QString name = (path.isEmpty() ? collection.name() : path.last()).toLower();
    const bool top = path.size() <= 1 || (path.size() == 2 && path.first().startsWith(u'['));
    if (!top) {
        return v1::MAIL_FOLDER_ROLE_OTHER;
    }
    static const QHash<QString, v1::MailFolderRole> names = {
        {QStringLiteral("inbox"), v1::MAIL_FOLDER_ROLE_INBOX},
        {QStringLiteral("sent"), v1::MAIL_FOLDER_ROLE_SENT},
        {QStringLiteral("sent mail"), v1::MAIL_FOLDER_ROLE_SENT},
        {QStringLiteral("sent-mail"), v1::MAIL_FOLDER_ROLE_SENT},
        {QStringLiteral("sent items"), v1::MAIL_FOLDER_ROLE_SENT},
        {QStringLiteral("sent messages"), v1::MAIL_FOLDER_ROLE_SENT},
        {QStringLiteral("drafts"), v1::MAIL_FOLDER_ROLE_DRAFTS},
        {QStringLiteral("draft"), v1::MAIL_FOLDER_ROLE_DRAFTS},
        {QStringLiteral("trash"), v1::MAIL_FOLDER_ROLE_TRASH},
        {QStringLiteral("bin"), v1::MAIL_FOLDER_ROLE_TRASH},
        {QStringLiteral("deleted items"), v1::MAIL_FOLDER_ROLE_TRASH},
        {QStringLiteral("deleted messages"), v1::MAIL_FOLDER_ROLE_TRASH},
        {QStringLiteral("junk"), v1::MAIL_FOLDER_ROLE_JUNK},
        {QStringLiteral("spam"), v1::MAIL_FOLDER_ROLE_JUNK},
        {QStringLiteral("junk e-mail"), v1::MAIL_FOLDER_ROLE_JUNK},
        {QStringLiteral("junk email"), v1::MAIL_FOLDER_ROLE_JUNK},
        {QStringLiteral("bulk mail"), v1::MAIL_FOLDER_ROLE_JUNK},
    };
    return names.value(name, v1::MAIL_FOLDER_ROLE_OTHER);
}

void MailStore::invalidateFolders()
{
    m_foldersLoaded = false;
}

void MailStore::loadFolders(std::function<void(grpc::Status)> done)
{
    if (m_foldersLoaded && !m_folderReload.isActive()) {
        done(grpc::Status::OK);
        return;
    }
    m_foldersWaiting.push_back(std::move(done));
    if (!m_foldersLoading) {
        startFolderLoad();
    }
}

void MailStore::watchIfMailAccount(const Akonadi::AgentInstance &instance)
{
    if (instance.type().mimeTypes().contains(QLatin1StringView(MailMimeType))
        && instance.type().capabilities().contains(QLatin1StringView("Resource"))) {
        qCDebug(lcMail) << "Watching mail account" << instance.identifier();
        m_monitor->setResourceMonitored(instance.identifier().toLatin1());
        reloadFoldersSoon();
    }
}

void MailStore::reloadFoldersSoon()
{
    m_folderReload.start();
}

void MailStore::startFolderLoad()
{
    m_folderReload.stop();
    if (m_foldersLoading) {
        // Changed again while loading: load once more afterwards.
        reloadFoldersSoon();
        return;
    }
    m_foldersLoading = true;
    const quint64 gen = m_loadGen;
    auto *job = new Akonadi::CollectionFetchJob(Akonadi::Collection::root(), Akonadi::CollectionFetchJob::Recursive, this);
    job->fetchScope().setContentMimeTypes({QLatin1StringView(MailMimeType)});
    job->fetchScope().setIncludeStatistics(true);
    job->fetchScope().setListFilter(Akonadi::CollectionFetchScope::NoFilter);
    connect(job, &KJob::result, this, [this, job, gen] {
        if (gen != m_loadGen) {
            return;
        }
        finishFolderLoad(job->collections(), jobStatus(job));
    });
}

void MailStore::finishFolderLoad(const Akonadi::Collection::List &collections, const grpc::Status &status)
{
    m_foldersLoading = false;
    if (status.ok()) {
        rebuildFolders(collections);
        m_foldersLoaded = true;
    } else {
        qCWarning(lcMail) << "Listing mail folders failed:" << status.error_message().c_str();
    }
    auto waiting = std::exchange(m_foldersWaiting, {});
    for (auto &done : waiting) {
        done(status);
    }
    if (status.ok()) {
        Q_EMIT foldersChanged();
    }
}

void MailStore::rebuildFolders(const Akonadi::Collection::List &collections)
{
    // Folders = mail collections below an account's top collection (the
    // account itself isn't a folder).
    QHash<qint64, Akonadi::Collection> byId;
    for (const auto &collection : collections) {
        if (collection.parentCollection() == Akonadi::Collection::root()) {
            continue;
        }
        byId.insert(collection.id(), collection);
    }
    QHash<qint64, QList<qint64>> children; // parent folder (0: account top) -> folders
    for (const auto &collection : std::as_const(byId)) {
        const qint64 parent = byId.contains(collection.parentCollection().id()) ? collection.parentCollection().id() : 0;
        children[parent].append(collection.id());
    }

    auto pathOf = [&byId](qint64 id) {
        QStringList path;
        for (auto it = byId.constFind(id); it != byId.cend(); it = byId.constFind(it->parentCollection().id())) {
            path.prepend(it->displayName());
        }
        return path;
    };

    std::vector<Folder> folders;
    QHash<QString, std::vector<Folder>> perAccount;
    // Depth first, by name; per account.
    std::function<void(qint64)> visit = [&](qint64 parent) {
        auto ids = children.value(parent);
        std::sort(ids.begin(), ids.end(), [&byId](qint64 a, qint64 b) {
            return nameLess(byId[a].displayName(), byId[b].displayName());
        });
        for (const qint64 id : std::as_const(ids)) {
            const Akonadi::Collection &collection = byId[id];
            Folder folder{collection, {}};
            auto &proto = folder.proto;
            const QStringList path = pathOf(id);
            proto.set_id(toApiId(id));
            proto.set_account_id(collection.resource().toStdString());
            proto.set_account_name(Akonadi::AgentManager::self()->instance(collection.resource()).name().toStdString());
            proto.set_name(collection.displayName().toStdString());
            for (const QString &part : path) {
                proto.add_path(part.toStdString());
            }
            if (byId.contains(collection.parentCollection().id())) {
                proto.set_parent_id(toApiId(collection.parentCollection().id()));
            }
            proto.set_role(roleOf(collection, path));
            proto.set_unread_count(std::max<qint64>(0, collection.statistics().unreadCount()));
            proto.set_total_count(std::max<qint64>(0, collection.statistics().count()));
            proto.set_holds_messages(holdsMail(collection));
            proto.set_read_only(!(collection.rights() & Akonadi::Collection::CanCreateItem));
            proto.set_sync_enabled(collection.shouldList(Akonadi::Collection::ListSync));
            // The quiet time starts when a folder is first seen.
            if (!m_lastActivity.contains(id)) {
                m_lastActivity.insert(id, QDateTime::currentMSecsSinceEpoch());
            }
            perAccount[collection.resource()].push_back(std::move(folder));
            visit(id);
        }
    };
    visit(0);

    // Accounts by name; in each, inboxes first (keeping the tree order of
    // the rest).
    QStringList accounts = perAccount.keys();
    std::sort(accounts.begin(), accounts.end(), [](const QString &a, const QString &b) {
        const auto *manager = Akonadi::AgentManager::self();
        return nameLess(manager->instance(a).name(), manager->instance(b).name());
    });
    for (const QString &account : std::as_const(accounts)) {
        auto &list = perAccount[account];
        std::stable_partition(list.begin(), list.end(), [](const Folder &f) {
            return f.proto.role() == v1::MAIL_FOLDER_ROLE_INBOX;
        });
        std::move(list.begin(), list.end(), std::back_inserter(folders));
    }

    m_folders = std::move(folders);
    m_folderIndex.clear();
    for (size_t i = 0; i < m_folders.size(); ++i) {
        m_folderIndex.insert(m_folders[i].collection.id(), i);
        // Watching by mime type alone, Akonadi doesn't report moves or
        // statistics changes: watch each folder too.
        m_monitor->setCollectionMonitored(m_folders[i].collection);
    }
}

QList<v1::MailFolder> MailStore::folders(const QString &accountId) const
{
    QList<v1::MailFolder> result;
    for (const auto &folder : m_folders) {
        if (accountId.isEmpty() || folder.collection.resource() == accountId) {
            result.append(folder.proto);
        }
    }
    return result;
}

const MailStore::Folder *MailStore::folder(qint64 id) const
{
    const auto it = m_folderIndex.constFind(id);
    return it == m_folderIndex.cend() ? nullptr : &m_folders[*it];
}

const MailStore::Folder *MailStore::folderWithRole(const QString &accountId, v1::MailFolderRole role) const
{
    for (const auto &folder : m_folders) {
        if (folder.collection.resource() == accountId && folder.proto.role() == role) {
            return &folder;
        }
    }
    return nullptr;
}

bool MailStore::isOutbox(qint64 folderId) const
{
    if (const Folder *f = folder(folderId)) {
        return f->proto.role() == v1::MAIL_FOLDER_ROLE_OUTBOX;
    }
    // Created by the first send (local folders), maybe not in the folder
    // list yet.
    auto *special = Akonadi::SpecialMailCollections::self();
    return special->hasDefaultCollection(Akonadi::SpecialMailCollections::Outbox)
        && special->defaultCollection(Akonadi::SpecialMailCollections::Outbox).id() == folderId;
}

void MailStore::refreshStatistics()
{
    const auto due = std::exchange(m_statisticsDue, {});
    for (const qint64 folderId : due) {
        auto *job = new Akonadi::CollectionStatisticsJob(Akonadi::Collection(folderId), this);
        connect(job, &KJob::result, this, [this, job, folderId] {
            if (!job->error()) {
                onStatistics(folderId, job->statistics());
            }
        });
    }
}

void MailStore::onStatistics(Akonadi::Collection::Id id, const Akonadi::CollectionStatistics &statistics)
{
    const auto it = m_folderIndex.constFind(id);
    if (it == m_folderIndex.cend()) {
        return;
    }
    auto &proto = m_folders[*it].proto;
    proto.set_unread_count(std::max<qint64>(0, statistics.unreadCount()));
    proto.set_total_count(std::max<qint64>(0, statistics.count()));
    m_applyingStatistics = true;
    Q_EMIT messagesChanged(id);
    m_applyingStatistics = false;
}

// --- Messages ----------------------------------------------------------------

v1::MessageSummary MailStore::summaryOf(const Akonadi::Item &item, qint64 folderId)
{
    v1::MessageSummary summary;
    summary.set_id(toApiId(item.id()));
    summary.set_folder_id(toApiId(folderId));
    const auto flags = item.flags();
    summary.set_seen(flags.contains(Akonadi::MessageFlags::Seen));
    summary.set_flagged(flags.contains(Akonadi::MessageFlags::Flagged));
    summary.set_answered(flags.contains(Akonadi::MessageFlags::Answered) || flags.contains(Akonadi::MessageFlags::Replied));
    summary.set_forwarded(flags.contains(Akonadi::MessageFlags::Forwarded));
    summary.set_has_attachments(flags.contains(Akonadi::MessageFlags::HasAttachment));
    summary.set_size_bytes(item.size());

    QDateTime date;
    if (item.hasPayload<MessagePtr>()) {
        const MessagePtr message = item.payload<MessagePtr>();
        const KMime::Message &m = *message;
        if (const auto *subject = m.subject()) {
            // Trimmed: some header sources leave a CR at the end.
            summary.set_subject(subject->asUnicodeString().trimmed().toStdString());
        }
        *summary.mutable_from() = mailtext::firstAddress(m.from());
        mailtext::addAddresses(m.to(), summary.mutable_to());
        if (const auto *header = m.date()) {
            date = header->dateTime();
        }
        if (const auto *type = m.contentType(); type && type->mimeType() == "multipart/mixed") {
            summary.set_has_attachments(true);
        }
    }
    if (!date.isValid()) {
        date = item.modificationTime();
    }
    setTimestamp(summary.mutable_date(), date);
    return summary;
}

void MailStore::loadMessages(qint64 folderId, std::function<void(grpc::Status)> done)
{
    Messages &messages = m_messages[folderId];
    if (messages.loaded) {
        done(grpc::Status::OK);
        return;
    }
    messages.waiting.push_back(std::move(done));
    if (!messages.loading) {
        startMessageLoad(folderId);
    }
}

void MailStore::startMessageLoad(qint64 folderId)
{
    m_messages[folderId].loading = true;
    const quint64 gen = m_loadGen;
    auto *job = new Akonadi::ItemFetchJob(Akonadi::Collection(folderId), this);
    setUpFetchScope(job->fetchScope());
    job->setDeliveryOption(Akonadi::ItemFetchJob::EmitItemsInBatches);
    connect(job, &Akonadi::ItemFetchJob::itemsReceived, this, [this, folderId, gen](const Akonadi::Item::List &items) {
        if (gen != m_loadGen) {
            return;
        }
        for (const auto &item : items) {
            store(folderId, item);
            // Queued before the bridge started: report when it goes out.
            trackOutbox(folderId, item, false);
        }
    });
    connect(job, &KJob::result, this, [this, job, folderId, gen] {
        if (gen != m_loadGen) {
            return;
        }
        finishMessageLoad(folderId, jobStatus(job));
    });
}

void MailStore::finishMessageLoad(qint64 folderId, const grpc::Status &status)
{
    const auto it = m_messages.find(folderId);
    if (it == m_messages.end()) {
        return;
    }
    it->loading = false;
    it->loaded = status.ok();
    if (status.ok()) {
        qCInfo(lcMail) << "Folder" << folderId << "loaded:" << it->byItem.size() << "messages";
    }
    auto waiting = std::exchange(it->waiting, {});
    for (auto &done : waiting) {
        done(status);
    }
}

const std::vector<v1::MessageSummary> &MailStore::messages(qint64 folderId)
{
    Messages &messages = m_messages[folderId];
    if (messages.dirty) {
        messages.sorted.clear();
        messages.sorted.reserve(messages.byItem.size());
        for (const auto &[itemId, summary] : messages.byItem) {
            messages.sorted.push_back(summary);
        }
        std::sort(messages.sorted.begin(), messages.sorted.end(), newerFirst);
        messages.dirty = false;
    }
    return messages.sorted;
}

std::optional<qint64> MailStore::folderOf(qint64 itemId) const
{
    const auto it = m_itemFolder.constFind(itemId);
    return it == m_itemFolder.cend() ? std::nullopt : std::optional<qint64>(*it);
}

void MailStore::store(qint64 folderId, const Akonadi::Item &item)
{
    if (m_deleted.contains(item.id()) || m_leftFolder.contains({folderId, item.id()})) {
        return;
    }
    const auto it = m_messages.find(folderId);
    if (it == m_messages.end() || (!it->loaded && !it->loading)) {
        return;
    }
    it->byItem[item.id()] = summaryOf(item, folderId);
    it->dirty = true;
    m_itemFolder.insert(item.id(), folderId);
}

void MailStore::forget(qint64 folderId, qint64 itemId)
{
    const auto it = m_messages.find(folderId);
    if (it == m_messages.end()) {
        return;
    }
    if (it->byItem.erase(itemId) > 0) {
        it->dirty = true;
    }
    m_itemFolder.remove(itemId);
}

void MailStore::applyMove(const Akonadi::Item::List &items, qint64 toFolderId)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_leftFolder.removeIf([now](const auto &entry) {
        return now - entry.value() > KeepTombstoneMs;
    });
    for (const auto &item : items) {
        // A user-initiated move/delete of an outbox item isn't a send.
        m_outbox.remove(item.id());
        m_leftFolder.insert({item.parentCollection().id(), item.id()}, now);
        m_leftFolder.remove({toFolderId, item.id()});
        onItemMoved(item, item.parentCollection(), Akonadi::Collection(toFolderId));
    }
}

void MailStore::applyRemove(const Akonadi::Item::List &items)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_deleted.removeIf([now](const auto &entry) {
        return now - entry.value() > KeepTombstoneMs;
    });
    for (const auto &item : items) {
        m_outbox.remove(item.id());
        m_deleted.insert(item.id(), now);
        onItemRemoved(item);
    }
}

void MailStore::onItemAdded(const Akonadi::Item &item, const Akonadi::Collection &collection)
{
    if (item.mimeType() != QLatin1StringView(MailMimeType)) {
        return;
    }
    store(collection.id(), item);
    trackOutbox(collection.id(), item, true);
    checkNewMail(collection.id(), item);
    Q_EMIT messagesChanged(collection.id());
}

void MailStore::onItemChanged(const Akonadi::Item &item)
{
    if (item.mimeType() != QLatin1StringView(MailMimeType) || m_deleted.contains(item.id())) {
        return;
    }
    const qint64 folderId = item.parentCollection().id() > 0 ? item.parentCollection().id() : folderOf(item.id()).value_or(-1);
    if (folderId <= 0 || m_leftFolder.contains({folderId, item.id()})) {
        return;
    }
    if (const auto current = folderOf(item.id()); current && *current != folderId) {
        return;
    }
    if (item.hasPayload<MessagePtr>()) {
        store(folderId, item);
    } else if (const auto it = m_messages.find(folderId); it != m_messages.end()) {
        // Attribute- or flag-only notifications may arrive without ENVELOPE:
        // keep the cached headers and only refresh flags.
        if (const auto entry = it->byItem.find(item.id()); entry != it->byItem.end()) {
            updateFlags(entry->second, item.flags());
            it->dirty = true;
        }
    }
    trackOutbox(folderId, item, true);
    Q_EMIT messagesChanged(folderId);
}

void MailStore::onItemsFlagsChanged(const Akonadi::Item::List &items)
{
    QSet<qint64> folders;
    for (const auto &item : items) {
        const qint64 folderId = item.parentCollection().id() > 0 ? item.parentCollection().id() : folderOf(item.id()).value_or(-1);
        if (folderId <= 0) {
            continue;
        }
        const auto it = m_messages.find(folderId);
        if (it != m_messages.end()) {
            if (const auto entry = it->byItem.find(item.id()); entry != it->byItem.end()) {
                // The notification may come without a payload: keep the
                // headers, update the flags.
                updateFlags(entry->second, item.flags());
                it->dirty = true;
            }
        }
        folders.insert(folderId);
    }
    for (const qint64 folderId : std::as_const(folders)) {
        Q_EMIT messagesChanged(folderId);
    }
}

void MailStore::onItemRemoved(const Akonadi::Item &item)
{
    qCDebug(lcMail) << "Removed" << item.id() << "from" << item.parentCollection().id();
    const qint64 folderId = item.parentCollection().id() > 0 ? item.parentCollection().id() : folderOf(item.id()).value_or(-1);
    if (const auto outbox = m_outbox.find(item.id()); outbox != m_outbox.end()) {
        // Gone from the outbox: sent (and deleted rather than moved, as the
        // account keeps no sent folder copy).
        Q_EMIT sent(outbox->messageId, outbox->subject);
        m_outbox.erase(outbox);
    }
    if (folderId > 0) {
        forget(folderId, item.id());
        Q_EMIT messagesChanged(folderId);
    }
}

void MailStore::onItemMoved(const Akonadi::Item &item, const Akonadi::Collection &from, const Akonadi::Collection &to)
{
    qCDebug(lcMail) << "Moved" << item.id() << "from" << from.id() << "to" << to.id();
    if (const auto outbox = m_outbox.find(item.id()); outbox != m_outbox.end() && !isOutbox(to.id())) {
        const Folder *dest = folder(to.id());
        // Out of the outbox (into the sent folder): sent; moving to trash
        // is discarding, not sending.
        if (!dest || dest->proto.role() != v1::MAIL_FOLDER_ROLE_TRASH) {
            Q_EMIT sent(outbox->messageId, outbox->subject);
        }
        m_outbox.erase(outbox);
    }
    forget(from.id(), item.id());
    if (!m_deleted.contains(item.id())) {
        m_leftFolder.remove({to.id(), item.id()});
        store(to.id(), item);
    }
    Q_EMIT messagesChanged(from.id());
    Q_EMIT messagesChanged(to.id());
}

void MailStore::trackOutbox(qint64 folderId, const Akonadi::Item &item, bool reportErrors)
{
    if (!isOutbox(folderId)) {
        return;
    }
    if (!m_folderIndex.contains(folderId)) {
        // Just created by the first send: watch it now, or the move to
        // the sent folder (= sent) isn't reported.
        m_monitor->setCollectionMonitored(Akonadi::Collection(folderId));
        reloadFoldersSoon();
    }
    OutboxEntry &entry = m_outbox[item.id()];
    if (item.hasPayload<MessagePtr>()) {
        const KMime::Message &m = *item.payload<MessagePtr>();
        if (const auto *id = m.messageID()) {
            entry.messageId = QString::fromLatin1(id->identifier());
        }
        if (const auto *subject = m.subject()) {
            entry.subject = subject->asUnicodeString();
        }
    }
    if (const auto *error = item.attribute<Akonadi::ErrorAttribute>(); error && reportErrors) {
        qCInfo(lcMail) << "Sending" << entry.messageId << "failed:" << error->message();
        Q_EMIT sendFailed(entry.messageId, entry.subject, error->message());
    }
}

void MailStore::checkNewMail(qint64 folderId, const Akonadi::Item &item)
{
    const Folder *f = folder(folderId);
    if (!f || f->proto.role() != v1::MAIL_FOLDER_ROLE_INBOX) {
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_settled.contains(folderId)) {
        const qint64 last = m_lastActivity.value(folderId, now);
        if (now - last < m_newMailSettleMs) {
            // Still filling up (first sync): wait for a quiet spell.
            m_lastActivity.insert(folderId, now);
            return;
        }
        m_settled.insert(folderId);
    }
    if (item.flags().contains(Akonadi::MessageFlags::Seen)) {
        return;
    }
    const QString account = f->collection.resource();
    const v1::MessageSummary summary = summaryOf(item, folderId);
    if (QDateTime::currentSecsSinceEpoch() - summary.date().seconds() > NewMailMaxAgeSecs) {
        return;
    }
    auto &pending = m_newMail[folderId];
    if (pending && pending->items.contains(item.id())) {
        return;
    }
    if (!pending) {
        pending = std::make_shared<PendingNewMail>();
        const quint64 gen = m_loadGen;
        QTimer::singleShot(NewMailWindowMs, this, [this, folderId, account, gen] {
            if (gen != m_loadGen) {
                return;
            }
            const auto pending = m_newMail.take(folderId);
            if (!pending) {
                return;
            }
            if (pending->count > NewMailBurstLimit) {
                qCInfo(lcMail) << pending->count << "messages arrived in" << folderId << "at once: a sync, not new mail";
                return;
            }
            Q_EMIT newMail(folderId, account, pending->count, pending->latest);
        });
    }
    pending->items.insert(item.id());
    ++pending->count;
    if (pending->count == 1 || newerFirst(summary, pending->latest)) {
        pending->latest = summary;
    }
}

} // namespace e39pim
