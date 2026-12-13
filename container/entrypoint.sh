#!/bin/sh
# Container entrypoint (under tini): a private D-Bus session bus, then the
# bridge, which starts Akonadi. On SIGTERM/SIGINT: stop the bridge, then
# Akonadi (cleanly, so SQLite isn't cut off mid-write), then the bus.
# Arguments are passed to e39pim-bridge.
set -eu

log() { echo "entrypoint: $*" >&2; }

mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_CACHE_HOME"
chmod 700 "$XDG_RUNTIME_DIR"
/usr/libexec/e39pim/keyring-init.sh

# Ensure existing /data volumes (created before Options= was added to
# /etc/xdg/akonadi/akonadiserverrc) pick up the longer SQLite busy timeout.
akonadi_rc="$XDG_CONFIG_HOME/akonadi/akonadiserverrc"
if [ -f "$akonadi_rc" ] && ! grep -q '^Options=' "$akonadi_rc"; then
    if grep -q '^\[QSQLITE\]' "$akonadi_rc"; then
        awk '
            { print }
            /^\[QSQLITE\]$/ && !added { print "Options=QSQLITE_BUSY_TIMEOUT=30000"; added = 1 }
        ' "$akonadi_rc" > "$akonadi_rc.tmp" && mv "$akonadi_rc.tmp" "$akonadi_rc"
    else
        printf '\n[QSQLITE]\nOptions=QSQLITE_BUSY_TIMEOUT=30000\n' >> "$akonadi_rc"
    fi
fi

# A socket path, not an abstract socket: the container shares the host's
# network namespace (for OAuth redirects), and abstract sockets would be
# shared with the host too.
export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/bus"
dbus_pid="$(dbus-daemon --session --address="$DBUS_SESSION_BUS_ADDRESS" --fork --print-pid)"

e39pim-bridge "$@" &
bridge_pid=$!

stopping=
stop() {
    stopping=1
    kill -TERM "$bridge_pid" 2>/dev/null || true
}
trap stop TERM INT

# wait returns early when a trapped signal arrives; keep waiting for the
# bridge itself.
status=0
while :; do
    wait "$bridge_pid" && status=0 || status=$?
    kill -0 "$bridge_pid" 2>/dev/null || break
done
[ -n "$stopping" ] || log "bridge exited ($status)"

log "stopping Akonadi"
akonadictl stop >/dev/null 2>&1 || true
i=0
while [ $i -lt 30 ] && akonadictl status 2>/dev/null | grep -q -i 'running'; do
    sleep 1
    i=$((i + 1))
done
kill "$dbus_pid" 2>/dev/null || true
exit "$status"
