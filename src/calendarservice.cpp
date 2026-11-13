#include "calendarservice.h"

#include "akonadiutil.h"
#include "occurrences.h"

#include <Akonadi/AgentManager>
#include <Akonadi/CollectionColorAttribute>
#include <Akonadi/CollectionFetchJob>
#include <Akonadi/CollectionFetchScope>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <KCalUtils/IncidenceFormatter>
#include <KCalendarCore/Event>
#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/RecurrenceRule>
#include <KCalendarCore/Todo>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcCalendar, "e39pim.calendar")

namespace e39pim {

namespace {

constexpr qint64 MaxRangeDays = 366;
const QString GenericCalendarMimeType = QStringLiteral("text/calendar");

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

// The zone a request asks for; nullopt if the name is unknown.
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

void setDate(v1::Date *out, const QDate &date)
{
    out->set_year(date.year());
    out->set_month(date.month());
    out->set_day(date.day());
}

QString zoneName(const QDateTime &dt)
{
    switch (dt.timeSpec()) {
    case Qt::LocalTime:
        return {}; // floating
    case Qt::UTC:
        return QStringLiteral("UTC");
    default:
        return QString::fromUtf8(dt.timeZone().id());
    }
}

v1::EventStatus toProto(KCalendarCore::Incidence::Status status)
{
    switch (status) {
    case KCalendarCore::Incidence::StatusConfirmed:
        return v1::EVENT_STATUS_CONFIRMED;
    case KCalendarCore::Incidence::StatusTentative:
        return v1::EVENT_STATUS_TENTATIVE;
    case KCalendarCore::Incidence::StatusCanceled:
        return v1::EVENT_STATUS_CANCELLED;
    default:
        return v1::EVENT_STATUS_UNSPECIFIED;
    }
}

// EventOccurrence or Event. Only the fields that apply: mutable_*() would
// set the others (to 1970 / 0-0-0).
template<typename Msg>
void fillTimes(Msg *out, const Occurrence &o)
{
    if (o.allDay) {
        setDate(out->mutable_start_date(), o.startDate);
        setDate(out->mutable_end_date(), o.endDate);
    } else {
        setTimestamp(out->mutable_start(), o.start);
        setTimestamp(out->mutable_end(), o.end);
    }
}

void fillOccurrence(v1::EventOccurrence *out, const Occurrence &o, const Akonadi::Collection &calendar)
{
    out->set_event_id(toApiId(o.seriesItemId));
    if (o.recurring) {
        setTimestamp(out->mutable_recurrence_id(), o.recurrenceId);
    }
    out->set_calendar_id(toApiId(calendar.id()));
    out->set_summary(o.event->summary().toStdString());
    out->set_location(o.event->location().toStdString());
    out->set_all_day(o.allDay);
    fillTimes(out, o);
    out->set_color_argb(incidenceColor(o.event, calendarColor(calendar)));
    out->set_recurring(o.recurring);
    out->set_read_only(isReadOnly(calendar));
    out->set_revision(o.revision);
}

// `series`: the series' event when `o` is an occurrence (for the recurrence
// fields), else o.event.
void fillEvent(v1::Event *out, const Occurrence &o, const KCalendarCore::Event::Ptr &series, const Akonadi::Collection &calendar)
{
    const auto &event = o.event;
    out->set_event_id(toApiId(o.seriesItemId));
    if (o.recurring && o.recurrenceId.isValid()) {
        setTimestamp(out->mutable_recurrence_id(), o.recurrenceId);
    }
    out->set_calendar_id(toApiId(calendar.id()));
    out->set_revision(o.revision);
    out->set_read_only(isReadOnly(calendar));
    out->set_color_argb(incidenceColor(event, calendarColor(calendar)));

    out->set_summary(event->summary().toStdString());
    out->set_location(event->location().toStdString());
    out->set_description(event->description().toStdString());
    out->set_all_day(o.allDay);
    fillTimes(out, o);
    if (!o.allDay) {
        out->set_time_zone(zoneName(event->dtStart()).toStdString());
    }
    if (series->recurs()) {
        if (auto *rule = series->recurrence()->defaultRRuleConst()) {
            KCalendarCore::ICalFormat format;
            QString rrule = format.toString(rule).trimmed();
            if (rrule.startsWith(QLatin1StringView("RRULE:"))) {
                rrule = rrule.mid(6);
            }
            out->set_rrule(rrule.toStdString());
        }
        out->set_recurrence_text(KCalUtils::IncidenceFormatter::recurrenceString(series).toStdString());
    }
    out->set_status(toProto(event->status()));

    out->set_organizer((event->organizer().name().isEmpty() ? event->organizer().email() : event->organizer().name()).toStdString());
    out->set_attendee_count(static_cast<int32_t>(event->attendees().size()));
    QList<int> reminders;
    const auto alarms = event->alarms();
    for (const auto &alarm : alarms) {
        if (alarm->enabled() && alarm->hasStartOffset()) {
            reminders.append(static_cast<int>(-alarm->startOffset().asSeconds() / 60));
        }
    }
    std::sort(reminders.begin(), reminders.end());
    for (int minutes : std::as_const(reminders)) {
        out->add_reminder_minutes_before(minutes);
    }
    out->set_url(event->url().toString().toStdString());
}

} // namespace

CalendarService::CalendarService(QObject *parent)
    : QObject(parent)
{
    m_coalesce.setSingleShot(true);
    m_coalesce.setInterval(CoalesceMs);
    connect(&m_coalesce, &QTimer::timeout, this, &CalendarService::flushNotices);

    // Changes are only collected while someone watches: a new watcher gets
    // `ready` (query now) first, so older changes mean nothing to it. The
    // timer is only started if it isn't running, so during a long sync
    // notices still go out every CoalesceMs.
    connect(&m_cache, &CalendarCache::calendarsChanged, this, [this] {
        if (m_watchers.empty()) {
            return;
        }
        m_calendarsChanged = true;
        if (!m_coalesce.isActive()) {
            m_coalesce.start();
        }
    });
    connect(&m_cache, &CalendarCache::eventsChanged, this, &CalendarService::queueEventsChanged);
    connect(&m_cache, &CalendarCache::todosChanged, this, [this](qint64 collectionId) {
        if (m_watchers.empty()) {
            return;
        }
        m_todosChanged.insert(collectionId);
        if (!m_coalesce.isActive()) {
            m_coalesce.start();
        }
    });
}

void CalendarService::fetchCalendars(CalendarsDone done)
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

grpc::ServerUnaryReactor *CalendarService::ListCalendars(grpc::CallbackServerContext *context,
                                                         const v1::ListCalendarsRequest * /*request*/,
                                                         v1::ListCalendarsResponse *response)
{
    return onQt(context, [this, response](UnaryCall call) {
        fetchCalendars([response, call](grpc::Status status, Calendars calendars) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            auto &list = calendars.collections;
            std::sort(list.begin(), list.end(), [&calendars](const Akonadi::Collection &a, const Akonadi::Collection &b) {
                const QString aa = calendars.accountNames.value(a.resource()), ba = calendars.accountNames.value(b.resource());
                if (aa != ba) {
                    return QString::localeAwareCompare(aa, ba) < 0;
                }
                return QString::localeAwareCompare(a.displayName(), b.displayName()) < 0;
            });
            for (const auto &c : std::as_const(list)) {
                auto *out = response->add_calendars();
                out->set_id(toApiId(c.id()));
                out->set_name(c.displayName().toStdString());
                out->set_account_id(c.resource().toStdString());
                out->set_account_name(calendars.accountNames.value(c.resource()).toStdString());
                out->set_color_argb(calendarColor(c));
                out->set_read_only(isReadOnly(c));
                out->set_has_events(holdsEvents(c));
                out->set_has_todos(holdsTodos(c));
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *CalendarService::ListEvents(grpc::CallbackServerContext *context,
                                                      const v1::ListEventsRequest *request,
                                                      v1::ListEventsResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        listEvents(request, response, call);
    });
}

void CalendarService::listEvents(const v1::ListEventsRequest *request, v1::ListEventsResponse *response, UnaryCall call)
{
    if (!request->has_start() || !request->has_end()) {
        call.finish(invalidArgument(QStringLiteral("start and end are required")));
        return;
    }
    const QDateTime start = fromTimestamp(request->start());
    const QDateTime end = fromTimestamp(request->end());
    if (start >= end) {
        call.finish(invalidArgument(QStringLiteral("start must be before end")));
        return;
    }
    if (start.daysTo(end) > MaxRangeDays) {
        call.finish(invalidArgument(QStringLiteral("the range is longer than %1 days").arg(MaxRangeDays)));
        return;
    }
    const auto zone = requestZone(request->time_zone());
    if (!zone) {
        call.finish(invalidArgument(QStringLiteral("unknown time zone %1").arg(QString::fromStdString(request->time_zone()))));
        return;
    }
    QSet<qint64> wanted;
    for (const auto &id : request->calendar_ids()) {
        const auto parsed = fromApiId(id);
        if (!parsed) {
            call.finish(notFound(QStringLiteral("no calendar %1").arg(QString::fromStdString(id))));
            return;
        }
        wanted.insert(*parsed);
    }

    fetchCalendars([this, response, call, start, end, zone = *zone, wanted](grpc::Status status, Calendars calendars) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        QHash<qint64, Akonadi::Collection> selected;
        for (const auto &c : std::as_const(calendars.collections)) {
            if (holdsEvents(c) && (wanted.isEmpty() || wanted.contains(c.id()))) {
                selected.insert(c.id(), c);
            }
        }
        for (const qint64 id : wanted) {
            if (!selected.contains(id)) {
                call.finish(notFound(QStringLiteral("no calendar with events %1").arg(id)));
                return;
            }
        }
        m_cache.load(selected.keys(), [this, response, call, start, end, zone, selected](grpc::Status status) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            struct Entry {
                Occurrence occurrence;
                qint64 collectionId;
            };
            QList<Entry> all;
            for (auto it = selected.cbegin(); it != selected.cend(); ++it) {
                const auto occurrences = expandEvents(m_cache.incidences(it.key()), start, end, zone);
                for (const auto &o : occurrences) {
                    all.append({o, it.key()});
                }
            }
            std::stable_sort(all.begin(), all.end(), [&zone](const Entry &a, const Entry &b) {
                const auto as = a.occurrence.startInstant(zone), bs = b.occurrence.startInstant(zone);
                if (as != bs) {
                    return as < bs;
                }
                return a.occurrence.endInstant(zone) < b.occurrence.endInstant(zone);
            });
            for (const auto &entry : std::as_const(all)) {
                fillOccurrence(response->add_occurrences(), entry.occurrence, selected.value(entry.collectionId));
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *CalendarService::GetEvent(grpc::CallbackServerContext *context,
                                                    const v1::GetEventRequest *request,
                                                    v1::Event *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        getEvent(request, response, call);
    });
}

void CalendarService::getEvent(const v1::GetEventRequest *request, v1::Event *response, UnaryCall call)
{
    const auto itemId = fromApiId(request->event_id());
    if (!itemId) {
        call.finish(notFound(QStringLiteral("no event %1").arg(QString::fromStdString(request->event_id()))));
        return;
    }
    const auto zone = requestZone(request->time_zone());
    if (!zone) {
        call.finish(invalidArgument(QStringLiteral("unknown time zone %1").arg(QString::fromStdString(request->time_zone()))));
        return;
    }
    const QDateTime recurrenceId = request->has_recurrence_id() ? fromTimestamp(request->recurrence_id()) : QDateTime();
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }

    // Which calendar is it in? Then work from that calendar's cache (the
    // event's exceptions are items of their own there).
    auto *job = new Akonadi::ItemFetchJob(Akonadi::Item(*itemId), this);
    // Without this the item's parentCollection() is a placeholder (ID -3).
    job->fetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);
    connect(job, &KJob::result, this, [this, job, response, call, itemId = *itemId, zone = *zone, recurrenceId] {
        if (job->error() || job->items().isEmpty()) {
            qCDebug(lcCalendar) << "GetEvent" << itemId << "fetch:" << job->errorString();
            call.finish(notFound(QStringLiteral("no event %1").arg(itemId)));
            return;
        }
        const qint64 collectionId = job->items().first().parentCollection().id();
        qCDebug(lcCalendar) << "GetEvent" << itemId << "is in collection" << collectionId;
        fetchCalendars([this, response, call, itemId, zone, recurrenceId, collectionId](grpc::Status status, Calendars calendars) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            const auto it = std::find_if(calendars.collections.cbegin(), calendars.collections.cend(), [collectionId](const auto &c) {
                return c.id() == collectionId;
            });
            if (it == calendars.collections.cend()) {
                call.finish(notFound(QStringLiteral("no event %1").arg(itemId)));
                return;
            }
            const Akonadi::Collection calendar = *it;
            m_cache.load({collectionId}, [this, response, call, itemId, zone, recurrenceId, calendar](grpc::Status status) {
                if (!status.ok()) {
                    call.finish(status);
                    return;
                }
                const auto refs = m_cache.incidences(calendar.id());
                const auto refIt = std::find_if(refs.cbegin(), refs.cend(), [itemId](const IncidenceRef &r) {
                    return r.itemId == itemId;
                });
                if (refIt == refs.cend() || refIt->incidence->type() != KCalendarCore::Incidence::TypeEvent) {
                    call.finish(notFound(QStringLiteral("no event %1").arg(itemId)));
                    return;
                }
                const IncidenceRef &ref = *refIt;
                const auto series = ref.incidence.staticCast<KCalendarCore::Event>();

                if (!recurrenceId.isValid()) {
                    Occurrence o = singleOccurrence(series, ref, ref.itemId, zone);
                    if (series->hasRecurrenceId()) { // asked for an exception's own item
                        o.recurring = true;
                        o.recurrenceId = recurrenceIdFor(series->recurrenceId(), series->allDay(), zone);
                    }
                    fillEvent(response, o, series, calendar);
                    call.finish();
                    return;
                }

                // One occurrence: its exception if there is one, else the
                // series at that time.
                for (const auto &other : refs) {
                    if (other.incidence->type() == KCalendarCore::Incidence::TypeEvent && other.incidence->uid() == series->uid()
                        && other.incidence->hasRecurrenceId()
                        && recurrenceIdFor(other.incidence->recurrenceId(), series->allDay(), zone) == recurrenceId) {
                        const auto exception = other.incidence.staticCast<KCalendarCore::Event>();
                        Occurrence o = singleOccurrence(exception, other, ref.itemId, zone);
                        o.recurring = true;
                        o.recurrenceId = recurrenceId;
                        fillEvent(response, o, series, calendar);
                        call.finish();
                        return;
                    }
                }
                const QDateTime time = seriesTimeFor(series, recurrenceId, zone);
                if (!time.isValid()) {
                    call.finish(notFound(QStringLiteral("event %1 has no occurrence at %2").arg(itemId).arg(recurrenceId.toString(Qt::ISODate))));
                    return;
                }
                fillEvent(response, seriesOccurrence(series, ref, time, zone), series, calendar);
                call.finish();
            });
        });
    });
}

grpc::ServerWriteReactor<v1::ChangeNotice> *CalendarService::WatchChanges(grpc::CallbackServerContext * /*context*/,
                                                                         const v1::WatchChangesRequest * /*request*/)
{
    using Writer = StreamWriter<v1::ChangeNotice>;
    return startStream<v1::ChangeNotice>(Writer::Mode::QueueAll, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        v1::ChangeNotice ready;
        ready.mutable_ready();
        writer->send(ready);
    });
}

void CalendarService::queueEventsChanged(qint64 collectionId, const QDateTime &start, const QDateTime &end)
{
    if (m_watchers.empty()) {
        return;
    }
    Span &span = m_eventsChanged[collectionId];
    if (!start.isValid() || !end.isValid()) {
        span.unknown = true;
    } else if (!span.unknown) {
        span.start = span.start.isValid() ? std::min(span.start, start) : start;
        span.end = span.end.isValid() ? std::max(span.end, end) : end;
    }
    if (!m_coalesce.isActive()) {
        m_coalesce.start();
    }
}

void CalendarService::flushNotices()
{
    QList<v1::ChangeNotice> notices;
    if (m_calendarsChanged) {
        v1::ChangeNotice notice;
        notice.mutable_calendars_changed();
        notices.append(notice);
    }
    for (auto it = m_eventsChanged.cbegin(); it != m_eventsChanged.cend(); ++it) {
        v1::ChangeNotice notice;
        auto *changed = notice.mutable_events_changed();
        changed->set_calendar_id(toApiId(it.key()));
        if (!it->unknown) {
            setTimestamp(changed->mutable_start(), it->start);
            setTimestamp(changed->mutable_end(), it->end);
        }
        notices.append(notice);
    }
    for (const qint64 id : std::as_const(m_todosChanged)) {
        v1::ChangeNotice notice;
        notice.mutable_todos_changed()->set_calendar_id(toApiId(id));
        notices.append(notice);
    }
    m_calendarsChanged = false;
    m_eventsChanged.clear();
    m_todosChanged.clear();

    qCDebug(lcCalendar) << "Sending" << notices.size() << "change notices to" << m_watchers.size() << "watchers";
    for (auto *watcher : m_watchers) {
        for (const auto &notice : std::as_const(notices)) {
            watcher->send(notice);
        }
    }
}

} // namespace e39pim
