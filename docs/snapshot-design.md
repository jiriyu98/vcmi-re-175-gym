# Battle snapshot design notes

All battle rules and state semantics below are derived from the pinned official
VCMI 1.7.5 source at `6901839ae9760dfcd1d5ff2c4aa4ef6968fee752`. Local upstream
patches add snapshot/restore storage and accessors, plus a semantics-preserving
early return in `battleIsFinished()` after it finds one eligible living unit on
each side. Battle transitions continue to run through VCMI's native processors.

## State inventory from the pinned source

| State | Official source behavior | Snapshot consequence |
| --- | --- | --- |
| Active battle list | `CGameState::serialize` does not serialize `currentBattles`. | Capture the active battle separately from ordinary game saves. |
| Battle structure | `BattleInfo::serialize` covers sides, round, active unit, stacks, obstacles, siege state, battlefield, terrain, and exported battle bonuses. Its raw bonus list and layout pointer are not serialized. | Preserve layout and the battle node's raw bonus-list order/multiplicity. The raw list is recorded as exported-bonus indices plus slots for propagated bonuses that `localInit()` reconstructs, then reinstated after topology rebuild. The spike verifies byte-identical bonus source graphs after snapshot restore. |
| Spell-created obstacle flags | Pinned `SpellCreatedObstacle::serialize` omits the mutable `removeOnTrigger` and `revealed` fields even though combat updates and reads them. | `BattleSnapshot` captures, hashes, validates, and restores both fields separately before installing a decoded battle. Native-action fixtures cast VCMI Land Mine, snapshot and clone its four generated obstacles, trigger one with a legal move, and replay the removal branch to the identical child hash; a separate Quicksand fixture clones the cast state and replays its persistent `revealed` update to the identical child hash. Force Field and Fire Wall are also cast through native hero actions; their passability, trigger status, lifetime, affected hexes, clone, pre-cast replay, and post-cast restore are checked against native state. Force Field blocks a reachable hex; Fire Wall damages a moving stack and replays that branch. Both timed obstacles are advanced through native round changes until VCMI removes them, with the expiry transition replayed from a snapshot. |
| Town moat obstacles | Pinned VCMI constructs the defended town's moat by casting its configured passive moat ability at battle start; most instances use `MOAT`, persist indefinitely, and stop movement despite remaining passable. Tower uses dispellable hidden land mines instead. | Native siege fixtures cover all nine core town factions and their eight moat-trigger variants, clone setup state, trigger each moat with legal attacker movement, compare damage to the configured minimum, check stop/removal behavior, and replay the trigger branch to the identical child hash. An empty static-obstacle override verifies that scenario setup preserves moats and Tower's spell-created mine instances. |
| Obstacle-removal spell targeting | Official Remove Obstacle tiers remove `USUAL` at base, add Fire Wall at advanced, and allow any `SPELL_CREATED` obstacle at expert, all at the selected location. Native `MOAT` instances do not match `SPELL_CREATED`. Expert Dispel separately uses range `X` and its optional Remove Obstacle effect to clear spell-created obstacles battlefield-wide. | Native hero-action fixtures use test-only spell-specific `BonusType::SPELL` mastery sources because these spells have no school. Remove Obstacle tiers and expert Dispel are cloned and replayed from snapshots; siege fixtures check that expert Dispel preserves Castle `MOAT` obstacles and removes Tower's dispellable mine moat. |
| Stack identity/base | `CStack::serialize` stores base identity and bonus-node state, but explicitly omits `CUnitState` and its battle pointer. | Snapshot stack structure and runtime state separately; rebuild links when restoring. |
| Unit runtime | `CUnitState` stores health, shots, casts, retaliation count/cache, position, clone identity, and per-turn flags. It also owns environment pointers and derived bonus caches. | The prototype copies the serialized runtime fields into a compact typed value; pointers and derived caches are initialized against the restored bonus graph. |
| Randomness | `GameRandomizer::serialize` includes the global generator and current-version per-hero/per-object morale, luck, and combat generators. Battle obstacle placement uses a local deterministic generator during setup. The official client separately uses its default RNG to choose one weighted creature spell when a stack activates. | Restore the complete handler randomizer and a seeded Gym client-action RNG plus its pending weighted spell selection. Immutable serialized client-RNG state is shared between snapshots until a new weighted spell draw. Setup randomness has already been consumed at decision points. |
| Processor state | `BattleProcessor::serialize` is empty. Its result processor keeps private battle result and finishing records used by `battleIsEnding`. | The local adapter clears those records on restore; the Gym's terminal result is preserved separately from the battle query. |
| Hero/player state | Combat can spend hero mana and charges on spell-granting artifacts; surrender spends player gold. Confirming a battle result also applies casualties, artifacts, experience, and other world effects. | The prototype snapshots hero mana and each participating hero's top-level worn/backpack artifacts, slots and charges (combination components are represented by their locked parent item), plus both players' resources. The battle Gym terminates before result confirmation applies adventure-map effects. |
| Battle timers | `TurnTimerHandler` keeps mutable timer maps, `lastUpdate` throttling counters, and `endTurnAllowed`; timer packs also update `PlayerState::turnTimer`. Its normal save serializer omits `lastUpdate`. | Gym snapshots copy all three handler maps and every player's `turnTimer` field. Restore decodes and validates this state before replacing the live battle, then commits it with the rest of the snapshot. The default headless fixture currently leaves timers disabled; custom runtimes can still use the same rollback path. |
| Player queries | Battle setup/completion create battle and dialog queries. Query stacks are not part of `BattleInfo`. | Restore replaces the battle result from the snapshot, removes any generated result dialog without calling its confirmation callback, and restores the next query ID. Capture and restore accept only the target battle's query and its result dialog; they reject unrelated/other-battle queries because the Gym does not serialize the general query stack. |
| Server script state | With `SCRIPTING_ENABLED`, ordinary `CGameHandler::serialize` saves each context through `saveState()`. | Gym snapshots use a separate snapshot contract: VCMI `DATA` in its ordinary JSON-tree form, plus top-level Lua scalar globals and a reference graph for representable tables. Global Lua graph snapshots preserve cycles, shared references, table-identity keys, anchored function keys, and serializable metatables. References to the unchanged `BATTLE`, `EVENT_BUS`, `GAME`, `SERVER`, and `SERVICES` proxies are encoded by global name and rebound in the restored context. `battle.Unit` userdata from battle callbacks are encoded by battle and unit ID, and repeated references to the same Lua userdata share a graph node; restore resolves the ID in the restored battle. `CGHeroInstance` userdata is encoded by the hero's object ID, checked against the battle's participating heroes, and rebound through VCMI's game callback. The corresponding official Lua API metatables must be loaded by the script. Scalar and table keys are represented directly or by graph reference; function keys require a stable anchor in a global table. Source-defined closures reachable through stable string, boolean, or finite-number key paths from global tables are stored as function references, and their changed serializable upvalues are included. Reachable runtime-created Lua closures are stored as Lua bytecode with supported upvalues; shared upvalue cells are reconnected where the Lua runtime exposes the required API (LuaJIT or Lua 5.2+). Such closures must use the global environment and have only supported scalar, table, nil, or anchored-function upvalues. Unanchored functions and threads are unsupported; if their state changes, capture fails. Unchanged source-initialized VCMI `EventSubscription` userdata is reconstructed by rerunning its source; other dynamic or mutated opaque state remains unsupported. Module names are recorded in successful-load order; serializable export tables share the graph with globals, and other unchanged exports are recreated through VCMI's `require` path in that order. Changed unsupported module or closure state fails capture. Arbitrary custom userdata, light userdata, and thread globals are rejected. `DATA` must be a tree with finite scalars, string-keyed objects or dense 1-based arrays, and no metatables or shared nodes. Restore recreates contexts and subscriptions by running source, reloads cached modules, then overlays this state. Ordinary VCMI save behavior is unchanged. ERM uses the default DATA-only snapshot contract. |

