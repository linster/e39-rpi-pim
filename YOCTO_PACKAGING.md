# Packaging the PIM bridge for e39-rpi-yocto

> **Status, 2026-11-16:** done in qemuarm64 and merged into e39-rpi-yocto
> `main` (#7, #13); the Pi is next (TODO phase 6). Some things below have
> changed since this was written: the container runs as its own host user
> `e39pim` (uid mapping), the archive is a plain `.oci.tar`, the image load
> no longer holds up the boot and tells the HMI how long it takes, and its
> record moved to `/var/lib/containers/e39pim-image`. The layer's README
> (`layers/meta-e39rpi-pim/README.md`) and this repo's README ("Packaging")
> are current.

A handover for phase 6 (TODO.md): getting the bridge onto the Pi through
the Yocto build. What the container needs from the device, what the Yocto
layer (`meta-e39rpi-pim`) does and where it stands, how to build and test
it, and what already bit. Written 2026-11-14; check the dates against the
repos.

## Where things stand

| Piece | State |
| --- | --- |
| The bridge (this repo, `main`) | Calendars, to-dos, CalDAV/Google accounts, mail (IMAP/SMTP accounts, reading, sending). Latest: `84d5168`. All tests pass (`scripts/test.sh`). |
| The HMI (e39-rpi `master`) | Calendar screens, account setup, mail repositories + new-mail notifier (no mail screens yet). Latest with all of it: `30f0e30`. |
| Container image, x86-64 | Built and used for the qemux86-64 tests (`e39pim-b90f5e2-amd64`, older: no mail). Not needed any more: the Pi and qemuarm64 are arm64. |
| Container image, arm64 | **Not built yet.** `--platform linux/arm64` works on the laptop now (qemu-user-static + binfmt installed; checked with an arm64 Alpine container). A build was started and stopped after a few minutes; build time unknown (expect much longer than the ~10 min native: everything runs emulated). |
| `meta-e39rpi-pim` | Written, built and tested in **qemux86-64** with the old x86-64 image (TO_STILL_TEST "PIM bridge"). Not built for qemuarm64 or the Pi. |
| Yocto branch | e39-rpi-yocto `claude-pim-integration`, worktree `~/e39-rpi-yocto-pim`. Pushed up to `6d6e20e`. **Local, not pushed:** `edbc370` (Pim service group in the HMI configs), `fed1213` (merge of `main` at `e735087`, e39-rpi submodule → `30f0e30`), and an uncommitted, untested architecture check in `e39pim.bb` (below). |

## The container: what it needs from the host

Built by `container/Containerfile` (multi-stage; the README's "Packaging"
and "How the container runs" have the details).

- **Base:** `alpine:3.24` (KDE Gear 26.04.2, Frameworks 6.26, Qt 6.11.1).
  Upgrading KDE = changing that tag (README "Packaging").
- **Patched libraries** built in the image from KDE's tarballs (README
  "Patched libraries"): KCalendarCore and KIMAP. Their stages download
  from `download.kde.org` and **stop the build if Alpine's version
  changes** (update the version and SHA-256 in the Containerfile, check the
  patches still apply). Builds need network.
- **Runs as** user `pim` (uid 1000) inside; PID 1 is `tini`, then
  `container/entrypoint.sh`: starts D-Bus, gnome-keyring (D-Bus activated,
  a plaintext keyring in `/data`), Akonadi, then `e39pim-bridge`. On
  SIGTERM it stops the bridge, then Akonadi, cleanly (SQLite). Allow ~40 s.
