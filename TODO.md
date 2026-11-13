# TODO

Plan for the Akonadi → gRPC bridge; design in [`README.md`](README.md).
Phases are in order; each ends with something that runs.

Repos:

- **this repo** (`~/e39-rpi-pim`): API, bridge, container.
- **HMI** (`~/BMW/e39-rpi`): Kotlin client, repos behind the calendar
  screens, browser for OAuth.
- **Yocto** (`~/e39-rpi-yocto`): `meta-e39rpi-pim`. **Read-only for now**:
  another agent is working in it. Don't change it until Stefan says so;
  collect the needed changes in phase 5 instead.

## Phase 0: decisions and API (done 2026-11-12)

- [x] Base image: `alpine:3.24` (KDE Gear 26.04.2, Frameworks 6.26, Qt
      6.11.1, gRPC 1.78.1), all packages on x86_64 and aarch64. Debian
      trixie (Gear 24.12.3, gRPC 1.51) is the fallback. README
      "Packaging".
- [x] Google login: libkgapi uses `QDesktopServices::openUrl` + a loopback
      redirect on `127.0.0.1:<random port>`, no web view. **But** the
      resource has no D-Bus call to start a login, so the bridge runs
      `KGAPI2::AuthJob` itself and writes the tokens where the resource
      reads them. README "Accounts and OAuth".
- [x] CalDAV: URL/user/interval over D-Bus `/Settings`; the password isn't
      on D-Bus, the bridge writes it with QtKeychain. README "Accounts and
      OAuth".
- [x] SQLite: Akonadi 26.04's default; set with `akonadiserverrc`
      `[%General] Driver=QSQLITE`; WAL + `synchronous=NORMAL`.
- [x] `akonaditest` is in Alpine's `akonadi` package.
- [x] `proto/e39pim_api/v1/`: `common`, `status`, `calendar`, `todo`,
      `account`, `auth`. Generated Java/Kotlin checked with the HMI's
      protoc 28.2, grpc-java 1.85.1 and grpc-kotlin 1.5.0 plugins.
- [x] `scripts/check-proto.sh` (protoc, warnings as errors). `buf lint`
      skipped: buf isn't installed and protoc catches what matters here.

## Phase 1: dev container + bridge skeleton (done 2026-11-12)

- [x] `container/Containerfile` on `alpine:3.24`, multi-stage. Runtime
      image 1.48 GB.
- [x] Agents: kept `davgroupwareresource`, `googleresource`,
      `icalresource`, `migrationagent`; the other 18 deleted. Also deleted
      `/usr/share/akonadi/firstrun/` (default calendar/address book/birthdays
      that Akonadi creates on first start).
- [x] `container/akonadiserverrc` (`Driver=QSQLITE`), installed in
      `/etc/xdg/akonadi/`; Akonadi copies it on first start.
- [x] `QT_QPA_PLATFORM=offscreen`; the bridge is a `QGuiApplication`.
- [x] `container/entrypoint.sh` under `tini`: private D-Bus (socket path),
      bridge (which starts Akonadi and restarts it if it stops); on SIGTERM
      bridge, then `akonadictl stop`, then D-Bus. Clean stop in ~6 s, exit 0,
      no SQLite WAL left behind. The password store gets added here in
      phase 5.
- [x] Persistent volume `/data`: `XDG_CONFIG_HOME=/data/config`,
      `XDG_DATA_HOME=/data/share`, `XDG_CACHE_HOME=/data/cache`. Runtime dir
      in `/tmp`.
- [x] `src/`: CMake, C++20, Qt 6 + ECM + KPim6Akonadi + KF6CoreAddons +
      gRPC/protobuf (C++ generated from `proto/` at build time). The other
      libraries (KCalendarCore, libkgapi, QtKeychain) get added in the
      phases that use them.
- [x] `src/qtcall.h`: gRPC callback API → Qt thread (`onQt()` for unary
      calls, `startStream()`/`StreamWriter` for streams); shutdown on a
      separate thread so calls can still finish on the Qt thread.
