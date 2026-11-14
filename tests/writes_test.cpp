// Writing events and to-dos over real gRPC, against an isolated Akonadi
// (akonaditest) with a copy of testdata/calendar.ics (see
// testdata/README.md). The slots run in order and build on each other.

#include "testbridge.h"

#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>

#include <google/protobuf/field_mask.pb.h>

#include <QLoggingCategory>
#include <QTest>

using namespace e39pim;
using namespace e39pim::test;
using Calendars = v1::CalendarService::Stub;
using Todos = v1::TodoService::Stub;

namespace {
const std::string Phoenix = "America/Phoenix";
} // namespace

class WritesTest : public QObject
{
    Q_OBJECT

private:
    TestBridge m_bridge;
    std::string m_calendarId;

    QList<v1::EventOccurrence> listEvents(const char *start, const char *end)
    {
        v1::ListEventsRequest request;
        *request.mutable_start() = ts(start);
        *request.mutable_end() = ts(end);
        request.set_time_zone(Phoenix);
        request.add_calendar_ids(m_calendarId);
        const auto [status, response] = call(m_bridge.calendars.get(), &Calendars::ListEvents, request);
        if (!status.ok()) {
            qWarning() << "ListEvents:" << status.error_message().c_str();
        }
        return QList<v1::EventOccurrence>(response.occurrences().begin(), response.occurrences().end());
    }

    std::optional<v1::EventOccurrence> occurrence(const char *start, const char *end, const std::string &summary)
    {
        for (const auto &o : listEvents(start, end)) {
            if (o.summary() == summary) {
                return o;
            }
        }
        return std::nullopt;
    }

    QStringList summaries(const char *start, const char *end)
    {
        QStringList result;
        for (const auto &o : listEvents(start, end)) {
            result << QString::fromStdString(o.summary());
        }
        return result;
    }

    std::pair<grpc::Status, v1::Event> update(const v1::Event &event, std::initializer_list<const char *> paths)
    {
        v1::UpdateEventRequest request;
        *request.mutable_event() = event;
        for (const char *p : paths) {
            request.mutable_update_mask()->add_paths(p);
        }
        return call(m_bridge.calendars.get(), &Calendars::UpdateEvent, request);
    }

    grpc::Status remove(const v1::EventOccurrence &o, bool oneOccurrence, qint64 revisionOffset = 0)
    {
        v1::DeleteEventRequest request;
        request.set_event_id(o.event_id());
        if (oneOccurrence) {
            *request.mutable_recurrence_id() = o.recurrence_id();
        }
        request.set_revision(o.revision() + revisionOffset);
        return call(m_bridge.calendars.get(), &Calendars::DeleteEvent, request).first;
    }

    QStringList todoSummaries(bool includeCompleted)
    {
        v1::ListTodosRequest request;
        request.add_calendar_ids(m_calendarId);
        request.set_include_completed(includeCompleted);
        const auto [status, response] = call(m_bridge.todos.get(), &Todos::ListTodos, request);
        QStringList result;
        for (const auto &t : response.todos()) {
            result << QString::fromStdString(t.summary());
        }
        return result;
    }

    std::optional<v1::Todo> todo(const std::string &summary)
    {
        v1::ListTodosRequest request;
        request.set_include_completed(true);
        const auto [status, response] = call(m_bridge.todos.get(), &Todos::ListTodos, request);
        for (const auto &t : response.todos()) {
            if (t.summary() == summary) {
                return t;
            }
        }
        return std::nullopt;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QLoggingCategory::setFilterRules(QStringLiteral("e39pim.*=true"));
        QVERIFY(m_bridge.start(QStringLiteral("Writes test calendar")));
        m_calendarId = m_bridge.calendarId();
        QVERIFY(!m_calendarId.empty());
    }

    void cleanupTestCase()
    {
        QVERIFY(m_bridge.stop());
    }

    // --- Events ------------------------------------------------------------

