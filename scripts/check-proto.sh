#!/usr/bin/env bash
# Check that the gRPC API (proto/e39pim_api/v1/*.proto) compiles: protoc
# parses every file with warnings as errors (e.g. unused imports) and
# generates Java into a temporary directory, which also checks the Java
# options. Nothing is written to the repository.
#
#   scripts/check-proto.sh
#   PROTOC=/path/to/protoc scripts/check-proto.sh
#
# The HMI's protoc (makeMapsProtos.sh's download, the version the Kotlin
# client is generated with) has no well-known types (google/protobuf/*.proto)
# built in; point PROTOC_INCLUDE at them:
#
#   C=~/.cache/e39-rpi-protoc
#   PROTOC=$C/protoc-4.28.2-linux-x86_64.exe PROTOC_INCLUDE=$C/wkt-4.28.2 \
#       scripts/check-proto.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROTOC="${PROTOC:-protoc}"
INCLUDES=(-I .)
[ -n "${PROTOC_INCLUDE:-}" ] && INCLUDES+=(-I "$PROTOC_INCLUDE")
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

cd "$ROOT/proto"
mapfile -t FILES < <(find e39pim_api -name '*.proto' | sort)

"$PROTOC" --version
"$PROTOC" --fatal_warnings "${INCLUDES[@]}" \
    --descriptor_set_out="$OUT/e39pim.pb" --include_imports \
    --java_out="$OUT" \
    "${FILES[@]}"

echo "OK: ${#FILES[@]} files"
