# Akonadi and KDE PIM: bugs and pitfalls found

Problems in Akonadi, kdepim-runtime and the KDE libraries the bridge uses,
found while building it (KDE Gear 26.04.2, Frameworks 6.26, Qt 6.11.1, on
Alpine 3.24). For each: what happens, how it showed, what the bridge does
about it, and whether it's reported upstream (none are yet).

Some are real bugs, some are behaviour that's documented badly or not at
all; both cost time. Check them again after a KDE upgrade (the bridge's
tests cover most): a fix upstream may make a workaround unnecessary, or a
change may break it.

## Akonadi core (akonadi)

### Restarts of a busy agent are dropped

- **What:** `AgentInstance::restart()` → `akonadi_control`'s
  `AgentProcessInstance::restartWhenIdle()` does nothing while the agent's
  status is Running, and doesn't remember to restart it later. No error
  either.
- **Seen:** after storing a changed CalDAV password, the DAV resource was
  retrying its failed sync, so the restart was ignored and it kept using
  the old (cached) password (`tests/accounts_test.cpp`,
  `calDavPasswordChanged`).
- **Bridge:** `restartResource()` (`src/resources.cpp`) waits until the
  agent isn't Running, aborts its task after 5 s, restarts it and checks
  the agent's D-Bus service went away and came back.
- **Upstream:** not reported. A fix: queue the restart until the agent is
  idle (the name says "when idle").

### The Monitor doesn't report moves or statistics for collections watched by mime type

- **What:** an `Akonadi::Monitor` with only `setMimeTypeMonitored()`
  delivers item added/changed/removed notifications, but not item moves
  (`itemMoved`/`itemsMoved`) or `collectionStatisticsChanged`.
- **Seen:** a message moved through the bridge stayed in its old folder's
  list; unread counts didn't change after marking a message read; the
  mail dispatcher's move from the outbox to the sent folder (= sent)
  wasn't noticed (`tests/mail_test.cpp`).
- **Bridge:** `MailStore` also calls `setCollectionMonitored()` for every
  mail folder (and for the outbox as soon as it appears), and re-reads
  folder statistics itself after changes.
- **Upstream:** not reported. Possibly intended (moves/statistics are
  collection-scoped), but the docs don't say so.

### The Monitor doesn't report new collections when watching by mime type

- **What:** an `Akonadi::Monitor` watching `message/rfc822` by mime type
  (plus the existing folders by collection) got no `collectionAdded` for
  the folders a new IMAP account created on its first sync.
- **Seen:** `tests/mailaccounts_test.cpp`: the IMAP resource synced INBOX,
  Sent, Drafts, Trash and the inbox's mail (its debug log), but the
  bridge's folder list, loaded once before that, stayed without them.
  Phase 7's maildir test didn't notice: its account had synced before the
  first folder load.
- **Bridge:** `MailStore` also watches every mail-capable resource
  (`setResourceMonitored`; existing ones and `AgentManager::instanceAdded`).
- **Upstream:** not reported; check whether it's intended (the server's
  subscriber filter for collection notifications).

### Monitored by type and by collection: notifications come twice

- **What:** with both kinds of monitoring (above), the same item-added
  notification can be delivered twice.
- **Bridge:** handlers are idempotent; new-mail counting remembers item
  IDs.
- **Upstream:** not reported.

### `AgentInstance::setName()` before the agent is up is lost

- **What:** setting a new instance's name right after
  `AgentInstanceCreateJob` finishes, before the agent's process has
  registered on D-Bus, shows the name in `AgentManager` until the agent
  restarts, then it's back to the default ("DAV groupware resource").
- **Bridge:** `createResource()` sets the name after the agent is on
  D-Bus.
- **Upstream:** not reported.

### Resources report Idle in the middle of their first sync

- **What:** a resource's status goes Idle between syncing its folder list
  and syncing the folders' items (seen with the maildir resource), so
  "idle" doesn't mean "synced".
- **Bridge:** new-mail detection doesn't use resource status; a folder's
  arrivals count as new once it has been quiet for 30 s.
- **Upstream:** behaviour, not a bug as such; worth knowing.

### Sending back a fetched item can undo the resource's changes

- **What:** `ItemModifyJob` on an item fetched earlier sends its remote ID
  too. The maildir resource renames a message's file (and changes its
  remote ID) when its flags change; modifying the item again with the old
  remote ID fails: "Failed to change the flags for the mail. Cannot locate
  mail file ...:2,S".
- **Bridge:** flag changes are sent on a fresh `Item(id)` with only the
  flags set.