The current headless fixture initializes VCMI's server script service before
battle setup, as `CGameHandler::start` does before beginning turn processing.
The source audit injects a Lua script with persistent `DATA`, mutable scalar and
nested table globals, dense arrays, an empty table, two globals sharing one
table, a self-referential table, and a metatable. It restores modified values,
recreates the context, then restores the parent and confirms its state hash,
aliases, cycle, and metatable. Source-defined closures in a global table are
anchored by their raw key paths and their mutable scalar, table, and nil
upvalues are restored. Reachable runtime-created closures stored in a table or
global are serialized as Lua bytecode with supported upvalues; shared cells
are reconnected on LuaJIT and Lua 5.2 or later. Closures with unsupported
captures or a non-global environment fail capture. A source-defined global
closure with a mutable table upvalue and a shared upvalue set to `nil` is
captured and restored into a new context, where the next calls return the
expected continuation values. A separate audit dynamically loads
`netpacks.BattleStackMoved`, snapshots the
module cache, restores into a new context, and verifies the same cache list is
present. `DATA` retains VCMI's JSON tree format;
snapshot capture rejects cycles or shared nodes in `DATA` instead of recursing
indefinitely or changing identity. Dynamic custom userdata other than the
unchanged source-initialized EventSubscription case cannot be captured. The
official 1.7.5 Lua context opens the base, table, string, math, and bit
libraries. The actual base-library globals depend on the Lua implementation;
the LuaJIT runtime used for the current macOS build exposes `coroutine`.
Snapshot capture rejects thread values rather than recording coroutine stacks.
Scripts or custom hosts that retain such thread values cannot currently use
snapshot branch search. Scripts with unsupported state need to keep
branch-relevant values in `DATA` or representable tables to participate in
deterministic branch search. This boundary is a Gym-only extension; it does not
change VCMI's regular save format or battle rules.
The latest native Lua audit fixture includes 256 scalar probes, a metatable,
aliases, a cycle, source-defined table-held closures, mutable closure
upvalues, and a live VCMI EventSubscription with an ApplyDamage callback. Its
state serialized to 21,085 bytes. The latest threaded audit run measured
22.73 μs Lua-state capture, 218.71 μs dirty capture, 29.14 μs full snapshot
capture, 4.38 μs empty full capture, and 39.90 μs restore with context rebuild.
Pool snapshots
cache the serialized script tree and its content fingerprint while script
state is unchanged; each `BattleSnapshot` still owns a value copy, and restore
re-hashes the payload to reject mutation. These are measured fixture costs,
not a guarantee for arbitrary mod script workloads or larger `DATA` trees.
The table-identity fixture additionally covers key/value aliases and a table
used as its own key. Cross-context restore preserves those links, the
re-captured graph has byte-identical compact JSON, and the next script mutation
returns the same values. An invalid table-key reference is rejected before live
battle mutation. After adding a source-defined function used as a table key,
the fixture payload was 22,227 bytes. Its four-worker run measured 24.62 μs Lua
capture, 242.67 μs dirty capture, 30.23 μs full snapshot capture, 4.42 μs empty
full capture, and 44.07 μs restore with context rebuild. The current fixture
also puts `EVENT_BUS` in a table value and uses it as an identity key; restore
rebinds both references to the new context's event bus. An invalid proxy name
is rejected before live battle mutation. The latest four-worker run measured
the 22,448-byte payload at 24.26 μs Lua capture, 234.52 μs dirty capture,
28.74 μs full snapshot capture, 3.96 μs empty full capture, and 39.83 μs restore
with context rebuild.
The preceding table-identity-only fixture measured 21,948 bytes, with two-run ranges of
24.41–27.24 μs Lua capture, 241.83–285.09 μs dirty capture, 29.70–33.07 μs full
capture, 4.44–4.96 μs empty capture, and 41.98–67.95 μs restore. Those ranges
show fixture and run variation; the extra function-key record also increases
the serialized state size.
Event subscriptions own Lua registry references, so `CGameHandler` explicitly
destroys its event bus before its script pool closes the Lua contexts. The
fixture confirms that a restored source-defined subscription receives the
native event and returns its script state to the expected value.

