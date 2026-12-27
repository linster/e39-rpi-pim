// Calendar data shared by CalendarService and TodoService: which
// collections are calendars, finding an item, the incidence cache, and the
// Akonadi jobs that write. Qt thread only.
#pragma once

#include "calendarcache.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/Collection>
#include <KCalendarCore/Incidence>

#include <QHash>
#include <QList>
#include <QObject>
#include <QTimeZone>

#include <functional>
#include <optional>

namespace e39pim {

// Collection properties.
bool holdsEvents(const Akonadi::Collection &c);
bool holdsTodos(const Akonadi::Collection &c);
bool isReadOnly(const Akonadi::Collection &c);
// True for writable event calendars whose backing store preserves RFC 5545
// inline binary ATTACH (iCal / CalDAV; false for Google Calendar & read-only).
bool supportsAttachments(const Akonadi::Collection &c, bool forceReadOnly = false);
uint32_t calendarColor(const Akonadi::Collection &c);
// The incidence's own colour, else `fallback`.
uint32_t incidenceColor(const KCalendarCore::Incidence::Ptr &incidence, uint32_t fallback);

// The zone a request asks for (IANA name); empty = the bridge's zone;
// nullopt if the name is unknown.
std::optional<QTimeZone> requestZone(const std::string &name);

class CalendarStore final : public QObject
{
    Q_OBJECT

public:
    explicit CalendarStore(QObject *parent = nullptr);

    CalendarCache &cache()
    {
        return m_cache;
    }

    // Collections holding events and/or to-dos, with their account names.
    struct Calendars {
        QList<Akonadi::Collection> collections;
        QHash<QString, QString> accountNames; // resource identifier -> name

        std::optional<Akonadi::Collection> find(qint64 id) const;
    };
    using CalendarsDone = std::function<void(grpc::Status, Calendars)>;
    void fetchCalendars(CalendarsDone done);

    // An item with its calendar and the calendar's other incidences (a
    // repeating event's exceptions are items of their own there).
    struct Located {
        Akonadi::Collection calendar;
        IncidenceRef ref;
        QList<IncidenceRef> all;

        // The exception of ref's series for `recurrenceId`, if there is one.
        std::optional<IncidenceRef> exceptionFor(const QDateTime &recurrenceId, const QTimeZone &zone) const;
        // The other incidences with ref's UID (a series' exceptions).
        QList<IncidenceRef> sameUid() const;
    };
    using LocatedDone = std::function<void(grpc::Status, Located)>;
    // NOT_FOUND (with `what` in the message, e.g. "event") if there's no
    // such item in a calendar.
    void locate(qint64 itemId, const QString &what, LocatedDone done);

    using WriteDone = std::function<void(grpc::Status, IncidenceRef)>;
    // Writes go to Akonadi and, once it has them, to the cache, so the next
    // query sees them (the monitor's notification follows).
    void create(const Akonadi::Collection &calendar, const KCalendarCore::Incidence::Ptr &incidence, WriteDone done);
    // ABORTED if the item's revision in Akonadi isn't `revision` (it
    // changed meanwhile).
    void modify(qint64 collectionId, qint64 itemId, qint64 revision, const KCalendarCore::Incidence::Ptr &incidence, WriteDone done);
    void remove(qint64 collectionId, const QList<qint64> &itemIds, std::function<void(grpc::Status)> done);

private:
    CalendarCache m_cache;
};

// ABORTED when the client's revision isn't the item's.
grpc::Status checkRevision(const IncidenceRef &ref, qint64 revision);

} // namespace e39pim
