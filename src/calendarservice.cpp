#include "calendarservice.h"

#include "akonadiutil.h"
#include "incidenceedit.h"
#include "occurrences.h"

#include <KCalUtils/IncidenceFormatter>
#include <KCalendarCore/Calendar>
#include <KCalendarCore/Event>
#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/RecurrenceRule>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcCalendar, "e39pim.calendar")

namespace e39pim {

namespace {

constexpr qint64 MaxRangeDays = 366;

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

void fillOccurrence(v1::EventOccurrence *out, const Occurrence &o, const Akonadi::Collection &calendar, bool forceReadOnly)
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
    out->set_read_only(forceReadOnly || isReadOnly(calendar));
    out->set_revision(o.revision);
    out->set_has_attachments(hasExposedAttachments(*o.event));
}

// `series`: the series' event when `o` is an occurrence (for the recurrence
// fields), else o.event.
void fillEvent(v1::Event *out, const Occurrence &o, const KCalendarCore::Event::Ptr &series, const Akonadi::Collection &calendar, bool forceReadOnly)
{
    const auto &event = o.event;
    out->set_event_id(toApiId(o.seriesItemId));
    if (o.recurring && o.recurrenceId.isValid()) {
        setTimestamp(out->mutable_recurrence_id(), o.recurrenceId);
    }
    out->set_calendar_id(toApiId(calendar.id()));
    out->set_revision(o.revision);
    out->set_read_only(forceReadOnly || isReadOnly(calendar));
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
    fillEventAttachments(*event, out);
}

// The event as one occurrence-like whole: its own times; exceptions keep
// their recurrence ID.
Occurrence wholeEvent(const KCalendarCore::Event::Ptr &event, const IncidenceRef &ref, qint64 seriesItemId, const QTimeZone &zone)
{
    Occurrence o = singleOccurrence(event, ref, seriesItemId, zone);
    if (event->hasRecurrenceId()) {
        o.recurring = true;
        o.recurrenceId = recurrenceIdFor(event->recurrenceId(), event->allDay(), zone);
    }
    return o;
}

grpc::Status failedPrecondition(const QString &message)
{
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, message.toStdString());
}

KCalendarCore::Event::Ptr cloneEvent(const KCalendarCore::Incidence::Ptr &incidence)
{
    return KCalendarCore::Event::Ptr(static_cast<KCalendarCore::Event *>(incidence->clone()));
}

} // namespace

