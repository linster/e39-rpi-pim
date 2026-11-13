# e39-rpi-pim

Akonadi → gRPC bridge for the e39-rpi HMI. It gives the HMI (Kotlin +
Compose, `~/BMW/e39-rpi`) calendars, events and to-dos from
[Akonadi](https://userbase.kde.org/Akonadi), KDE's PIM storage service, so that
Akonadi handles accounts and sync (CalDAV, Google, ...) and the HMI only
draws.

**Status: planning.** Nothing is built yet; the work plan is in
[`TODO.md`](TODO.md). This README describes the design the code will follow.

## Architecture

```
Raspberry Pi 4 (Yocto, e39rpi distro)

+----------------------------+          +----------------------------------+
| e39rpi-hmi (JVM, Compose)  |          | e39pim container (podman)        |
|                            |   gRPC   |                                  |
| calendar screens,          |<-------->| e39pim-bridge (C++/Qt 6)         |
| WeekViewRepo, ...          | 127.0.0.1|   Akonadi client lib,            |
| (generated Kotlin client)  |  :50052  |   KCalendarCore                  |
|                            |          |        |                         |
| OAuth / captive-portal     |          |        v                         |
| browser (future)           |          | akonadi_control                  |
+----------------------------+          | akonadiserver (SQLite)           |
                                        | akonadi_davgroupware_resource    |
                                        | akonadi_google_resource, ...     |
                                        | password store, D-Bus session    |
                                        +----------------------------------+
```

- **e39pim-bridge** is a small C++/Qt 6 daemon. It links Akonadi's client
  library and KCalendarCore and serves a gRPC API on `127.0.0.1:50052`
  (the maps backend is on 50051).
- **Akonadi runs inside the same container** as the bridge, with its own
  D-Bus session bus. Only the gRPC port leaves the container. The container
  uses the host network so that OAuth loopback redirects
  (`http://127.0.0.1:<port>/`) from the HMI's browser reach the account
  plugin (see "Accounts and OAuth").
- **The HMI never sees Akonadi.** The `.proto` files describe calendars,
  events and to-dos, not Akonadi items and collections. A different backend
  (e.g. CalDAV straight from Kotlin with dav4jvm + ical4j) could replace this
  repo without changing the HMI.

### Why this design

| Option | Why not |
| --- | --- |
| Python + shiboken bindings | Akonadi and KCalendarCore have no official Python bindings, so we'd maintain shiboken typesystems ourselves; Akonadi's core API is templates (`Item::payload<KCalendarCore::Incidence::Ptr>()`), which shiboken handles badly; breaks when KDE headers change; ~2–3× the RAM of C++. |
| C++ in the JVM (JNI / Java FFM) | FFM needs a C API, so it's the same C++ plus a C layer; a Qt event loop inside the JVM; native libraries tied to one KDE version on both laptop and Pi; a crash in KDE code kills the car's HMI. |
| Speak Akonadi's protocol from Kotlin | The client↔server protocol is private and versioned; only `libKPim6AkonadiCore` speaks it. |
| Native Yocto recipes for KDE PIM | Possible later (see "Packaging"), but means writing 15–30 recipes for Akonadi, kdepim-runtime and their dependencies, and bumping them all on every KDE upgrade. |

C++ is Akonadi's native API, and the part we need is small (fetch, monitor,
create/modify/delete jobs). KDE upgrades only need C++ source compatibility
and stay inside this repo.

## Repository layout (planned)

```
proto/e39pim_api/v1/   gRPC API; this repo owns it, the HMI copies it
src/                   e39pim-bridge (C++20, Qt 6, CMake)
tests/                 bridge tests against an isolated Akonadi (akonaditest)
testdata/              .ics files for the local-file calendar resource
container/             Containerfile, entrypoint, Akonadi config, xdg-open shim
systemd/               host units (podman) for the Yocto layer to install
scripts/               build, run, push-to-Pi helpers
```

## gRPC API (`e39pim.v1`)

Conventions, same as the maps backend (`e39maps.v1`):

- `package e39pim.v1;`, `option java_package = "ca.stefanm.e39pim.v1";`,
  `option java_multiple_files = true;`.
- `v1` only gets backward-compatible changes (new fields, RPCs, enum
  values); anything else goes into `v2`.
