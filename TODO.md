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
- [x] HMI config flag `hasBrowser` (`CarPlatformConfigSpec`, next to
      `isPi`, set separately; default false; shown in the Device
      Configuration debug window). `AccountListScreen`'s login pane: with
      `hasBrowser` it offers the HMI browser (for now a "No browser yet"
      notice, TODO at `openLoginPage`), else the desktop's browser where
      `Desktop.browse` works, else says there's no browser.
- [ ] HMI browser for Google logins (planned: used only for OAuth logins
      and Wi-Fi captive portals). Later:
      - Open the `AuthRequest` URL in it from `openLoginPage`; close it
        when the URL reaches `redirect_prefix` or on `AuthFinished`.
      - Set `hasBrowser=true` in the Pi's `config.conf` (e39-rpi-yocto,
        `meta-e39rpi-gui/.../e39-config/config.conf`) once it ships.
      - Check Google accepts logins in it (Google blocks some embedded
        browsers by user agent).
- [ ] HMI keyboard: the physical Return key doesn't submit (only the
      on-screen Return does); typing works.

## Phase 6: on the Pi

Handover for the Yocto side: [`YOCTO_PACKAGING.md`](YOCTO_PACKAGING.md)
(what the container needs, the layer, how to build and test, pitfalls).

- [x] Yocto layer `meta-e39rpi-pim` (e39-rpi-yocto `main`, #7): podman
      from meta-virtualization, the image from an OCI archive loaded on
      first boot, `e39pim.timer`/`.service` (host network, `--tz`, the
      volume, journald, clean stop, CPU/IO weights, memory limits).
      Built and tested in qemux86-64 with an x86-64 image (2026-11-13).
- [x] Build the arm64 image (`scripts/build-container.sh --platform
      linux/arm64`; README "Packaging"): `5e00b54` (2026-11-14) and
      `d2a75f9` (2026-11-16, e39-rpi-yocto #13), about an hour each.
- [x] qemuarm64 with the arm64 image (e39-rpi-yocto #7, #13): loaded in
      12–14 min, first-boot notification in the HMI, the bridge up, the HMI
      connected, the container in its own user namespace (e39pim, not hmi),
      152 MB idle without accounts, clean stop.
- [ ] The Pi with the arm64 image (YOCTO_PACKAGING.md "Testing" has the
      list): load time from the SD card, first-boot order, a real account
      (mail, CalDAV, a Google login on a phone).
- [ ] Measure RAM (idle, during a first sync, with 1 and 2 accounts, mail
      accounts too) and CPU (startup, first sync, idle, a week query), as
      in the Yocto README's "Memory usage". Replace the estimates in this
      README and the unit's `MemoryHigh`/`MemoryMax`. Check what
      QtWebEngine costs the Google resource.
- [ ] musl's allocator: compare a first sync (CPU time, wall time) with
      and without mimalloc preloaded in the image (`LD_PRELOAD`, Alpine's
      `mimalloc2`). musl is the one part of the container approach that
      can be slower than native (allocation-heavy Qt/Akonadi code); if it
      matters and mimalloc doesn't fix it, Debian is the fallback base.
- [ ] Can `akonadi_migration_agent` go (~28 MB PSS)? It migrates data from
      older KDE versions; check what its migrations do in 26.04 and whether
      a KDE upgrade of the image needs it.
- [ ] Power-cut test on the Pi: pull power during a sync; Akonadi and the
      bridge must come back with no database repair needed (passed in
      qemux86-64).

## Phase 7: mail in the bridge (Akonadi → gRPC)

Done 2026-11-13 (README "Mail"). `MailService` (`mail.proto`): folders,
paged lists, messages as text, flags, move, trash, sending, header search,
`WatchMail`. Tested against a maildir account (`tests/mail_test.cpp`,
`tests/mailtext_test.cpp`).

- [x] API `mail.proto`.
- [x] Image: `imapresource`, `maildirresource` (local folders: outbox),
      `maildispatcheragent`; no new-mail notifier, no indexing.
- [x] `MailStore` (folders with roles and counts; per-folder header cache,
      cache-only `ENVELOPE`), `MailService`, `mailtext` (KMime → text).
- [x] Sending: outbox + dispatcher; the bridge stands in for KMail's mail
      filter agent (README).
- [x] Search: headers only, in the bridge.
- [x] IMAP against a local Dovecot (phase 8, `tests/mailaccounts_test.cpp`).
- [ ] Measure: database size with a 10 000-message inbox; memory of the
      IMAP resource and the dispatcher on the Pi; cache expiry of bodies
      (Akonadi's CachePolicy for IMAP folders).
- [ ] `mail_test` failed once in ~8 full runs (which check wasn't
      captured); not reproduced in 8 more. Watch for it.
- [ ] Attachment download (`Attachment.index` is there for it), if the HMI
      wants to show any (PDF viewer, pictures).

## Phase 8: mail accounts in the bridge

Setting up mail accounts without KMail's account wizard, like phase 5 did
for calendars.

What's needed (kdepim-runtime/kmailtransport 26.04 sources):
- IMAP: an `akonadi_imap_resource` instance, settings over D-Bus
  (`/Settings`: `ImapServer`, `ImapPort`, `UserName`, `Safety` (SSL,
  STARTTLS, NONE), `Authentication`, `IntervalCheckEnabled`/`Time`,
  `SubscriptionEnabled`, `DisconnectedModeEnabled`, `AccountIdentity`,
  `TrashCollection`). The password has a D-Bus setter (`setPassword`,
  stored in QtKeychain service `imap`, key = resource ID), simpler than
  DAV.
- SMTP: a `MailTransport::Transport` (library API: `TransportManager`,
  config file `mailtransports` in `XDG_CONFIG_HOME`, password through
  QtKeychain). The mail dispatcher agent reads the same config.
- Identity (name, address, signature, which transport, sent/drafts
  folders): `KIdentityManagementCore::IdentityManager` (config file
  `emailidentities`).
- Gmail: the IMAP resource logs in with XOAUTH2 through libkgapi's
  `AccountManager` (same Google client as the calendar), which stores
  tokens with the **KWallet API** (folder `LibKGAPI`), not QtKeychain.
  Options: (a) KWallet 6.26's `ksecretd`/`kwalletd6` on top of the Secret
  Service (our gnome-keyring), so `AccountManager` works unchanged;
  (b) Gmail app passwords over plain IMAP/SMTP (no OAuth; needs 2-step
  verification on the Google account); (c) the bridge does the OAuth (as
  for the calendar, with `mailScopeUrl`) and writes the KWallet folder
  itself. Try (a) first, keep (b) as the fallback.
- Outlook.com: the IMAP resource's `OutlookPasswordRequester`
  (`MailTransport::OutlookOAuthTokenRequester`); same browser flow
  (pages arrive through `container/xdg-open`). Later.

Done 2026-11-14 on branch `pim-email-accounts` (README "Mail accounts"),
except Gmail/OAuth2 mail.

- [x] API in `account.proto`: `DiscoverMailSettings`, `AddMailAccount`
      (servers given or discovered), `ACCOUNT_TYPE_IMAP`,
      `Account.email_address`/`sender_name`.
- [x] Autoconfiguration (`src/maildiscovery.cpp`): provider autoconfig,
      ISPDB, the MX's ISPDB entry, SRV (RFC 6186), guesses that answer.
- [x] Login checks before creating anything (KIMAP, KSMTP):
      UNAUTHENTICATED / UNAVAILABLE / FAILED_PRECONDITION (no password
      login).
- [x] Resource + transport + identity created together, removed together
      (`RemoveAccount`), keychain entries included.
- [x] Tests: Dovecot and an SMTP server with login in the test image
      (`tests/mailaccounts_test.cpp`, `tests/maildiscovery_test.cpp`).
      This also covers phase 7's IMAP item.
- [x] Found and fixed on the way (AKONADI_BUGS.md): KIMAP losing a
      folder's mail on unsolicited FETCH responses and keeping CRs in
      headers (patched KIMAP in the image); the IMAP resource never
      reading a password stored after it started; the mail monitor not
      reporting a new account's folders; counts going stale during a sync.
- [ ] Gmail decision (a/b/c above). Until then Gmail works with an app
      password (b): the ISPDB lists a password login next to OAuth2, and
      `DiscoverMailSettings` says `app_password_needed`. Outlook.com
      (OAuth2 only) gets FAILED_PRECONDITION.
- [ ] Try against real providers (Fastmail, an ISP's Dovecot, Gmail app
      password) from the dev bridge.
- [ ] Changing an account's password or servers (`UpdateMailAccount`):
      not yet; remove and add again.
- [ ] Report the KIMAP patches upstream.

## Phase 9: e39.pim.email repositories (HMI)

Done 2026-11-13 on e39-rpi branch `pim-email`, in
`gui/apps/pim/email/` (package `ca.stefanm.ibus.gui.pim.email`).

- [x] `makePimProtos.sh` picks up `mail.proto`.
- [x] `MailGrpcClient` (transport, `pimCall`), `MailChangeStream` (shared
      `WatchMail`), `MailMapper`, domain models (`MailModels.kt`).
- [x] `MailRepository` interface; `RemoteMailRepository`: folders (live
      counts), message lists per folder (re-queried with a bigger limit to
      show more, up to 500, instead of page tokens), unread inbox count,
      `getMessage`/`getMessageHtml`, flags, move, trash, send, search,
      `events`; `Result`s with `PimBackendException`.
- [x] `FakeMailRepository` (sample data, two accounts); `MailModule`
      picks fake or remote from `E39Config.PimConfig.Mail.useFakeData`
      (at startup).
- [x] `MailNotifierService`: new mail / sent / not sent →
      `NotificationHub`, muted per account/folder. Platform service group
      **"Pim"**: configs whose `ServiceGroupsOnStartup` isn't empty must
      list it (the Yocto layer's HMI config for QEMU and the Pi: TODO).
- [x] `MailSettingsRepository`: quick replies, notification settings
      (HMI config).
- [x] `MailDebugWindow` (debug launchpad, loading window menu).
- [x] Tests: `FakeMailRepositoryTest`; `MailBridgeLiveTest` (generated
      client + mapper against the dev bridge; skipped without one).
- [ ] Bridge: nothing asks a resource to sync a folder when it's listed
      (the dev bridge's maildir folder stayed empty until a D-Bus
      `synchronize`). IMAP's interval check covers inboxes; decide with
      phase 8 whether `ListMessages`/opening the app should sync
      (`AgentManager::synchronizeCollection`).
- [x] Unread count on the main menu: with the mail screens (phase 11:
      "Mail (n)", linster/e39-rpi#32).

## Phase 10: contacts (bridge + e39.pim.contacts repositories)

Contacts come from the accounts we already have: the DAV resource also
does CardDAV, and the Google resource already syncs contacts (the bridge
asks for the People scope). Akonadi stores them as `KContacts::Addressee`
items (`text/directory`) and groups as `KContacts::ContactGroup`
(`akonadi-contacts`). Closes linster/e39-rpi#7 ("Figure out
People/Contacts app") together with phase 11.

Bridge side done 2026-11-14 on branch `pim-contacts` (README
"Contacts").

- [x] API `contacts.proto` (`ContactService`): address books, sorted pages,
      `GetContact`, `SearchContacts`, `FindByPhoneNumber` (libphonenumber,
      E.164, exact/weak matches), `GetContactPhoto` (scaled JPEG),
      `WatchContacts`. Read-only.
- [x] CardDAV: `AddCalDavAccount.contacts`, `SetContactsEnabled`,
      `Account.contacts_enabled` (the DAV resource is restarted to turn
      them off: AKONADI_BUGS.md).
- [x] Bridge: `ContactStore` (all in memory, monitor by type and resource,
      phone index), `ContactService`.
- [x] Tests: `testdata/contacts.vcf`, `contacts_test` (no Akonadi),
      `contactservice_test` (vCard resource), Radicale CardDAV in
      `accounts_test`.
- [x] HMI repositories in `gui/apps/pim/contacts/repo/` (e39-rpi branch
      `pim-contacts`): `ContactsGrpcClient`, `ContactsRepository` (remote
      and fake, `PimConfig.Contacts.useFakeData`), `CallerIdLookup` (3 s,
      cached) for the telephone code, account toggle
      (`setContactsEnabled`), Contacts debug window, tests.
- [ ] Google contacts: not tested without a Google account (the resource
      syncs them; check they show with the phone types right).
- [x] Creating, editing, deleting contacts (`CreateContact`,
      `UpdateContact` with a field mask, `DeleteContact`; revisions).
- [ ] Setting a contact's picture (`SetContactPhoto`?), if the HMI wants
      it (the camera, or from a phone call).
- [ ] Contact groups (`KContacts::ContactGroup`): ignored for now.
- [x] `writes_test` `deleteWholeSeries` failed once in ~5 runs: a late
      notification (about the previous change) brought the deleted series
      back into the calendar cache until Akonadi reported the removal. The
      cache now ignores items the bridge deleted until then; the test
      replays such a notification (fails without the fix).
- [ ] Photos given as URLs (Google): not downloaded yet.

## Phase 11: e39-rpi UI for mail and contacts

Screens for phases 7–10, with the existing widgets (SmoothScroll lists,
side panes, knob keyboard), each `@AutoDiscover` and in `Navigator.kt`.

The mail app was done in three subphases, each a stacked e39-rpi PR, with
screen-facing repositories (`gui/apps/pim/email/repo/api/`, no Compose
code) under the views, so the screens can be redesigned and the rest kept:

- [x] **11.1 Reading mail** (linster/e39-rpi#32): "Mail (n)" on the main
      menu; folder list with unread counts (the account's name on its first
      folder); message list, 100 per page (the toolbar and the rows share
      the knob, so long folders are paged; `MailRepository.messagePage()`
      walks and keeps the bridge's page tokens), unread bold, flag /
      attachment / answered / forwarded markers, unread-only filter, mark
      page read; reader (headers, text, attachment names; the knob scrolls
      the text until pressed, as in the PDF viewer; newer/older within the
      page) with a side pane: read/unread, flag, move to folder, delete.
- [x] **11.2 Writing mail** (linster/e39-rpi#33): new, reply, reply all,
      forward; To/Cc from a contact picker (a stub: people from recent mail,
      `RecipientSuggestions`; the contacts app swaps in the address book) or
      typed; subject and text by keyboard, quick replies; the quoted
      original; send (the notifier reports sent / not sent). Side panes are
      SmoothScrolls on the modal knob listener.
- [x] **11.3 Mail settings** (linster/e39-rpi#34): new-mail and sent
      notifications on/off, muted accounts (per account: the bridge only
      reports new mail in inboxes), quick replies (add, edit, move, delete),
      sample data instead of the bridge.
- [x] New-mail notifications (phase 7's notifier) and the main menu badge.
- [x] **UI tests** (linster/e39-rpi#36): a test probe in the HMI (gRPC,
      only with `E39_TEST_PROBE`) and a pytest runner (`uitest/`: the HMI on
      a hidden X display, in QEMU or on a Pi; knob input through the probe
      or as IBus packets; sample or bridge mail), 15 mail test files. They
      found HMI bugs, fixed there and in linster/e39-rpi#38: the knob losing
      its item / a press running another row's action after a list laid out
      again (SmoothScroll, CallWhen, AllocatedIdManager), the notifier's own
      copy of sample mail and settings (the car platform's second Dagger
      component), the main menu's count, an unregistered screen.
- [x] UI tests against the bridge (`pytest --mail bridge`, the dev
      bridge's Local Folders plus a 250-message folder from
      `uitest/tools/make-bridge-testmail.py`): folders and the main menu
      count, paging through the bridge's page tokens, reader actions (each
      undone), refused delete (no trash) and send (no sending account), new
      mail arriving in the maildir → notification. 6 tests, repeatable.
- [ ] UI tests in QEMU (`--target qemu`): needs an image with the probe.
- [ ] Local Folders: a maildir folder added on disk is listed with no
      messages until the maildir resource syncs it (listing is cache-only,
      and nothing asks Akonadi to fetch a new local folder; IMAP accounts'
      interval sync covers theirs). Sync local folders when they appear, if
      Local Folders get used beyond tests.
- [ ] Account setup: "Add Email Account" next to the calendar accounts
      (Calendar → Setup → Accounts becomes a PIM accounts screen shared by
      the apps): e-mail + password, autoconfig result, manual server
      settings as a fallback; Gmail per the phase 8 decision. With the
      contacts app.
- [ ] Contacts app: A–Z list (jump by letter with the knob), details
      (phones, e-mails, addresses), actions: call through the paired phone
      (if the Bluetooth code supports dialing), e-mail (compose), navigate
      to an address (maps app), show on map; create/edit/"save this caller"
      (phase 10's writing). The real contact picker for mail (replacing
      `RecentCorrespondents` in `MailModule`).
- [ ] Caller names: incoming-call UI uses `CallerIdLookup`.
- [ ] Driving: decide whether reading/composing is limited while the car
      moves (speed from the I-Bus?).
- [ ] Reading mail aloud (TTS) — later, if wanted.

## Later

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
