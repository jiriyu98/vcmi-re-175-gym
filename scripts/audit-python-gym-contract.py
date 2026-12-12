import gymnasium as gym
import numpy as np
from gymnasium.utils.env_checker import check_env
from gymnasium.vector.utils import batch_space, iterate

from vcmi_battle_gym import BattleGymEnv, BattleGymVectorEnv, list_artifact_slots, list_catalog
from vcmi_battle_gym.env import _VCMIString, _observation_space


def assert_nested_same(left, right, path="root"):
    if isinstance(left, np.ndarray):
        np.testing.assert_array_equal(left, right, err_msg=path)
    elif isinstance(left, dict):
        assert left.keys() == right.keys(), path
        for key in left:
            assert_nested_same(left[key], right[key], f"{path}.{key}")
    elif isinstance(left, (tuple, list)):
        assert len(left) == len(right), path
        for index, (left_value, right_value) in enumerate(zip(left, right)):
            assert_nested_same(left_value, right_value, f"{path}[{index}]")
    else:
        assert left == right, path


def with_long_mod_text(observation):
    result = dict(observation)
    units = list(observation["units"])
    unit = dict(units[0])
    unit["active_spell_effects"] = (
        {
            "stats": np.zeros(16, dtype=np.int64),
            "subtype": long_mod_text,
            "stacking": long_mod_text,
        },
    )
    effective_bonuses = dict(unit["effective_bonuses"])
    effective_bonuses["details"] = ((long_mod_text,),)
    unit["effective_bonuses"] = effective_bonuses
    units[0] = unit
    result["units"] = tuple(units)
    return result


catalog_kinds = (
    "creatures", "heroes", "spells", "secondary_skills", "artifacts",
    "town_factions", "terrains", "battlefields", "obstacles",
)
catalogs = {kind: list_catalog(kind) for kind in catalog_kinds}
for kind, entries in catalogs.items():
    assert entries, f"loaded VCMI {kind} catalog is empty"
    ids = [entry["id"] for entry in entries]
    assert len(ids) == len(set(ids)), f"loaded VCMI {kind} catalog has duplicate IDs"
    assert all(
        isinstance(entry["key"], str)
        and isinstance(entry["scope"], str)
        and isinstance(entry["name"], str)
        for entry in entries
    )
assert all({"level", "combat", "adventure", "special", "creature_ability"} <= set(entry)
           for entry in catalogs["spells"])
assert all({"hero_slots", "hero_equipment_equipable", "hero_backpack_equipable", "charged", "combined", "scroll", "war_machine_creature_id"}
           <= set(entry) for entry in catalogs["artifacts"])
assert all(entry["hero_equipment_equipable"] == bool(entry["hero_slots"])
           for entry in catalogs["artifacts"])
assert all(entry["hero_backpack_equipable"] == (entry["war_machine_creature_id"] < 0)
           for entry in catalogs["artifacts"])
hero_slot_ids = {slot["id"] for slot in list_artifact_slots()}
assert all(set(entry["hero_slots"]) <= hero_slot_ids for entry in catalogs["artifacts"])
assert all({"water", "rock"} <= set(entry) for entry in catalogs["terrains"])
assert all({"special"} <= set(entry) for entry in catalogs["battlefields"])
assert all({"absolute", "allowed_terrains", "allowed_special_battlefields"} <= set(entry)
           for entry in catalogs["obstacles"])
assert all("has_town" in entry for entry in catalogs["town_factions"])
assert any(entry["key"] == "core:pikeman" for entry in catalogs["creatures"])
try:
    list_catalog("not-a-vcmi-catalog")
except ValueError:
    pass
else:
    raise AssertionError("list_catalog accepted an unknown catalog kind")

long_mod_text = "VCMI mod 文本 Ω" * 10_000
string_space = _VCMIString(seed=175)
assert string_space.contains(long_mod_text)
assert string_space.contains("非 ASCII 战斗文本")
assert not string_space.contains(175)
assert isinstance(string_space.sample(), str)
observation_space = _observation_space()
unit_space = observation_space["units"].feature_space
spell_text_space = unit_space["active_spell_effects"].feature_space["subtype"]
assert spell_text_space.contains(long_mod_text)
assert unit_space["active_spell_effects"].feature_space["stacking"].contains(long_mod_text)
bonus_text_space = observation_space["battle_effective_bonuses"]["details"].feature_space.feature_space
assert bonus_text_space.contains(long_mod_text)