- The HMI copies the files into `composeApp/src/desktopMain/proto/` and
  generates its Kotlin client with a `makePimProtos.sh`, like
  `makeMapsProtos.sh`.

Services (first version; names may still change while writing them):

| Service | RPCs | Notes |
| --- | --- | --- |
| `StatusService` | `GetStatus`, `WatchStatus` (stream) | Akonadi up/down, versions, database backend, per-account sync state and last error. |
| `CalendarService` | `ListCalendars`, `ListEvents`, `GetEvent`, `CreateEvent`, `UpdateEvent`, `DeleteEvent`, `WatchChanges` (stream) | See "Events" below. |
| `TodoService` | `ListTodos`, `CreateTodo`, `UpdateTodo`, `SetTodoCompleted`, `DeleteTodo` | For `TodoListScreen`. |
| `AccountService` | `ListAccounts`, `AddCalDavAccount`, `AddGoogleAccount`, `RemoveAccount`, `SetAccountOnline`, `SyncNow`, `WatchAccounts` (stream) | Creates Akonadi resources and sets their options, so accounts can be added from HMI screens. |
| `AuthService` | `WatchAuthRequests` (stream), `CancelAuth` | Asks the HMI to open an OAuth login page in its browser. |

Contacts (and maybe mail) come later as new services in `v1`.

### Events

- **Repeating events are expanded in the bridge** (KCalendarCore's
  `OccurrenceIterator`). `ListEvents(start, end, calendar_ids)` returns one
  `EventOccurrence` per occurrence with concrete times, so the HMI never
  parses iCalendar or RRULEs.
- Timed events: start/end as UTC instants (`google.protobuf.Timestamp`) plus
  the event's original time zone ID. All-day events: start/end dates
  (end exclusive) and `all_day = true`. This maps onto the HMI's
  `AgendaCalendarEventData` (`start`/`end` `Instant`s).
- IDs: `event_id` is the Akonadi item ID (int64, as a string so it can
  change later); an occurrence adds `recurrence_id` (the occurrence's
  original start). `calendar_id` is the Akonadi collection ID.
- Every event carries the item's `revision`. `UpdateEvent`/`DeleteEvent`
  send it back, and the bridge refuses the change if the event changed
  meanwhile (e.g. a sync came in) instead of overwriting it.
- Colours: the calendar's colour from Akonadi (`CollectionColorAttribute`,
  set by CalDAV/Google from the server), else one from a fixed palette, as
  `0xAARRGGBB`.
- Editing repeating events: first version edits the whole series or one
  occurrence (an exception in the iCalendar sense); "this and following" can
  come later.
- `WatchChanges` streams "calendar list changed" and "events changed in
  calendar X between A and B" from an `Akonadi::Monitor`; the HMI then
  re-queries what's on screen. No event data in the stream, which keeps it
  simple and correct.

## Accounts and OAuth

Akonadi's account plugins ("resources", one process per account) normally
use desktop setup dialogs. The car has none, so the bridge sets them up:

- **CalDAV / CardDAV** (Nextcloud, Fastmail, iCloud, ...): `AddCalDavAccount(url,
  user, app_password)` creates an `akonadi_davgroupware_resource` instance
  (`Akonadi::AgentInstanceCreateJob`) and sets its URL and user through the
  resource's D-Bus settings interface. The password goes to the secret store
  (below). No browser needed. This is the first account type to support.
- **Google**: needs an OAuth login in a browser. The HMI will get a browser
  used only for OAuth logins and Wi-Fi captive portals. The flow:
  1. `AddGoogleAccount` creates an `akonadi_google_resource` instance and
     starts its authentication.
  2. The resource (libkgapi) wants to open the login URL with the desktop's
     browser (`QDesktopServices::openUrl` → `xdg-open`). In the container,
     `xdg-open` is a shim that hands the URL to the bridge.
  3. The bridge sends it on `AuthService.WatchAuthRequests`; the HMI opens it
     in its browser; the user logs in with the knob/keyboard.
  4. Google redirects to `http://127.0.0.1:<port>/`, where the resource is
     listening (loopback redirect). This works because the container uses
     the host network.
  5. The resource stores the token; `WatchAccounts` reports the account as
     online; the HMI closes the browser.

  To verify while building: that the KDE version we pick uses a loopback
  redirect and `QDesktopServices` (not an embedded QtWebEngine view), and
  which URL/port it uses.
