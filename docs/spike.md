# Headless battle spike

## Boundary

The spike constructs VCMI's real `CGameState`, `CGameHandler`, and
`BattleProcessor`. The small `HeadlessGameServer` applies the same outgoing
state packs to `CGameState` and drops network sends. It does not run a client,
server loop, GUI, timer thread, or animation code. Battle setup and decisions
are processed by the pinned VCMI `1.7.5` implementation.

The fixture generates a small in-memory VCMI map scaffold with two player hero
objects and configurable flat terrain, then installs configured armies and
formation through VCMI's native army API. If a side has no fighting hero, its
army is carried by a native `CGGarrison` object; the map hero still identifies
the player but is not passed as the battle army or hero. This keeps hidden map
hero artifacts and skills out of creature bonuses. The attacker receives
official Tactics skill so the native tactics phase is exercised. The siege
fixture adds one generated castle town with native Fort, Citadel, and Castle
fortifications. The runtime reads no adventure-map test data and simulates no
adventure-map turns; battle setup still receives the map/tile callback
required by the official `BattleProcessor`.

## Current spike measurements

Snapshot restore now decodes the snapshot's owned byte buffers directly instead
of first copying the native battle, randomizer, optional Gym RNG, and terminal
result payloads into temporary vectors. A fresh 100,000-step Release run after
this change measured 43,102 native decisions/s, 11.02 μs snapshot capture, and
29.76 μs restore. Restore latency is within the previously observed 29.7–32.2 μs
range; this run does not show a material latency change. The change removes
temporary payload allocations and copies while retaining the same preflight
validation and replay behavior. The full audited run passed snapshot/restore,
clone, terminal and surrender replay, and the target oracle with zero omissions.

The instrumented profile splits the 14-stack restore path. Across two fresh
full-spike runs with 500 restores each, outer restore measured 29.32–29.48 μs
and the profiled restore body 28.49–28.61 μs. BattleInfo decoding took
16.13–16.16 μs. Runtime reconstruction took 10.45–10.60 μs, almost all of it
in VCMI's `localInitForSnapshot` bonus graph linking (10.28–10.44 μs); rebuilding
the raw battle bonus list took about 0.05 μs and loading mutable stack state
took 0.11–0.13 μs. Snapshot RNG validation took 1.25 μs, and applying that RNG
to the live object took 0.16–0.17 μs; other preflight and side-state work was
0.46 μs. The profile points to BattleInfo decoding and native bonus graph
linking as the two meaningful costs. The smaller raw-bonus lookup and RNG
stages do not justify added complexity. No engine behavior was changed for this
profile. These diagnostic clocks compile only into the standalone profile spike,
not the regular Gym library.

The same fixture's official ranged-attack branch serialized a 1,677-byte root
BattleInfo payload and a 1,583-byte child payload; 599 byte positions differed,
counting the length difference. The serialized payload is small, but a byte
delta alone still leaves most of the decoding and object-linking work in place.
The better target was pointer bookkeeping: VCMI's binary serializer assigns
pointer IDs densely in encounter order, while the generic deserializer looked
them up in two `std::map`s and kept unique-pointer membership in a `std::set`.
The opt-in Gym snapshot path now indexes these IDs and objects in vectors, bounded
by the battle payload size; all other deserialization keeps the generic map
path. This is recorded as pinned-source patch 0013.

Across four full-spike runs after this change, outer restore measured
26.20–26.97 μs, versus 29.32–29.48 μs in the two-run baseline. BattleInfo
decoding fell from 16.13–16.16 μs to 13.64–14.19 μs; runtime graph rebuilding
remained about 10.5–10.7 μs. That is roughly a 9% restore improvement in this
14-stack fixture, while preserving the existing decode/preflight/commit order.
The spike also rejects an out-of-bound synthetic pointer ID and replays native
actions identically after snapshot restore and clone. C++ API and four-worker
snapshot replay audits pass with the dense path enabled.
A fresh 100,000-decision Release run with the final indexed-membership path
measured 42,250 native decisions/s, 11.29 μs capture, and 26.93 μs restore;
native action throughput remains in the earlier 40,000–45,000 decisions/s band.

After caching the official reachable-hex set across movement candidate
generation and reusing it for each `toWhichHexMove` check, two fresh
100,000-decision runs measured 40,361–40,556 native decisions/s on an Apple M4
with AppleClang 17 Release and seed `0x175`. This separate throughput loop calls
the VCMI battle handler directly and excludes Gym action enumeration,
observations, snapshots, and rollback. In the
ordinary 14-stack search-shaped traversal, per-edge step/undo measured
5,184–5,299 nodes/s; one root snapshot with forward steps measured
7,061–7,072 nodes/s, and the lean-observation forward path measured
8,299–8,473 nodes/s. Legal-action generation fell from about 105–107 μs to
17.1–17.3 μs per node. Snapshot capture measured 11.21–11.30 μs and restore
52.39–52.51 μs. The sampled battle had no spell-created obstacles. Both runs
passed the source-graph equality and 57,117 action-target probes with zero
omissions. These measurements are not directly comparable to the earlier
four-run baseline below, which predates exact raw-bonus layout restoration.

Two later clean Release runs (Apple M4, AppleClang 17, seed `0x175`) measured
38,459–38,935 native `DEFEND` decisions/s over 100,000 steps. The ordinary
14-stack search-shaped traversal visited 465 nodes at 5,621–5,807 nodes/s with
per-edge step/undo, 6,795–7,002 nodes/s with forward steps and one root
restore, and 8,149–8,244 nodes/s with lean observations. Full observations
measured 64.1–65.9 μs and lean observations 42.2–42.7 μs per node; legal-action
generation measured 17.4–17.8 μs. Snapshot capture measured 11.1–11.2 μs and
restore 29.9–30.3 μs, down from the previous 51.5 μs measurement. Step/undo
branches measured 132.5–134.2 μs. Both full audited runs passed 57,117
action-target probes with zero omissions, 336-state movement reachability
parity, branch replay/undo checks, and a Gymnasium `check_env` plus Python
step/undo/restore/clone hash checks. Policy inference and Python array
conversion are excluded from the C++ search rates.

After this measurement, effective bonus detail arrays were changed to
immutable shared storage keyed by the native `Bonus` object. The Gym observation
still returns the same complete detail fields; records that refer to the same
native bonus share one formatted detail array inside C++. Three fresh audited
100,000-decision runs measured 39,209–39,768 native decisions/s. The ordinary
14-stack traversal measured 5,938–5,960 nodes/s with per-edge step/undo,
7,214–7,276 nodes/s with forward steps and one root restore, and 8,186–8,420
nodes/s with lean observations. Full observations measured 59.2–60.3 μs/node
and lean observations 41.4–42.5 μs/node; legal-action generation measured
17.2–17.5 μs/node. Snapshot capture measured 11.0–11.2 μs and restore
29.2–30.5 μs. Relative to the immediately preceding two-run results above,
full observation extraction improved by about 8%; lean extraction changed by
about 2%. The repeated audits compare bonus values with VCMI's uncached native
results and check that repeated native `Bonus` references share the cached
detail storage. Gymnasium `check_env`, step/undo, snapshot restore, and clone
hash checks passed after the observation conversion change.

A later runtime-state audit exposed native `CHealth::fullUnits` as the eleventh
unit `runtime_counters` value. Three audited reruns at that revision measured
35,396–38,659 direct native decisions/s, 61.5–65.5 μs for full observations,
41.9–46.3 μs for lean observations, and 29.7–32.2 μs for snapshot restore.
The direct native loop also varied across those runs, so this spread is not
evidence that the additional fixed-size counter caused the observation-time
change.

After fixing the no-hero attacker garrison owner for siege setup, a fresh full
spike run on the same Apple M4 / AppleClang 17 Release setup measured 38,467
direct native decisions/s over 100,000 steps. The ordinary 14-stack traversal
measured 5,773 nodes/s with per-edge step/undo, 6,995 nodes/s with one root
snapshot and forward steps, and 8,108 nodes/s with lean observations. Full and
lean observation extraction measured 61.6 and 43.0 μs/node; legal-action
generation measured 18.7 μs/node. Snapshot capture/restore measured 11.41/32.55
μs. The 336-state movement parity and 62,895 target probes passed with zero
omissions. This is one run, recorded after the siege setup correction; compare
rates with the same fixture and build configuration.

The movement generator previously called the official convenience overload
`toWhichHexMove(unit, hex)` once for every candidate hex; that overload rebuilds
the full reachability map. It now passes the already-built reachable-hex set to
VCMI's official `toWhichHexMove(availableHexes, unit, hex)` overload, matching
the pinned client's reuse pattern. For normal movement by grounded units the
Gym asks the pinned callback for a bounded BFS whose cutoff is the unit's
movement range; flying and tactics movement continue through the unbounded
official path. The bounded result matched the full official result at all 336
ordinary scenario-matrix decision states. A direct paired timing over ten
grounded stacks measured 3.44 μs for the full method and 2.55 μs for the bounded
method, with identical reachable-hex arrays on every sample. The larger legal-
action gain comes from eliminating the former per-hex full reachability rebuild.

Measured on an Apple M4 with an AppleClang 17 Release build and the fixed
`0x175` random seed. Each of the four runs executed 100,000 native `DEFEND`
decisions. This four-run baseline predates exact raw-bonus layout restoration.
Legal actions, observations, and branch steps use the public C++ environment and
session interfaces.

| Measurement | Median (four-run range) |
| --- | ---: |
| Native decisions/s | 44,782 (44,114–44,896) |
| Legal-action generation, 46.2 candidates/node | 114.6 (112.4–116.2) μs/node |
| Cached legal-action list read and copy, 81 actions | 1.48 (1.40–1.50) μs/call |
| Observation extraction, 14 stacks | 28.07 (26.74–28.22) μs/call |
| Snapshot capture | 11.85 (11.41–12.56) μs/call |
| Snapshot restore | 55.16 (54.35–55.78) μs/call |
| Indexed step with a cached list, excluding undo | 86.5 (84.6–87.3) μs/child |
| Indexed step + undo branch | 132.9 (132.4–135.0) μs/child |
| Pre-enumerated native action step + undo | 132.5 (130.8–134.2) μs/child |
| Content load | 257.0 (172.4–279.6) ms |
| Reset plus battle setup | 3.41 (3.22–4.14) ms |

Each run's ordinary 14-stack search-shaped traversal visited 465 nodes; the
full snapshot-per-edge path measured 3,613 nodes/s (276.8 μs/node; range
3,519–3,659 nodes/s). Keeping one caller-owned root snapshot and restoring it
after each rollout measured 4,318 nodes/s; disabling detailed bonus extraction
for the search observation measured 4,806 nodes/s (4,737–4,912). Search excludes
policy/value inference and varies with machine load.
This table summarizes four fresh 100,000-decision runs before exact raw-bonus
layout restoration, including the dynamic observation, obstacle-override, and
snapshot-replay audits below. Subsequent
per-feature timing paragraphs in this section preserve historical checkpoints
from when those components were first measured; they are not newer measurements
than this table.
The C++ session caches the current legal-action list for `step(index)` and
retains a cached parent list inside the undo frame. `legalActionsView()` lets
native search read the state-local list without copying it; a successful step
or explicit restore expires the view, while undo reinstates the parent's list
when it had already been generated. This avoids repeating parent action
enumeration during tree-search unwind and revisit. The fixture now also
compares the serialized parent action list after undo, including repeated
indexed and pre-enumerated branches. Across these runs the indexed step+undo
median was 132.9 μs/child, down from 250.1 μs in the preceding measurement
with cache invalidation on undo. The native DEFEND loop ranged from 44,114 to
44,896 decisions/s in this four-run set.
Each active undo frame now retains
its parent's cached action vector as well as the snapshot, so retained action
memory grows with the search/undo depth and the candidate count at each parent.
The ordinary search path median was 304.3 μs/node; snapshot capture/restore
medians were 10.91/51.92 μs. The custom-obstacle setup and correctness audit
run before the timed native loop and do not alter its benchmark state.

An earlier full-spike follow-up, after preflighting snapshot RNG payloads and
adding hero artifact inventory/charge state to snapshots, measured 46,020
native decisions/s and 3,533 ordinary search nodes/s. Cached indexed
step+undo measured 84.4 μs, native step+undo measured 128.6 μs, and snapshot
capture/restore measured 11.09/52.78 μs. A subsequent pre-raw-bonus-layout
run measured 45,792 native decisions/s, 10.93 μs snapshot capture, and 52.28 μs
restore. These are individual historical runs, not replacements for the
four-run medians above. The expanded audit also exposed and fixed a stale `BattleInfo` pointer
used after snapshot restore. The restore audit truncates and appends trailing
data to the handler RNG payload; both malformed snapshots are rejected before
the live battle hash changes. A synthetic artifact fixture also removes,
restores, and replays a charged item through VCMI's artifact APIs. It adds an
`ARTIFACT_CHARGE` record
to the pinned VCMI Centaur's Axe instance, calls VCMI's
`CArtifactInstance::discharge`, removes the item through the artifact-set API,
then checks inventory/charge restore and replay. The base catalog has no
`SPELLCAST` charged combat artifact, so this verifies snapshot state handling
rather than a real charged artifact spell cast.

An earlier checkpoint after adding terminal-result snapshots and the
Gymnasium binding measured 43,955 native decisions/s, 11.27 μs per snapshot
capture, 52.96 μs per restore, 252.0 μs per indexed step+undo, and 125.8 μs per
pre-enumerated action step+undo. This was one run on the same machine, not a
replacement for the four-run ranges above.

After adding configurable terrain, formation, hero types and artifacts, full
spell-effect bonus rows, spell-created obstacle state, and hero skills, a
100,000-step run measured 46,012 native decisions/s. The same run measured
133.7 μs for legal-action enumeration, 43.2 μs for observation extraction,
265.0 μs for indexed step+undo, 125.9 μs for pre-enumerated step+undo, 10.9 μs
for snapshot capture, and 51.3 μs for restore. This is one run; compare
action-loop throughput only with the same fixture and build configuration.

The current action generator takes stack-action eligibility from the pinned
`CBattleInfoCallback::getClientActionsForStack` before expanding destinations
with VCMI's battlefield and spell mechanics. After this change, three
100,000-step runs with Lua and ERM scripting enabled measured 45,952–46,237
native decisions/s (median 45,967). Legal-action enumeration measured
123.8–127.2 μs (median 125.2), observation extraction 60.6–61.8 μs (median
61.0), and pre-enumerated native-action step+undo 128.0–128.7 μs (median
128.4). One of these runs measured 263 μs for indexed step+undo, 10.7 μs for
snapshot capture, and 49.9 μs for restore. The sampled state had no
spell-created obstacles. A separate 10,000-step Python run with seed 373
measured 2,351 decisions/s in the default observation mode; an earlier run
measured 1,845 decisions/s with the optional lossless bonus payload enabled.
These are fixture measurements; action-loop results vary between builds and
runs. After adding the native Land Mine cast/trigger/restore fixture, a
100,000-step follow-up measured 45,853 decisions/s, 121.3 μs legal-action
enumeration, 59.5 μs observation, 255.1 μs indexed step+undo, 125.3 μs native
step+undo, 10.9 μs snapshot capture, and 51.1 μs restore.