- **Network:** host network. The bridge listens on `127.0.0.1:50052`
  (`E39PIM_GRPC_BIND`), which is the HMI's default (`E39Config.PimConfig.
  Backend`). OAuth logins (Google) redirect to `127.0.0.1` too, and
  `xdg-open` inside the container hands pages to the HMI (AuthService).
  Mail accounts need outgoing 993/143/465/587; discovery needs HTTPS and
  DNS.
- **Data:** everything persistent is under the container's `/data` (a
  volume): Akonadi's SQLite database and file store, resource settings,
  the keyring with the account passwords, mail identities and SMTP
  servers. On the device: `/var/lib/e39pim`, owned by uid 1000 (rootful
  podman maps it 1:1). Deleting it = a fresh bridge with no accounts.
- **Time zone:** the host's (`--tz local`); events are shown in it.
- **No GPU, no display:** `QT_QPA_PLATFORM=offscreen`. No KDE desktop
  services; `kpasswdserver`'s D-Bus activation file is deleted on purpose
  (README "Accounts and OAuth").
- **Akonadi agents:** the image deletes all agent `.desktop` files but
  the ones in use (DAV, Google, iCal, IMAP, maildir, mail dispatcher,
  migration), so Akonadi doesn't start dozens of processes.
- **Size:** ~1.5 GB loaded (x86-64; arm64 similar), the OCI archive
  zstd-compressed ~500 MB.
- **Memory:** 155 MB peak with one CalDAV account (qemux86-64); mail
  accounts add the IMAP resource (~30–40 MB each) and the dispatcher.
  Not measured on the Pi yet.

### Building the arm64 archive

On the laptop (podman runs the arm64 build steps through
qemu-user-static; no VM needed):

    cd ~/e39-rpi-pim                      # clean checkout of the commit to ship
    TMPDIR=~/.cache/podman-tmp \
    E39PIM_IMAGE=e39pim:<commit>-arm64 scripts/build-container.sh --platform linux/arm64
    podman save --format oci-archive e39pim:<commit>-arm64 \
      | zstd -T0 -19 > ~/e39-rpi-yocto-pim/build_dir/e39pim-images/e39pim-<commit>-arm64.oci.tar.zst

- `TMPDIR`: podman's temporary files go to `/var/tmp` by default, on the
  laptop's root partition, which ran out of space once. `~/.cache/podman-tmp`
  is on `/home`.
- The version baked into the bridge (`StatusService`) is `git describe`
  of the checkout; build from a clean tree.
- `/home` was 97–99 % full; `podman image prune -f` (dangling images
  only) freed 14 GB once. Don't prune volumes or containers: other
  projects (maps) have theirs.
- Check: `podman image inspect e39pim:<commit>-arm64 --format '{{.Architecture}}'` → `arm64`.
- **After an arm64 build, podman's local `alpine:3.24` tag is the arm64
  image**: a later build without `--platform` quietly builds arm64 too
  (seen: an x86-64 test image came out arm64). `scripts/build-container.sh`
  and `scripts/test.sh` pass the host's platform explicitly now; for
  other builds, pass `--platform`.

## The layer: `meta-e39rpi-pim`

In e39-rpi-yocto, `layers/meta-e39rpi-pim/` (its README is the reference;
this is the summary). Optional like `meta-e39rpi-media`: the image
installs `packagegroup-e39rpi-pim` only when the layer is in
`bblayers.conf`.

- **Depends on** `meta-virtualization` (scarthgap, a submodule on the
  branch) for podman 5, crun, conmon, netavark, aardvark-dns; it needs
  `meta-openembedded/meta-filesystems`. `SKIP_META_VIRT_SANITY_CHECK = "1"`
  instead of the `virtualization` distro feature (that would only add
  kernel config and rebuild everything). `seccomp` and `ipv6` are poky
  defaults.
- **Kernel:** overlayfs for podman's storage. QEMU kernels get it built
  in (`recipes-kernel/linux/linux-yocto_%.bbappend`, `overlayfs.cfg`); the
  Pi's kernel has it as a module (`RRECOMMENDS kernel-module-overlay`).
- **`e39pim` recipe** (`recipes-pim/e39pim/e39pim.bb`):
  - `E39PIM_CONTAINER_ARCHIVE` (local.conf, absolute path) → installed as
    `/usr/share/e39pim/e39pim.oci.tar.zst` + its `.sha256`. Fetched with
    `unpack=0` (bitbake would extract a `.tar.zst`). Without it the units
    are installed but nothing runs.
  - `PACKAGE_ARCH = MACHINE_ARCH`, `INSANE_SKIP arch`, no stripping.
  - **Uncommitted, untested:** `do_check_archive_arch` reads the image
    config from the archive (streamed through `zstd-native`, Python
    `tarfile`) and stops the build if its architecture isn't the target's
    (`aarch64` → `arm64`). Test: point a qemuarm64 build at the old amd64
    archive, expect a clear `bb.fatal`; then the arm64 one, expect a note.
    The python task needs `zstd` on its `PATH` from the recipe sysroot
    (`DEPENDS += "zstd-native"`, task after `do_prepare_recipe_sysroot`);
    check that holds.
- **`e39pim-image-load.service`** (+ `/usr/libexec/e39pim/load-image`):
  first boot (and after an update with a new archive: checksum compared
  with `/var/lib/e39pim-image/loaded`) `podman load`s the archive, tags it
  `localhost/e39pim:current`, removes the previous image. `TMPDIR` on
  disk (see pitfalls). `After=e39rpi-growroot.service`. ~55 s under KVM;
  minutes on an SD card (`TimeoutStartSec=15min`).
- **`e39pim.timer` → `e39pim.service`:** starts 30 s after boot. Shaped
  like quadlet's units: `--cgroups=split`, `Delegate=yes`,
  `--sdnotify=conmon`, `Type=notify`, logs to the journal
  (`journalctl -u e39pim`). Host network, `--tz` local (UTC if there's no
  `/etc/localtime`), `/var/lib/e39pim:/data`, `--stop-timeout 40`.
  `CPUWeight=20`, `IOWeight=20` (below the HMI), `MemoryHigh=500M`,
  `MemoryMax=800M` (guesses; measure on the Pi).
- **tmpfiles:** `/var/lib/e39pim` 0700, uid/gid 1000.
- **QEMU images** get `IMAGE_ROOTFS_EXTRA_SPACE` 4.5 GB
  (`e39rpi-hmi-image.bbappend`): the loaded image and as much again while
  loading. The Pi grows its root partition to the card on first boot.
- **HMI configs** (`meta-e39rpi-gui`, `files/{qemuall,rpi}/e39-config/
  config.conf`): `ServiceGroupsOnStartup` lists groups explicitly, so the
  new **`Pim`** group (the new-mail notifier) has to be in it
  (`edbc370`, not pushed). Harmless without the bridge.
- **temurin-jre on x86-64** needed patchelf to start on qemux86-64
  (`4b9b0d7`); irrelevant for arm64.

### Build settings used in the worktree (local.conf, not committed)

    DL_DIR = "/home/stefan/e39-rpi-yocto/build_dir/build/downloads"
    SSTATE_DIR = "/home/stefan/e39-rpi-yocto/build_dir/build/sstate-cache"
    E39PIM_CONTAINER_ARCHIVE = "/home/stefan/e39-rpi-yocto-pim/build_dir/e39pim-images/e39pim-<commit>-arm64.oci.tar.zst"
    INHERIT += "rm_work"
    RM_WORK_EXCLUDE += "e39pim e39rpi-hmi linux-yocto podman crun conmon netavark"

`bblayers.conf` there currently leaves out `meta-e39rpi-maps` (disk and
build time while testing PIM); put it back for a full image.
`E39_HMI_SRC` isn't needed any more: `main` builds the HMI from the
`e39-rpi` submodule.

## Testing

Done in qemux86-64 (TO_STILL_TEST "PIM bridge"): image load, timer,
the HMI reaching the bridge (Calendar → Setup: connected, versions), a
CalDAV account, clean stop (~1 s), power cut (QEMU SIGKILL), memory.

How:

- Boot: `scripts/run-qemu.sh qemuarm64` (the `E39_QEMU_*` variables turn
  off Bluetooth/PowerMate/audio/utility window passthrough). ssh on port
  2222, or 2223 when another QEMU holds 2222.
- On the device: `systemctl status e39pim-image-load e39pim.timer e39pim`,
  `journalctl -u e39pim`, `podman ps`.
- gRPC from the laptop: forward 50052 over ssh
  (`ssh -p 2222 -L 50052:127.0.0.1:50052 root@localhost`), then
  `podman run --rm --network host docker.io/fullstorydev/grpcurl:latest -plaintext localhost:50052 e39pim.v1.StatusService/GetStatus`
  (also `list`, `AccountService/ListAccounts`, `MailService/ListMailFolders`).
- A CalDAV server: Radicale on the laptop, reached from the guest as
  `http://10.0.2.2:5232/`; add the account with `AddCalDavAccount` over
  gRPC or in the HMI (Calendar → Setup → Accounts).
