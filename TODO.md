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

## Phase 1: dev container + bridge skeleton

- [ ] `container/Containerfile` on `alpine:3.24`: Akonadi + kdepim-runtime
      + build deps (multi-stage: build stage with `-dev` packages, runtime
      stage without them). Record the image size.
- [ ] Remove unused agents from `/usr/share/akonadi/agents/`: keep
      `davgroupwareresource`, `googleresource`, `icalresource`,
      `migrationagent` (maybe `birthdaysresource`); delete the other 17-18
      (README "Akonadi configuration in the container").
- [ ] `container/akonadiserverrc`: `[%General] Driver=QSQLITE`.
- [ ] `QT_QPA_PLATFORM=offscreen` for Akonadi, the resources and the
      bridge (a `QGuiApplication`, for `QDesktopServices::setUrlHandler`).
- [ ] `container/entrypoint.sh`: start `dbus-daemon --session`, the password
      store, `akonadictl start`, wait for it, then exec the bridge. Stop
      Akonadi cleanly on SIGTERM (`akonadictl stop`) so the database isn't
      cut off mid-write.
- [ ] Persistent volume: `XDG_DATA_HOME`, `XDG_CONFIG_HOME`, the password
      store's data. Document the paths.
- [ ] `src/`: CMake project, C++20, `find_package(Qt6 KPim6AkonadiCore
      KF6CalendarCore KPim6GAPICore Qt6Keychain gRPC Protobuf)`,
      `QGuiApplication` main.
- [ ] gRPC server on its own thread; hand each call to the Qt thread
      (`QMetaObject::invokeMethod`) and finish it when the Akonadi job's
      `result` signal fires. One helper for this so every RPC uses it.
- [ ] Bind `127.0.0.1:50052` by default; `--listen` / `E39PIM_GRPC_BIND`
      to change it.
- [ ] `StatusService.GetStatus` / `WatchStatus`: Akonadi server state
      (`Akonadi::ServerManager`), versions, database backend.
- [ ] `scripts/build-container.sh`, `scripts/run-dev.sh` (host network,
      volume in `~/.local/share/e39pim-dev`).
- [ ] Logging: to stderr, in a format journald keeps readable (podman's
      `--log-driver=journald` on the Pi).

Done when: `grpcurl -plaintext localhost:50052 e39pim.v1.StatusService/GetStatus`
shows Akonadi running.

## Phase 2: read calendars and events

- [ ] `testdata/`: `.ics` files with: timed events, all-day and multi-day
      events, events across midnight, time zones other than local, a weekly
      and a monthly repeating event, a repeat with an exception and an
      EXDATE, a to-do or two.
- [ ] `scripts/run-dev.sh --test-calendar`: adds an `akonadi_ical_resource`
      pointing at `testdata/`.
- [ ] `CalendarService.ListCalendars`: collections with
      `text/calendar` / `application/x-vnd.akonadi.calendar.event` MIME
      types; name, account, colour (`CollectionColorAttribute`, else
      palette), read-only flag (collection rights).
- [ ] `CalendarService.ListEvents(start, end, calendar_ids)`: fetch items
      with payload, expand with `KCalendarCore::OccurrenceIterator`, return
      occurrences sorted by start. Timed → UTC instants + tz ID; all-day →
      dates.
- [ ] Cache parsed incidences per collection in the bridge (invalidated by
      the monitor) so moving through weeks doesn't refetch everything.
- [ ] `CalendarService.GetEvent`: full details (title, location,
      description, attendees count, recurrence summary, revision).
- [ ] `CalendarService.WatchChanges`: `Akonadi::Monitor` on calendar
      collections → "calendars changed" / "events changed in calendar X
      between A and B". Coalesce bursts (a sync changes hundreds of items).
- [ ] Tests (`tests/`): run under `akonaditest` with the iCal resource on
      `testdata/`; check every case in the testdata list above.

## Phase 3: HMI reads real data (`~/BMW/e39-rpi`)

- [ ] `makePimProtos.sh`, copied from `makeMapsProtos.sh`: copy
      `proto/e39pim_api/v1` from `$E39_PIM_REPO` (default `~/e39-rpi-pim`)
      and generate Java/Kotlin + grpc-kotlin stubs into
      `composeApp/src/desktopMain/java/ca/stefanm/e39pim/v1/`.