The current headless fixture leaves VCMI's battle timer disabled, but the Gym
snapshot preserves timer state for custom runtimes as well. It copies the full
in-memory timer handler state rather than relying on VCMI's save serializer,
which omits `lastUpdate` because that counter only throttles timer update
packs. Other concurrent queries and adventure-map result confirmation remain
outside the current search boundary.

The snapshot inventory is not a certification that the policy observation is
Markov-complete. Observation fields and the distinction between a stochastic
policy input and the RNG-bearing deterministic native state are tracked in the
[observation/state audit](observation-state-audit.md).

## Restore boundary

Snapshots represent policy decision points after VCMI has completed automatic
actions and turn-flow processing. Restore must reproduce:

- identical legal actions and active side/unit;
- identical next transition, including RNG-dependent damage;
- identical unit, obstacle, siege, hero mana, player resources, and battle result;
- correct VCMI links between battle, stacks, armies, heroes, callbacks, and
  bonus-system nodes.

The current local snapshot stores `BattleInfo` fields plus layout, each stack's
typed `CUnitState` runtime fields, randomizer state, hero mana, participating
hero artifact charges, both player resource sets, next query ID, and the
serialized `BattleResult` when terminal.
Restore creates a replacement `BattleInfo`, rebuilds its
bonus/army/stack links, and applies the captured runtime state. It also clears
result processor caches and removes a terminal dialog query when undoing a
terminal child to its nonterminal parent. Capture and restore reject live query
stacks containing anything outside the target battle context, since unrelated
query callbacks and stack ordering are not serialized. Before changing the live
battle or query state, restore fully decodes and validates the battle payload, Gym RNG,
handler RNG, and terminal result payload; trailing bytes are rejected too. The
handler RNG is decoded once into a temporary `GameRandomizer` before restore,
so malformed or truncated RNG data cannot fail after the battle has already
been replaced. If a caller has modified the server-script payload, restore also
validates its graph and loads every saved runtime Lua closure chunk in a
temporary script context before changing the battle. The spike confirms valid
runtime closure bytecode passes preflight, while a chunk changed to valid hex
that is not valid Lua bytecode is rejected with the live battle hash unchanged.