Native spell-obstacle lifecycle coverage casts Force Field and Fire Wall
through VCMI's legal hero-spell actions. Force Field is checked against native
movement reachability; Fire Wall damages a moving stack through its configured
trigger spell. Both are cloned, restored before cast, replayed, restored after
cast, and advanced through native round changes to their exact removal turn.
All nine core town factions now run a native moat fixture, covering their
eight trigger variants (Conflux shares Castle's moat). The fixture checks each
configured damage value and the distinction between ordinary movement-stopping
moats and Tower's removable hidden mines, then replays the trigger branch from
a snapshot. Empty static-obstacle overrides are included to ensure the setup
preserves those native siege obstacles. Land Mine and Quicksand also retain
their trigger/removal and hidden-trap reveal fixtures.

Remove Obstacle is exercised at all three configured tiers through native
hero actions. Base removes a selected `USUAL` obstacle; advanced can remove the
selected Fire Wall instance; expert can remove spell-created obstacles at the
selected location while preserving a native Castle `MOAT`. VCMI's config does
not give Remove Obstacle an `X` range, so expert is not battlefield-wide.
Each tier's resulting action is snapshot-restored and replayed to the same
child hash. Since this spell has no school, the audit adds VCMI's own
spell-specific `BonusType::SPELL` mastery bonus as fixture input.

Expert Dispel has a separate native `X` range and optional Remove Obstacle
effect. A siege fixture casts Fire Wall, then uses expert Dispel through its
native no-location action to clear all spell-created obstacles while leaving
Castle moat obstacles intact. A second siege fixture confirms that Tower's
native hidden mine moat is `SPELL_CREATED` and is removed by the same Dispel.
Snapshot restore, cross-runtime clone, and forward replay reproduce the same
child states.

After adding the dedicated `RANDOM_SPELLCASTER` target and snapshot/undo audit,
four fresh 100,000-step runs measured 40,294–43,803 native decisions/s
(median 42,997). Snapshot capture measured 11.36–12.04 μs (median 11.68),
and restore measured 55.45–58.67 μs (median 55.66), with no spell-created
obstacles in the sampled snapshot. The range includes normal run-to-run
variation; the earlier four-run baseline above remains useful for comparison.

An earlier three-run Python vector benchmark after adding artifact inventory
and charge state to snapshots used four lanes and four C++ workers (800
decisions per lane per run). It measured median throughput of 2,763
decisions/s with the default observation and 2,037 decisions/s with the
opt-in lossless bonus graph. Later fixed-shape observation conversion results
are recorded below.

The native obstacle fixtures now also cast VCMI Quicksand, walk an opposing
stack onto one of its hidden patches, and verify that the official transition
reveals the patch while keeping the persistent obstacle in battle state.
Restoring the exact pre-move snapshot and replaying the same legal `WALK`
reproduces the revealed-state child hash. A 100,000-decision run with these
fixtures measured 45,634 decisions/s, 127.0 μs legal-action enumeration,
60.1 μs observation, 261.2 μs indexed step+undo, 125.4 μs native step+undo,
10.9 μs snapshot capture, and 51.5 μs restore. This is one run; the extra
fixture work runs before timing and does not change the measured battle state.

Each timed step selects the active unit's native `DEFEND` action. This exercises
action validation and dispatch, state-pack application, turn-flow processing,
and active-unit selection. The program reports content loading and episode
reset/setup separately; neither is included in action-loop time. The Gym
measurements separately time the current C++ legal-action and observation
builders. Snapshot measurements happen after the timed loop.

The spike times a C++ search-shaped traversal: each of 32 seeded rollouts
chooses from current legal actions, builds an observation, applies actions for
up to 16 decisions, and undoes the path. Every rollout checks that its root
hash is restored. This includes legal-action generation, observation, native
step, and unwind, but excludes policy/value inference and model batching. It is
a Gym-side search workload, not an end-to-end AlphaZero benchmark.

The first ordinary 14-stack benchmark, before the hero-spell candidate
optimization, measured 338.8–347.4 μs/node across five runs (median 344.4), or
2,878–2,951 nodes/s (median 2,903). Hero-spell availability now builds
candidates from known spells and direct `SPELL` bonuses; school and level grants
expand candidates only to matching catalog spells. Results stay in VCMI
catalog order, and `CGHeroInstance::canCastThisSpell()` remains the authority
for broad grants and restrictions. This follows the pinned
`CGHeroInstance::getSourcesForSpell()` categories. The spike compares the Gym
spell observation against a full catalog scan and temporarily exercises direct
spell, school, and level bonuses against that oracle.

With this optimization and reachable-hex reuse, five ordinary 14-stack runs
visited 465 nodes each and averaged 46.2 candidates per node. Search work
measured 271.0–283.8 μs/node (median 276.2), or 3,524–3,690 nodes/s (median
3,620): about 25% more nodes/s than the earlier five-run median. The profile
medians were 117.4 μs for legal actions, 63.9 μs for observation, 51.1 μs for
apply, and 43.5 μs for unwind per node.

A follow-up tried enumerating known hero spells directly by `SpellID` when no
school or level grant applied. Five-run ordinary search and spell-heavy fixture
measurements overlapped the full-catalog results, so the experiment had no
measurable speed benefit. It also relied on sorting by ID to reproduce the
currently loaded catalog order. That fast path was removed; the retained code
filters candidates while iterating VCMI's catalog, which preserves the pinned
engine's order for each loaded data set.

To check more expensive action sets, the spike also measures five-run fixture
groups with the same armies, heroes, seed policy, and depth limit. The reported
node rate includes legal actions, observation, step, and unwind; phase times
identify legal-action generation as the main cost in spell-heavy states.

| Fixture | Candidates/node | Legal actions | Search nodes/s |
| --- | ---: | ---: | ---: |
| Special units, no hero spells | 126.0 | 445.3 μs | 1,536 |
| Special units, Magic Arrow | 117.8 | 576.7 μs | 1,296 |
| Special units, Armageddon | 122.8 | 483.4 μs | 1,459 |
| Special units, both spells | 120.9 | 655.5 μs | 1,168 |
| Castle siege | 42.1 | 115.3 μs | 3,089 |

These are five runs per fixture. The spell-equipped cases spend about 69–74
μs/node on observation, 65–72 μs on native action application, and 57–59 μs on
undo; most of their remaining time is native-mechanics candidate generation.
The one-spell comparisons attribute about 133 μs/node to Magic Arrow targets
and 40 μs/node to Armageddon eligibility and target handling.

The latest spell-heavy optimization preserves VCMI's `canBeCastAt` behavior
while separating its already-successful castability check from the target
check. The Gym now checks whether a spell can be cast once, then calls the same
native target-validation body for each candidate instead of repeating the
castability/effect-wide check per target. This is a non-virtual helper on the
exact `BattleSpellMechanics` type; custom mechanics retain the original virtual
path. An all-catalog hero fixture with 59 available combat spells produced
1,794 legal action candidates: first enumeration fell from 38.7–39.8 ms to
5.15–5.44 ms (about 7.5x by the medians). In the 32-rollout special-units
fixture, Magic Arrow search rose from about 1,407 to 1,855 nodes/s, and the
broader hero-spell fixture rose from about 1,285 to 1,690 nodes/s. Ordinary
14-stack search remained around 3,700 nodes/s with per-edge undo and 4,400
nodes/s with one caller-owned root snapshot; lean observation measured about
4,900 nodes/s. These short search profiles are directional; spell-catalog
timing covers first enumeration, not every mod's spell/effect combinations.

An earlier 100,000-step native `DEFEND` checkpoint with the spell-source
optimization measured 45,813 decisions/s. That run measured 11.38 μs snapshot
capture and 51.54 μs restore; its ordinary search path measured 3,556 nodes/s
at 281.2 μs/node. The native action loop and search-path timers remain
separate; fixture setup and rollout work do not enter the `DEFEND` loop timer.

A 1,000-step-per-worker run exercised four independent C++ runtimes with Lua
and ERM modules enabled. The latest run measured 60,790 aggregate decisions/s
in parallel versus 23,393 sequentially (2.60x), with matching same-seed
hashes. The four-lane `BattleGymVectorEnvironment` returned observations,
transitions, legal-action lists, and hashes in each step result; it measured
7,791 decisions/s through `stepActionsParallel` versus 4,440 synchronously
(1.75x). A mixed-action pass measured 8,403 parallel versus 3,377 sequential
decisions/s; snapshot replay measured 1,260 branches/s with parent/child hashes,
legal actions, and transitions matching. These remain fixture-level results.
A mixed-action audit used four distinct seeds, two terrains, hero/no-hero
lanes, and sparse native army slots. It enumerated and sampled 4,000 legal
actions; sequential and parallel lane hashes, action-type masks, and 84 episode
resets matched. The snapshot replay audit compared 800 sampled legal branches
and their parent/child hashes, action lists, and transition results. Four
concurrent Lua runtime creation/destruction runs also matched the sequential
baseline with Lua and ERM enabled. These are fixture-level results, not stable
scaling estimates or a complete audit of all upstream global state.

After adding the snapshot-specific stack binding path, a fresh four-worker
1,000-decision-per-worker run measured 45,853 aggregate decisions/s versus
15,146 sequentially (3.03x). Four vector lanes measured 16,874 decisions/s
through `stepActionsParallel` versus 8,988 synchronously (1.88x). The mixed
legal-action pass measured 13,470 versus 6,232 decisions/s; 4,000 mixed
transitions, 800 snapshot-replay branches, and same-seed lane hashes matched.
Lua context creation/destruction and the script-state audit also passed.
This confirms the restore optimization works in the concurrent runtime path;
these fixture rates are not a general scaling guarantee.
The vector environment keeps its worker threads alive across batch calls.
Apple Clang 17's ThreadSanitizer runtime aborts before `main` on this host with
`Interceptors are not working`; a minimal standalone race program fails the
same way. A Linux AArch64 GCC ThreadSanitizer build found two issues. The first
was concurrent `std::localtime` calls while workers built in-memory ZIP
fixtures; patch 0005 serializes the conversion and copies the result. The
second appeared with Ubuntu's uninstrumented oneTBB allocator: a new hash-map
bucket initialization raced in TSan's view with destruction of a different
map at a recycled address. Rebuilding the same oneTBB 2021.11.0 with TSan
instrumentation removed that report. With instrumented oneTBB, the four-worker
full audit passed, including Lua snapshots, event subscriptions, and concurrent
Lua runtime creation/destruction. A sixteen-worker TSan core audit passed
content initialization, independent runtimes, vector steps, mixed actions, and
3,200 snapshot-replay branches. A sixteen-worker native full audit also passed,
including Lua.

The full sixteen-worker Lua audit under TSan exhausted Lua VM allocation at
`luaL_newstate()`, consistent with TSan's higher memory use. Patch 0006 checks
that allocation and returns a clear `LuaContext` error instead of dereferencing
a null VM. `--skip-script-audit` lets high-worker TSan runs exercise the core
paths while Lua stays enabled in each battle runtime. The spike races its first
content initialization across all workers and verifies each caller receives
the same `GameLibrary`. Worker and rollout counts are configurable through
`--workers N --decisions N`; practical concurrency is bounded by available
memory and operating-system resources. Run it on Linux with
`scripts/build-thread-spike-tsan.sh` and
`scripts/run-thread-spike-tsan.sh <VCMI data directory>`. GCC also reports that
`atomic_thread_fence` in Boost.Asio cannot be instrumented; these runs do not
prove every upstream global, platform, or mod thread-safe.

The Lua fixture also ran through four sequential and four concurrent scripted
runtimes with a live event subscription. Their same-seed state hashes matched.
The audit exposed that event subscriptions own Lua registry references, so
`CGameHandler` now destroys the event bus before its Lua script pool; otherwise
subscription cleanup could touch an already closed Lua state.

After correcting no-hero army ownership to use VCMI's native garrison object,
the full spike passed its regression that a hidden hero's Centaur's Axe does
not change the garrison army's attack, while the same artifact still gives its
native +2 attack when the hero fights. These no-hero semantics passed in the
four full native runs summarized above, along with the sparse-slot, snapshot,
clone, and action-target audits.

A search-generator follow-up removes the full battlefield LOS query for empty
hexes when ordinary ranged attacks can only hit stacks. Area attacks that may
target empty hexes still scan the whole field; occupied target checks retain
board-hex order. Legal-action deduplication now hashes action fields and
checks exact action equality within each hash bucket, avoiding a temporary
heap-allocated vector key per candidate. Hero spell enumeration also returns
early when the hero has no spellbook spells or spell-granting bonuses. The full
native spike, 111-state action-target oracle, snapshot replay, and Gymnasium
checker passed after these changes. Across four search measurements, the
ordinary 14-stack path with a caller-owned root restore averaged 4,318
nodes/s; omitting detailed bonus extraction averaged 4,806 nodes/s. Legal
action generation averaged 114.6 μs/node and lean observation 41.5 μs/node.
This is a modest gain over the previous single-run lean-search measurement of
4,528 nodes/s, not a large performance jump. In a rebuilt four-worker run,
independent runtimes measured 59,644 aggregate decisions/s versus 23,058
sequentially (2.59x); four vector lanes measured 8,231 decisions/s through
`stepActionsParallel` versus 4,239 synchronously (1.94x). Mixed-action
throughput was 6,314 versus 2,532 decisions/s, with matching same-seed lane
hashes and successful snapshot replay. Threaded rates are fixture measurements
from one run, not scaling guarantees.

A separate snapshot replay audit sampled 400 legal actions across four seeds,
grass/sand terrain, and hero/no-hero scenarios. For every action, restoring its
parent reproduced the same child hash, legal-action list, and transition
result; the run included five episode resets. The audit is a correctness
measurement, not an end-to-end throughput benchmark.

Weighted creature spells follow the pinned VCMI client behavior: activation
selects one spell using VCMI's weighted spell-selection routine, so the Gym
offers actions for that result instead of letting the policy choose among all
weighted outcomes. A separate seeded client-action RNG keeps this selection
reproducible without consuming the battle RNG; both its state and the selected
spell are included in Gym snapshots and hashes. The spike verifies that the
single selected spell is accepted, a caller cannot override it through the
pre-enumerated-action fast path, and restore/clone replay reproduces its child.
The structured observation also reports the pending selected spell and caster
stack ID; the audit matches both against the sole weighted spell in the legal
action list before and after snapshot restore and cross-runtime clone.
The run also injected a Lua context with persistent JSON-tree `DATA`, scalar
globals, nested tables, a dense array, an empty table, two globals sharing one
table, a self-referential table, and a serializable metatable. It restored
changed values, recreated the script context, cloned into an independent
runtime, then restored the original parent values and hash. The graph audit
verified that aliases, cycles, and metatables survive capture and restore; a
separate check confirms cyclic `DATA` fails
before VCMI's recursive JSON conversion. Lossless observations expose the same
compact snapshot-state JSON as a byte sequence on request. An ERM-to-Lua
translation smoke check passed as well. Lua table graphs support serializable
metatables, identity-preserving table-valued keys, and function keys with
stable global anchors. References to unchanged VCMI API proxy globals are
rebound by name; arbitrary userdata, light userdata, and thread values remain
outside the portable snapshot format. Source-defined
closures reachable by stable string, boolean, or finite-number raw-key paths
from global tables are referenced, and their changed serializable upvalues
survive snapshot restore. Reachable runtime-created closures are restored from
Lua bytecode and supported upvalues; the audit covers closures stored in a
table and a global, including two closures sharing one upvalue cell. Shared
cells are reconnected on LuaJIT and Lua 5.2 or later. Non-global closure
environments and unsupported captures still fail fast.

A native obstacle lifecycle fixture gives the attacker VCMI's Land Mine spell,
casts it through the exposed legal `HERO_SPELL`, and verifies that the native
effect creates its four hidden, persistent, remove-on-trigger obstacles. The
post-cast snapshot restores into a separate runtime with the same obstacle IDs
and state. The opposing army then walks onto a mine using an exposed legal
`WALK`; VCMI applies the trigger and removes the obstacle. Restoring the exact
pre-move parent and replaying that move reproduces the same child hash. A
second fixture casts native Quicksand and walks the opposing unit onto a patch;
VCMI reveals the still-persistent obstacle, and snapshot replay reproduces that
child hash as well. The separate serializer-edge fixture directly toggles
`removeOnTrigger` and `revealed`, covering those fields independently. The Land
Mine fixture also asserts that the moving unit takes native spell damage.

The tactics phase now has 291 enumerated actions, including legal retreat and
surrender alongside tactic movement and phase end; the first regular decision
point had 14 stacks and 71 actions. Each candidate in both lists was accepted
by VCMI, then undone; retreat and surrender were enabled by the official VCMI
predicates, the surrender fixture was funded to its native cost, and every
resulting parent state fingerprint matched its starting state. The Python
benchmark chooses `END_TACTIC_PHASE` or `DEFEND` by official action type instead
of assuming candidate index zero remains a continuing action. The latest smoke
run repeated that check at 24 sequential
regular decision states. This gives broader active-unit and turn-flow coverage
in the same fixture, but does not prove action enumeration covers every battle
mechanic. A second pinned-source fixture includes master genies, storm
elementals, harpies, and heroes equipped with VCMI's spellbook and Magic Arrow;
VCMI accepted and then undid all actions from 40 regular decision states,
including shooting, creature spells, hero spells, manually controlled First
Aid Tent healing, and return-after-strike variants. Catapult enumeration
follows the official client predicate and requires a defended town with
remaining wall health. The generated siege fixture adds its native FORT
building, gives the garrison CATAPULT official manual control, and checks every
action across 32 decision states. All exposed CATAPULT targets were accepted by
VCMI and restored to the exact parent (14 candidate targets in the latest
smoke run). The same special-unit fixture gives its Harpy the official
`ADJACENT_SPELLCASTER` bonus for Magic
Arrow; VCMI accepted and undid the resulting WALK_AND_CAST candidates as well.
Hero spell candidates are checked with the official battle mechanics before
they are exposed. Creature spell action categories come from the pinned
`CBattleInfoCallback::getClientActionsForStack`; their targets and spell levels
are resolved by the same VCMI spell mechanics. Weighted creature spells expose
only the single positive-weight spell selected by VCMI's client-side weighted
spell routine; this preserves randomness instead of giving the policy control
over the result.
A focused two-stage fixture creates a Peasant casualty using a native Magic
Arrow, then checks Teleport and Sacrifice target encodings by applying and
undoing every returned action through VCMI.
The broad spell fixture gives the attacker every loaded catalog spell marked
combat, excluding only VCMI special and creature-ability spells. In the current
catalog it reported 59 available hero spells, 52 of which had at least one
target in this battle state, across 1,794 target-specific `HERO_SPELL` actions.
Every exposed action was accepted by the native processor and undone to the
identical parent hash. The full spike takes about a minute on this host with
this audit enabled; that correctness work is outside the timed action loop.
The same fixture now casts Magic Arrow, checks that VCMI's native per-turn
limit and the Gym action list both reflect the cast, restores the pre-cast
snapshot, and replays to the identical child hash. Advancing VCMI to the next
round resets the observed cast count; Magic Arrow reappears when the attacker
receives its next decision. This checks the counter's decision-state lifecycle,
not every spell's effects across all rounds and target states.
This covers candidate validity across the loaded hero-spell catalog for that
battle state; it does not establish that every spell effect, target, and
battlefield combination is complete.
The ordinary 14-stack fixture now compares each unit's complete exposed
runtime fields with its native `CStack`/`CUnitState`: identity, health,
resources, initiative, combat stats, action capabilities, turn flags, clone
state, active-spell effects, and effective bonus rows. The health counters now
include the native `CHealth::fullUnits` field alongside count, first-unit HP,
and resurrected count. The follow-up state hash check confirms that the
audit's native reads leave the battle unchanged. This is an exact field-value
check for the initial fixture state; coverage across all dynamic unit states
remains in progress.
The same native comparison now runs after Magic Arrow kills a stack, Haste adds
spell bonuses, Sacrifice permanently restores the corpse while removing its
living victim from play, Clone creates and links a second stack, Hypnotize
changes an enemy stack's controller, and Summon Fire Elemental creates a new
battle unit. Sacrifice, Clone, Hypnotize, and Summon children each survive
snapshot restore and deterministic replay with the same hash. Four additional
independent branches cast Slow, Blind, Disrupting Ray, and Forgetfulness from
the same decision snapshot; each checks the active spell in observation, exact
native unit fields, snapshot restore, and deterministic replay. These are
representative dynamic-state fixtures, not an exhaustive audit of every effect
family. A separate native lifecycle fixture casts two-round Slow, observes its
duration decrement from 2 to 1 at the VCMI round boundary, then confirms its
removal at the next boundary. Replaying the recorded DEFEND path from the
post-cast snapshot produces the same expired-state hash. The opposing hero also
casts Dispel against Slow; the removed-effect child survives snapshot replay.
Casting Haste on that same target removes Slow through VCMI's counter-spell
rule and installs Haste, also with identical snapshot replay. Recasting Slow
while one round remains refreshes its duration to 2 without adding a duplicate
spell-effect bonus. The reverse order also passes: Haste is applied first, then
Slow removes it. Native action branches verify all six opposing counter pairs
declared by the pinned VCMI spell catalog: Bless/Curse, Bloodlust/Weakness,
Mirth/Sorrow, Fortune/Misfortune, Haste/Slow, and Berserk/Hypnotize. Each
counter removes the previous status, installs its own, and replays to the same
child hash.
The compact-observation audit also constructs otherwise identical Slow states
with 2 versus 1 turns remaining. Round, active stack and side, active spell IDs,
and serialized legal actions match, while `active_spell_effect_stats` and the
state hash differ. Following the same DEFEND sequence across the round boundary
leaves Slow at 1 turn in the first branch and expires it in the second. This
checks that compact policy state retains timed spell state needed to distinguish
these VCMI transitions; it does not certify arbitrary bonus graphs as fully
Markov-observable.
The combined tactics, ordinary, special-unit, and siege fixtures now assert
coverage of all 13 player-selectable `EActionType` values in the pinned source.
The other two enum values, `NO_ACTION` and `BAD_MORALE`, are generated by
VCMI's turn-flow processing for automatic unit turns; they are not policy
choices. A dedicated mixed-undead fixture now verifies one of those automatic
branches end to end: the pinned engine emitted `BAD_MORALE` for a living stack
with negative morale. Undo restored the exact parent hash, and restoring the
pre-trigger Gym snapshot reproduced the emitted action trace and child hash.
With seed `12243317`, this occurred on decision 22 (`stack=1`, two native
actions in the transition); the replay hash was `2314142874545611654`. Action
tracing is an opt-in headless audit aid and is disabled in normal runtimes. A
Leadership III fixture also covers Good Morale: after the native `WALK`, VCMI
emits its `MORALE` trigger, marks that stack's morale as used, and gives the
same stack another turn. Undo and snapshot restore reproduce the trigger and
active-stack state; seed `1` reached it on the first decision (`stack=0`, one
native action) with hash `14580473482188386283`. Good Morale is an automatic
turn-flow effect rather than a separate player `EActionType`. An Expert Luck
fixture follows VCMI's legal movement and attack choices until the native
`BattleAttack` carries `LUCKY`. With seed `2`, it occurs on decision 4 as a
direct attack (`flags=4`, one damaged target, hash `15738217923551369954`). Undo
and restoring the parent snapshot reproduce the attack flag, target damage and
child hash. Luck is resolved inside native attack processing, so it does not
add a Gym action. The pinned stock `config/gameConfig.json` has an empty
`badLuckChance` vector; negative luck is clamped to zero and this configuration
cannot emit `UNLUCKY`. The engine reads that vector from its normal settings, so
an explicit native settings override remains authoritative. The fixture does
not change that setting. A Dread Knight fixture then covers the pinned core
creature's native 20% `DOUBLE_DAMAGE_CHANCE`: seed `3` reaches a Death Blow on
decision 1 while counterattacking (`flags=34`, one damaged target, hash
`1112714143299564952`). Undo and restoring the parent snapshot reproduce the
counterattack flags, target damage and child hash. The chance comes from
`config/creatures/necropolis.json`; VCMI's native attack processor performs the
roll and applies the damage. The Ballista fixture gives its hero expert
Artillery, whose native `BONUS_DAMAGE_CHANCE` is 100%, and keeps the Ballista
manually controlled. Seed `1` reaches `BALLISTA_DOUBLE_DMG` on decision 3
(`flags=17`, one target, hash `6081139359423253765`); undo and snapshot restore
reproduce its native damage and flags. A Vampire Lord fixture is wounded by
native enemy attacks, then its counterattack reaches `LIFE_DRAIN` on seed `1`,
decision 1 (`flags=130`, one target, hash `11331975327750287518`). Undo and
snapshot restore reproduce the counterattack and heal result. Both flags and
damage are emitted by the pinned native attack processor. A second fixture
uses core Magog's native `SPELL_LIKE_ATTACK` bonus. Its Fireball Ability attack
passes through the native ranged attack processor and is replayed with
`SHOT | SPELL_LIKE` (`flags=65`, `spell_id=89`); seed `1` reaches it at decision
0 with one damaged target and hash `17822848732364370920`. The attack trace now
retains the native spell ID so replay checks the selected spell as well as flags
and damage. Another fixture injects VCMI's native 10% `FEARFUL`
bonus, then checks that the seeded combat
RNG triggered it and VCMI emitted the Fear trigger pack and corresponding
`NO_ACTION` for the same stack. Undo returned to the parent hash; restoring the
snapshot reproduced both traces and the child hash. Seed `267002229` reached
the branch on decision 30 with hash `3630016877975929372`. The bonus is only a
fixture input; the probability roll, effect and turn-flow handling remain
VCMI's pinned code. A third fixture casts VCMI's Berserk spell, follows its
automatic movement until it attacks, and compares the emitted action's type,
target and attack hex with `CBattleInfoCallback::getBerserkForcedAction`. The
automatic attack passes undo and snapshot restore/replay with the same native
trace and child hash; seed `11789799` reached it on decision 5 with
hash `3086091191539984592`. A fourth fixture uses the core Ballista's native
`CPU_CONTROLLED` bonus and verifies VCMI's forced ranged attack, then undo and
snapshot restore/replay; seed `12648430` reached it on decision 2 (`stack=0`,
`target=3`, two native actions) with hash `4125236008813319106`. Catapult and
First Aid Tent now have dedicated fixtures too. A Castle siege fixture reaches
the Catapult's native wall attack and replays it after undo and snapshot restore;
seed `829353` reached it on decision 7 (`stack=9`, six native actions) with
hash `16318905811503146017`. The First Aid fixture lets enemy ranged units
damage an ally, then checks the native automatic `STACK_HEAL` target and replays
the transition; seed `989725` reached it on decision 7 (`stack=0`, `target=1`,
two native actions) with hash `3673176892896713210`. Run the audits with

- Fear: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-fear-skip`
- Berserk: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-berserk`
- Bad morale: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-bad-morale`
- Good morale: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-good-morale`
- Attack Luck: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-attack-luck`
- Death Blow: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-death-blow`
- Ballista double damage: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-ballista-double-damage`
- Life Drain: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-life-drain`
- Spell-like attack: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-attack-spell-like`
- CPU control: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-cpu-control`
- Catapult: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-catapult`
- First Aid Tent: `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-automatic-first-aid`
Every observed candidate in the regular fixture states is still applied by the
native processor and undone back to its parent. In addition to the
336-state terrain/formation matrix, four seeded rollouts through sampled legal
actions now run the reverse target audit on each visited special-unit state.
They added 48 distinct decision states and 5,778 target probes; the rollouts
applied 48 native actions spanning six action types. Across the full suite, the
target oracle covered 400 distinct parent states and 62,895 probes; VCMI
accepted 35,839 probes and the Gym omitted none. This broader stateful audit
still does not prove every legal target or every rule combination is
enumerated.
The native action loop excludes Gym observation and action enumeration. Native
search can keep the parent's returned `BattleAction` values and use the fast
step overload; an earlier branch run measured 125.5 μs per step+undo. A cached
indexed step takes 51.2 μs before undo, once the legal-action list has already
been produced for the policy. At that historical checkpoint, the separate
indexed step+undo loop measured 240.5 μs because undo invalidated the cache and
the next index lookup enumerated again. Branch timings include snapshot
capture, native action processing, and restore; they exclude observation
generation. Legal-action and observation timings vary between runs. A
separately initialized VCMI fixture can receive the snapshot, match the exact
serialized legal-action list, produce identical transition hashes, and replay the same RNG-dependent
ranged attack after synchronization. This validates cross-runtime snapshot
transfer for matching scenario setup and initial seed. `BattleGymEnvironment` now owns a runtime
built by a scenario factory, can reset with a seed, and can create an independent
clone; those paths are exercised by the fixture spike. The scenario schema
configures armies, heroes, skills, artifacts, terrain, battlefield, obstacles,
resources, and siege setup. Action-target and creature-roster audits continue
to expand; exhaustive coverage across all legal scenario combinations remains
future work.
Reset failure checks reject invalid hero-mana, primary-skill sentinel, and
creature-ID inputs while preserving the single environment's hash, config,
seed, and legal actions. The serial and parallel vector reset checks reject
an invalid later lane while preserving every existing lane. Python smoke
coverage also confirms failed
single resets for invalid mana and primary-skill sentinel, plus vector-batch
and lane resets for an invalid primary-skill sentinel, preserve the next
generated seeds.
A legal retreat reports `terminated=true` with `-1` for the retreating side,
and undo restores its exact parent. The Gym checks VCMI's battle result
query as well as surviving units, since retreat ends a battle while its units
remain alive. Replaying the same retreat through the Gym and through VCMI
directly also produced the same terminal state hash.
Terminal transitions also surface the native result category, per-side casualty
records, and stored experience values through single-env `info`; vector
autoreset preserves them in `final_info`. The headless audit checks Gym escape
and surrender results against VCMI's `EBattleResult` values. It also drives a
native ordinary win (`NORMAL`) with two attacker stacks against seven defender
stacks, using legal Gym candidate actions across multiple rounds. It compares
the winner, casualties on both sides, and experience for both sides directly
with the engine's `BattleResult`. The audit undoes all 14 decisions back to the
root and replays them from a root snapshot, matching each intermediate state
hash as well as the terminal hash.

Reproduce with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 100000`.
The Python Gym throughput run is reproducible with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python.py" --steps 10000 --seed 373`.

## Snapshot findings and prototype

VCMI's ordinary game serializer is not a battle search snapshot. The pinned
source's [`CGameState::serialize`](../upstream/vcmi/lib/gameState/CGameState.h:178)
omits the active battle collection; [`BattleInfo::serialize`](../upstream/vcmi/lib/battle/BattleInfo.h:54)
omits the battle layout; [`CStack::serialize`](../upstream/vcmi/lib/CStack.h:98)
omits `CUnitState`; and [`BattleProcessor::serialize`](../upstream/vcmi/server/battles/BattleProcessor.h:58)
is empty. [`GameRandomizer::serialize`](../upstream/vcmi/lib/callback/GameRandomizer.h:126)
does capture its RNG state. See [snapshot design](snapshot-design.md) for the
state inventory.

The local prototype captures the battle fields, layout, per-stack runtime
state, hero mana, both players' resources, randomizer state, and next query ID.
Restore recreates the `BattleInfo` and its VCMI links, and clears terminal
result/dialog state so a terminal child can be undone to its parent.

Per-stack runtime state now uses a compact typed value matching the fields in
VCMI's `CUnitState::serializeJson()` implementation. This removes the per-stack
JSON tree and parsing on search snapshots without changing runtime battle
logic. Four current-source runs after 100,000 `DEFEND` decisions measured 500
captures each at 11.7–12.5 μs (median 12.0 μs), and 500 restores each at
55.4–57.0 μs (median 56.1 μs). The previous JSON prototype measured
17.0–17.9 μs captures and 54.5–56.5 μs restores. Typed capture is consistently
faster in this fixture; restore remains in a similar range. The current action
loop ranged from 41,784 to 42,453 decisions/s across four runs.
Larger battles and
more controlled benchmarks are still needed. Replaying a native ranged attack
(including random damage and shot use), retreat, and surrender produced
identical fingerprints/results after restore. The surrender branch also
confirmed that restoring returns its gold cost.

Snapshots represent policy decision points and terminal battle results,
including retreat/surrender results held by VCMI's battle query. The intended
Gym boundary stops at the battle result, before post-battle confirmation applies
casualties, artifact losses, experience, and other adventure-map effects.
`BattleGymSession` now has a synchronous C++ observation, legal-action, step,
snapshot, restore, reset-to-initial, undo, state-hash, and terminal outcome
comparison with VCMI's battle action controller across siege, hero spells,
manual healing, and obstacles. Spell-created obstacle snapshots separately
preserve VCMI's `removeOnTrigger` and `revealed` runtime flags, which are omitted
by the upstream binary serializer; hash changes, restore, and cross-runtime
clone are checked. Siege fixtures support native Fort/Citadel/Castle levels,
and observations expose the town-calculated tower and keep damage ranges used
by VCMI's damage resolver. The scenario schema supports native armies,
selectable hero types, hero battle inputs, VCMI artifacts, loose/tight
formation, terrain selection, an optional fixed VCMI battlefield, and a basic
siege setup. Each army stack can select its VCMI slot, including gaps, while
the default maps vector order to native slots. Siege setup can select built
building IDs from the town's native catalog. Battlefield selection follows
VCMI's terrain and seeded-random rules by default; an explicit entity ID pins
it for controlled scenarios.
The headless fixture can replace the initial random static obstacles with
explicit VCMI catalog IDs and positions, including an empty list to produce a
clear battlefield. Native town buildings are exposed in observations.
The Python adapter passes Gymnasium's checker and observation/step/undo/restore
checks for the expanded unit, side, and effective-bonus fields. Its Gym action
space now has a stable structured `BattleAction` schema, while sampling and the candidate mask use
the current legal list without a fixed action ceiling. A
10,000-step run that includes Python conversion, legal-action dictionaries,
state hashes, and observations measured 2,593 decisions/s on the latest
default-mode run on an Apple M4 host (seed 373). A same-fixture 10,000-step run
with `include_persistent_script_state=True` measured 2,625 decisions/s, while
an earlier run with `include_lossless_bonus_data=True` measured 1,845
decisions/s. These are single runs; the script-state payload is small for the
loaded fixture scripts, and mod-specific `DATA` size will affect its cost. The
structured Python action now crosses pybind as a native `BattleAction`; the C++
session checks it against its hashed legal-action candidates. This removes the
Python linear scan for matching a dict back to a candidate. A dispatch-only
10,000-iteration run on a 290-action tactics state measured 8,101 action/undo
cycles/s for native dict dispatch and 8,051/s for candidate indices; simulating
the former Python candidate scan before index dispatch measured 3,052/s. Full
Gym runs on a 288-action fixture remained dominated by observation conversion:
3,000 steps measured 531/s with native dict actions and 539/s with indices.
Use `--dispatch-only --policy last` to isolate action resolution, and compare
`--action-form native`, `index`, or `python_scan`. Native tree search should use
the C++ interface. `render_mode="ansi"` provides a headless text
board from the latest observation, while `render_mode=None` does no rendering
work. The optional lossless channel adds VCMI binary-serialized effective
bonus lists and the recursive raw bonus source graph. The C++ spike compares
each effective record with its native bonus, verifies serialized bonus values,
then checks every source node, parent edge, raw/exported reference, and shared
bonus value before byte-for-byte deserialization round trips. It
remains opt-in due to its measurable observation cost. This payload
is not required for native snapshot/restore and does not make the full
observation Markov-complete.

A separate native snapshot profile compares an empty script state with one
initialized Lua audit context. The latest fixture includes scalar and
cyclic/shared table globals, 256 scalar probes, source-defined closures held in
global tables, mutable closure upvalues, and a live VCMI EventSubscription
whose ApplyDamage callback updates script state. Its 21,085-byte payload
measured 22.73 μs Lua-state capture, 218.71 μs dirty capture, 29.14 μs full
snapshot capture, and 39.90 μs restore with context rebuild; the empty fixture
measured 4.38 μs full capture. The unchanged script tree
and its content fingerprint are cached between snapshots, while snapshots
retain an independent value copy and restore checks that payload's fingerprint. The audit
restores source-defined and runtime-created closure upvalues, including shared
upvalue cells. It also checks dynamic module-cache restore through
`netpacks.BattleStackMoved`, then confirms the restored subscription receives
the native event. These costs do not characterize arbitrary mod script graphs
or large state tables. A mutated snapshot containing valid-hex but invalid Lua
bytecode is rejected during restore preflight with the live battle unchanged;
the same preflight accepts and preserves a valid runtime closure record.

The Gymnasium `BattleGymVectorEnv` supports per-lane snapshot/restore/undo and
routes independent lanes through the C++ worker pool. Its native step result
now includes the next legal-action lists and state hashes together with each
observation, removing the separate post-step inspection dispatch. The Python
binding also packs fixed-size unit and obstacle fields directly into NumPy
arrays instead of first constructing lists of Python scalars. The earlier
three-run `DEFEND` policy measurement processed 1,600 decisions per lane with
full Python observations and legal-action dictionaries; it measured 2,721
aggregate decisions/s with four workers and 2,124/s with one. Those numbers
predate the batched step result and direct array conversion.

The vector Gym adapter now separates search rollouts from episode stepping:
`step_forward()` retains a truncated or terminal child instead of autoresetting
it, so the caller can inspect the leaf and restore its root snapshot. A
two-lane audit verifies different per-lane limits, the first truncation at
`[True, False]`, successful snapshot restore, and ordinary `step()` autoreset.

A three-run vector benchmark used an index-zero policy to avoid candidate
scanning and measured the complete Gymnasium wrapper at 2,718 decisions/s for
one lane, 3,228/s for four lanes (3,092–3,288), and 3,156/s for eight lanes
(3,085–3,179), with default compact observations. A rerun after the batched
step-result change measured 3,219/s for four lanes (3,041–3,229). The optional
lossless bonus graph measured 2,377/s for four lanes (2,341–2,419). Calling
the lower-level pybind native vector step directly with four lanes measured
4,475/s (4,356–4,528) on rerun; it returns raw observations and candidate
dictionaries but skips Gymnasium's candidate validation, observation
formatting, and `info` assembly. The C++ vector result including observations,
transitions, legal actions, and hashes measured 8,182 decisions/s in the
current thread audit. These levels include different boundary/conversion work
and should be compared as such. Reproduce the full wrapper with
`scripts/benchmark-python-vector.py --lanes 4 --workers 4 --steps 800 --repeats 3 --policy first`; add `--include-lossless-bonus-data` for the graph payload, or
`--include-persistent-script-state` for script state, `--include-native-state-payloads`
for both payload families, or `--path native` for the lower-level pybind measurement.

Python vector rollout mode can be measured by adding `--forward-only`. Across
three benchmark invocations (each three repeats) on four lanes, the median of
the per-invocation medians was 3,254 decisions/s with tracked `step()` and
3,320/s with `step_forward()`; the measured ranges of those medians were
3,141–3,266 and 3,277–3,334 decisions/s. The roughly 2% difference is small
because observation formatting and Gymnasium result construction dominate this
Python path. The larger 18.9% gain is in the native C++ search-shaped rollout
measurement below.

A three-run same-host comparison on four lanes and four workers measured a
median 2,712.5 decisions/s with default compact observations and 2,104.2/s
with `--include-lossless-bonus-data` (about 22% lower). The latter includes
both effective lists and recursive source graphs on every observation. This
quantifies the cost of the optional graph payload on the fixture; graph size
depends on scenario and loaded VCMI content. Reproduce by adding
`--include-lossless-bonus-data` to the benchmark command above with
`--steps 800 --repeats 3`.
With the combined payload profile, a same-host four-lane/four-worker comparison
used 1,200 decisions per lane and three repeats. Compact observations measured
3,697 decisions/s (3,554–4,009); the bonus graph alone measured 2,733/s
(2,517–2,737); persistent script state alone measured 3,724/s
(2,733–3,924); and both payloads together measured 2,699/s (2,601–2,757).
The bonus graph accounts for most of the cost on this fixture; the script
payload is small here, though larger or more active mod scripts can cost more.
Reproduce the combined run with
`scripts/benchmark-python-vector.py --lanes 4 --workers 4 --steps 1200 --repeats 3 --policy first --include-native-state-payloads`.

## Action-target audit

An additional target audit probes every battlefield hex for the active
stack's client-enabled movement and shooting actions, VCMI-mechanics-approved
spell destinations, legal healing targets, attackable catapult wall parts, and
client-shaped melee origins. It also enumerates both stages of Teleport and
Sacrifice, plus the unit-target hexes for Clone and Hypnotize, by applying the
pinned spell mechanics before constructing candidate `BattleAction` values.
The audit now runs 410 passes across 400 distinct decision states. It retains
the sand/no-hero, special creature, `LONG_WEAPON`, siege catapult, two-stage
spell, full spell-catalog, and spell-effect/counter fixtures; it also adds a
scenario matrix across every loaded VCMI terrain/battlefield pair with
battlefields, both formations, seven-stack armies, alternating hero/spellbook
setups, an equipped artifact, and seeded or empty obstacles. The current
catalog produces 14 such terrain/battlefield pairs, 28 scenarios, and 336
decision states; each matrix state receives a full target probe. Spell probes
are seeded from VCMI's client action modes and the complete native hero-spell
eligibility scan, so the audit can detect an omitted spell as well as an
omitted target. Teleport and Sacrifice are tested using the complete two-target
commands sent by the client; intermediate selection messages that the server
also tolerates are excluded. A dedicated `RANDOM_SPELLCASTER` fixture gives the
caster two same-species friendly stacks and enumerates all client-eligible
targets using VCMI's `getRandomBeneficialSpell`; both distinct stack targets
appear in Gym and are accepted by the pinned processor. It then snapshots,
restores, replays, and undoes the random spell branch. Four additional seeded
legal-action rollouts audit 48 new decision states and add 5,778 probes across
six sampled action types. Across 63,148 target probes, the pinned processor
accepted 35,914; every accepted
client-shaped action appeared in the Gym candidate list, and every accepted
branch restored to the identical parent hash (`omitted=0 replay=identical`). A
separate tactics-phase sweep tested 288 canonical move destinations; all 288
were accepted and present in the Gym list.

The Hypnotize/Berserk counter fixture now also advances until the hypnotized
stack receives its controlled turn. The official `BattleAction` factories
use the controller's side for hero and battle-end actions, while unit-action
factories retain the stack's original side; the official melee constructor
also marks a mind-control FIXME. The Gym keeps that pinned 1.7.5 behavior. On
this controlled turn, all 29 exposed actions matched those side fields, were
accepted by VCMI, and passed apply/undo with the parent hash restored. This
checks the controller/player path and native action-side behavior at the point
they interact. A Defend branch from this controlled root also restores to the
same legal-action list and replays to the identical child hash.
The separate `--audit-terrain-spell-cross` mode combines the complete 59-spell
core combat hero-spell catalog with all 14 loaded terrain/battlefield pairs.
Every fixture gives both heroes the catalog spells, Wisdom III, and full mana,
then compares spell and unit observations to VCMI and applies/undoes all 26,187
exposed candidates. Its 26,145 client-shaped spell-target probes were all
accepted by VCMI and present in Gym (`target_omitted=0`). Each pair also cloned
and replayed a branch from its snapshot with an identical child hash. This
crosses terrain and battlefield spell mechanics without holding the audit to a
single terrain fixture. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-terrain-spell-cross`.
The `--audit-obstacle-spell-cross` mode crosses each core static obstacle that
the pinned native `ObstacleInfo::isAppropriate()` accepts on at least one core
terrain/battlefield pair with all 59 core combat spells. Each of the 6,726
obstacle/spell fixtures verifies the obstacle ID, position, and affected hexes
against native VCMI state, applies/undoes all exposed candidates, and compares
the selected spell's client-shaped targets with the native action processor.
All 171,996 target probes were accepted and present in Gym. Snapshot clone,
forward, restore, and replay passed once for each of the 114 applicable core
obstacles (`target_omitted=0`, `replay=identical`). Eleven additional core
catalog IDs have no compatible core battlefield under the pinned native
`isAppropriate()` rule (`core:56`–`core:60` and `core:123`–`core:128`); the audit
reports them separately rather than treating them as battle-usable obstacles.
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-obstacle-spell-cross`.
The separate `--audit-siege-spell-cross` mode combines those 59 combat spells
with Castle fortifications in all nine core town factions. Both heroes have the
full spell catalog. Across the nine battles, 10,146 candidates (including
9,588 hero-spell and catapult actions) passed apply/undo; all 10,128 client-
shaped targets accepted by VCMI were present (`target_omitted=0`). Every town
fixture's native town/wall observations matched, and its snapshot clone,
forward branch, restore, and replay produced identical hashes. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-siege-spell-cross`.
The `--audit-hero-spell-cross` mode combines all 163 core hero specializations
with all 59 core combat spells (9,617 hero/spell combinations). Both sides have
the full spellbook in each hero fixture. Across 163 battles, 305,829 candidates
passed apply/undo, including 292,562 hero-spell candidates; all 305,339
client-shaped targets accepted by VCMI were present (`target_omitted=0`). Every
hero fixture also cloned and replayed its snapshot branch with an identical
child hash. This exposes hero-specific spell bonuses and their target effects
to the same native oracle. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-spell-cross`.
The spell-catalog state includes focused checks for Clone, Hypnotize, Slow,
Blind, Disrupting Ray, and Forgetfulness.

The `--audit-creature-spell-cross` mode crosses all 145 core army creatures
with all 59 core combat spells, for 8,555 single-spell battle fixtures. Both
heroes receive only the selected spell, Wisdom III, and full mana; the same
creature is placed on both sides. Every fixture compares spell, hero, and unit
observations to VCMI and applies/undoes every exposed candidate. The run checked
730,558 candidates, including 81,727 hero-spell candidates. A complete spell
row and creature column receive the client-shaped target oracle and snapshot
clone/forward/restore/replay checks: 203 fixtures, 18,251 probes, and all
12,860 targets accepted by VCMI present in Gym (`target_omitted=0`). This adds
creature/spell target and bonus interactions to the existing hero/spell and
terrain/spell audits; it does not cross spells with every hero, artifact, skill,
terrain, or siege setup. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-creature-spell-cross`.
The `--audit-creature-spell-target-cross` variant runs the target oracle and
snapshot/clone/forward/restore/replay check on all 8,555 pairs instead of one
complete spell row and creature column. Its full run passed 1,008,453 client-
shaped target probes; all 690,384 targets accepted by VCMI were present in the
Gym, and all 8,555 parent snapshots reproduced their forward child
(`target_omitted=0`, `replay=identical`). This expands target parity across
creature-specific spell abilities and hero spells in the same native battle.
The long-weapon fixture moves the stack toward native two-hex attack lines,
since walking toward the nearest point on an enemy can stop in a position that
has no valid long-weapon geometry.

The `--audit-artifact-spell-cross` mode crosses all 120 individually equipable
core artifacts with all 59 core combat spells, for 7,080 fixtures. The attacker
equips one artifact; both heroes receive the selected spell, Wisdom III, and
full mana. Every fixture checks the native artifact and spell observations and
applies/undoes every exposed legal candidate. The run checked 359,650
candidates, including 99,547 hero-spell candidates. A complete artifact row
and spell column receive target-oracle and snapshot/clone/forward/restore/replay
checks: 178 fixtures and 7,023 probes, all accepted by VCMI and represented in
Gym (`target_omitted=0`, replay hashes identical). Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-spell-cross`.
This covers each artifact/spell pair individually; it does not combine them
with every hero specialization, skill, terrain, battlefield, or siege setup.

The `--audit-artifact-pair-cross` mode equips every distinct pair among the 120
individually equipable core artifacts, for 7,140 controlled two-artifact
fixtures. The generated hero's starting equipment is cleared first, so the
observation must contain exactly the requested pair or a matching VCMI
combination item. Each fixture compares VCMI's resulting worn/backpack
loadout and bonus/hero observations, then applies and undoes every exposed legal
candidate. The run checked 264,469 candidates. The first artifact row also gets
target-oracle and snapshot/clone/forward/restore/replay checks: 119 fixtures,
3,885 probes, all accepted by VCMI and present in Gym (`target_omitted=0`, replay
hashes identical). No pair assembled into a combination artifact in this
catalog pass. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-pair-cross`.

The `--audit-artifact-triple-cover` mode adds one deterministic, distinct third
core hero artifact to every pair above. It creates 7,140 three-artifact battle
setups, checks that VCMI preserves each requested loadout, compares native hero
and bonus observations, and applies/undoes every exposed legal candidate. One
fixture per pair row also receives snapshot/clone/forward/restore/replay checks;
the first row receives the native action-target audit. This is a covering set
for artifact pairs inside a three-item loadout, not an exhaustive enumeration
of all possible three-artifact combinations. This run produced 7,080 distinct
three-item loadouts covering all 7,140 artifact pairs, checked 267,006 legal
candidates, and passed snapshot/clone/forward/restore/replay on 119 fixtures.
The target oracle checked 3,920 probes across the first artifact row; all were
accepted and represented (`target_omitted=0`, replay hashes identical). Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-triple-cover`.

The `--audit-combined-artifacts` mode separately equips all 12 core hero
combination artifacts directly, with their native component sets ranging from
two to nine parts. The scenario clears the map hero's starting items first;
the audit checks that VCMI creates a combined instance with its component
state, compares hero and bonus observations, and applies/undoes all legal
actions. It checked 480 candidates. All 12 configurations also passed
snapshot/clone/forward/restore/replay; their target oracle accepted and exposed
all 432 probed targets (`target_omitted=0`, replay hashes identical). This uses
the combined artifact as a battle loadout; map-side assembly interactions stay
within VCMI and are outside the battle Gym. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifacts`.

The `--audit-combined-artifact-cross` covering array adds core hero type,
secondary-skill level, combat spell, and combination artifact to the same battle
fixture. It uses 14,154 fixtures to cover all six pairwise catalog products:
hero/skill, hero/spell, hero/artifact, skill/spell, skill/artifact, and
spell/artifact (31,937 pairs total). Every fixture checks native hero, spell,
unit, artifact, and bonus observations and applies/undoes every exposed action.
The run checked 699,885 candidates, including 131,593 hero-spell actions. One
fixture for each combination artifact also receives target and snapshot
clone/forward/restore/replay checks: 12 fixtures, 749 probes, all accepted by
VCMI and represented in Gym (`target_omitted=0`, replay hashes identical).
This is pairwise coverage, not the full 9.7-million-case four-way product.
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-cross`.

The `--audit-combined-artifact-creature-pairs` mode extends the same matrix
with every core army creature and each valid core terrain/battlefield pair,
checking all fifteen pairwise catalog products among heroes, creatures, skill
levels, spells, combination artifacts, and terrain/battlefield. It used 25,147
fixtures and covered 84,529 catalog pairs. Every fixture compared native
battle context, hero, unit, spell, artifact, and bonus state and applied/undid
all exposed actions. The run checked 2,168,423 candidates, including 234,946
hero-spell actions. Each of the 12 combination artifacts also received
snapshot/clone/forward/restore/replay and target checks: 1,748 probes, all 1,004
VCMI-accepted targets represented in Gym (`target_omitted=0`, replay hashes
identical). This is pairwise coverage rather than the full six-way product.
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-creature-pairs`.

The `--audit-skill-spell-cross` mode crosses all 84 core secondary-skill levels
(including Tactics) with all 59 core combat spells, for 4,956 fixtures. Each
side has the selected spell and skill level with full mana. Every fixture checks
native skill, spell eligibility, hero, and unit observations, then applies and
undoes every exposed legal candidate. A complete skill row and spell column
also receive target-oracle and snapshot/clone/forward/restore/replay checks.
This specifically exercises Wisdom-gated spell access and spell effects altered
by skill levels. The run checked 227,700 candidates, including 47,409 hero-spell
candidates; its 142 target/replay fixtures checked 5,264 probes, all accepted by
VCMI and represented in Gym (`target_omitted=0`, replay hashes identical).
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-skill-spell-cross`.

Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-core-creatures`
for a separate loaded-roster pass. It covers all 145 core-scope creatures
usable in army slots; five native war-machine entities are excluded because
VCMI creates them from hero equipment or siege setup. In a no-hero, empty-
obstacle mirror matchup, the audit applied and undid 10,693 legal candidates,
then tested 15,794 client-shaped target probes. The native processor accepted
10,403 probes, all represented in Gym (`omitted=0`, replay hashes identical).
This covers the core creature catalog at one baseline scenario per creature,
not the cross-product of creature abilities with spells, heroes, artifacts,
terrain, and siege conditions.

Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-catalog`
to sweep hero combat inputs. It checks all 27 non-Tactics core secondary skills
at each of VCMI's three levels, Tactics at levels 1–3, all 120 core artifacts
that VCMI allows a hero to equip individually, and all 163 core hero types. Across
these 367 setups, 12,963 candidates passed apply/undo and all 11,862 probes
accepted by VCMI's target oracle were present (`omitted=0`, replay hashes
identical). Each fixture isolates one skill level, one artifact, or one hero
type in the same baseline battle; skill/artifact combinations, artifact sets,
hero specialization triggers, and siege interactions still require separate
cross-product coverage.

