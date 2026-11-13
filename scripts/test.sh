#!/usr/bin/env bash
# Build and run the tests in a container (the Containerfile's "test"
# stage: build tools + Akonadi + the iCal resource), with this checkout
# mounted. Build output in build-test/ (git-ignored), reused between runs.
#
#   scripts/test.sh                       # all tests
#   scripts/test.sh -R occurrences        # extra arguments go to ctest
#   scripts/test.sh --output-on-failure -V
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE=e39pim-test:dev

podman build --quiet --target test --file "$ROOT/container/Containerfile" --tag "$IMAGE" "$ROOT" >/dev/null

podman run --rm \
    --volume "$ROOT:/src:Z" --workdir /src \
    --env QT_QPA_PLATFORM=offscreen \
    --env XDG_RUNTIME_DIR=/tmp/runtime-test \
    "$IMAGE" sh -c '
        mkdir -p -m 700 "$XDG_RUNTIME_DIR" \
        && cmake -S . -B build-test -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON >/dev/null \
        && cmake --build build-test \
        && cd build-test && dbus-run-session -- ctest --output-on-failure "$@"' sh "$@"
