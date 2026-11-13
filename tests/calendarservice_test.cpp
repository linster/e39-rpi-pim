// CalendarService over real gRPC, against an isolated Akonadi (run by
// akonaditest, see tests/CMakeLists.txt) with testdata/calendar.ics as an
// iCal resource created the way the bridge creates resources.

#include "calendarservice.h"
#include "grpcserver.h"
#include "resources.h"

#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/ItemModifyJob>
#include <Akonadi/ResourceSynchronizationJob>
#include <Akonadi/ServerManager>
#include <KCalendarCore/Event>

#include <grpcpp/grpcpp.h>

#include <QLoggingCategory>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <future>
#include <mutex>
#include <thread>

using namespace e39pim;

namespace {

constexpr int AkonadiTimeoutMs = 60000;

// Runs a blocking gRPC call on another thread while the Qt event loop (which
// the bridge answers on) keeps running here.
template<typename F>
auto inThread(F f) -> decltype(f())
{
    auto future = std::async(std::launch::async, std::move(f));
    while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return future.get();
}

google::protobuf::Timestamp ts(const char *iso)
{
    google::protobuf::Timestamp t;
    auto dt = QDateTime::fromString(QString::fromLatin1(iso), Qt::ISODate);
    dt.setTimeZone(QTimeZone::UTC);
    t.set_seconds(dt.toSecsSinceEpoch());
    return t;
}

QString iso(const google::protobuf::Timestamp &t)
{
    return QDateTime::fromSecsSinceEpoch(t.seconds(), QTimeZone::UTC).toString(Qt::ISODate);
}

} // namespace

class CalendarServiceTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    Akonadi::AgentInstance m_resource;
    std::unique_ptr<CalendarStore> m_store;
    std::unique_ptr<CalendarService> m_service;
    std::unique_ptr<GrpcServer> m_server;
    std::unique_ptr<v1::CalendarService::Stub> m_stub;

    // ListEvents for [start, end) in Phoenix.
    std::pair<grpc::Status, v1::ListEventsResponse> listEvents(const char *start, const char *end, const std::string &zone = "America/Phoenix")
    {
        v1::ListEventsRequest request;
        *request.mutable_start() = ts(start);
        *request.mutable_end() = ts(end);
        request.set_time_zone(zone);
        return inThread([&] {
            grpc::ClientContext context;
            v1::ListEventsResponse response;
            const auto status = m_stub->ListEvents(&context, request, &response);
            return std::pair{status, response};
        });
    }

    std::pair<grpc::Status, v1::Event> getEvent(const std::string &id, const char *recurrenceId = nullptr)
    {
        v1::GetEventRequest request;
        request.set_event_id(id);
        request.set_time_zone("America/Phoenix");
        if (recurrenceId) {
            *request.mutable_recurrence_id() = ts(recurrenceId);
        }
        return inThread([&] {
            grpc::ClientContext context;
            v1::Event response;
            const auto status = m_stub->GetEvent(&context, request, &response);
            return std::pair{status, response};
        });
    }

    std::string eventId(const char *summary)
    {
        const auto [status, response] = listEvents("2026-11-16T07:00:00", "2026-11-23T07:00:00");
        for (const auto &o : response.occurrences()) {
            if (o.summary() == summary) {
                return o.event_id();
            }
        }
        return {};
    }

