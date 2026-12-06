#include "calendarcache.h"

#include "akonadiutil.h"

#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/Monitor>
#include <Akonadi/ServerManager>
#include <KCalendarCore/Event>
#include <KCalendarCore/Incidence>
#include <KCalendarCore/Todo>

#include <QLoggingCategory>

#include <memory>

Q_LOGGING_CATEGORY(lcCache, "e39pim.cache")

namespace e39pim {

namespace {

const QString GenericCalendarMimeType = QStringLiteral("text/calendar");

bool isCalendarMimeTypes(const QStringList &types)
{
    return types.contains(KCalendarCore::Event::eventMimeType()) || types.contains(KCalendarCore::Todo::todoMimeType())
        || types.contains(GenericCalendarMimeType);
}

KCalendarCore::Incidence::Ptr incidenceOf(const Akonadi::Item &item)
{
    if (item.hasPayload<KCalendarCore::Incidence::Ptr>()) {
        return item.payload<KCalendarCore::Incidence::Ptr>();
    }
    return {};
}

// The span an incidence covers, widened for times without a zone (floating,
// all-day: they're somewhere within 14 h of UTC). Invalid for repeating
// events and exceptions (they affect other dates too).
std::pair<QDateTime, QDateTime> span(const KCalendarCore::Incidence::Ptr &incidence)
{
    if (!incidence || incidence->recurs() || incidence->hasRecurrenceId()) {
        return {};
    }
    const QDateTime start = incidence->dtStart();
    QDateTime end = incidence->dateTime(KCalendarCore::Incidence::RoleEnd);
    if (!start.isValid()) {
        return {};
    }
    if (!end.isValid() || end < start) {
        end = start;
    }
    if (incidence->allDay() || start.timeSpec() == Qt::LocalTime) {
        constexpr qint64 slack = 14 * 3600;
        const QDateTime s(start.date(), QTime(0, 0), QTimeZone::UTC);
        const QDateTime e(end.date().addDays(1), QTime(0, 0), QTimeZone::UTC);
        return {s.addSecs(-slack), e.addSecs(slack)};
    }
    return {start.toUTC(), end.toUTC()};
}

} // namespace

CalendarCache::CalendarCache(QObject *parent)
    : QObject(parent)
    , m_monitor(new Akonadi::Monitor(this))
{
    m_monitor->setObjectName(QStringLiteral("e39pim-calendar-monitor"));
    // Only calendar types and calendar-capable resources: monitoring
    // everything with fetchFullPayload() would pull full email bodies and
    // contacts into the calendar cache and fire spurious calendarsChanged().
    m_monitor->setMimeTypeMonitored(KCalendarCore::Event::eventMimeType());
    m_monitor->setMimeTypeMonitored(KCalendarCore::Todo::todoMimeType());
    m_monitor->setMimeTypeMonitored(GenericCalendarMimeType);
    m_monitor->fetchCollection(true);
    m_monitor->itemFetchScope().fetchFullPayload();
    m_monitor->itemFetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);

    auto *agents = Akonadi::AgentManager::self();
    const auto instances = agents->instances();
    for (const auto &instance : instances) {
        watchIfCalendarAccount(instance);
    }
    connect(agents, &Akonadi::AgentManager::instanceAdded, this, &CalendarCache::watchIfCalendarAccount);

    connect(m_monitor, &Akonadi::Monitor::itemAdded, this, &CalendarCache::onItemAdded);
    connect(m_monitor, &Akonadi::Monitor::itemChanged, this, [this](const Akonadi::Item &item) {
        onItemChanged(item);
    });
    connect(m_monitor, &Akonadi::Monitor::itemRemoved, this, &CalendarCache::onItemRemoved);
    connect(m_monitor, &Akonadi::Monitor::itemMoved, this, &CalendarCache::onItemMoved);

    auto calendarCollectionChanged = [this](const Akonadi::Collection &collection) {
        if (isCalendarMimeTypes(collection.contentMimeTypes())) {
            m_knownCalendars.insert(collection.id());
            Q_EMIT calendarsChanged();
        } else if (m_knownCalendars.contains(collection.id())) {
            Q_EMIT calendarsChanged();
        }
    };
    connect(m_monitor, &Akonadi::Monitor::collectionAdded, this, calendarCollectionChanged);
    connect(m_monitor, qOverload<const Akonadi::Collection &>(&Akonadi::Monitor::collectionChanged), this, calendarCollectionChanged);
    connect(m_monitor, &Akonadi::Monitor::collectionRemoved, this, [this](const Akonadi::Collection &collection) {
        bool wasCalendar = m_knownCalendars.remove(collection.id()) || isCalendarMimeTypes(collection.contentMimeTypes());
        const auto it = m_collections.find(collection.id());
        if (it != m_collections.end()) {
            wasCalendar = true;
            for (auto itemIt = it->items.cbegin(); itemIt != it->items.cend(); ++itemIt) {
                m_itemCollection.remove(itemIt.key());
            }
            if (!it->loading) {
                m_collections.erase(it);
            }
        }
        if (wasCalendar) {
            Q_EMIT calendarsChanged();
        }
    });

