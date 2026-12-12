#!/usr/bin/env python3
"""Measure end-to-end Python Gym steps on the default VCMI battle fixture."""

from __future__ import annotations

import argparse
import time

from vcmi_battle_gym import BattleGymEnv


def benchmark_action_index(
    observation: dict[str, object], info: dict[str, object], policy: str
) -> int:
    actions = info.get("legal_actions")
    if policy == "last":
        return int(info["legal_action_count"]) - 1
    # EActionType IDs in the pinned VCMI 1.7.5 Enumerations.h.
    desired_type = 1 if int(observation["state"][6]) > 0 else 7  # end tactics / defend
    if actions is None:
        return next(
            index
            for index, action_type in enumerate(info["legal_action_types"])
            if int(action_type) == desired_type
        )
    for index, action in enumerate(actions):
        if int(action["action_type"]) == desired_type:
            return index
    raise RuntimeError(f"fixture is missing benchmark EActionType {desired_type}")


def action_key(action: dict[str, object]) -> tuple[object, ...]:
    return tuple(
        int(action[name]) for name in ("side", "stack_number", "action_type", "spell")
    ) + (tuple(tuple(int(value) for value in target) for target in action["targets"]),)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--steps", type=int, default=10_000)
    parser.add_argument("--seed", type=int, default=0x175)
    parser.add_argument("--lossless-bonus-data", action="store_true")
    parser.add_argument("--persistent-script-state", action="store_true")
    parser.add_argument("--deterministic-rng-state", action="store_true",
                        help="include serialized engine and Gym RNG streams in observations")
    bonus_detail_options = parser.add_mutually_exclusive_group()
    bonus_detail_options.add_argument(
        "--include-bonus-details", dest="include_bonus_details", action="store_true",
        help="include descriptive effective-bonus records in observations",
    )
    bonus_detail_options.add_argument(
        "--omit-bonus-details", dest="include_bonus_details", action="store_false",
        help="omit descriptive effective-bonus records from observations (the default)",
    )
    parser.set_defaults(include_bonus_details=False)
    parser.add_argument("--omit-legal-action-dicts", action="store_true",
                        help="use index actions without serializing candidate dictionaries into info")
    parser.add_argument(
        "--action-form", choices=("index", "native", "python_scan"), default="index"
    )
    parser.add_argument("--policy", choices=("defend", "last"), default="defend")
    parser.add_argument("--dispatch-only", action="store_true",
                        help="time native action dispatch plus undo without Python observation conversion")
    args = parser.parse_args()
    if args.steps <= 0:
        parser.error("--steps must be positive")
    if args.action_form == "python_scan" and not args.dispatch_only:
        parser.error("python_scan is only available with --dispatch-only")
    if args.omit_legal_action_dicts and args.action_form != "index":
        parser.error("omitting legal-action dictionaries requires index actions")

    init_start = time.perf_counter()
    env = BattleGymEnv(
        seed=args.seed,
        include_lossless_bonus_data=args.lossless_bonus_data,
        include_persistent_script_state=args.persistent_script_state,
        include_bonus_details=args.include_bonus_details,
        include_deterministic_rng_state=args.deterministic_rng_state,
        action_encoding="index",
        include_legal_actions_in_info=not args.omit_legal_action_dicts,
    )
    observation, info = env.reset(seed=args.seed)
    init_seconds = time.perf_counter() - init_start

    if args.dispatch_only:
        action_index = benchmark_action_index(observation, info, args.policy)
        action = None
        expected_key = None
        if args.action_form in {"native", "python_scan"}:
            candidates = info.get("legal_actions")
            if candidates is None:
                candidates = env.legal_actions()
            action = candidates[action_index]
            expected_key = action_key(action)
        start = time.perf_counter()
        for _ in range(args.steps):
            selected_index = action_index
            if args.action_form == "python_scan":
                assert expected_key is not None
                selected_index = next(
                    index
                    for index, candidate in enumerate(info["legal_actions"])
                    if action_key(candidate) == expected_key
                )
            if args.action_form == "native":
                assert action is not None
                result = env._native.step_action(action)
            else:
                result = env._native.step(selected_index)
            if not result["accepted"] or not env._native.undo():
                raise RuntimeError("native dispatch/undo fixture failed")
        elapsed = time.perf_counter() - start
        print(
            f"seed={args.seed} dispatches={args.steps} init_seconds={init_seconds:.6f} "
            f"seconds={elapsed:.6f} dispatches_per_second={args.steps / elapsed:.1f} "
            f"legal_actions={info['legal_action_count']} action_form={args.action_form} "
            f"policy={args.policy} dispatch_only=True"
        )
        env.close()
        return

    terminal_resets = 0
    start = time.perf_counter()
    for _ in range(args.steps):
        if info["legal_action_count"] == 0:
            observation, info = env.reset(seed=args.seed)
            terminal_resets += 1
        action_index = benchmark_action_index(observation, info, args.policy)
        action = (
            action_index
            if args.action_form == "index"
            else info["legal_actions"][action_index]
        )
        observation, _, terminated, truncated, info = env.step(action)
        if terminated or truncated:
            observation, info = env.reset(seed=args.seed)
            terminal_resets += 1
    elapsed = time.perf_counter() - start

    print(
        f"seed={args.seed} steps={args.steps} init_seconds={init_seconds:.6f} "
        f"seconds={elapsed:.6f} steps_per_second={args.steps / elapsed:.1f} "
        f"terminal_resets={terminal_resets} "
        f"last_legal_actions={info['legal_action_count']} "
        f"lossless_bonus_data={args.lossless_bonus_data} "
        f"bonus_details={args.include_bonus_details} "
        f"persistent_script_state={args.persistent_script_state} "
        f"deterministic_rng_state={args.deterministic_rng_state} "
        f"legal_action_dicts={not args.omit_legal_action_dicts} "
        f"action_form={args.action_form} "
        f"policy={args.policy} "
        f"observation_contains={env.observation_space.contains(observation)}"
    )


if __name__ == "__main__":
    main()
