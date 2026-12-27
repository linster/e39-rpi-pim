#include "calendarstore.h"

#include "akonadiutil.h"
#include "occurrences.h"

#include <Akonadi/AgentManager>
#include <Akonadi/CollectionColorAttribute>
#include <Akonadi/CollectionFetchJob>
#include <Akonadi/CollectionFetchScope>
#include <Akonadi/ItemCreateJob>
#include <Akonadi/ItemDeleteJob>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/ItemModifyJob>
#include <KCalendarCore/Event>
#include <KCalendarCore/Todo>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcStore, "e39pim.store")

namespace e39pim {

namespace {
const QString GenericCalendarMimeType = QStringLiteral("text/calendar");

// Akonadi's message for a modify with an outdated revision.
constexpr QLatin1StringView RevisionConflictMarker("[LLCONFLICT]");
} // namespace

bool holdsEvents(const Akonadi::Collection &c)
{
    const auto types = c.contentMimeTypes();
    return types.contains(KCalendarCore::Event::eventMimeType()) || types.contains(GenericCalendarMimeType);
}

bool holdsTodos(const Akonadi::Collection &c)
{
    const auto types = c.contentMimeTypes();
    return types.contains(KCalendarCore::Todo::todoMimeType()) || types.contains(GenericCalendarMimeType);
}

bool isReadOnly(const Akonadi::Collection &c)
{
    const auto rights = c.rights();
    return !(rights & Akonadi::Collection::CanChangeItem) || !(rights & Akonadi::Collection::CanCreateItem);
}

bool supportsAttachments(const Akonadi::Collection &c, bool forceReadOnly)
{
    if (forceReadOnly || isReadOnly(c) || !holdsEvents(c)) {
        return false;
    }
    const QString resource = c.resource();
    if (resource.startsWith(QLatin1StringView("akonadi_google_resource"))) {
        return false;
    }
    const auto instance = Akonadi::AgentManager::self()->instance(resource);
    if (instance.isValid() && instance.type().identifier() == QLatin1StringView("akonadi_google_resource")) {
        return false;
    }
    return true;
}

uint32_t calendarColor(const Akonadi::Collection &c)
{
    if (const auto *attr = c.attribute<Akonadi::CollectionColorAttribute>(); attr && attr->color().isValid()) {
        return toArgb(attr->color());
    }
    return paletteColor(c.id());
}

uint32_t incidenceColor(const KCalendarCore::Incidence::Ptr &incidence, uint32_t fallback)
{
    const QColor color(incidence->color());
    return color.isValid() ? toArgb(color) : fallback;
}

std::optional<QTimeZone> requestZone(const std::string &name)
{
    if (name.empty()) {
        return QTimeZone::systemTimeZone();
    }
    QTimeZone zone(QByteArray::fromStdString(name));
    if (!zone.isValid()) {
        return std::nullopt;
    }
    return zone;
}

grpc::Status checkRevision(const IncidenceRef &ref, qint64 revision)
{
    if (ref.revision != revision) {
        return grpc::Status(grpc::StatusCode::ABORTED,
                            QStringLiteral("it changed meanwhile (revision %1, now %2)").arg(revision).arg(ref.revision).toStdString());
    }
    return grpc::Status::OK;
}

CalendarStore::CalendarStore(QObject *parent)
    : QObject(parent)
{
}

std::optional<Akonadi::Collection> CalendarStore::Calendars::find(qint64 id) const
{
    const auto it = std::find_if(collections.cbegin(), collections.cend(), [id](const auto &c) {
        return c.id() == id;
    });
    if (it == collections.cend()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<IncidenceRef> CalendarStore::Located::exceptionFor(const QDateTime &recurrenceId, const QTimeZone &zone) const
{
    const bool allDay = ref.incidence->allDay();
    for (const auto &other : all) {
        if (other.incidence->uid() == ref.incidence->uid() && other.incidence->hasRecurrenceId()
            && recurrenceIdFor(other.incidence->recurrenceId(), allDay, zone) == recurrenceId) {
            return other;
        }
    }
    return std::nullopt;
}

QList<IncidenceRef> CalendarStore::Located::sameUid() const
{
    QList<IncidenceRef> result;
    for (const auto &other : all) {
        if (other.itemId != ref.itemId && other.incidence->uid() == ref.incidence->uid()) {
            result.append(other);
        }
    }
    return result;
}

void CalendarStore::fetchCalendars(CalendarsDone done)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        done(status, {});
        return;
    }
    auto *job = new Akonadi::CollectionFetchJob(Akonadi::Collection::root(), Akonadi::CollectionFetchJob::Recursive, this);
    job->fetchScope().setContentMimeTypes({KCalendarCore::Event::eventMimeType(), KCalendarCore::Todo::todoMimeType(), GenericCalendarMimeType});
    job->fetchScope().setListFilter(Akonadi::CollectionFetchScope::NoFilter);
    connect(job, &KJob::result, this, [job, done = std::move(done)] {
        if (job->error()) {
            done(jobStatus(job), {});
            return;
        }
        Calendars result;
        const auto collections = job->collections();
        for (const auto &c : collections) {
            if (!c.isVirtual() && (holdsEvents(c) || holdsTodos(c))) {
                result.collections.append(c);
            }
        }
        const auto instances = Akonadi::AgentManager::self()->instances();
        for (const auto &instance : instances) {
            result.accountNames.insert(instance.identifier(), instance.name());
        }
        done(grpc::Status::OK, std::move(result));
    });
}

void CalendarStore::locate(qint64 itemId, const QString &what, LocatedDone done)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        done(status, {});
        return;
    }
    auto notFound = [itemId, what] {
        return e39pim::notFound(QStringLiteral("no %1 %2").arg(what).arg(itemId));
    };
    auto *job = new Akonadi::ItemFetchJob(Akonadi::Item(itemId), this);
    // Without this the item's parentCollection() is a placeholder (ID -3).
    job->fetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);
    connect(job, &KJob::result, this, [this, job, itemId, notFound, done = std::move(done)]() mutable {
        if (job->error() || job->items().isEmpty()) {
            qCDebug(lcStore) << "Item" << itemId << "fetch:" << job->errorString();
            done(notFound(), {});
            return;
        }
        const qint64 collectionId = job->items().first().parentCollection().id();
        fetchCalendars([this, itemId, collectionId, notFound, done = std::move(done)](grpc::Status status, Calendars calendars) mutable {
            if (!status.ok()) {
                done(status, {});
                return;
            }
            const auto calendar = calendars.find(collectionId);
            if (!calendar) {
                done(notFound(), {});
                return;
            }
            m_cache.load({collectionId}, [this, itemId, calendar = *calendar, notFound, done = std::move(done)](grpc::Status status) {
                if (!status.ok()) {
                    done(status, {});
                    return;
                }
                Located located;
                located.calendar = calendar;
                located.all = m_cache.incidences(calendar.id());
                const auto it = std::find_if(located.all.cbegin(), located.all.cend(), [itemId](const IncidenceRef &r) {
                    return r.itemId == itemId;
                });
                if (it == located.all.cend()) {
                    done(notFound(), {});
                    return;
                }
                located.ref = *it;
                done(grpc::Status::OK, std::move(located));
            });
        });
    });
}

