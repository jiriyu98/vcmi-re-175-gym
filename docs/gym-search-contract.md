# Gym and search contract

The environment remains a battle simulator built on the upstream VCMI
`1.7.5` rules. The API around it must support both ordinary Gymnasium agents
and native tree search such as AlphaZero.

## Native C++ interface

The native library target is `vcmi_battle_gym`, with the in-build alias
`vcmi::battle_gym`. Linking that target supplies the Gym and VCMI include
directories and the VCMI server/library dependencies. The executable target
`vcmi_175_battle_cpp_api_smoke` is a downstream-style consumer example; it
exercises a seeded two-lane vector environment, parallel inspection and batch
forward stepping, clone, and snapshot replay.
`makeBattleGymRuntimeFactory(library)` supplies the common runtime factory;
callers may still provide a custom factory when they need custom headless
runtime setup. The referenced `GameLibrary` must outlive those runtimes.

The current native environment provides:

- `reset(config, seed)` to build a fresh battle with explicit scenario inputs
  and a reproducible random seed. It constructs the candidate runtime and
  session before replacing the live environment, so a rejected configuration
  leaves the current state, scenario, seed, and legal-action list unchanged.
  The Python adapters also restore their Gym seed-generator state when native
  reset rejects a configuration, so a failed reset does not change the next
  seed drawn for this environment or its lanes.
- `legal_actions()` to return complete current `BattleAction` values, including
  target and destination data. The list is state-local; policies may use its
  row index as the action choice. The C++ session retains the generated list
  for indexed stepping in that state and applies that entry directly; a
  successful step or explicit restore invalidates the view. Undo restores the
  parent's cached action list when it existed before the matching step. A
  caller-provided `BattleAction` is still checked against the current hashed
  candidate index. Native C++ search can borrow a read-only
  `legalActionsView()` until the next state change. Direct mutation through
  the exposed VCMI runtime bypasses this cache and the undo journal; after such
  a mutation, capture and restore that native state through the Gym owner before
  querying actions or stepping again.
- `step(action)` to apply one player decision, resolve all forced/automatic
  effects, and advance to the next player decision or terminal result. Native
  actions must exactly match a candidate from the current state's legal-action
  list, including the full target destinations.
  The current outcome-only reward is side-relative: zero while the battle
  continues, `+1` for the acting side's win, `-1` for its loss, and zero for a
  draw. Optional Gym episode limits report `truncated`; they do not alter VCMI
  battle transitions.
- `stepForward(action_index)` for forward-only rollouts. The index must refer
  to the current legal-action list. It records no implicit undo frame; callers
  can save one root snapshot and restore it after a rollout. A successful
  forward step clears pending `undo()` history. The ordinary `step()` remains
  the per-edge rollback path, and explicit `snapshot()`/`restore()` work with
  either path.
- `BattleGymVectorEnvironment::stepForwardTransitionsParallel(indices,
  workers)` for batched C++ tree-search edges. It returns only one transition
  result per lane, without constructing observations, legal-action lists, or
  state hashes. Indices are all checked before any lane advances; `nullopt`
  pauses a lane. Search code can save root snapshots, use this for hot edges,
  and selectively request an observation, legal actions, or hash at chosen
  nodes. The low-level pybind vector object exposes the same operation as
  `step_forward_transitions`; the ordinary Gym `step()` still returns its full
  Gymnasium result.
- `snapshot()`, `restore(snapshot)`, and `clone()` for branch search. A
  snapshot includes the mutable state and RNG streams in the supported
  headless battle boundary; that boundary and the observation Markov limits are
  itemized in [the observation/state audit](observation-state-audit.md) and
  [snapshot design](snapshot-design.md). Native C++ callers may use
  `snapshot(true)` (or vector `snapshot(lane, true)`), and Python callers may
  use `snapshot(preserve_legal_actions=True)`, after generating legal actions
  to preserve that state-local candidate list for repeated root rollouts. The
  hint is fingerprint-checked,
  excluded from `state_hash()`, and ignored by ordinary `snapshot()` calls;
  callers that mutate `runtime()` directly should keep using the default so a
  later restore rebuilds derived action state.
- C++ `BattleGymEnvironment::observation(..., true)` and Python
  `include_shared_bonus_source_graph=True` can return one shared
  bonus source graph bundle plus `bonusSourceGraphRoots`. The root order is
  battle, attacker army, attacker hero, defender army, defender hero, then each
  observed unit; `-1` denotes an absent root. This deduplicates shared native
  bonus nodes while preserving each entity's graph reference. When combined
  with `includeLosslessBonusData=true`, effective bonus bytes remain available
  per entity and the redundant standalone source graph payloads are omitted.
  In Python these are `bonus_source_graph_bundle` and
  `bonus_source_graph_roots`; the latter is an `int64` array and absent roots
  are `-1`. The option is available on both single and vector Gym adapters and
  is disabled by default.
- `undo()` for returning to the previous decision without rebuilding the
  episode. One undo reverses one policy `step`, including all automatic
  consequences, applied state packs, and random draws between decisions.
- `state_hash()` for transposition tables and deterministic trace checks.
- A terminal result with winner/draw, VCMI result type, per-side casualties and
  the experience values currently stored in the native `BattleResult`.