The `--audit-hero-creature-cross` mode crosses all 163 core hero types with all
145 core creatures that can occupy an army slot, for 23,635 battles. Each battle
checks hero/context and unit observations against live VCMI objects, validates
hero spell eligibility, and applies/undoes every exposed action; 1,765,421
candidate applications covered seven action types. It also runs the full
client-shaped target oracle across one complete hero row and one complete
creature column. Those 307 states produced 21,001 probes, and every one of the
15,610 probes accepted by VCMI appeared in Gym (`target_omitted=0`). Each of the
307 oracle states also cloned with identical legal actions, then matched the
same child hash after forward execution, restore, and replay. This verifies
hero-specialty and creature-bonus interactions in the native state across the
full pair matrix without repeating the expensive board-wide target oracle for
every pair. It still fixes each side to one stack, uses no artifacts or siege,
and does not cross the pairs with terrains, spells, or town buildings. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-creature-cross`.

The `--audit-hero-artifact-cross` mode crosses all 163 core hero types with the
120 core artifacts VCMI permits a hero to equip individually, for 19,560
battles. It checks native hero and unit observations, spell eligibility, and
apply/undo for every pair; 697,966 candidate applications covered four action
types. One full hero row and artifact column also receive target-oracle and
clone/forward/restore/replay checks. Those 282 states produced 9,127 probes,
all accepted by VCMI and all present in Gym (`target_omitted=0`); each clone
replayed to the same child hash after restore. This specifically combines hero
specialties with artifact bonuses and artifact-granted battle effects. The
fixture uses one baseline creature stack per side and one artifact at a time;
artifact sets and combinations with other skills, creatures, terrain, or siege
remain separate dimensions. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-artifact-cross`.

