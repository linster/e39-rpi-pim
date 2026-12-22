// The bridge's view of mail in Akonadi: the folder list (with roles and
// counts) and, per folder, the headers of its messages, loaded the first
// time a folder is listed and kept up to date from an Akonadi::Monitor.
// Only headers are cached (Akonadi's ENVELOPE part, cache-only: listing
// never downloads mail); bodies are fetched per message by MailService.
//
// Also turns Akonadi's notifications into what MailService.WatchChanges
// reports: folders/messages changed, new mail in inboxes, and what happened
// to messages in the outbox. Qt thread only.
#pragma once

#include "e39pim_api/v1/mail.pb.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>
#include <Akonadi/Collection>
#include <Akonadi/CollectionStatistics>
#include <Akonadi/Item>

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace Akonadi {
class Monitor;
}

namespace e39pim {

class MailStore final : public QObject
{
    Q_OBJECT

public:
    static constexpr auto MailMimeType = "message/rfc822";
    // A burst of more new messages than this in one folder (within
    // NewMailWindowMs) is a sync catching up, not new mail.
    static constexpr int NewMailBurstLimit = 50;
    static constexpr int NewMailWindowMs = 2000;
    // Older messages arriving aren't "new mail".
    static constexpr qint64 NewMailMaxAgeSecs = 48 * 3600;
    // A folder's arrivals are new mail once it has been quiet (nothing
    // added) this long: an account's first sync adds messages without
    // pause, and isn't reported. Resources' own status can't tell: they go
    // idle between the folder list and the messages.
    static constexpr int DefaultNewMailSettleMs = 30000;

    explicit MailStore(QObject *parent = nullptr);
    ~MailStore() override;

    struct Folder {
        Akonadi::Collection collection;
        v1::MailFolder proto;
    };

    // Loads the folder list if needed, then calls done.
    void loadFolders(std::function<void(grpc::Status)> done);
    // Forces a fresh CollectionFetchJob on the next loadFolders() call (e.g.
    // immediately after SetFolderSync modifies collection sync preferences).
    void invalidateFolders();
    // After loadFolders(): in API order (per account, inbox first, then
    // depth-first by name). Empty accountId = all.
    QList<v1::MailFolder> folders(const QString &accountId = {}) const;
    const Folder *folder(qint64 id) const;
    // The folder with this role in the account, if there is one.
    const Folder *folderWithRole(const QString &accountId, v1::MailFolderRole role) const;

    // Loads a folder's message headers if needed, then calls done.
    void loadMessages(qint64 folderId, std::function<void(grpc::Status)> done);
    // After loadMessages(): newest first.
    const std::vector<v1::MessageSummary> &messages(qint64 folderId);
    // The folder a message is in, if it's in a loaded folder.
    std::optional<qint64> folderOf(qint64 itemId) const;

    // After the bridge's own moves/deletes: update the cache right away (the
    // monitor reports them too, later; doing both is harmless). Items need
    // their parent collection and an ENVELOPE payload.
    void applyMove(const Akonadi::Item::List &items, qint64 toFolderId);
    void applyRemove(const Akonadi::Item::List &items);

    // Tests: a shorter quiet time.
    void setNewMailSettleMs(int ms)
    {
        m_newMailSettleMs = ms;
    }

    // Summary of an item fetched with an ENVELOPE (or full) payload.
    static v1::MessageSummary summaryOf(const Akonadi::Item &item, qint64 folderId);
    static v1::MailFolderRole roleOf(const Akonadi::Collection &collection, const QStringList &path);

Q_SIGNALS:
    void foldersChanged();
    // Messages in the folder changed (added, removed, flags), or its
    // counts did.
    void messagesChanged(qint64 folderId);
    void newMail(qint64 folderId, const QString &accountId, int count, const v1::MessageSummary &latest);
    // Outbox: messageId is the Message-ID header (SendMessage's
    // outbox_message_id).
    void sent(const QString &messageId, const QString &subject);
    void sendFailed(const QString &messageId, const QString &subject, const QString &reason);

private:
    struct Messages {
        std::map<qint64, v1::MessageSummary> byItem;
        std::vector<v1::MessageSummary> sorted;
        bool dirty = true;
        bool loaded = false;
        bool loading = false;
        std::vector<std::function<void(grpc::Status)>> waiting;
    };
    struct PendingNewMail {
        int count = 0;
        // The monitor may report an item twice (watched by type and by
        // folder).
        QSet<qint64> items;
        v1::MessageSummary latest;
    };
    struct OutboxEntry {
        QString messageId;
        QString subject;
    };

    void startFolderLoad();
    void finishFolderLoad(const Akonadi::Collection::List &collections, const grpc::Status &status);
    void rebuildFolders(const Akonadi::Collection::List &collections);
    void startMessageLoad(qint64 folderId);
    void finishMessageLoad(qint64 folderId, const grpc::Status &status);
    void reloadFoldersSoon();
    // Monitors a mail account (IMAP, maildir) by resource; reloads folders.
    void watchIfMailAccount(const Akonadi::AgentInstance &instance);
    void onAkonadiStopped();

    void onItemAdded(const Akonadi::Item &item, const Akonadi::Collection &collection);
    void onItemChanged(const Akonadi::Item &item);
    void onItemsFlagsChanged(const Akonadi::Item::List &items);
    void onItemRemoved(const Akonadi::Item &item);
    void onItemMoved(const Akonadi::Item &item, const Akonadi::Collection &from, const Akonadi::Collection &to);
    void onStatistics(Akonadi::Collection::Id id, const Akonadi::CollectionStatistics &statistics);
    void refreshStatistics();

    void store(qint64 folderId, const Akonadi::Item &item);
    void forget(qint64 folderId, qint64 itemId);
    void checkNewMail(qint64 folderId, const Akonadi::Item &item);
    // Remembers what an outbox item is; reportErrors: emit sendFailed if
    // it carries an error.
    void trackOutbox(qint64 folderId, const Akonadi::Item &item, bool reportErrors);
    bool isOutbox(qint64 folderId) const;

    Akonadi::Monitor *m_monitor;
    QTimer m_folderReload;
    QTimer m_statisticsRefresh;
    QSet<qint64> m_statisticsDue;
    // Set while onStatistics() emits messagesChanged: that's no reason to
    // refresh again.
    bool m_applyingStatistics = false;
    bool m_foldersLoaded = false;
    bool m_foldersLoading = false;
    std::vector<std::function<void(grpc::Status)>> m_foldersWaiting;
    // In API order.
    std::vector<Folder> m_folders;
    QHash<qint64, size_t> m_folderIndex;
    QHash<qint64, Messages> m_messages;
    QHash<qint64, qint64> m_itemFolder; // item -> folder, loaded folders only
    QHash<qint64, std::shared_ptr<PendingNewMail>> m_newMail;
    // Per folder: when it was first seen or last had a message added
    // (ms since the epoch), while still waiting for its initial quiet time.
    QHash<qint64, qint64> m_lastActivity;
    // Inboxes that have finished their initial quiet time (arrivals count
    // as new mail rather than a first sync).
    QSet<qint64> m_settled;
    int m_newMailSettleMs = DefaultNewMailSettleMs;
    QHash<qint64, OutboxEntry> m_outbox; // item ID -> what it is
    // The bridge's own deletes/moves (item ID or {folder, item} -> when, ms)
    // so late Akonadi notifications from before the change don't resurrect
    // items in their old folder.
    QHash<qint64, qint64> m_deleted;
    QHash<std::pair<qint64, qint64>, qint64> m_leftFolder;
    quint64 m_loadGen = 0;
};

} // namespace e39pim