registered_environment = gym.make("VCMI-Battle-v1")
assert isinstance(registered_environment.unwrapped, BattleGymEnv)
assert registered_environment.unwrapped.include_bonus_details is False
check_env(registered_environment.unwrapped)
observation, info = registered_environment.reset(seed=175)
assert registered_environment.observation_space.contains(observation)
assert registered_environment.observation_space.contains(with_long_mod_text(observation))
assert info["legal_actions"]
native_environment = registered_environment.unwrapped
assert all(unit["effective_bonuses"]["stats"].size == 0 for unit in observation["units"])
full_environment = BattleGymEnv(seed=175, include_bonus_details=True)
full_observation, _ = full_environment.reset(seed=175)
assert any(unit["effective_bonuses"]["stats"].size > 0 for unit in full_observation["units"])
full_environment.close()
root_actions = native_environment.legal_actions()
root_snapshot = native_environment.snapshot(preserve_legal_actions=True)
try:
    native_environment.snapshot(preserve_legal_actions=1)
except TypeError:
    pass
else:
    raise AssertionError("snapshot accepted a non-bool preserve_legal_actions value")
root_hash = native_environment.state_hash()
transition = native_environment.step(0)
assert len(transition) == 5
assert native_environment.observation_space.contains(transition[0])
child_hash = transition[4]["state_hash"]
assert native_environment.undo()
assert native_environment.state_hash() == root_hash
forward_transition = native_environment.step_forward(0)
assert len(forward_transition) == 5
assert native_environment.observation_space.contains(forward_transition[0])
assert forward_transition[4]["state_hash"] == child_hash
native_environment.restore(root_snapshot)
assert native_environment.state_hash() == root_hash
assert native_environment.legal_actions() == root_actions
action = native_environment.legal_actions()[0]
native_action_transition = native_environment.step(action)
assert len(native_action_transition) == 5
assert native_action_transition[4]["state_hash"] == child_hash
native_environment.restore(root_snapshot)
assert native_environment.state_hash() == root_hash
registered_environment.close()
assert native_environment._native is None
registered_environment.close()
for operation in (
    lambda: native_environment.reset(),
    lambda: native_environment.step(0),
    lambda: native_environment.snapshot(),
    lambda: native_environment.undo(),
    lambda: native_environment.legal_actions(),
    lambda: native_environment.clone(),
    lambda: native_environment.state_hash(),
):
    try:
        operation()
    except RuntimeError as error:
        assert "closed" in str(error)
    else:
        raise AssertionError("single Gym operation succeeded after close()")

vector_environment = gym.make_vec(
    "VCMI-Battle-v1",
    num_envs=2,
    vectorization_mode="custom",
    vector_kwargs={"seed": 175, "workers": 2},
)
observations, infos = vector_environment.reset(seed=175)
assert isinstance(observations, dict)
vector_spell_text_space = (
    vector_environment.observation_space["units"].spaces[0]
    .feature_space["active_spell_effects"].feature_space["subtype"]
)
assert vector_spell_text_space.contains(long_mod_text)
assert vector_environment.observation_space == batch_space(
    vector_environment.unwrapped.single_observation_space, n=2
)
assert vector_environment.observation_space.contains(observations)
lane_observations = tuple(iterate(vector_environment.observation_space, observations))
assert len(lane_observations) == 2
long_vector_observation = dict(observations)
long_vector_units = list(observations["units"])
long_vector_units[0] = with_long_mod_text(lane_observations[0])["units"]
long_vector_observation["units"] = tuple(long_vector_units)
assert vector_environment.observation_space.contains(long_vector_observation)
assert all(vector_environment.unwrapped.single_observation_space.contains(value)
           for value in lane_observations)