The `--audit-hero-skill-cross` mode crosses all 163 core hero types with all 84
core secondary-skill/level combinations, including Tactics at levels 1–3, for
13,692 battles. Each state checks native hero and unit observations, hero spell
eligibility, and every exposed action through apply/undo; 482,561 candidate
applications covered four action types. A complete hero row and skill column
also receive target-oracle and snapshot clone/replay checks. Those 246 states
produced 7,921 probes, all accepted by VCMI and all present in Gym
(`target_omitted=0`); every clone replayed to the same child hash after restore.
This combines hero-specific specialties with each secondary skill, including
specialties that modify skill-derived combat bonuses. It uses one baseline
creature stack per side and does not add artifacts, other skills, spells,
terrain variants, or siege. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-skill-cross`.

The `--audit-hero-creature-artifact-skill-pairs` mode extends those separate
marginal crosses to all six pairings among 163 core heroes, 145 army creatures,
120 individually equipable hero artifacts, and 84 secondary skill/level setups.
It builds 33,408 battles: a full hero × creature matrix plus 9,773 supplemental
artifact × skill fixtures for pairs absent from that matrix's assignment. Every
exposed action in all fixtures passed native apply/undo, totaling 2,121,081
candidate applications. The complete pairwise matrix records 96,547 distinct
catalog pairs. On 346 selected fixtures, the client-shaped target oracle
probed 22,353 actions; every one of VCMI's 16,962 accepted targets appeared in
Gym, and snapshot/clone/forward/restore/replay reproduced the same child hashes
(`target_omitted=0 replay=identical`). The battle fixes one creature stack per
side, one artifact and one skill on the attacking hero, and the default terrain
and battlefield. This covers every pair among those four dimensions, not their
full four-way Cartesian product or combinations with spellbooks, terrain, or
siege. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-creature-artifact-skill-pairs`.

