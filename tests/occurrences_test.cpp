// expandEvents() on testdata/calendar.ics (see testdata/README.md), without
// Akonadi.

#include "occurrences.h"

#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/MemoryCalendar>

#include <QTest>

using namespace e39pim;

namespace {

const QTimeZone Phoenix("America/Phoenix");
const QTimeZone Tokyo("Asia/Tokyo");

QDateTime utc(const char *iso)
{
    auto dt = QDateTime::fromString(QString::fromLatin1(iso), Qt::ISODate);
    dt.setTimeZone(QTimeZone::UTC);
    return dt;
}

QDate date(const char *iso)
{
    return QDate::fromString(QString::fromLatin1(iso), Qt::ISODate);
}

// One line per occurrence, easy to compare and to read in failures:
// "summary|start|end|recurring|recurrence id". Timed: UTC; all-day: dates.
QString describe(const Occurrence &o)
{
    const auto fmt = [](const QDateTime &dt) {
        return dt.isValid() ? dt.toUTC().toString(Qt::ISODate) : QStringLiteral("-");
    };
    QString when;
    if (o.allDay) {
        when = o.startDate.toString(Qt::ISODate) + u'|' + o.endDate.toString(Qt::ISODate);
    } else {
        when = fmt(o.start) + u'|' + fmt(o.end);
    }
    return o.event->summary() + u'|' + when + u'|' + (o.recurring ? u'R' : u'-') + u'|' + fmt(o.recurrenceId);
}

} // namespace

class OccurrencesTest : public QObject
{
    Q_OBJECT

private:
    QList<IncidenceRef> m_incidences;
    QHash<QString, qint64> m_itemIds; // summary -> fake item ID

