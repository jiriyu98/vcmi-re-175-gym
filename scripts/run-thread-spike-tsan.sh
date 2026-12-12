#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
DATA_DIR="${1:?Usage: run-thread-spike-tsan.sh <VCMI data directory> [build directory] [--workers N] [--decisions N]}"
shift
BUILD_DIR="${VCMI_TSAN_BUILD_DIR:-$ROOT/build-tsan-linux}"
if [[ "$#" -gt 0 && "$1" != --* ]]; then
	BUILD_DIR="$1"
	shift
fi
RUNTIME="$BUILD_DIR/runtime"
THREAD_SPIKE="$BUILD_DIR/vcmi_gym_spike/vcmi_175_battle_thread_spike"

if [[ "$(uname -s)" != Linux ]]; then
	printf 'ThreadSanitizer spike requires Linux.\n' >&2
	exit 1
fi

"$ROOT/scripts/verify-pinned-vcmi.sh"

if [[ ! -d "$DATA_DIR/Data" ]]; then
	printf 'VCMI data directory must contain Data/: %s\n' "$DATA_DIR" >&2
	exit 1
fi
if [[ ! -x "$THREAD_SPIKE" ]]; then
	printf 'Build vcmi_175_battle_thread_spike with scripts/build-thread-spike-tsan.sh first.\n' >&2
	exit 1
fi

mkdir -p "$RUNTIME/home"
ln -sfn "$VCMI_DIR/config" "$RUNTIME/config"
ln -sfn "$VCMI_DIR/Mods" "$RUNTIME/Mods"
ln -sfn "$BUILD_DIR/bin/scripting" "$RUNTIME/scripting"
ln -sfn "$THREAD_SPIKE" "$RUNTIME/vcmiserver"
ln -sfn "$DATA_DIR/Data" "$RUNTIME/Data"
if [[ -d "$DATA_DIR/Mp3" ]]; then
	ln -sfn "$DATA_DIR/Mp3" "$RUNTIME/Mp3"
fi

cd "$RUNTIME"
HOME="$RUNTIME/home" TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1 second_deadlock_stack=1}" exec "$THREAD_SPIKE" "$@"