State hashes are defined for terminal nodes too; terminal battle-result data
must be included even when retreat leaves all stacks alive.

Snapshot ownership is separate from the environment. A snapshot remains valid
after its source environment advances; restore accepts a matching scenario
configuration and initial seed, then reproduces the same legal actions, random outcomes, and
terminal result. Incompatible scenario configurations are rejected before the
target runtime changes. The initial
implementation may use a compact full battle-state copy; profiling can then
guide copy-on-write or reversible pack journaling. It must not copy or reload
an adventure map per search node.
When VCMI scripting is enabled, the runtime initializes the official server
script service and snapshots each context's persistent `DATA`, Lua scalar
globals, and plain table graphs; restore rebuilds the event bus and script
contexts from that state. Lua table graphs preserve cycles, shared table
references, table-identity keys, anchored function keys, and serializable
metatables. Unchanged VCMI API proxies referenced from these graphs are rebound
to the restored context by their global names. Source-defined closures reachable by stable raw-key paths from
global tables are stored as references; runtime-created Lua closures in those
graphs are stored as bytecode together with their supported upvalues. Shared
upvalue cells are reconnected on LuaJIT and Lua 5.2 or later. Runtime closures
must use the global environment and scalar/table/nil/anchored-function
upvalues. Unsupported closure captures, unanchored functions, arbitrary
userdata or light userdata, and injected threads fail capture clearly. The
official VCMI 1.7.5 context opens base/table/string/math/bit libraries; the
LuaJIT base library in the current build exposes `coroutine`. Thread values are
rejected rather than snapshotted, so scripts that retain coroutine state cannot
use branch snapshots. References to
unchanged, registered VCMI API proxy globals can be represented by name inside
table graphs; other opaque objects need an explicit snapshot representation.
Module cache
names retain successful-load order; representable exports are snapshotted and
other unchanged exports are rebuilt through VCMI's `require` path. `DATA` must
remain a JSON tree; cyclic or shared nodes cause snapshot capture to fail clearly.

Weighted creature spells retain VCMI's client selection rule: one weighted
spell is selected when the stack activates. The Gym uses a seeded, snapshotable
client-action RNG stream for that choice and exposes only that spell's legal
targets, so a policy cannot choose the random outcome.
The current pending selection is also explicit in the observation as
`pending_creature_spell_stack` and `pending_creature_spell`; both use `-1` when
there is no pending weighted creature spell. This lets a policy identify the
selected outcome without decoding the candidate list in `info`.

## Gymnasium interface

The Python adapter follows Gymnasium's `reset` and `step` return contracts,
with observations, reward, `terminated`, `truncated`, and `info`. It exposes
legal-action masks and a mapping from policy indices to native actions. It
also provides environment cloning/restoration for consumers that need Python
control, while native search uses the lower-overhead C++ snapshot interface.
`BattleGymEnv.close()` releases its native runtime and is idempotent; stateful
calls after close fail explicitly. The vector adapter's `close()` also stops
its worker executor and releases all native lanes.
The single-environment native binding releases Python's GIL during reset,
step, observation, legal-action inspection, snapshot, restore, undo, and hash
operations. Independent `BattleGymEnv` instances can therefore advance from
different Python threads. A per-instance native lock protects each battle
while the GIL is released; the Python adapter does not promise concurrent
calls on the same `BattleGymEnv` object. Python result and array conversion
still runs with the GIL held.
`list_catalog(kind)` reads the loaded VCMI catalogs used by scenario IDs and
returns `id`, the qualified VCMI `key`, `scope`, and localized `name` for
creatures, heroes, spells, secondary skills, artifacts, town factions,
terrains, battlefields, and obstacles. Spell entries include native category
flags and level; artifact entries include wearable hero slots, backpack
eligibility, and charged, combined, scroll, and war-machine metadata. VCMI
checks equipment positions against the rest of the loadout and available
backpack space during setup. Terrains, battlefields, town factions, and
obstacles include selection metadata.
After building the extension, run
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-python-reset-atomicity.py"`
to verify that invalid single, vector, and lane resets preserve live states and
the next Python-generated seed.
For snapshot-rooted rollouts, both `BattleGymEnv.step_forward(action)` and
`BattleGymVectorEnv.step_forward(indices)` return the normal step tuple without
recording per-step undo frames. Save a snapshot before the rollout and restore
it afterward. Vector `step_forward()` retains a terminal or truncated child
instead of autoresetting it, so the caller can inspect or restore that leaf;
ordinary vector `step()` keeps Gymnasium's autoreset behavior.
The single environment is registered as `VCMI-Battle-v1`; Gymnasium's
`make_vec(..., vectorization_mode="custom")` entry point constructs the native
worker-pool vector adapter.
The independent single-environment thread replay check is
`scripts/audit-python-single-env-threads.py`; the measured end-to-end thread
throughput command is `scripts/benchmark-python-single-threads.py`.
`render_mode="ansi"` returns a headless text board with unit slots, obstacle
hexes, active unit, current player, round, and siege wall state; the default
`render_mode=None` adds no render work to the transition path.
`max_episode_steps` is disabled by default. When configured on a Python
environment, elapsed steps are included in observations and hashes, snapshots
preserve the counter, and undo restores it. A vector lane that reaches the
limit is returned under `final_observation`/`final_info` and autoresets.
This describes ordinary vector `step()`; forward-only vector rollouts return
the truncated child in place and leave it available for restore.
Direct `BattleGymVectorEnv` construction uses `max_episode_steps`; with
Gymnasium's `gym.make_vec(..., vectorization_mode="custom")`, pass the same
value as `vector_kwargs["episode_step_limit"]` because Gymnasium overwrites
`max_episode_steps` from the registered environment spec for custom entries.
`reward_perspective` supports `"actor"` (the native side-relative reward and
the default), `"attacker"`, `"defender"`, or `"none"`; `reward_scale` multiplies
the selected reward by a finite scalar. Perspective rewards are zero until a
winner is known and are zero for draws. These presentation options do not
change battle transitions, state hashes, or snapshot contents.

