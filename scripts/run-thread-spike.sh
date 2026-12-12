#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
"$ROOT/scripts/verify-pinned-vcmi.sh"
DATA_DIR="${1:-$HOME/Library/Application Support/vcmi}"
if [[ "$#" -gt 0 ]]; then
	shift
fi
RUNTIME="$ROOT/build/runtime"
THREAD_SPIKE="$ROOT/build/vcmi_gym_spike/vcmi_175_battle_thread_spike"

if [[ ! -d "$DATA_DIR/Data" ]]; then
	printf 'VCMI data directory must contain Data/: %s\n' "$DATA_DIR" >&2
	exit 1
fi
if [[ ! -x "$THREAD_SPIKE" ]]; then
	printf 'Build vcmi_175_battle_thread_spike before running this script.\n' >&2
	exit 1
fi

mkdir -p "$RUNTIME/home/Library/Application Support/vcmi"
ln -sfn "$VCMI_DIR/config" "$RUNTIME/config"
ln -sfn "$VCMI_DIR/Mods" "$RUNTIME/Mods"
ln -sfn "$ROOT/build/bin/scripting" "$RUNTIME/scripting"
ln -sfn "$DATA_DIR/Data" "$RUNTIME/Data"
ln -sfn "$DATA_DIR/Mp3" "$RUNTIME/Mp3"

cd "$RUNTIME"
HOME="$RUNTIME/home" exec "$THREAD_SPIKE" "$@"
