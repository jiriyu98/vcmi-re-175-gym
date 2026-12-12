#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
PINNED_COMMIT="6901839ae9760dfcd1d5ff2c4aa4ef6968fee752"
PATCH_FILE="$ROOT/cmake/patches/0001-add-headless-spike-target.patch"
SNAPSHOT_PATCH_FILE="$ROOT/cmake/patches/0002-add-battle-snapshot-serialization.patch"
TERMINAL_RESTORE_PATCH_FILE="$ROOT/cmake/patches/0003-restore-terminal-battle-search-state.patch"
GYM_RUNTIME_PATCH_FILE="$ROOT/cmake/patches/0004-add-battle-gym-runtime.patch"
ZIP_SAVER_THREAD_SAFETY_PATCH_FILE="$ROOT/cmake/patches/0005-make-zip-timestamps-thread-safe.patch"
LUA_STATE_ALLOCATION_PATCH_FILE="$ROOT/cmake/patches/0006-check-lua-state-allocation.patch"
BONUS_GRAPH_PATCH_FILE="$ROOT/cmake/patches/0007-expose-bonus-propagation-parents.patch"
RAW_BONUS_SNAPSHOT_PATCH_FILE="$ROOT/cmake/patches/0008-preserve-battle-raw-bonuses-in-snapshots.patch"
BOUNDED_MOVEMENT_PATCH_FILE="$ROOT/cmake/patches/0009-bound-battle-movement-reachability.patch"
BATTLE_SNAPSHOT_RESTORE_PATCH_FILE="$ROOT/cmake/patches/0010-skip-redundant-unit-init-on-snapshot-restore.patch"
BATTLE_FINISHED_FAST_PATH_PATCH_FILE="$ROOT/cmake/patches/0011-short-circuit-battle-finished-check.patch"
BONUS_COLLECTION_PATCH_FILE="$ROOT/cmake/patches/0012-append-inherited-bonuses-in-place.patch"
SNAPSHOT_POINTER_LOOKUP_PATCH_FILE="$ROOT/cmake/patches/0013-dense-gym-snapshot-pointer-lookup.patch"
SNAPSHOT_LOCAL_INIT_PROFILE_PATCH_FILE="$ROOT/cmake/patches/0014-profile-snapshot-bonus-link-initialization.patch"
SNAPSHOT_ROOT_DESTRUCTION_PROFILE_PATCH_FILE="$ROOT/cmake/patches/0015-profile-battle-root-bonus-detach.patch"
SNAPSHOT_BONUS_TEARDOWN_PATCH_FILE="$ROOT/cmake/patches/0016-skip-doomed-battle-bonus-teardown.patch"
TIMER_SNAPSHOT_PATCH_FILE="$ROOT/cmake/patches/0017-expose-complete-gym-timer-snapshot-state.patch"
SPELL_RANGE_CONTAINER_PATCH_FILE="$ROOT/cmake/patches/0018-use-fixed-hex-array-in-spell-range.patch"
SNAPSHOT_POINTER_PROFILE_PATCH_FILE="$ROOT/cmake/patches/0019-profile-dense-snapshot-pointer-lookup.patch"
SNAPSHOT_POINTER_CAST_PATCH_FILE="$ROOT/cmake/patches/0020-skip-redundant-dense-pointer-cast.patch"
SNAPSHOT_POINTER_INLINE_PATCH_FILE="$ROOT/cmake/patches/0021-inline-dense-snapshot-pointer-tables.patch"
UNIT_DAMAGE_CACHE_PATCH_FILE="$ROOT/cmake/patches/0022-batch-unit-damage-bonus-cache.patch"
BATTLE_ACTION_TRACE_PATCH_FILE="$ROOT/cmake/patches/0023-lazy-format-battle-action-trace.patch"
EMPTY_BATTLE_BFS_PATCH_FILE="$ROOT/cmake/patches/0024-skip-empty-battle-bfs-stopper-check.patch"
UNIT_ATTACK_DEFENSE_CACHE_PATCH_FILE="$ROOT/cmake/patches/0025-batch-unit-attack-defense-observation-queries.patch"
AREA_SHOT_TARGET_CACHE_PATCH_FILE="$ROOT/cmake/patches/0026-cache-empty-hex-area-shot-eligibility.patch"
MOD_CONTENT_FINGERPRINT_PATCH_FILE="$ROOT/cmake/patches/0027-expose-active-mod-content-fingerprint.patch"
LUA_RUNTIME_CLOSURE_SNAPSHOT_PATCH_FILE="$ROOT/cmake/patches/0028-snapshot-runtime-lua-closures.patch"
LUA_SNAPSHOT_BYTECODE_PREFLIGHT_PATCH_FILE="$ROOT/cmake/patches/0029-preflight-lua-snapshot-bytecode.patch"
LUA_TABLE_KEY_GRAPH_PATCH_FILE="$ROOT/cmake/patches/0030-snapshot-lua-table-keys.patch"
LUA_ENGINE_PROXY_SNAPSHOT_PATCH_FILE="$ROOT/cmake/patches/0031-snapshot-lua-engine-proxy-references.patch"