- A mail account: `AddMailAccount` with explicit servers pointing at
  `10.0.2.2` (a Dovecot and an SMTP server on the laptop; the bridge's
  tests show how to run both unprivileged: `tests/mailaccounts_test.cpp`
  writes a Dovecot 2.4 config, `tests/smtp_auth_server.py`), or a real
  account (discovery needs the guest to reach the internet: slirp does).
  `DiscoverMailSettings` against real domains works (gmail.com,
  posteo.de, ...).
- The HMI: `scripts/hmi.py --state <run>/state` drives it (knob,
  screenshots); the HMI's debug windows (Calendar/Mail (PIM Bridge)
  Debug) are desktop-only.

Still to test (bridge TODO.md phase 6, TO_STILL_TEST):

- [ ] qemuarm64 with the arm64 archive: load time under TCG (much slower
      than KVM: maybe the 15 min load timeout is too short there), the
      bridge starting, the HMI connecting.
- [ ] The Pi: first boot order (root partition grown before the image
      loads; `/var/lib/containers` on the grown root), load time from the
      SD card, memory and CPU (idle, a first sync, 1–2 accounts; mail
      accounts too), musl allocator vs mimalloc (TODO phase 6).
- [ ] Without `E39PIM_CONTAINER_ARCHIVE`: the image builds, nothing
      starts, no failed units.
