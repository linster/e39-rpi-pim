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

- [ ] Build the arm64 image (`podman build --platform linux/arm64`). Needs
      `qemu-user-static` + binfmt on the laptop (not installed: arm64
      containers fail with "Exec format error"), or build on the Pi.
- [ ] Run it on the Pi by hand (podman installed there temporarily, or the
      image loaded into a test build); check the HMI talks to it.
- [ ] Measure RAM (idle, during a first sync, with 1 and 2 accounts) and
      CPU (startup, first sync, idle, a week query), as in the Yocto
      README's "Memory usage". Replace the estimates in this README. Check
      what QtWebEngine costs the Google resource.
- [ ] musl's allocator: compare a first sync (CPU time, wall time) with
      and without mimalloc preloaded in the image (`LD_PRELOAD`, Alpine's
      `mimalloc2`). musl is the one part of the container approach that
      can be slower than native (allocation-heavy Qt/Akonadi code); if it
      matters and mimalloc doesn't fix it, Debian is the fallback base.
- [ ] Yocto side: `meta-e39rpi-pim` in e39-rpi-yocto, branch
      `claude-pim-integration` (worktree `~/e39-rpi-yocto-pim`): podman,
      the image from an OCI archive, `e39pim.timer`/`.service`. Written,
      not built yet; build and test in qemux86-64 first.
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

## Phase 7: mail in the bridge (Akonadi → gRPC)

Read mail from Akonadi and send it, for the HMI's e39.pim.email app. Same
shape as calendars: Akonadi on the Qt thread, gRPC callbacks handed over
(`qtcall.h`), a change stream, tests under `akonaditest`. Accounts are
phase 8; this phase tests against a maildir/mbox resource, and IMAP
against a local server.

What Akonadi gives us (KDE Gear 26.04.2, all packaged in Alpine 3.24:
`akonadi-mime`, `kmime`, `kmailtransport`, `kidentitymanagement`,
`kimap`, `mimetreeparser`):
- Mail folders are collections (mime type `message/rfc822`), messages are
  items with a `KMime::Message` payload and flags (`\Seen`, `\Flagged`,
  `$ANSWERED`, ...). Special folders (inbox, sent, drafts, trash, outbox)
  via `Akonadi::SpecialMailCollections` / `SpecialCollectionAttribute`.
- Items have parts: `PLD:ENVELOPE` (from, to, subject, date), `PLD:HEAD`,
  `PLD:RFC822` (the whole message). The IMAP resource syncs envelopes and
  fetches bodies when asked (fetch scope `fetchPayloadPart`), so lists stay
  cheap and only opened messages are downloaded.
- Sending: `MailTransport::MessageQueueJob` puts the message in the outbox
  with the transport and the sent folder; `akonadi_maildispatcher_agent`
  (another process) sends it over SMTP and moves it to "sent".
- Don't use messagelib's `MessageViewer` (QtWebEngine). The bridge extracts
  text itself with KMime (and maybe `mimetreeparser`'s core for
  signed/encrypted parts).

- [ ] API `proto/e39pim_api/v1/mail.proto` (`MailService`,
      `java_outer_classname = "MailProto"`), reviewed like phase 0:
      - `ListMailFolders`: tree per account, special-folder role (inbox,
        sent, drafts, trash, outbox, junk), unread/total counts.
      - `ListMessages(folder, page token, unread only)`: newest first,
        envelope only (from, to, subject, date, preview?, flags, has
        attachments, size), paged (folders can hold 10⁵ messages).
      - `GetMessage(id)`: headers, the body as plain text (HTML-only mail
        converted to text; `text_was_html`), attachments (name, type,
        size; no content in phase 7), `List-Unsubscribe` maybe. Fetches the
        body from the server if it isn't cached (UNAVAILABLE offline).
      - `SetMessageFlags(ids, seen/flagged)`, `MoveMessages(ids, folder)`,
        `TrashMessages(ids)` (the account's trash; `revision` as for
        events, ABORTED on conflict).
      - `SendMessage(identity, to/cc, subject, body text, in_reply_to)`:
        reply/forward fill in `In-Reply-To`/`References`, quote the
        original; status via the outbox (QUEUED, SENT, FAILED + reason).
      - `WatchMail`: folders changed (counts), new messages (for
        notifications: from, subject, folder; only inbox-like folders, not
        during the first sync of an account).
      - `SearchMessages(query)`: decide below.