    // A restarted Akonadi may have different data; start over.
    connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stopped, this, [this] {
        qCInfo(lcCache) << "Akonadi stopped; clearing the cache";
        for (auto it = m_collections.begin(); it != m_collections.end();) {
            if (it->loading) {
                it->stale = true;
                ++it;
            } else {
                it = m_collections.erase(it);
            }
        }
        m_knownCalendars.clear();
        m_itemCollection.clear();
        m_deleted.clear();
    });
}

void CalendarCache::watchIfCalendarAccount(const Akonadi::AgentInstance &instance)
{
    if (isCalendarMimeTypes(instance.type().mimeTypes()) && instance.type().capabilities().contains(QLatin1StringView("Resource"))) {
        m_monitor->setResourceMonitored(instance.identifier().toLatin1());
    }
}

bool CalendarCache::isLoaded(qint64 collectionId) const
{
    const auto it = m_collections.constFind(collectionId);
    return it != m_collections.cend() && it->loaded;
}

QList<IncidenceRef> CalendarCache::incidences(qint64 collectionId) const
{
    const auto it = m_collections.constFind(collectionId);
    if (it == m_collections.cend()) {
        return {};
    }
    return it->items.values();
}

void CalendarCache::load(const QList<qint64> &collectionIds, std::function<void(grpc::Status)> done)
{
    // Calls done once every collection has finished loading.
    struct Pending {
        int remaining;
        grpc::Status status;
        std::function<void(grpc::Status)> done;
    };
    auto pending = std::make_shared<Pending>(Pending{0, grpc::Status::OK, std::move(done)});

    for (const qint64 id : collectionIds) {
        Entry &entry = m_collections[id];
        if (entry.loaded) {
            continue;
        }
        ++pending->remaining;
        entry.waiting.push_back([pending](grpc::Status status) {
            if (!status.ok() && pending->status.ok()) {
                pending->status = status;
            }
            if (--pending->remaining == 0) {
                pending->done(pending->status);
            }
        });
        if (!entry.loading) {
            startLoad(id);
        }
    }
    if (pending->remaining == 0) {
        pending->done(grpc::Status::OK);
    }
}

void CalendarCache::startLoad(qint64 collectionId)
{
    m_knownCalendars.insert(collectionId);
    m_monitor->setCollectionMonitored(Akonadi::Collection(collectionId));
    Entry &entry = m_collections[collectionId];
    entry.loading = true;
    entry.stale = false;
    qCDebug(lcCache) << "Loading collection" << collectionId;

    auto *job = new Akonadi::ItemFetchJob(Akonadi::Collection(collectionId), this);
    job->fetchScope().fetchFullPayload();
    connect(job, &KJob::result, this, [this, job, collectionId] {
        auto it = m_collections.find(collectionId);
        if (it == m_collections.end()) {
            return;
        }
        if (job->error()) {
            qCWarning(lcCache) << "Loading collection" << collectionId << "failed:" << job->errorString();
            finishLoad(collectionId, jobStatus(job));
            return;
        }
        if (it->stale) {
            startLoad(collectionId); // changed meanwhile; the result may be out of date
            return;
        }
        for (auto itemIt = it->items.cbegin(); itemIt != it->items.cend(); ++itemIt) {
            m_itemCollection.remove(itemIt.key());
        }
        it->items.clear();
        const auto items = job->items();
        for (const auto &item : items) {
            if (m_deleted.contains(item.id())) {
                continue;
            }
            if (auto incidence = incidenceOf(item)) {
                it->items.insert(item.id(), IncidenceRef{item.id(), item.revision(), incidence});
                m_itemCollection.insert(item.id(), collectionId);
            }
        }
        qCInfo(lcCache) << "Loaded collection" << collectionId << "with" << it->items.size() << "incidences";
        finishLoad(collectionId, grpc::Status::OK);
    });
}

void CalendarCache::finishLoad(qint64 collectionId, const grpc::Status &status)
{
    Entry &entry = m_collections[collectionId];
    entry.loading = false;
    entry.loaded = status.ok();
    auto waiting = std::move(entry.waiting);
    entry.waiting.clear();
    if (!status.ok()) {
        m_collections.remove(collectionId);
    }
    for (auto &callback : waiting) {
        callback(status);
    }
}

void CalendarCache::forget(qint64 collectionId, qint64 itemId)
{
    // Kept until the monitor reports the removal; long gone ones are pruned
    // (a removal that's never reported: the item wasn't monitored).
    constexpr qint64 KeepDeletedMs = 10 * 60 * 1000;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_deleted.removeIf([now](const auto &entry) {
        return now - entry.value() > KeepDeletedMs;
    });
    m_deleted.insert(itemId, now);
    remove(collectionId, itemId);
}