On a terminal transition, `info["result_type"]` is the native
`EBattleResult` value (`0` normal, `1` escape, `2` surrender), `info["casualties"]`
contains per-side `(creature_id, killed_count)` pairs, and `info["experience"]`
contains the two native `BattleResult.exp` values. The Gym ends before result
confirmation applies casualties to armies and calculates post-battle experience
awards, so the experience values are the ones present at that boundary, not a
preview of post-battle awards. Vector autoreset lanes keep these fields in
`final_info`. The Python terminal audit exercises VCMI normal victory, escape,
and surrender results through the single adapter, checks actor/fixed-side
reward perspectives and episode-limit precedence, validates vector
`final_observation`/`final_info`, and replays a retained forward-only terminal
child from lane snapshots.

`BattleGymVectorEnv` is the Gymnasium vector adapter over independent native
runtimes. Its action is one legal-action row index per lane, with the candidate
lists and masks in the lane-indexed `info` arrays. Its observation space and
returned observations follow Gymnasium's
`batch_space(single_observation_space, num_envs)` contract: fixed-shape fields
are stacked along the lane axis, while ragged `Sequence` fields use tuples of
per-lane sequences instead of padding units, effects, and obstacles to arbitrary
limits. `action_space.sample()` selects a legal index for every lane;
`sample_actions(masks)` accepts a separate mask per lane. The native step result
returns post-step legal candidates and state hashes with observations and
transitions, generated on the worker pool without a separate inspection
dispatch. A current four-lane, four-worker run with an
index-zero policy measured a median 4,182 Gymnasium decisions/s (1,600
decisions per lane, three repeats); omitting bonus details measured 6,982/s.
After switching to Gymnasium's recursive batched observation layout, the latest
lean synchronous four-lane run measured 8,250/s (7,531–8,335; 800 decisions
per lane, five repeats, index-zero policy). These host-specific runs vary with
fixture and scheduling; reproduce them with the benchmark command below.
The lower-level native batched path measured 11,020/s with undo and 11,973/s
with forward-only full results, excluding Python Gym formatting. The
transition-only forward path measured 25,827/s, about 2.16x the full-result
path. These figures depend
on the machine and fixture; see `docs/spike.md` and
`scripts/benchmark-python-vector.py` for reproduction. Terminal lanes in
ordinary `step()` autoreset as Gymnasium expects; their terminal values are
preserved in `final_observation` and `final_info`. `reset_lane`, per-lane
snapshot/restore/undo/clone, and state hashes support explicit control. The
lower-level C++ vector API also accepts paused lanes and leaves autoreset to the
caller, which keeps search branches intact. For hot tree-search edges,
`BattleGymVectorEnvironment::stepForwardTransitionsParallel()` omits the
per-edge observations, legal-action lists, and hashes; callers can retain root
snapshots and inspect selected nodes. Its pybind counterpart is
`step_forward_transitions()` on the low-level native vector object.
Gymnasium's `step_async()` dispatches one validated batch to a background
Python worker; `step_wait()` collects that batch. Reset, snapshot, action
sampling, and another step are rejected while a batch is pending, so lane
state and cached legal actions cannot be observed halfway through a transition.
The standard vector `call()` / `get_attr()` helpers expose lane seeds, configs,
step counts, legal actions, hashes, snapshots, restore, undo, reset, and clone.
`set_attr()` supports lane-specific `reward_scale`, `reward_perspective`, and
positive-integer `max_episode_steps`. Episode limits may differ by lane, but
must be enabled for every lane or disabled for every lane so observation
schemas remain uniform. Reward settings do not alter native battle state or
hashes; episode limits are included in each affected lane's visible hash and
snapshot.
`call_async()` / `call_wait()` execute and collect the same supported lane
operations under the pending-operation guard. Both wait methods accept an
optional timeout; when it expires, the operation remains pending and can be
waited on again, keeping lane state locked until its result is collected.