- [ ] Power cut on the Pi during a sync.
- [ ] Image updates: a new archive in a new image → loaded once on the
      next boot, the old image removed, `/var/lib/e39pim` kept.
- [ ] The time zone: the device has `/etc/localtime` now
      (`e39rpi-timezone` on `main`), so the bridge should get `--tz local`;
      check events show in local time.
- [ ] `MemoryHigh`/`MemoryMax` from measurements.
- [ ] Maybe: fetch pinned archives from GitHub releases like the maps
      instead of a local path in local.conf.

## Pitfalls already found

- **`/var/tmp` is a RAM disk** (`/var/volatile`) on these images; podman
  unpacks a whole image there when loading. `load-image` sets `TMPDIR` to
  the disk.
- **No `/etc/localtime`** on older images: `podman run --tz local`
  fails. The unit falls back to UTC.
- **Bitbake extracts `.tar.zst`** from `SRC_URI`: `unpack=0`.
- **gnome-keyring refuses to run as root** in a container: the image runs
  as `pim`; tests run as the host user (`--userns keep-id`).
- **SQLite and power cuts:** fine in the tests so far (Akonadi's SQLite in
  WAL mode); stop the container with SIGTERM and time (`--stop-timeout
  40`), not SIGKILL, when there's a choice.
- **Disk space on the laptop** (`/home` nearly full): shared DL/SSTATE,
  `rm_work`, prune dangling podman images, keep `TMPDIR` on `/home`.
- **Akonadi/KDE bugs** found while building the bridge and what it does
  about them: `AKONADI_BUGS.md`. Two need patched libraries (KCalendarCore,
  KIMAP), which is why the container builds them.