The opt-in `--audit-skill-artifact-cross` mode closes the skill-by-single-
artifact pairwise gap: it tests all 84 skill-level setups against all 120
individually equipable artifacts, for 10,080 battles. Across this cross-product,
358,614 candidates passed apply/undo and all 328,374 client-shaped target
probes accepted by VCMI appeared in Gym (`omitted=0`, replay hashes identical).
The fixtures use the same baseline army and do not cross these pairs with hero
specializations, other creatures, spellbook configurations, terrains, or siege
states.

This audit follows the action families exposed by VCMI's
`getClientActionsForStack` and applies its client target rules before comparing
with server processing. Movement clicks are canonicalized through the pinned
client's `toWhichHexMove` before probing, since the server also accepts some
noncanonical destinations for double-wide units. A server processor can
accept malformed or non-client inputs as no-op/complaint paths, so processor
acceptance alone is not a definition of a selectable Gym action. The audit
establishes target coverage only for these generated decision states; the full
battle ruleset, scenario space, and cross-product of abilities and effects
still need wider coverage.

The siege scenario now accepts `townFactionId`/`town_faction_id`, resolved
through VCMI's loaded faction catalog. The sentinel `-1` selects the built-in
Castle fixture. A second siege fixture selected a different native VCMI town
faction, verified that the faction reached the defended `CGTownInstance`,
matched the exposed faction ID and VCMI-computed tower/keep damage ranges, then
cloned, stepped, and undid to the identical parent hash. This exercises one
alternate faction setup; a snapshot from that Rampart battle was rejected by
a Castle runtime before its state changed. This does not cover every town's
unique battle effects.

Siege configuration can also provide native `BuildingID`s from the selected
town's catalog, alongside the Fort/Citadel/Castle shorthand. A Castle fixture
selected one additional catalog building; the spike verified the building in
the live `CGTownInstance` and `town_buildings` observation, cloned across
runtimes, and rejected its snapshot in the same town setup without changing
the target hash. Python's `list_town_buildings()` exposes each loaded ID and
JSON key. This is fixture evidence for arbitrary catalog membership and state
transfer, not by itself a cross-product audit of every town-specific building
effect.

The separate `--audit-siege-catalog` mode now closes that town/building
coverage gap: it tests all nine core factions with a VCMI town across four
fortification levels, then adds every other native building from that town's
catalog individually. The current run covered 1,296 fixtures (including 1,260
building cases), applied/undid 44,064 legal candidates, and probed 41,472
client-shaped targets; every target accepted by VCMI was present, and clone /
replay hashes matched (`omitted=0`). These are one-factor building fixtures;
they do not combine multiple special buildings with every army and hero.
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-siege-catalog`.

`--audit-creature-siege-cross` adds the army creature dimension: all 145 core
creatures usable in army slots are crossed with all nine core town factions
under Castle fortifications, for 1,305 battles. Each side uses 1,000 of the
same creature so the Castle towers do not end fragile-creature fixtures before
the first policy decision. The latest run applied/undid 91,720 legal candidates
and probed 137,629 client-shaped targets; all 89,110 targets accepted by VCMI
were present (`omitted=0`), with identical clone and replay hashes and no
terminal-at-reset fixtures. This crosses creature abilities with town-faction
and Castle tower rules; it keeps heroes absent and does not combine each
creature with every town building, hero specialization, or fortification
level. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-creature-siege-cross`.

The `--audit-hero-siege-cross` mode fills the hero/siege interaction gap. It
crosses all 163 core hero types, nine core town factions, and four native
fortification levels (none, Fort, Citadel, Castle), for 5,868 complete battle
setups. Both sides use the selected hero type, so VCMI evaluates each hero's
native specialty in both battle roles. Every setup compared the hero, town,
fortification, and unit observations to live VCMI state and applied/undid all
392,645 exposed legal candidates. A 198-state slice covers every hero with
Castle fortifications in one town and every town/fortification pair with one
hero; its 13,151 client-shaped target probes found all 11,562 native-accepted
actions in Gym (`target_omitted=0`). Those states also passed snapshot clone,
forward, restore, and replay checks with identical hashes. This crosses hero,
town faction, and fortification level together; it does not add all artifacts,
creatures, skills, spells, obstacles, and buildings to the same product.
Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-siege-cross`.

The `--audit-artifact-siege-cross` mode crosses all 120 individually equipable
core hero artifacts with the same nine towns and four fortification levels, for
4,320 controlled loadouts. The attacker equips exactly the selected artifact;
each fixture compares VCMI's artifact, bonus, hero, town, and unit observations,
then applies and undoes all 368,163 exposed legal candidates. A 155-state slice
covers every artifact under Castle fortifications in one town and every
town/fortification pair with one artifact. Its 12,613 target probes were all
accepted by VCMI and represented in Gym (`target_omitted=0`); snapshot clone,
forward, restore, and replay hashes matched for every slice state. This closes
the single-artifact × town × fortification cross. Artifact pairs and
combination artifacts crossed with heroes, creatures, special buildings, and
other siege dimensions remain open. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-siege-cross`.

The `--audit-artifact-pair-siege-cross` mode extends this to every unordered
pair of the 120 individually equipable core artifacts. Its 7,140 battles use a
cyclic assignment of town faction and fortification level, and assert complete
pairwise coverage for artifact pairs (7,140), artifact/town (1,080),
artifact/fortification (480), and town/fortification (36). The fixtures
applied/undid 609,935 candidates and checked each configured loadout plus its
native bonus observation. The 119-state first-artifact row received full
target, clone, forward, restore, and replay checks: all 9,781 probes were
accepted by VCMI and present in Gym (`target_omitted=0`, identical hashes).
No tested pair was automatically fused into a combination artifact. This is
pairwise coverage across two individual artifacts and siege context; it does
not enumerate every artifact pair under every siege configuration or combine
these factors with all hero, creature, skill, spell, terrain, obstacle, and
building choices. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-pair-siege-cross`.

The `--audit-combined-artifact-siege-cross` mode covers all 12 core combination
artifacts in every town faction and fortification level, for 432 battles. Each
fixture checked VCMI's combined artifact instance and component state, hero and
bonus observations, town and wall state, and apply/undo for all 17,280 legal
candidates. A 47-state slice received target-oracle and snapshot clone,
forward, restore, and replay checks; all 3,232 probes were natively accepted
and present in Gym (`target_omitted=0`, identical hashes). None of these core
combined artifacts is marked fused in this catalog. Hero, creature, skill,
spell, terrain, obstacle, and special-building interactions with these siege
loadouts are not covered by this cross. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-siege-cross`.

The `--audit-combined-artifact-hero-siege-cross` mode adds hero specialization
to the combination-artifact siege coverage with a four-factor pairwise array.
Its 1,956 battles cover all pairs among 163 core hero types, 12 core
combination artifacts, nine town factions, and four fortification levels. Both
sides use the selected hero and combination artifact, exercising each setup in
attacking and defending roles. Every fixture compared native hero, artifact,
bonus, unit, and siege state and applied/undid 73,037 legal candidates. A
174-state hero row/artifact column received target-oracle and snapshot clone,
forward, restore, and replay checks; all 13,820 probes left zero accepted
actions missing from Gym (`target_omitted=0`, identical hashes). The covering
array guarantees all pairwise combinations, not every higher-order tuple of
these four dimensions. It also does not combine them with creature, skill,
spell, terrain, obstacle, or special-building dimensions. Repeat with
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-hero-siege-cross`.

Scenario sides can set all seven starting VCMI resources in `GameResID` order,
with `-1` preserving the generated map default. A tactics-phase fixture sets
attacker gold to zero and then to VCMI's calculated surrender cost; the native
legal-action list omits surrender in the first state and includes it in the
second. Configured resources appear in the native observation and participate
in snapshot compatibility.

The C++ and Python observations now expose the battle tile, town object ID,
replay flag, side player/hero/army object IDs, and VCMI's entire fixed-size
`BattleLayout` (army slots, war machines, commanders, and phase flags). The
spike compares each field against `BattleInfo`/`SideInBattle`/`BattleLayout`
in the ordinary battle, Castle siege, configured-building Castle siege, and
alternate-faction siege. This fills
the native battle-context fields that were missing from policy observations;
the broader bonus/script-state Markov-completeness audit remains open.
The same audit now checks active decision/round/phase, battlefield and terrain,
gate and all wall states, fortification health, town faction/buildings, and the
native tower damage ranges against their live VCMI sources.
The unit runtime counters also expose the exact retaliation-total cache saved
by VCMI; each stack exposes its original `CStack::initialPosition`, whether it
has an attached base stack, and its native stack level, separately from its
current hex. Each side exposes all seven player resources in `GameResID`
order. The native observation audit compares these fields against their live
VCMI objects; the siege audit explicitly requires and checks a negative
tower-position sentinel. It also checks each fighting hero's native type, primary/secondary
skills, morale, luck, mana, artifact slots, instance IDs, and charges, plus each
side's spell counters and used-spell history, in the ordinary and all three
siege fixtures.

## Forward-only search rollouts

`BattleGymSession::stepForward(action_index)` applies a candidate from the
current cached legal-action list without capturing an implicit parent snapshot
or pushing an undo frame. The caller can save one `snapshot()` before a rollout
and `restore()` it afterward. The normal `step()`/`undo()` path remains
available for searches that need to return one edge at a time. A forward step
clears any older undo frames; action values outside the current legal list are
rejected before changing VCMI state. The single and vector Python Gym adapters
also expose this mode as `step_forward(...)` with their ordinary return shapes.

The forward path was checked against ordinary `step()` on the same `DEFEND`
action: transition fields and child hashes matched, the forward path had no
implicit undo frame, and an external root snapshot restored it exactly. Three
same-host runs of the 14-stack, 32-rollout, depth-16 search-shaped benchmark
visited the same 465 nodes. The ordinary per-edge `step()`/`undo()` path
measured a median 3,695 nodes/s (3,626–3,706); forward steps with one root
restore per rollout measured 4,393 nodes/s (4,278–4,403), an 18.9% increase.
Both include legal-action generation and C++ observation extraction at each
node, and exclude policy/value inference. Root restore cost averaged about
3.8 μs per visited node in the forward run, versus about 46.7 μs per node for
per-edge undo. This is one ordinary fixture; spell-heavy states and a real
policy/value evaluator need separate measurements.

Native C++ snapshots can opt in to preserving an already-generated root
legal-action list with `snapshot(true)`; Python exposes this as
`snapshot(preserve_legal_actions=True)`. The cache is a private immutable list
of `BattleAction` values, keyed to the snapshot fingerprint; it is excluded
from state hashes and omitted by default to keep explicit runtime-mutation
synchronization behavior. The 14-stack rollout benchmark compares cached and
uncached root snapshots with the same policy seed and verifies byte-identical
chosen-action traces. The immutable action vector is shared by the session,
undo frames, and opt-in snapshots. Across two A/B samples of this version,
post-restore root action access fell from 32.38–33.31 μs to 0.012–0.018 μs.
End-to-end search throughput varied from -1.5% to +1.2% with full observations
and from -1.4% to +2.4% with bonus details omitted. This reliably avoids root
candidate regeneration, while end-to-end gain remains within run variation on
this fixture.

Legal-action de-duplication and native-action membership now share a compact
open-addressed hash index. It stores full hashes and still calls exact action
comparison for hash collisions, while avoiding one allocated hash-table node
per candidate. Creature spell choices use one reserved vector followed by
sort/unique instead of per-spell tree nodes. The full target oracle now
checks 62,895 probes with zero omitted actions. Recent single-run ordinary
search results remain around 3.8k nodes/s with per-edge undo and 4.5k with
forward root restore; variation across runs is comparable to the measured
change, so this is currently an allocation reduction rather than a claimed
large throughput gain.
Observation construction also reserves unit, obstacle, active-spell, used-spell,
and hero-skill vectors from their native source counts before filling them.
Recent single-run observation timings were 26.4 μs with bonus details and
7.45 μs without them; those values are close to prior measurements and do not
establish a repeatable speedup.

Three consecutive Release headless runs of
`scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 10000`
measured 41,007, 41,394, and 42,561 native decision steps/s on the ordinary
fixture (median 41,394). Snapshot capture measured 11.30, 11.21, and 10.95 μs
(median 11.21); restore measured 29.22, 29.51, and 28.49 μs (median 29.22),
each from 500 samples. The 14-stack search-shaped samples used 32 rollouts to
depth 16 and visited 465 nodes. Per-edge `step()`/`undo()` measured 6,182–6,305
nodes/s. Forward rollouts with one root restore varied from 6,124 to 7,807
nodes/s in the two runs with complete output. Omitting bonus-detail extraction
measured 8,812 and 8,840 nodes/s. These are repeated throughput references,
not a controlled before/after comparison, and exclude policy/value inference.
All runs use the pinned native transition path.

The full native observation includes effective-bonus records for the battle,
armies, heroes, and every unit. Setting `include_bonus_details=False` skips
those records and active spell-effect descriptions while preserving base unit
fields and active spell IDs. On the 14-stack fixture, 500 C++ observations
measured 27.2 μs each with details and 8.95 μs without. In the same one-run,
32-rollout, depth-16 search-shaped comparison, forward rollouts measured 4,286
nodes/s with full observations and 4,679 nodes/s without (+9.2%).

The current four-lane, four-worker benchmark used an index-zero policy,
1,600 decisions per lane, and three repeats. After removing redundant Python
`numpy.asarray` calls for arrays already typed by the native binding, Gym
`step()` with undo measured 4,182 aggregate decisions/s (4,162–4,188) with full
observations and 6,982/s (6,913–7,046) with bonus details omitted. The matching
pre-change run measured 4,002/s and 6,693/s. A cProfile run of 1,000 four-lane
steps counted 467,000 rather than 911,000 `numpy.asarray` calls; the
observation schema and returned array dtypes remain unchanged. The lower-level
native batched path measured 11,020/s (10,813–11,325) with undo and 11,973/s
(11,835–12,001) with forward-only steps; those native timings omit Python Gym
formatting and bonus details. Forward-only improved the native path by 9.0%
on this fixture. Reproduce the Gym measurement with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1600 --repeats 3 --policy first`,
add `--omit-bonus-details` for the lean observation, and add
`--path native --omit-bonus-details` (plus `--forward-only` for the last
number) to measure the lower-level path. These aggregate fixture rates exclude
policy inference and do not predict throughput for different battle or bonus
states.