Battle actions carry state-dependent target and hex lists. Gymnasium's Python
action space has a stable `Dict` schema matching a complete VCMI
`BattleAction`, including a variable-length `targets` sequence;
`action_space.sample()` draws from the current legal candidate list. Policies
that score candidates can pass an index into `info["legal_actions"]`. The
state-local candidate mask and legal-action list have matching lengths, with
no fixed candidate-count ceiling. Set `action_encoding="index"` to expose a
scalar integer Gym action space whose sampler selects a legal row index; native
action dictionaries remain accepted by `step()`. The default
`action_encoding="native"` preserves the structured action space. The
adapter converts a structured action to the native `BattleAction` and lets the
C++ session validate it against its current hashed candidate index; no Python
candidate-list scan is needed. The integer encoding remains the cheapest path
when a policy already selects by candidate index. For lower Python overhead,
`BattleGymEnv(action_encoding="index", include_legal_actions_in_info=False)`
omits per-step action dictionaries while preserving `legal_action_count` and
compact `legal_action_types` in `info`, plus the mask in the observation and
`info`. `legal_actions()` materializes the
current native candidates on demand; call it before submitting a structured
action in compact mode. The option defaults to `True` and requires index
encoding. `BattleGymVectorEnv` accepts the same option and uses per-lane index
actions; `legal_actions(lane)` materializes one lane's candidates on demand.
The compact vector step and inspection results carry only action-type arrays;
the C++ lane step applies the selected cached action by index and does not copy
each lane's complete `BattleAction` vector. Full action objects remain
available on demand. The observation records the
board, both sides' units,
active side/unit, round and phase, siege/obstacle state, and terminal state.
For sieges it also exposes the native tower and keep damage ranges calculated
from the defended town, since VCMI's damage resolver reads those ranges directly
instead of deriving them from the tower stack's creature stats.
The flat `state` vector includes the defended town's VCMI faction entity ID at
index 10 (`-1` outside sieges), so policies can distinguish native town battle
layouts and tower rules. `ScenarioConfig.siege.town_faction_id` selects that
catalog entity; `-1` keeps the built-in Castle fixture. The selected ID is part
of snapshot compatibility and survives cross-runtime clone and restore.
Siege reset can also configure built IDs with
`ScenarioConfig.siege.building_ids`. They are checked against the selected
town's native building catalog and inserted into the VCMI town instance;
`list_town_buildings(faction_id)` returns Python `{id, key}` catalog entries,
and accepts `-1` for the built-in Castle. The `town_buildings` observation
sequence reports the resulting native IDs, and building selection is included
in snapshot compatibility.
The structured context also mirrors the remaining setup fields from VCMI's
`BattleInfo`: adventure tile coordinates, town object ID, replay flag,
`SideInBattle` player/hero/army object IDs, and all `BattleLayout` unit,
war-machine, commander, tactics, and obstacle positions/flags. These values
come directly from the native battle and are checked against it in ordinary,
Castle, configured-building Castle, and alternate-faction siege fixtures.
The fixtures also compare native side spell counters/history and all exposed
fighting-hero fields (type, skills, morale, luck, mana, artifacts, and charges)
directly against VCMI objects.
When VCMI's weighted creature-spell rule has selected a spell for the active
stack, the observation reports its stack ID and spell ID separately; the
fields are `-1` outside that pending choice.
The tactics phase preserves VCMI's legal retreat and surrender options as well
as tactic movement and ending the phase.
Each unit exposes its base `stats`, a ten-value `combat_stats` vector
(`[melee_min_damage, melee_max_damage, ranged_min_damage, ranged_max_damage,
ranged_attack, ranged_defense, melee_attacks, ranged_attacks,
retaliations_available, retaliations_total]`), ten current `capabilities`
(`can_move`, `can_shoot`, `can_cast`, `can_retaliate`, `frozen`, `hypnotized`,
`invincible`, `ghost`, `shooter`, `shooting_blocked`), ten `runtime_flags`
(`moved_this_round`, `defending_animation`, `drained_mana`, `fear`,
`had_morale`, `cast_spell_this_turn`, `ghost_pending`, `summoned`, `has_clone`,
`ghost`),
and `clone_id`. Its eleven-value `runtime_counters` vector is `[base_amount,
killed, resurrected, health_full_units, casts_used, shots_used, retaliations_used,
current_initiative, next_turn_initiative, current_queue_phase,
retaliation_total_cache]`. The last entry preserves VCMI's lazy per-round
retaliation maximum, which can remain relevant after bonuses change. These
values are read from VCMI's current native stack. `health_full_units` exposes
the `CHealth::fullUnits` runtime field directly, alongside count, first-unit HP,
and resurrected count.
Unit observations also include the stack's current morale and luck values.
They expose `initial_position` as a scalar alongside `stats`, separate from
the current position in that vector. This preserves VCMI's original
`CStack::initialPosition`, including the negative tower sentinels used by
arrow-tower stacks during sieges. `has_base_stack` and `stack_level` expose the
native `CStack::base` link and `CStack::level()` result; level-based bonus
updaters distinguish army stacks from base-less summons and machines.
Hero observations expose all four primary skills and each nonzero secondary
skill as `(VCMI skill ID, mastery level)`, alongside hero type, mana, spells,
artifacts, morale, and luck.
`side_state` has one row per battle side with `[hero_spells_cast_this_turn,
enchanter_counter, initial_mana, additional_mana]`. `used_spells` preserves the
spell history per side, which VCMI can consult for post-cast and battle-result
effects. `player_resources` exposes all seven VCMI resources for each side's
player in numeric `GameResID` order; `player_gold` remains available in the
legacy hero summary as well. `battle_effective_bonuses`, `army_effective_bonuses`, and
`hero_effective_bonuses` expose the battle node and both sides' army and hero
effective native bonus records in the same numeric-matrix plus details format
as each unit. This includes node-level modifiers that can affect future
summoned units as well as hero-only modifiers used when resolving hero spells.
The 20-value `stats` vector is `[id, creature_id, owner, side, position,
count, first_hp, total_health, shots, total_shots, casts, speed, melee_attack,
melee_defense, alive, double_wide, defending, waiting, waited_this_turn,
cloned]`. Each unit also exposes its VCMI army `slot` and current `controller`
separately from its original owner; the controller reflects battle-time
ownership effects. `active_spells` reports active spell IDs.
`active_spell_effect_stats` always exposes one 16-integer row for each
spell-sourced native bonus. The row has the same numeric fields as
`active_spell_effects`, including the duration flags and turns remaining, but
omits subtype and stacking strings. This compact field lets a policy distinguish
otherwise identical spell IDs with different expiry state.
`active_spell_effects` is a
sequence of native spell-sourced bonus records. Its `stats` vector is
`[spell_id, bonus_type, subtype_numeric_id, value, value_type, duration_flags,
turns_remaining, source, target_source_type, effect_range, hidden, has_limiter,
has_propagator, has_updater, has_propagation_updater, has_parameters]`; each
record also carries the VCMI encoded subtype and stacking string.
`effective_bonuses` additionally reports every bonus returned by VCMI's
`getAllBonuses(Selector::all)` for the stack, including inherited and already
updated/limited effective bonuses. `effective_bonuses` has a numeric `stats`
matrix with one row per record and a parallel `details` sequence. Each row is
`[type, subtype_numeric_id, value, value_type, duration_flags,
turns_remaining, source, source_id_numeric_id, target_source_type,
effect_range, hidden, bonus_owner, has_limiter, propagator_node_type,
has_updater, has_propagation_updater]`. Its `details` sequence contains the
encoded subtype and source ID, stacking key, parameter and limiter text,
propagator type, and updater descriptions from VCMI. These descriptions are
useful policy features, but they are not a lossless serialization of arbitrary
bonus object graphs; the observation is not yet certified Markov-complete.
Native snapshots retain the exact engine state for search.
Gymnasium adapters and both public C++ APIs default to compact bonus details;
pass `include_bonus_details=True` in Python or set the third argument to
`true` in `BattleGymEnvironment::observation()` or
`BattleGymSession::observation()` to include effective-bonus collections and
`active_spell_effects`. The corresponding keys retain their normal spaces and
hold empty sequences in the compact default. `active_spell_effect_stats` and
active spell IDs remain available; the compact default omits descriptive
bonus features while retaining timed spell state. The separate lossless binary
bonus payload remains controlled by `include_lossless_bonus_data`.
With `include_bonus_details=True`, limiter, parameter, propagator, and updater
descriptions remain human-readable features. Call `BattleGymEnv(...,
include_lossless_bonus_data=True)` to add two uint8 sequences to each battle,
army, hero, and unit bonus collection. `serialized` is the pinned VCMI
`ESerializationVersion::CURRENT` encoding of that node's effective
`BonusList`. `source_graph_serialized` encodes the node's recursive bonus source
graph: each graph record contains the official bonus node type, references to
both its raw node `bonuses` list (including bonuses propagated onto that node)
and `exportedBonuses` list, inheritance parent indices, propagation parent
indices, and the node's hypothetical propagation flag. The referenced bonus
objects are serialized once, retaining sharing between nodes. This retains
bonuses currently filtered by limiters and the topology VCMI uses to inherit
bonuses, alongside the current effective result. Bonus objects use VCMI
serialization, and the outer graph format has version 3; both payloads are
opaque and tied to the pinned engine schema. The propagation parent accessor is
a read-only infrastructure patch against the pinned source; it exposes the
existing private edge set without changing propagation. C++ callers request
both with `observation(true)`. The default observation stays compact. The C++
spike compares each effective record with native bonus fields and checks its
serialized values. It also verifies every source node's inheritance and
propagation parent edges, raw/exported bonus references, shared bonus values,
and byte-for-byte deserialize/serialize round trips. This improves
visibility into future-relevant modifier state, but does not certify the
complete battle observation as Markov-complete.
The pinned snapshot path restores VCMI's exported bonuses and rebuilds raw
bonus links through `localInit()`. The Gym snapshot also records the battle
node's raw bonus references by index into its exported list, then reinstates
their original order and multiplicity after rebuilding topology. Entries
created by propagation are marked for reuse from the freshly rebuilt raw list;
this preserves their native object identity. The pinned fixture's duplicate
raw terrain-bonus references and complete source-graph observation now remain
byte-identical across restore.
When server scripting is enabled, `BattleGymEnv(...,
include_persistent_script_state=True)` adds `persistent_script_state`, a uint8
sequence containing compact JSON for the saved server-script snapshot state
(`DATA`, supported Lua scalar globals and table graphs, and supported upvalues
of source-defined or reachable runtime-created global closures).
Native C++ callers can request it with `observation(false, true)`. It is
optional because serializing script contexts adds observation work and may
expose mod-private state; the default path does not collect it. This reports
the same state supported by battle snapshots, encoded as UTF-8 compact JSON;
unsupported Lua values and VM stacks are not included.
For a single configuration switch, pass
`include_native_state_payloads=True` to `BattleGymEnv` or
`BattleGymVectorEnv`. It enables `include_lossless_bonus_data`,
`include_persistent_script_state`, and `deterministic_rng_state`, and the
observation space includes all three payload families. C++ callers can request
the same payloads with `observation(true, true, false, false, true)`. This
bundles the exact VCMI bonus/source graph and
the script state supported by snapshots plus a versioned binary payload of the
handler and Gym weighted-spell RNG streams. It does not make unsupported script
values serializable. The observation is therefore not advertised as universally
Markov-complete.
Each obstacle also records whether it is spell-created. Spell-created
obstacles expose `[trigger_spell, turns_remaining, caster_spell_power,
spell_level, minimal_damage, caster_side, hidden, passable, trap,
remove_on_trigger, revealed, native_visible]`, plus the affected hexes. Static
obstacle behavior is resolved from its official VCMI obstacle ID and content
data.
Reward and observation remapping options can be added at the Gym boundary while
battle outcomes and transitions remain native VCMI behavior.

