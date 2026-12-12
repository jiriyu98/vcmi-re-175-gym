#!/usr/bin/env python3
"""Profile candidate enumeration and snapshot-rooted search on VCMI battle states."""

from __future__ import annotations

import argparse
import statistics
import time

from vcmi_battle_gym import BattleGymEnv, ScenarioConfig, list_catalog


HERO_SPELL = 4  # EActionType::HERO_SPELL in the pinned VCMI 1.7.5 enum.
END_TACTIC_PHASE = 1


def measure_ns(operation, samples: int) -> float:
    for _ in range(10):
        operation()
    timings = []
    for _ in range(samples):
        start = time.perf_counter_ns()
        operation()
        timings.append(time.perf_counter_ns() - start)
    return statistics.median(timings) / 1000.0


def measure_cold_legal_actions(native, snapshot, expected_count: int, samples: int) -> float:
    """Measure legal-action generation after restore invalidates the action cache."""
    timings = []
    for sample in range(samples + 10):
        native.restore(snapshot)
        start = time.perf_counter_ns()
        action_types = native.legal_action_types()
        elapsed = time.perf_counter_ns() - start
        if len(action_types) != expected_count:
            raise RuntimeError("cold legal-action generation changed the root candidate count")
        if sample >= 10:
            timings.append(elapsed)
    return statistics.median(timings) / 1000.0


def make_env(seed: int, spellbook: bool) -> BattleGymEnv:
    config = ScenarioConfig.default_fixture()
    if spellbook:
        config.attacker.hero.spellbook = True
        config.attacker.hero.full_mana = True
        # Use only the loaded catalog entries tagged as ordinary combat spells.
        # The catalog and tags are supplied by the pinned VCMI 1.7.5 engine.
        config.attacker.hero.spells = [
            int(spell["id"])
            for spell in list_catalog("spells")
            if spell["scope"] == "core"
            and spell["combat"]
            and not spell["special"]
            and not spell["creature_ability"]
        ]
    env = BattleGymEnv(
        config=config,
        seed=seed,
        action_encoding="index",
        include_legal_actions_in_info=False,
        include_bonus_details=False,
    )
    observation, info = env.reset(seed=seed)
    if spellbook:
        action_types = info["legal_action_types"]
        tactic_action = next(
            index for index, action_type in enumerate(action_types)
            if int(action_type) == END_TACTIC_PHASE
        )
        observation, _, terminated, truncated, info = env.step(tactic_action)
        if terminated or truncated:
            raise RuntimeError("spell benchmark fixture ended during tactics")
        if HERO_SPELL not in info["legal_action_types"]:
            raise RuntimeError("spell benchmark fixture did not reach a hero spell decision")
    return env


def profile(name: str, seed: int, samples: int) -> None:
    spellbook = name == "spellbook"
    env = make_env(seed, spellbook)
    native = env._native
    action_types = native.legal_action_types()
    hero_spell_count = sum(int(action_type) == HERO_SPELL for action_type in action_types)
    selected = next(
        (index for index, action_type in enumerate(action_types)
         if int(action_type) == HERO_SPELL),
        0,
    )
    expected_hash = native.state_hash()
    snapshot = native.snapshot(True)

    cached_list_us = measure_ns(native.legal_action_types, samples)
    cold_snapshot = native.snapshot(False)
    cold_generation_us = measure_cold_legal_actions(
        native, cold_snapshot, len(action_types), samples
    )
    capture_us = measure_ns(lambda: native.snapshot(True), samples)
    restore_us = measure_ns(lambda: native.restore(snapshot), samples)

    def native_edge_restore() -> None:
        result = native.step_forward(selected)
        if not result["accepted"]:
            raise RuntimeError("native forward edge was rejected")
        native.restore(snapshot)

    def gym_edge_restore() -> None:
        _, _, terminated, truncated, _ = env.step_forward(selected)
        if terminated or truncated:
            raise RuntimeError("search edge unexpectedly ended the episode")
        env.restore(env_snapshot)

    env_snapshot = env.snapshot(preserve_legal_actions=True)
    native_edge_restore_us = measure_ns(native_edge_restore, samples)
    gym_edge_restore_us = measure_ns(gym_edge_restore, samples)
    if native.state_hash() != expected_hash:
        raise RuntimeError("snapshot replay did not restore the root state hash")

    print(
        f"scenario={name} legal_actions={len(action_types)} "
        f"hero_spell_actions={hero_spell_count} "
        f"cold_action_generation_us={cold_generation_us:.2f} "
        f"cached_action_list_us={cached_list_us:.2f} "
        f"snapshot_capture_us={capture_us:.2f} "
        f"native_restore_us={restore_us:.2f} "
        f"native_forward_restore_us={native_edge_restore_us:.2f} "
        f"gym_forward_restore_us={gym_edge_restore_us:.2f} "
        f"root_hash={expected_hash} samples={samples}"
    )
    env.close()


def profile_each_spell(seed: int, samples: int) -> None:
    """Rank per-spell cold generation costs with all other setup held fixed."""
    env = make_env(seed, False)
    spells = [
        spell
        for spell in list_catalog("spells")
        if spell["scope"] == "core"
        and spell["combat"]
        and not spell["special"]
        and not spell["creature_ability"]
    ]
    measurements = []
    for spell in spells:
        config = ScenarioConfig.default_fixture()
        config.attacker.hero.spellbook = True
        config.attacker.hero.full_mana = True
        config.attacker.hero.spells = [int(spell["id"])]
        _, info = env.reset(seed=seed, options={"config": config})
        tactic_action = next(
            index for index, action_type in enumerate(info["legal_action_types"])
            if int(action_type) == END_TACTIC_PHASE
        )
        _, _, terminated, truncated, info = env.step(tactic_action)
        if terminated or truncated:
            raise RuntimeError(f"spell fixture ended before {spell['key']} could be measured")

        native = env._native
        expected_count = int(info["legal_action_count"])
        snapshot = native.snapshot(False)
        timings = []
        for _ in range(samples + 3):
            native.restore(snapshot)
            start = time.perf_counter_ns()
            action_types = native.legal_action_types()
            elapsed = time.perf_counter_ns() - start
            if len(action_types) != expected_count:
                raise RuntimeError(f"{spell['key']} changed its legal-action count")
            timings.append(elapsed)
        median_us = statistics.median(timings[3:]) / 1000.0
        measurements.append((median_us, spell, expected_count))

    print(f"per_spell_generation samples={samples} ranked_by=cold_generation_us")
    for elapsed_us, spell, action_count in sorted(
        measurements, key=lambda item: item[0], reverse=True
    )[:15]:
        print(
            f"  {elapsed_us:.2f} us spell={int(spell['id']):2d} {spell['key']} "
            f"legal_actions={action_count}"
        )
    env.close()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=int, default=373)
    parser.add_argument("--samples", type=int, default=200)
    parser.add_argument("--per-spell", action="store_true",
                        help="also rank one-spell cold-generation costs over the core combat catalog")
    parser.add_argument("--per-spell-samples", type=int, default=10)
    args = parser.parse_args()
    if args.samples <= 0 or args.per_spell_samples <= 0:
        parser.error("sample counts must be positive")
    profile("default", args.seed, args.samples)
    profile("spellbook", args.seed, args.samples)
    if args.per_spell:
        profile_each_spell(args.seed, args.per_spell_samples)


if __name__ == "__main__":
    main()