ACTUAL_COMMIT="$(git -C "$VCMI_DIR" rev-parse HEAD)"
if [[ "$ACTUAL_COMMIT" != "$PINNED_COMMIT" ]]; then
	printf 'Expected upstream VCMI %s, found %s\n' "$PINNED_COMMIT" "$ACTUAL_COMMIT" >&2
	exit 1
fi

if ! rg -q 'VCMI_GYM_BUILD_SPIKE' "$VCMI_DIR/CMakeLists.txt"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- CMakeLists.txt; then
		printf 'Upstream CMakeLists.txt has unrelated local changes; refusing to patch it.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$PATCH_FILE"
	git -C "$VCMI_DIR" apply "$PATCH_FILE"
fi

if ! rg -q 'serializeBattleSnapshot' "$VCMI_DIR/lib/battle/BattleInfo.h"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- lib/CStack.h lib/battle/BattleInfo.cpp lib/battle/BattleInfo.h; then
		printf 'Upstream battle snapshot files have unrelated local changes; refusing to patch them.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_PATCH_FILE"
fi

if ! rg -q 'clearForBattleSnapshot' "$VCMI_DIR/server/battles/BattleProcessor.h"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- server/queries/QueriesProcessor.h server/queries/QueriesProcessor.cpp server/queries/BattleQueries.h server/queries/BattleQueries.cpp server/battles/BattleProcessor.h server/battles/BattleProcessor.cpp server/battles/BattleResultProcessor.h server/battles/BattleResultProcessor.cpp; then
		printf 'Upstream battle processor files have unrelated local changes; refusing to patch them.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$TERMINAL_RESTORE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$TERMINAL_RESTORE_PATCH_FILE"
fi

if ! rg -q 'SNAPSHOT_DIRTY_REGISTRY_KEY' "$VCMI_DIR/scripting/lua/LuaScriptingContext.cpp"; then
	if ! git -C "$VCMI_DIR" diff --quiet; then
		printf 'Upstream VCMI has unrelated local changes; refusing to apply Gym runtime support.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$GYM_RUNTIME_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$GYM_RUNTIME_PATCH_FILE"
fi

if ! rg -q 'localTimeMutex' "$VCMI_DIR/lib/filesystem/CZipSaver.cpp"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- lib/filesystem/CZipSaver.cpp; then
		printf 'Upstream CZipSaver.cpp has unrelated local changes; refusing to patch it.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$ZIP_SAVER_THREAD_SAFETY_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$ZIP_SAVER_THREAD_SAFETY_PATCH_FILE"
fi

if ! rg -q 'throw std::bad_alloc\(\);' "$VCMI_DIR/scripting/lua/LuaScriptingContext.cpp"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- scripting/lua/LuaScriptingContext.cpp; then
		printf 'Upstream LuaScriptingContext.cpp has unrelated local changes; refusing to patch it.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$LUA_STATE_ALLOCATION_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$LUA_STATE_ALLOCATION_PATCH_FILE"
fi

if ! rg -q 'getPropagationParentNodes' "$VCMI_DIR/lib/bonuses/CBonusSystemNode.h"; then
	git -C "$VCMI_DIR" apply --check "$BONUS_GRAPH_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BONUS_GRAPH_PATCH_FILE"
