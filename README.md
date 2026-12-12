# VCMI 1.7.5 Gym

This project targets battle behavior from the upstream VCMI `1.7.5` tag only.
The pinned source commit is `6901839ae9760dfcd1d5ff2c4aa4ef6968fee752` in
[`upstream/vcmi`](upstream/vcmi).

The headless native battle runtime and initial Gym/search APIs are in place.
Adventure-map and UI code are excluded from the environment interface. Battle
rules remain in the pinned VCMI source; project code is building the isolated
environment boundary and state snapshot/search facilities around those native
rules. The C++ core has a runtime-owning `BattleGymEnvironment` with seeded
reset and clone, plus an initial scenario configuration for armies and heroes.
A low-level `BattleGymSession` handles VCMI actions and search snapshots. Scenario reset
supports VCMI terrain IDs, loose/tight formation, selectable VCMI hero types,
hero battle inputs, explicit VCMI battlefield selection, native battle-layout
selection, and siege setup with
native town-faction selection plus Fort, Citadel, and Castle levels. Scenario
inputs can keep seeded native obstacle generation, replace it with explicit
VCMI static obstacle IDs/hexes, or request an empty battlefield. Single and
vector Gymnasium adapters are available; exhaustive scenario setup and
legal-action parity coverage remain in progress.
The native library target is `vcmi_battle_gym` (CMake alias
`vcmi::battle_gym`); linking it provides the Gym and pinned VCMI include paths.
Each scenario side can also set VCMI's seven starting resources, including the
gold that controls native surrender eligibility; `-1` leaves a resource at the
generated map default.
Siege scenarios can also list arbitrary built IDs from that VCMI town's
catalog in `config.siege.building_ids`. Python's
`list_town_buildings(town_faction_id)` returns available `{id, key}` entries;
pass `-1` to inspect the built-in Castle fixture. The observation exposes the
defended town's native building IDs as `town_buildings`.

The current C++ scenario input is documented in
[`spike/BattleGymScenario.h`](spike/BattleGymScenario.h). Scenario IDs refer to
the entity catalog loaded by the pinned VCMI runtime.
Set `layout_name` to a key in VCMI's `COMBAT_LAYOUTS` settings; the default is
`default`. Core 1.7.5 also defines `creatureBankNarrow` and `creatureBankWide`.
The selected layout controls native starting hexes, tactic allowance, and
obstacle allowance; the observation reports the resolved layout fields.
Python's `list_catalog(kind)` queries those same loaded VCMI catalogs for
`creatures`, `heroes`, `spells`, `secondary_skills`, `artifacts`,
`town_factions`, `terrains`, `battlefields`, and `obstacles`. Entries include
the numeric
`id` used by `ScenarioConfig`, the VCMI `key`, content `scope`, and localized
`name`. Spell entries also report combat/adventure/special/creature-ability
flags and level; terrain, battlefield, town, and obstacle entries include
their corresponding native selection flags. Artifacts also expose hero slots,
charge/combination/scroll flags, and the associated war-machine creature ID.
The IDs include loaded mods and
must be read from the catalogs for the current VCMI content installation.
Each `StackConfig` can set its native army `slot` from 0 to 6; `-1` (the
default) assigns the stack its index in the input list. This lets a scenario
leave gaps in the army and preserve VCMI's original stack slots.

```python
from vcmi_battle_gym import StackConfig, list_catalog

combat_spells = [
    spell for spell in list_catalog("spells") if spell["combat"] and not spell["special"]
]
creatures_by_key = {creature["key"]: creature["id"] for creature in list_catalog("creatures")}

stack = StackConfig()
stack.creature_id = creatures_by_key["core:pikeman"]
stack.count = 19
stack.slot = 4
config.attacker.army = [stack]
```

The Python config exposes the same inputs. For example, `terrain_id = 1`
selects VCMI's Sand terrain, `battlefield_id` selects a VCMI battlefield entity
(`-1` leaves selection to VCMI), `formation = 1` selects Tight formation, and
`hero_type_id` selects an entity from VCMI's loaded hero catalog:

```python
from vcmi_battle_gym import BattleGymEnv, ScenarioConfig

config = ScenarioConfig.default_fixture()
config.terrain_id = 1
config.attacker.formation = 1
config.attacker.hero.hero_type_id = 0
config.attacker.hero.clear_starting_artifacts = True
config.attacker.hero.artifacts = [7]  # VCMI Centaur's Axe
config.siege.enabled = True
config.siege.town_faction_id = 1  # VCMI Rampart; -1 selects the Castle fixture
env = BattleGymEnv(config=config, seed=175)
```

