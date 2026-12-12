#!/usr/bin/env python3
"""Show why deterministic search keys must include the native snapshot state."""

from __future__ import annotations

import numpy as np

from vcmi_battle_gym import BattleGymEnv, BattleGymVectorEnv, ScenarioConfig


def same_value(left, right):
    if isinstance(left, dict):
        return left.keys() == right.keys() and all(
            same_value(left[key], right[key]) for key in left
        )
    if isinstance(left, (tuple, list)):
        return len(left) == len(right) and all(
            same_value(a, b) for a, b in zip(left, right)
        )
    if isinstance(left, np.ndarray):
        return np.array_equal(left, right)
    return left == right


def main() -> None:
    config = ScenarioConfig.default_fixture()
    config.obstacle_overrides = []
    config.battlefield_id = 0
    config.attacker.resources = [1000] * 7
    config.defender.resources = [1000] * 7
    config.attacker.hero.tactics_skill = 0

    left = BattleGymEnv(config=config, seed=1201)
    right = BattleGymEnv(config=config, seed=1202)
    left_observation, left_info = left.reset()
    right_observation, right_info = right.reset()

    if not same_value(left_observation, right_observation):
        raise AssertionError("controlled initial policy observations differ")
    if left_info["legal_actions"] != right_info["legal_actions"]:
        raise AssertionError("controlled initial legal-action lists differ")
    if left.state_hash() == right.state_hash():
        raise AssertionError("deterministic state hash omitted seed-specific native state")

    full_left = BattleGymEnv(config=config, seed=1201, include_deterministic_rng_state=True)
    full_same = BattleGymEnv(config=config, seed=1201, include_deterministic_rng_state=True)
    full_right = BattleGymEnv(config=config, seed=1202, include_deterministic_rng_state=True)
    full_left_observation, _ = full_left.reset()
    full_same_observation, _ = full_same.reset()
    full_right_observation, _ = full_right.reset()
    left_rng_state = full_left_observation["deterministic_rng_state"]
    if not full_left.observation_space.contains(full_left_observation):
        raise AssertionError("deterministic RNG payload is outside its declared observation space")
    if not np.array_equal(left_rng_state, full_same_observation["deterministic_rng_state"]):
        raise AssertionError("identical seeded environments produced different RNG state payloads")
    if np.array_equal(left_rng_state, full_right_observation["deterministic_rng_state"]):
        raise AssertionError("different seeded environments produced identical RNG state payloads")
    single_snapshot = full_left.snapshot()
    first_action = full_left.legal_actions()[0]
    child_observation, _, _, _, child_info = full_left.step(first_action)
    child_rng_state = child_observation["deterministic_rng_state"].copy()
    if not child_info["accepted"]:
        raise AssertionError("the first native candidate was not accepted during RNG payload audit")
    restored_observation, _ = full_left.restore(single_snapshot)
    if not np.array_equal(restored_observation["deterministic_rng_state"], left_rng_state):
        raise AssertionError("single snapshot restore did not restore its RNG state payload")
    replayed_observation, _, _, _, _ = full_left.step(first_action)
    if not np.array_equal(replayed_observation["deterministic_rng_state"], child_rng_state):
        raise AssertionError("single snapshot replay did not reproduce its child RNG payload")
    for environment in (full_left, full_same, full_right):
        environment.close()

    bundled = BattleGymEnv(config=config, seed=1201, include_native_state_payloads=True)
    bundled_observation, _ = bundled.reset()
    if not bundled.observation_space.contains(bundled_observation):
        raise AssertionError("combined native-state payloads are outside the declared space")
    if "deterministic_rng_state" not in bundled_observation:
        raise AssertionError("include_native_state_payloads omitted deterministic RNG state")
    bundled.close()

    vector = BattleGymVectorEnv(
        2, seed=1201, workers=2, include_deterministic_rng_state=True
    )
    vector_observation, _ = vector.reset(seed=[1201, 1202])
    vector_rng_states = vector_observation["deterministic_rng_state"]
    if not vector.observation_space.contains(vector_observation):
        raise AssertionError("vector RNG payload is outside its declared observation space")
    if np.array_equal(vector_rng_states[0], vector_rng_states[1]):
        raise AssertionError("vector lanes with different seeds have identical RNG payloads")
    vector_snapshot = vector.snapshot(0)
    vector.step(np.asarray([0, 0], dtype=np.int64))
    restored_vector_observation, _ = vector.restore(0, vector_snapshot)
    if not np.array_equal(
        restored_vector_observation["deterministic_rng_state"], vector_rng_states[0]
    ):
        raise AssertionError("vector snapshot restore did not restore its RNG state payload")
    vector.close()

    for decision in range(100):
        left_actions = left.legal_actions()
        right_actions = right.legal_actions()
        if left_actions != right_actions:
            raise AssertionError("equal policy observations produced different candidates")

        shooter = next((item for item in left_actions if item["action_type"] == 9), None)
        if shooter is not None:
            action = shooter
        else:
            active_stack = int(left_observation["state"][4])
            action = next(
                item
                for item in left_actions
                if item["action_type"] == 7 and item["stack_number"] == active_stack
            )

        parent_snapshots = (left.snapshot(), right.snapshot())
        parent_hashes = (left.state_hash(), right.state_hash())
        left_result = left.step(action)
        right_result = right.step(action)
        left_observation, _, _, _, _ = left_result
        right_observation, _, _, _, _ = right_result
        if same_value(left_observation, right_observation):
            continue

        child_hashes = (left.state_hash(), right.state_hash())
        left.restore(parent_snapshots[0])
        right.restore(parent_snapshots[1])
        left_replay = left.step(action)
        right_replay = right.step(action)
        if left.state_hash() != child_hashes[0] or right.state_hash() != child_hashes[1]:
            raise AssertionError("restoring a seeded parent did not reproduce its child hash")
        if not same_value(left_replay[0], left_observation):
            raise AssertionError("left seeded branch did not reproduce its child observation")
        if not same_value(right_replay[0], right_observation):
            raise AssertionError("right seeded branch did not reproduce its child observation")
        print(
            "stochastic_state_contract=equal_parent_observation_action_distinct_children_replayable",
            "deterministic_rng_payload=seeded_single_vector_and_snapshot_restore_verified",
            f"decision={decision}",
            f"action_type={action['action_type']}",
            f"parent_hashes={parent_hashes}",
            f"child_hashes={child_hashes}",
        )
        return

    raise AssertionError("no stochastic child divergence observed in 100 shared policy steps")


if __name__ == "__main__":
    main()
