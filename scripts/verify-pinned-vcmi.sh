#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCMI_DIR="$ROOT/upstream/vcmi"
PINNED_COMMIT="6901839ae9760dfcd1d5ff2c4aa4ef6968fee752"

ACTUAL_COMMIT="$(git -C "$VCMI_DIR" rev-parse HEAD)"
if [[ "$ACTUAL_COMMIT" != "$PINNED_COMMIT" ]]; then
	printf 'Expected official VCMI 1.7.5 commit %s, found %s\n' "$PINNED_COMMIT" "$ACTUAL_COMMIT" >&2
	exit 1
fi

python3 - "$ROOT" "$VCMI_DIR" <<'PY'
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(sys.argv[1])
vcmi = Path(sys.argv[2])
patch_names = (
    '0001-add-headless-spike-target.patch',
    '0002-add-battle-snapshot-serialization.patch',
    '0003-restore-terminal-battle-search-state.patch',
    '0004-add-battle-gym-runtime.patch',
    '0005-make-zip-timestamps-thread-safe.patch',
    '0006-check-lua-state-allocation.patch',
    '0007-expose-bonus-propagation-parents.patch',
    '0008-preserve-battle-raw-bonuses-in-snapshots.patch',
    '0009-bound-battle-movement-reachability.patch',
    '0010-skip-redundant-unit-init-on-snapshot-restore.patch',
    '0011-short-circuit-battle-finished-check.patch',
    '0012-append-inherited-bonuses-in-place.patch',
    '0013-dense-gym-snapshot-pointer-lookup.patch',
    '0014-profile-snapshot-bonus-link-initialization.patch',
    '0015-profile-battle-root-bonus-detach.patch',
    '0016-skip-doomed-battle-bonus-teardown.patch',
    '0017-expose-complete-gym-timer-snapshot-state.patch',
    '0018-use-fixed-hex-array-in-spell-range.patch',
    '0019-profile-dense-snapshot-pointer-lookup.patch',
    '0020-skip-redundant-dense-pointer-cast.patch',
    '0021-inline-dense-snapshot-pointer-tables.patch',
    '0022-batch-unit-damage-bonus-cache.patch',
    '0023-lazy-format-battle-action-trace.patch',
	'0024-skip-empty-battle-bfs-stopper-check.patch',
	'0025-batch-unit-attack-defense-observation-queries.patch',
	'0026-cache-empty-hex-area-shot-eligibility.patch',
	'0027-expose-active-mod-content-fingerprint.patch',
	'0028-snapshot-runtime-lua-closures.patch',
	'0029-preflight-lua-snapshot-bytecode.patch',
	'0030-snapshot-lua-table-keys.patch',
	'0031-snapshot-lua-engine-proxy-references.patch',
	'0032-snapshot-lua-battle-unit-references.patch',
	'0033-snapshot-lua-battle-hero-references.patch',
)
patches = [root / 'cmake/patches' / name for name in patch_names]
paths = set()
for patch in patches:
    for line in patch.read_text().splitlines():
        match = re.match(r'diff --git a/(.+) b/\1$', line)
        if match:
            paths.add(match.group(1))

actual_paths = set(subprocess.check_output(
    ['git', '-C', str(vcmi), 'diff', '--name-only', 'HEAD'], text=True).splitlines())
untracked = subprocess.check_output(
    ['git', '-C', str(vcmi), 'ls-files', '--others', '--exclude-standard'], text=True).splitlines()
if actual_paths != paths or untracked:
    print('The VCMI checkout differs from the pinned commit and recorded Gym patches.', file=sys.stderr)
    if actual_paths != paths:
        print(f'Unexpected/absent modified paths: {sorted(actual_paths ^ paths)}', file=sys.stderr)
    if untracked:
        print(f'Untracked upstream paths: {untracked}', file=sys.stderr)
    sys.exit(1)

with tempfile.TemporaryDirectory(prefix='vcmi-gym-verify-') as temp_dir:
    expected = Path(temp_dir)
    for path in sorted(paths):
        destination = expected / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(subprocess.check_output(
            ['git', '-C', str(vcmi), 'show', f'HEAD:{path}']))
    for patch in patches:
        subprocess.run(['git', '-C', str(expected), 'apply', str(patch)], check=True)
    mismatches = [path for path in sorted(paths)
        if (expected / path).read_bytes() != (vcmi / path).read_bytes()]
    if mismatches:
        print(f'Pinned-source patch result differs in: {mismatches}', file=sys.stderr)
        sys.exit(1)

print(f'Verified official VCMI 1.7.5 plus {len(patches)} recorded local patches.')
PY