## Throughput and determinism

One battle advances sequentially. Parallelism is across independent battle
environments and search branches. Each environment owns its mutable state and
RNG streams; immutable VCMI content is loaded once and shared read-only. The
vector API batches C++ transitions and observation extraction without making
per-action Python calls.

The current `BattleGymVectorEnvironment` owns independent single-environment
runtimes and accepts one optional action per lane. A missing action pauses that
lane, so completed episodes and search branches can share a batch without
implicit autoreset. It also exposes per-lane snapshot, restore, undo, clone,
and state hash. Both synchronous and worker-thread reset/step calls are
available. Indexed vector steps resolve each selected action from that lane's
cached native legal-action view and copy only the selected `BattleAction`; the
whole batch is validated before any lane advances. The worker-thread smoke
fixture ran four same-seed runtimes concurrently and matched their state hashes
to the sequential baseline. This checks the exercised path only; full VCMI
registry and resource-access thread
safety still needs broader audit. Separate processes remain available for
workloads that need stronger isolation.

The latest four-worker smoke run completed 1,000 decisions per worker with
Lua and ERM modules enabled and identical same-seed hashes: independent
runtimes measured 60,790 aggregate decisions/s versus 23,393 sequential
(2.60x), and vector lanes measured 7,791 versus 4,440 decisions/s (1.75x).
A mixed-action audit used four different seeds across grass/sand, hero/no-hero,
and sparse-army-slot scenarios. It recomputed legal actions and randomly
selected candidates for 4,000 decisions, including 84 episode resets. The
mixed-action benchmark measured 8,403 parallel versus 3,377 sequential
decisions/s. Sequential and concurrent runs matched each lane's hashes,
action-type coverage, and reset count. It exercised retreat, hero spells, move, wait,
defend, melee, and shooting. Linux ThreadSanitizer runs cover these fixture
paths after fixing a concurrent ZIP timestamp conversion race. For high worker
counts, the oneTBB library must also be built with ThreadSanitizer to observe
its custom allocator synchronization. Neither fixture runs nor ThreadSanitizer
replace a full VCMI global-registry, resource-access, platform, and mod audit.

