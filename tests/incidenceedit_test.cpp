// Applying API fields to KCalendarCore incidences (src/incidenceedit.cpp),
// without Akonadi.

#include "akonadiutil.h"
#include "incidenceedit.h"
#include "occurrences.h"

#include <KCalendarCore/Recurrence>
#include <google/protobuf/field_mask.pb.h>

#include <QTest>

using namespace e39pim;

namespace {

const QTimeZone Phoenix("America/Phoenix");
const QTimeZone Tokyo("Asia/Tokyo");

google::protobuf::Timestamp ts(const char *iso)
{
    google::protobuf::Timestamp t;
    auto dt = QDateTime::fromString(QString::fromLatin1(iso), Qt::ISODate);
    dt.setTimeZone(QTimeZone::UTC);
    setTimestamp(&t, dt);
    return t;
}

v1::Date date(int y, int m, int d)
{
    v1::Date out;
    out.set_year(y);
    out.set_month(m);
    out.set_day(d);
    return out;
}

v1::Event timedEvent()
{
    v1::Event in;
    in.set_summary("Oil change");
    in.set_location("Garage");
    *in.mutable_start() = ts("2026-11-20T16:00:00");
    *in.mutable_end() = ts("2026-11-20T17:30:00");
    in.set_time_zone("America/Phoenix");
    return in;
}

google::protobuf::FieldMask mask(std::initializer_list<const char *> paths)
{
    google::protobuf::FieldMask m;
    for (const char *p : paths) {
        m.add_paths(p);
    }
    return m;
}

} // namespace

class IncidenceEditTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void newTimedEvent()
    {
        grpc::Status error;
        const auto event = newEvent(timedEvent(), Tokyo, &error);
        QVERIFY2(event, error.error_message().c_str());
        const auto &e = *event;
        QVERIFY(!e->uid().isEmpty());
        QCOMPARE(e->summary(), QStringLiteral("Oil change"));
        QCOMPARE(e->location(), QStringLiteral("Garage"));
        QVERIFY(!e->allDay());
        // Stored in the event's zone: 09:00 Phoenix, not the default (Tokyo).
        QCOMPARE(e->dtStart().timeZone().id(), QByteArray("America/Phoenix"));
        QCOMPARE(e->dtStart().time(), QTime(9, 0));
        QCOMPARE(e->dtEnd().toUTC(), QDateTime(QDate(2026, 11, 20), QTime(17, 30), QTimeZone::UTC));
        QVERIFY(!e->recurs());
    }

    void defaultZone()
    {
        v1::Event in = timedEvent();
        in.clear_time_zone();
        grpc::Status error;
        const auto event = newEvent(in, Tokyo, &error);
        QVERIFY(event);
        QCOMPARE((*event)->dtStart().timeZone().id(), QByteArray("Asia/Tokyo"));
    }

    void newAllDayEvent()
    {
        v1::Event in;
        in.set_summary("Ski trip");
        in.set_all_day(true);
        *in.mutable_start_date() = date(2026, 11, 20);
        *in.mutable_end_date() = date(2026, 11, 23); // exclusive
        grpc::Status error;
        const auto event = newEvent(in, Phoenix, &error);
        QVERIFY2(event, error.error_message().c_str());
        QVERIFY((*event)->allDay());
        QCOMPARE((*event)->dtStart().date(), QDate(2026, 11, 20));
        QCOMPARE((*event)->dtEnd().date(), QDate(2026, 11, 22)); // KCalendarCore: inclusive

        // Round trip through the read side: the same dates come back.
        const auto o = singleOccurrence(*event, IncidenceRef{1, 0, *event}, 1, Phoenix);
        QCOMPARE(o.startDate, QDate(2026, 11, 20));
        QCOMPARE(o.endDate, QDate(2026, 11, 23));
    }

    void invalidEvents_data()
    {
        QTest::addColumn<int>("which");
        QTest::newRow("no summary") << 0;
        QTest::newRow("end before start") << 1;
        QTest::newRow("no end") << 2;
        QTest::newRow("unknown zone") << 3;
        QTest::newRow("all-day without dates") << 4;
        QTest::newRow("all-day end not after start") << 5;
        QTest::newRow("bad rrule") << 6;
    }

    void invalidEvents()
    {
        QFETCH(int, which);
        v1::Event in = timedEvent();
        switch (which) {
        case 0:
            in.set_summary("  ");
            break;
        case 1:
            *in.mutable_end() = ts("2026-11-20T15:00:00");
            break;
        case 2:
            in.clear_end();
            break;
        case 3:
            in.set_time_zone("Mars/Olympus_Mons");
            break;
        case 4:
            in.set_all_day(true);
            break;
        case 5:
            in.set_all_day(true);
            *in.mutable_start_date() = date(2026, 11, 20);
            *in.mutable_end_date() = date(2026, 11, 20);
            break;
        case 6:
            in.set_rrule("FREQ=SOMETIMES");
            break;
        }
        grpc::Status error;
        QVERIFY(!newEvent(in, Phoenix, &error));
        QCOMPARE(error.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void rrule()
    {
        v1::Event in = timedEvent();
        in.set_rrule("FREQ=WEEKLY;BYDAY=FR;COUNT=3");
        grpc::Status error;
        const auto event = newEvent(in, Phoenix, &error);
        QVERIFY2(event, error.error_message().c_str());
        QVERIFY((*event)->recurs());
        const auto times = (*event)->recurrence()->timesInInterval(QDateTime(QDate(2026, 11, 1), QTime(0, 0), QTimeZone::UTC),
                                                                   QDateTime(QDate(2027, 1, 1), QTime(0, 0), QTimeZone::UTC));
        QCOMPARE(times.size(), 3);
        QCOMPARE(times.first().toUTC(), QDateTime(QDate(2026, 11, 20), QTime(16, 0), QTimeZone::UTC));

        // Clearing it.
        in.clear_rrule();
        QVERIFY(applyEvent(in, EventFields::all(), *event, Phoenix).ok());
        QVERIFY(!(*event)->recurs());
    }

    void fieldMask()
    {
        grpc::Status error;
        auto fields = eventFields(mask({"summary", "start_date"}), &error);
        QVERIFY(fields);
        QVERIFY(fields->summary);
        QVERIFY(fields->times); // any time field: all of them
        QVERIFY(!fields->location);
        QVERIFY(!fields->rrule);

        QVERIFY(!eventFields(mask({"summary", "revision"}), &error));
        QCOMPARE(error.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

        fields = eventFields(mask({}), &error);
        QVERIFY(fields && fields->summary && fields->times && fields->rrule && fields->status);
    }

    void partialUpdate()
    {
        grpc::Status error;
        auto event = *newEvent(timedEvent(), Phoenix, &error);
        v1::Event in;
        in.set_summary("Tire swap");
        in.set_location("ignored");
        EventFields fields;
        fields.summary = true;
        QVERIFY(applyEvent(in, fields, event, Phoenix).ok());
        QCOMPARE(event->summary(), QStringLiteral("Tire swap"));
        QCOMPARE(event->location(), QStringLiteral("Garage"));
        QCOMPARE(event->dtStart().time(), QTime(9, 0));
    }

    void todoFieldsAndDue()
    {
        v1::Todo in;
        in.set_summary("Buy wiper blades");
        *in.mutable_due_date() = date(2026, 11, 20);
        in.set_priority(1);
        grpc::Status error;
        auto todo = newTodo(in, Phoenix, &error);
        QVERIFY2(todo, error.error_message().c_str());
        QVERIFY((*todo)->hasDueDate());
        QVERIFY((*todo)->allDay());
        QCOMPARE((*todo)->dtDue().date(), QDate(2026, 11, 20));
        QCOMPARE((*todo)->priority(), 1);

        // A timed due date, then none.
        v1::Todo change;
        *change.mutable_due() = ts("2026-11-25T17:00:00");
        TodoFields due;
        due.due = true;
        QVERIFY(applyTodo(change, due, *todo, Phoenix).ok());
        QVERIFY(!(*todo)->allDay());
        QCOMPARE((*todo)->dtDue().toUTC(), QDateTime(QDate(2026, 11, 25), QTime(17, 0), QTimeZone::UTC));
        change.clear_due();
        QVERIFY(applyTodo(change, due, *todo, Phoenix).ok());
        QVERIFY(!(*todo)->hasDueDate());

        QVERIFY(!todoFields(mask({"due", "colour"}), &error));
        QCOMPARE(error.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    }

    void todoValidation()
    {
        grpc::Status error;
        v1::Todo in;
        in.set_summary("x");
        in.set_priority(10);
        QVERIFY(!newTodo(in, Phoenix, &error));
        in.set_priority(0);
        in.set_percent_complete(101);
        QVERIFY(!newTodo(in, Phoenix, &error));
        in.set_percent_complete(0);
        *in.mutable_due() = ts("2026-11-25T17:00:00");
        *in.mutable_due_date() = date(2026, 11, 25);
        QVERIFY(!newTodo(in, Phoenix, &error));
        QCOMPARE(error.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        in.clear_due_date();
        in.set_summary("");
        QVERIFY(!newTodo(in, Phoenix, &error));
    }

    void completeTodo()
    {
        v1::Todo in;
        in.set_summary("Oil change");
        grpc::Status error;
        auto todo = *newTodo(in, Phoenix, &error);
        TodoFields completed;
        completed.completed = true;

        in.set_completed(true);
        QVERIFY(applyTodo(in, completed, todo, Phoenix).ok());
        QVERIFY(todo->isCompleted());
        QCOMPARE(todo->percentComplete(), 100);
        QVERIFY(todo->completed().isValid());

        in.set_completed(false);
        QVERIFY(applyTodo(in, completed, todo, Phoenix).ok());
        QVERIFY(!todo->isCompleted());
    }

    void completeRepeatingTodo()
    {
        // Completing a repeating to-do moves it to the next occurrence.
        // Pick a due date in the future so completing it today always
        // advances by one week regardless of the current date.
        const QDate due = QDate::currentDate().addDays(7);
        v1::Todo in;
        in.set_summary("Check tire pressure");
        *in.mutable_due_date() = date(due.year(), due.month(), due.day());
        grpc::Status error;
        auto todo = *newTodo(in, Phoenix, &error);
        todo->setDtStart(QDateTime(due, QTime(0, 0), QTimeZone::LocalTime));
        todo->recurrence()->setWeekly(1);

        in.set_completed(true);
        TodoFields completed;
        completed.completed = true;
        QVERIFY(applyTodo(in, completed, todo, Phoenix).ok());
        QVERIFY(!todo->isCompleted());
        QCOMPARE(todo->dtDue().date(), due.addDays(7));
    }

    void exclude()
    {
        v1::Event in = timedEvent();
        in.set_rrule("FREQ=WEEKLY;COUNT=3");
        grpc::Status error;
        auto event = *newEvent(in, Phoenix, &error);
        const QDateTime second = seriesTimeFor(event, QDateTime(QDate(2026, 11, 27), QTime(16, 0), QTimeZone::UTC), Phoenix);
        QVERIFY(second.isValid());
        excludeOccurrence(event, second);
        QVERIFY(!seriesTimeFor(event, QDateTime(QDate(2026, 11, 27), QTime(16, 0), QTimeZone::UTC), Phoenix).isValid());
        QVERIFY(seriesTimeFor(event, QDateTime(QDate(2026, 12, 4), QTime(16, 0), QTimeZone::UTC), Phoenix).isValid());
    }
};

QTEST_GUILESS_MAIN(IncidenceEditTest)

#include "incidenceedit_test.moc"