For controlled loadouts, use `hero_slots` from `list_catalog("artifacts")` to
see the native worn positions supported by each artifact. VCMI still checks a
position against the rest of the loadout. Entries report whether an artifact
can go in a hero backpack; available backpack space is checked at setup, and
war machines cannot go there. `list_artifact_slots()` lists worn slot IDs/keys;
backpack positions start at 19 and use native VCMI indices. A position of `-2`
asks VCMI to choose the first available slot, and
`charges = -1` preserves the artifact's native default. Set
`clear_starting_artifacts = True` to replace the generated hero's original
equipment with the configured loadout:

```python
from vcmi_battle_gym import ArtifactConfig, list_catalog

artifacts = {
    artifact["key"]: artifact
    for artifact in list_catalog("artifacts")
    if artifact["hero_equipment_equipable"]
}
axe = artifacts["core:centaurAxe"]
loadout = ArtifactConfig()
loadout.artifact_id = axe["id"]
loadout.position = axe["hero_slots"][0]
config.attacker.hero.artifact_loadout = [loadout]
```

To pin a static obstacle, use an ID and position from VCMI's obstacle catalog
that are valid for the selected terrain and battlefield. Set
`config.obstacle_overrides = []` for no static obstacles, or leave it `None` to
keep VCMI's seeded obstacle generation:

```python
from vcmi_battle_gym import ObstacleOverride

obstacle_config = ScenarioConfig.default_fixture()  # dirt terrain, no siege
obstacle = ObstacleOverride()
obstacle.obstacle_id = 0  # VCMI core obstacle catalog ID
obstacle.position = 88     # VCMI battle hex
obstacle_config.obstacle_overrides = [obstacle]
obstacle_env = BattleGymEnv(config=obstacle_config, seed=175)
```

The native and Gymnasium API goals, including clone/restore/undo for search,
are recorded in [`docs/gym-search-contract.md`](docs/gym-search-contract.md).
The current battle-training readiness, known limits, and deferred adventure-
world work are summarized in [`docs/rl-readiness-and-todo.md`](docs/rl-readiness-and-todo.md).
The headless spike and its measured action-loop throughput are recorded in
[`docs/spike.md`](docs/spike.md). The official-source state inventory and
snapshot restore boundary are in [`docs/snapshot-design.md`](docs/snapshot-design.md).

## Configure and build the spike

Initialize the pinned upstream checkout and its FuzzyLite submodule, then run:

```sh
git submodule update --init upstream/vcmi
git -C upstream/vcmi submodule update --init AI/FuzzyLite
scripts/configure.sh
cmake --build build --target vcmi_175_battle_spike --parallel
cmake --build build --target vcmi_175_battle_thread_spike --parallel
cmake --build build --target vcmi_175_battle_cpp_api_smoke --parallel
scripts/run-spike.sh
scripts/run-thread-spike.sh
scripts/run-cpp-api-smoke.sh
```

`spike/cpp_api_smoke.cpp` is a downstream-style native consumer. It creates a
two-lane seeded vector environment through `vcmi_battle_gym`, inspects lanes in
parallel, clones a battle, then checks snapshot/restore and batched forward
replay against the same child hash. Use it as a compact example of the C++
search API.