KCalendarCore::Incidence::Ptr CalendarCache::store(qint64 collectionId, const Akonadi::Item &item)
{
    auto it = m_collections.find(collectionId);
    if (it == m_collections.end()) {
        return {};
    }
    if (m_deleted.contains(item.id())) {
        // A notification from before the bridge deleted it, arriving late.
        qCDebug(lcCache) << "Ignoring deleted item" << item.id();
        return {};
    }
    if (it->loading) {
        it->stale = true;
        return {};
    }
    const auto existing = it->items.constFind(item.id());
    KCalendarCore::Incidence::Ptr before = existing != it->items.cend() ? existing->incidence : nullptr;
    // Notifications can arrive late (e.g. from a sync before the bridge's
    // own write was cached): never replace a newer version with an older one.
    if (existing != it->items.cend() && item.revision() < existing->revision) {
        qCDebug(lcCache) << "Ignoring revision" << item.revision() << "of item" << item.id() << "(have" << existing->revision << ")";
        return before;
    }
    if (auto incidence = incidenceOf(item)) {
        it->items.insert(item.id(), IncidenceRef{item.id(), item.revision(), incidence});
        m_itemCollection.insert(item.id(), collectionId);
    }
    return before;
}

KCalendarCore::Incidence::Ptr CalendarCache::remove(qint64 collectionId, qint64 itemId)
{
    auto it = m_collections.find(collectionId);
    if (it == m_collections.end()) {
        return {};
    }
    if (it->loading) {
        it->stale = true;
        return {};
    }
    m_itemCollection.remove(itemId);
    return it->items.take(itemId).incidence;
}

void CalendarCache::notify(qint64 collectionId,
                           const Akonadi::Item &item,
                           const KCalendarCore::Incidence::Ptr &before,
                           const KCalendarCore::Incidence::Ptr &after,
                           bool beforeKnown)
{
    // What kind of incidence: from its data, else (not loaded, removed)
    // from the item's MIME type.
    const auto &incidence = after ? after : before;
    bool isEvent = false;
    bool isTodo = false;
    if (incidence) {
        isEvent = incidence->type() == KCalendarCore::Incidence::TypeEvent;
        isTodo = incidence->type() == KCalendarCore::Incidence::TypeTodo;
    } else {
        isEvent = item.mimeType() == KCalendarCore::Event::eventMimeType();
        isTodo = item.mimeType() == KCalendarCore::Todo::todoMimeType();
    }
    if (isTodo) {
        Q_EMIT todosChanged(collectionId);
    }
    if (!isEvent) {
        return;
    }

    // The affected span covers the old and the new times. It's unknown if
    // either one is: the old version when we don't know it (beforeKnown =
    // false: a collection that wasn't loaded), or a repeating event (span()
    // is invalid).
    const auto [afterStart, afterEnd] = span(after);
    const auto [beforeStart, beforeEnd] = span(before);
    bool known = (after || before) && (before || beforeKnown);
    if ((after && !afterStart.isValid()) || (before && !beforeStart.isValid())) {
        known = false;
    }
    QDateTime start, end;
    if (known) {
        for (const auto &[s, e] : {std::pair{afterStart, afterEnd}, std::pair{beforeStart, beforeEnd}}) {
            if (s.isValid()) {
                start = start.isValid() ? std::min(start, s) : s;
                end = end.isValid() ? std::max(end, e) : e;
            }
        }
    }
    qCDebug(lcCache) << "Item" << item.id() << "in" << collectionId << "changed:" << (before ? before->summary() : QStringLiteral("(none)")) << "->"
                     << (after ? after->summary() : QStringLiteral("(none)")) << "span" << start << end;
    Q_EMIT eventsChanged(collectionId, start, end);
}

void CalendarCache::onItemAdded(const Akonadi::Item &item, const Akonadi::Collection &collection)
{
    if (!incidenceOf(item)) {
        return;
    }
    store(collection.id(), item);
    notify(collection.id(), item, {}, incidenceOf(item), true); // new: nothing before
}

void CalendarCache::onItemChanged(const Akonadi::Item &item)
{
    const qint64 collectionId = item.parentCollection().isValid() ? item.parentCollection().id() : m_itemCollection.value(item.id(), -1);
    if (collectionId < 0) {
        return;
    }
    const auto before = store(collectionId, item);
    notify(collectionId, item, before, incidenceOf(item), isLoaded(collectionId));
}

void CalendarCache::onItemRemoved(const Akonadi::Item &item)
{
    m_deleted.remove(item.id());
    const qint64 collectionId = item.parentCollection().isValid() ? item.parentCollection().id() : m_itemCollection.value(item.id(), -1);
    if (collectionId < 0) {
        return;
    }
    notify(collectionId, item, remove(collectionId, item.id()), {}, false);
}

void CalendarCache::onItemMoved(const Akonadi::Item &item, const Akonadi::Collection &from, const Akonadi::Collection &to)
{
    notify(from.id(), item, remove(from.id(), item.id()), {}, false);
    store(to.id(), item);
    notify(to.id(), item, {}, incidenceOf(item), true);
}

} // namespace e39pim