A transition-only native vector method was added for tree-search edges that
need only the reward/terminal transition. On the same four-lane, four-worker
fixture and 1,600 steps per lane, the existing native forward path returned
observations, legal actions, and hashes at 11,973 decisions/s (11,835–12,001);
`stepForwardTransitionsParallel()` returned only transitions at 25,827/s
(25,444–25,865), about 2.16x faster. The latter still advances the exact same
VCMI state: a persistent parity audit compares every transition field and
resulting state hash against the full path, checks paused lanes and rejects an
invalid batch before mutation. Search callers own root snapshots and can
inspect observations, actions, or hashes only at selected nodes. This is a
native edge rate, excluding policy inference and snapshot capture/restore, and
is specific to this fixture and host. Reproduce the transition-only run with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1600 --repeats 3 --policy first --path transitions --omit-bonus-details`.
The ordinary Python Gym `step()` continues to return full observations and
`info`.

After adding asynchronous vector operations and per-lane episode limits, the
synchronous Python Gym path measured 7,027 decisions/s (6,894–7,056) on the
four-lane, four-worker lean fixture with 800 decisions per lane and five
repeats. The previous 1,600-step-per-lane run measured 6,982/s; the ranges
overlap, though run lengths differ. Reproduce with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 800 --repeats 5 --policy first --omit-bonus-details`.
The vector observation was then changed to Gymnasium's standard recursive
`batch_space` layout (fixed fields batched, ragged `Sequence` fields retained
per lane). The same benchmark measured 8,250 decisions/s (7,531–8,335) after
that change. The samples are host/scheduler-sensitive; the added recursive
batching did not reduce throughput on this run.

Native worker scaling used eight independent lanes with index-zero actions,
1,000 decisions per lane, three repeats, lean observations, and the forward
path. Aggregate throughput was 8,507 decisions/s with one worker, 10,902/s
with two, 12,398/s with four, and 12,568/s with eight. A separate 16-lane,
16-worker run completed at 12,955/s (12,540–13,067). The vector runner accepted
worker counts through the requested lane count; this machine's fixture showed
little gain above four workers. These rates describe this host and battle
fixture, not a fixed engine thread ceiling.

A fresh eight-worker stress run used 1,000 decisions per worker during
content-library initialization, independent battle setup, mixed legal-action
play, vector stepping, and snapshot replay. All concurrent initializations
returned the same `GameLibrary`; direct runtimes reached 59,859 decisions/s
(2.79x the sequential batch), and vector lanes reached 28,405/s (2.17x).
The 8,000 mixed-action transitions covered eight native action types (retreat,
surrender, hero spell, walk, wait, defend, walk-and-attack, and shoot), 138
episode resets, and matched each sequential lane's final hash. A further 1,600
snapshot/restore/replay decisions ran concurrently at 7,729 decisions/s;
parent and child hashes, legal actions, and transitions matched. The full Lua
state audit, ERM translation check, and concurrent script-context
creation/destruction check passed as well.

The same full audit at 16 workers also passed: concurrent content
initialization, lane hashes, the 16,000 mixed-action transitions, 3,200
snapshot replays, Lua snapshot state, and script-context lifetime all matched.
Direct runtimes reached 64,885 decisions/s (3.03x sequential), vector lanes
reached 33,851/s (2.63x), and snapshot replay reached 9,519 decisions/s.
Throughput still rose from eight to sixteen workers, with sublinear scaling on
this host. Reproduce with
`scripts/run-thread-spike.sh "$HOME/Library/Application Support/vcmi" --workers 16 --decisions 1000`.
These deterministic stress fixtures do not replace ThreadSanitizer or certify
every VCMI registry, resource, platform, or mod callback under arbitrary
concurrency.

## Current pinned-source audit run

A fresh Release run on the pinned `6901839ae9760dfcd1d5ff2c4aa4ef6968fee752`
build used `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 100000`.
The full action-target oracle covered 400 decision states and 63,148 target
probes; all 35,914 targets accepted by VCMI were present and branch replay was
identical (`omitted=0`). Snapshot/restore, terminal and surrender replay,
cross-runtime clone, movement reachability parity, weighted creature spells,
spell-created obstacles, Quicksand reveal, and the 28-scenario terrain /
battlefield matrix passed in the same run.

Two fresh 100,000-decision runs measured 43,036–43,579 native decisions/s.
Snapshot capture measured 11.11–11.26 μs and restore 29.80–29.95 μs; the sample
states contained no spell-created obstacles. A separate search profile in the
same build visited 465 nodes per fixture: the ordinary 14-stack path measured
6,209 nodes/s with full observations and per-edge undo; a caller-owned root
snapshot with forward steps measured 7,646–7,653 nodes/s; adding lean
observations measured 8,920–9,004 nodes/s. Post-restore root legal-action
retrieval took about 32.5 μs when rebuilding candidates and 0.016 μs with a
preserved legal-action hint. Spell-heavy hero fixtures measured 3,057–3,538
nodes/s. Search numbers are
short fixture profiles, separate from the 100,000-decision native loop.

The spike also measures native observation construction separately for the
compact and lossless bonus modes. In the latest 14-stack run, full bonus
details took 23.90 μs per observation, the lean mode took 8.35 μs, and the
lossless bonus payload took 322.52 μs while producing 31,905 bytes of effective
bonus and source-graph data. This excludes pybind conversion and Python
formatting; the lossless option should stay outside a policy hot loop unless
the policy consumes those binary records. Search snapshots continue to carry
the exact native state independently of observation payload selection.
An experimental shared-root serializer then encoded the battle, army, hero, and
stack source graphs in one deduplicated graph. Its audit matched every native
node, parent edge, bonus value/reference, and root ID, and the payload survived
a byte-for-byte deserialize/serialize round trip. On this fixture it reduced
source-graph bytes from 18,743 to 3,755 and source-graph construction time from
190.85 μs to 38.87 μs. Shared lossless observation construction took 168.54 μs
and emitted 16,917 bytes on this run. The C++ environment offers this as an
opt-in observation argument; the Python single and vector Gym adapters now
expose it as `include_shared_bonus_source_graph=True`. It does not change the
default per-entity schema. With lossless bonus output, it replaces repeated
source-graph byte arrays and keeps each entity's root ID in a fixed order.
On the same default battle fixture, three Python single-environment rounds of
100 full `_observation()` calls each measured medians of 607–625 μs with
per-entity graphs and 454–464 μs with the shared graph. That path includes
native observation construction, legal-action retrieval, pybind conversion,
and Gym formatting; the graph payload itself shrank from 20,201 to 3,926 bytes.
This short fixture measurement is a local comparison, not a general throughput
guarantee.

After indexed vector stepping switched to lane-local cached legal-action views,
a fresh 4-lane, 4-worker Python Gym run measured 6,142 decisions/s
(6,048–6,278) across three repeats of 800 steps per lane. It used index-zero
actions, ordinary `step()` with undo enabled, and omitted bonus details. The
measurement includes Python Gym conversion and formatting; compare it as a
local fixture result, not a general speedup guarantee.

Separate catalog audits on the same build also passed: 145 core army creatures
with 10,693 candidates and 15,794 target probes; 367 hero / skill / artifact
setups with 12,963 candidates; and all 10,080 core skill-level × equipable
artifact pairs with 358,614 candidates and 328,374 VCMI-accepted targets.
Each reported zero omitted targets and identical replay hashes. The separate
33,408-fixture pairwise audit covers every hero/creature/artifact/skill-level
pair, and the 8,555-fixture creature/spell audit covers all core creature ×
combat spell pairs. They do not cover the higher-order cross-product of those
dimensions or all combinations with terrain, battlefield, and siege state.

### Baseline Release throughput rerun before direct Gym conversion

On the current macOS arm64 Release build, a fresh 4-lane fixture run used
1,000 steps per lane and five repeats. The transition-only native path measured
27,462 decisions/s (27,414–27,580); the full native forward-result path measured
11,965/s (11,508–12,104), so omitting per-edge observations, legal actions,
and hashes was 2.29x faster in this run. Ordinary Python Gym `step()` measured
6,998/s (6,725–7,038), including its per-step undo snapshot and Gym result
formatting. All three used the index-zero policy and lean observations. The
transition-only path measured 23,608/s with one worker, 26,463/s with two, and
27,462/s with four workers on the same four lanes; four workers improved over
one by 16.3% on this fixture. These fixture rates are machine-specific and
exclude policy inference. Reproduce with:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --path transitions --omit-bonus-details
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --path native --forward-only --omit-bonus-details
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --path gym --omit-bonus-details
```

The same build's native spike now times state hashing separately. On its
initial 14-stack decision state, repeated `stateHash()` calls measured 5.25 μs;
the session snapshot used by hashing measured 3.57 μs and fingerprinting that
immutable snapshot measured 1.26 μs. Repeated hashing and snapshot/fingerprint
sampling preserved the same live-state hash. The public native `stateHash()` is
not memoized: the C++ Gym exposes mutable VCMI runtime objects, and a pinned
artifact snapshot audit directly changes artifact charges and inventory before
checking that the hash changes. A transition-only search should therefore
request hashes only at nodes that need transposition or replay identity.

The snapshot restore profile now reports dense pointer-table usage. The
14-stack fixture decodes 47 serialized pointers into the table's reserved
capacity of 64, so enlarging that reserve would waste memory without avoiding
growth. Inspection also found a redundant `dynamic_cast` in the dense lookup
branch: dense snapshots already identify unique pointers by numeric ID, so the
cast used only by the ordinary map path can be skipped. A 500-restore profile
measured BattleInfo decode at 14.74 μs and full restore at 25.31 μs after this
change, versus 14.82 μs and 25.72 μs in the immediately preceding run. The
decode reduction is small and near run noise; the native replay and 63,148
action-target probes still match. The ordinary map deserializer path retains
its original cast and duplicate-ownership check.

The 14-stack search profile from this run measured 166.75 μs per per-edge
undo node (legal actions 17.36 μs, full observation 59.50 μs, action apply
62.36 μs, undo 27.42 μs). Keeping a root snapshot and forward-stepping measured
138.14 μs/node and 7,239 nodes/s; using lean observations measured
118.89 μs/node and 8,411 nodes/s. In the lean profile, action application was
57.19 μs, legal actions 18.11 μs, observation 41.29 μs, and amortized root
restore 2.25 μs/node. These timings show that repeated state hashing is a
smaller cost than full observation construction in this profile; the largest
gain comes from not building full per-edge results during rollouts.

### Observation cache miss profile

The profiling spike now compares 2,000 lean observations of one unchanged
14-stack state against the observations collected after actions during forward
search. Repeated same-state observations averaged 9.46 μs, while lean
observations in the 465-node forward search averaged 43.19 μs; full bonus
details averaged 57.22 μs. In the unchanged-state sample, native unit stat and
damage getters together took about 1.41 μs per observation. In the lean forward
search they took about 15.34 μs.

The pinned VCMI 1.7.5 implementation explains the difference: `CUnitState`
memoizes derived bonus values by bonus-tree version, and `CBonusSystemNode`
rebuilds its limited/stacked bonus cache after that version changes. A battle
transition can invalidate relevant bonus trees; the first getter after that
change rebuilds the authoritative value, while subsequent reads of the same
state are cheap. Gym observation continues to call the official getters, so it
does not reuse derived values across a transition. For search paths that do not
need an observation at each edge, the transition-only native vector path avoids
paying this extraction cost entirely. This profile is diagnostic and adds no
instrumentation to the regular native Gym or Python extension.

The run also measured 39,229 decisions/s in the native transition loop,
11.67 μs snapshot capture, and 31.23 μs snapshot restore. Reproduce the
observation profile and native spike with:

```sh
scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 1000
```

### Independent Python environments on threads

The single-environment pybind calls now release the GIL around native reset,
step, observation, legal-action inspection, snapshot, restore, undo, and hash
work. A per-environment mutex serializes access to each native battle while
that call runs without the GIL; Python result and array formatting still needs
the GIL. `scripts/audit-python-single-env-threads.py` ran eight paired,
barrier-synchronized batches and matched each of two parallel environments
against its serial replay by observations, rewards, terminal flags, and state
hash.

On the Apple M4 / AppleClang 17 Release build, the complete Python single-env
`step(0)` path measured 8,639 decisions/s for one environment on one thread
(range 8,474–8,683 across five runs, 1,000 decisions/run). Four independent
environments on four Python threads measured 16,966 aggregate decisions/s
(range 14,605–18,010), or 1.96x the one-thread throughput. Runs use the same
seeded fixture on every lane, 32 warm-up decisions per environment, index
actions, and omit action dictionaries from `info`; observations and normal
Gym step results are still produced. The scaling is limited by work that
remains serialized by the GIL and adapter conversion, while the native worker
pool and C++ search interfaces remain available for lower-overhead rollouts.
Reproduce with:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-single-threads.py" --workers 1 --steps 1000 --repeats 5
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-single-threads.py" --workers 4 --steps 1000 --repeats 5
```

### Native action application profile

The same 14-stack, 465-edge forward search now times Gym transition setup,
VCMI's `makePlayerBattleAction`, post-action bookkeeping, and result creation
separately. In a fresh run, the lean path averaged 59.03 μs per applied edge:
0.78 μs before the native call, 56.54 μs in `makePlayerBattleAction`, 1.06 μs
for Gym cache invalidation and pending-spell preparation, and 0.65 μs building
the transition result. The search benchmark's independently timed action call
was 59.07 μs.

The sampled action mix was dominated by movement: 406 `WALK` actions averaged
60.15 μs each, 29 `SHOOT` actions 40.70 μs, nine `DEFEND` actions 24.69 μs,
nine `WAIT` actions 6.48 μs, and nine retreats 9.43 μs. Only three
`WALK_AND_ATTACK` actions appeared, so that category needs a larger sample
before drawing conclusions. A headless server profile counted 1,949 applied
packs over 465 edges, about 4.19 packs per edge; applying those packs to
`CGameState` accounted for about 0.66 μs per edge. That makes pack application
a small part of the measured native action time. The dominant cost remains in
the official action-processing path, including action validation, movement
path handling, and combat triggers. Bypassing that path would risk changing
engine behavior, so this profile does not justify such a shortcut.

These timers are compiled only into the standalone profile spike. Rebuild and
run with the same command above; the result includes the action-type means and
headless pack-application totals.

### Battle-finished early return

A 1 ms macOS CPU sample showed repeated native `battleIsFinished()` checks in
`BattleFlowProcessor::onActionMade()` after each accepted action. In the pinned
implementation, `battleGetUnitsIf()` first evaluates every unit and materializes
the full filtered list, even though the common nonterminal case only needs one
eligible living unit from each side. The eleventh local patch walks
`BattleInfo::stacks` in native order and returns as soon as it finds both
sides. If one side has no eligible unit, it builds the original filtered list
and runs the original clone, summon, and commander result checks. Other
`CBattleInfoCallback` implementations keep the original full scan.

The spike compares the patched result with a reference copied from the pinned
1.7.5 function at 366 points: 336 decision states across the terrain,
battlefield, and formation matrix, 28 points through an ordinary native
victory, and isolated terminal states with only a living clone or only a living
summoned stack. The latter two must resolve as draws under the pinned rules.
All results matched. The full action-target oracle still covered 400 states
and 63,148 probes with zero omitted native-accepted targets, and native victory,
undo, snapshot replay, and result fields all matched. This is a local
semantics-preserving optimization based only on the pinned implementation; the
upstream commit remains pinned and the patch is checked by
`scripts/verify-pinned-vcmi.sh`.

On the same host and fixture, 1,000 forced bonus-tree invalidations followed
by the native battle-finished query averaged about 25 μs; the unoptimized
pinned query measured 44.16 μs. The 14-stack lean forward-search action apply
measured 48.27–50.30 μs per edge across two runs, down from 59.07 μs in the
baseline profile. Search throughput measured 8,110–8,370 nodes/s versus 8,020
before the patch; the basic native decision loop measured 40,149–40,245
decisions/s versus 39,988/s. Those throughput differences are small enough to
be within run noise. The four-lane, four-worker Python Gym fixture measured
6,981 decisions/s (6,966–7,021), overlapping the preceding 6,998/s run
(6,725–7,038); the full Python adapter showed no measurable change. These are
fixture-specific measurements, not a general throughput guarantee.

The follow-up CPU sample showed `battleIsFinished()` on 114 of 2,169 main
thread samples, down from 179 of 2,187 before the early return. The sample
covers the full spike, not just the 465-edge search, so use it as hotspot
evidence rather than as a per-action timing. `battleGetTurnOrder()` and bonus
limiter work remain visible in this sample. A direct query of
`battleGetTurnOrder(turns, 1, 0, -1)` on the unchanged fixture averaged 1.11 μs
when warm and 44.66 μs after each forced bonus-tree invalidation; the selected
next unit remained stable and the battle state hash did not change. The warm
case is cheap, while rebuilding bonus-derived values dominates the invalidated
case. These measurements predate the bonus traversal optimization below and
identify where it can help. They did not justify changing the native
turn-order comparison and tie-breaking rules, including siege, wait, morale,
and side alternation cases.

To separate those costs, the spike also times the native unit getters across
all 14 stacks after invalidating the bonus tree on every sample. Each number is
the average duration for one pass over all stacks; two stable reruns produced:

| Getter | Time per 14-stack pass |
| --- | ---: |
| `willMove(100000)` | 44.2–46.1 μs |
| `willMove()` | 42.7–44.6 μs |
| `canMove(1)` | 43.4–45.8 μs |
| `battleQueuePhase(0)` | 0.099–0.101 μs |
| `getInitiative(0)` | 41.6–44.6 μs |

The standalone queue-phase getter is effectively free beside the bonus-backed
queries. In this fixture, the bonus cache miss and limiter work dominate the
turn-order call. One intervening run had roughly double action latency across
the spike, then returned to the above range on two consecutive runs, so its
getter timings are treated as a host-load outlier. The getter benchmark leaves
the battle state hash unchanged.