CalendarService::CalendarService(CalendarStore &store, bool readOnly, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_readOnly(readOnly)
{
    m_coalesce.setSingleShot(true);
    m_coalesce.setInterval(CoalesceMs);
    connect(&m_coalesce, &QTimer::timeout, this, &CalendarService::flushNotices);

    // Changes are only collected while someone watches: a new watcher gets
    // `ready` (query now) first, so older changes mean nothing to it.
    auto &cache = m_store.cache();
    connect(&cache, &CalendarCache::calendarsChanged, this, [this] {
        if (!m_watchers.empty()) {
            m_calendarsChanged = true;
            queueNotice();
        }
    });
    connect(&cache, &CalendarCache::eventsChanged, this, &CalendarService::queueEventsChanged);
    connect(&cache, &CalendarCache::todosChanged, this, [this](qint64 collectionId) {
        if (!m_watchers.empty()) {
            m_todosChanged.insert(collectionId);
            queueNotice();
        }
    });
}

// --- Reading -----------------------------------------------------------------

grpc::ServerUnaryReactor *CalendarService::ListCalendars(grpc::CallbackServerContext *context,
                                                         const v1::ListCalendarsRequest * /*request*/,
                                                         v1::ListCalendarsResponse *response)
{
    return onQt(context, [this, response](UnaryCall call) {
        m_store.fetchCalendars([this, response, call](grpc::Status status, CalendarStore::Calendars calendars) {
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
                out->set_read_only(m_readOnly || isReadOnly(c));
                out->set_has_events(holdsEvents(c));
                out->set_has_todos(holdsTodos(c));
                out->set_supports_attachments(supportsAttachments(c, m_readOnly));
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
    if (!start.isValid() || !end.isValid()) {
        call.finish(invalidArgument(QStringLiteral("invalid start or end timestamp")));
        return;
    }
    if (start >= end) {
        call.finish(invalidArgument(QStringLiteral("start must be before end")));
        return;
    }
    if (start.secsTo(end) > MaxRangeDays * 86400) {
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

    m_store.fetchCalendars([this, response, call, start, end, zone = *zone, wanted](grpc::Status status, CalendarStore::Calendars calendars) {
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
        m_store.cache().load(selected.keys(), [this, response, call, start, end, zone, selected](grpc::Status status) {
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
                const auto occurrences = expandEvents(m_store.cache().incidences(it.key()), start, end, zone);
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
                fillOccurrence(response->add_occurrences(), entry.occurrence, selected.value(entry.collectionId), m_readOnly);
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

    m_store.locate(*itemId, QStringLiteral("event"), [this, response, call, itemId = *itemId, zone = *zone, recurrenceId](grpc::Status status, CalendarStore::Located located) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeEvent) {
            call.finish(notFound(QStringLiteral("no event %1").arg(itemId)));
            return;
        }
        const auto series = located.ref.incidence.staticCast<KCalendarCore::Event>();
        if (!recurrenceId.isValid()) {
            fillEvent(response, wholeEvent(series, located.ref, located.ref.itemId, zone), series, located.calendar, m_readOnly);
            call.finish();
            return;
        }
        // One occurrence: its exception if there is one, else the series at
        // that time.
        if (const auto exception = located.exceptionFor(recurrenceId, zone)) {
            Occurrence o = singleOccurrence(exception->incidence.staticCast<KCalendarCore::Event>(), *exception, located.ref.itemId, zone);
            o.recurring = true;
            o.recurrenceId = recurrenceId;
            fillEvent(response, o, series, located.calendar, m_readOnly);
            call.finish();
            return;
        }
        const QDateTime time = seriesTimeFor(series, recurrenceId, zone);
        if (!time.isValid()) {
            call.finish(notFound(QStringLiteral("event %1 has no occurrence at %2").arg(itemId).arg(recurrenceId.toString(Qt::ISODate))));
            return;
        }
        fillEvent(response, seriesOccurrence(series, located.ref, time, zone), series, located.calendar, m_readOnly);
        call.finish();
    });
}

grpc::ServerUnaryReactor *CalendarService::GetEventAttachment(grpc::CallbackServerContext *context,
                                                              const v1::GetEventAttachmentRequest *request,
                                                              v1::AttachmentData *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        getEventAttachment(request, response, call);
    });
}

void CalendarService::getEventAttachment(const v1::GetEventAttachmentRequest *request, v1::AttachmentData *response, UnaryCall call)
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
    if (request->has_recurrence_id() && !recurrenceId.isValid()) {
        call.finish(invalidArgument(QStringLiteral("invalid recurrence_id timestamp")));
        return;
    }
    const int index = request->index();

    m_store.locate(*itemId, QStringLiteral("event"), [response, call, itemId = *itemId, zone = *zone, recurrenceId, index](grpc::Status status, CalendarStore::Located located) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeEvent) {
            call.finish(notFound(QStringLiteral("no event %1").arg(itemId)));
            return;
        }
        const auto series = located.ref.incidence.staticCast<KCalendarCore::Event>();
        KCalendarCore::Event::Ptr target = series;
        if (recurrenceId.isValid()) {
            if (const auto exception = located.exceptionFor(recurrenceId, zone)) {
                target = exception->incidence.staticCast<KCalendarCore::Event>();
            } else {
                const QDateTime time = seriesTimeFor(series, recurrenceId, zone);
                if (!time.isValid()) {
                    call.finish(notFound(QStringLiteral("event %1 has no occurrence at %2").arg(itemId).arg(recurrenceId.toString(Qt::ISODate))));
                    return;
                }
            }
        }
        grpc::Status error;
        if (!extractEventAttachment(*target, index, response, &error)) {
            call.finish(error);
            return;
        }
        call.finish();
    });
}

// --- Writing -----------------------------------------------------------------

grpc::ServerUnaryReactor *CalendarService::CreateEvent(grpc::CallbackServerContext *context,
                                                       const v1::CreateEventRequest *request,
                                                       v1::Event *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        createEvent(request, response, call);
    });
}

void CalendarService::createEvent(const v1::CreateEventRequest *request, v1::Event *response, UnaryCall call)
{
    const auto calendarId = fromApiId(request->calendar_id());
    if (!calendarId) {
        call.finish(notFound(QStringLiteral("no calendar %1").arg(QString::fromStdString(request->calendar_id()))));
        return;
    }
    const QTimeZone zone = QTimeZone::systemTimeZone();
    grpc::Status error;
    const auto event = newEvent(request->event(), zone, &error);
    if (!event) {
        call.finish(error);
        return;
    }
    const bool hasInlineAttachments = !request->attachments().empty();
    if (hasInlineAttachments) {
        const google::protobuf::RepeatedField<int32_t> noRemovals;
        if (auto attStatus = applyEventAttachments(request->attachments(), noRemovals, *event); !attStatus.ok()) {
            call.finish(attStatus);
            return;
        }
    }

    m_store.fetchCalendars([this, response, call, calendarId = *calendarId, event = *event, hasInlineAttachments, zone](grpc::Status status, CalendarStore::Calendars calendars) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const auto calendar = calendars.find(calendarId);
        if (!calendar) {
            call.finish(notFound(QStringLiteral("no calendar %1").arg(calendarId)));
            return;
        }
        if (!holdsEvents(*calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 holds no events").arg(calendarId)));
            return;
        }
        if (isReadOnly(*calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(calendarId)));
            return;
        }
        if (hasInlineAttachments && !supportsAttachments(*calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 does not support attachments").arg(calendarId)));
            return;
        }
        m_store.create(*calendar, event, [this, response, call, event, calendar = *calendar, zone](grpc::Status status, IncidenceRef ref) {
            if (status.ok()) {
                fillEvent(response, wholeEvent(event, ref, ref.itemId, zone), event, calendar, m_readOnly);
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *CalendarService::UpdateEvent(grpc::CallbackServerContext *context,
                                                       const v1::UpdateEventRequest *request,
                                                       v1::Event *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        updateEvent(request, response, call);
    });
}

void CalendarService::updateEvent(const v1::UpdateEventRequest *request, v1::Event *response, UnaryCall call)
{
    const v1::Event &in = request->event();
    const auto itemId = fromApiId(in.event_id());
    if (!itemId) {
        call.finish(notFound(QStringLiteral("no event %1").arg(QString::fromStdString(in.event_id()))));
        return;
    }
    grpc::Status error;
    auto fields = eventFields(request->update_mask(), &error);
    if (!fields) {
        call.finish(error);
        return;
    }
    const bool oneOccurrence = in.has_recurrence_id();
    const bool rruleNamed = request->update_mask().paths_size() > 0 && fields->rrule;
    if (oneOccurrence && rruleNamed) {
        call.finish(invalidArgument(QStringLiteral("rrule can't be changed for one occurrence")));
        return;
    }
    const QDateTime recurrenceId = oneOccurrence ? fromTimestamp(in.recurrence_id()) : QDateTime();
    if (oneOccurrence && !recurrenceId.isValid()) {
        call.finish(invalidArgument(QStringLiteral("invalid recurrence_id timestamp")));
        return;
    }
    const auto zone = requestZone(request->time_zone());
    if (!zone) {
        call.finish(invalidArgument(QStringLiteral("unknown time zone %1").arg(QString::fromStdString(request->time_zone()))));
        return;
    }

    m_store.locate(*itemId, QStringLiteral("event"), [this, request, response, call, fields = *fields, rruleNamed, recurrenceId, zone = *zone](grpc::Status status, CalendarStore::Located located) mutable {
        const v1::Event &in = request->event();
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeEvent) {
            call.finish(notFound(QStringLiteral("no event %1").arg(located.ref.itemId)));
            return;
        }
        if (isReadOnly(located.calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(located.calendar.id())));
            return;
        }
        const bool touchAttachments = !request->add_attachments().empty() || !request->remove_attachment_indices().empty();
        if (!request->add_attachments().empty() && !supportsAttachments(located.calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 does not support attachments").arg(located.calendar.id())));
            return;
        }
        const auto series = located.ref.incidence.staticCast<KCalendarCore::Event>();
        const Akonadi::Collection calendar = located.calendar;
        const qint64 seriesId = located.ref.itemId;

        auto applyAll = [&](const KCalendarCore::Event::Ptr &target) -> grpc::Status {
            if (auto status = applyEvent(in, fields, target, zone); !status.ok()) {
                return status;
            }
            if (touchAttachments) {
                return applyEventAttachments(request->add_attachments(), request->remove_attachment_indices(), target);
            }
            return grpc::Status::OK;
        };

        // Writes `changed` (an existing item) and answers with it.
        auto modify = [this, response, call, calendar, zone](const IncidenceRef &target, qint64 seriesItemId, const KCalendarCore::Event::Ptr &changed,
                                                              const KCalendarCore::Event::Ptr &seriesEvent, const QDateTime &recurrenceId, qint64 revision) {
            m_store.modify(calendar.id(), target.itemId, revision, changed,
                           [this, response, call, calendar, zone, seriesItemId, changed, seriesEvent, recurrenceId](grpc::Status status, IncidenceRef ref) {
                               if (status.ok()) {
                                   Occurrence o = wholeEvent(changed, ref, seriesItemId, zone);
                                   if (recurrenceId.isValid()) {
                                       o.recurrenceId = recurrenceId;
                                   }
                                   fillEvent(response, o, seriesEvent ? seriesEvent : changed, calendar, m_readOnly);
                               }
                               call.finish(status);
                           });
        };

        if (!recurrenceId.isValid()) {
            // The whole event (or series).
            if (series->hasRecurrenceId()) {
                // An exception's own item: it can't have a rule of its own.
                if (rruleNamed) {
                    call.finish(invalidArgument(QStringLiteral("rrule can't be changed for one occurrence")));
                    return;
                }
                fields.rrule = false;
            }
            if (auto status = checkRevision(located.ref, in.revision()); !status.ok()) {
                call.finish(status);
                return;
            }
            auto changed = cloneEvent(series);
            if (auto status = applyAll(changed); !status.ok()) {
                call.finish(status);
                return;
            }
            modify(located.ref, seriesId, changed, nullptr, {}, in.revision());
            return;
        }

        // One occurrence of a series.
        fields.rrule = false;
        if (!series->recurs()) {
            call.finish(notFound(QStringLiteral("event %1 doesn't repeat").arg(seriesId)));
            return;
        }
        if (const auto exception = located.exceptionFor(recurrenceId, zone)) {
            if (auto status = checkRevision(*exception, in.revision()); !status.ok()) {
                call.finish(status);
                return;
            }
            auto changed = cloneEvent(exception->incidence);
            if (auto status = applyAll(changed); !status.ok()) {
                call.finish(status);
                return;
            }
            modify(*exception, seriesId, changed, series, recurrenceId, in.revision());
            return;
        }
        // No exception yet: the occurrence's revision is the series'.
        if (auto status = checkRevision(located.ref, in.revision()); !status.ok()) {
            call.finish(status);
            return;
        }
        const QDateTime time = seriesTimeFor(series, recurrenceId, zone);
        if (!time.isValid()) {
            call.finish(notFound(QStringLiteral("event %1 has no occurrence at %2").arg(seriesId).arg(recurrenceId.toString(Qt::ISODate))));
            return;
        }
        auto exception = KCalendarCore::Calendar::createException(series, time).staticCast<KCalendarCore::Event>();
        if (auto status = applyAll(exception); !status.ok()) {
            call.finish(status);
            return;
        }
        m_store.create(calendar, exception, [this, response, call, calendar, zone, seriesId, exception, series, recurrenceId](grpc::Status status, IncidenceRef ref) {
            if (status.ok()) {
                Occurrence o = singleOccurrence(exception, ref, seriesId, zone);
                o.recurring = true;
                o.recurrenceId = recurrenceId;
                fillEvent(response, o, series, calendar, m_readOnly);
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *CalendarService::DeleteEvent(grpc::CallbackServerContext *context,
                                                       const v1::DeleteEventRequest *request,
                                                       google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        deleteEvent(request, call);
    });
}

void CalendarService::deleteEvent(const v1::DeleteEventRequest *request, UnaryCall call)
{
    const auto itemId = fromApiId(request->event_id());
    if (!itemId) {
        call.finish(notFound(QStringLiteral("no event %1").arg(QString::fromStdString(request->event_id()))));
        return;
    }
    const QDateTime recurrenceId = request->has_recurrence_id() ? fromTimestamp(request->recurrence_id()) : QDateTime();
    if (request->has_recurrence_id() && !recurrenceId.isValid()) {
        call.finish(invalidArgument(QStringLiteral("invalid recurrence_id timestamp")));
        return;
    }
    const qint64 revision = request->revision();
    const auto zone = requestZone(request->time_zone());
    if (!zone) {
        call.finish(invalidArgument(QStringLiteral("unknown time zone %1").arg(QString::fromStdString(request->time_zone()))));
        return;
    }

    m_store.locate(*itemId, QStringLiteral("event"), [this, call, recurrenceId, revision, zone = *zone](grpc::Status status, CalendarStore::Located located) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeEvent) {
            call.finish(notFound(QStringLiteral("no event %1").arg(located.ref.itemId)));
            return;
        }
        if (isReadOnly(located.calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(located.calendar.id())));
            return;
        }
        const auto series = located.ref.incidence.staticCast<KCalendarCore::Event>();
        const qint64 calendarId = located.calendar.id();

        if (!recurrenceId.isValid()) {
            // The whole event; for a series also its exceptions.
            if (auto status = checkRevision(located.ref, revision); !status.ok()) {
                call.finish(status);
                return;
            }
            QList<qint64> ids{located.ref.itemId};
            if (!series->hasRecurrenceId()) {
                for (const auto &other : located.sameUid()) {
                    ids.append(other.itemId);
                }
            }
            m_store.remove(calendarId, ids, [call](grpc::Status status) {
                call.finish(status);
            });
            return;
        }

        // One occurrence: EXDATE on the series, and its exception (if any)
        // removed. Its revision is the exception's if there is one.
        if (!series->recurs()) {
            call.finish(notFound(QStringLiteral("event %1 doesn't repeat").arg(located.ref.itemId)));
            return;
        }
        const auto exception = located.exceptionFor(recurrenceId, zone);
        if (auto status = checkRevision(exception ? *exception : located.ref, revision); !status.ok()) {
            call.finish(status);
            return;
        }
        const QDateTime time = seriesTimeFor(series, recurrenceId, zone);
        if (!time.isValid()) {
            call.finish(notFound(QStringLiteral("event %1 has no occurrence at %2").arg(located.ref.itemId).arg(recurrenceId.toString(Qt::ISODate))));
            return;
        }
        auto changed = cloneEvent(series);
        excludeOccurrence(changed, time);
        const std::optional<qint64> exceptionId = exception ? std::optional(exception->itemId) : std::nullopt;
        m_store.modify(calendarId, located.ref.itemId, located.ref.revision, changed, [this, call, calendarId, exceptionId](grpc::Status status, IncidenceRef) {
            if (!status.ok() || !exceptionId) {
                call.finish(status);
                return;
            }
            m_store.remove(calendarId, {*exceptionId}, [call](grpc::Status status) {
                call.finish(status);
            });
        });
    });
}

// --- Change notices ------------------------------------------------------------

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

void CalendarService::queueNotice()
{
    // Only if it isn't running: during a long sync, notices still go out
    // every CoalesceMs.
    if (!m_coalesce.isActive()) {
        m_coalesce.start();
    }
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
    queueNotice();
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
