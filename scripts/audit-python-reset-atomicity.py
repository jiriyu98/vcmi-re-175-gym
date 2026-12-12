from copy import deepcopy

from vcmi_battle_gym import BattleGymEnv, BattleGymVectorEnv, ScenarioConfig


def invalid_mana_config():
    config = ScenarioConfig.default_fixture()
    config.attacker.hero.mana = 2**31 - 1
    return config


def invalid_primary_skill_config():
    config = ScenarioConfig.default_fixture()
    config.attacker.hero.primary_skills = [-2, -1, -1, -1]
    return config


def check_single_environment():
    env = BattleGymEnv(seed=175)
    control = BattleGymEnv(seed=175)
    env.reset(seed=175)
    control.reset(seed=175)

    parent_hash = env.state_hash()
    parent_seed = env._seed_value
    parent_rng = deepcopy(env.np_random.bit_generator.state)
    parent_steps = env._episode_steps
    for name, config in (
        ("hero mana", invalid_mana_config()),
        ("primary skill sentinel", invalid_primary_skill_config()),
    ):
        try:
            env.reset(options={"config": config})
        except ValueError:
            pass
        else:
            raise AssertionError(f"single environment accepted invalid {name}")

        assert env.state_hash() == parent_hash
        assert env._seed_value == parent_seed
        assert env._episode_steps == parent_steps
        assert env.np_random.bit_generator.state == parent_rng
        assert not env._use_initial_seed

    env.reset()
    control.reset()
    assert env.state_hash() == control.state_hash(), "failed reset consumed the next Gym seed"


def check_vector_environment():
    env = BattleGymVectorEnv(2, seed=175)
    control = BattleGymVectorEnv(2, seed=175)
    parent_hashes = [env.state_hash(lane) for lane in range(env.num_envs)]
    parent_rng = deepcopy(env._rng.bit_generator.state)
    parent_steps = list(env._episode_steps)
    invalid = invalid_primary_skill_config()

    try:
        env.reset(options={"config": [ScenarioConfig.default_fixture(), invalid]})
    except ValueError:
        pass
    else:
        raise AssertionError("vector environment accepted invalid late-lane primary skill sentinel")
    assert [env.state_hash(lane) for lane in range(env.num_envs)] == parent_hashes
    assert env._rng.bit_generator.state == parent_rng
    assert env._episode_steps == parent_steps

    try:
        env.reset_lane(0, config=invalid)
    except ValueError:
        pass
    else:
        raise AssertionError("vector lane reset accepted invalid primary skill sentinel")
    assert [env.state_hash(lane) for lane in range(env.num_envs)] == parent_hashes
    assert env._rng.bit_generator.state == parent_rng
    assert env._episode_steps == parent_steps

    env.reset()
    control.reset()
    assert [env.state_hash(lane) for lane in range(env.num_envs)] == [
        control.state_hash(lane) for lane in range(control.num_envs)
    ], "failed vector reset consumed the next lane seeds"


check_single_environment()
check_vector_environment()
print("python_reset_failure_atomicity=invalid_mana_and_primary_skill_single_vector_batch_and_lane_rng_and_state_preserved")