### Bonus tree traversal allocation reduction

The twelfth patch rewrites the pinned `getAllBonusesRec()` traversal to append
inherited and local bonuses into the caller's temporary list. Each node records
the list's starting index, recursively appends its parents in the original
order, appends its raw bonuses, then applies that node's original updater to
only the newly appended range. The limiter fixed-point loop and final stacking
remain unchanged. This removes one intermediate `BonusList` per node and the
extra `shared_ptr` copies used to move entries between recursion levels.

The spike now also contains an independent oracle that reproduces the pinned
recursive collection, updater, limiter, and stacking steps. It serializes and
compares the complete effective bonus list from both paths. The normal-victory
branch checked 252 stack bonus lists across 28 decision points; all matched.
The full action-target audit still covered 400 states and 63,148 probes with no
omitted native-accepted targets, and undo/snapshot replay remained identical.

On the same 14-stack fixture, two complete runs before and two after this patch
measured:

| Metric | Before | After |
| --- | ---: | ---: |
| Native action call per edge | 46.66–47.60 μs | 42.13–43.98 μs |
| Full lean transition per edge | 48.25–49.18 μs | 43.68–45.57 μs |
| Turn order after bonus invalidation | 45.77 μs | 38.87–40.51 μs |
| Forward-search throughput | 8,227–8,326 nodes/s | 8,418–8,872 nodes/s |
| Native decision loop | 39,745–40,465 decisions/s | 42,767–43,818 decisions/s |

The measured action path and turn-order query improved alongside the exact
bonus-list comparisons. These fixture-specific timings vary with host load and
do not guarantee the same gain for every battle composition.

The four-lane, four-worker Python Gym benchmark measured a 6,990 decisions/s
median over five runs (5,815–7,073), versus the earlier 6,981/s median
(6,966–7,021). The native improvement is not measurable end-to-end through
this adapter yet; run-to-run spread is larger than the observed difference.

### Single-environment C++ Gym conversion

The single-environment Gym adapter now uses the same direct C++ observation
formatter as vector stepping. Its native step binding returns the next Gym
observation, legal-action list, and state hash alongside the transition, so
Python no longer builds an intermediate raw-observation tree or separately
fetches each result field after an accepted action. The Python layer still
applies episode limits, reward perspective, and Gym info semantics.

On the current macOS arm64 Release build, three 10,000-step runs with seed 373,
full bonus details, and the `defend` policy measured 4,310–4,355 steps/s
before this change (median 4,353) and 5,600–5,685/s afterward (median
5,618), about a 29% increase. All runs ended with 55 legal actions and passed
`observation_space.contains()`. The reference and direct paths were compared
field by field across four bonus/payload configurations, regular and
forward-only steps, and both index and native `BattleAction` input. The Gym
contract audit also checks single-environment undo, snapshot restore, and
deterministic replay through both action forms. These measurements cover the
default fixture and do not include policy inference.

The current adapter separates observation cost from Python action-object
conversion. Before compact observations became the default, three 10,000-step
runs with seed 373 measured 4,916–4,987 steps/s (median 4,968) with full bonus
details and candidate dictionaries.
Using `action_encoding="index"` with
`include_legal_actions_in_info=False` keeps the legal-action mask/count and a
NumPy array of native action types in `info`, and raises throughput to
5,215–5,298/s (median 5,293). `legal_actions()` still returns full native
actions on demand. Disabling `include_bonus_details`
with full action dictionaries measured 6,800–6,828/s (median 6,803); omitting
both details and action dictionaries measured 7,315–7,379/s (median 7,361).
All four paths used the same defend policy, ended with 55 candidates, and
passed `observation_space.contains()`. The compact action mode improves this
fixture by about 6.5% with full details and 8.2% without them. Descriptive
effective-bonus details account for the larger cost. Reproduce with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python.py" --steps 10000 --seed 373`; add `--include-bonus-details` for the expanded observation and `--omit-legal-action-dicts` to compare the compact action path. These are
host-specific rollout measurements and exclude policy inference.

The vector Gym has the same opt-in compact legal-action metadata. On this
macOS arm64 Release build, three four-lane/four-worker runs with 800 decisions
per lane and the `defend` policy measured 4,916–5,077 aggregate decisions/s
(median 4,932) with standard bonus details and action dictionaries. Omitting
the dictionaries measured 5,340–5,486/s (median 5,358). With bonus details
disabled, full dictionaries measured 6,479–6,960/s (median 6,832), and compact
metadata measured 7,348–7,543/s (median 7,405). The action-dictionary reduction
was about 8.6% with details and 8.4% without them; omitting descriptive bonus
details produced the larger gain. Reproduce with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 800 --repeats 3 --policy defend`; add `--include-bonus-details` for the expanded observation or `--omit-legal-action-dicts` to compare compact action metadata. These fixture rates exclude policy inference and vary with scheduling.

The compact vector result path now carries per-lane action-type arrays through
the C++ `StepResult` instead of copying full `BattleAction` vectors after each
step or during compact inspection. Indexed vector steps also apply the cached
action by its lane-local index, avoiding a temporary copy of that action. Full
action-object results retain the original interface. Two fresh five-repeat
throughput batches varied enough that they do not establish a rate change, so
the prior numbers above remain the baseline and no speedup is claimed here.

### Python Gym adapter profile

Before fusing observation conversion, the same four-lane/four-worker fixture
measured 30,176 decisions/s for `--path transitions`, 11,393/s for native
full-result `--path native`, and 7,075/s for `--path gym`. The native and Gym
paths both retain per-step undo; the Gym path also validates actions and builds
Gym rewards and info.

The vector Gym wrapper now asks pybind to convert `BattleGymObservation`
directly to the public Gymnasium dictionary in C++. The existing raw Native API
keeps its original format. This removes the intermediate raw Python object tree
and avoids running `_format_observation()` on every lane after every action.
The output still follows the same Gym observation space.

Three five-repeat runs with compact observations measured medians of
9,976–10,055 decisions/s (9,512–10,131 across individual runs), up from the
pre-converter 7,075/s, about 42% on this fixture. With full bonus details
explicitly enabled, a fresh five-repeat run measured 7,126/s (7,054–7,172): the
descriptive effective-bonus and active-spell-effect records still take enough
work to mask most of the formatter gain. Compact observations are now the
default; callers that need the descriptive records can select
`include_bonus_details=True`. The native full-result
path measured 11,393/s and the transition-only path 30,176/s in the same
baseline run. A cProfile run of 100 four-lane steps recorded 0.038 s in the
Gym `_step()` call tree, down from 0.066 s; only eight
`_format_observation()` calls remained for initial/reset observations, down
from 408 calls including every step. These profiled timings are diagnostic.

[`check-python-observation-parity.py`](../scripts/check-python-observation-parity.py)
compares the direct C++ format with the previous Python formatter in four
bonus/payload modes for both regular and forward steps. It checks every
observation field, array shape and dtype, values, transition, legal-action list,
and hash; all comparisons matched. The observation-space check also passes with
episode time limits and their final-observation/elapsed-step fields. The
transition-only C++ path remains the high-throughput route for tree search,
while ordinary Gym callers now avoid the per-step Python formatting pass.

A fresh five-repeat comparison on the same four-lane/four-worker vector Gym
fixture used 1,000 decisions per lane, compact observations, and the
index-zero policy. Returning full legal-action dictionaries measured a median
7,489.7 decisions/s (7,112.0–7,545.6); returning only candidate count, action
types, and mask measured 8,313.9/s (8,181.1–8,388.4), an 11.0% increase.
Using `step_forward()` instead of retaining one implicit undo frame per
decision measured 7,949.6/s with dictionaries and 8,746.3/s without them.
Combining both options was 16.8% faster than the ordinary full-info `step()`
path in this run. These options keep native candidate generation and battle
processing intact. The compact-info option suits policies that select from
candidate indices or request full candidates only for selected nodes; callers
that need every candidate each turn should keep the default dictionaries.
Forward-only rollout requires a saved root snapshot for rollback. Reproduce
with these commands:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --omit-legal-action-dicts
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --forward-only
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 1000 --repeats 5 --policy first --forward-only --omit-legal-action-dicts
```

These host-specific measurements exclude policy inference and branch snapshot
capture/restore.

### Fresh native Release measurement

A fresh Release spike on the Apple M4 / AppleClang 17 host ran 100,000 native
`DEFEND` decisions at 43,081 decisions/s. In the ordinary 14-stack search
fixture, branch-and-undo measured 6,209 nodes/s; forward steps with one cached
root snapshot measured 7,581 nodes/s, and the lean-observation forward path
measured 8,576 nodes/s. Full and lean observations measured 59.68 and 43.84
μs/node. Snapshot capture and restore measured 11.81 and 30.10 μs. The full
correctness pass also covered 400 action-target states and 63,148 probes with
zero omitted native-accepted targets. These are fixture and host specific; the
direct decision loop excludes candidate generation and Gym observations.

### Dense-ID snapshot decoding and restore profile

Gym snapshot decoding now uses payload-bounded dense pointer IDs for the
serializer's sequential object IDs. This path is opt-in for Gym snapshots;
ordinary VCMI deserialization retains its generic pointer maps. On the same
14-stack fixture, four Release runs measured 26.20–26.97 μs per restore,
compared with 29.32–29.48 μs before the lookup change. Battle payload decoding
fell from 16.13–16.16 μs to 13.64–14.19 μs. Invalid IDs outside the payload
bound are rejected before the live battle is replaced.

An opt-in lifecycle profile on the Apple M4 / AppleClang 17 Release build
measured 11.34 μs to capture and 26.32 μs to restore the 14-stack, 1,677-byte
battle payload. Across 500 restore samples, decode took 13.65 μs; replacing the
live battle took 5.99 μs, including 2.50 μs clearing its old stacks; and
rebuilding the new bonus links took 4.32 μs. That relink time included 3.08 μs
for army links, 1.05 μs for stack links, and 0.15 μs exporting battle bonuses.
The remaining replacement time includes the old battle's non-stack teardown
and pointer replacement. Splitting that teardown showed 3.10 μs in the root
bonus-node destructor, of which 3.09 μs came from detaching children; 2.76 μs
was spent removing propagated bonuses from the old root, which is immediately
destroyed during snapshot replacement.

The sixteenth patch marks only a Gym snapshot's old `BattleInfo` root for
replacement teardown when it has no propagation parent. It still removes army
links and invalidates surviving army subtrees, then rebuilds them under the new
battle. In paired 500-sample runs on the same fixture, restore fell from
26.33 μs to 24.52 μs; battle replacement fell from 6.04 μs to 3.16 μs, and root
bonus teardown fell from 3.10 μs to 0.07 μs. Snapshot hashes, bonus-source
graphs, native action replay, and terminal branches remained identical. The
four-worker replay audit passed 800 decisions with identical parent/child
hashes, legal actions, and transitions; the C++ clone/forward API smoke and
Gymnasium contract also passed. These measurements are fixture and host
specific. Profiling hooks are only activated by the spike and add no clock
reads to normal Gym restore.

The post-change 100,000-decision native loop measured 44,211 decisions/s; that
run measured 11.20 μs to capture and 22.60 μs to restore. After adding timer
state to snapshots, a 100,000-decision rerun measured 43,868 decisions/s,
11.57 μs capture and 22.90 μs restore. The C++ API smoke mutated the timer
handler's timer, update-throttle and end-turn maps plus each player's timer
fields, then restored and replayed an action to the identical child hash. This
small difference is within run-to-run variation on this fixture. An earlier dense-ID
build measured 42,250 decisions/s. This snapshot teardown change does not
alter forward battle transitions. These fixture and host-specific numbers use
different code paths and should not be compared as one end-to-end throughput
number.

### Snapshot-rooted branch profile with hero spells

[`benchmark-search-state.py`](../scripts/benchmark-search-state.py) compares
legal-action generation and snapshot-rooted forward/restore on the default
fixture and on a spell-heavy decision. The second scenario equips the attacker with a
spellbook, full mana, and every ordinary combat spell in the loaded `core`
catalog, then advances through tactics to a hero spell decision. This profile
uses only core catalog data and VCMI's native legal-action generator.

The legal-action cache is explicitly invalidated by restoring a snapshot
captured without cached actions. The cold-generation timer starts after that
restore and stops after `legal_action_types()` returns. A separate warm sample
repeatedly reads an already populated cache. On the Apple M4 / AppleClang 17
Release build, 200-sample medians were:

| Scenario | Legal actions | Hero spell actions | Cold legal generation | Cached list read | Snapshot capture | Native restore | Native forward + restore | Gym forward + restore |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Default opening | 290 | 0 | 92.46 μs | 0.33 μs | 6.46 μs | 21.88 μs | 86.73 μs | 303.69 μs |
| Core spellbook decision | 354 | 273 | 780.62 μs | 0.33 μs | 6.58 μs | 22.17 μs | 207.88 μs | 530.12 μs |

The script picks one legal hero-spell candidate, applies it with the forward
only native path, then restores the same root snapshot and verifies its state
hash. The Gym column additionally constructs the returned observation and
compact action metadata on each edge. For this one-action branch, native
forward/restore is about 2.6x faster than returning a full Gym step result.
Cold legal-action generation is about 781 μs in the spell-heavy state, while
its populated-cache read is about 0.33 μs. This is a microbenchmark of a fixed
decision and one selected edge, not a complete search throughput claim or
policy-inference measurement. Timings call the native environment through
pybind, so `Native` excludes Gym result formatting but still includes the
Python/C++ call boundary. Reproduce with:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-search-state.py" --samples 200
```

The spell candidate loop now reuses its `spells::Target` buffer across target
probes and visits candidate hexes directly instead of first allocating a
temporary hex vector. The native spell mechanics still decide whether each
target is legal, and candidate order is unchanged. Three process-level runs of
200 samples each measured cold generation for the full spellbook at a median
792.23 μs, compared with 804.67 μs for the prior implementation (about 1.5%
lower). The default opening, which has no spell-target loop, measured 97.33 μs
after and 96.25 μs before; that difference is run noise, as expected for an
unaffected path. This is a modest allocation reduction, not a large speedup.

The next target-range pass keeps VCMI's same directional-ring geometry, but
collects each range layer in a reusable `BattleHexArray` instead of allocating
an ordered tree for every candidate target. It sorts each layer by hex ID
before appending it, preserving both the old `std::set` order within a layer
and VCMI's configured range-list order across layers. It also reads the range
list by reference instead of copying it per target. One before/after
measurement with 300 samples per fixture measured the all-spells cold call at
763.79 μs after versus 784.79 μs before; Fire Wall was 182.42 versus 184.27 μs
and Remove Obstacle was 118.58 versus 121.65 μs. The default opening measured
91.88 versus 93.10 μs, so the small change is near the run-to-run noise floor.
Across 63,148 probes in 400 states, all 35,914 native-accepted actions were
present in the Gym list, with no omissions and identical replay hashes. Treat
this as an allocation cleanup with a modest measured effect, not a major
throughput improvement.

The Python native wrapper now reads the cached legal-action view directly for
`legal_action_types()` and compact step results instead of copying all
`BattleAction` objects and their target vectors first. Three 200-sample runs
measured a 0.33 μs median cached type query for both fixtures, versus 4.96 μs
for the default opening and 6.25 μs for the spellbook decision in the prior
wrapper (about 93–95% lower). Cold-generation medians also fell from 97.33 to
92.46 μs and from 792.23 to 780.62 μs. Action counts and root hashes matched.
The vector compact path applies lane actions by index and transfers only type
IDs; current multi-run vector throughput varies enough that no separate
speedup is claimed there.

The same Release binary's direct C++ search profile, using the separate
special-unit fixture and 32 rollouts of up to 16 decisions, measured legal
action generation at 113.20 μs/node with no hero spells, 128.33 μs with Magic
Arrow, 154.19 μs with Armageddon, and 172.30 μs with both spells. End-to-end
search throughput was 3,231, 3,171, 2,850, and 2,736 nodes/s respectively.
This profile calls the C++ session API directly and includes native action
application, observation, and unwind in its node rate. The army, active state,
and action counts differ from the Python all-spells profile, so compare the
within-profile deltas rather than the absolute candidate-generation times.

The optional `--per-spell` mode resets the same seed and army for every ordinary
core combat spell, so the output ranks full cold-call costs at comparable
decision points. Ten-sample medians ranked Fire Wall at 187.40 μs, Remove
Obstacle at 123.67 μs, Death Ripple at 112.62 μs, and Magic Arrow at
111.25 μs. These are absolute call timings, including the common movement
candidate work and pybind conversion; they are useful for selecting targeted
profiles, not for claiming each spell's incremental cost. Reproduce with:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-search-state.py" --samples 200 --per-spell --per-spell-samples 10
```

### Snapshot bonus-cache invalidation experiment

A snapshot-only batching experiment deferred `nodeHasChanged()` cache walks
until all bonus links had been rebuilt. Two complete spike runs passed the
bonus, observation, snapshot, and replay parity audits, but did not show a
repeatable restore improvement. Their profiled restore times were 26.04 and
28.50 μs, versus 25.71 μs on the immediately following baseline run; the
snapshot `localInit` stage measured 4.90 and 5.54 μs versus 4.78 μs. The
variation across unrelated stages also moved substantially between runs, so
the experiment was discarded and the normal per-change invalidation path is
retained. The spike still covered 63,148 target probes across 400 states, with
35,914 native-accepted actions, zero omissions, and identical replay.

