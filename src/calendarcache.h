// The bridge's copy of calendar incidences, per Akonadi collection.
//
// A collection is loaded (all items with payload) the first time a request
// needs it, then kept up to date from an Akonadi::Monitor, so moving
// through weeks doesn't fetch everything again. The cache also turns
// Akonadi's change notifications into "what changed" signals for
// CalendarService.WatchChanges. Qt thread only.
#pragma once

#include "occurrences.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>
#include <Akonadi/Collection>
#include <Akonadi/Item>

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QSet>

#include <functional>
#include <vector>

namespace Akonadi {
class Monitor;
}

namespace e39pim {

class CalendarCache final : public QObject
{
    Q_OBJECT

public:
    explicit CalendarCache(QObject *parent = nullptr);

    // Loads the collections that aren't loaded yet, then calls done (OK or
    // the first error).
    void load(const QList<qint64> &collectionIds, std::function<void(grpc::Status)> done);

    // Loaded collections only.
    QList<IncidenceRef> incidences(qint64 collectionId) const;
    bool isLoaded(qint64 collectionId) const;

    // After the bridge's own writes: store/forget an item right away, so the
    // next query sees the change before the monitor reports it. No-ops for
    // collections that aren't loaded.
    void put(qint64 collectionId, const Akonadi::Item &item)
    {
        store(collectionId, item);
    }
    // Also remembers the item as deleted, so a late notification (from
    // before the delete) doesn't bring it back.
    void forget(qint64 collectionId, qint64 itemId);

Q_SIGNALS:
    // Calendars added, removed, renamed, recoloured...
    void calendarsChanged();
    // Events in a calendar changed. start/end: the span affected (old and
    // new times), invalid if unknown (repeating events, removed items that
    // weren't loaded).
    void eventsChanged(qint64 collectionId, const QDateTime &start, const QDateTime &end);
    void todosChanged(qint64 collectionId);

private:
    struct Entry {
        QHash<qint64, IncidenceRef> items; // by item ID
        bool loaded = false;
        bool loading = false;
        bool stale = false; // changed while loading: load again
        std::vector<std::function<void(grpc::Status)>> waiting;
    };

    void startLoad(qint64 collectionId);
    void finishLoad(qint64 collectionId, const grpc::Status &status);
    void watchIfCalendarAccount(const Akonadi::AgentInstance &instance);

    void onItemAdded(const Akonadi::Item &item, const Akonadi::Collection &collection);
    void onItemChanged(const Akonadi::Item &item);
    void onItemRemoved(const Akonadi::Item &item);
    void onItemMoved(const Akonadi::Item &item, const Akonadi::Collection &from, const Akonadi::Collection &to);

    // Store/remove in a loaded collection; returns the old incidence, if any.
    KCalendarCore::Incidence::Ptr store(qint64 collectionId, const Akonadi::Item &item);
    KCalendarCore::Incidence::Ptr remove(qint64 collectionId, qint64 itemId);
    // Emits eventsChanged/todosChanged for one item. beforeKnown: `before`
    // is the old version, or there was none (false: we didn't have it).
    void notify(qint64 collectionId,
                const Akonadi::Item &item,
                const KCalendarCore::Incidence::Ptr &before,
                const KCalendarCore::Incidence::Ptr &after,
                bool beforeKnown);

    Akonadi::Monitor *m_monitor;
    QHash<qint64, Entry> m_collections;
    QSet<qint64> m_knownCalendars; // calendar collection IDs seen (for collectionRemoved)
    QHash<qint64, qint64> m_itemCollection; // item ID -> collection ID (loaded items)
    // The bridge's own deletes Akonadi hasn't reported yet (item ID -> when,
    // ms since the epoch): notifications about them are stale. Item IDs
    // aren't reused.
    QHash<qint64, qint64> m_deleted;
};

} // namespace e39pim
