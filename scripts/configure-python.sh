#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
"$ROOT/scripts/verify-pinned-vcmi.sh"
PYTHON="${VCMI_GYM_PYTHON:-$ROOT/build/gym-venv/bin/python}"

if [[ ! -x "$PYTHON" ]]; then
	printf 'Python interpreter not found: %s\n' "$PYTHON" >&2
	printf 'Create a virtualenv and install pybind11 plus gymnasium first.\n' >&2
	exit 1
fi

"$PYTHON" -c 'import gymnasium, pybind11' || {
	printf 'Install pybind11 and gymnasium into %s first.\n' "$PYTHON" >&2
	exit 1
}

cmake -S "$ROOT/upstream/vcmi" -B "$ROOT/build" \
	-DVCMI_GYM_BUILD_SPIKE=ON \
	-DVCMI_GYM_BUILD_PYTHON=ON \
	-DPython3_EXECUTABLE="$PYTHON" \
	-Dpybind11_DIR="$("$PYTHON" -m pybind11 --cmakedir)"
