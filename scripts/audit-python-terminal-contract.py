#!/usr/bin/env python3
"""Audit Python Gym terminal rewards, limits, autoreset, and retained leaves."""

from __future__ import annotations

import numpy as np

from vcmi_battle_gym import (
    BattleGymEnv,
    BattleGymVectorEnv,
    ScenarioConfig,
    StackConfig,
    list_catalog,
)


RETREAT = 2  # EActionType::RETREAT in the pinned VCMI 1.7.5 source.
ESCAPE_RESULT = 1  # EBattleResult::ESCAPE in the pinned VCMI 1.7.5 source.
SURRENDER_ACTION = 3  # EActionType::SURRENDER in the pinned VCMI 1.7.5 source.
SURRENDER_RESULT = 2  # EBattleResult::SURRENDER in the pinned VCMI 1.7.5 source.
NORMAL_RESULT = 0  # EBattleResult::NORMAL in the pinned VCMI 1.7.5 source.


def retreat_index(actions: list[dict]) -> int:
    for index, action in enumerate(actions):
        if action["action_type"] == RETREAT:
            return index
    raise AssertionError("default native fixture did not offer its legal retreat action")


single = BattleGymEnv(seed=175, max_episode_steps=1, reward_perspective="actor")
try:
    observation, reset_info = single.reset(seed=175)
    action = retreat_index(reset_info["legal_actions"])
    parent = single.snapshot()
    parent_hash = single.state_hash()

    terminal_observation, reward, terminated, truncated, info = single.step(action)
    assert terminated and not truncated
    assert reward == -1.0  # The retreating attacker loses from the acting-side view.
    assert info["accepted"] and info["winner"] == 1
    assert info["result_type"] == ESCAPE_RESULT
    assert len(info["casualties"]) == 2
    assert info["legal_actions"] == [] and info["action_mask"].size == 0
    assert int(terminal_observation["state"][5]) == info["winner"]
    assert int(terminal_observation["elapsed_steps"]) == 1
    assert single.observation_space.contains(terminal_observation)
    terminal_hash = info["state_hash"]

    assert single.undo()
    assert single.state_hash() == parent_hash
    restored_parent, _ = single.restore(parent)
    assert single.state_hash() == parent_hash
    assert single.observation_space.contains(restored_parent)
    replay = single.step(action)
    assert replay[2] and not replay[3]
    assert replay[4]["state_hash"] == terminal_hash

    single.restore(parent)
    single.reward_perspective = "defender"
    single.reward_scale = 2.0
    defender_view = single.step(action)
    assert defender_view[1] == 2.0
    assert defender_view[2] and not defender_view[3]
    assert defender_view[4]["state_hash"] == terminal_hash
finally:
    single.close()


creature_ids = {entry["key"]: entry["id"] for entry in list_catalog("creatures")}
victory_config = ScenarioConfig.default_fixture()
attacker = StackConfig()
attacker.creature_id = creature_ids["core:azureDragon"]
attacker.count = 1
defender = StackConfig()
defender.creature_id = creature_ids["core:peasant"]
defender.count = 1
victory_config.attacker.army = [attacker]
victory_config.defender.army = [defender]
victory_config.attacker.hero.included = False
victory_config.defender.hero.included = False
victory = BattleGymEnv(config=victory_config, seed=175, max_episode_steps=1)
try:
    _, reset_info = victory.reset(seed=175)
    action = next(
        index for index, candidate in enumerate(reset_info["legal_actions"])
        if candidate["action_type"] == 8  # EActionType::WALK_AND_ATTACK.
    )
    parent = victory.snapshot()
    terminal_observation, reward, terminated, truncated, info = victory.step(action)
    assert terminated and not truncated and reward == 1.0
    assert info["winner"] == 0 and info["result_type"] == NORMAL_RESULT
    assert info["casualties"][1]
    assert int(terminal_observation["state"][5]) == 0
    terminal_hash = info["state_hash"]
    assert victory.undo()
    replay = victory.step(action)
    assert replay[2] and not replay[3]
    assert replay[4]["state_hash"] == terminal_hash
    restored, _ = victory.restore(parent)
    assert int(restored["state"][5]) == -2
finally:
    victory.close()


