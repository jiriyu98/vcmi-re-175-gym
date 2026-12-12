#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
"$ROOT/scripts/verify-pinned-vcmi.sh"
DATA_DIR="${1:-$HOME/Library/Application Support/vcmi}"
shift || true
PYTHON="${VCMI_GYM_PYTHON:-$ROOT/build/gym-venv/bin/python}"
RUNTIME="$ROOT/build/runtime"

if [[ ! -d "$DATA_DIR/Data" ]]; then
	printf 'VCMI data directory must contain Data/: %s\n' "$DATA_DIR" >&2
	exit 1
fi
shopt -s nullglob
MODULES=("$ROOT"/build/python/vcmi_battle_gym/_core*.so)
if [[ ${#MODULES[@]} -eq 0 ]]; then
	printf 'Build the Python extension with scripts/configure-python.sh first.\n' >&2
	exit 1
fi

mkdir -p "$RUNTIME/home/Library/Application Support/vcmi"
ln -sfn "$VCMI_DIR/config" "$RUNTIME/config"
ln -sfn "$VCMI_DIR/Mods" "$RUNTIME/Mods"
ln -sfn "$ROOT/build/bin/scripting" "$RUNTIME/scripting"
ln -sfn "$DATA_DIR/Data" "$RUNTIME/Data"
ln -sfn "$DATA_DIR/Mp3" "$RUNTIME/Mp3"
cd "$RUNTIME"
HOME="$RUNTIME/home" PYTHONPATH="$ROOT/build/python${PYTHONPATH:+:$PYTHONPATH}" \
	exec "$PYTHON" "$@"