assert vector_environment.action_space.contains(vector_environment.sample_actions())
assert len(infos["legal_actions"]) == 2
native_vector_environment = vector_environment.unwrapped
assert native_vector_environment.include_bonus_details is False
assert all(unit["effective_bonuses"]["stats"].size == 0
           for lane in lane_observations for unit in lane["units"])
vector_root_actions = native_vector_environment.legal_actions(0)
vector_root_snapshot = native_vector_environment.snapshot(0, preserve_legal_actions=True)
try:
    native_vector_environment.snapshot(0, preserve_legal_actions=1)
except TypeError:
    pass
else:
    raise AssertionError("vector snapshot accepted a non-bool preserve_legal_actions value")
transition = vector_environment.step(vector_environment.sample_actions())
assert len(transition) == 5
native_vector_environment.restore(0, vector_root_snapshot)
assert native_vector_environment.legal_actions(0) == vector_root_actions
vector_environment.close()

registered_compact_vector = gym.make_vec(
    "VCMI-Battle-v1",
    num_envs=2,
    vectorization_mode="custom",
    vector_kwargs={
        "seed": 175,
        "workers": 2,
        "include_legal_actions_in_info": False,
    },
)
_, registered_compact_info = registered_compact_vector.reset(seed=[175, 176])
assert "legal_actions" not in registered_compact_info
assert registered_compact_info["legal_action_count"].shape == (2,)
registered_compact_vector.close()

compact_vector = BattleGymVectorEnv(
    2,
    seed=175,
    workers=2,
    include_legal_actions_in_info=False,
)
compact_observation, compact_info = compact_vector.reset(seed=[175, 176])
default_vector = BattleGymVectorEnv(2, seed=175, workers=2)
default_observation, _ = default_vector.reset(seed=[175, 176])
assert_nested_same(default_observation, compact_observation)
assert "legal_actions" not in compact_info
assert compact_info["legal_action_count"].shape == (2,)
assert len(compact_info["legal_action_types"]) == 2
for lane in range(2):
    candidates = compact_vector.legal_actions(lane)
    assert len(candidates) == int(compact_info["legal_action_count"][lane])
    assert list(compact_info["legal_action_types"][lane]) == [
        action["action_type"] for action in candidates
    ]
indices = compact_vector.sample_actions(
    [np.ones(int(count), dtype=np.int8) for count in compact_info["legal_action_count"]]
)
assert compact_vector.action_space.contains(indices)
root_hash = compact_vector.state_hash(0)
snapshot = compact_vector.snapshot(0, preserve_legal_actions=True)
compact_transition = compact_vector.step(indices)
default_transition = default_vector.step(indices)
assert_nested_same(default_transition[0], compact_transition[0])
assert np.array_equal(default_transition[1], compact_transition[1])
assert np.array_equal(default_transition[2], compact_transition[2])
assert np.array_equal(default_transition[3], compact_transition[3])
assert "legal_actions" not in compact_transition[4]
assert all(
    len(compact_transition[4]["legal_action_types"][lane])
    == compact_transition[4]["legal_action_count"][lane]
    for lane in range(2)
)
assert compact_vector.undo(0)
assert compact_vector.state_hash(0) == root_hash
compact_vector.restore(0, snapshot)
clone = compact_vector.clone_lane(0)
assert clone.action_encoding == "index"
assert not clone.include_legal_actions_in_info
assert clone.state_hash() == root_hash
clone.close()
compact_vector.close()
default_vector.close()

compact_autoreset = BattleGymVectorEnv(
    1,
    seed=175,
    max_episode_steps=1,
    include_legal_actions_in_info=False,
)
compact_autoreset.reset(seed=175)
_, _, terminal, cutoff, autoreset_info = compact_autoreset.step(np.asarray([0], dtype=np.int64))
assert not terminal[0] and cutoff[0]
assert "legal_actions" not in autoreset_info
final_info = autoreset_info["final_info"][0]
assert "legal_actions" not in final_info
assert final_info["legal_action_count"] == len(final_info["legal_action_types"])
compact_autoreset.close()