private Q_SLOTS:
    void initTestCase()
    {
        QLoggingCategory::setFilterRules(QStringLiteral("e39pim.*=true"));
        QTRY_VERIFY_WITH_TIMEOUT(Akonadi::ServerManager::isRunning(), AkonadiTimeoutMs);

        QVERIFY(m_dir.isValid());
        const QString path = m_dir.filePath(QStringLiteral("calendar.ics"));
        QVERIFY(QFile::copy(QStringLiteral(E39PIM_TESTDATA "/calendar.ics"), path));
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);

        bool done = false;
        grpc::Status status;
        ensureIcalResource(QStringLiteral("Test calendar"), path, [&](grpc::Status s, const Akonadi::AgentInstance &instance) {
            status = s;
            m_resource = instance;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, AkonadiTimeoutMs);
        QVERIFY2(status.ok(), status.error_message().c_str());

        auto *sync = new Akonadi::ResourceSynchronizationJob(m_resource);
        QVERIFY2(sync->exec(), qPrintable(sync->errorString()));

        m_store = std::make_unique<CalendarStore>();
        m_service = std::make_unique<CalendarService>(*m_store);
        m_server = std::make_unique<GrpcServer>();
        m_server->addService(m_service.get());
        QVERIFY(m_server->start(QStringLiteral("127.0.0.1:0")));
        auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(m_server->port()), grpc::InsecureChannelCredentials());
        m_stub = v1::CalendarService::NewStub(channel);
    }

    void cleanupTestCase()
    {
        if (m_server) {
            QSignalSpy stopped(m_server.get(), &GrpcServer::stopped);
            m_server->shutdown();
            QVERIFY(stopped.wait(10000));
        }
    }

    void listCalendars()
    {
        const auto [status, response] = inThread([&] {
            grpc::ClientContext context;
            v1::ListCalendarsResponse response;
            const auto status = m_stub->ListCalendars(&context, {}, &response);
            return std::pair{status, response};
        });
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(response.calendars_size(), 1);
        const auto &calendar = response.calendars(0);
        QCOMPARE(calendar.account_id(), m_resource.identifier().toStdString());
        QCOMPARE(calendar.account_name(), "Test calendar");
        QVERIFY(calendar.has_events());
        QVERIFY(calendar.has_todos());
        QVERIFY(!calendar.read_only());
        QVERIFY((calendar.color_argb() & 0xFF000000) == 0xFF000000); // opaque
    }

    void listEventsWeek()
    {
        const auto [status, response] = listEvents("2026-11-16T07:00:00", "2026-11-23T07:00:00");
        QVERIFY2(status.ok(), status.error_message().c_str());
        QStringList summaries;
        for (const auto &o : response.occurrences()) {
            summaries << QString::fromStdString(o.summary());
        }
        // Same order as occurrences_test (times are checked there).
        const QStringList expected = {
            QStringLiteral("Conference"),
            QStringLiteral("Dentist"),
            QStringLiteral("Standup UTC"),
            QStringLiteral("Call Tokyo"),
            QStringLiteral("Curling (late draw)"),
            QStringLiteral("Lunch (floating)"),
            QStringLiteral("Night drive"),
            QStringLiteral("Holiday"),
            QStringLiteral("Book club"),
            QStringLiteral("Recycling day"),
            QStringLiteral("Ski trip"),
        };
        QCOMPARE(summaries, expected);

        const auto &holiday = response.occurrences(7);
        QVERIFY(holiday.all_day());
        QVERIFY(!holiday.has_start()); // only dates for all-day events
        QCOMPARE(holiday.start_date().day(), 19);
        QCOMPARE(holiday.end_date().day(), 20);

        const auto &dentist = response.occurrences(1);
        QCOMPARE(dentist.color_argb(), 0xFFFF0000u); // COLOR:red
        QCOMPARE(iso(dentist.start()), QStringLiteral("2026-11-16T16:00:00Z"));
    }

    void exceptionBelongsToSeries()
    {
        // The moved occurrence (its own item) is reported with the series'
        // event_id, like the series' other occurrences.
        const std::string late = eventId("Curling (late draw)");
        const auto [status, response] = listEvents("2026-12-01T07:00:00", "2026-12-02T07:00:00");
        QVERIFY(status.ok());
        QCOMPARE(response.occurrences_size(), 1);
        QCOMPARE(response.occurrences(0).summary(), "Curling");
        QCOMPARE(response.occurrences(0).event_id(), late);
    }

    void listEventsErrors()
    {
        QCOMPARE(listEvents("2026-11-23T07:00:00", "2026-11-16T07:00:00").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(listEvents("2026-01-01T00:00:00", "2027-06-01T00:00:00").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        QCOMPARE(listEvents("2026-11-16T07:00:00", "2026-11-23T07:00:00", "Mars/Olympus_Mons").first.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

        v1::ListEventsRequest request;
        *request.mutable_start() = ts("2026-11-16T07:00:00");
        *request.mutable_end() = ts("2026-11-23T07:00:00");
        request.add_calendar_ids("999999");
        const auto status = inThread([&] {
            grpc::ClientContext context;
            v1::ListEventsResponse response;
            return m_stub->ListEvents(&context, request, &response);
        });
        QCOMPARE(status.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void getEventDetails()
    {
        const auto [status, event] = getEvent(eventId("Dentist"));
        QVERIFY2(status.ok(), status.error_message().c_str());
        QCOMPARE(event.summary(), "Dentist");
        QCOMPARE(event.location(), "123 Main St");
        QCOMPARE(event.description(), "Cleaning");
        QCOMPARE(event.time_zone(), "America/Phoenix");
        QCOMPARE(event.status(), v1::EVENT_STATUS_CONFIRMED);
        QCOMPARE(event.organizer(), "Dr. Smile");
        QCOMPARE(event.attendee_count(), 1);
        QCOMPARE(event.url(), "https://dentist.example.com/");
        QCOMPARE(event.reminder_minutes_before_size(), 2);
        QCOMPARE(event.reminder_minutes_before(0), 30);
        QCOMPARE(event.reminder_minutes_before(1), 1440);
        QVERIFY(!event.has_recurrence_id());
        QVERIFY(event.rrule().empty());
    }

    void getEventOccurrences()
    {
        const std::string curling = eventId("Curling (late draw)");

        const auto [seriesStatus, series] = getEvent(curling);
        QVERIFY(seriesStatus.ok());
        QCOMPARE(series.summary(), "Curling");
        QCOMPARE(series.rrule(), "FREQ=WEEKLY;COUNT=10;BYDAY=TU");
        QVERIFY(!series.recurrence_text().empty());

        const auto [lateStatus, late] = getEvent(curling, "2026-11-18T02:00:00");
        QVERIFY(lateStatus.ok());
        QCOMPARE(late.summary(), "Curling (late draw)");
        QCOMPARE(iso(late.start()), QStringLiteral("2026-11-18T03:00:00Z"));
        QCOMPARE(iso(late.recurrence_id()), QStringLiteral("2026-11-18T02:00:00Z"));

        const auto [plainStatus, plain] = getEvent(curling, "2026-12-02T02:00:00");
        QVERIFY(plainStatus.ok());
        QCOMPARE(plain.summary(), "Curling");
        QCOMPARE(iso(plain.start()), QStringLiteral("2026-12-02T02:00:00Z"));

        // EXDATE, and a time that isn't on the schedule.
        QCOMPARE(getEvent(curling, "2026-11-25T02:00:00").first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(getEvent(curling, "2026-11-26T02:00:00").first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(getEvent("999999").first.error_code(), grpc::StatusCode::NOT_FOUND);
        QCOMPARE(getEvent("not-a-number").first.error_code(), grpc::StatusCode::NOT_FOUND);
    }

    void watchChanges()
    {
        // Let notifications from the initial sync (they arrive late) pass
        // first: during a sync, notices are merged and the range of a change
        // can't be checked.
        QSignalSpy activity(&m_store->cache(), &CalendarCache::eventsChanged);
        while (activity.wait(1000)) {
        }

        // Read the stream on a thread of its own.
        grpc::ClientContext context;
        std::mutex mutex;
        QList<v1::ChangeNotice> notices;
        std::thread reader([&] {
            auto stream = m_stub->WatchChanges(&context, {});
            v1::ChangeNotice notice;
            while (stream->Read(&notice)) {
                std::lock_guard lock(mutex);
                notices.append(notice);
            }
        });
        auto count = [&] {
            std::lock_guard lock(mutex);
            return notices.size();
        };
        QTRY_COMPARE_WITH_TIMEOUT(count(), 1, 5000);
        QVERIFY(notices.first().has_ready());

        // Move the dentist from 09:00 to 10:00 Phoenix through Akonadi, like
        // a sync would.
        const qint64 dentistId = std::stoll(eventId("Dentist"));
        auto *fetch = new Akonadi::ItemFetchJob(Akonadi::Item(dentistId));
        fetch->fetchScope().fetchFullPayload();
        QVERIFY(fetch->exec());
        QCOMPARE(fetch->items().size(), 1);
        Akonadi::Item item = fetch->items().first();
        auto event = item.payload<KCalendarCore::Incidence::Ptr>().staticCast<KCalendarCore::Event>();
        event->setDtStart(event->dtStart().addSecs(3600));
        event->setDtEnd(event->dtEnd().addSecs(3600));
        item.setPayload<KCalendarCore::Incidence::Ptr>(event);
        auto *modify = new Akonadi::ItemModifyJob(item);
        QVERIFY2(modify->exec(), qPrintable(modify->errorString()));

        // One notice for the calendar, spanning the old and new times.
        QTRY_VERIFY_WITH_TIMEOUT(count() >= 2, 5000);
        QTest::qWait(CalendarService::CoalesceMs * 2); // nothing else should follow
        context.TryCancel();
        reader.join();

        QList<v1::ChangeNotice> changes;
        for (const auto &n : std::as_const(notices)) {
            if (n.has_events_changed()) {
                changes << n;
            }
        }
        QCOMPARE(changes.size(), 1);
        const auto &changed = changes.first().events_changed();
        QCOMPARE(iso(changed.start()), QStringLiteral("2026-11-16T16:00:00Z"));
        QCOMPARE(iso(changed.end()), QStringLiteral("2026-11-16T18:00:00Z"));

        // And the cache has the new time.
        const auto [status, response] = listEvents("2026-11-16T07:00:00", "2026-11-17T07:00:00");
        QVERIFY(status.ok());
        bool found = false;
        for (const auto &o : response.occurrences()) {
            if (o.summary() == "Dentist") {
                QCOMPARE(iso(o.start()), QStringLiteral("2026-11-16T17:00:00Z"));
                QVERIFY(o.revision() > 0);
                found = true;
            }
        }
        QVERIFY(found);
    }
};

QTEST_MAIN(CalendarServiceTest)

#include "calendarservice_test.moc"