- [ ] Image: keep `imapresource.desktop`, `maildispatcheragent.desktop`
      (+ `maildirresource`/`mboxresource` for tests only?); still no
      `newmailnotifieragent` (the bridge notifies) and no indexing agent.
- [ ] Bridge: `MailStore` (folders, envelopes cache like `CalendarCache`,
      Monitor on mail collections with envelope-only fetch scope),
      `MailService`, `src/mailtext.cpp` (KMime → text: pick text/plain,
      else HTML → text via `QTextDocument`, strip quoted reply tails for
      the preview, decode charsets; unit-tested on `testdata/mail/*.eml`).
- [ ] Cache policy for the SD card: IMAP collections keep envelopes, bodies
      only for opened messages and expire (`Akonadi::CachePolicy`: local
      parts `ENVELOPE`, cache timeout, `DisconnectedModeEnabled=false`).
      Measure database size with a 10 000-message inbox.
- [ ] Search: Akonadi's search needs the indexing agent (Xapian, heavy).
      Options: server-side IMAP SEARCH through the resource
      (`Akonadi::SearchCreateJob` with remote search), or a simple
      subject/from match over cached envelopes in the bridge. Decide after
      measuring.
- [ ] Test data `testdata/mail/`: a maildir with plain, HTML-only,
      multipart/alternative, attachments, non-UTF-8 charsets, a thread.
- [ ] Tests (`mail_test`, akonaditest): folders and counts, paging, flags,
      move/trash, `GetMessage` text extraction, `WatchMail`, sending
      through a local SMTP server in the test image (e.g. Python
      `aiosmtpd`) with the outbox → sent move; IMAP against a local
      Dovecot in the test image.
- [ ] Memory: IMAP resource + mail dispatcher per account on the Pi.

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

- [ ] API in `account.proto`: `AddMailAccount(email, password, name;
      optional server settings)`, `AddGoogleMailAccount` (or a `mail` flag
      on `AddGoogleAccount`), mail fields on `Account` (address, identity),
      `ACCOUNT_TYPE_IMAP`.
- [ ] Autoconfiguration so the knob form is just e-mail + password: the
      Thunderbird ISPDB (`autoconfig.thunderbird.net/v1.1/<domain>`), the
      domain's `autoconfig.<domain>` / `.well-known/autoconfig`, then DNS
      SRV (`_imaps._tcp`, `_submission._tcp`, RFC 6186), then guesses
      (`imap.<domain>`, `smtp.<domain>`). Like KMail's account wizard.
      `DiscoverMailSettings(email)` RPC so the HMI can show what it found.
- [ ] Check the login (IMAP LOGIN/AUTHENTICATE with `kimap`, SMTP AUTH)
      before creating anything: UNAUTHENTICATED / UNAVAILABLE as for
      CalDAV.
- [ ] Create resource + transport + identity together, remove them
      together (`RemoveAccount`), including keychain entries.
- [ ] Gmail decision (a/b/c above), then `AddGoogleAccount` can also set
      up mail for the same Google account (one login, both scopes).
- [ ] Tests: Dovecot + an SMTP server in the test image; wrong password,
      autoconfig from a local ISPDB file, Gmail without Google (as phase 5).

## Phase 9: e39.pim.email repositories (HMI)

Kotlin side, like phase 3's calendar repositories, in
`gui/apps/pim/email/repo/` (package `ca.stefanm.ibus.gui.pim.email`).

