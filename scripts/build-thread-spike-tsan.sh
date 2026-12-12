#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
BUILD_DIR="${VCMI_TSAN_BUILD_DIR:-$ROOT/build-tsan-linux}"
BUILD_JOBS="${BUILD_JOBS:-4}"

if [[ "$(uname -s)" != Linux ]]; then
	printf 'ThreadSanitizer spike build requires Linux; Apple Clang runtime fails before main on this host.\n' >&2
	exit 1
fi

"$ROOT/scripts/verify-pinned-vcmi.sh"

cmake --fresh -S "$VCMI_DIR" -B "$BUILD_DIR" \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
	-DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread' \
	-DCMAKE_SHARED_LINKER_FLAGS='-fsanitize=thread' \
	-DENABLE_CLIENT=OFF \
	-DENABLE_SERVER=ON \
	-DENABLE_EDITOR=OFF \
	-DENABLE_LAUNCHER=OFF \
	-DENABLE_TEST=OFF \
	-DENABLE_VIDEO=OFF \
	-DENABLE_TRANSLATIONS=OFF \
	-DENABLE_STATIC_LIBS=OFF \
	-DENABLE_PCH=OFF \
	-DENABLE_BATTLE_AI=OFF \
	-DENABLE_MMAI=OFF \
	-DENABLE_STUPID_AI=OFF \
	-DENABLE_NULLKILLER_AI=OFF \
	-DENABLE_NULLKILLER2_AI=OFF \
	-DENABLE_MINIMAL_LIB=OFF \
	-DENABLE_LUA=ON \
	-DENABLE_ERM=ON \
	-DENABLE_DISCORD=OFF \
	-DCOPY_CONFIG_ON_BUILD=OFF \
	-DVCMI_GYM_BUILD_SPIKE=ON

cmake --build "$BUILD_DIR" --target vcmi_175_battle_thread_spike --parallel "$BUILD_JOBS"
