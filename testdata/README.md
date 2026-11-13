# Test data

`calendar.ics`: one calendar used by the unit tests
(`tests/occurrences_test.cpp`), the Akonadi integration tests
(`tests/calendarservice_test.cpp`) and `scripts/run-dev.sh --test-calendar`.
The tests depend on its exact contents; change both together.

Mostly the week of Monday 2026-11-16 to Sunday 2026-11-22, in
America/Phoenix (UTC-7). The zones are ones whose rules haven't changed in
decades (Phoenix: no DST since 1968; Asia/Tokyo: UTC+9, no DST), so tzdata
updates don't break the tests. (America/Edmonton was used first, until
tzdata 2026f moved Alberta to permanent UTC-6.)

| Event | Covers |
| --- | --- |
| Conference | Fri 11-13 09:00 – Mon 11-16 12:00 Phoenix: starts before the week, ends in it |
| Dentist | Mon 11-16 09:00–10:00 Phoenix; colour, location, description, status, URL, organizer, 1 attendee, reminders 30 min and 1 day before |
| Standup UTC | Tue 11-17 15:00–15:15 UTC (a UTC time) |
| Call Tokyo | Wed 11-18 02:00–03:00 Asia/Tokyo = Tue 11-17 10:00 Phoenix (another zone); tentative |
| Curling | weekly on Tuesdays 19:00–21:00 Phoenix from 11-03, 10 times; 11-17 moved to 20:00–22:00 ("Curling (late draw)", an exception); 11-24 cancelled (EXDATE) |
| Lunch (floating) | Wed 11-18 12:00–13:00, no time zone (floating) |
| Night drive | Wed 11-18 22:00 – Thu 11-19 02:00 Phoenix (across midnight) |
| Holiday | Thu 11-19, all day |
| Book club | monthly, 3rd Thursday 19:00–21:00 Phoenix, from 2026-10-15 (11-19, 12-17, ...) |
| Recycling day | weekly on Fridays, all day, from 11-06 |
| Ski trip | Fri 11-20 – Sun 11-22, all day (3 days) |

To-dos: "Buy wiper blades" (due 11-20, all day, priority 1), "Oil change"
(completed), "Renew insurance" (due 11-25 17:00 UTC).

Time zones are given by IANA name without VTIMEZONE blocks; KCalendarCore
resolves them with the system's time zone database (`tzdata`).