- [x] `127.0.0.1:50052` by default; `--listen` / `E39PIM_GRPC_BIND`.
- [x] `StatusService.GetStatus` / `WatchStatus`. Tested: stopping Akonadi
      streams NOT_RUNNING, then STARTING, RUNNING after the bridge restarts it.
- [x] gRPC server reflection (grpcurl without `.proto` files).
- [x] `scripts/build-container.sh`, `scripts/run-dev.sh`.
- [x] Logging to stderr: `I e39pim.status: ...`.
- [x] Measured idle memory (laptop, no accounts): ~118 MB PSS (README
      "Resource estimates").

Done: `GetStatus` shows `AKONADI_STATE_RUNNING`, KDE Gear 26.04.2,
`QSQLITE`.

## Phase 2: read calendars and events (done 2026-11-12)

- [x] `testdata/calendar.ics` (+ README): timed, UTC, another zone,
      floating, across midnight, all-day single/multi-day, weekly with an
      exception and an EXDATE, monthly (3rd Thursday), weekly all-day, an
      event starting before the test week, colour/reminders/organizer, 3
      to-dos. Zones with stable rules (Phoenix, Tokyo); Edmonton broke when
      tzdata 2026f moved Alberta to permanent UTC-6.
- [x] `scripts/run-dev.sh --test-calendar`: fresh copy into the data
      directory, bridge `--test-calendar` creates (or reuses) an
      `akonadi_ical_resource` for it.
- [x] `src/resources.cpp`: create/configure resources over D-Bus
      `/Settings` (reused for accounts in phase 5); waits for the agent's
      D-Bus service and for `AgentManager` to know all instances (else
      duplicates).
- [x] `ListCalendars`: name, account, colour, read-only, has events/to-dos.
- [x] `ListEvents`: own expansion (`src/occurrences.cpp`), not
      `OccurrenceIterator` (misses repeats that start before the range);
      validates range (< 366 days), zone and calendar IDs.
- [x] Cache per collection (`src/calendarcache.cpp`), kept up to date by an
      `Akonadi::Monitor`; reloads if changed while loading; cleared when
      Akonadi stops.
- [x] `GetEvent`: details, RRULE, recurrence text (KCalUtils), reminders;
      with `recurrence_id`: the exception or the series at that time;
      NOT_FOUND for EXDATEs and times off the schedule. Added
      `GetEventRequest.time_zone` (floating times).
- [x] `WatchChanges`: `ready` first; calendars/events/to-dos changed,
      coalesced 300 ms, only while someone watches; event ranges cover old
      and new times, unset when unknown.
- [x] Tests: `occurrences_test` (expansion, no Akonadi) and
      `akonadi-sqlite-calendarservice_test` (gRPC against an isolated
      Akonadi via `akonaditest`); `scripts/test.sh`. Stable over repeated
      runs.
- [x] Container: `tzdata`, `LANG=en_US.UTF-8`; `run-dev.sh --tz local`.

Notes for later:

- The iCal resource re-reads its whole file on any change, so file edits
  give "unknown range" notices; CalDAV is per item (check in phase 5).
- `thisAndFuture` exceptions (RANGE=THISANDFUTURE) are treated like single
  exceptions; KDE apps rarely write them. Revisit if a server does.
- The production systemd unit needs `--tz local` too (phase 6), so
  `recurrence_text` and "the bridge's zone" are the Pi's.

## Phase 3: HMI reads real data (`~/BMW/e39-rpi`)

Branch `pim-calendar` (from `map-tile-source`, which has the gRPC client
setup), in a worktree at `~/BMW/e39-rpi-pim-calendar`. Not pushed.

- [x] `makePimProtos.sh` (copy of `makeMapsProtos.sh`); generated code in
      `composeApp/src/desktopMain/java/ca/stefanm/e39pim/v1/`.
- [x] Settings: `E39Config.PimConfig.Backend` (`localhost:50052`),
      `PimBackendSettingsRepository`; editable on Calendar → Setup
      (`CalendarSetupRootScreen`, was empty), which also shows the bridge's
      status, Akonadi's state and the calendars.