An eight-worker rerun also initialized the shared content library concurrently,
then compared independent battles and vector stepping against sequential
deterministic baselines, while replaying snapshot branches concurrently across
independent runtimes. All eight initialization calls returned the same library.
Two thousand mixed transitions covered eight native action types and 43 resets
with matching per-lane hashes; 1,600 restored actions matched their parent/child
hashes, legal lists, and transitions. The direct
runtime path measured 47,651 decisions/s (3.30x sequential), and the vector
path measured 17,566/s (2.09x sequential) in this short host-specific run.
Reproduce with
`scripts/run-thread-spike.sh "$HOME/Library/Application Support/vcmi" --workers 8 --decisions 250`.
The concurrent snapshot replay audit ran at 8,018 decisions/s. The full Lua
state audit, ERM translation check, and concurrent script-context
creation/destruction check passed in that run. This expands the stress fixture
to eight concurrent environments while leaving the broader registry,
resource, platform, and mod-callback audit open.
The same short profile passed at 16 workers: concurrent content initialization
returned the shared library, 4,000 mixed-action decisions matched per-lane
sequential hashes, and 3,200 snapshot replays matched parent/child hashes,
legal lists, and transitions; the mixed run completed 77 resets. Independent
battles measured 56,966 decisions/s (3.61x sequential), the vector path
measured 20,589/s (2.37x sequential), and concurrent snapshot replay measured
10,067 decisions/s. Reproduce with
`scripts/run-thread-spike.sh "$HOME/Library/Application Support/vcmi" --workers 16 --decisions 250 --skip-script-audit`.