fi

if ! rg -q 'restoreRawBonusListForSnapshot' "$VCMI_DIR/lib/bonuses/CBonusSystemNode.h"; then
	git -C "$VCMI_DIR" apply --check "$RAW_BONUS_SNAPSHOT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$RAW_BONUS_SNAPSHOT_PATCH_FILE"
fi

if ! rg -q 'battleGetAvailableHexesForMovement' "$VCMI_DIR/lib/battle/CBattleInfoCallback.h"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- lib/battle/CBattleInfoCallback.cpp lib/battle/CBattleInfoCallback.h; then
		printf 'Upstream battle reachability files have unrelated local changes; refusing to patch them.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$BOUNDED_MOVEMENT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BOUNDED_MOVEMENT_PATCH_FILE"
fi

if ! rg -q 'localInitForSnapshot' "$VCMI_DIR/lib/battle/CUnitState.h"; then
	git -C "$VCMI_DIR" apply --check "$BATTLE_SNAPSHOT_RESTORE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BATTLE_SNAPSHOT_RESTORE_PATCH_FILE"
fi

if ! rg -q 'BattleInfo owns the units in iteration order' "$VCMI_DIR/lib/battle/CBattleInfoCallback.cpp"; then
	git -C "$VCMI_DIR" apply --check "$BATTLE_FINISHED_FAST_PATH_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BATTLE_FINISHED_FAST_PATH_PATCH_FILE"
fi

if ! rg -q 'firstInheritedOrLocalBonus' "$VCMI_DIR/lib/bonuses/CBonusSystemNode.cpp"; then
	git -C "$VCMI_DIR" apply --check "$BONUS_COLLECTION_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BONUS_COLLECTION_PATCH_FILE"
fi

if ! rg -q 'enableDensePointerLookup' "$VCMI_DIR/lib/serializer/BinaryDeserializer.h"; then
	if ! git -C "$VCMI_DIR" diff --quiet -- lib/serializer/BinaryDeserializer.h; then
		printf 'Upstream BinaryDeserializer.h has unrelated local changes; refusing to patch it.\n' >&2
		exit 1
	fi
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_POINTER_LOOKUP_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_POINTER_LOOKUP_PATCH_FILE"
fi

if ! rg -q 'setBattleSnapshotRuntimeProfiling' "$VCMI_DIR/lib/battle/BattleInfo.cpp"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_LOCAL_INIT_PROFILE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_LOCAL_INIT_PROFILE_PATCH_FILE"
fi

if ! rg -q 'getBattleSnapshotRootNodeDestructionNanoseconds' "$VCMI_DIR/lib/bonuses/CBonusSystemNode.cpp"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_ROOT_DESTRUCTION_PROFILE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_ROOT_DESTRUCTION_PROFILE_PATCH_FILE"
fi

if ! rg -q 'prepareForSnapshotReplacementDestruction' "$VCMI_DIR/lib/bonuses/CBonusSystemNode.cpp"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_BONUS_TEARDOWN_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_BONUS_TEARDOWN_PATCH_FILE"
fi

if ! rg -q 'saveBattleGymSnapshotState' "$VCMI_DIR/server/TurnTimerHandler.h"; then
	git -C "$VCMI_DIR" apply --check "$TIMER_SNAPSHOT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$TIMER_SNAPSHOT_PATCH_FILE"
fi

if ! rg -q 'static BattleHexArray getInRange' "$VCMI_DIR/lib/spells/BattleSpellMechanics.cpp"; then
	git -C "$VCMI_DIR" apply --check "$SPELL_RANGE_CONTAINER_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SPELL_RANGE_CONTAINER_PATCH_FILE"
fi

if ! rg -q 'densePointerCountForSnapshot' "$VCMI_DIR/lib/serializer/BinaryDeserializer.h"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_POINTER_PROFILE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_POINTER_PROFILE_PATCH_FILE"
fi

if ! rg -q 'wasLoadedAsUniquePointer' "$VCMI_DIR/lib/serializer/BinaryDeserializer.h"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_POINTER_CAST_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_POINTER_CAST_PATCH_FILE"
fi

