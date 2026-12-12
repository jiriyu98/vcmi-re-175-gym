from concurrent.futures import TimeoutError as FutureTimeoutError
from threading import Event, Timer

import gymnasium as gym
import numpy as np

from vcmi_battle_gym import BattleGymVectorEnv  # Registers VCMI-Battle-v1.


environment = BattleGymVectorEnv(2, seed=175, workers=2)
control = BattleGymVectorEnv(2, seed=175, workers=2)
actions = np.zeros(2, dtype=np.int64)
parent_hashes = [environment.state_hash(lane) for lane in range(environment.num_envs)]
assert environment.call("state_hash") == tuple(parent_hashes)
assert environment.get_attr("seed") == tuple(environment._episode_seeds)
assert environment.get_attr("elapsed_steps") == (0, 0)
environment.set_attr("reward_scale", [1.0, 2.0])
environment.set_attr("reward_perspective", ["attacker", "defender"])
assert environment.get_attr("reward_scale") == (1.0, 2.0)
assert environment.get_attr("reward_perspective") == ("attacker", "defender")
environment.call_async("snapshot", preserve_legal_actions=True)
async_snapshots = environment.call_wait()
assert len(async_snapshots) == environment.num_envs
reward_clone = environment.clone_lane(1)
assert reward_clone.reward_scale == 2.0
assert reward_clone.reward_perspective == "defender"
reward_clone.close()
try:
    environment.set_attr("reward_scale", [3.0, np.nan])
except ValueError:
    pass
else:
    raise AssertionError("set_attr accepted a non-finite reward scale")
assert environment.get_attr("reward_scale") == (1.0, 2.0)
environment.call_async("state_hash")
try:
    environment.step_wait()
except RuntimeError:
    pass
else:
    raise AssertionError("step_wait consumed a call_async result")
# The mismatched wait must leave the pending call available to call_wait().
pending_hashes = environment.call_wait()
assert pending_hashes == tuple(parent_hashes)

native_call = environment._call_lanes
call_started = Event()
call_release = Event()
Timer(2.0, call_release.set).start()


def held_call(name, args, kwargs):
    call_started.set()
    if not call_release.wait(timeout=10):
        raise TimeoutError("asynchronous call was not released by the audit")
    return native_call(name, args, kwargs)


environment._call_lanes = held_call
environment.call_async("state_hash")
assert call_started.wait(timeout=5), "call_async did not dispatch the operation"
try:
    environment.call_wait(timeout=0.01)
except FutureTimeoutError:
    pass
else:
    raise AssertionError("call_wait did not honor its timeout")
call_release.set()
assert environment.call_wait() == tuple(parent_hashes)
environment._call_lanes = native_call
environment.set_attr("reward_scale", 1.0)
environment.set_attr("reward_perspective", "actor")
started = Event()
release = Event()
Timer(2.0, release.set).start()
native_step = environment._step


def held_step(actions, *, forward_only, validated=False):
    started.set()
    if not release.wait(timeout=10):
        raise TimeoutError("asynchronous vector step was not released by the audit")
    return native_step(actions, forward_only=forward_only, validated=validated)


environment._step = held_step
environment.step_async(actions)
actions[:] = 1
assert started.wait(timeout=5), "step_async did not dispatch the step to a worker"
try:
    environment.step_wait(timeout=0.01)
except FutureTimeoutError:
    pass
else:
    raise AssertionError("step_wait did not honor its timeout")

for operation in (
    lambda: environment.step_async(np.zeros(2, dtype=np.int64)),
    lambda: environment.call_async("state_hash"),
    lambda: environment.step(np.zeros(2, dtype=np.int64)),
    lambda: environment.reset_lane(0),
    lambda: environment.snapshot(0),
    lambda: environment.state_hash(0),
    lambda: environment.sample_actions(),
    lambda: environment.set_attr("reward_scale", 2.0),
):
    try:
        operation()
    except RuntimeError:
        pass
    else:
        raise AssertionError("vector state operation was allowed while step_async was pending")

release.set()
result = environment.step_wait()
expected = control.step(np.zeros(2, dtype=np.int64))
assert np.array_equal(result[1], expected[1])
assert np.array_equal(result[2], expected[2])
assert np.array_equal(result[3], expected[3])
assert [environment.state_hash(lane) for lane in range(2)] == [
    control.state_hash(lane) for lane in range(2)
]
assert environment._last_legal_actions == control._last_legal_actions
assert environment.state_hash(0) != parent_hashes[0]

try:
    environment.step_wait()
except RuntimeError:
    pass
else:
    raise AssertionError("step_wait accepted a call without a pending step")

try:
    environment.step_async(np.full(2, -1, dtype=np.int64))
