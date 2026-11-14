#!/usr/bin/env bash
# Build the e39pim image (Akonadi + account plugins + e39pim-bridge).
#
#   scripts/build-container.sh                         # e39pim:dev, this machine's arch
#   scripts/build-container.sh --platform linux/arm64  # for the Pi (needs qemu-user-static + binfmt)
#   E39PIM_IMAGE=e39pim:test scripts/build-container.sh
#
# Extra arguments go to podman build.
#
# Without --platform it builds for this machine explicitly: after an arm64
# build, podman's local alpine tag is the arm64 image, and a build without
# --platform would quietly use it.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${E39PIM_IMAGE:-e39pim:dev}"
VERSION="$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)"

PLATFORM=()
case " $* " in
    *" --platform"*) ;;
    *) PLATFORM=(--platform "linux/$(podman info --format '{{.Host.Arch}}')") ;;
esac

podman build \
    "${PLATFORM[@]}" \
    --file "$ROOT/container/Containerfile" \
    --build-arg E39PIM_VERSION="$VERSION" \
    --tag "$IMAGE" \
    "$@" \
    "$ROOT"