- **Upstream:** API pitfall, not reported.

## kdepim-runtime

### DAV resource: a new instance "upgrades" its settings wrongly

- **What:** a new DAV resource starts at `settingsVersion` 1. Settings
  written for the current format (URLs as `$default$|CalDav|<url>`) are
  then run through `Settings::updateToV2()` on the next start, which sets
  `defaultUsername` to `$default$` (`resources/dav/resource/settings.cpp`).
- **Bridge:** sets `settingsVersion` to 3 along with the other settings.
- **Upstream:** not reported. A new instance should start at the current
  version.

### DAV resource: removed URLs come back when it reloads its settings

- **What:** `Settings::reloadConfig()` (`resources/dav/resource/
  settings.cpp`, run on `reconfigure()`) re-reads `remoteUrls` and adds
  each URL to its in-memory list (`buildUrlsList()`) without clearing it
  first, then writes that list back (`updateRemoteUrls()`). A URL removed
  from the settings (CardDAV, to stop syncing contacts) is still in
  memory, so it comes back and keeps syncing.
- **Seen:** `tests/accounts_test.cpp` `calDavContacts`: contacts turned
  off, the address book stayed; `remoteUrls` read back over D-Bus still had
  the CardDAV entry.
- **Bridge:** `SetContactsEnabled` saves the new URLs and restarts the
  resource instead of reconfiguring it (`configureResourceAndRestart()`);
  the new process builds its list from the file.
- **Upstream:** not reported. Fix: clear `mUrls` in `buildUrlsList()`.

### DAV resource: a refused login is "HTTP error (0)", after a long wait

- **What:** on a 401 the KIO HTTP worker asks `kpasswdserver` (a password
  dialog) for credentials. In the container it isn't installed, but its
  D-Bus activation file is (`org.kde.kpasswdserver6.service`, starting
  `kiod6`, which then never registers the name), so the request waits for
  the activation timeout; the sync then fails with "There was a problem
  with the request. HTTP error (0)." instead of saying the password was
  wrong.
- **Bridge / image:** the image deletes that activation file (fails at
  once); `AddCalDavAccount` tries the login itself first (PROPFIND) and
  reports UNAUTHENTICATED; later failures show in `Account.last_error`.
- **Upstream:** the activation file without the module is Alpine
  packaging (kio); the useless error text is the DAV resource / KDAV.
  Neither reported.

### DAV resource: sync errors leave the account Idle

- **What:** a failed sync (e.g. the password changed on the server) is
  reported as an error, then the resource goes back to Idle; its status
  never says something is wrong.
- **Bridge:** `Account.last_error`, kept until a sync goes through.
- **Upstream:** behaviour; not reported.

### Mail dispatcher requires KMail's mail filter agent

- **What:** `akonadi_maildispatcher_agent` calls `filterItem` on
  `akonadi_mailfilter_agent` (D-Bus) before and after every send
  (`agents/maildispatcher/sendjob.cpp`) and fails the send if the agent
  isn't there: "Failed to get D-Bus interface of mailfilteragent." That
  agent ships with KMail, not with kdepim-runtime.
- **Bridge:** `MailFilterStandIn` registers the agent's D-Bus name and
  answers `filterItem` without filtering (README "Mail").
- **Upstream:** not reported. The dispatcher could skip filtering when the
  agent isn't installed.

### IMAP resource: a password stored after it started is never read

- **What:** the IMAP resource reads its password from the keychain
  (service `imap`, key = resource ID) once, when its process starts
  (`Settings::requestPassword()`), and keeps it; `reconfigure()` doesn't
  read it again. A new instance starts before anyone could have stored its
  password, so it logs in with none: "Empty password" (`instanceError`),
  and it never syncs.
- **Seen:** `tests/mailaccounts_test.cpp`: the account was created, the
  inbox stayed empty.
- **Bridge:** after configuring the resource, hands it the password over
  D-Bus (`/Settings`, interface `org.kde.Akonadi.Imap.Wallet`,
  `setPassword`; not on the generated settings interface the other setters
  are on), reconfigures it and sets it online again
  (`handOverImapPassword()`), besides writing it to the keychain itself:
  the login without a password has usually failed by then, and a failed
  login takes the resource offline until something sets it online.
- **Upstream:** not reported. The DAV resource reads the keychain at each
  sync, so it doesn't have this.

### IMAP resource marks only the inbox

- **What:** the IMAP resource sets `SpecialCollectionAttribute` only on
  INBOX; it doesn't use the server's SPECIAL-USE flags (\Sent, \Trash,
  \Drafts, \Junk), so clients can't tell which folder is which.
