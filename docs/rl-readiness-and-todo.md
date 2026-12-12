# Battle RL readiness and deferred work

## Current decision

The battle-only Gym is ready for initial RL experiments with an agent that can
consume its nested, variable-length observations. Its Gymnasium interface and
native search controls are implemented. This is not yet evidence that a
learning algorithm has completed training, and the default observation is not
certified Markov-complete for every mod.

All battle behavior remains pinned to official VCMI 1.7.5 commit
`6901839ae9760dfcd1d5ff2c4aa4ef6968fee752`.

## Available for battle training

- Seeded `reset`, current legal actions, native-action or legal-index inputs,
  action masks, outcome rewards, terminal results, and optional time limits.
- Single and vector Gymnasium adapters, plus native C++ environments that avoid
  Python conversion on search rollouts.
- `snapshot` / `restore`, clone, undo, forward-only rollout, deterministic
  state hashes, and transition-only parallel vector steps for search.
- A stateful observation for stacks, spells, battlefield, obstacles, siege,
  heroes, and resources. Optional payloads expose RNG state, serialized bonus
  data/source graphs, and supported persistent script state.
- The Gymnasium single/vector contract, terminal reward/limit behavior, and
  observation parity have passed their current audits. A 100,000-decision
  native fixture measured about 50,600 decisions/s; a 14-stack search-shaped
  fixture measured about 10,400 nodes/s with forward steps, lean observations,
  and a cached root snapshot. These are fixture measurements, not training
  throughput guarantees. See [the spike results](spike.md).

## Known limits before broader use

- No end-to-end training run with a learned policy has been recorded. Gymnasium
  contract checks do not prove an algorithm can train effectively.
- Observations contain Gymnasium `Sequence` fields for units, spell effects,
  obstacles, and legal actions. Agents need an encoder that handles variable
  lengths; common fixed-tensor policies may need padding or pooling.
- The compact observation is not proven Markov-complete for arbitrary bonus
  graphs, scripts, and mods. The lossless options expose more state but do not
  make unsupported script objects serializable.
- Snapshots reject some Lua values and query stacks outside the battle
  boundary. The latest thread spike reached its script audit but failed while
  snapshotting a `battle.Unit` userdata captured by an event callback. Mod
  battles relying on that state need a focused fix before relying on branch
  search.

## Deferred until training requires them

- Run and document one small self-play or policy-gradient training job with a
  custom variable-length observation encoder; record episode outcomes, reward
  behavior, reset reproducibility, and checkpoint/resume behavior.
- Expand the snapshot/observation boundary only for script, query, bonus, or
  stochastic state shown to affect that training workload.
- Continue exhaustive catalog cross-products, micro-optimization, and larger
  ThreadSanitizer sweeps only when they answer a concrete training or fidelity
  failure.

## Adventure-world integration TODO

The current reset builds a headless battle from a scenario configuration on a
small generated map scaffold. Connecting it to VCMI's adventure world remains
separate work:

1. Start a Gym episode from an actual adventure-map battle while retaining the
   participating heroes, armies, town, player ownership, and map context.
2. On battle completion, return the native result to the world and apply
   casualties, experience, artifact charges, resources, retreat, and surrender
   through VCMI's normal result-confirmation path.
3. Define snapshot/rollback behavior for the surrounding map, adventure queries,
   and any callbacks that cross the battle boundary.
4. Add an integration audit that compares the Gym handoff with an ordinary
   VCMI battle launched and confirmed from the same map state.

Until that work resumes, keep the project focused on battle-only RL and defer
further infrastructure and broad audit expansion unless it blocks training.