A snapshot replay audit sampled 800 legal actions in four varied fixtures.
Each action's parent was restored and replayed; parent/child state hashes,
legal-action lists, and transition/terminal results matched, including 23
episode resets. This checks deterministic branch replay for those sampled
paths, not exhaustive snapshot correctness.

Every benchmark will report its fixture, ruleset/content version, seed policy,
whether legal actions and observations are included, number of environments,
and elapsed time. Action-loop speed alone is not presented as end-to-end Gym
throughput.

## Prototype status

The current `BattleGymSession` is a synchronous C++ layer bound to an active
VCMI battle. It provides observations, generated native `BattleAction` values,
indexed and pre-enumerated-action `step`, snapshot/restore, undo, session-start
reset, state hashing, and terminal outcome rewards. `BattleGymEnvironment`
owns a runtime supplied by a scenario factory and provides seeded reset and
independent clone by constructing a sibling runtime and restoring the source
snapshot. `BattleGymVectorEnvironment` batches independent lanes and pauses
selected lanes on request; `resetParallel`, `stepParallel`, and
`stepActionsParallel` run independent lane work on worker threads. Cross-runtime
clone, divergent lane stepping with independent undo, parallel reset, and
parallel stepping have been checked on the pinned-source fixture. A vector
reset constructs all requested seeded runtimes before replacing the current
lanes; serial and parallel reset failures preserve every existing lane. The
headless spike checks this with a late invalid hero configuration after an
earlier lane has initialized. Indexed batches validate every lane's index before
advancing any lane.
The current `BattleGymScenarioConfig` supports up to seven native creature
stacks per side (VCMI creature IDs, counts, and exact army slots); the default
slot `-1` maps each stack to its vector index, while explicit slots allow gaps
and must be unique in the native 0..6 range. It also supports loose or tight VCMI formation,
terrain entity ID, selectable VCMI hero type, optional hero participation,
primary and secondary skills, VCMI artifacts, tactics, spellbook spells, mana,
and manually controlled creature types. Each side can set VCMI's seven
starting resources in `GameResID` order; `-1` keeps the generated map's value.
The scenario can select a key from VCMI's `COMBAT_LAYOUTS` settings with
`layoutName` in C++ or `layout_name` in Python; it defaults to `default`. The
pinned core layouts also include `creatureBankNarrow` and `creatureBankWide`.
VCMI supplies the starting hexes and the layout's tactic/obstacle flags, which
are included in observations. The selected layout is part of snapshot
compatibility.
Each configured primary skill uses `-1` to retain the generated hero's value or
a nonnegative number to override it; other negative values are rejected.
This controls native surrender eligibility and payment without changing
VCMI's battle processor. Resource setup is part of snapshot compatibility.
The shorthand hero `artifacts` list asks VCMI to place each item in its first
available slot. `artifact_loadout` entries can instead select a native hero
equipment slot or backpack insertion index and, for charged artifacts, set an
exact initial charge count; unset values retain VCMI defaults. Python's
`list_artifact_slots()` returns the native equipment slot IDs/keys, and
backpack positions begin at ID 19. Invalid slot indices and charge requests
for non-charged items fail during scenario setup. Set
`hero.clear_starting_artifacts` (`clearStartingArtifacts` in C++) to remove the
generated map hero's starting worn/backpack items before applying the requested
loadout, which allows exact controlled artifact combinations.
The scenario also accepts pinned VCMI battlefield
IDs and optional static obstacle overrides. Hero specialties and native hero
setup come from the selected VCMI hero entity. Observations expose hero type
IDs and equipped artifact `[slot, type ID, instance ID, charges]` records,
including backpack items. Snapshot/restore preserves charges for artifacts on
participating heroes because VCMI charged spells consume them during battle.
Reset accepts a new config and seed; clone preserves the config. The vector
constructor and `reset()` both accept one config per lane. By
default, VCMI selects the battlefield from the configured terrain and seed;
`battlefieldId` in C++ (`battlefield_id` in Python) can pin a VCMI battlefield
entity for controlled scenarios.
`obstacle_overrides=None` preserves VCMI's seeded native obstacle generation.
An explicit list replaces only the initial static obstacles with catalog IDs
and native battle-hex positions; an empty list requests an obstacle-free
fixture. Absolute obstacles use position `-1` because VCMI stores their blocked
hexes in the obstacle catalog. The override is part of snapshot compatibility;
later obstacle triggers and changes still run through the native battle
processors.
The override changes scenario setup only; VCMI still creates the native battle
state and applies its normal battlefield effects. To
satisfy native VCMI battle setup's map/tile
callbacks without simulating an adventure world, the headless runtime generates
a minimal in-memory map scaffold with two player hero objects and native
garrisons for sides without a fighting hero; the siege fixture adds one town.
A non-fighting map hero is not used as the battle army, so its artifacts and
skills do not modify the garrison's troops. Siege scenarios expose the VCMI
town faction plus `fort`, `citadel`,
and `castle` flags; higher levels add their native VCMI prerequisites. They
can also select built building IDs from that town's native catalog; observation
includes the resulting `town_buildings` IDs. The observation's
`siege_tower_damage_ranges` vector is `[tower_min, tower_max, keep_min,
keep_max]`, calculated by the defended town.
The initial Python `BattleGymEnv` follows Gymnasium's reset/step contract,
provides a stable structured native-action space, current legal-action
sampling, and a variable-length mask aligned with its candidate list. It
exposes snapshot, restore, undo, clone, and state hashing, and passes
Gymnasium's environment checker. The spike now verifies at least one candidate
for all 13 player-selectable `EActionType` values in the pinned VCMI enum;
`NO_ACTION` and `BAD_MORALE` are engine-generated automatic actions. In
addition to focused special-rule fixtures, a matrix covers all 14 loaded
terrain/battlefield pairs with both formations, seven-stack armies,
hero/spellbook setup, artifact use, and seeded/empty obstacles: 28 scenarios
and 336 decision states on the current catalog. Candidate apply/undo is checked
in 360 decision states. The latest target audit across 400 distinct decision
states probed 63,148 client-shaped actions; all 35,914 accepted by the native
processor were present in the Gym candidate list, with identical replay hashes.
The Hypnotize edge fixture also reaches a controlled stack's turn and verifies
that all 29 candidates use the pinned controller-side hero/end actions and
original-side unit actions, pass native apply/undo, and leave observation's
controller and original stack side aligned with VCMI. A Defend branch from
this controlled root also restores to the same action list and child hash.
Separately, a baseline mirror fixture audited all 145 core army-creatures,
applying and undoing 10,693 candidates and probing 15,794 client-shaped target
actions; all 10,403 native-accepted probes were present. These are broad
fixture checks. A second audit covered 84 core secondary-skill level setups,
120 individually equipped core hero artifacts, and all 163 core hero types:
12,963 candidates passed apply/undo, and all 11,862 native-accepted target
probes were present. A full skill-level-by-single-artifact audit then covered
all 10,080 combinations of the 84
skill setups and 120 artifacts: 358,614 candidates passed apply/undo and all
328,374 native-accepted target probes were present. A 33,408-fixture covering
array then crossed hero type, army creature, one equipable artifact, and one
secondary skill level so all six pairwise catalog combinations were audited:
2,121,081 candidates passed apply/undo, and all 16,962 native-accepted targets
in the sampled target-oracle states were present. A separate 8,555-fixture
cross covered every core creature × core combat spell pair: 730,558 candidates
passed apply/undo, and every native-accepted target in the sampled target
oracles was present. A further cross covered every individually equipable core
artifact × core combat spell pair: 359,650 candidates passed apply/undo, and all
7,023 native-accepted targets in the sampled target oracles were present. These
crosses were joined by a full core skill-level × combat-spell pass: 4,956
fixtures, 227,700 candidates applied/undone, and all 5,264 native-accepted
targets in sampled target oracles were present. All 7,140 distinct two-item
loadouts from the 120 individually equipable core artifacts were also checked;
264,469 candidates passed apply/undo and all 3,885 native-accepted targets in
the sampled target oracles were present. All 12 core combination artifacts,
containing two to nine native component artifacts, were then checked as direct
battle loadouts: 480 candidates passed apply/undo and all 432 native-accepted
targets in the target oracles were present. A four-dimension covering array
then combined core hero, skill-level, combat-spell, and combination-artifact
catalogs. Its 14,154 fixtures covered all 31,937 pairs; 699,885 candidates
passed apply/undo, and all 749 native-accepted sampled targets were present.
The matrix was extended to include all 145 core army creature types and the 14
valid core terrain/battlefield pairs. Its 25,147 fixtures covered all 84,529
pairs among heroes, creatures, skill levels, combat spells, combination
artifacts, and terrain/battlefield; 2,168,423 candidates passed apply/undo, and
all 1,004 native-accepted sampled targets were present. This covering array
does not test the full six-way Cartesian product or siege interactions in the
same fixtures. A separate exhaustive cross covers all core hero types, town
factions, and fortification levels together, with native action-target and
snapshot checks on a representative slice. Another exhaustive cross covers
each individually equipable core artifact against every town faction and
fortification level, also with native action-target and snapshot checks on a
representative slice. A pairwise covering array also combines all unordered
pairs of individually equipable core artifacts with town faction and
fortification level. It does not enumerate every artifact pair under every
siege configuration. All 12 core combination artifacts are also crossed with
every town and fortification level, with action-target and snapshot checks on a
representative slice. A pairwise covering array also combines core hero types,
combination artifacts, town factions, and fortification levels. These arrays do
not cover the full higher-order products. A deterministic three-artifact
covering audit pairs each distinct core artifact pair with one distinct third
artifact in the default battle setup; it does not enumerate every possible
three-item loadout. Interactions across siege, creature, skill, spell, terrain,
and obstacle dimensions remain open.
The terminal semantics and configurable reward perspective/scale are
implemented. Observations currently use the structured dictionary encoding;
the single environment also supports both native-action and legal-index action
spaces. The `effective_bonuses.details` and `active_spell_effects` string fields
preserve native text, including long or non-ASCII mod values; their Gym spaces
do not impose a content length or ASCII limit. Space sampling uses short example
strings, while `contains()` accepts any Python string. See [the measured
spike](spike.md) for current fixture checks.
