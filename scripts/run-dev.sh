#!/usr/bin/env bash
# Run the e39pim image on this machine for development. gRPC on
# localhost:50052 (host network, as on the Pi). Data (Akonadi database,
# account settings) persists in ~/.local/share/e39pim-dev; delete that
# directory to start over. Ctrl-C stops it cleanly.
#
#   scripts/run-dev.sh                 # foreground, logs on the terminal
#   scripts/run-dev.sh --detach        # background; logs: podman logs -f e39pim-dev
#   scripts/run-dev.sh -- --help       # arguments after -- go to e39pim-bridge
set -euo pipefail

IMAGE="${E39PIM_IMAGE:-e39pim:dev}"
NAME=e39pim-dev
DATA="${E39PIM_DEV_DATA:-$HOME/.local/share/e39pim-dev}"

podman_args=(--interactive --tty)
while [ $# -gt 0 ]; do
    case "$1" in
        --detach) podman_args=(--detach) ;;
        --) shift; break ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done

mkdir -p "$DATA"
# keep-id: the container's pim user (uid 1000) is this user on the host, so
# the data directory stays ours.
exec podman run --rm "${podman_args[@]}" \
    --name "$NAME" \
    --network host \
    --userns keep-id:uid=1000,gid=1000 \
    --volume "$DATA:/data:Z" \
    --stop-timeout 40 \
    "$IMAGE" "$@"