`run-spike.sh` uses VCMI's normal user data directory by default. Pass a data
directory and step count as arguments to override it. The runtime generates a
small in-memory map scaffold with two player hero objects and native garrisons
for sides without a fighting hero; the siege fixture adds one town.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-siege-catalog`
to check every core town faction, fortification level, and native town building
against VCMI legal actions, target acceptance, clone, and rollback behavior.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-creature-siege-cross`
to cross all core army creatures with core town factions under Castle siege.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-siege-cross`
to cross all core hero types with every core town faction and fortification level,
including native target-oracle and snapshot replay checks.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-siege-cross`
to cross every individually equipable core artifact with all core town factions
and fortification levels.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-pair-siege-cross`
for pairwise coverage of all individually equipable artifact pairs with siege
towns and fortification levels.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-creature-cross`
to cross core hero types with core army creatures and compare native hero/unit
observations and legal candidate apply/undo behavior.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-artifact-cross`
to cross core hero specializations with individually equipable core artifacts.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-skill-cross`
to cross core hero specializations with all core secondary skill levels.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-creature-artifact-skill-pairs`
to cover every pair among core heroes, army creatures, individually equipable
artifacts, and secondary skill levels, with native action and rollback checks.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-terrain-spell-cross`
to audit the full VCMI combat-spell catalog on every loaded terrain/battlefield pair.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-obstacle-spell-cross`
to cross every VCMI-applicable core static obstacle with all core combat spells,
including native target-oracle checks and per-obstacle snapshot replay.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-siege-spell-cross`
to cross the core spell catalog with Castle sieges in every core town faction.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-hero-spell-cross`
to cross every core hero specialization with the full core combat spell catalog.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-creature-spell-cross`
to audit all pairs of core army creatures and core combat spells against native
legal actions, target rules, and rollback.
Add `--audit-creature-spell-target-cross` to run the target oracle and
snapshot/clone/forward replay checks on every creature/spell pair. The full
cross has passed over one million client-shaped target probes with zero
omissions and identical replay.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-spell-cross`
to cross every individually equipable core artifact with each core combat spell,
including native legal-action, target, and snapshot replay checks.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-pair-cross`
to audit every distinct pair of individually equipable core artifacts and its
effect on native hero bonuses, legal actions, and snapshots.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-artifact-triple-cover`
to pair every distinct core hero artifact pair with one deterministic third
artifact, checking native loadouts, legal actions, targets, and snapshot replay.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifacts`
to equip every core combination artifact directly and verify its native parts,
bonus state, battle behavior, and snapshot replay.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-siege-cross`
to cross all core combination artifacts with town factions and fortification
levels.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-hero-siege-cross`
for pairwise coverage of hero types, combination artifacts, siege towns, and
fortification levels.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-cross`
to cover every pair among core hero types, skill levels, combat spells, and
combination artifacts in controlled VCMI battles.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-combined-artifact-creature-pairs`
to extend the covering matrix with all core army creature types and the 14
valid core terrain/battlefield pairs.
Run `scripts/run-spike.sh "$HOME/Library/Application Support/vcmi" --audit-skill-spell-cross`
to cross all core secondary-skill levels with each core combat spell and check
native spell eligibility, legal actions, targets, and snapshot replay.
For sieges, the hero-less attacking garrison belongs to the opposing red player;
the blue player owns the defended town.

The configure script verifies the official VCMI commit and applies 33 recorded
local patches for the headless build, Gym API, exact battle snapshots, scripting
state, thread-safe independent runtimes, and measured hot paths. They add Gym
and snapshot entry points around VCMI's battle processor; they do not import
gameplay code from another VCMI version. The early battle-finished and bonus
collection fast paths are compared directly with their pinned 1.7.5 algorithms.
Movement reachability is checked against VCMI's unbounded result across the
scenario matrix. The spell-range container change is compared with the pinned
ring algorithm plus VCMI's effect expansion at every battlefield center for
each loaded combat spell and level. The broader action-target audit probes
63,148 client-shaped actions across 400 states and reports zero omitted native
accepts. The full patch-by-patch source and evidence inventory is in
[the source-fidelity audit](docs/source-fidelity-audit.md).
Snapshot restore still rebuilds the native army/stack bonus graph, but skips
runtime resets that the snapshot immediately overwrites. Ordinary battle setup
and VCMI's script save format remain unchanged. The spike configuration enables
Lua and ERM, and its build targets depend on those scripting modules so runs use
the patched in-tree modules.
The script refuses a different VCMI commit or unrelated local changes
to the patched upstream files.

On Linux with VCMI's build dependencies installed, build and run the
ThreadSanitizer version with:

```sh
scripts/build-thread-spike-tsan.sh
scripts/run-thread-spike-tsan.sh "$HOME/Library/Application Support/vcmi"
```

Both thread spike launchers accept `--workers N` and `--decisions N`.
For example, append `--workers 8 --decisions 100` to check higher concurrent
environment creation and stepping with a shorter rollout. `--skip-script-audit`
omits the extra long Lua snapshot/event audit while keeping server scripting
enabled in every battle runtime.
Python configuration and all spike/Gym launch scripts run the same source-pin
and patch-diff check before building or executing, so they cannot silently use
a later checkout or unrecorded upstream edits.

## Python Gymnasium adapter

Create an isolated Python environment and build the optional binding:

```sh
python3 -m venv build/gym-venv
build/gym-venv/bin/pip install pybind11 gymnasium==0.29.1 numpy
scripts/configure.sh
scripts/configure-python.sh
cmake --build build --target _core --parallel
```

The runner wires VCMI's usual data directory and resource paths, then adds
the built package to `PYTHONPATH`:

```sh
scripts/run-python.sh "$HOME/Library/Application Support/vcmi" -c \
  'from vcmi_battle_gym import BattleGymEnv; env = BattleGymEnv(); obs, info = env.reset(seed=175); print(len(info["legal_actions"]), env.observation_space.contains(obs))'
```

