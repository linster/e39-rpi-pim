#!/usr/bin/env bash
# Build and run the tests in a container (the Containerfile's "test"
# stage: build tools + Akonadi + the resources + a password store +
# Radicale), with this checkout
# mounted. Build output in build-test/ (git-ignored), reused between runs.
#
#   scripts/test.sh                       # all tests
#   scripts/test.sh -R occurrences        # extra arguments go to ctest
#   scripts/test.sh --output-on-failure -V
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE=e39pim-test:dev

# --platform: this machine's, also after an arm64 build retagged the base
# image (scripts/build-container.sh).
podman build --quiet --platform "linux/$(podman info --format '{{.Host.Arch}}')" \
    --target test --file "$ROOT/container/Containerfile" --tag "$IMAGE" "$ROOT" >/dev/null

# As this user (not root), like the runtime image's pim user:
# gnome-keyring-daemon refuses to run as root in a container (it can't drop
# capabilities). Build output stays owned by this user.
podman run --rm \
    --userns keep-id \
    --volume "$ROOT:/src:Z" --workdir /src \
    --env HOME=/tmp/home \
    --env QT_QPA_PLATFORM=offscreen \
    --env XDG_RUNTIME_DIR=/tmp/runtime-test \
    --env QTKEYCHAIN_BACKEND=libsecret \
    "$IMAGE" sh -c '
        mkdir -p -m 700 "$XDG_RUNTIME_DIR" "$HOME" \
        && export XDG_DATA_HOME=/tmp/data-test && container/keyring-init.sh \
        && cmake -S . -B build-test -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON >/dev/null \
        && cmake --build build-test \
        && cd build-test && dbus-run-session -- ctest --output-on-failure "$@"' sh "$@"