if ! rg -q 'densePointerInlineCapacity = 64' "$VCMI_DIR/lib/serializer/BinaryDeserializer.h"; then
	git -C "$VCMI_DIR" apply --check "$SNAPSHOT_POINTER_INLINE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$SNAPSHOT_POINTER_INLINE_PATCH_FILE"
fi

if ! rg -q 'getDamageValues\(\) const' "$VCMI_DIR/lib/battle/CUnitState.h"; then
	git -C "$VCMI_DIR" apply --check "$UNIT_DAMAGE_CACHE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$UNIT_DAMAGE_CACHE_PATCH_FILE"
fi

if ! rg -q 'if\(logGlobal->isTraceEnabled\(\)\)' "$VCMI_DIR/server/battles/BattleActionProcessor.cpp"; then
	git -C "$VCMI_DIR" apply --check "$BATTLE_ACTION_TRACE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$BATTLE_ACTION_TRACE_PATCH_FILE"
fi

if ! rg -q 'if\(!obstacles.empty\(\) && isInObstacle\(curHex, obstacles, checkParams\)\)' "$VCMI_DIR/lib/battle/CBattleInfoCallback.cpp"; then
	git -C "$VCMI_DIR" apply --check "$EMPTY_BATTLE_BFS_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$EMPTY_BATTLE_BFS_PATCH_FILE"
fi

if ! rg -q 'getAttackDefenseBonusValues' "$VCMI_DIR/lib/battle/CUnitState.h"; then
	git -C "$VCMI_DIR" apply --check "$UNIT_ATTACK_DEFENSE_CACHE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$UNIT_ATTACK_DEFENSE_CACHE_PATCH_FILE"
fi

if ! rg -q 'battleCanShoot\(const battle::Unit \* attacker, const BattleHex & dest, bool canTargetEmptyHex\)' "$VCMI_DIR/lib/battle/CBattleInfoCallback.h"; then
	git -C "$VCMI_DIR" apply --check "$AREA_SHOT_TARGET_CACHE_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$AREA_SHOT_TARGET_CACHE_PATCH_FILE"
fi

if ! rg -q 'getActiveModChecksums\(\) const' "$VCMI_DIR/lib/modding/CModHandler.h"; then
	git -C "$VCMI_DIR" apply --check "$MOD_CONTENT_FINGERPRINT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$MOD_CONTENT_FINGERPRINT_PATCH_FILE"
fi

if ! rg -q 'dynamicallyCreated' "$VCMI_DIR/scripting/lua/LuaScriptingContext.cpp"; then
	git -C "$VCMI_DIR" apply --check "$LUA_RUNTIME_CLOSURE_SNAPSHOT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$LUA_RUNTIME_CLOSURE_SNAPSHOT_PATCH_FILE"
fi

if ! rg -q 'validateServerScriptStateForBattleSnapshot' "$VCMI_DIR/server/CGameHandler.h"; then
	git -C "$VCMI_DIR" apply --check "$LUA_SNAPSHOT_BYTECODE_PREFLIGHT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$LUA_SNAPSHOT_BYTECODE_PREFLIGHT_PATCH_FILE"
fi

if ! rg -q 'tableSortKey' "$VCMI_DIR/scripting/lua/LuaScriptingContext.cpp"; then
	git -C "$VCMI_DIR" apply --check "$LUA_TABLE_KEY_GRAPH_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$LUA_TABLE_KEY_GRAPH_PATCH_FILE"
fi

if ! rg -q 'SNAPSHOT_OPAQUE_REGISTRY_KEY' "$VCMI_DIR/scripting/lua/LuaScriptingContext.cpp"; then
	git -C "$VCMI_DIR" apply --check "$LUA_ENGINE_PROXY_SNAPSHOT_PATCH_FILE"
	git -C "$VCMI_DIR" apply "$LUA_ENGINE_PROXY_SNAPSHOT_PATCH_FILE"
fi

"$ROOT/scripts/verify-pinned-vcmi.sh"

cmake --fresh -S "$VCMI_DIR" -B "$ROOT/build" \
	-DCMAKE_BUILD_TYPE=Release \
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
