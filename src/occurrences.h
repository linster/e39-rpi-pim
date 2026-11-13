// Expanding events into occurrences (CalendarService.ListEvents).
//
// Plain KCalendarCore, no Akonadi, so it's unit-tested straight from .ics
// files (tests/occurrences_test.cpp).
//
// Not KCalendarCore::OccurrenceIterator, because it
// - returns occurrences of repeating events only if they *start* in the
//   range (a weekend trip that started Friday is missing on Saturday), and
// - doesn't put floating times (no time zone) in a zone.
#pragma once

#include <KCalendarCore/Event>

#include <QDateTime>
#include <QList>
#include <QTimeZone>

namespace e39pim {

// An incidence with the Akonadi item it's stored in. Exceptions of a
// repeating event (RECURRENCE-ID) are items of their own, with the same UID
// as the series.
struct IncidenceRef {
    qint64 itemId = -1;
    qint64 revision = 0;
    KCalendarCore::Incidence::Ptr incidence;
};

struct Occurrence {
    KCalendarCore::Event::Ptr event; // the series, or the exception for this occurrence
    qint64 itemId = -1;              // the item holding `event`
    qint64 revision = 0;             // ... and its revision
    qint64 seriesItemId = -1;        // the series' item (= itemId if it doesn't repeat)
    bool recurring = false;
    // The occurrence's original start (iCalendar RECURRENCE-ID), UTC; all-day:
    // the date at 00:00 UTC. Invalid if it doesn't repeat.
    QDateTime recurrenceId;
    bool allDay = false;
    QDateTime start; // timed, UTC
    QDateTime end;   // timed, UTC
    QDate startDate; // all-day
    QDate endDate;   // all-day, exclusive

    // Where the occurrence starts/ends on the time line, in `zone` (all-day:
    // midnight there).
    QDateTime startInstant(const QTimeZone &zone) const;
    QDateTime endInstant(const QTimeZone &zone) const;
};

// The occurrences of the events among `incidences` that overlap
// [start, end), sorted by start then end. Floating times and all-day dates
// are in `zone`. Non-events (to-dos, journals) are ignored.
QList<Occurrence> expandEvents(const QList<IncidenceRef> &incidences, const QDateTime &start, const QDateTime &end, const QTimeZone &zone);

// One occurrence with the event's own times: an event that doesn't repeat,
// or an exception (then the caller sets recurring/recurrenceId).
Occurrence singleOccurrence(const KCalendarCore::Event::Ptr &event, const IncidenceRef &ref, qint64 seriesItemId, const QTimeZone &zone);

// The occurrence of repeating `event` (stored in `ref`) at series time
// `time` (as KCalendarCore's Recurrence returns them).
Occurrence seriesOccurrence(const KCalendarCore::Event::Ptr &event, const IncidenceRef &ref, const QDateTime &time, const QTimeZone &zone);

// The series time of repeating `event` whose recurrence ID is
// `recurrenceId` (see Occurrence), or an invalid QDateTime if it has no such
// occurrence (not on its schedule, or removed by EXDATE).
QDateTime seriesTimeFor(const KCalendarCore::Event::Ptr &event, const QDateTime &recurrenceId, const QTimeZone &zone);

// A KCalendarCore date-time in `zone` if it's floating (no zone), else
// unchanged.
QDateTime inZone(const QDateTime &dateTime, const QTimeZone &zone);

// The recurrence ID (see Occurrence::recurrenceId) of a series time or an
// exception's RECURRENCE-ID.
QDateTime recurrenceIdFor(const QDateTime &dateTime, bool allDay, const QTimeZone &zone);

} // namespace e39pim