During snapshot replacement only, the old `BattleInfo` root is marked as
doomed when it has no propagation parent. Detaching its surviving army children
still removes their old parent links and invalidates each army subtree. VCMI's
usual propagated-bonus removal from the old root and notifications to its
remaining children are skipped because that root is immediately destroyed;
the replacement then reconstructs the native graph and invalidates the armies
as it attaches. Ordinary battle teardown keeps VCMI's original detach path.
The native snapshot replay audit, four-worker concurrent snapshot replay, C++
API clone/forward restore, and Gymnasium contract all pass with this fast path.

The spike has replayed a ranged attack with random damage/ammunition use, retreat,
and surrender from restored parent states. The repeated terminal results match,
and surrender's resource deduction is reversed. These are focused native
scenarios, not exhaustive battle-action coverage.

A separate source-pinned replay audit sampled 800 legal actions across four
different seeds, grass/sand terrain, hero/no-hero scenarios, and a sparse
native army-slot setup. For each decision it saved the parent, applied the
action, recorded the child hash, legal actions, and transition result, restored
the parent, and replayed the same action. Every parent hash/action list and
replayed child hash/action list/result matched; 23 episode resets occurred.
The action mix covered the same seven action categories recorded by the
mixed-action thread audit. This strengthens replay evidence across sampled
RNG-consuming and automatic-turn paths, while remaining a finite fixture audit
rather than proof over every rule combination.