`BattleGymEnv` follows the Gymnasium `reset` and `step` contracts. Its stable
structured action space represents a native VCMI `BattleAction`; sampling
chooses from the current `info["legal_actions"]`. Set `action_encoding="index"`
to expose a scalar index action space that samples a legal candidate. Both
action forms are accepted by `step()`. Observations and `info` include
a mask aligned with that legal-action list, with no fixed candidate limit. The
index action mode can skip Python candidate dictionaries in per-step `info`
with `include_legal_actions_in_info=False`. `info` still includes the legal
action count, compact NumPy `legal_action_types`, and `action_mask`; call
`env.legal_actions()` to materialize the full native candidates when needed.
This option requires index actions and defaults to `True` for compatibility.
In compact mode, call `env.legal_actions()` before sending a structured action
to `step()`; index actions need no materialization.
`BattleGymVectorEnv` accepts the same option; vector actions are already lane
indexes, and `legal_actions(lane)` materializes one lane's candidates on demand.
The environment also exposes `snapshot()`, `restore(snapshot)`, `undo()`,
`clone()`, `legal_actions()`, `state_hash()`, and `close()`. `close()` releases
the native battle runtime, is safe to call more than once, and makes later
stateful operations fail with `RuntimeError`. `restore()` returns the restored
observation and info. Variable-length unit, spell, and obstacle data
use Gymnasium `Sequence` spaces. Native C++ search uses complete VCMI
`BattleAction` values and avoids Python conversion. For sequential rollouts, the
C++ session also provides `stepForward(index)`: save a root snapshot, advance
without per-edge undo frames, then restore the root. Use ordinary `step()` and
`undo()` when the search needs to backtrack one branch edge at a time. Python's
single and vector Gym adapters expose the same opt-in operation as
`step_forward(action)` and `step_forward(indices)`. Vector `step_forward()`
leaves terminal and truncated search children in place for snapshot restore;
ordinary vector `step()` retains Gymnasium's autoreset behavior.
Native C++ callers can use `snapshot(true)` or vector `snapshot(lane, true)`
after generating legal actions to carry that root candidate list across
restores. The default `snapshot()` omits the cache for synchronization after
direct runtime mutation. Python callers can opt in with
`snapshot(preserve_legal_actions=True)`; vector lanes accept the same keyword.
To check that rejected resets preserve native lanes and Python seed streams, run
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-python-reset-atomicity.py"`.
To check background `step_async()` / `call_async()` dispatch, lane accessors,
per-lane reward and episode-limit settings, pending-operation guards, and
parity with synchronous `step()`, run
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-python-vector-async.py"`.
To run Gymnasium's `check_env` and verify registered single/vector observation
and action spaces, run
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-python-gym-contract.py"`.
To verify native terminal rewards, episode-limit precedence, vector autoreset
metadata, and snapshot replay of retained terminal leaves, run
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-python-terminal-contract.py"`.
Episode time limits are optional and disabled by default. The direct Python
environment constructors accept `max_episode_steps=N` and report Gymnasium
truncation; the elapsed count is observable and included in Python snapshots
and hashes.
`reward_perspective` can be `"actor"` (default), `"attacker"`, `"defender"`, or
`"none"`; `reward_scale` applies a finite multiplier. Perspective rewards are
zero during play and on draws. Reward settings do not change the underlying
battle state or its snapshots.

The single environment is registered as `VCMI-Battle-v1`, so standard
Gymnasium construction works:

```python
import gymnasium as gym

env = gym.make("VCMI-Battle-v1", seed=175)
```

For batched work, `BattleGymVectorEnv` uses VCMI's native worker pool. Its
observation structure follows Gymnasium's `batch_space` contract: fixed-shape
fields are stacked along the lane axis, while variable-length `Sequence`
fields remain tuples of per-lane sequences, so units/effects do not need
arbitrary padding limits. Each action is an index into that lane's
`info["legal_actions"]`, and `sample_actions()` draws one currently legal
index per lane:

```python
from vcmi_battle_gym import BattleGymVectorEnv

envs = BattleGymVectorEnv(num_envs=4, seed=175, workers=4)
observations, infos = envs.reset(seed=175)
indices = envs.sample_actions()
observations, rewards, terminated, truncated, infos = envs.step(indices)
snapshot = envs.snapshot(0)
envs.restore(0, snapshot)
```