- [x] Client layers in `gui.pim.calendar.repo.backend`, like
      `gui.map.repo`: `PimBackendChannel`, `CalendarGrpcClient`,
      `CalendarMapper`, `RemoteCalendarRepository` (re-queries on
      WatchChanges notices in range, one shared stream; retries every 10 s).
- [x] `WeekViewRepo` (fake events gone), `MonthViewRepo` (events by day;
      month grid draws colour chips). `AgendaCalendarEventData.eventRef`
      carries the bridge's IDs/revision for phase 4.
- [x] Screens `remember` the repo flows (they were re-created on every
      recomposition, which with gRPC would mean a query per frame).
- [x] Debug window "Calendar (PIM Bridge) Debug" (launchpad and the
      loading window's Debug menu): settings, connection check, calendars,
      live queries through each repo, GetEvent, raw change stream. Tested
      against `run-dev.sh --test-calendar` on a virtual X display: queries,
      GetEvent, notices and live re-query after a file edit all work.
- [ ] Error states on the agenda/month screens themselves (bridge not
      reachable, Akonadi not running, no accounts): only the Setup screen
      and the debug window show them so far.
- [ ] Look at the week/month screens with the test calendar (verified so
      far through the debug window, not the screens).
- [ ] Merge: rebase `pim-calendar` onto `master` once `map-tile-source` is
      merged.
- [ ] Bugs in the calendar screens found while testing, with causes and
      fix ideas: `composeApp/src/desktopMain/kotlin/ca/stefanm/ibus/gui/apps/pim/calendar/CALENDAR_BUGS.md`
      on `pim-calendar` (GitHub issues linster/e39-rpi #12–#19). Main ones: the
      agenda layout crashes on events spanning several days; the week
      view's arrows don't load the days they move to.

Notes:

- Gradle on this laptop: the default JDK (25.0.4.1) has a four-part version
  that Gradle 8.9 / Kotlin can't parse; use the project's JDK:
  `JAVA_HOME=~/.jdks/corretto-22.0.2 ./gradlew ...`.
- `EventSplitter.splitToMultipleEvents` builds the next day with
  `startTime.day + 1`, which breaks at the end of a month (not changed).

## Phase 4: write events and to-dos (done 2026-11-12)

Bridge:

- [x] `CreateEvent` into a chosen calendar; refuses read-only calendars and
      ones without events (FAILED_PRECONDITION).
- [x] `UpdateEvent`: whole event/series, or one occurrence (first change
      creates an exception with `Calendar::createException`, later ones
      change it). Field masks; time fields go together; rrule only for whole
      events.
- [x] `DeleteEvent`: whole series with its exceptions, or one occurrence
      (EXDATE on the series + its exception removed).
- [x] `TodoService`: list (sorted: open first, due, priority), create,
      update, complete (repeating to-dos advance), delete.
- [x] Revisions: bridge pre-check (ABORTED) plus Akonadi's own check on
      modify (`[LLCONFLICT]` → ABORTED); `ItemModifyJob`'s automatic
      conflict handling (a dialog) disabled. Delete is checked against the
      bridge's copy only (documented in calendar.proto).
- [x] `CalendarStore` shared by both services; writes update the cache at
      once (read-your-writes); the cache ignores notifications older than
      what it holds (late sync notifications overwrote fresh writes).
- [x] Tests: `incidenceedit_test` (no Akonadi), `writes_test` (gRPC against
      an isolated Akonadi). All four suites pass 6/6 runs.

HMI (`pim-calendar`, commit 72d5f2b):

- [x] Client + `RemoteCalendarRepository` writes, `RemoteTodoRepository`,
      `PimChangeStream` (one shared WatchChanges stream).
- [x] Event editor saves through the bridge (name; times if entered; one
      occurrence of a repeating event) and reports success/failure.
- [x] `TodoListScreen`: SmoothScroll list; tick to complete, "New To-do…"
      (keyboard), "Show completed". Calendar → Todo List opens it (the menu
      entry had an empty handler).
- [x] Debug window: create/update/delete events (scope, fields), to-dos,
      `calendars()`/`defaultEventCalendar()`.
- [x] Checked end to end on a virtual X display against `run-dev.sh
      --test-calendar`: create/update/delete event, create/complete to-do,
      to-do screen with knob and mouse.

Known issues / later:

- [ ] SmoothScroll moves the knob cursor back to the first entry whenever
      the list's data changes (e.g. after ticking a to-do). Cause: its
      subcompose slot IDs are `index + maxAllocatedIndex`, so every update
      re-creates all entries, and `AllocatedIdManager.removeId()` resets the
      cursor (`if (true)`). Shared widget code; not changed.
- [ ] `ScrollMenu` always adds a page counter row, ignoring
      `isPageCountItemVisible` (found before switching the to-do list to
      SmoothScroll).
- [x] Event editor: Delete... (asks; this occurrence or whole series for
      repeating events), "this occurrence or the whole series" on Save
      (only this occurrence if the times changed), fields show the event's
      own dates/times, all-day events stay all day unless a time is
      entered. HMI commit d3d6d79. Not tried in the HMI yet: Save
      to the whole series (needs a rename through the HMI keyboard).
- [x] To-do list: clicking a to-do opens a side pane (Toggle ticked,
      Edit..., Go back); `TodoItemEditorScreen` creates/edits to-dos
      (summary, due day/time or none, priority, notes, done; Delete asks
      first). HMI commit a156d28.
- [ ] `HalfScreenMenu.TwoColumn` keeps the items (labels, handlers) of its
      first composition; screens with changing labels must wrap it in
      `key(...)` (done in the to-do editor). Shared widget; not changed.

## Phase 5: accounts, OAuth, secrets

- [x] Password store without a logged-in user: gnome-keyring
      (D-Bus-activated) with an unencrypted keyring that
      `container/keyring-init.sh` creates in `/data/share/keyrings`,
      `QTKEYCHAIN_BACKEND=libsecret`. KWallet would prompt. README
      "Password store".
- [x] `AccountService.ListAccounts` / `WatchAccounts`: resources with type,
      name, online, state, progress, status message, `last_error` (new:
      DAV sync errors don't make the state BROKEN), `needs_login` for
      Google accounts.
- [x] `AddCalDavAccount`: login checked first (PROPFIND; UNAUTHENTICATED /
      UNAVAILABLE), password stored before the settings
      (`settingsVersion` 3), first sync. Tested against Radicale.
- [x] `RemoveAccount` (waits until Akonadi has removed it; deletes the
      keychain entries), `SetAccountOnline`, `SyncNow`.
- [x] `AuthService.WatchAuthRequests` / `CancelAuth`.
- [x] `AddGoogleAccount` / `StartLogin`: libkgapi `AuthJob` in the bridge,
      the login page as an `AuthRequest`, then tokens stored as the
      resource does, all calendars/task lists subscribed, resource
      reconfigured. Tested without Google (refused login, cancel, replace).
- [x] Test: the stored Google account is read back by the resource.
- [x] `container/xdg-open` shim: D-Bus `OpenUrl` on the bridge.
- [x] Image: no `kpasswdserver6` activation file (a 401 hung syncs for
      minutes); patched KCalendarCore (valid VTIMEZONE for zones without
      transitions, e.g. America/Regina; Radicale refused the events).
- [ ] Google login for real, with a desktop browser on the host: open the
      `AuthRequest` URL, log in, check the redirect reaches the bridge
      (container on the host network) and the calendars sync. Needs a
      Google account to try with.
- [ ] Report the KCalendarCore VTIMEZONE bug upstream (with the patch).
- [ ] Changing a CalDAV account's password (`UpdateCalDavAccount`?): the
      resource caches it, so store it and `restartResource()`. Not in the
      API yet.
- [x] HMI: Calendar → Setup → Accounts (`AccountListScreen`: live list,
      sync, offline/online, log in, remove; waiting logins with "Open in
      Browser" (desktop) / "Cancel Login") and `AddCalDavAccountScreen`
      (keyboard form; wrong password/unreachable server reported). Tried in
      the HMI against Radicale.
- [ ] HMI browser for Google logins (planned: used only for OAuth logins
      and Wi-Fi captive portals); until then "Open in Browser" uses the
      desktop's browser (laptop only). Later; plan:
      - A config flag `hasBrowser` in `CarPlatformConfigSpec`
        (`ConfigurationSpec.kt`, next to `isPi`), set separately from
        `isPi`: a Pi build may ship without the browser, and a laptop may
        use the HMI browser instead of the desktop's. Show it in the
        Device Configuration debug window.
      - `AccountListScreen`'s login pane: with `hasBrowser`, open the
        `AuthRequest` in the HMI browser (close it when the URL reaches
        `redirect_prefix` or on `AuthFinished`); without, keep "Open in
        Browser" (desktop) where `Desktop.browse` works, else say there's
        no browser.
      - Check Google accepts logins in it (Google blocks some embedded
        browsers by user agent).
- [ ] HMI keyboard: the physical Return key doesn't submit (only the
      on-screen Return does); typing works.

## Phase 6: on the Pi

- [ ] Build the arm64 image (`podman build --platform linux/arm64`). Needs
      `qemu-user-static` + binfmt on the laptop (not installed: arm64
      containers fail with "Exec format error"), or build on the Pi.
- [ ] Run it on the Pi by hand (podman installed there temporarily, or the
      image loaded into a test build); check the HMI talks to it.
- [ ] Measure RAM (idle, during a first sync, with 1 and 2 accounts) and
      CPU (startup, first sync, idle, a week query), as in the Yocto
      README's "Memory usage". Replace the estimates in this README. Check
      what QtWebEngine costs the Google resource.
- [ ] Can `akonadi_migration_agent` go (~28 MB PSS)? It migrates data from
      older KDE versions; check what its migrations do in 26.04 and whether
      a KDE upgrade of the image needs it.
- [ ] Power-cut test: pull power during a sync; Akonadi and the bridge must
      come back with no database repair needed.
- [ ] `systemd/e39pim.service` for the host: `podman run` with host network,
      `--tz local`, the volume, `--log-driver=journald`; `After=` the HMI, low
      `CPUWeight`, `MemoryMax`; `ExecStop` stops Akonadi cleanly.
- [ ] Write down what `meta-e39rpi-pim` needs (for when the Yocto repo can
      be changed):
  - `meta-virtualization` (podman, conmon, crun, netavark) and the kernel
    options it needs on the Pi.
  - A recipe that bakes the arm64 image into the rootfs (and loads it on
    first boot) plus `e39pim.service`, installed only when the layer is in
    `bblayers.conf`, like `meta-e39rpi-media`.
  - Replace the Python plan in `layers/meta-e39rpi-pim/README.md` and the
    TODO/README lines that mention it.

## Later

- [ ] Contacts (`ContactService`, KContacts), e.g. for caller names from
      the phone.
- [ ] Reminders/alarms → HMI notifications.
- [ ] Editing "this and following" occurrences.
- [ ] Smaller image: build kdepim-runtime in the image with only the DAV,
      Google and iCal resources and no QtWebEngine (Alpine's package pulls in
      ~1.5 GB with it).
- [ ] Native Yocto recipes instead of the container (`meta-qt6`,
      `yocto-meta-kf6`, our own recipes for Akonadi + kdepim-runtime), if
      the container's disk use or update story becomes a problem.
- [ ] Exchange (EWS) accounts, if its OAuth works without QtWebEngine.
- [ ] KDE upgrade routine: bump the base image tag, rebuild, run the tests,
      fix compile errors in `src/`; diff kdepim-runtime's
      `resources/google-groupware/googlesettings.cpp`, `googlescopes.cpp`
      and `resources/dav/resource/settings.cpp` against the old version
      (the bridge copies their client ID, scopes and password storage).
      Write it down after the first upgrade.