The same snapshot has also been restored into a separately initialized
`CGameState` and `CGameHandler` for the same deterministic fixture. The restored
state hash and serialized legal-action list matched; matching defend and ranged
branches produced identical state fingerprints and both undid to the shared parent.
`BattleGymEnvironment::clone()` now constructs that sibling runtime through its
scenario factory and restores the portable snapshot. Cross-runtime clone
behavior is verified in the public C++ environment.
Environment snapshots also carry a fingerprint of their complete scenario
configuration and initial seed. Restore checks it before changing the target
runtime, so matching setups can clone across independent runtimes while same-ID
battles with different armies, heroes, spells, artifacts, terrain, battlefield,
combat layout, siege setup, or seeded fixture initialization are rejected.
Native runtimes also add a content fingerprint containing the pinned official
1.7.5 commit, the full engine settings, active mod names and VCMI mod checksums,
plus each loaded script's name, path, source and implementation type. In VCMI
1.7.5, a mod checksum covers the VCMI version, `mod.json`, and `CONFIG*.json`
files; script source is hashed separately because it is outside that checksum.
Restore rejects a differing fingerprint before changing the target runtime.
The compatibility fingerprint is also part of `state_hash`, keeping transposition
keys scoped to the scenario. The spike verifies that rejection leaves the target
state hash unchanged.
The Python adapter wraps the native snapshot with its optional episode-limit
counter. When a limit is enabled, the counter is part of the exposed observation
and state hash; restore and undo keep it aligned with the battle decision state.
Terminal detection also checks VCMI's battle result query: a retreat can end a
battle without killing either side's stacks, so alive-unit inspection alone
does not provide the full Gym `terminated` signal. The state hash combines the
battle snapshot with the terminal winner and serialized native battle result,
so equivalent retreat branches hash the same despite having surviving units.

Terminal states can be snapshotted, cloned, and restored as well as undone to
their parent. The Gym does not confirm the result into the adventure map, so
post-battle casualty, artifact, and experience application remains outside
this snapshot boundary.

Before preserving the two omitted spell-obstacle flags, four late-round
14-stack fixture runs measured typed snapshot capture at 11.0–12.8 μs (median
11.5 μs) and restore at 52.0–54.0 μs (median 52.8 μs). The earlier JSON
implementation measured 17.0–17.9 μs capture and 54.5–56.5 μs restore. After
the obstacle-state audit, a pre-dynamic-observation 100,000-decision run measured 10.9 μs
capture and 51.5 μs restore with zero spell-created obstacles in the sampled
state. That run also measured 45,634 native decisions/s. A separate run
measured 19.9 μs capture with the same obstacle count, so capture timings vary.
The latest full spike, including dynamic-state observation, handler RNG
preflight, hero artifact inventory/charge snapshots, and the current script
snapshot preflight, measured 11.27 μs capture and 55.53 μs restore after
100,000 decisions, with zero spell-created obstacles in the sampled state. It
also checks restore/replay after removing a charged artifact through VCMI's
artifact APIs. This is one measurement; repeated same-state runs are still
needed to characterize snapshot variance.
After adding the random `RANDOM_SPELLCASTER` target replay fixture, four
100,000-decision runs with zero spell-created obstacles measured 11.36–12.04 μs
capture (median 11.68) and 55.45–58.67 μs restore (median 55.66).
Snapshot restore now uses VCMI's same army/stack topology rebuild while
binding stack environments without resetting runtime fields or recalculating
initial health that the snapshot immediately replaces. Two subsequent clean
Release runs measured 11.12–11.24 μs capture and 29.93–30.34 μs restore on the
same 14-stack fixture. The ordinary `localInit()` path remains in use for
native battle setup. Larger/deeper battles also need measurement before
choosing copy-on-write or reversible pack journaling.
