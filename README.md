# e39-rpi-pim

Akonadi → gRPC bridge for the e39-rpi HMI. It gives the HMI (Kotlin +
Compose, [`e39-rpi`](https://github.com/linster/e39-rpi)) calendars, events,
to-dos, mail, and contacts/caller ID from
[Akonadi](https://userbase.kde.org/Akonadi), KDE's PIM storage service, so that
Akonadi handles accounts and sync (CalDAV/CardDAV, Google, IMAP/SMTP, ...) and
the HMI only draws.

**Status:**

- **Bridge (this repo):** Feature-complete for calendars, events and to-dos
  (`CalendarService`, `TodoService`), accounts (CalDAV/CardDAV, Google,
  IMAP/SMTP; `AccountService`, `AuthService`), mail (`MailService`),
  contacts and caller ID (`ContactService`), and Akonadi health
  (`StatusService`), backed by unit and isolated-Akonadi integration tests.
- **HMI ([`e39-rpi`](https://github.com/linster/e39-rpi)):** Integrates all
  services (calendar week/month views and event editor, to-dos, mail
  reading/composing/settings, contacts and mail contact picker, shared
  accounts screen with phone QR-code OAuth login, and UI tests).
- **Device packaging (`e39-rpi-yocto`, `meta-e39rpi-pim`):** Runs the arm64
  container with podman on `main`.
- **Open:** OAuth2 login for Gmail IMAP (app passwords work today; see #5),
  on-hardware Pi resource measurements, and optional follow-ups in
  [`TODO.md`](TODO.md).

Details: work plan in [`TODO.md`](TODO.md), Akonadi/KDE PIM bugs and
workarounds in [`AKONADI_BUGS.md`](AKONADI_BUGS.md), and device packaging
under "Packaging" below (with `layers/meta-e39rpi-pim/README.md` in
`e39-rpi-yocto` as the reference and [`YOCTO_PACKAGING.md`](YOCTO_PACKAGING.md)
as the initial handover).

## Architecture

```
Raspberry Pi 4 (Yocto, e39rpi distro)

+----------------------------+          +----------------------------------+
| e39rpi-hmi (JVM, Compose)  |          | e39pim container (podman)        |
|                            |   gRPC   |                                  |
| calendar, mail, contacts,  |<-------->| e39pim-bridge (C++/Qt 6)         |
| accounts screens           | 127.0.0.1|   Akonadi client lib,            |
| (generated Kotlin client)  |  :50052  |   KCalendarCore, KMime, KContacts|
|                            |          |        |                         |
| phone-login page (QR code) |          |        v                         |
| on the car's network :8095 |          | akonadi_control                  |
+----------------------------+          | akonadiserver (SQLite)           |
                                        | akonadi_davgroupware_resource    |
                                        | akonadi_google_resource, ...     |
                                        | password store, D-Bus session    |
                                        +----------------------------------+
```

- **e39pim-bridge** is a small C++/Qt 6 daemon. It links Akonadi's client
  library, KCalendarCore, KMime, MailTransport, KContacts, libkgapi,
  QtKeychain and libphonenumber, and serves a gRPC API on `127.0.0.1:50052`
  (the maps backend is on 50051).
- **Akonadi runs inside the same container** as the bridge, with its own
  D-Bus session bus. Only the gRPC port leaves the container. The container
  uses the host network so that OAuth loopback redirects
  (`http://127.0.0.1:<port>/`), which the HMI passes on from the phone the
  user logged in with, reach the bridge's login listener (see "Accounts and
  OAuth").
- **The HMI never sees Akonadi.** The `.proto` files describe calendars,
  events, to-dos, mail, contacts and accounts, not Akonadi items and
  collections. A different backend could replace this repo without changing
  the HMI.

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

## Repository layout

```
proto/e39pim_api/v1/   gRPC API; this repo owns it, the HMI copies it
src/                   e39pim-bridge (C++20, Qt 6, CMake)
tests/                 unit tests and tests against an isolated Akonadi
testdata/              calendar.ics, contacts.vcf and mail/eml/ used by the tests and run-dev.sh --test-calendar
container/             Containerfile (deps, patched kcalendarcore/kimap, build, test, runtime stages), entrypoint, keyring init, xdg-open shim, patches, Akonadi config
scripts/               check-proto.sh, build-container.sh, run-dev.sh, test.sh
```

The device's systemd units (podman) are in e39-rpi-yocto
(`layers/meta-e39rpi-pim/recipes-pim/e39pim/`), not here.

## gRPC API (`e39pim.v1`)

The API is in [`proto/e39pim_api/v1/`](proto/e39pim_api/v1/); the comments
there are the reference (semantics, errors, time handling). Conventions,
same as the maps backend (`e39maps.v1`):

- `package e39pim.v1;`, `option java_package = "ca.stefanm.e39pim.v1";`,
  `option java_multiple_files = true;`, plus an explicit
  `java_outer_classname` (`CalendarProto`, ...) so generated names don't
  clash with messages (`Account`) or with `io.grpc.Status`.
- `v1` only gets backward-compatible changes (new fields, RPCs, enum
  values); anything else goes into `v2`.
- IDs are opaque strings; errors are gRPC status codes, the same in every
  service (`common.proto`: `UNAVAILABLE` = Akonadi not running, `ABORTED` =
  revision mismatch, ...).
- The HMI copies the files into `composeApp/src/desktopMain/proto/` and
  generates its Kotlin client with a `makePimProtos.sh`, like
  `makeMapsProtos.sh`.

`scripts/check-proto.sh` compiles them (warnings are errors). To check with
the HMI's protoc 28.2 (downloaded by `makeMapsProtos.sh`):

```sh
C=~/.cache/e39-rpi-protoc
PROTOC=$C/protoc-4.28.2-linux-x86_64.exe PROTOC_INCLUDE=$C/wkt-4.28.2 scripts/check-proto.sh
```

| File | Service | RPCs |
| --- | --- | --- |
| `status.proto` | `StatusService` | `GetStatus`, `WatchStatus` (stream): Akonadi's state, versions, database driver. |
| `calendar.proto` | `CalendarService` | `ListCalendars`, `ListEvents`, `GetEvent`, `CreateEvent`, `UpdateEvent`, `DeleteEvent`, `WatchChanges` (stream). See "Events" and "Writing" below. |
| `todo.proto` | `TodoService` | `ListTodos`, `CreateTodo`, `UpdateTodo`, `SetTodoCompleted`, `DeleteTodo`. For `TodoListScreen`. |
| `account.proto` | `AccountService` | `ListAccounts`, `WatchAccounts` (stream), `AddCalDavAccount`, `AddGoogleAccount`, `DiscoverMailSettings`, `AddMailAccount`, `StartLogin`, `RemoveAccount`, `SetAccountOnline`, `SetContactsEnabled`, `SyncNow`. |
| `auth.proto` | `AuthService` | `WatchAuthRequests` (stream), `CancelAuth`: sends OAuth login URLs for the HMI to show (via its QR-code phone login flow). |
| `mail.proto` | `MailService` | `ListMailFolders`, `ListMessages` (paged), `GetMessage`, `GetMessageHtml` (plus the HTML body, for a web view), `SetMessageFlags`, `MoveMessages`, `TrashMessages`, `SendMessage`, `SearchMessages`, `WatchMail` (stream). See "Mail" below. |
| `contacts.proto` | `ContactService` | `ListAddressBooks`, `ListContacts` (sorted, paged), `GetContact`, `SearchContacts`, `FindByPhoneNumber` (caller names), `GetContactPhoto`, `CreateContact`, `UpdateContact`, `DeleteContact`, `WatchContacts` (stream). See "Contacts" below. |
| `common.proto` | | `Date`; ID and error conventions. |

### Events

- **Repeating events are expanded in the bridge** (`src/occurrences.cpp`).
  `ListEvents(start, end, calendar_ids)` returns one `EventOccurrence` per
  occurrence overlapping the range, with concrete times, so the HMI never
  parses iCalendar or RRULEs. Not KCalendarCore's `OccurrenceIterator`: it
  returns repeats only if they *start* in the range (a weekend trip that
  began Friday would be missing on Saturday) and doesn't place floating
  times in a zone. Ours asks `Recurrence::timesInInterval` for a wider
  window and checks overlap itself; exceptions (moved or changed
  occurrences, stored as items of their own with the series' UID) are
  occurrences at their own times; EXDATEs drop out.
- Timed events: start/end as UTC instants (`google.protobuf.Timestamp`) plus
  the event's original time zone ID. All-day events: start/end dates
  (end exclusive) and `all_day = true`. This maps onto the HMI's
  `AgendaCalendarEventData` (`start`/`end` `Instant`s).
- `ListEvents` and `GetEvent` take the HMI's time zone, which decides which
  days all-day events fall on and where "floating" times (no zone in the
  iCalendar data) are; `UpdateEvent` and `DeleteEvent` also take an optional
  `time_zone` for resolving floating repeating occurrences. So the
  container's zone doesn't have to match the HMI's.
- IDs: `event_id` is the Akonadi item ID of the event (for repeating events,
  the series, also for its moved occurrences); an occurrence adds
  `recurrence_id` (its original start; all-day: the date at 00:00 UTC).
  `calendar_id` is the Akonadi collection ID.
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
  simple and correct. Notices are collected for 300 ms (a sync changes many
  items) and only while someone watches (a new stream starts with `ready`:
  query now). The range is unknown (unset) when a repeating event changed
  or the old version wasn't cached. The iCal file resource re-reads the
  whole file when it changes, so file edits give "unknown"; CalDAV changes
  arrive per item.
- **Cache** (`src/calendarcache.cpp`): the bridge loads a calendar's
  incidences the first time a request needs them and keeps them up to date
  from the monitor, so moving through weeks doesn't fetch everything again.

### Writing

- `CreateEvent`/`UpdateEvent`/`DeleteEvent` and the to-do writes go to the
  calendar's account through Akonadi (`ItemCreateJob`/`ItemModifyJob`/
  `ItemDeleteJob`, `src/calendarstore.cpp`), which syncs them to the server.
  The bridge's cache takes the change at once, so the next query sees it.
- API fields → KCalendarCore (`src/incidenceedit.cpp`): field masks (the
  time fields go together), zones (timed events stored with the given
  zone, empty = the bridge's), all-day dates (API end exclusive,
  KCalendarCore end inclusive), RRULE parsing.
- One occurrence of a repeating event: the first change creates an
  exception (`KCalendarCore::Calendar::createException`, an item of its
  own with the series' UID and a RECURRENCE-ID); deleting one adds an
  EXDATE to the series and removes its exception, so a moved occurrence
  doesn't reappear at its original time. Deleting a series removes its
  exceptions too.
- Revisions: a change states the revision it's based on (an occurrence's
  is its exception's if it has one, else the series'). The bridge checks it
  against its cache, and Akonadi checks it again atomically on modify
  (`[LLCONFLICT]`); both give ABORTED. `ItemModifyJob`'s automatic conflict
  handling, a dialog, is turned off.
- The cache ignores notifications for older revisions than it holds:
  notifications from a sync can arrive after the bridge's own write was
  cached.

## Mail

`MailService` (`mail.proto`; phase 7) reads and sends mail through
Akonadi. Mail accounts (IMAP + SMTP) are set up through `AccountService`
(phase 8, "Mail accounts" below).

- **Folders** are Akonadi collections holding `message/rfc822`, below an
  account's top collection. Roles: the inbox is marked by the account
  (`SpecialCollectionAttribute`); sent/drafts/trash/junk by their usual
  names ("Sent", "Sent Items", "[Gmail]/Trash", ...), since the IMAP
  resource marks only the inbox; the outbox and the local sent folder by
  Akonadi's special mail collections.
- **Lists are cheap**: `src/mailstore.cpp` keeps each listed folder's
  headers (Akonadi's `ENVELOPE` part, fetched cache-only, so listing never
  downloads mail; both the IMAP and maildir resources store headers when
  they sync), sorted by date, and pages through them. Bodies are fetched
  per message (`GetMessage`), from the server if needed.
- **Text, not MIME**: `src/mailtext.cpp` picks the text/plain part, or
  turns HTML into text (`QTextDocument`, `<style>`/`<script>` removed),
  decodes charsets and transfer encodings, and lists attachments. No KDE
  mail viewer (it embeds QtWebEngine).
- **Sending**: the message (built with KMime: UTF-8 quoted-printable text,
  `In-Reply-To`/`References` for replies, the original attached as
  `message/rfc822` for forwards) goes into Akonadi's outbox with
  `MessageQueueJob`, with the identity's (or default) SMTP transport and
  the account's sent folder. `akonadi_maildispatcher_agent` sends it; the
  bridge creates one instance if there's none. The outbox lives in "Local
  Folders", a maildir resource Akonadi creates on the first send; it isn't
  listed as an account (`AccountService`).
- **The mail filter agent stand-in**: the dispatcher asks KMail's mail
  filter agent (`akonadi_mailfilter_agent`, D-Bus `filterItem`) to filter
  every message before and after sending, and fails the send if it isn't
  there. That agent comes with the `kmail` package (10 more packages, one
  more ~30–40 MB process) for filter rules the car never has, so the bridge
  registers the agent's D-Bus name and answers `filterItem` without
  filtering (`MailFilterStandIn`). To use KMail's real agent instead:
  install `kmail` in the image, keep `mailfilteragent.desktop`, and drop
  the stand-in.
- **Change notices** (`WatchMail`): folders and messages changed
  (coalesced), new mail, sent / send failed (outbox items moving to the sent
  folder, or getting an `ErrorAttribute`). New mail is only reported once an
  inbox has settled after initial sync (30 s quiet; resources go idle between
  the folder list and the messages, so their status can't tell), then
  coalesced over a 2 s window for messages from the last 48 hours, and
  suppressed for bursts of more than 50.
- **Monitoring**: the monitor watches mail by type, each mail-capable
  resource (so new accounts' folders are noticed), and each folder by
  collection (by type alone Akonadi doesn't report moves or statistics
  changes). Counts are re-read after changes. The bridge's own moves and
  deletes update its cache directly too.
- **Search** (`SearchMessages`) matches subject, sender and recipients in
  the cached headers; no full-text search (Akonadi's needs the indexing
  agent, Xapian).

## Contacts

`ContactService` (`contacts.proto`; phase 10) serves the contacts of the
accounts the bridge already has, and creates, edits and deletes them:

- **Where they come from:** CalDAV accounts' address books (CardDAV, found
  from the same URL: `AddCalDavAccount` with `contacts`, or
  `SetContactsEnabled` for an existing account; `Account.contacts_enabled`)
  and Google accounts (the resource syncs contacts with the calendars).
  Akonadi stores them as `KContacts::Addressee` items (`text/directory`).
- **All in memory** (`src/contactstore.cpp`): every address book and
  contact, loaded on first use, kept current by a monitor (by type and by
  resource, so a new account's address books are noticed), sorted by
  family name (`sort_key`: upper case, accents removed), with an index by
  phone number. Contacts are few; the HMI wants them fast.
- **Caller names** (`FindByPhoneNumber`): numbers are normalised with
  libphonenumber (`src/phonenumbers.cpp`) to E.164, with a default region
  for numbers without a country code (`E39PIM_PHONE_REGION`, default
  `CA`), and compared with its `IsNumberMatch`: "+1 306 555 0123" and
  "(306) 555-0123" are the same number (exact); "555-0123" in a contact
  matches any area code's 555-0123 (weak, listed after exact matches).
- **Search** (`SearchContacts`): names, nickname, organization and e-mail
  addresses, case- and accent-insensitive; a search that's only a number
  ("306 555") matches phone digits.
- **Photos** (`GetContactPhoto`): pictures stored in the contact, scaled
  down in the bridge and sent as JPEG; pictures given only as a URL aren't
  downloaded.
- **Writing** (`CreateContact`, `UpdateContact`, `DeleteContact`): the
  account's resource sends the change to its server at its next sync.
  Edits change the stored contact in place, only the fields named in the
  update mask, so what the API doesn't cover (pictures, custom fields, a
  Google contact's own data) is kept. Revisions (Akonadi's + 1, so 0 can
  mean "don't check") guard against overwriting a change made meanwhile
  (ABORTED). The bridge's cache sees its own writes at once, and ignores
  late notifications about contacts it deleted (as the calendar cache
  does).
- **Turning CardDAV off** restarts the DAV resource instead of
  reconfiguring it (it keeps removed URLs, AKONADI_BUGS.md).

## Mail accounts

`AccountService.AddMailAccount` (phase 8) sets up what KMail's account
wizard would, without KMail. A mail account is three things, created and
removed together (`src/mailaccounts.cpp`):

- an **IMAP resource** (`akonadi_imap_resource`; the account, reading):
  server, port, `Safety` (SSL/STARTTLS/NONE), user, `Authentication`,
  `IntervalCheckTime`, all folders (`SubscriptionEnabled` off),
  `DisconnectedModeEnabled` off (headers are synced, bodies downloaded
  when a message is opened: the SD card), and `AccountIdentity`. Its
  password: keychain service `imap`, key = resource ID. The resource reads
  it only when it starts, before the bridge could store it, so the bridge
  also hands it over (D-Bus `setPassword`) and sets the resource online
  again (AKONADI_BUGS.md).
- an **SMTP server** (a `MailTransport::Transport`, file `mailtransports`;
  the mail dispatcher sends with it). Its password: keychain service
  `mailtransports`, key = transport ID; written by the bridge (so it knows
  it worked), `storePassword` on.
- an **identity** (`KIdentityManagementCore`, file `emailidentities`):
  sender name and address, and which SMTP server. Sending from an account
  (phase 7) uses its `AccountIdentity`, so these links are what make
  replies go out through the right server. The first identity with an
  address becomes the default (mail sent without an account).

Before creating anything both logins are tried (KIMAP: `PLAIN`, `AUTH=LOGIN`,
then the `LOGIN` command; KSMTP: its own choice of `PLAIN`/`LOGIN`/`CRAM-MD5`,
saving the method that actually succeeded):
UNAUTHENTICATED if a server refuses the password, UNAVAILABLE if it can't
be reached or TLS fails, FAILED_PRECONDITION if it offers no password
login. The image has the SASL plugins for LOGIN and CRAM-MD5
(`cyrus-sasl-login`, `-crammd5`; PLAIN comes with `cyrus-sasl`).

**Finding the servers** (`DiscoverMailSettings`, `src/maildiscovery.cpp`),
so the knob form is just address + password; everything runs at once and
the most trusted answer wins:

1. the domain's own autoconfig file (`autoconfig.<domain>`, then
   `<domain>/.well-known/autoconfig/`);
2. Thunderbird's provider database (ISPDB,
   `autoconfig.thunderbird.net/v1.1/<domain>`; `E39PIM_ISPDB_URL`
   overrides it, the tests use a `file://` directory);
3. the ISPDB entry of the domain's mail server (MX: custom domains hosted
   at Google, Fastmail, ...);
4. DNS SRV records (RFC 6186: `_imaps._tcp`, `_submission._tcp`, ...);
5. guesses (`imap.`/`mail.<domain>` on 993/143, `smtp.`/`mail.` on
   465/587) that accept a connection.

Autoconfig files list login methods; the first IMAP and SMTP servers that
take a password are used. **Browser logins (OAuth2)** aren't supported for
mail yet (TODO phase 8, Gmail: the IMAP resource keeps Gmail tokens in
KWallet, not in our keychain). When a provider lists OAuth2 (first, or
only: Fastmail's own file), `app_password_needed` tells the HMI to ask for
an app password, and `AddMailAccount` tries the password anyway; a server
that refuses it (Outlook.com) gets FAILED_PRECONDITION.

## Accounts and OAuth

Akonadi's account plugins ("resources", one process per account) normally
use desktop setup dialogs. The car has none, so the bridge sets them up.
What follows was checked in the KDE Gear 26.04.2 sources
(kdepim-runtime, libkgapi, qtkeychain) during phase 0.

The bridge creates a resource with `Akonadi::AgentInstanceCreateJob` and
sets its options through the D-Bus interface every resource exports on
`/Settings` (generated from its `.kcfg`, so names match the config file).
**Passwords and tokens are not in that interface**: resources read them from
the password store through QtKeychain, so the bridge writes them there
itself (same library, same store), in the resource's format, then restarts
the resource (resources cache passwords).

- **CalDAV** (Nextcloud, Fastmail, iCloud, ...): no browser needed; the
  first account type to support. `AddCalDavAccount(url, user, password)`:
  - D-Bus `org.kde.Akonadi.davGroupware.Settings`: `remoteUrls` (a list of
    `"<user>|CalDav|<url>"`; user `$default$` means `defaultUsername`),
    `defaultUsername`, `refreshInterval` (minutes, default 5),
    `displayName`.
  - Password: QtKeychain service `Passwords`, key
    `"<resource id>,$default$"` (e.g.
    `akonadi_davgroupware_resource_0,$default$`), text data
    (`resources/dav/resource/settings.cpp`).
- **Google**: needs an OAuth login in a browser. The car has none, so the
  user logs in **on a phone** (e39-rpi #46: `PhoneLoginScreen`,
  `PhoneLoginRelay`): the HMI shows a QR code for a page it serves on the
  car's network (port 8095), one random link per login.
  - How libkgapi logs in (`FullAuthenticationJob`): it listens on
    `127.0.0.1:<random port>`, builds the Google login URL with
    `redirect_uri=http://127.0.0.1:<port>` and opens it with
    `QDesktopServices::openUrl`. No embedded web view.
  - But the resource has **no D-Bus call to start a login**. The first login
    happens in its desktop setup dialog; later ones (refresh token revoked)
    through a desktop notification with a "Log in" button. Expired access
    tokens are refreshed without the user.
  - So **the bridge runs the login itself**: it links libkgapi, runs
    `KGAPI2::AuthJob` with the resource's OAuth client ID/secret and scopes,
    and catches the URL with `QDesktopServices::setUrlHandler` (the bridge is
    a `QGuiApplication` on the `offscreen` platform). Flow:
    1. `AddGoogleAccount` (or `StartLogin` when an account says
       `needs_login`) creates the resource if needed and starts the
       `AuthJob`.
    2. The bridge sends the URL on `AuthService.WatchAuthRequests`; the HMI
       shows the QR code, and the user opens the login on their phone.
    3. Google redirects to `http://127.0.0.1:<port>/`: on the phone that's
       the phone itself, so the page doesn't load. The user copies its
       address and pastes it on the HMI's page; the HMI checks it belongs
       to this login and hands it to the bridge's listener on the Pi
       (`finishLogin`). The container uses the host network, so the HMI
       reaches the listener on 127.0.0.1.
    4. The bridge stores the account in the password store the way the
       resource does: QtKeychain service `Akonadi Google`, key = the Google
       account's e-mail, binary data = a `QDataStream` of
       `QMap<QString,QString>{accessToken, refreshToken, scopes}` (scopes
       comma-separated) (`resources/google-groupware/googlesettings.cpp`).
    5. It sets the resource's `Account` (the e-mail), `Calendars` and
       `TaskLists` over D-Bus (`/Settings`), calls `reconfigure()` so the
       resource reloads them, and sends `AuthFinished`.
  - **Why KDE's Google OAuth client ID/secret are in `src/googlelogin.h`**:
    `GoogleLogins::ClientId` and `GoogleLogins::ClientSecret` are copied
    verbatim from KDE's public `kdepim-runtime` source
    (`resources/google-groupware/googlesettings.cpp`), along with the scopes
    and QtKeychain binary format. Google OAuth 2.0 treats installed/desktop
    app client secrets as public identifiers (not confidential secrets), and
    Google binds every refresh token to the `client_id` that issued it:
    because `akonadi_google_resource` refreshes expired access tokens itself
    using the credentials compiled into it, the bridge's `AuthJob` **must**
    use those exact same credentials (unless you also rebuild
    `kdepim-runtime` with your own Google Cloud OAuth app, in which case set
    `E39PIM_GOOGLE_CLIENT_ID` and `E39PIM_GOOGLE_CLIENT_SECRET`). Expect
    automated secret scanners (such as GitHub Secret Scanning) to flag
    `ClientSecret`—it is KDE's public desktop client credential, not a
    private key or user token. Tests check these values, and they're part of
    the KDE upgrade routine (TODO "Later").
  - As a fallback, `xdg-open` in the container is a shim that sends any URL
    a resource opens to the bridge (`AuthRequest` without an account), so
    nothing silently fails to open.
  - The login happens in the phone's own browser, so Google's block on
    embedded web views doesn't apply. Google's short-code login
    (google.com/device) can't replace it: it doesn't allow calendar,
    contacts or mail scopes.
  - Gmail's **mail** (IMAP) still needs an app password; a browser login
    for it is #5.
- **Exchange (EWS)**: out of scope; its resource is the one that embeds
  QtWebEngine for OAuth (`resources/ews/ewsclient/auth/ewsoauth.cpp`).
- **Password store**: see "Password store" below.

What phase 5 found out on the way (all in `tests/accounts_test.cpp`):

- **DAV settings version.** A new DAV resource has `settingsVersion` 1; on
  its next start it would "upgrade" the URLs and set `defaultUsername` to
  `$default$`. The bridge sets `settingsVersion` to 3 (the current format).
- **The login is checked first.** `AddCalDavAccount` sends one PROPFIND with
  the user name and password: UNAUTHENTICATED if refused, UNAVAILABLE if
  the server can't be reached, before anything is created. The resource's
  own message for a refused login is useless ("HTTP error (0)").
- **No password dialog.** On a 401, KIO asks `kpasswdserver` for a
  password (a dialog). It isn't installed, but its D-Bus activation file
  is, and the request then hangs for minutes. The image deletes
  `org.kde.kpasswdserver6.service`, so it fails at once.
- **Errors don't make accounts BROKEN.** The DAV resource reports a failed
  sync as an error and goes back to Idle. `Account.last_error` keeps the
  last error until a sync goes through without one.
- **Restarts are ignored while a resource is busy** (`akonadi_control`'s
  `restartWhenIdle()` drops them). `restartResource()` waits, aborts the
  task if needed, and checks the process came back. Needed after changing a
  DAV password, which the resource caches. The Google resource doesn't
  need a restart: `reconfigure()` makes it read its account again.
- **Google: only listed calendars sync.** The resource syncs the calendars
  and task lists in its `Calendars`/`TaskLists` settings (chosen in its
  setup dialog). After a login the bridge lists them with libkgapi and
  subscribes to all.
- **Google names itself** "Google Groupware (<e-mail>)" (or "(Not
  configured)") whenever it loads its settings, so
  `AddGoogleAccountRequest.name` isn't used.
- **Names are set once the agent is on D-Bus**: the agent stores its name;
  set earlier, it only lasted until the agent restarted.
- **Pages without a login**: `container/xdg-open` (first in `PATH`) sends
  any http(s) URL something in the container opens to the bridge
  (`ca.stefanm.e39pim` `/AuthRequests` `OpenUrl` on D-Bus), shown as an
  `AuthRequest` without an account.
- **Time zones without transitions** (America/Regina, Phoenix, Tokyo, fixed
  offsets): Qt reports no transitions before 1970, and KCalendarCore then
  writes a VTIMEZONE with no STANDARD/DAYLIGHT, which RFC 5545 doesn't
  allow; Radicale refuses such events. The image carries a patched
  KCalendarCore (see "Patched libraries"). Google accounts aren't
  affected (libkgapi sends JSON).

### Password store

Resources keep passwords and tokens in the password store through
QtKeychain, so the bridge writes them there in their format
(`src/secrets.cpp`).

- **Backend: gnome-keyring through libsecret** (`QTKEYCHAIN_BACKEND=libsecret`,
  set in the image). QtKeychain would otherwise guess from the desktop
  session, and there is none.
- **An unencrypted keyring.** Nobody is there to type a password when the
  car starts, and gnome-keyring prompts (a GUI) to create or unlock an
  encrypted one. `container/keyring-init.sh` (run by the entrypoint)
  creates `$XDG_DATA_HOME/keyrings/login.keyring` in gnome-keyring's
  plaintext format if it's missing, and makes it the default collection.
  The passwords are then as safe as the rest of `/data` (Akonadi's copies
  of the calendars are there too).
- **Started by D-Bus**: `gnome-keyring-daemon --components=secrets` is
  D-Bus-activated on first use; nothing starts it explicitly.
- **Not as root**: gnome-keyring-daemon refuses to run as root in a
  container (it can't drop capabilities). The image runs as `pim`;
  `scripts/test.sh` runs the tests as the host user (`--userns keep-id`).
- KWallet (installed anyway, a kdepim-runtime dependency) was the
  alternative; it also prompts to create its wallet.

### Patched libraries (KCalendarCore, KIMAP)

The image replaces two of Alpine's libraries with the same releases built
from KDE's tarballs plus `container/patches/<library>-*.patch`
(Containerfile stages `kcalendarcore` and `kimap`). Same version, so same
ABI; each stage stops the build if Alpine's version changes (update
`KCALENDARCORE_VERSION`/`KIMAP_VERSION` and the `_SHA256`, check whether
the patches are still needed). Details in `AKONADI_BUGS.md`; none are
reported upstream yet.

- `kcalendarcore-vtimezone-without-transitions.patch`: a VTIMEZONE with one
  STANDARD (the zone's fixed offset, from 1970) when there are no
  transitions to write. `tests/vtimezone_test.cpp` fails without it.
- `kimap-fetch-fixes.patch` (`libKPim6IMAP`, used by the IMAP resource):
  unsolicited FETCH responses (a server reporting flag changes while the
  resource fetches) are no longer taken for results, which lost a folder's
  mail with Dovecot; fetched headers are converted to LF (subjects ended
  in a CR). `tests/mailaccounts_test.cpp` fails without it.

## Packaging

**Production: a podman container on the Pi.** The image holds Akonadi, the
account plugins, the password store, a D-Bus daemon and the bridge.

**Base image: `alpine:3.24`** (chosen in phase 0, 2026-11-12). Both
architectures (x86_64, aarch64) have every package we need, at the same
versions:

| | Alpine 3.24 (chosen) | Debian 13 trixie |
| --- | --- | --- |
| KDE Gear (akonadi, kdepim-runtime, libkgapi) | 26.04.2 | 24.12.3 |
| KDE Frameworks (kcalendarcore, kwallet) | 6.26.0 | 6.13.0 |
| Qt | 6.11.1 | 6.8.2 |
| gRPC C++ / protobuf | 1.78.1 / 31.1 | 1.51.1 / 3.21 |

Alpine is much more current (postmarketOS uses these packages for Plasma
Mobile on ARM phones) and smaller per package. Debian is the fallback if musl
causes trouble.

- Upgrading KDE = changing the base image tag (`alpine:3.25`, ...) and
  rebuilding.
- **Disk:** `akonadi` + `kdepim-runtime` pull in 363 packages, ~1.5 GB of
  `/usr`. kdepim-runtime depends on QtWebEngine (for EWS) and the mail
  libraries, and `akonadi_google_resource` links QtWebEngine through
  `KPim6WebEngineViewer` even though its login doesn't use it. Fine for a
  start on a big SD card; to shrink it later, build kdepim-runtime in the
  image with only the resources we use (TODO "Later").
- Podman, not Docker: no background daemon (Docker's cost ~60–100 MB RAM).
- **On the device** (e39-rpi-yocto, `layers/meta-e39rpi-pim`; its README
  has the details):
  - podman 5 (crun, netavark) from `meta-virtualization`;
  - the image ships as an OCI archive (`E39PIM_CONTAINER_ARCHIVE` in
    `local.conf`; a plain `.oci.tar`: its layers are gzip-compressed
    already) and is loaded into podman on first boot and after an update
    (`e39pim-image-load`). That took 12–14 min in qemuarm64; the HMI shows
    "First-boot setup / Calendars & mail: about N min left" meanwhile;
  - `e39pim.timer` starts the container 30 s after boot, below the HMI
    (`CPUWeight`/`IOWeight` 20, `MemoryHigh` 500M, `MemoryMax` 800M), with
    the host network, the host's time zone, and logs in the journal
    (`journalctl -u e39pim`); a clean stop gives Akonadi time to close
    SQLite;
  - persistent state (Akonadi database and file store, resource config,
    secrets) is `/var/lib/e39pim`, the container's `/data`, so the image
    can be replaced;
  - **the container runs in its own user namespace**: its uids 0–65535 are
    host uids 1000000 and up, so `pim` (uid 1000 in the image) is the
    host's system user `e39pim` (1001000), which owns `/var/lib/e39pim`. Not
    host uid 1000, which is the HMI's user `hmi`, and its root isn't
    root. If `pim`'s uid in the Containerfile changes, change
    `E39PIM_CONTAINER_UID` in `e39pim.bb` too.
- **Building the arm64 image** (for the Pi and qemuarm64) on an x86-64
  laptop: `scripts/build-container.sh --platform linux/arm64` with QEMU user
  emulation (`qemu-user-static` + binfmt). Everything runs emulated:
  about an hour. Then
  `podman save --format oci-archive -o e39pim-<version>-arm64.oci.tar e39pim:<version>`.
  - Build from a clean checkout: the bridge reports `git describe` of it.
  - podman's image store is shared: an arm64 build pulls the arm64
    `alpine:3.24` under the same tag an amd64 build uses, and the two
    can swap it under each other. Pin the base by digest for the arm64
    build (`--build-arg ALPINE=docker.io/library/alpine@sha256:...`).
  - Put podman's `TMPDIR` on a big disk (`/var/tmp` filled up once), and
    remove the untagged images builds leave behind (`podman image prune`,
    when no other build is running).

**Development: the same container on the laptop** (x86-64), with the HMI
running from the IDE and connecting to `localhost:50052`.

**Later, maybe: native Yocto recipes** (`meta-qt6` + KDE's
`yocto-meta-kf6` + our own recipes for Akonadi, kdepim-runtime, ...). The
bridge and the HMI wouldn't change, only how they're shipped.

### Akonadi configuration in the container

- **SQLite database backend**, not MariaDB: saves ~100–200 MB of RAM and
  copes better with the car cutting power. Akonadi 26.04 already defaults to
  SQLite; the image still sets it explicitly in `akonadiserverrc`
  (`[%General] Driver=QSQLITE`) so a packaging change can't switch it.
  Akonadi opens SQLite in WAL mode with `synchronous=NORMAL`: a power cut
  can lose the last transactions (re-fetched by the next sync) but doesn't
  corrupt the database.
- **Only the agents we use.** Akonadi starts every agent installed under
  `/usr/share/akonadi/agents/`. Alpine's packages install 22 (mail, Kolab,
  EWS, Open-Xchange, indexing, new-mail notifier, ...). The image keeps
  `davgroupwareresource`, `googleresource`, `icalresource` (tests),
  `imapresource`, `maildirresource` (local folders: the outbox),
  `maildispatcheragent` (sends mail) and `migrationagent`, and deletes the
  rest.
- No search indexing (`akonadiindexingagent` deleted).
- **No default resources.** On its first start Akonadi creates a local
  calendar, address book and birthdays calendar from
  `/usr/share/akonadi/firstrun/`; the image deletes that directory, since
  accounts are made by the bridge. (The first-run code runs in the first
  Akonadi client to connect, i.e. the bridge.)
- Resources are Qt GUI programs; with no display they run on Qt's
  `offscreen` platform (`QT_QPA_PLATFORM=offscreen`).
- Akonadi's `akonaditest` (runs an isolated Akonadi for tests) is in
  Alpine's `akonadi` package.

## Resource estimates (Raspberry Pi 4)

Estimates until TODO phase 6 measures on the Pi. Measure the same way as the
HMI (`e39-rpi-yocto`'s `README.md`, "Memory usage").

**Measured in qemuarm64** (2026-11-14, arm64 image `5e00b54`, idle, no
accounts): the container's cgroup (`e39pim.service`) used 152 MB, of which
~50 MB anonymous memory and ~96 MB file cache (reclaimable); peak 154 MB.
Well under the unit's `MemoryHigh` (500M). Still to measure on the Pi,
with accounts and during a first sync.

**Measured on the laptop** (x86_64, phase 1, 2026-11-12, idle, no accounts
yet). PSS splits shared pages (Qt, KDE libraries) between the processes that
use them, so these add up to the real total; RSS counts shared libraries in
full for each process (56–76 MB each here) and overstates it.

| Process | PSS | Private |
| --- | --- | --- |
| `e39pim-bridge` (gRPC, abseil, protobuf, Qt) | 36 MB | 21 MB |
| `akonadiserver` (SQLite) | 32 MB | 16 MB |
| `akonadi_migration_agent` | 28 MB | 11 MB |
| `akonadi_control` | 20 MB | 8 MB |
| dbus-daemon, tini, entrypoint | ~2 MB | |
| **Total, no accounts** | **~118 MB** | |

Phase 2 (same machine, with the test calendar): `akonadi_ical_resource`
27 MB, the bridge 41 MB (KCalendarCore/KCalUtils loaded, 15 incidences
cached); total ~143 MB with one account plugin.

Estimates for the rest:

| Process | PSS |
| --- | --- |
| Account plugin (resource), per account | 20–40 MB each (iCal: 27 MB measured) |
| Bridge's event cache (a few thousand events) | +5–10 MB |
| Password store (gnome-keyring), podman's `conmon` | 5–10 MB |
| **Total, 1–2 accounts** | **~150–210 MB** |
| Untrimmed (MariaDB, default agents) | 300–450 MB |

So the first estimate (110–180 MB) was a bit low. Ways to save:
`akonadi_migration_agent` (~28 MB) only migrates data from older KDE
versions, which a fresh install has none of; TODO phase 6 checks whether it
can go. `akonadi_google_resource` links QtWebEngine (see "Packaging"), so it
may cost more than other resources. On top of the HMI's ~425 MB in use when
idle that's ~600 MB: comfortable on a 2 GB Pi; on 1 GB, also cap the HMI
heap (`-Xmx256m`).

CPU (Cortex-A72):

- Idle: ~0%. Each account checks its server every N minutes, ~0.1–0.5 s of
  CPU per check.
- An HMI query (a week of events, repeats expanded): ~10–50 ms.
- Startup: a few seconds of CPU spread over the processes; started after
  the HMI so boot isn't slower.
- First full sync: ~1–3 minutes of one core for a few thousand events; after
  that only changes are fetched.

## Development

Needs podman. Everything builds and runs in containers; nothing KDE is
installed on the laptop.

```sh
scripts/build-container.sh          # build e39pim:dev (Akonadi + bridge), ~1.5 GB
scripts/run-dev.sh                  # run it in the foreground; Ctrl-C stops it cleanly
scripts/run-dev.sh --detach         # ... in the background: podman logs -f e39pim-dev
scripts/run-dev.sh --test-calendar  # ... with testdata/calendar.ics as "Test calendar"
podman stop e39pim-dev              # stop (bridge, then Akonadi, then D-Bus; ~6 s)
scripts/test.sh                     # build and run the tests (in a container)
```

`--test-calendar` copies `testdata/calendar.ics` to
`~/.local/share/e39pim-dev/testdata/` on every start and passes it to the
bridge (`--test-calendar /data/testdata/calendar.ics`), which creates an
iCal file resource for it, or reuses the one from last time. The resource
watches the file: edit the copy and the bridge sees the change.
`run-dev.sh` gives the container the host's time zone (`--tz local`), so
"the bridge's zone" is yours, as it will be the Pi's on the Pi.

The bridge serves gRPC on `localhost:50052` (host network, as on the Pi)
with server reflection on, so grpcurl needs no `.proto` files:

```sh
GRPCURL="podman run --rm --network host docker.io/fullstorydev/grpcurl:latest"
$GRPCURL -plaintext localhost:50052 list
$GRPCURL -plaintext localhost:50052 e39pim.v1.StatusService/GetStatus
$GRPCURL -plaintext localhost:50052 e39pim.v1.StatusService/WatchStatus
$GRPCURL -plaintext localhost:50052 e39pim.v1.CalendarService/ListCalendars
$GRPCURL -plaintext -d '{"start":"2026-11-16T07:00:00Z","end":"2026-11-23T07:00:00Z","time_zone":"America/Phoenix"}' \
    localhost:50052 e39pim.v1.CalendarService/ListEvents
$GRPCURL -plaintext -d '{"event_id":"10"}' localhost:50052 e39pim.v1.CalendarService/GetEvent  # an event_id from ListEvents
$GRPCURL -plaintext localhost:50052 e39pim.v1.CalendarService/WatchChanges
```

Data (Akonadi's database, account settings) persists in
`~/.local/share/e39pim-dev` (the container's `/data`), owned by you on the
host; delete it to start over.

For a faster compile/fix loop than rebuilding the image, use
`scripts/test.sh`: it compiles with the source mounted (output in
`build-test/`, git-ignored, reused between runs) and runs the tests.

### Tests

`scripts/test.sh` builds the Containerfile's `test` stage (build tools +
Akonadi + the resources + patched `kcalendarcore`/`kimap` + gnome-keyring +
Radicale + Dovecot + aiosmtpd + Cyrus SASL plugins + libphonenumber) and runs
CMake and ctest in it with the source mounted, under `dbus-run-session`, as the
host user. Extra arguments go to ctest (`scripts/test.sh -R occurrences`).

- `tests/occurrences_test.cpp`: the expansion (`src/occurrences.cpp`)
  straight from `testdata/calendar.ics`, without Akonadi: the week's
  occurrences in order with their UTC times, a repeat starting before the
  range, EXDATE, a moved occurrence, floating times in two zones, all-day
  range boundaries.
- `tests/calendarservice_test.cpp` (ctest name
  `akonadi-sqlite-calendarservice_test`): runs under `akonaditest`, which
  starts an isolated Akonadi (environment: `tests/unittestenv/`). The test
  creates an iCal resource on a copy of `testdata/calendar.ics` the way the
  bridge does, starts the real gRPC server on a free port and calls it:
  `ListCalendars`, `ListEvents` (and its errors), `GetEvent` (details, an
  exception, a series time, EXDATE / unknown IDs), `WatchChanges` (an event
  moved through Akonadi gives one notice with the old and new times). The
  blocking gRPC calls run on another thread while the test's main thread
  runs the Qt event loop the bridge answers on.
- `tests/incidenceedit_test.cpp`: API fields → KCalendarCore without
  Akonadi: field masks, timed/all-day times and zones, RRULEs, validation,
  to-do due dates, completing (also repeating) to-dos, EXDATE.
- `tests/writes_test.cpp` (`akonadi-sqlite-writes_test`): writes over gRPC
  against an isolated Akonadi, in order: create timed/all-day events and
  their errors, update a whole event (and a stale revision → ABORTED),
  change one occurrence twice, delete single occurrences (also a moved
  one) and a whole series, to-dos (list order, create, update, complete,
  delete). `tests/testbridge.h` sets up the bridge for such tests.
- `tests/accounts_test.cpp` (`akonadi-sqlite-accounts_test`): the password
  store; `ListAccounts`/`WatchAccounts`/`SetAccountOnline`; CalDAV accounts
  against a Radicale the test starts (the calendar shows up, an event
  reaches the server, also in America/Regina; settings survive a restart;
  a refused login and an unreachable server are refused up front; a
  password changed on the server shows in `last_error` until fixed;
  removing deletes the password); Google logins without Google (the login
  page's URL, a refused login redirect, cancelling, a new login replacing
  one); the stored Google account read back by the resource; `xdg-open`.
- `tests/vtimezone_test.cpp`: the VTIMEZONEs KCalendarCore writes (checks
  the patched library is in use).
- `tests/mailtext_test.cpp`: MIME → text without Akonadi, on
  `testdata/mail/eml/` (plain, HTML-only, alternative, attachment,
  ISO-8859-1, forwarded message), and address checks.
- `tests/mail_test.cpp` (`akonadi-sqlite-mail_test`): a maildir account
  built from those messages: folders (order, roles, counts), paging,
  `GetMessage` (text, attachments, marking read), flags, moving, trash
  (and deleting from it), search, new-mail notices, sending (no account
  set up; a reply with Bcc; a forward) through an SMTP server the test
  starts (aiosmtpd), the copy in the sent folder, replied/forwarded flags,
  "Local Folders" not an account.
- `tests/contacts_test.cpp`: `testdata/contacts.vcf` (accents, a company
  without a person, an e-mail-only contact, numbers written different
  ways, a photo) through KContacts → contacts.proto; sorting, search,
  phone-number normalisation and matching.
- `tests/contactservice_test.cpp` (`akonadi-sqlite-contactservice_test`):
  a vCard file resource with that file: address books, pages, details,
  search, caller lookup (exact, weak, none), photos (scaled), change
  notices; creating, editing (only the masked fields; the picture kept;
  stale revisions refused), deleting, a read-only address book.
  `tests/accounts_test.cpp` `calDavContacts`: CardDAV against Radicale,
  turned on and off, a contact made in the car reaching the server.
- `tests/maildiscovery_test.cpp`: autoconfig files (ISPDB format):
  password vs. OAuth2 servers, placeholders, incomplete files.
- `tests/mailaccounts_test.cpp` (`akonadi-sqlite-mailaccounts_test`): mail
  accounts against a Dovecot (IMAP, run by the test as the test user, no
  TLS) and an SMTP server that wants a login (`tests/smtp_auth_server.py`),
  with a `file://` ISPDB: discovery, refused logins (IMAP, SMTP),
  unreachable servers, OAuth2-only, adding (identity, transport,
  passwords), the first sync (folders with SPECIAL-USE roles, headers,
  bodies from the server), sending through the account's SMTP login with
  the copy in its Sent folder on the server, removing everything.

- `tests/readonly_cli_test.cpp`: `parseBoolEnv()`, CLI `--read-only`,
  `E39PIM_READ_ONLY`, `--listen-readonly` / `E39PIM_GRPC_BIND_READONLY`,
  `BridgeStatus.read_only`, and all 22 mutation RPCs returning
  `FAILED_PRECONDITION` without Akonadi running.
- `tests/readonly_test.cpp` (`akonadi-sqlite-readonly_test`): read-only mode
  against an isolated Akonadi with writable calendar, address book and maildir
  accounts: read & watch RPCs succeed, `read_only = true` is reported on
  `BridgeStatus`, `Calendar`, `EventOccurrence`, `Event`, `Todo`, `AddressBook`
  and `MailFolder`, `GetMessage`/`GetMessageHtml` with `mark_seen = true` leave
  messages unread, and all 22 mutation RPCs are refused with
  `FAILED_PRECONDITION`.

`testdata/README.md` lists what's in the calendar. Its time zones (Phoenix,
Tokyo) have had the same rules for decades, so tzdata updates don't break
the tests: America/Edmonton was used first, until tzdata 2026f put Alberta
on permanent UTC-6.

### How the container runs

- `tini` is PID 1 (reaps the processes Akonadi starts), then
  `container/entrypoint.sh`: starts a private D-Bus session bus (socket
  path in `$XDG_RUNTIME_DIR`, not an abstract socket, which the host network
  would share with the host), then `e39pim-bridge`.
- The bridge starts Akonadi (`Akonadi::ServerManager::start()`) and starts
  it again 5 s after it stops on its own; `--no-start-akonadi` turns that
  off. Options: `--listen host:port` / `$E39PIM_GRPC_BIND` (default
  `127.0.0.1:50052`), `--read-only` / `$E39PIM_READ_ONLY` (`1`/`true`/`yes`
  blocks all mutation RPCs with `FAILED_PRECONDITION`, prevents
  `GetMessage`/`GetMessageHtml` from marking messages seen, and reports
  `read_only = true` on `BridgeStatus` and collection/item responses), and
  `--listen-readonly host:port` / `$E39PIM_GRPC_BIND_READONLY` (an optional
  second gRPC listener that always serves in read-only mode alongside the
  primary listener).
- On SIGTERM: the bridge stops gRPC (open streams get 2 s, then are
  cancelled) and exits; the entrypoint then runs `akonadictl stop`, waits
  for Akonadi to exit, and stops D-Bus.
- Logs go to stderr, one line per message: `I e39pim.status: ...` (level
  letter, Qt logging category). Akonadi's and the resources' logs are mixed
  in. More detail: `-e QT_LOGGING_RULES='e39pim.*=true'`.

### Bridge code (`src/`)

- gRPC's callback API calls service methods on gRPC threads; Akonadi may
  only be used on the Qt thread. `src/qtcall.h` hands each call over:
  `onQt()` for unary calls (finished later, e.g. when an Akonadi job ends),
  `startStream()` + `StreamWriter` for `Watch*` streams (queueing or
  keeping only the newest message). Service methods do nothing else.
- `QCoreApplication::setQuitLockEnabled(false)`: Akonadi jobs (KJobs) hold
  a `QEventLoopLocker`, and with the quit lock on, the app quits when the
  last job finishes.
- gRPC shutdown waits for every call to finish, and calls finish on the Qt
  thread, so `GrpcServer::shutdown()` runs it on a thread of its own while
  the event loop keeps going.
- Mail: `src/mailstore.cpp` (folders, header cache, notices),
  `src/mailservice.cpp` (MailService, sending, the mail filter agent
  stand-in), `src/mailtext.cpp` (MIME → text).
- Contacts: `src/contactstore.cpp` (cache, monitor, phone index),
  `src/contactservice.cpp` (ContactService), `src/contacts.cpp`
  (KContacts → contacts.proto, search), `src/phonenumbers.cpp`
  (libphonenumber).
- Mail accounts: `src/mailaccounts.cpp` (IMAP/SMTP login checks, SMTP
  transport and identity, the IMAP resource's settings and password),
  `src/maildiscovery.cpp` (finding the servers).
- Accounts: `src/accountservice.cpp` (AccountService),
  `src/authservice.cpp` (AuthService: pages to show, the QDesktopServices
  URL handler and `OpenUrl` on D-Bus), `src/googlelogin.cpp` (libkgapi's
  `AuthJob`, then storing the account as the resource does),
  `src/secrets.cpp` (QtKeychain, the resources' formats).
- `src/resources.cpp` creates resources and sets their options over D-Bus
  (`/Settings`, `setX(...)`, `save()`, then `reconfigure()`), like
  Akonadi's own first-run code. Two waits: for the new agent's D-Bus service
  (it registers a little after creation), and, before looking for existing
  resources, for `AgentManager` to know all of `akonadi_control`'s
  instances (right after Akonadi starts it knows the types but not yet the
  instances; looking then created duplicates).
- Akonadi details that cost time: an item fetched by ID has a placeholder
  parent collection (ID -3) unless the fetch scope asks for the parent
  (`setAncestorRetrieval(Parent)`); `mutable_*()` on a protobuf message sets
  the field, so all-day events must not touch `start`/`end`.

## Security

This bridge is built for a dedicated, single-user embedded head unit, not a
multi-user host or a network-facing server:

- **gRPC is plaintext and unauthenticated** (with server reflection enabled).
  Keep `--listen` / `E39PIM_GRPC_BIND` on loopback (`127.0.0.1:50052`, the
  default, or `[::1]`). Binding to a non-loopback address exposes full
  read/write access to mail, contacts, calendars and account setup to the
  network; the bridge logs a warning if started that way.
- **Unencrypted password store**: `container/keyring-init.sh` initializes an
  unencrypted `gnome-keyring` file (`login.keyring`) under `/data/share/keyrings`
  so headless boots don't prompt for a password. Account passwords and OAuth
  tokens on disk are protected only by filesystem permissions on the `/data`
  volume (mode `0700` on the device).
- **Use HTTPS/TLS for real accounts**: `http://` CalDAV URLs and
  `MAIL_SECURITY_NONE` are accepted for local test servers, not for real
  accounts over untrusted networks. The CalDAV login check only follows
  same-origin redirects so `Authorization` headers aren't forwarded off-host.
- **Google OAuth client credentials**: `src/googlelogin.h` embeds KDE PIM's
  public desktop OAuth `ClientId` and `ClientSecret` (from upstream
  `kdepim-runtime`) so tokens obtained by the bridge can be refreshed by
  `akonadi_google_resource`. These are public installed-app credentials, not
  private keys or user tokens (see "Accounts and OAuth" above; overridable
  via `E39PIM_GOOGLE_CLIENT_ID` / `E39PIM_GOOGLE_CLIENT_SECRET`).

## License

This repository's source code is licensed under the Mozilla Public License
2.0 — see [`LICENSE`](LICENSE).

### Third-party libraries and container patches

- The bridge links Qt 6, KDE Frameworks 6, KDE PIM / Akonadi, QtKeychain,
  gRPC, protobuf, and libphonenumber (MPL-2.0 Section 3.3 is compatible with
  LGPLv2.1+/GPLv2+ secondary licenses, BSD, and Apache-2.0).
- `container/patches/` contains patches applied during container builds to
  two KDE libraries licensed under **LGPL-2.0-or-later** (`kcalendarcore` and
  `kimap`; see "Patched libraries" above and [`AKONADI_BUGS.md`](AKONADI_BUGS.md)).
  If you redistribute built container images publicly (e.g. via GitHub
  Releases or a container registry), keeping these patches and the
  `container/Containerfile` build recipe publicly available alongside the
  image covers the corresponding-source requirements for those patched
  libraries. Both patches are candidates to submit upstream to KDE once
  verified against upstream `master`.
