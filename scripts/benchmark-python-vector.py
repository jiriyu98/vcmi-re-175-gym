#!/usr/bin/env python3
"""Measure end-to-end decisions/s for the Gymnasium vector adapter."""

from __future__ import annotations

import argparse
import statistics
import time

from vcmi_battle_gym import BattleGymVectorEnv


def action_index(
    observation: dict[str, object],
    actions: list[dict[str, object]],
    action_types: object = None,
) -> int:
    # EActionType IDs in the pinned VCMI 1.7.5 Enumerations.h.
    desired_type = 1 if int(observation["state"][6]) > 0 else 7  # end tactics / defend
    if action_types is not None:
        for index, action_type in enumerate(action_types):
            if int(action_type) == desired_type:
                return index
    else:
        for index, action in enumerate(actions):
            if int(action["action_type"]) == desired_type:
                return index
    raise RuntimeError(f"fixture is missing benchmark EActionType {desired_type}")


def lane_observation(observations: dict[str, object], lane: int) -> dict[str, object]:
    def lane_value(value):
        if isinstance(value, dict):
            return {key: lane_value(item) for key, item in value.items()}
        return value[lane]

    return {key: lane_value(value) for key, value in observations.items()}


def measure(
    lanes: int,
    workers: int,
    steps: int,
    seed: int,
    include_lossless_bonus_data: bool,
    include_persistent_script_state: bool,
    include_native_state_payloads: bool,
    include_deterministic_rng_state: bool,
    policy: str,
    path: str,
    forward_only: bool,
    include_bonus_details: bool,
    include_legal_actions_in_info: bool,
) -> float:
    env = BattleGymVectorEnv(
        num_envs=lanes,
        seed=seed,
        workers=workers,
        include_lossless_bonus_data=include_lossless_bonus_data,
        include_persistent_script_state=include_persistent_script_state,
        include_bonus_details=include_bonus_details,
        include_native_state_payloads=include_native_state_payloads,
        include_deterministic_rng_state=include_deterministic_rng_state,
        include_legal_actions_in_info=include_legal_actions_in_info,
    )
    observations, _ = env.reset(seed=[seed + lane for lane in range(lanes)])
    native_seeds = [seed + lanes + lane for lane in range(lanes)]
    start = time.perf_counter()
    for _ in range(steps):
        if path == "transitions":
            actions = [0] * lanes
            transitions = env._native.step_forward_transitions(actions, workers)
            for lane, transition in enumerate(transitions):
                if transition["terminated"]:
                    env._native.reset_lane(
                        lane,
                        native_seeds[lane],
                        None,
                        include_lossless_bonus_data or include_native_state_payloads,
                        include_persistent_script_state or include_native_state_payloads,
                        include_bonus_details,
                    )
                    native_seeds[lane] += lanes
        elif path == "native":
            # This isolates pybind's native step/result conversion from the
            # Gymnasium adapter's candidate validation and observation formatting.
            actions = [0] * lanes
            step = env._native.step_forward if forward_only else env._native.step
            lossless_bonus_data = include_lossless_bonus_data or include_native_state_payloads
            persistent_script_state = include_persistent_script_state or include_native_state_payloads
            raw, transitions, _, _ = step(
                actions, workers, lossless_bonus_data, persistent_script_state,
                include_bonus_details, include_deterministic_rng_state=include_deterministic_rng_state
            )
            for lane, transition in enumerate(transitions):
                if transition["terminated"]:
                    raw[lane] = env._native.reset_lane(
                        lane,
                        native_seeds[lane],
                        None,
                        lossless_bonus_data,
                        persistent_script_state,
                        include_bonus_details,
                        include_deterministic_rng_state=include_deterministic_rng_state,
                    )
                    native_seeds[lane] += lanes
        elif policy == "defend":
            actions = []
            for lane in range(lanes):
                action_types = (
                    None
                    if env.include_legal_actions_in_info
                    else env._last_legal_action_types[lane]
                )
                actions.append(action_index(
                    lane_observation(observations, lane),
                    env._last_legal_actions[lane],
                    action_types,
                ))
            step = env.step_forward if forward_only else env.step
            observations, _, _, _, _ = step(actions)
        else:
            actions = [0] * lanes
            step = env.step_forward if forward_only else env.step
            observations, _, _, _, _ = step(actions)
    elapsed = time.perf_counter() - start
    env.close()
    return lanes * steps / elapsed


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lanes", type=int, default=4)
    parser.add_argument("--workers", type=int, default=0)
    parser.add_argument("--steps", type=int, default=1600, help="decisions per lane and run")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--seed", type=int, default=0x175)
    parser.add_argument(
        "--policy",
        choices=("defend", "first"),
        default="defend",
        help="select DEFEND by scanning candidates, or submit candidate index zero",
    )
    parser.add_argument(
        "--path",
        choices=("gym", "native", "transitions"),
        default="gym",
        help="measure Gymnasium, native full-result, or transition-only native search steps",
    )
    parser.add_argument(
        "--forward-only",
        action="store_true",
        help="skip implicit per-step undo frames; callers should retain snapshots for rollback",
    )
    parser.add_argument(
        "--include-lossless-bonus-data",
        action="store_true",
        help="include serialized effective bonuses and source graphs in observations",
    )
    parser.add_argument(
        "--include-persistent-script-state",
        action="store_true",
        help="include the snapshot-supported VCMI server-script state payload",
    )
    parser.add_argument(
        "--include-native-state-payloads",
        action="store_true",
        help="include bonus/source graphs, snapshot-supported script state, and RNG streams",
    )
    parser.add_argument("--include-deterministic-rng-state", action="store_true",
                        help="include serialized engine and Gym RNG streams in observations")
    bonus_detail_options = parser.add_mutually_exclusive_group()
    bonus_detail_options.add_argument(
        "--include-bonus-details", dest="include_bonus_details", action="store_true",
        help="include effective-bonus records and active spell-effect details in observations",
    )
    bonus_detail_options.add_argument(
        "--omit-bonus-details", dest="include_bonus_details", action="store_false",
        help="skip derived bonus details (the default)",
    )
    parser.set_defaults(include_bonus_details=False)
    parser.add_argument(
        "--omit-legal-action-dicts",
        action="store_true",
        help="return candidate counts/types and masks instead of per-lane action dictionaries",
    )
    args = parser.parse_args()
    if min(args.lanes, args.steps, args.repeats) <= 0 or args.workers < 0:
        parser.error("lanes, steps, and repeats must be positive; workers cannot be negative")
    if args.path in {"native", "transitions"} and args.policy != "first":
        parser.error("the native paths require --policy first")
    if args.omit_legal_action_dicts and args.path != "gym":
        parser.error("--omit-legal-action-dicts applies only to --path gym")
    rates = [measure(
        args.lanes,
        args.workers,
        args.steps,
        args.seed + run * args.lanes,
        args.include_lossless_bonus_data,
        args.include_persistent_script_state,
        args.include_native_state_payloads,
        args.include_deterministic_rng_state,
        args.policy,
        args.path,
        args.forward_only,
        args.include_bonus_details,
        not args.omit_legal_action_dicts,
    )
        for run in range(args.repeats)]
    print(
        f"lanes={args.lanes} workers={args.workers} steps_per_lane={args.steps} "
        f"lossless_bonus_data={args.include_lossless_bonus_data or args.include_native_state_payloads} "
        f"persistent_script_state={args.include_persistent_script_state or args.include_native_state_payloads} "
        f"native_state_payloads={args.include_native_state_payloads} "
        f"deterministic_rng_state={args.include_deterministic_rng_state or args.include_native_state_payloads} "
        f"bonus_details={args.include_bonus_details} "
        f"legal_action_dicts={not args.omit_legal_action_dicts} "
        f"policy={args.policy} "
        f"path={args.path} "
        f"forward_only={args.forward_only or args.path == 'transitions'} "
        f"repeats={args.repeats} decisions_per_second_median={statistics.median(rates):.1f} "
        f"range={min(rates):.1f}-{max(rates):.1f}"
    )


if __name__ == "__main__":
    main()