- [ ] `makePimProtos.sh` picks up `mail.proto` (it copies all of
      `proto/e39pim_api/v1`).
- [ ] `MailGrpcClient` (transport, `pimCall`), `RemoteMailRepository`:
      folders (flow, live counts), message pages (flow per folder,
      reloads on `WatchMail`), `getMessage`, flags/move/trash, send;
      `Result`s with `PimBackendException`.
- [ ] `MailNotifier`: new mail → `NotificationHub` (from, subject), muted
      for folders/accounts the user turns off; unread count for the main
      menu.
- [ ] Domain models (`MailFolder`, `MailSummary`, `MailMessage`,
      `Attachment`) and a fake repository for screen development without
      the bridge.
- [ ] Mail debug window (like `CalendarDebugWindow`): folders, counts, a
      message's text, send a test mail.
- [ ] Quick replies: canned texts ("Driving, will reply later", ...)
      stored in the HMI config, since typing with the knob is slow.

## Phase 10: contacts (bridge + e39.pim.contacts repositories)

Contacts come from the accounts we already have: the DAV resource also
does CardDAV, and the Google resource already syncs contacts (the bridge
asks for the People scope). Akonadi stores them as `KContacts::Addressee`
items (`text/directory`) and groups as `KContacts::ContactGroup`
(`akonadi-contacts`). Closes linster/e39-rpi#7 ("Figure out
People/Contacts app") together with phase 11.

- [ ] API `contacts.proto` (`ContactService`): `ListAddressBooks`,
      `ListContacts` (sorted, paged; name, photo thumbnail?, phones,
      e-mails, addresses), `GetContact`, `FindByPhoneNumber(number)` (for
      caller names from the Bluetooth phone; normalise numbers, E.164),
      `SearchContacts(text)`, `WatchContacts`; later Create/Update/Delete.
- [ ] CardDAV: `AddCalDavAccount` also adds the server's address books
      (`$default$|CardDav|<url>` in `remoteUrls`), behind a `contacts` flag
      (rename to `AddDavAccount`?). Existing accounts: an
      `EnableContacts(account)` call.
- [ ] Image: `vcardresource` for tests; maybe `contactsresource` (local
      address book) if the HMI should store contacts without an account.
- [ ] Bridge: `ContactStore` (cache, Monitor), phone-number index for fast
      `FindByPhoneNumber`, photos scaled down in the bridge.
- [ ] Tests: vCard test data (`testdata/contacts.vcf`), Radicale as CardDAV
      server, number matching (+1 306 ..., 306-..., local numbers).
- [ ] HMI repositories in `gui/apps/pim/contacts/repo/`
      (`ContactsGrpcClient`, `RemoteContactsRepository`, a
      `CallerIdLookup` the telephone/Bluetooth code can use).

## Phase 11: e39-rpi UI for mail and contacts

Screens for phases 7–10, with the existing widgets (SmoothScroll lists,
side panes, knob keyboard), each `@AutoDiscover` and in `Navigator.kt`.

- [ ] Email app: folder list (unread counts) → message list (SmoothScroll,
      unread bold, from/subject/time) → reader (scroll with the knob;
      header, text, attachment names) → side pane: reply (quick replies
      or keyboard), forward, mark unread, flag, move, delete.
- [ ] Compose screen: to (contact picker from phase 10, or keyboard),
      subject, text, send; sent/failed notification.
- [ ] New-mail notifications and an unread badge on the main menu entry.
- [ ] Account setup: "Add Email Account" next to the calendar accounts
      (Calendar → Setup → Accounts becomes a PIM accounts screen shared by
      the apps?): e-mail + password, autoconfig result, manual server
      settings as a fallback; Gmail per the phase 8 decision.
- [ ] Contacts app: A–Z list (jump by letter with the knob), details
      (phones, e-mails, addresses), actions: call through the paired phone
      (if the Bluetooth code supports dialing), e-mail (compose), navigate
      to an address (maps app), show on map.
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