- [ ] PIM backend settings (host/port, default `127.0.0.1:50052`), like the
      maps backend settings screen.
- [ ] A client class (layered like `gui.map.repo`) with one gRPC channel.
- [ ] `WeekViewRepo.getAgendaViewEvents` → `ListEvents` + re-query on
      `WatchChanges`; map occurrences to `AgendaCalendarEventData`
      (colour from the calendar).
- [ ] `MonthViewRepo`: same, per month.
- [ ] Error states on the screens: bridge not reachable, Akonadi not
      running, no accounts yet (→ link to account setup).

Done when: the week, month and agenda screens show `testdata/` from the dev
container.

## Phase 4: write events and to-dos

- [ ] `CreateEvent` into a chosen calendar (`Akonadi::ItemCreateJob` with a
      `KCalendarCore::Event` payload). Refuse read-only calendars.
- [ ] `UpdateEvent`: whole series or one occurrence (add an exception);
      check `revision`, return a "changed meanwhile" error on conflict.
- [ ] `DeleteEvent`: whole series or one occurrence (EXDATE).
- [ ] `TodoService`: list (with due dates, priority, completed),
      create, update, complete, delete.
- [ ] Tests for all of the above, including the revision conflict.
- [ ] HMI: `WeekViewRepo.saveEditedEvent` and the editor screen save
      through the API; `TodoListScreen` shows and completes to-dos.

## Phase 5: accounts, OAuth, secrets

- [ ] Password store that works without a logged-in user: try
      `QTKEYCHAIN_BACKEND=libsecret` + `gnome-keyring-daemon
      --components=secrets` unlocked with an empty password; KWallet if that
      fails. Check Alpine's `qtkeychain` (it depends on a
      `dbus:org.freedesktop.Secrets` provider: which package provides it?).
      Data in the persistent volume; survives a container restart.
- [ ] `AccountService.ListAccounts` / `WatchAccounts`: agent instances
      (`Akonadi::AgentManager`) with type, name, online/offline, sync
      progress, last error; `needs_login` for Google resources that report
      being logged out.
- [ ] `AddCalDavAccount(url, user, password)`: create an
      `akonadi_davgroupware_resource` instance; D-Bus
      `org.kde.Akonadi.davGroupware.Settings` on `/Settings`:
      `remoteUrls = ["$default$|CalDav|<url>"]`, `defaultUsername`,
      `refreshInterval`, `displayName`; password with QtKeychain (service
      `Passwords`, key `<resource id>,$default$`, text); restart the
      resource; sync. Test against a local Radicale in the dev container.
- [ ] `RemoveAccount` (also deletes the keychain entries), `SetAccountOnline`,
      `SyncNow`.
- [ ] `AuthService.WatchAuthRequests` / `CancelAuth`.
- [ ] `AddGoogleAccount` / `StartLogin`: the bridge runs `KGAPI2::AuthJob`
      (client ID/secret and scopes copied from kdepim-runtime's
      `googlesettings.cpp` / `googlescopes.cpp`), catches the login URL with
      `QDesktopServices::setUrlHandler`, sends it as an `AuthRequest`; on
      success writes QtKeychain service `Akonadi Google`, key = e-mail,
      binary `QDataStream` of `QMap{accessToken, refreshToken, scopes}`;
      sets `Account` over D-Bus; restarts the resource. Check the redirect
      works from a browser on the host (container on the host network).
- [ ] Test: the stored Google account is read back by the resource (catches
      changes to kdepim-runtime's format in a KDE upgrade).
- [ ] `container/xdg-open`: fallback shim that sends any URL a resource
      opens to the bridge (a Unix socket) as an `AuthRequest` without an
      account.
- [ ] HMI: account list + add-account screens (CalDAV form via the knob
      keyboard). Google login waits for the HMI's browser (planned: used
      only for OAuth logins and Wi-Fi captive portals); until then, test
      with a desktop browser.
- [ ] HMI browser: check Google accepts logins in it (Google blocks some
      embedded browsers by user agent).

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
- [ ] Power-cut test: pull power during a sync; Akonadi and the bridge must
      come back with no database repair needed.
- [ ] `systemd/e39pim.service` for the host: `podman run` with host network,
      the volume, `--log-driver=journald`; `After=` the HMI, low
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