- **Exchange (EWS)**: out of scope for now; its OAuth may need QtWebEngine.
- **Secrets**: resources store passwords and tokens through KWallet /
  QtKeychain. The container runs a password store that works without a
  logged-in user; which one (kwalletd6 with an empty password, or a Secret
  Service implementation) is decided in TODO phase 5. Its data lives in the
  persistent volume.

## Packaging

**Production: a podman container on the Pi.** Base image: a distribution that
packages Akonadi and kdepim-runtime for arm64 (Alpine/postmarketOS packages
them for Plasma Mobile phones; Debian also does). The image holds Akonadi,
the account plugins, the password store, a D-Bus daemon and the bridge.

- Upgrading KDE = changing the base image tag and rebuilding.
- Podman, not Docker: no background daemon (Docker's cost ~60–100 MB RAM).
- Persistent state (Akonadi database and file store, resource config, secrets)
  is a volume under the `hmi` user's home, so the image can be replaced.
- The Yocto layer `meta-e39rpi-pim` (in `~/e39-rpi-yocto`) will install
  podman (`meta-virtualization`), the image (built into the rootfs, loaded on
  first boot), and a systemd unit that starts it after the HMI is up with a
  low `CPUWeight` and a `MemoryMax` cap.

**Development: the same container on the laptop** (x86-64), with the HMI
running from the IDE and connecting to `localhost:50052`. The arm64 image is
built with `podman build --platform linux/arm64` (QEMU user emulation) or on
the Pi.

**Later, maybe: native Yocto recipes** (`meta-qt6` + KDE's
`yocto-meta-kf6` + our own recipes for Akonadi, kdepim-runtime, ...). The
bridge and the HMI wouldn't change, only how they're shipped.

### Akonadi configuration in the container

- **SQLite database backend**, not MariaDB: saves ~100–200 MB of RAM and
  copes better with the car cutting power.
- **Only the agents we use.** Akonadi starts every agent installed under
  `share/akonadi/agents/`; the image deletes the mail agents, new-mail
  notifier, etc., keeping the resources we support (davgroupware, google,
  ical for tests, birthdays maybe).
- No search indexing.

## Resource estimates (Raspberry Pi 4)

Estimates, not measurements, until TODO phase 6. Measure the same way as the
HMI (`~/e39-rpi-yocto/README.md`, "Memory usage").

| Process | RSS |
| --- | --- |
| `akonadi_control` | 15–20 MB |
| `akonadiserver` (SQLite) | 30–50 MB |
| Account plugin (resource), per account | 20–40 MB each |
| `e39pim-bridge` (a few thousand events cached) | 20–35 MB |
| D-Bus, password store, podman's `conmon` | 15–35 MB |
| **Total, 1–2 accounts, trimmed** | **~110–180 MB** |
| Untrimmed (MariaDB, default agents) | 300–450 MB |

Qt/KDE libraries are shared between the processes, so real use is lower than
the sum. On top of the HMI's ~425 MB in use when idle that's ~550–600 MB:
comfortable on a 2 GB Pi; on 1 GB, also cap the HMI heap (`-Xmx256m`).

CPU (Cortex-A72):

- Idle: ~0%. Each account checks its server every N minutes, ~0.1–0.5 s of
  CPU per check.
- An HMI query (a week of events, repeats expanded): ~10–50 ms.
- Startup: a few seconds of CPU spread over the processes; started after
  the HMI so boot isn't slower.
- First full sync: ~1–3 minutes of one core for a few thousand events; after
  that only changes are fetched.

## Development

Not written yet; see [`TODO.md`](TODO.md) phase 1. Planned:

```sh
scripts/build-container.sh            # build the dev image (host arch)
scripts/run-dev.sh                    # run it; gRPC on localhost:50052
scripts/run-dev.sh --test-calendar    # ... with testdata/*.ics as a calendar
grpcurl -plaintext localhost:50052 list
```

Tests run the bridge against an isolated Akonadi started by Akonadi's
`akonaditest` runner with the local-file iCal resource
(`akonadi_ical_resource`) on `testdata/`, so they need no network accounts.

## License

MPL 2.0, see [`LICENSE`](LICENSE).