### Inline dense snapshot pointer tables

The default 14-stack BattleInfo snapshot contains 47 serialized pointer IDs.
The dense decoder now stores its pointer, shared-ownership, and unique-pointer
tables in 64-entry `boost::container::small_vector`s. This removes the three
separate table allocations on this fixture; larger payloads still grow the
tables dynamically, and the payload bound remains the malformed-ID guard.
Two full-spike profiles measured restore at 26.48 and 25.47 μs, with BattleInfo
decode at 15.21 and 14.77 μs. The immediately preceding baseline measured
25.71 and 14.95 μs respectively. That spread does not establish an overall
restore speedup, so this is recorded as an allocation reduction only. Both
full-spike runs retained identical replay and zero omissions across 63,148
target probes.

### Reuse the observation active-spell selector

Each stack observation used to compose the same active-spell `CSelector` chain
again. The selector is now a `thread_local const` instance, so parallel Gym
workers do not share its callable state. On the 14-stack fixture, the forward
lean observation profile's active-spell stage moved from 2.23 μs to 1.82–1.84
μs; the unchanged-state stage moved from 1.01 μs to 0.64–0.65 μs. Total lean
forward observation moved from 46.36 μs to 45.86–46.20 μs, so this is a small
profiled improvement rather than a large search-throughput change. The full
spike retained identical native results and target replay, and the Python
observation parity audit passed single/vector modes across four payload modes
for regular and forward steps.

### Batch unit damage bonus reads during observation

The unit observation needs four values from the official `UnitBonusValuesProxy`
selectors: minimum and maximum damage for melee and ranged attacks. Those
selectors all read `CREATURE_DAMAGE` bonuses, so the Gym now obtains that
shared, already limited and stacked bonus list once, evaluates the same four
official selectors on it, and fills the existing native cache entries. An
independent parity audit evaluates the selectors directly against the native
bonus bearer, so it also checks the grouped path rather than only reading its
cached values. This changes observation work only; battle rules and action
resolution remain on the pinned VCMI code path.

On the 14-stack fixture, forward lean observation's damage stage measured
2.93–2.97 μs across the grouped-query profiles, versus 9.23 μs in the
immediately preceding profile. Total forward lean observation measured
40.07–41.39 μs versus 45.86 μs. The profile runs varied by several μs in other
stages, so these numbers describe this fixture and build rather than promise a
fixed throughput gain. Three complete spike runs retained exact native
observation and replay parity, with 63,148 target probes, 35,914 accepted
actions, and zero omitted legal actions. The C++ API replay smoke and Python
single/vector observation parity audit also passed.

### Batch unit attack and defense bonus reads during observation

The attack and defense observations query four official `PRIMARY_SKILL`
selectors for melee/ranged attack and defense. As with damage above, the Gym
now fetches their common limited and stacked bonus list once and primes the
native cache entries; the observation still calls VCMI's `getAttack()` and
`getDefense()` getters, which retain native handling such as Frenzy. An
independent audit evaluates each selector directly against the native bonus
bearer and compares all four results.

On the 14-stack fixture, the forward lean observation's attack/defense stage
moved from 3.52 μs to 0.28 μs. Total forward lean observation moved from
42.03 μs to 36.49–36.54 μs across repeated profiles. Two complete native runs
retained exact observation parity and replay, with 63,148 target probes,
35,914 accepted actions, and zero omitted legal actions. The C++ API
snapshot/restore replay smoke and Python Gymnasium contract audit passed too.

### Default to compact bonus observations

Effective-bonus and active-spell-effect descriptions are useful for feature
experiments and inspection, but they are derived descriptive payloads. The
Gym now omits them by default in `BattleGymSession`, `BattleGymEnvironment`,
the C++ vector interface, and both Python adapters; callers opt in with
`include_bonus_details=True`. Numeric unit state,
active spell IDs, legal actions, observation keys/spaces, native rules, and
transitions are unchanged. Lossless bonus bytes and source graphs remain
separate explicit options.

On the 14-stack forward profile, complete observations measured 53.61–54.14
μs and compact observations 36.49–36.70 μs per decision across recent paired
runs. The native compact path therefore removes about 17 μs of descriptive
bonus processing while leaving battle transitions unchanged.

On the same 14-stack Python fixture, three 5,000-step runs with seed 373,
index actions, and legal-action dictionaries measured 5,297–5,335 decisions/s
(median 5,325) with details enabled and 7,297–7,432/s (median 7,373) with the
compact default, a 38.5% increase for this workload. Every run ended with 81
legal actions and passed `observation_space.contains()`. Reproduce full detail
mode by adding `--include-bonus-details` to
`scripts/benchmark-python.py`; no flag selects the compact default. These
fixture measurements exclude policy inference and do not change native
transition speed.

### Skip formatting disabled action trace messages

The headless Gym initialized VCMI's process-wide logger with its bare
`CLogger` default, which is TRACE, even though Gym has no logging settings
file and does not need per-action trace output. As a result, every native
action formatted `BattleAction::toString()` before the logger could discard
the record. Gym content initialization now selects INFO once; callers using
the C++ API can raise the global level after initialization. The pinned action
processor also checks `isTraceEnabled()` before formatting, so enabling TRACE
restores the original action message and disabled trace output performs no
string formatting. INFO, WARN, and ERROR logging remain available.

Two repeated 14-stack forward-lean search profiles measured cached-root search
at 8,847–8,873 nodes/s, versus 8,326 immediately before the logging change.
Per-node apply time moved from 49.76 μs to 44.93–44.98 μs, and the native
action stage moved from 48.42 μs to 42.90–43.14 μs. Those are about 6% more
search nodes/s and 10–11% less native-action time on this fixture. Full action,
spell, target-audit, and snapshot replay parity remained identical; each run
covered 63,148 target probes with zero omitted legal actions.

### Profile legal-action generation and skip impossible melee directions

The profiling spike now separates client availability, movement, melee,
ranged, spell/support actions, and result storage. In the ordinary 14-stack
search fixture, melee geometry was the largest legal-generation stage at
11.10 μs per call; movement was 7.83 μs. Candidate collection generated about
43.7 actions per call and had no duplicates in this fixture.

The pinned `fromWhichHexAttack` implementation returns `INVALID` for TOP and
BOTTOM when the attacker is single-wide. Its long-weapon fallback also
explicitly excludes those directions, so `battleCanAttackHex` cannot accept
them. The Gym skips those two impossible checks and continues using VCMI's
native attack checks for every remaining direction. Two full profiles measured
melee at 10.08 and 10.43 μs, and total legal generation at 24.02 and 24.75 μs,
versus 11.10 and 25.08 μs in the preceding instrumented profile. Whole-search
throughput varied across those runs, so no overall search-speed gain is claimed.
Both runs retained the full 63,148-probe target audit, 35,914 native-accepted
actions, zero omissions, and identical replay.

An inline copy of `toWhichHexMove` was also profiled to avoid repeated battle
guards while scanning board hexes. Movement time stayed within measurement
variation (7.83 μs before, 7.76–8.01 μs after), so that experiment was removed
and the native callback remains in use.

### Reuse the official adjacent-origin check for melee candidates

The detailed melee profile examined 14 targets per decision, with 7 attackable
targets and 58.8 tested directions on average; only 1.3 directions passed
`battleCanAttackHex`. For attackers without `LONG_WEAPON`, the pinned callback
first calls `fromWhichHexAttack` and returns false immediately when that
adjacent origin is invalid or absent from the available-hex set. The Gym now
performs that same native origin calculation and set check before calling
`battleCanAttackHex`, skips the callback when the origin cannot be used, and
reuses the origin for the resulting action. Native `battleCanAttackHex` still
checks every surviving origin for obstacle and corpse rules. `LONG_WEAPON`
attackers continue through the original native callback path so its extra reach
and fallback geometry remain authoritative.

The same profile also hoists the pinned `battleCanAttackUnit` checks that are
constant for one action-generation call (tactics phase and melee capability),
then keeps its target-specific invincibility, self-target, owner, and alive
checks. It obtains the attacker owner once and passes it through VCMI's official
`PlayerColor` overload while preserving the callback's unit-ID self-attack
check.

Across two detailed 14-stack profiles, melee generation measured 7.26–7.77 μs
per node, versus 10.29 μs before the adjacent-origin prefilter. Total legal
generation measured 22.83 and 24.80 μs versus 26.08 μs before; search
throughput varied between runs, so no whole-search speedup is claimed. The
25,147-fixture creature/terrain pairwise audit applied and undid 2,168,423
candidates. Its 12 snapshot/target fixtures checked 1,748 probes, with all
1,004 native-accepted targets represented and replay identical. The ordinary
spike also retained zero omissions across 63,148 target probes, including the
dedicated long-weapon geometry fixture.

The movement profile now counts reachability calls separately from legal-action
generation calls. In the 14-stack forward search it recorded one movement
reachability query per node, averaging 7.07 μs across 434 changing search
states; converting the returned hexes to move actions averaged 0.73 μs per node.
A fixed-root repeat benchmark measured bounded reachability at 2.75–2.82 μs,
with full reachability at 3.59–3.80 μs. Its component timing was about 0.04 μs
for parameter setup, 2.46–2.51 μs for native reachability, 0.23–0.24 μs to
enumerate reachable hexes, and 0.36 μs to build the accessibility table. All
2,500 bounded/full result pairs were identical. The differing search and
fixed-root averages reflect different battle-state samples.

A fixed-size FIFO queue was tried for the native unit-cost BFS branch, leaving
the bypass-cost queue unchanged. It measured 2.78 μs on the fixed-root repeat
and 8,783 search nodes/s in one full run, with no demonstrated improvement over
the preceding measurements. That source change was removed. The retained
movement-generation change remains the single-wide TOP/BOTTOM melee prefilter;
the legal-action callback still uses VCMI's native movement reachability.

The accessibility profile fixture has no movement-stopping obstacle hexes.
Skipping the obstacle query when the native stopper set is empty reduced the
fixed-root reachability-core sample from 2.51 to 2.46 μs; search throughput
remained within run variation (8,884 before, 8,961 after). The guard preserves
the original obstacle check whenever any stopper exists. The complete target
audit still covered 63,148 probes with zero omitted legal actions and identical
replay.

### Reuse native area-shot eligibility across ranged targets

VCMI's `battleCanShoot(attacker, hex)` recomputes
`battleCanTargetEmptyHex(attacker)` for each candidate hex. The Gym already
asks that native question once before enumerating a ranged stack's targets, so
the pinned callback now also accepts that precomputed answer and runs the same
remaining target checks. The original two-argument callback remains available
and keeps its original result. No shot rules are duplicated in the Gym.

The Magog fixture compared both callback forms at all 187 board coordinates
with the official core setting both disabled and enabled. With the setting
enabled, three fresh Release runs measured a median 2,239 μs for the original
callback and 391 μs with cached eligibility, each over 2,992 callback calls
(5.7x for this scan). The Gym generated empty-hex SHOOT candidates in this mode, and
every generated target was accepted by VCMI. With the official core default
setting disabled, the same scan measured 84 μs versus 72 μs; ordinary Gym
enumeration then scans only occupied target hexes. The attack snapshot/undo/
restore/replay audit retained the same child hash and native trace.

### Fresh vector transition-throughput baseline

The current Python vector benchmark was rerun on the pinned build with
`--path transitions --forward-only --policy first`, 500 decisions per lane,
and three repeats. This path submits indexed actions to the native C++ worker
pool and returns only transition fields; it does not build observations, legal
action lists, or state hashes. Median aggregate rates were:

| Lanes | Workers | Transition decisions/s | Repeat range |
| ---: | ---: | ---: | ---: |
| 4 | 1 | 31,949 | 31,847–32,254 |
| 4 | 4 | 34,329 | 33,464–36,731 |
| 16 | 1 | 31,919 | 28,758–31,946 |
| 16 | 16 | 45,268 | 44,085–45,405 |

On four lanes, four workers were 1.07x the one-worker rate. On sixteen lanes,
sixteen workers were 1.42x the one-worker rate. A same-size four-lane comparison
measured 12,510 decisions/s for the native full-result path and 8,872/s for the
complete Gymnasium result path; the transition-only path was 2.74x and 3.87x
those rates, respectively. That is the intended hot rollout path when search
already owns root snapshots and needs only terminal/reward transition data.
These rates include occasional lane resets after terminal outcomes, exclude
policy inference, and describe this host and fixture. Reproduce with:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 1 --steps 500 --repeats 3 --policy first --path transitions --forward-only
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 4 --workers 4 --steps 500 --repeats 3 --policy first --path transitions --forward-only
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 16 --workers 1 --steps 500 --repeats 3 --policy first --path transitions --forward-only
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/benchmark-python-vector.py" --lanes 16 --workers 16 --steps 500 --repeats 3 --policy first --path transitions --forward-only
```

### Fresh complete headless spike

The complete current spike passed against official VCMI commit
`6901839ae9760dfcd1d5ff2c4aa4ef6968fee752` with the 33 recorded local
infrastructure patches. It checked 336 scenario-matrix states and 63,148
action-target probes; VCMI accepted 35,914 actions, all present in Gym
(`omitted=0`). The weighted-spell, native spell-obstacle and moat lifecycles,
all catalog hero spells, rollback/replay, terminal results, and cross-runtime
clone checks also passed. The threaded snapshot audit restored runtime-created
Lua closures and shared upvalue cells, rejected malformed closure bytecode
before live battle mutation, and passed concurrent script-context replay.

An earlier 100,000-decision Release run measured 49,315 native steps/s,
12.27 μs snapshot capture, and 23.39 μs restore. A later 100,000-decision run
measured 40,422 native steps/s, 12.69 μs capture, and 24.37 μs restore. A
14-stack search profile from the earlier run
measured 6,776 nodes/s with per-edge undo, 8,209 nodes/s with forward-only
edges and a cached root snapshot plus full observations, and 9,776 nodes/s
with lean observations and a cached root snapshot. At the measured root state,
the binary snapshot sections plus compact server-script JSON measured 542 bytes;
that figure excludes typed runtime records and container overhead, so it is not
a resident-memory estimate. The full run checked 336
scenario-matrix states and 63,148 action-target probes with zero omissions.

The latest 100,000-decision Release run measured 50,605 native steps/s,
11.84 μs snapshot capture, and 23.27 μs restore. Its ordinary 14-stack search
fixture measured 7,333 nodes/s with per-edge undo, 8,787 nodes/s with a cached
root snapshot and full observations, and 10,392 nodes/s with lean observations
and a cached root snapshot. These measurements are from one run; they are not a
before/after claim or a game-wide guarantee. The four-worker thread spike
measured 54,242 decisions/s versus 21,403 sequential decisions/s in its seeded
fixture; the thread and native benchmarks use different workloads. Reproduce
the complete spike and 100,000-decision measurement with:

```sh
scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 100000
```

This run also compared spell-range output against the pinned 1.7.5 ring and
effect-expansion reference across 44,132 spell, level, and center combinations;
all affected-hex sequences matched.

The current patch stack also preserves table objects used as Lua graph keys,
including a table used as its own key and a source-defined function with a
stable global anchor. It rebinds `EVENT_BUS` when stored as a table value or
identity key. Cross-context fixtures check key identity, cycles, aliases,
identical compact snapshot encoding after restore, and the next mutation
result. Lua `battle.Unit` userdata captured from `ApplyDamage` callbacks are
stored as battle/unit ID nodes; restoration rebinds them to the live battle
unit while preserving userdata aliasing and table-key identity. Battle
snapshot preflight rejects wrong-battle and missing-unit references, as well
as corrupted table-key and proxy-name references, without changing the live
state. `CGHeroInstance` userdata is represented by hero object ID; preflight
checks that the hero participates in the saved battle, and restore resolves
and reserializes the rebound userdata. The focused fixture calls the pinned
`GAME:getHero()` API for the participating hero, captures the resulting live
userdata, then runs it through Gym restore. It checks that a missing hero ID is
rejected atomically and that a valid restore round-trips the hero ID. The
downstream C++ API smoke also passed timer restore, vector inspect, clone,
parallel step, and snapshot replay. The complete four-worker thread spike
passed this Lua audit with 33 recorded infrastructure patches; the later
16-worker full audit also passed it and replayed 3,200 decisions. Both passed
native concurrent script-context lifetime checks. The complete battle spike's
action oracle and spell/siege results remain tied to the same official VCMI
commit.

### Paired compact active-spell observation measurement

The spike casts Slow through VCMI in the ordinary 14-stack scenario, clones
that post-cast state, and removes only the target's native Slow bonus in the
clone. It alternates warmed batches of 10,000 compact observations, 15 paired
repeats; the two observations are checked to have 14 units and exactly one
spell-row difference. On the Apple M4 / AppleClang 17 Release build, the median
paired total-observation delta was `+0.051 μs` (range `-0.533` to `+0.427`);
the separate condition medians were 9.850 μs with no active spell row and
9.879 μs with one Slow row. This total difference is within observed run
variation. The instrumented `active_spells_us` phase had condition medians of
0.651 μs and 0.694 μs, with a median paired delta of `+0.040 μs` (range
`-0.011` to `+0.062`). This phase times native active-spell lookup and compact
row emission; the total also includes derived combat-stat updates caused by
removing Slow. These numbers estimate the marginal cost of one active spell
bonus row in this 14-stack C++ state, not an end-to-end Gym rate. Reproduce it
as part of the full spike with:

```sh
scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" 1000
```