    void createTimedEvent()
    {
        v1::CreateEventRequest request;
        request.set_calendar_id(m_calendarId);
        auto *event = request.mutable_event();
        event->set_summary("Oil change");
        event->set_location("Garage");
        *event->mutable_start() = ts("2026-11-21T16:00:00");
        *event->mutable_end() = ts("2026-11-21T17:00:00");
        event->set_time_zone(Phoenix);
        const auto [status, created] = call(m_bridge.calendars.get(), &Calendars::CreateEvent, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(!created.event_id().empty());
        QCOMPARE(created.calendar_id(), m_calendarId);
        QCOMPARE(created.time_zone(), Phoenix);
        QCOMPARE(iso(created.start()), QStringLiteral("2026-11-21T16:00:00Z"));

        // Visible right away, and through GetEvent.
        const auto listed = occurrence("2026-11-21T07:00:00", "2026-11-22T07:00:00", "Oil change");
        QVERIFY(listed);
        QCOMPARE(listed->event_id(), created.event_id());
        v1::GetEventRequest get;
        get.set_event_id(created.event_id());
        const auto [getStatus, got] = call(m_bridge.calendars.get(), &Calendars::GetEvent, get);
        QVERIFY(getStatus.ok());
        QCOMPARE(got.location(), "Garage");
    }

    void createAllDayEvent()
    {
        v1::CreateEventRequest request;
        request.set_calendar_id(m_calendarId);
        auto *event = request.mutable_event();
        event->set_summary("Long weekend");
        event->set_all_day(true);
        event->mutable_start_date()->set_year(2026);
        event->mutable_start_date()->set_month(11);
        event->mutable_start_date()->set_day(27);
        event->mutable_end_date()->set_year(2026);
        event->mutable_end_date()->set_month(11);
        event->mutable_end_date()->set_day(30);
        const auto [status, created] = call(m_bridge.calendars.get(), &Calendars::CreateEvent, request);
        QVERIFY2(status.ok(), status.error_message().c_str());

        const auto listed = occurrence("2026-11-29T07:00:00", "2026-11-30T07:00:00", "Long weekend");
        QVERIFY(listed);
        QVERIFY(listed->all_day());
        QCOMPARE(listed->start_date().day(), 27);
        QCOMPARE(listed->end_date().day(), 30);
        // Not on the 30th (end is exclusive).
        QVERIFY(!occurrence("2026-11-30T07:00:00", "2026-12-01T07:00:00", "Long weekend"));
    }

    void createEventErrors()
    {
        v1::CreateEventRequest request;
        request.set_calendar_id(m_calendarId);
        *request.mutable_event()->mutable_start() = ts("2026-11-21T16:00:00");
        *request.mutable_event()->mutable_end() = ts("2026-11-21T17:00:00");
        QCOMPARE(call(m_bridge.calendars.get(), &Calendars::CreateEvent, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

        request.mutable_event()->set_summary("Backwards");
        *request.mutable_event()->mutable_end() = ts("2026-11-21T15:00:00");
        QCOMPARE(call(m_bridge.calendars.get(), &Calendars::CreateEvent, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

        *request.mutable_event()->mutable_end() = ts("2026-11-21T17:00:00");
        request.set_calendar_id("999999");
        QCOMPARE(call(m_bridge.calendars.get(), &Calendars::CreateEvent, request).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void updateWholeEvent()
    {
        const auto dentist = occurrence("2026-11-16T07:00:00", "2026-11-17T07:00:00", "Dentist");
        QVERIFY(dentist);

        v1::Event change;
        change.set_event_id(dentist->event_id());
        change.set_revision(dentist->revision());
        change.set_summary("Dentist (moved)");
        *change.mutable_start() = ts("2026-11-16T18:00:00");
        *change.mutable_end() = ts("2026-11-16T19:00:00");
        change.set_time_zone(Phoenix);
        const auto [status, updated] = update(change, {"summary", "start", "end", "time_zone"});
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(updated.summary(), "Dentist (moved)");
        QCOMPARE(updated.location(), "123 Main St"); // not in the mask: unchanged
        QVERIFY(updated.revision() > dentist->revision());

        const auto moved = occurrence("2026-11-16T07:00:00", "2026-11-17T07:00:00", "Dentist (moved)");
        QVERIFY(moved);
        QCOMPARE(iso(moved->start()), QStringLiteral("2026-11-16T18:00:00Z"));
        QCOMPARE(moved->revision(), updated.revision());

        // The old revision is outdated now.
        change.set_summary("Dentist (lost update)");
        QCOMPARE(update(change, {"summary"}).first.error_code(), grpc::StatusCode::ABORTED);
        QVERIFY(occurrence("2026-11-16T07:00:00", "2026-11-17T07:00:00", "Dentist (moved)"));
    }

    void updateEventErrors()
    {
        const auto standup = occurrence("2026-11-17T07:00:00", "2026-11-18T07:00:00", "Standup UTC");
        QVERIFY(standup);
        v1::Event change;
        change.set_event_id(standup->event_id());
        change.set_revision(standup->revision());
        QCOMPARE(update(change, {"organizer"}).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        change.set_event_id("999999");
        QCOMPARE(update(change, {"summary"}).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void updateOneOccurrence()
    {
        // Book club on Thu 12-17 (19:00 Phoenix = 12-18 02:00 UTC).
        const auto meeting = occurrence("2026-12-17T07:00:00", "2026-12-18T07:00:00", "Book club");
        QVERIFY(meeting);
        QVERIFY(meeting->recurring());

        v1::Event change;
        change.set_event_id(meeting->event_id());
        *change.mutable_recurrence_id() = meeting->recurrence_id();
        change.set_revision(meeting->revision());
        change.set_summary("Book club (at Sam's)");
        const auto [status, updated] = update(change, {"summary"});
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(updated.summary(), "Book club (at Sam's)");
        QCOMPARE(updated.event_id(), meeting->event_id()); // still the series
        QCOMPARE(iso(updated.recurrence_id()), QStringLiteral("2026-12-18T02:00:00Z"));
        QCOMPARE(iso(updated.start()), QStringLiteral("2026-12-18T02:00:00Z"));

        // Only that occurrence changed.
        QCOMPARE(summaries("2026-12-17T07:00:00", "2026-12-18T07:00:00"), QStringList{QStringLiteral("Book club (at Sam's)")});
        QVERIFY(occurrence("2026-11-19T07:00:00", "2026-11-20T07:00:00", "Book club"));
        QVERIFY(occurrence("2027-01-21T07:00:00", "2027-01-22T07:00:00", "Book club"));

        // Again, now that it has an exception: with the exception's revision.
        const auto again = occurrence("2026-12-17T07:00:00", "2026-12-18T07:00:00", "Book club (at Sam's)");
        QVERIFY(again);
        change.set_revision(again->revision());
        change.set_location("Sam's place");
        *change.mutable_start() = ts("2026-12-18T03:00:00");
        *change.mutable_end() = ts("2026-12-18T05:00:00");
        change.set_time_zone(Phoenix);
        const auto [status2, moved] = update(change, {"location", "start", "end"});
        QVERIFY2(status2.ok(), status2.error_message().c_str());
        QCOMPARE(moved.location(), "Sam's place");
        QCOMPARE(iso(moved.start()), QStringLiteral("2026-12-18T03:00:00Z"));
        QCOMPARE(iso(moved.recurrence_id()), QStringLiteral("2026-12-18T02:00:00Z")); // original start
        QCOMPARE(summaries("2026-12-17T07:00:00", "2026-12-18T07:00:00"), QStringList{QStringLiteral("Book club (at Sam's)")});
    }

    void updateOneOccurrenceErrors()
    {
        const auto meeting = occurrence("2027-01-21T07:00:00", "2027-01-22T07:00:00", "Book club");
        QVERIFY(meeting);
        v1::Event change;
        change.set_event_id(meeting->event_id());
        *change.mutable_recurrence_id() = meeting->recurrence_id();
        change.set_revision(meeting->revision());
        change.set_rrule("FREQ=DAILY");
        QCOMPARE(update(change, {"rrule"}).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        // Not on the schedule (a Saturday; the club meets on 3rd Thursdays).
        *change.mutable_recurrence_id() = ts("2027-01-24T02:00:00");
        QCOMPARE(update(change, {"summary"}).first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void deleteOneOccurrence()
    {
        // A plain occurrence: Curling on Tue 12-01.
        const auto plain = occurrence("2026-12-01T07:00:00", "2026-12-02T07:00:00", "Curling");
        QVERIFY(plain);
        QVERIFY2(remove(*plain, true).ok(), "delete 12-01");
        QVERIFY(!occurrence("2026-12-01T07:00:00", "2026-12-02T07:00:00", "Curling"));
        QVERIFY(occurrence("2026-12-08T07:00:00", "2026-12-09T07:00:00", "Curling"));

        // The moved one (an exception): it must not fall back to the original.
        const auto moved = occurrence("2026-11-17T07:00:00", "2026-11-18T07:00:00", "Curling (late draw)");
        QVERIFY(moved);
        QVERIFY2(remove(*moved, true).ok(), "delete 11-17");
        const auto day = summaries("2026-11-17T07:00:00", "2026-11-18T07:00:00");
        QVERIFY2(!day.contains(QStringLiteral("Curling (late draw)")) && !day.contains(QStringLiteral("Curling")), qPrintable(day.join(u',')));
    }

    void deleteStaleRevision()
    {
        const auto standup = occurrence("2026-11-17T07:00:00", "2026-11-18T07:00:00", "Standup UTC");
        QVERIFY(standup);
        QCOMPARE(remove(*standup, false, 100).error_code(), grpc::StatusCode::ABORTED);
        QVERIFY(occurrence("2026-11-17T07:00:00", "2026-11-18T07:00:00", "Standup UTC"));
    }

    void deleteWholeSeries()
    {
        const auto curling = occurrence("2026-12-08T07:00:00", "2026-12-09T07:00:00", "Curling");
        QVERIFY(curling);
        // The series as it is before the delete: what a late notification
        // (e.g. about the previous test's change) would carry.
        auto *fetch = new Akonadi::ItemFetchJob(Akonadi::Item(QString::fromStdString(curling->event_id()).toLongLong()));
        fetch->fetchScope().fetchFullPayload();
        fetch->fetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);
        QVERIFY(fetch->exec());
        QCOMPARE(fetch->items().size(), 1);
        const Akonadi::Item stale = fetch->items().first();

        QVERIFY(remove(*curling, false).ok());
        // The late notification arrives after the delete: it must not bring
        // the series back (read your own writes).
        m_bridge.store->cache().put(stale.parentCollection().id(), stale);
        for (const auto &o : listEvents("2026-11-01T07:00:00", "2027-02-01T07:00:00")) {
            QVERIFY2(!QString::fromStdString(o.summary()).startsWith(QStringLiteral("Curling")), o.summary().c_str());
        }
    }

    // --- To-dos ------------------------------------------------------------

    void listTodos()
    {
        // Due first (wipers 11-20, insurance 11-25); completed only on request, last.
        QCOMPARE(todoSummaries(false), (QStringList{QStringLiteral("Buy wiper blades"), QStringLiteral("Renew insurance")}));
        QCOMPARE(todoSummaries(true),
                 (QStringList{QStringLiteral("Buy wiper blades"), QStringLiteral("Renew insurance"), QStringLiteral("Oil change")}));
        const auto wipers = todo("Buy wiper blades");
        QVERIFY(wipers);
        QVERIFY(wipers->has_due_date());
        QCOMPARE(wipers->due_date().day(), 20);
        QCOMPARE(wipers->priority(), 1);
        const auto oil = todo("Oil change");
        QVERIFY(oil && oil->completed() && oil->has_completed_at());
    }

    void createAndUpdateTodo()
    {
        v1::CreateTodoRequest request;
        request.set_calendar_id(m_calendarId);
        request.mutable_todo()->set_summary("Rotate tires");
        request.mutable_todo()->mutable_due_date()->set_year(2026);
        request.mutable_todo()->mutable_due_date()->set_month(11);
        request.mutable_todo()->mutable_due_date()->set_day(19);
        request.mutable_todo()->set_priority(2);
        const auto [status, created] = call(m_bridge.todos.get(), &Todos::CreateTodo, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(todoSummaries(false).first(), QStringLiteral("Rotate tires"));

        v1::UpdateTodoRequest change;
        change.mutable_todo()->set_todo_id(created.todo_id());
        change.mutable_todo()->set_revision(created.revision());
        change.mutable_todo()->set_summary("Rotate and balance tires");
        change.mutable_update_mask()->add_paths("summary");
        const auto [status2, updated] = call(m_bridge.todos.get(), &Todos::UpdateTodo, change);
        QVERIFY2(status2.ok(), status2.error_message().c_str());
        QCOMPARE(updated.summary(), "Rotate and balance tires");
        QCOMPARE(updated.priority(), 2);
        QCOMPARE(call(m_bridge.todos.get(), &Todos::UpdateTodo, change).first.error_code(), grpc::StatusCode::ABORTED);

        request.mutable_todo()->set_summary("");
        QCOMPARE(call(m_bridge.todos.get(), &Todos::CreateTodo, request).first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void completeTodo()
    {
        const auto wipers = todo("Buy wiper blades");
        QVERIFY(wipers);
        v1::SetTodoCompletedRequest request;
        request.set_todo_id(wipers->todo_id());
        request.set_revision(wipers->revision());
        request.set_completed(true);
        const auto [status, done] = call(m_bridge.todos.get(), &Todos::SetTodoCompleted, request);
        QVERIFY2(status.ok(), status.error_message().c_str());
        QVERIFY(done.completed());
        QVERIFY(done.has_completed_at());
        QVERIFY(!todoSummaries(false).contains(QStringLiteral("Buy wiper blades")));
        QVERIFY(todoSummaries(true).contains(QStringLiteral("Buy wiper blades")));
    }

    void deleteTodo()
    {
        const auto insurance = todo("Renew insurance");
        QVERIFY(insurance);
        v1::DeleteTodoRequest request;
        request.set_todo_id(insurance->todo_id());
        request.set_revision(insurance->revision() + 1);
        QCOMPARE(call(m_bridge.todos.get(), &Todos::DeleteTodo, request).first.error_code(), grpc::StatusCode::ABORTED);
        request.set_revision(insurance->revision());
        QVERIFY(call(m_bridge.todos.get(), &Todos::DeleteTodo, request).first.ok());
        QVERIFY(!todo("Renew insurance"));
    }
};

QTEST_MAIN(WritesTest)

#include "writes_test.moc"
