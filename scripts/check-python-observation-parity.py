#!/usr/bin/env python3
"""Compare pybind's direct Gym observation conversion with the Python reference."""

from __future__ import annotations

import numpy as np

from vcmi_battle_gym import BattleGymEnv, BattleGymVectorEnv
from vcmi_battle_gym.env import _format_observation


def assert_same(expected, actual, path: str = "observation") -> None:
    if isinstance(expected, np.ndarray) or isinstance(actual, np.ndarray):
        if not isinstance(expected, np.ndarray) or not isinstance(actual, np.ndarray):
            raise AssertionError(f"{path}: one value is not an ndarray")
        if expected.dtype != actual.dtype or expected.shape != actual.shape:
            raise AssertionError(
                f"{path}: array metadata differs: {expected.dtype}/{expected.shape} "
                f"!= {actual.dtype}/{actual.shape}"
            )
        if not np.array_equal(expected, actual):
            raise AssertionError(f"{path}: array values differ")
        return
    if isinstance(expected, dict) or isinstance(actual, dict):
        if not isinstance(expected, dict) or not isinstance(actual, dict):
            raise AssertionError(f"{path}: one value is not a dict")
        if expected.keys() != actual.keys():
            raise AssertionError(f"{path}: keys differ: {expected.keys()} != {actual.keys()}")
        for key in expected:
            assert_same(expected[key], actual[key], f"{path}.{key}")
        return
    if isinstance(expected, (tuple, list)) or isinstance(actual, (tuple, list)):
        if type(expected) is not type(actual) or len(expected) != len(actual):
            raise AssertionError(f"{path}: sequence types or lengths differ")
        for index, (left, right) in enumerate(zip(expected, actual)):
            assert_same(left, right, f"{path}[{index}]")
        return
    if expected != actual:
        raise AssertionError(f"{path}: {expected!r} != {actual!r}")


def check_mode(
    *,
    include_lossless_bonus_data: bool,
    include_persistent_script_state: bool,
    include_bonus_details: bool,
    include_shared_bonus_source_graph: bool,
    include_deterministic_rng_state: bool,
) -> None:
    check_single_mode(
        include_lossless_bonus_data=include_lossless_bonus_data,
        include_persistent_script_state=include_persistent_script_state,
        include_bonus_details=include_bonus_details,
        include_shared_bonus_source_graph=include_shared_bonus_source_graph,
        include_deterministic_rng_state=include_deterministic_rng_state,
    )
    env = BattleGymVectorEnv(
        num_envs=1,
        seed=0x175,
        workers=1,
        include_lossless_bonus_data=include_lossless_bonus_data,
        include_persistent_script_state=include_persistent_script_state,
        include_bonus_details=include_bonus_details,
        include_shared_bonus_source_graph=include_shared_bonus_source_graph,
        include_deterministic_rng_state=include_deterministic_rng_state,
    )
    try:
        env.reset(seed=0x175)
        root = env._native.snapshot(0)
        arguments = (
            [0],
            env.workers,
            env.include_lossless_bonus_data,
            env.include_persistent_script_state,
            env.include_bonus_details,
            env.include_shared_bonus_source_graph,
        )
        raw, reference_transitions, reference_legal, reference_hashes = env._native.step(
            *arguments, include_deterministic_rng_state=include_deterministic_rng_state
        )
        reference = _format_observation(
            raw[0],
            reference_legal[0],
            env.include_lossless_bonus_data,
            env.include_persistent_script_state,
            None,
            env.include_shared_bonus_source_graph,
            include_deterministic_rng_state,
        )

        env._native.restore(0, root)
        direct, transitions, legal, hashes = env._native.step(
            *arguments,
            format_gym_observation=True,
            include_deterministic_rng_state=include_deterministic_rng_state,
        )
        assert_same(reference, direct[0])
        assert env.single_observation_space.contains(direct[0])
        assert_same(reference_transitions, transitions)
        assert_same(reference_legal, legal)
        assert_same(reference_hashes, hashes)

        env._native.restore(0, root)
        raw, reference_transitions, reference_legal, reference_hashes = env._native.step_forward(
            *arguments, include_deterministic_rng_state=include_deterministic_rng_state
        )
        reference = _format_observation(
            raw[0],
            reference_legal[0],
            env.include_lossless_bonus_data,
            env.include_persistent_script_state,
            None,
            env.include_shared_bonus_source_graph,
            include_deterministic_rng_state,
        )
        env._native.restore(0, root)
        direct, transitions, legal, hashes = env._native.step_forward(
            *arguments,
            format_gym_observation=True,
            include_deterministic_rng_state=include_deterministic_rng_state,
        )
        assert_same(reference, direct[0])
        assert env.single_observation_space.contains(direct[0])
        assert_same(reference_transitions, transitions)
        assert_same(reference_legal, legal)
        assert_same(reference_hashes, hashes)
    finally:
        env.close()