except ValueError:
    pass
else:
    raise AssertionError("step_async accepted an illegal action index")
assert [environment.state_hash(lane) for lane in range(2)] == [
    control.state_hash(lane) for lane in range(2)
]


def failed_step(*args, **kwargs):
    raise RuntimeError("injected asynchronous worker failure")


environment._step = failed_step
before_failed_step = [environment.state_hash(lane) for lane in range(2)]
environment.step_async(np.zeros(2, dtype=np.int64))
try:
    environment.step_wait()
except RuntimeError as error:
    assert str(error) == "injected asynchronous worker failure"
else:
    raise AssertionError("step_wait did not propagate the worker failure")
assert [environment.state_hash(lane) for lane in range(2)] == before_failed_step
environment._step = native_step
actual = environment.step(np.zeros(2, dtype=np.int64))
expected = control.step(np.zeros(2, dtype=np.int64))
assert [environment.state_hash(lane) for lane in range(2)] == [
    control.state_hash(lane) for lane in range(2)
]
assert np.array_equal(actual[1], expected[1])

environment.close()
control.close()

limited = BattleGymVectorEnv(2, seed=175, workers=2)
limited.set_attr("max_episode_steps", [1, 2])
assert limited.get_attr("max_episode_steps") == (1, 2)
assert limited.observation_space.contains(limited._batch_observations())
try:
    limited.set_attr("max_episode_steps", [1, None])
except ValueError:
    pass
else:
    raise AssertionError("set_attr accepted mixed enabled and disabled lane time limits")
assert limited.get_attr("max_episode_steps") == (1, 2)
forward_parent_actions = [limited.legal_actions(lane) for lane in range(2)]
forward_parents = [limited.snapshot(lane, preserve_legal_actions=True) for lane in range(2)]
forward_parent_hashes = [limited.state_hash(lane) for lane in range(2)]
forward_observations, _, forward_terminated, forward_truncated, forward_infos = limited.step_forward(
    np.zeros(2, dtype=np.int64)
)
assert np.array_equal(forward_terminated, np.zeros(2, dtype=np.bool_))
assert np.array_equal(forward_truncated, np.asarray([True, False]))
assert limited._episode_steps == [1, 1]
assert np.array_equal(forward_observations["elapsed_steps"], np.asarray([1, 1], dtype=np.int64))
assert np.array_equal(forward_infos["elapsed_steps"], np.asarray([1, 1]))
for lane, parent in enumerate(forward_parents):
    limited.restore(lane, parent)
assert [limited.state_hash(lane) for lane in range(2)] == forward_parent_hashes
assert [limited.legal_actions(lane) for lane in range(2)] == forward_parent_actions
_, _, terminated, truncated, _ = limited.step(np.zeros(2, dtype=np.int64))
assert np.array_equal(terminated, np.zeros(2, dtype=np.bool_))
assert np.array_equal(truncated, np.asarray([True, False]))
assert limited._episode_steps == [0, 1]
lane_one_parent = limited.snapshot(1)
lane_one_hash = limited.state_hash(1)
limited.set_attr("max_episode_steps", [1, 3])
incompatible_limit_hash = limited.state_hash(1)
try:
    limited.restore(1, lane_one_parent)
except ValueError:
    pass
else:
    raise AssertionError("restore accepted a snapshot from a different lane time limit")
assert limited.state_hash(1) == incompatible_limit_hash
limited.set_attr("max_episode_steps", [1, 2])
restored_observation, _ = limited.restore(1, lane_one_parent)
assert limited.state_hash(1) == lane_one_hash
assert restored_observation["elapsed_steps"] == np.asarray(1, dtype=np.int64)
assert limited.single_observation_space.contains(restored_observation)
limit_clone = limited.clone_lane(1)
assert limit_clone.max_episode_steps == 2
assert limit_clone.state_hash() == lane_one_hash
limit_clone.close()
_, _, _, truncated, _ = limited.step(np.zeros(2, dtype=np.int64))
assert np.array_equal(truncated, np.asarray([True, True]))
limited.close()

registered = gym.make_vec(
    "VCMI-Battle-v1",
    num_envs=2,
    vectorization_mode="custom",
    vector_kwargs={"seed": 175, "workers": 2},
)
registered.reset(seed=175)
registered.step_async(np.zeros(2, dtype=np.int64))
registered_result = registered.step_wait()
assert registered_result[1].shape == (2,)
assert registered_result[2].shape == (2,)
assert registered_result[3].shape == (2,)
registered.close()
print("python_vector_async=dispatch_wait_timeouts_lane_accessors_rewards_per_lane_limits_forward_only_restore_clone_and_atomicity_verified")
