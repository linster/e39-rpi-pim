#include "occurrences.h"

#include <KCalendarCore/Recurrence>

#include <QHash>
#include <QSet>

#include <algorithm>

namespace e39pim {

QDateTime inZone(const QDateTime &dateTime, const QTimeZone &zone)
{
    if (dateTime.isValid() && dateTime.timeSpec() == Qt::LocalTime) {
        return QDateTime(dateTime.date(), dateTime.time(), zone);
    }
    return dateTime;
}

QDateTime recurrenceIdFor(const QDateTime &dateTime, bool allDay, const QTimeZone &zone)
{
    if (allDay) {
        return QDateTime(dateTime.date(), QTime(0, 0), QTimeZone::UTC);
    }
    return inZone(dateTime, zone).toUTC();
}

QDateTime Occurrence::startInstant(const QTimeZone &zone) const
{
    return allDay ? QDateTime(startDate, QTime(0, 0), zone) : start;
}

QDateTime Occurrence::endInstant(const QTimeZone &zone) const
{
    return allDay ? QDateTime(endDate, QTime(0, 0), zone) : end;
}

namespace {

bool overlaps(const Occurrence &o, const QDateTime &start, const QDateTime &end, const QTimeZone &zone)
{
    const QDateTime s = o.startInstant(zone);
    const QDateTime e = o.endInstant(zone);
    if (s == e) { // zero length: a point in time
        return s >= start && s < end;
    }
    return s < end && e > start;
}

// Days an all-day event covers (>= 1). KCalendarCore's all-day DTEND is
// inclusive (the last day).
int allDayLength(const KCalendarCore::Event::Ptr &event)
{
    const QDate first = event->dtStart().date();
    const QDate last = event->hasEndDate() ? event->dtEnd().date() : first;
    return std::max<qint64>(1, first.daysTo(last) + 1);
}

// Seconds a timed event lasts (>= 0).
qint64 timedLength(const KCalendarCore::Event::Ptr &event)
{
    if (!event->hasEndDate()) {
        return 0;
    }
    return std::max<qint64>(0, event->dtStart().secsTo(event->dtEnd()));
}

} // namespace

Occurrence singleOccurrence(const KCalendarCore::Event::Ptr &event, const IncidenceRef &ref, qint64 seriesItemId, const QTimeZone &zone)
{
    Occurrence o;
    o.event = event;
    o.itemId = ref.itemId;
    o.revision = ref.revision;
    o.seriesItemId = seriesItemId;
    o.allDay = event->allDay();
    if (o.allDay) {
        o.startDate = event->dtStart().date();
        o.endDate = o.startDate.addDays(allDayLength(event));
    } else {
        o.start = inZone(event->dtStart(), zone).toUTC();
        o.end = event->hasEndDate() ? inZone(event->dtEnd(), zone).toUTC() : o.start;
        if (o.end < o.start) {
            o.end = o.start;
        }
    }
    return o;
}

Occurrence seriesOccurrence(const KCalendarCore::Event::Ptr &event, const IncidenceRef &ref, const QDateTime &time, const QTimeZone &zone)
{
    Occurrence o;
    o.event = event;
    o.itemId = ref.itemId;
    o.revision = ref.revision;
    o.seriesItemId = ref.itemId;
    o.recurring = true;
    o.allDay = event->allDay();
    o.recurrenceId = recurrenceIdFor(time, o.allDay, zone);
    if (o.allDay) {
        o.startDate = time.date();
        o.endDate = o.startDate.addDays(allDayLength(event));
    } else {
        o.start = inZone(time, zone).toUTC();
        o.end = o.start.addSecs(timedLength(event));
    }
    return o;
}

QDateTime seriesTimeFor(const KCalendarCore::Event::Ptr &event, const QDateTime &recurrenceId, const QTimeZone &zone)
{
    if (!event->recurs() || !recurrenceId.isValid()) {
        return {};
    }
    // Look a day either side: floating and all-day times are within 14 h of
    // the UTC recurrence ID.
    const auto times = event->recurrence()->timesInInterval(recurrenceId.addDays(-1), recurrenceId.addDays(1));
    for (const QDateTime &time : times) {
        if (recurrenceIdFor(time, event->allDay(), zone) == recurrenceId) {
            return time;
        }
    }
    return {};
}

QList<Occurrence> expandEvents(const QList<IncidenceRef> &incidences, const QDateTime &start, const QDateTime &end, const QTimeZone &zone)
{
    QHash<QString, const IncidenceRef *> series;
    QMultiHash<QString, const IncidenceRef *> exceptions;
    for (const auto &ref : incidences) {
        if (!ref.incidence || ref.incidence->type() != KCalendarCore::Incidence::TypeEvent) {
            continue;
        }
        if (ref.incidence->hasRecurrenceId()) {
            exceptions.insert(ref.incidence->uid(), &ref);
        } else {
            series.insert(ref.incidence->uid(), &ref);
        }
    }

    QList<Occurrence> result;
    auto add = [&](Occurrence &&o) {
        if (overlaps(o, start, end, zone)) {
            result.append(std::move(o));
        }
    };

    for (const IncidenceRef *ref : std::as_const(series)) {
        const auto event = ref->incidence.staticCast<KCalendarCore::Event>();
        if (!event->recurs()) {
            add(singleOccurrence(event, *ref, ref->itemId, zone));
            continue;
        }

        const bool allDay = event->allDay();
        QSet<QDateTime> replaced; // occurrences that have an exception
        for (const IncidenceRef *exception : exceptions.values(event->uid())) {
            replaced.insert(recurrenceIdFor(exception->incidence->recurrenceId(), allDay, zone));
        }

        // Ask for series times in a wider window: occurrences that start
        // before the range but last into it, and floating times (any zone
        // is at most 14 h from UTC). The exact check is overlaps().
        const int days = allDay ? allDayLength(event) : 0;
        const qint64 seconds = allDay ? 0 : timedLength(event);
        const QDateTime from = start.addSecs(-seconds).addDays(-(days + 1));
        const QDateTime to = end.addDays(1);
        const auto times = event->recurrence()->timesInInterval(from, to);
        for (const QDateTime &time : times) {
            if (!replaced.contains(recurrenceIdFor(time, allDay, zone))) {
                add(seriesOccurrence(event, *ref, time, zone));
            }
        }
    }

    // Exceptions are occurrences with their own times, wherever they were
    // moved to.
    for (const IncidenceRef *ref : std::as_const(exceptions)) {
        const auto event = ref->incidence.staticCast<KCalendarCore::Event>();
        const IncidenceRef *seriesRef = series.value(event->uid());
        const bool seriesAllDay = seriesRef ? seriesRef->incidence->allDay() : event->allDay();
        Occurrence o = singleOccurrence(event, *ref, seriesRef ? seriesRef->itemId : ref->itemId, zone);
        o.recurring = true;
        o.recurrenceId = recurrenceIdFor(event->recurrenceId(), seriesAllDay, zone);
        add(std::move(o));
    }

    std::sort(result.begin(), result.end(), [&zone](const Occurrence &a, const Occurrence &b) {
        const auto as = a.startInstant(zone), bs = b.startInstant(zone);
        if (as != bs) {
            return as < bs;
        }
        const auto ae = a.endInstant(zone), be = b.endInstant(zone);
        if (ae != be) {
            return ae < be;
        }
        return a.event->summary() < b.event->summary();
    });
    return result;
}

} // namespace e39pim