surrender_config = ScenarioConfig.default_fixture()
surrender_config.attacker.resources = [-1, -1, -1, -1, -1, -1, 1_000_000]
surrender = BattleGymEnv(config=surrender_config, seed=175, reward_perspective="actor")
try:
    observation, reset_info = surrender.reset(seed=175)
    action = next(
        index for index, candidate in enumerate(reset_info["legal_actions"])
        if candidate["action_type"] == SURRENDER_ACTION
    )
    starting_gold = int(observation["player_resources"][0, 6])
    terminal_observation, reward, terminated, truncated, info = surrender.step(action)
    assert terminated and not truncated and reward == -1.0
    assert info["winner"] == 1 and info["result_type"] == SURRENDER_RESULT
    assert 0 <= int(terminal_observation["player_resources"][0, 6]) < starting_gold
    assert int(terminal_observation["state"][5]) == 1
finally:
    surrender.close()


vector = BattleGymVectorEnv(
    num_envs=2,
    seed=175,
    workers=2,
    max_episode_steps=1,
    reward_perspective="attacker",
    reward_scale=2.0,
)
try:
    reset_observations, reset_infos = vector.reset(seed=[175, 176])
    actions = np.asarray(
        [retreat_index(lane_actions) for lane_actions in reset_infos["legal_actions"]],
        dtype=np.int64,
    )
    old_seeds = np.asarray(reset_infos["seed"], dtype=np.uint64)
    observations, rewards, terminated, truncated, infos = vector.step(actions)
    assert np.array_equal(terminated, np.ones(2, dtype=np.bool_))
    assert np.array_equal(truncated, np.zeros(2, dtype=np.bool_))
    assert np.array_equal(rewards, np.full(2, -2.0, dtype=np.float64))
    assert vector.observation_space.contains(observations)
    assert np.all(observations["state"][:, 5] == -2)  # returned rows are autoreset states
    assert np.all(infos["_final_observation"])
    assert np.all(infos["_final_info"])
    for lane in range(2):
        final_observation = infos["final_observation"][lane]
        final_info = infos["final_info"][lane]
        assert vector.single_observation_space.contains(final_observation)
        assert int(final_observation["state"][5]) == 1
        assert int(final_observation["elapsed_steps"]) == 1
        assert final_info["winner"] == 1
        assert final_info["result_type"] == ESCAPE_RESULT
        assert final_info["seed"] == old_seeds[lane]
        assert final_info["legal_actions"] == []
        assert final_info["action_mask"] == ()
        assert infos["seed"][lane] != old_seeds[lane]
finally:
    vector.close()


forward = BattleGymVectorEnv(num_envs=2, seed=175, workers=2, max_episode_steps=1)
try:
    _, reset_infos = forward.reset(seed=[175, 176])
    actions = np.asarray(
        [retreat_index(lane_actions) for lane_actions in reset_infos["legal_actions"]],
        dtype=np.int64,
    )
    parents = [forward.snapshot(lane) for lane in range(2)]
    parent_hashes = [forward.state_hash(lane) for lane in range(2)]
    observations, _, terminated, truncated, infos = forward.step_forward(actions)
    assert np.array_equal(terminated, np.ones(2, dtype=np.bool_))
    assert np.array_equal(truncated, np.zeros(2, dtype=np.bool_))
    assert np.all(observations["state"][:, 5] == 1)
    assert np.all(observations["elapsed_steps"] == 1)
    assert "final_observation" not in infos
    assert np.array_equal(infos["result_type"], np.full(2, ESCAPE_RESULT))
    assert np.all(forward._episode_steps == [1, 1])
    child_hashes = [forward.state_hash(lane) for lane in range(2)]
    for lane, parent in enumerate(parents):
        forward.restore(lane, parent)
    assert [forward.state_hash(lane) for lane in range(2)] == parent_hashes
    replay = forward.step_forward(actions)
    assert np.array_equal(replay[2], np.ones(2, dtype=np.bool_))
    assert [forward.state_hash(lane) for lane in range(2)] == child_hashes
finally:
    forward.close()


print("python_terminal_contract=native_normal_escape_surrender_actor_and_fixed_side_rewards_time_limit_precedence_vector_autoreset_and_forward_leaf_verified")
