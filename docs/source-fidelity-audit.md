# Source fidelity audit

This repository's sole gameplay reference is the official VCMI 1.7.5 commit
`6901839ae9760dfcd1d5ff2c4aa4ef6968fee752`. `scripts/verify-pinned-vcmi.sh`
checks that exact `HEAD`, then reconstructs the patched source from the recorded
patches in a temporary directory and compares every resulting file with the
working checkout. The Gym does not borrow battle rules from later VCMI versions
or another engine.

## Patch scope

| Patch range | Purpose | Gameplay effect |
| --- | --- | --- |
| 0001–0004 | Headless build target, battle snapshot storage, terminal restore, C++ Gym runtime | Adds entry points and state handling. Actions still pass through VCMI's native processors. |
| 0005–0008 | ZIP timestamp synchronization, Lua allocation failure handling, bonus graph access, raw bonus snapshot fidelity | Runtime safety and read-only/snapshot support. |
| 0009 | Bounded movement reachability API for Gym candidate enumeration | Adds a query that stops at the native movement limit. The existing unbounded reachability API remains available and unchanged. |
| 0010, 0013–0017, 0019–0021 | Snapshot-only unit initialization, payload-bounded pointer decoding, profiling, doomed-root teardown, timer state, dense lookup | Applies during snapshot capture/restore; it does not change an ordinary action transition. |
| 0011–0012 | Early battle-finished check and in-place inherited-bonus collection | Optimizes existing engine paths. Each has a direct pinned-algorithm comparison in the spike. |
| 0018 | Spell range ring storage | Replaces temporary ordered sets with `BattleHexArray`; directly compared against the pinned helper and effect expansion. |
| 0022, 0025–0027 | Batched observation bonus reads, empty-obstacle BFS shortcut, cached area-shot eligibility, active-mod fingerprint | Observation, equivalent-query optimization, or snapshot compatibility. The area-shot overload receives the same eligibility value the original method computes. |
| 0023 | Lazy battle-action trace formatting | Avoids formatting a trace string when trace logging is disabled. |
| 0028–0033 | Lua closure, bytecode preflight, graph-key, named engine-proxy, and battle object userdata snapshot support | Snapshot serialization/restoration only; no battle rule changes. |

The patches extend upstream files because the headless Gym needs native battle,
script, timer, and snapshot access. Their presence is not evidence that every
possible battle state or mod script is supported; unsupported snapshot state
must fail capture rather than silently produce a false rollback.

## Direct equivalence checks

The latest complete headless spike passed these comparisons on the pinned
source and loaded content:

- **Spell area geometry:** 44,132 combinations of loaded ordinary combat
  spells, all four spell levels, and every battlefield center produced the
  same affected-hex sequence as the 1.7.5 ring algorithm followed by the
  official effect-level hex expansion.
- **Movement destinations:** Gym's bounded query matched the ordinary VCMI
  movement result in the scenario matrix. The timing fixture also compares
  bounded results with both the full wrapper and its split reachability path.
- **Battle completion:** 366 checks compared the optimized method with the
  original 1.7.5 `battleIsFinished()` reference: 336 decision states across the
  terrain/battlefield/formation matrix, 28 points through a native victory
  branch and terminal rollback, and isolated clone-only and summon-only draw
  states.
- **Inherited bonuses:** 252 native stack checks serialized the optimized
  collected bonus list and the direct 1.7.5 recursive reference; order,
  fields, and shared bonus records matched.
- **Action targets:** 400 decision states probed 63,148 client-shaped actions.
  The native processor accepted 35,914; every accepted action was present in
  Gym's list (`omitted=0`) and replayed to the same state.
- **Rollback:** parent/child hashes, legal actions, transitions, terminal
  results, script fixtures, and four-worker replay were checked across the
  current snapshot boundary. The snapshot inventory and unsupported cases are
  recorded in [snapshot design](snapshot-design.md).

These are broad executable checks, not a proof over every possible mod,
configuration, or battle history. In particular, full six-way catalog
Cartesian coverage and host-injected Lua thread state remain outside the
current audit. The currently tested LuaJIT base library exposes `coroutine`,
but the snapshot format rejects thread values and does not capture coroutine
stacks. These limits are kept explicit rather than presented as full parity.

## Reproduce

```sh
scripts/verify-pinned-vcmi.sh
git -C upstream/vcmi diff --check
scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 100000
scripts/run-thread-spike.sh "$HOME/Library/Application Support/vcmi" --workers 4 --decisions 40
```