- **Bridge:** recognises folders by their usual names; phase 8 may read
  SPECIAL-USE itself when adding an account.
- **Upstream:** limitation; not reported.

### Google resource renames itself

- **What:** the Google resource sets its own name ("Google Groupware
  (<e-mail>)" or "(Not configured)") whenever it loads its settings,
  overwriting any name given to it.
- **Bridge:** documented; `AddGoogleAccountRequest.name` isn't used.
- **Upstream:** not reported.

### Gmail over IMAP keeps its tokens in KWallet

- **What:** the IMAP resource's Gmail login (`GmailPasswordRequester`)
  goes through libkgapi's `AccountManager`, which stores tokens with the
  KWallet API (folder `LibKGAPI`), not QtKeychain like everything else.
- **Bridge:** phase 8 decision (TODO).
- **Upstream:** libkgapi; not reported.

## Libraries

### KCalendarCore: empty VTIMEZONE for zones without transitions

- **What:** `ICalTimeZoneParser::icalcomponentFromQTimeZone()` writes a
  VTIMEZONE with no STANDARD/DAYLIGHT component for zones Qt reports no
  transitions for (none before 1970 are reported: America/Regina,
  America/Phoenix, Asia/Tokyo; fixed-offset zones). RFC 5545 requires one;
  Radicale refuses such events (400).
- **Bridge / image:** patched KCalendarCore in the image
  (`container/patches/kcalendarcore-vtimezone-without-transitions.patch`,
  `tests/vtimezone_test.cpp`).
- **Upstream:** not reported yet (TODO); the patch is ready to send.

### KIMAP: unsolicited FETCH responses are taken for fetch results

- **What:** `KIMAP::FetchJob::handleResponse()` treats every
  `* n FETCH (...)` that arrives while its command runs as a result for
  message n, also unsolicited ones without a UID (RFC 3501 7.4.2: the
  server reporting a flag change). It replaces the message's real result
  (`pendingMsgs[id] = msg`) with an empty message whose UID is -1. The IMAP
  resource stores those items with remote ID "-1", and Akonadi's item sync
  merges them into one: the folder's mail is gone but for one empty item.
- **Seen:** `tests/mailaccounts_test.cpp` against Dovecot 2.4: its
  attachment detection sets `$HasAttachment`/`$HasNoAttachment` on each
  message while the resource fetches the headers, and tells the fetching
  session (`* 1 FETCH (MODSEQ (4) FLAGS (...))`). 6 messages in the inbox,
  1 empty item in Akonadi. Found with KIMAP's protocol log
  (`KIMAP_LOGFILE=<prefix>`). Any server that changes flags during a fetch
  (another client marking mail read, server-side filters) can do this.
- **Bridge / image:** patched KIMAP in the image
  (`container/patches/kimap-fetch-fixes.patch`): every FETCH KIMAP
  sends asks for the UID, so a response without one is skipped.
- **Upstream:** not reported yet (TODO); the patch is ready to send.

### KIMAP: fetched headers keep a CR at the end of their values

- **What:** `FetchJob` hands `BODY[HEADER]` (and `BODY[n.MIME]`) to KMime
  as the server sent it, with CRLF line ends (for `BODY[]` it converts to
  LF first). KMime then leaves the CR at the end of unstructured header
  values: subjects end in "\r" (encoded ones don't).
- **Seen:** `tests/mailaccounts_test.cpp`, IMAP headers synced from
  Dovecot: "Road trip plans\r".
- **Bridge / image:** the same KIMAP patch converts headers to LF; the
  bridge also trims subjects.
- **Upstream:** not reported yet (TODO).

### Qt: no time zone transitions before 1970

- **What:** `QTimeZone::transitions()` returns nothing before 1970 (e.g.
  America/Edmonton's first is 1972), which is what triggers the
  KCalendarCore bug above.
- **Upstream:** possibly by design; not reported.

## Packaging and environment (Alpine, container)

- **gnome-keyring refuses to run as root in a container** ("error dropping
  process capabilities"): the image runs as `pim`; tests run as the host
  user (`scripts/test.sh`).
- **`/var/tmp` is a RAM disk on the e39-rpi image** (`/var/volatile`):
  podman unpacks whole images there; the Yocto layer's `load-image` uses
  the disk instead (e39-rpi-yocto, meta-e39rpi-pim).
- **Bitbake extracts `.tar.zst` files from `SRC_URI`**: the container
  archive needs `unpack=0` (meta-e39rpi-pim).
