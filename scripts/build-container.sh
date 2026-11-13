#!/usr/bin/env bash
# Build the e39pim image (Akonadi + account plugins + e39pim-bridge).
#
#   scripts/build-container.sh                         # e39pim:dev, this machine's arch
#   scripts/build-container.sh --platform linux/arm64  # for the Pi (needs qemu-user-static + binfmt)
#   E39PIM_IMAGE=e39pim:test scripts/build-container.sh
#
# Extra arguments go to podman build.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${E39PIM_IMAGE:-e39pim:dev}"
VERSION="$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)"

podman build \
    --file "$ROOT/container/Containerfile" \
    --build-arg E39PIM_VERSION="$VERSION" \
    --tag "$IMAGE" \
    "$@" \
    "$ROOT"