compact_async_vector = BattleGymVectorEnv(
    2,
    seed=175,
    workers=2,
    include_legal_actions_in_info=False,
)
compact_async_vector.reset(seed=[175, 176])
async_root_hashes = [compact_async_vector.state_hash(lane) for lane in range(2)]
async_root_snapshots = [compact_async_vector.snapshot(lane) for lane in range(2)]
compact_async_vector.step_async(np.asarray([0, 0], dtype=np.int64))
async_transition = compact_async_vector.step_wait()
assert "legal_actions" not in async_transition[4]
assert compact_async_vector.undo(0) and compact_async_vector.undo(1)
assert [compact_async_vector.state_hash(lane) for lane in range(2)] == async_root_hashes
forward_transition = compact_async_vector.step_forward(np.asarray([0, 0], dtype=np.int64))
assert "legal_actions" not in forward_transition[4]
for lane, snapshot in enumerate(async_root_snapshots):
    compact_async_vector.restore(lane, snapshot)
    assert compact_async_vector.state_hash(lane) == async_root_hashes[lane]
compact_async_vector.close()

limited_environment = BattleGymEnv(seed=175, max_episode_steps=1)
observation, _ = limited_environment.reset(seed=175)
assert "elapsed_steps" in observation
assert limited_environment.observation_space.contains(observation)
snapshot = limited_environment.snapshot()
_, _, terminated, truncated, _ = limited_environment.step(0)
assert not terminated and truncated
restored_observation, _ = limited_environment.restore(snapshot)
assert restored_observation["elapsed_steps"] == 0
limited_environment.close()

fast_environment = BattleGymEnv(
    seed=175,
    action_encoding="index",
    include_legal_actions_in_info=False,
)
check_env(fast_environment)
fast_observation, fast_info = fast_environment.reset(seed=175)
full_environment = BattleGymEnv(seed=175, action_encoding="index")
full_observation, full_info = full_environment.reset(seed=175)
assert_nested_same(full_observation, fast_observation)
assert "legal_actions" not in fast_info
assert fast_info["legal_action_count"] == len(fast_observation["action_mask"])
assert len(fast_info["legal_action_types"]) == fast_info["legal_action_count"]
assert fast_environment.observation_space.contains(fast_observation)
assert fast_environment.action_space.contains(np.int64(0))
sampled_index = fast_environment.action_space.sample(mask=fast_info["action_mask"])
fast_snapshot = fast_environment.snapshot(preserve_legal_actions=True)
root_hash = fast_environment.state_hash()
fast_transition = fast_environment.step(sampled_index)
full_transition = full_environment.step(sampled_index)
assert_nested_same(full_transition[0], fast_transition[0])
assert full_transition[1:4] == fast_transition[1:4]
assert full_transition[4]["state_hash"] == fast_transition[4]["state_hash"]
assert "legal_actions" not in fast_transition[4]
assert fast_transition[4]["legal_action_count"] == len(fast_transition[0]["action_mask"])
assert fast_environment.undo()
assert full_environment.undo()
assert fast_environment.state_hash() == root_hash
fast_environment.restore(fast_snapshot)
current_actions = fast_environment.legal_actions()
assert len(current_actions) == fast_info["legal_action_count"]
assert list(fast_info["legal_action_types"]) == [action["action_type"] for action in current_actions]
dictionary_transition = fast_environment.step(current_actions[0])
assert "legal_actions" not in dictionary_transition[4]
full_environment.close()
fast_environment.close()

try:
    BattleGymEnv(seed=175, include_legal_actions_in_info=False)
except ValueError:
    pass
else:
    raise AssertionError("fast legal-action mode accepted native dictionary action encoding")

for invalid_limit in (0, 1.5, True):
    constructors = (
        ("BattleGymEnv", lambda: BattleGymEnv(seed=175, max_episode_steps=invalid_limit)),
        ("BattleGymVectorEnv", lambda: BattleGymVectorEnv(1, seed=175, max_episode_steps=invalid_limit)),
    )
    for name, constructor in constructors:
        try:
            constructor()
        except ValueError:
            pass
        else:
            raise AssertionError(f"{name} accepted invalid episode limit {invalid_limit!r}")

print("gymnasium_contract=registered_single_vector_catalogs_spaces_steps_and_compact_single_vector_legal_actions_passed")
