// The VTIMEZONEs KCalendarCore writes (what CalDAV servers get), for zones
// with and without transitions Qt knows of. Without our KCalendarCore patch
// (container/patches), zones without transitions since 1970 get an empty
// VTIMEZONE.

#include <KCalendarCore/Event>
#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/MemoryCalendar>

#include <QTest>
#include <QTimeZone>

class VTimeZoneTest : public QObject
{
    Q_OBJECT

private:
    // The VTIMEZONE written for an event in `zone`.
    static QString vtimezone(const char *zone)
    {
        const QTimeZone tz(zone);
        auto calendar = KCalendarCore::MemoryCalendar::Ptr::create(tz);
        auto event = KCalendarCore::Event::Ptr::create();
        event->setSummary(QStringLiteral("Test"));
        event->setDtStart(QDateTime(QDate(2026, 11, 20), QTime(10, 0), tz));
        event->setDtEnd(QDateTime(QDate(2026, 11, 20), QTime(11, 0), tz));
        calendar->addEvent(event);
        const QString ics = KCalendarCore::ICalFormat().toString(calendar);
        const qsizetype start = ics.indexOf(QLatin1StringView("BEGIN:VTIMEZONE"));
        const qsizetype end = ics.indexOf(QLatin1StringView("END:VTIMEZONE"));
        return start >= 0 && end > start ? ics.mid(start, end - start) : QString();
    }

private Q_SLOTS:
    void withoutTransitions_data()
    {
        QTest::addColumn<QByteArray>("zone");
        QTest::addColumn<QString>("offset");
        QTest::newRow("Regina") << QByteArray("America/Regina") << QStringLiteral("-0600");
        QTest::newRow("Phoenix") << QByteArray("America/Phoenix") << QStringLiteral("-0700");
        QTest::newRow("Tokyo") << QByteArray("Asia/Tokyo") << QStringLiteral("+0900");
    }

    void withoutTransitions()
    {
        QFETCH(QByteArray, zone);
        QFETCH(QString, offset);
        const QString tz = vtimezone(zone.constData());
        QVERIFY2(tz.contains(QLatin1StringView("TZID:") + QLatin1StringView(zone)), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("BEGIN:STANDARD")), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("TZOFFSETFROM:") + offset), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("TZOFFSETTO:") + offset), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("DTSTART:19700101T000000")), qPrintable(tz));
        QVERIFY2(!tz.contains(QLatin1StringView("BEGIN:DAYLIGHT")), qPrintable(tz));
    }

    // Unchanged for zones with transitions.
    void withTransitions()
    {
        const QString tz = vtimezone("Europe/Berlin");
        QVERIFY2(tz.contains(QLatin1StringView("BEGIN:STANDARD")), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("BEGIN:DAYLIGHT")), qPrintable(tz));
        QVERIFY2(tz.contains(QLatin1StringView("TZOFFSETTO:+0200")), qPrintable(tz));
        QVERIFY2(!tz.contains(QLatin1StringView("DTSTART:19700101T000000")), qPrintable(tz));
    }
};

QTEST_GUILESS_MAIN(VTimeZoneTest)

#include "vtimezone_test.moc"
