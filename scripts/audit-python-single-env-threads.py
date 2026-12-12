from concurrent.futures import ThreadPoolExecutor
from threading import Barrier

import numpy as np

from vcmi_battle_gym import BattleGymEnv


def assert_observation_equal(left, right, path="observation"):
    if isinstance(left, np.ndarray):
        np.testing.assert_array_equal(left, right, err_msg=path)
    elif isinstance(left, dict):
        assert left.keys() == right.keys(), path
        for key in left:
            assert_observation_equal(left[key], right[key], f"{path}.{key}")
    elif isinstance(left, (tuple, list)):
        assert len(left) == len(right), f"{path} length"
        for index, (left_item, right_item) in enumerate(zip(left, right)):
            assert_observation_equal(left_item, right_item, f"{path}[{index}]")
    else:
        assert left == right, path


environments = [
    BattleGymEnv(seed=175, action_encoding="index", include_legal_actions_in_info=False)
    for _ in range(2)
]
references = [
    BattleGymEnv(seed=175, action_encoding="index", include_legal_actions_in_info=False)
    for _ in range(2)
]

try:
    with ThreadPoolExecutor(max_workers=2) as workers:
        for _ in range(8):
            for environment in environments:
                environment.reset(seed=175)
            for reference in references:
                reference.reset(seed=175)
            expected = [reference.step(0) for reference in references]
            barrier = Barrier(2)

            def take_step(environment):
                barrier.wait()
                return environment.step(0)

            futures = [workers.submit(take_step, environment) for environment in environments]
            actual = [future.result() for future in futures]
            for lane in range(2):
                assert_observation_equal(actual[lane][0], expected[lane][0])
                assert actual[lane][1:4] == expected[lane][1:4]
                assert actual[lane][4]["state_hash"] == expected[lane][4]["state_hash"]
finally:
    for environment in environments + references:
        environment.close()

print("python_single_env_threads=independent_env_reset_and_step_parallel_replay_identical batches=8")