def check_single_mode(
    *,
    include_lossless_bonus_data: bool,
    include_persistent_script_state: bool,
    include_bonus_details: bool,
    include_shared_bonus_source_graph: bool,
    include_deterministic_rng_state: bool,
) -> None:
    env = BattleGymEnv(
        seed=0x175,
        include_lossless_bonus_data=include_lossless_bonus_data,
        include_persistent_script_state=include_persistent_script_state,
        include_bonus_details=include_bonus_details,
        include_shared_bonus_source_graph=include_shared_bonus_source_graph,
        include_deterministic_rng_state=include_deterministic_rng_state,
    )
    try:
        env.reset(seed=0x175)
        native = env._native
        root = native.snapshot()
        options = (
            include_lossless_bonus_data,
            include_persistent_script_state,
            include_bonus_details,
            include_shared_bonus_source_graph,
            include_deterministic_rng_state,
        )
        step_options = (
            include_lossless_bonus_data,
            include_persistent_script_state,
            include_bonus_details,
            include_shared_bonus_source_graph,
            True,
            include_deterministic_rng_state,
        )
        for forward_only in (False, True):
            for action_form in ("index", "native"):
                parent_legal = native.legal_actions()
                if action_form == "native":
                    reference_transition = (
                        native.step_forward_action(parent_legal[0])
                        if forward_only else native.step_action(parent_legal[0])
                    )
                else:
                    reference_transition = (
                        native.step_forward(0) if forward_only else native.step(0)
                    )
                reference_legal = native.legal_actions()
                reference_raw = native.observation(*options)
                reference = _format_observation(
                    reference_raw,
                    reference_legal,
                    include_lossless_bonus_data,
                    include_persistent_script_state,
                    None,
                    include_shared_bonus_source_graph,
                    include_deterministic_rng_state,
                )
                reference_hash = native.state_hash()
                native.restore(root)

                if action_form == "native":
                    direct = native.step_gym_action(parent_legal[0], forward_only, *step_options)
                else:
                    direct = native.step_gym(0, forward_only, *step_options)
                assert_same(reference, direct["gym_observation"])
                assert_same(reference_transition, {
                    key: value for key, value in direct.items()
                    if key not in {"gym_observation", "legal_actions", "state_hash"}
                })
                assert_same(reference_legal, direct["legal_actions"])
                assert reference_hash == direct["state_hash"]
                assert env.observation_space.contains(direct["gym_observation"])
                native.restore(root)
    finally:
        env.close()


def check_time_limit_observation() -> None:
    env = BattleGymVectorEnv(
        num_envs=1,
        seed=0x176,
        workers=1,
        include_bonus_details=False,
        max_episode_steps=1,
    )
    try:
        env.reset(seed=0x176)
        observations, _, terminated, truncated, info = env.step([0])
        assert terminated[0] or truncated[0]
        assert env.observation_space.contains(observations)
        assert observations["elapsed_steps"][0] == np.asarray(0, dtype=np.int64)
        final_observation = info["final_observation"][0]
        assert env.single_observation_space.contains(final_observation)
        assert final_observation["elapsed_steps"] == np.asarray(1, dtype=np.int64)
    finally:
        env.close()


def main() -> None:
    modes = (
        (False, False, False, False, False),
        (False, False, True, False, True),
        (True, True, True, False, True),
        (True, False, True, True, False),
    )
    for lossless, persistent, details, shared_graph, rng_state in modes:
        check_mode(
            include_lossless_bonus_data=lossless,
            include_persistent_script_state=persistent,
            include_bonus_details=details,
            include_shared_bonus_source_graph=shared_graph,
            include_deterministic_rng_state=rng_state,
        )
    check_time_limit_observation()
    print("direct Gym observation parity: single/vector, 4 modes including deterministic RNG payload, regular/forward steps, time-limit final observation passed")


if __name__ == "__main__":
    main()
