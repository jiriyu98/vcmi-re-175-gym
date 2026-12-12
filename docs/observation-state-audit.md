# Observation and transition-state audit

This audit compares the Gym observation and snapshot against the official VCMI
1.7.5 battle state at commit
`6901839ae9760dfcd1d5ff2c4aa4ef6968fee752`. Gameplay semantics below are
derived only from that pinned source. Local Gym code supplies the observation
and snapshot adapters.

## Official runtime state mapped to the Gym

| Official 1.7.5 state | Snapshot coverage | Observation coverage |
| --- | --- | --- |
| `BattleInfo`: round, active stack, sides, stacks, obstacles, siege info, battlefield, terrain, tactics, town/tile, battle bonuses, replay flag | Battle snapshot serializer stores these fields. `BattleLayout` is stored separately; battle bonus topology is rebuilt and the raw bonus list order is restored. | Exposed across top-level battle fields, units, obstacles, siege and town fields, side/hero fields, and bonus data. |
| `SideInBattle`: player, hero and army IDs; cast count; used-spell history; enchanter counter; initial/additional mana | Included by `BattleInfo` battle snapshot serialization. | Exposed as side IDs, `side_state`, and `used_spells`. |
| `CUnitState`: health components, shots/casts used, retaliation usage/cache, position, clone ID, and per-turn flags | Copied field-by-field by `saveBattleSnapshot()` / `loadBattleSnapshot()`. Bonus caches and environment pointers are rebuilt when the replacement battle is initialized. | Exposed through unit health/count fields, `runtime_counters`, `runtime_flags`, capabilities, clone ID, position and turn flags. |
| `CStack`: ID, creature type, base amount, owner, slot, side, initial position, and bonus node | Its battle snapshot serializer stores structure and bonus-node state. Stack runtime state is captured separately; links to army and battle nodes are rebuilt. | Exposed through unit identity, ownership, controller, slot, side, base amount, initial/current position and bonus records. Compact observations also expose each active spell bonus's 16 numeric fields, including duration flags and turns remaining. |
| `SiegeInfo` and fortification state | `SiegeInfo` is in the battle payload; town/fortification objects remain part of the matching scenario runtime. | Wall/gate states, fortification health, moat, town faction/buildings and tower/keep damage ranges are exposed. |
| Spell-created obstacle mutable flags omitted by VCMI's obstacle serializer (`removeOnTrigger`, `revealed`) | Stored separately and restored by unique obstacle ID. The other serialized obstacle fields are in the battle payload. | Spell trigger, duration, caster data, behavior flags and affected hexes are exposed. |
| Participating heroes and players changed during a battle | Hero mana, artifact positions/charges, and participating players' resources are captured separately. | Hero identity, skills, morale/luck, mana, spell availability, artifacts/charges and player resources are exposed. |
| Handler RNG and Gym weighted-creature-spell RNG | Serialized into the snapshot and included in its fingerprint; the pending weighted spell and stack are also saved. | Pending weighted spell is exposed. Optional `deterministic_rng_state` carries a versioned binary bundle of both RNG streams; ordinary policy observations omit it. |
| Server scripts, query stack, timers and processor caches | Script state is saved only within the documented representable Lua/ERM state contract. The query boundary is validated; unsupported concurrent queries are rejected. Timer handler maps, update-throttle counters, and every player's `turnTimer` are captured and restored. Processor result caches are cleared on restore. | Persistent script state is opt-in and serialized only within that same supported contract. Query internals, timers and processor caches are not policy features. |

This inventory checks declared battle fields and the snapshot adapters; it does
not prove that every mod callback or every possible battle rule is represented
by a policy observation. In particular, VCMI's bonus limiters, parameters,
updaters and propagation graph can affect transitions. The default compact
bonus records describe effective bonuses but are not the complete source graph.
Active spell effects also have a compact numeric projection that preserves
their native duration state; it does not serialize arbitrary bonus limiters,
parameters, updaters, or propagation graphs. Use
`include_lossless_bonus_data=True` together with
`include_shared_bonus_source_graph=True` when a policy needs the serialized
bonus data and shared source graph in its input. Persistent script state is
separately opt-in with `include_persistent_script_state=True`; arbitrary Lua
userdata, threads and other unsupported script state still cannot be made
observable or snapshotable by that option.

## Markov and deterministic-search contract

There are two different meanings of “complete state” here:

* For a stochastic game model, the policy observation plus the legal-action
  list is the agent's decision input. The Gym treats engine randomness as
  transition randomness. The pending weighted creature spell is exposed
  because VCMI selects it before the player chooses an action.
* For deterministic replay of a fixed seeded run, the native snapshot and
  `state_hash()` contain RNG state. The optional
  `include_deterministic_rng_state=True` observation field also exposes both
  serialized RNG streams for a policy that needs deterministic state as input.
  Two nodes can therefore have the same default policy observation but
  different hashes and different next sampled random outcomes.

The default policy observation treats engine randomness as transition
stochasticity. A deterministic-state policy can also request
`include_deterministic_rng_state=True`; `include_native_state_payloads=True`
enables it together with lossless bonus and supported persistent script state.
The complete state is not universally observable because unsupported dynamic
script state is rejected by snapshot capture rather than silently serialized.
Search implementations that replay fixed seeded trajectories should key nodes
by `state_hash()` (or retain native snapshots), not by default
policy-observation equality.

The reproducible `scripts/audit-observation-rng.py` fixture demonstrates this
distinction using only Gym APIs. It also verifies that the optional RNG payload
matches for equal seeds and differs for different seeds. It fixes the
battlefield, resources and
obstacles, then starts identical policy observations and legal-action lists at
seeds `1201` and `1202`. It applies the same legal policy actions until a native
shoot produces different child observations. Each branch is then restored and
replayed to its own identical child hash and observation. On the pinned content
set the first divergence is decision 2. This is expected stochastic behavior;
the snapshot and deterministic hash preserve the RNG-bearing search state.
Run it with
`scripts/run-python.sh "$HOME/Library/Application Support/vcmi" "$PWD/scripts/audit-observation-rng.py"`.

This is an explicit current limitation, rather than a claim that rollback is
incomplete: snapshot/restore carries the hidden state needed to reproduce a
branch within the supported battle, script, query and timer boundary described
in [snapshot design](snapshot-design.md). Expanding that boundary requires a
new inventory of any newly enabled concurrent systems before they can safely
participate in search.