    QStringList expand(const QDateTime &start, const QDateTime &end, const QTimeZone &zone)
    {
        QStringList result;
        const auto occurrences = expandEvents(m_incidences, start, end, zone);
        for (const auto &o : occurrences) {
            result << describe(o);
        }
        return result;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(Phoenix.isValid());
        QVERIFY(Tokyo.isValid());
        auto calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::UTC);
        KCalendarCore::ICalFormat format;
        QVERIFY(format.load(calendar, QStringLiteral(E39PIM_TESTDATA "/calendar.ics")));
        qint64 id = 100;
        const auto incidences = calendar->incidences();
        for (const auto &incidence : incidences) {
            m_incidences.append({id, 1, incidence});
            m_itemIds.insert(incidence->summary(), id);
            ++id;
        }
        QCOMPARE(m_incidences.size(), 15); // 12 events (incl. 1 exception), 3 to-dos
    }

    void weekInPhoenix()
    {
        // Mon 2026-11-16 00:00 to Mon 2026-11-23 00:00 Phoenix (UTC-7).
        const QStringList expected = {
            QStringLiteral("Conference|2026-11-13T16:00:00Z|2026-11-16T19:00:00Z|-|-"),
            QStringLiteral("Dentist|2026-11-16T16:00:00Z|2026-11-16T17:00:00Z|-|-"),
            QStringLiteral("Standup UTC|2026-11-17T15:00:00Z|2026-11-17T15:15:00Z|-|-"),
            QStringLiteral("Call Tokyo|2026-11-17T17:00:00Z|2026-11-17T18:00:00Z|-|-"),
            // The exception: moved from 19:00 to 20:00.
            QStringLiteral("Curling (late draw)|2026-11-18T03:00:00Z|2026-11-18T05:00:00Z|R|2026-11-18T02:00:00Z"),
            // Floating 12:00, in Phoenix.
            QStringLiteral("Lunch (floating)|2026-11-18T19:00:00Z|2026-11-18T20:00:00Z|-|-"),
            QStringLiteral("Night drive|2026-11-19T05:00:00Z|2026-11-19T09:00:00Z|-|-"),
            QStringLiteral("Holiday|2026-11-19|2026-11-20|-|-"),
            QStringLiteral("Book club|2026-11-20T02:00:00Z|2026-11-20T04:00:00Z|R|2026-11-20T02:00:00Z"),
            QStringLiteral("Recycling day|2026-11-20|2026-11-21|R|2026-11-20T00:00:00Z"),
            QStringLiteral("Ski trip|2026-11-20|2026-11-23|-|-"),
        };
        QCOMPARE(expand(utc("2026-11-16T07:00:00"), utc("2026-11-23T07:00:00"), Phoenix), expected);
    }

    void nextWeekSkipsExdateAndEndsAtBoundary()
    {
        // Mon 11-23 to Mon 11-30: Curling 11-24 is cancelled (EXDATE); the
        // ski trip ends exactly when the range starts.
        const QStringList expected = {
            QStringLiteral("Recycling day|2026-11-27|2026-11-28|R|2026-11-27T00:00:00Z"),
        };
        QCOMPARE(expand(utc("2026-11-23T07:00:00"), utc("2026-11-30T07:00:00"), Phoenix), expected);
    }

    void seriesContinuesAfterExdate()
    {
        // Tue 12-01: Curling as usual; Thu 12-17: Book club.
        const auto curling = expand(utc("2026-12-01T07:00:00"), utc("2026-12-02T07:00:00"), Phoenix);
        QCOMPARE(curling, QStringList{QStringLiteral("Curling|2026-12-02T02:00:00Z|2026-12-02T04:00:00Z|R|2026-12-02T02:00:00Z")});
        const auto bookClub = expand(utc("2026-12-17T07:00:00"), utc("2026-12-18T07:00:00"), Phoenix);
        QCOMPARE(bookClub, QStringList{QStringLiteral("Book club|2026-12-18T02:00:00Z|2026-12-18T04:00:00Z|R|2026-12-18T02:00:00Z")});
    }

    void repeatingOccurrenceStartingBeforeRange()
    {
        // 11-17 20:30 to 21:00 Phoenix: inside the moved Curling occurrence
        // (it started at 20:00, before the range), and nothing else.
        const auto result = expand(utc("2026-11-18T03:30:00"), utc("2026-11-18T04:00:00"), Phoenix);
        QCOMPARE(result, QStringList{QStringLiteral("Curling (late draw)|2026-11-18T03:00:00Z|2026-11-18T05:00:00Z|R|2026-11-18T02:00:00Z")});
    }

    void dayInTokyo()
    {
        // Wed 11-18 in Tokyo (UTC+9). Standup starts exactly at the range
        // start (in); floating lunch at 12:00 Tokyo; Holiday (Thu) starts
        // exactly at the range end (out).
        const QStringList expected = {
            QStringLiteral("Standup UTC|2026-11-17T15:00:00Z|2026-11-17T15:15:00Z|-|-"),
            QStringLiteral("Call Tokyo|2026-11-17T17:00:00Z|2026-11-17T18:00:00Z|-|-"),
            QStringLiteral("Lunch (floating)|2026-11-18T03:00:00Z|2026-11-18T04:00:00Z|-|-"),
            QStringLiteral("Curling (late draw)|2026-11-18T03:00:00Z|2026-11-18T05:00:00Z|R|2026-11-18T02:00:00Z"),
        };
        QCOMPARE(expand(utc("2026-11-17T15:00:00"), utc("2026-11-18T15:00:00"), Tokyo), expected);
    }

    void exceptionPointsAtSeries()
    {
        const auto occurrences = expandEvents(m_incidences, utc("2026-11-17T07:00:00"), utc("2026-11-18T07:00:00"), Phoenix);
        const auto it = std::find_if(occurrences.begin(), occurrences.end(), [](const Occurrence &o) {
            return o.event->summary() == QLatin1StringView("Curling (late draw)");
        });
        QVERIFY(it != occurrences.end());
        QCOMPARE(it->itemId, m_itemIds.value(QStringLiteral("Curling (late draw)")));
        QCOMPARE(it->seriesItemId, m_itemIds.value(QStringLiteral("Curling")));
    }
};

QTEST_GUILESS_MAIN(OccurrencesTest)

#include "occurrences_test.moc"