Terminal lanes in ordinary `step()` autoreset according to Gymnasium's vector
convention; their terminal observation and info are in
`infos["final_observation"]` and
`infos["final_info"]`. `reset_lane`, `undo`, `clone_lane`, and per-lane state
hashes are available for explicit control. Native C++ vector search does not
autoreset and retains independent per-lane rollback stacks. Gymnasium's
`step_async()` dispatches a validated batch to a background Python worker, and
`step_wait()` collects its result. State operations are rejected while a batch
is pending. For high-throughput tree edges,
`BattleGymVectorEnvironment::stepForwardTransitionsParallel()` in the native
C++ API returns transitions only; it skips observation, legal-action, and hash
construction until the caller chooses to inspect a node. Save a root snapshot
before forward rollouts and restore it when the search returns to the parent.
The low-level pybind vector object exposes the same path as
`step_forward_transitions()`.
The Gymnasium vector helpers `call()` / `get_attr()` expose per-lane battle
state and search operations; `set_attr()` supports per-lane reward perspective
and scale, plus per-lane episode limits. All lanes must either enable a limit
or leave limits disabled so their observation schemas remain uniform.
`call_async()` / `call_wait()` use the same pending-operation guard.
Both wait methods accept an optional timeout; timing out leaves the operation
pending so it can be collected later without exposing an in-flight lane state.
Gymnasium's custom vector constructor is also registered:

```python
envs = gym.make_vec(
    "VCMI-Battle-v1",
    num_envs=4,
    vectorization_mode="custom",
    vector_kwargs={"seed": 175, "workers": 4, "episode_step_limit": 512},
)
```

Use `episode_step_limit` in `vector_kwargs` to enable vector episode truncation
through `gym.make_vec`; Gymnasium reserves and overwrites `max_episode_steps`
for custom vector entry points. Direct `BattleGymVectorEnv` construction keeps
the standard `max_episode_steps` argument.

The process-wide VCMI content catalog is initialized once before lane workers
run. Each lane owns its own game state, handler, random generators, and rollback
stack. The workers still share process-wide engine registries. The current
four-worker fixture passes mixed-action hash/replay checks and the full Linux
ThreadSanitizer audit, including Lua snapshots and event subscriptions. A
16-worker run passes the native full audit and instrumented core TSan paths;
the full Lua audit under TSan is limited by sanitizer memory overhead. This
covers the exercised paths but does not prove every VCMI mod and global path
thread-safe. On Linux, run
`scripts/build-thread-spike-tsan.sh`, then
`scripts/run-thread-spike-tsan.sh <VCMI data directory>` to repeat that audit.

Each unit observation includes base stats, melee/ranged damage and attack
values, retaliation availability, current action capabilities, runtime flags,
clone identity, and active spell IDs. When `include_bonus_details=True`, it
also includes per-effect VCMI bonus values and durations read from the native
VCMI stack. The compact `active_spell_effect_stats` sequence always exposes
each active spell-sourced bonus's 16 integer fields, including native duration
flags and remaining turns, without descriptive strings. Spell-created obstacles expose
their native lifetime, caster values, trigger and behavior flags. Hero skills
and per-stack morale/luck are part of the observation too.
When VCMI selects a weighted creature spell for the active stack, the
observation exposes `pending_creature_spell_stack` and
`pending_creature_spell`; each is `-1` when no weighted spell is pending.
The default observation omits descriptive effective-bonus collections and
`active_spell_effects` to keep policy rollouts compact. The keys and spaces
remain present with empty sequences; `active_spell_effect_stats` stays
available so policies can distinguish timed spell states. Native unit values,
active spell IDs, legal actions, and transitions are unchanged. Set
`include_bonus_details=True` on `BattleGymEnv` or `BattleGymVectorEnv` when a
policy needs those derived records. Benchmark both modes with
`scripts/benchmark-python-vector.py`; use `--include-bonus-details` to measure
the expanded observation.
For server-script battles, `include_persistent_script_state=True` adds the
compact script-state payload used by the Gym snapshot contract: VCMI `DATA`,
supported Lua scalar globals, and reference-preserving Lua table graphs.
This is opt-in because it may expose mod-private state; ordinary observations
avoid serializing script contexts.
Use `include_native_state_payloads=True` on either Gymnasium adapter to enable
the script payload, lossless VCMI bonus/source-graph payload, and
`deterministic_rng_state` in one observation-space configuration. The RNG field
is an opaque, versioned binary bundle of VCMI's handler RNG and the Gym's
weighted-creature-spell RNG. Set `include_deterministic_rng_state=True` to
request only that field. Script values outside the snapshot format's supported
types remain unsupported.
For lossless bonus observations, set `include_shared_bonus_source_graph=True`
to return the deduplicated graph once as `bonus_source_graph_bundle`, with
per-entity roots in `bonus_source_graph_roots`; effective bonus records remain
available while repeated graph payloads are omitted. This is optional and does
not change the default observation schema.