void CalendarStore::create(const Akonadi::Collection &calendar, const KCalendarCore::Incidence::Ptr &incidence, WriteDone done)
{
    Akonadi::Item item;
    item.setMimeType(incidence->mimeType());
    item.setPayload<KCalendarCore::Incidence::Ptr>(incidence);
    auto *job = new Akonadi::ItemCreateJob(item, calendar, this);
    connect(job, &KJob::result, this, [this, job, calendarId = calendar.id(), incidence, done = std::move(done)] {
        if (job->error()) {
            qCWarning(lcStore) << "Creating" << incidence->summary() << "failed:" << job->errorString();
            done(jobStatus(job), {});
            return;
        }
        const Akonadi::Item created = job->item();
        qCInfo(lcStore) << "Created item" << created.id() << "in" << calendarId << incidence->summary();
        Akonadi::Item stored = created;
        stored.setPayload<KCalendarCore::Incidence::Ptr>(incidence);
        m_cache.put(calendarId, stored);
        done(grpc::Status::OK, IncidenceRef{created.id(), created.revision(), incidence});
    });
}

void CalendarStore::modify(qint64 collectionId, qint64 itemId, qint64 revision, const KCalendarCore::Incidence::Ptr &incidence, WriteDone done)
{
    Akonadi::Item item(itemId);
    item.setRevision(static_cast<int>(revision));
    item.setMimeType(incidence->mimeType());
    item.setPayload<KCalendarCore::Incidence::Ptr>(incidence);
    auto *job = new Akonadi::ItemModifyJob(item, this);
    // Its default for revision conflicts is a dialog. There's no one to see
    // it; tell the client instead.
    job->disableAutomaticConflictHandling();
    connect(job, &KJob::result, this, [this, job, collectionId, itemId, revision, incidence, done = std::move(done)] {
        if (job->error()) {
            qCWarning(lcStore) << "Modifying item" << itemId << "failed:" << job->errorString();
            if (job->errorString().contains(RevisionConflictMarker)) {
                done(grpc::Status(grpc::StatusCode::ABORTED,
                                  QStringLiteral("it changed meanwhile (revision %1 is outdated)").arg(revision).toStdString()),
                     {});
            } else {
                done(jobStatus(job), {});
            }
            return;
        }
        Akonadi::Item stored = job->item();
        stored.setPayload<KCalendarCore::Incidence::Ptr>(incidence);
        qCInfo(lcStore) << "Modified item" << itemId << "now revision" << stored.revision();
        m_cache.put(collectionId, stored);
        done(grpc::Status::OK, IncidenceRef{itemId, stored.revision(), incidence});
    });
}

void CalendarStore::remove(qint64 collectionId, const QList<qint64> &itemIds, std::function<void(grpc::Status)> done)
{
    Akonadi::Item::List items;
    for (const qint64 id : itemIds) {
        items.append(Akonadi::Item(id));
    }
    auto *job = new Akonadi::ItemDeleteJob(items, this);
    connect(job, &KJob::result, this, [this, job, collectionId, itemIds, done = std::move(done)] {
        if (job->error()) {
            qCWarning(lcStore) << "Deleting items" << itemIds << "failed:" << job->errorString();
            done(jobStatus(job));
            return;
        }
        qCInfo(lcStore) << "Deleted items" << itemIds;
        for (const qint64 id : itemIds) {
            m_cache.forget(collectionId, id);
        }
        done(grpc::Status::OK);
    });
}

} // namespace e39pim
