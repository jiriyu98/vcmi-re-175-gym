from __future__ import annotations

import copy
import math
import string
from dataclasses import dataclass
from typing import Any, Optional

import gymnasium as gym
import numpy as np
from gymnasium import spaces

from ._core import NativeBattleEnv, ScenarioConfig


_INT_LOW = np.iinfo(np.int64).min
_INT_HIGH = np.iinfo(np.int64).max


class _VCMIString(spaces.Space[str]):
    """A string space that accepts native VCMI/mod text without a length cap."""

    def __init__(self, seed: Optional[int] = None) -> None:
        super().__init__(shape=None, dtype=str, seed=seed)

    def sample(self, mask: Any = None) -> str:
        if mask is not None:
            raise ValueError("VCMI string spaces do not support character masks")
        # Sampling uses short printable examples; contains() accepts any Python
        # string, including long or non-ASCII text supplied by loaded mods.
        length = int(self.np_random.integers(0, 33))
        return "".join(self.np_random.choice(tuple(string.printable), size=length))

    def contains(self, value: Any) -> bool:
        return isinstance(value, str)

    def __repr__(self) -> str:
        return "VCMIString()"

    def __eq__(self, other: Any) -> bool:
        return isinstance(other, _VCMIString)


@dataclass(frozen=True)
class _BattleGymEpisodeSnapshot:
    native: Any
    episode_steps: int
    max_episode_steps: Optional[int]


def _episode_state_hash(native_hash: int, episode_steps: int, limit: Optional[int]) -> int:
    if limit is None:
        return native_hash
    mask = (1 << 64) - 1
    value = (native_hash ^ (episode_steps * 0x9E3779B97F4A7C15)
             ^ (limit * 0xD6E8FEB86659FD93)) & mask
    value = (value + 0x9E3779B97F4A7C15) & mask
    value = ((value ^ (value >> 30)) * 0xBF58476D1CE4E5B9) & mask
    value = ((value ^ (value >> 27)) * 0x94D049BB133111EB) & mask
    return (value ^ (value >> 31)) & mask


class _LegalBattleAction(spaces.Dict):
    """Stable BattleAction schema whose sampler draws from current legal actions."""

    def __init__(self) -> None:
        int_space = _int_box(())
        super().__init__(
            {
                "side": spaces.Discrete(2),
                "stack_number": spaces.Box(
                    low=0,
                    high=np.iinfo(np.uint32).max,
                    shape=(),
                    dtype=np.int64,
                ),
                "action_type": spaces.Discrete(15),
                "spell": int_space,
                "targets": _sequence(spaces.Tuple((int_space, int_space))),
            }
        )
        self._legal: list[dict[str, Any]] = []

    def set_legal(self, legal: list[dict[str, Any]]) -> None:
        self._legal = legal

    @staticmethod
    def _canonical(action: dict[str, Any]) -> dict[str, Any]:
        return {
            "side": int(action["side"]),
            "stack_number": np.asarray(action["stack_number"], dtype=np.int64),
            "action_type": int(action["action_type"]),
            "spell": np.asarray(action["spell"], dtype=np.int64),
            "targets": tuple(
                (
                    np.asarray(target[0], dtype=np.int64),
                    np.asarray(target[1], dtype=np.int64),
                )
                for target in action["targets"]
            ),
        }

    def contains(self, x: Any) -> bool:
        if isinstance(x, dict) and isinstance(x.get("targets"), list):
            x = self._canonical(x)
        return super().contains(x)

    def sample(self, mask: Optional[np.ndarray] = None) -> dict[str, Any]:
        if self._legal:
            if mask is None:
                index = int(self.np_random.integers(len(self._legal)))
            else:
                legal_mask = np.asarray(mask, dtype=np.int8)
                if legal_mask.shape != (len(self._legal),):
                    raise ValueError("legal-action mask length does not match the current candidate list")
                choices = np.flatnonzero(legal_mask)
                if not choices.size:
                    raise ValueError("legal-action mask excludes every current candidate")
                index = int(self.np_random.choice(choices))
            return self._canonical(self._legal[index])
        return super().sample()


class _LegalActionIndex(spaces.Box):
    """Scalar index space that samples from the current legal-action range."""

    def __init__(self) -> None:
        super().__init__(low=0, high=np.iinfo(np.int64).max, shape=(), dtype=np.int64)
        self._count = 0
        self._known = False

    def set_legal(self, legal: list[dict[str, Any]]) -> None:
        self.set_count(len(legal))

    def set_count(self, count: int) -> None:
        if count < 0:
            raise ValueError("legal-action count cannot be negative")
        self._count = int(count)
        self._known = True

    def contains(self, value: Any) -> bool:
        if isinstance(value, bool):
            return False
        if isinstance(value, np.ndarray):
            if value.shape != () or value.dtype.kind not in "iu":
                return False
        elif not isinstance(value, (int, np.integer)):
            return False
        value = np.asarray(value, dtype=np.int64)
        if not super().contains(value):
            return False
        index = int(value)
        return 0 <= index < self._count

    def sample(self, mask: Optional[np.ndarray] = None) -> np.int64:
        if not self._known:
            return np.int64(super().sample())
        if self._count == 0:
            raise ValueError("the current battle state has no legal actions")
        if mask is None:
            return np.int64(self.np_random.integers(self._count))
        legal_mask = np.asarray(mask, dtype=np.int8)
        if legal_mask.shape != (self._count,):
            raise ValueError("legal-action mask length does not match the current candidate count")
        choices = np.flatnonzero(legal_mask)
        if not choices.size:
            raise ValueError("legal-action mask excludes every current candidate")
        return np.int64(self.np_random.choice(choices))


def _scaled_reward(
    native_reward: float, winner: int, reward_perspective: str, reward_scale: float
) -> float:
    if reward_perspective == "actor":
        reward = float(native_reward)
    elif reward_perspective == "attacker":
        reward = 1.0 if winner == 0 else -1.0 if winner == 1 else 0.0
    elif reward_perspective == "defender":
        reward = 1.0 if winner == 1 else -1.0 if winner == 0 else 0.0
    else:  # "none"
        reward = 0.0
    return reward * reward_scale


def _int_box(shape: tuple[int, ...]) -> spaces.Box:
    return spaces.Box(low=_INT_LOW, high=_INT_HIGH, shape=shape, dtype=np.int64)


def _sequence(space: spaces.Space, *, stack: bool = False) -> spaces.Sequence:
    return spaces.Sequence(space, stack=stack)


def _effective_bonus_space(
    include_serialized: bool = False, include_source_graph: bool = True
) -> spaces.Dict:
    feature_spaces = {
        "stats": _sequence(_int_box((16,)), stack=True),
        "details": _sequence(
            _sequence(_VCMIString())
        ),
    }
    if include_serialized:
        feature_spaces["serialized"] = _sequence(
            spaces.Box(low=0, high=255, shape=(), dtype=np.uint8), stack=True
        )
        if include_source_graph:
            feature_spaces["source_graph_serialized"] = _sequence(
                spaces.Box(low=0, high=255, shape=(), dtype=np.uint8), stack=True
            )
    return spaces.Dict(feature_spaces)


def _effective_bonus_observation(raw: dict[str, Any]) -> dict[str, Any]:
    result = {
        "stats": raw["stats"],
        "details": tuple(tuple(entry) for entry in raw["details"]),
    }
    if "serialized" in raw:
        result["serialized"] = raw["serialized"]
        if "source_graph_serialized" in raw:
            result["source_graph_serialized"] = raw["source_graph_serialized"]
    return result


def _observation_space(
    include_lossless_bonus_data: bool = False,
    include_persistent_script_state: bool = False,
    include_elapsed_steps: bool = False,
    include_shared_bonus_source_graph: bool = False,
    include_deterministic_rng_state: bool = False,
) -> spaces.Dict:
    bonus_space = lambda: _effective_bonus_space(
        include_lossless_bonus_data, not include_shared_bonus_source_graph
    )
    observation_features = {
        "state": _int_box((17,)),
        "pending_creature_spell_stack": _int_box(()),
        "pending_creature_spell": _int_box(()),
        "battle_location": _int_box((3,)),
        "town_id": _int_box(()),
        "replay_allowed": spaces.Discrete(2),
        "side_player_colors": _int_box((2,)),
        "side_hero_object_ids": _int_box((2,)),
        "side_army_object_ids": _int_box((2,)),
        "layout_unit_positions": _int_box((2, 7)),
        "layout_war_machine_positions": _int_box((2, 4)),
        "layout_commander_positions": _int_box((2,)),
        "layout_flags": spaces.MultiBinary(2),
        "walls": _int_box((8,)),
        "siege_tower_damage_ranges": _int_box((4,)),
        "town_buildings": _sequence(_int_box(())),
        "heroes": _int_box((2, 3)),
        "hero_types": _int_box((2,)),
        "hero_primary_skills": _int_box((2, 4)),
        "hero_secondary_skills": _sequence(_sequence(_int_box((2,)))),
        "hero_morale": _int_box((2,)),
        "hero_luck": _int_box((2,)),
        "side_state": _int_box((2, 4)),
        "player_resources": _int_box((2, 7)),
        "used_spells": _sequence(_sequence(_int_box(()))),
        "hero_spells": _sequence(_sequence(_int_box(()))),
        "hero_artifacts": _sequence(_sequence(_int_box((4,)))),
        "battle_effective_bonuses": bonus_space(),
        "army_effective_bonuses": _sequence(
            bonus_space()
        ),
        "hero_effective_bonuses": _sequence(
            bonus_space()
        ),
        "units": _sequence(
            spaces.Dict(
                {
                    "stats": _int_box((20,)),
                    "controller": _int_box(()),
                    "slot": _int_box(()),
                    "initial_position": _int_box(()),
                    "has_base_stack": spaces.Discrete(2),
                    "stack_level": _int_box(()),
                    "morale": _int_box(()),
                    "luck": _int_box(()),
                    "combat_stats": _int_box((10,)),
                    "runtime_counters": _int_box((11,)),
                    "capabilities": spaces.MultiBinary(10),
                    "runtime_flags": spaces.MultiBinary(10),
                    "clone_id": _int_box(()),
                    "active_spells": _sequence(_int_box(())),
                    "active_spell_effect_stats": _sequence(_int_box((16,))),
                    "active_spell_effects": _sequence(
                        spaces.Dict(
                            {
                                "stats": _int_box((16,)),
                                "subtype": _VCMIString(),
                                "stacking": _VCMIString(),
                            }
                        )
                    ),
                    "effective_bonuses": bonus_space(),
                }
            )
        ),
        "obstacles": _sequence(
            spaces.Dict(
                {
                    "stats": _int_box((4,)),
                    "spell_created": spaces.Discrete(2),
                    "spell_state": _int_box((12,)),
                    "affected_hexes": _sequence(_int_box(())),
                }
            )
        ),
        "action_mask": _sequence(spaces.Discrete(2)),
    }
    if include_persistent_script_state:
        observation_features["persistent_script_state"] = _sequence(
            spaces.Box(low=0, high=255, shape=(), dtype=np.uint8), stack=True
        )
    if include_deterministic_rng_state:
        observation_features["deterministic_rng_state"] = _sequence(
            spaces.Box(low=0, high=255, shape=(), dtype=np.uint8), stack=True
        )
    if include_shared_bonus_source_graph:
        observation_features["bonus_source_graph_bundle"] = _sequence(
            spaces.Box(low=0, high=255, shape=(), dtype=np.uint8), stack=True
        )
        observation_features["bonus_source_graph_roots"] = _sequence(_int_box(()), stack=True)
    if include_elapsed_steps:
        observation_features["elapsed_steps"] = _int_box(())
    return spaces.Dict(observation_features)

def _format_observation(
    raw: dict[str, Any],
    legal_action_count: Any,
    include_lossless_bonus_data: bool = False,
    include_persistent_script_state: bool = False,
    elapsed_steps: Optional[int] = None,
    include_shared_bonus_source_graph: bool = False,
    include_deterministic_rng_state: bool = False,
) -> dict[str, Any]:
    # Fixed-shape numeric values from observationToPython are already NumPy
    # arrays with the Gym observation dtype. Keep those arrays directly; only
    # Python scalar fields and variable-length native vectors need conversion.
    if not isinstance(legal_action_count, (int, np.integer)):
        legal_action_count = len(legal_action_count)
    state = raw["state"]
    heroes = raw["heroes"]
    units = []
    for unit in raw["units"]:
        units.append(
            {
                "stats": unit["stats"],
                "controller": np.asarray(unit["controller"], dtype=np.int64),
                "slot": np.asarray(unit["slot"], dtype=np.int64),
                "initial_position": np.asarray(unit["initial_position"], dtype=np.int64),
                "has_base_stack": int(unit["has_base_stack"]),
                "stack_level": np.asarray(unit["stack_level"], dtype=np.int64),
                "morale": np.asarray(unit["morale"], dtype=np.int64),
                "luck": np.asarray(unit["luck"], dtype=np.int64),
                "combat_stats": unit["combat_stats"],
                "runtime_counters": unit["runtime_counters"],
                "capabilities": unit["capabilities"],
                "runtime_flags": unit["runtime_flags"],
                "clone_id": np.asarray(unit["clone_id"], dtype=np.int64),
                "active_spells": tuple(
                    np.asarray(spell, dtype=np.int64) for spell in unit["active_spells"]
                ),
                "active_spell_effect_stats": tuple(
                    np.asarray(stats, dtype=np.int64)
                    for stats in unit["active_spell_effect_stats"]
                ),
                "active_spell_effects": tuple(
                    {
                        "stats": effect["stats"],
                        "subtype": effect["subtype"],
                        "stacking": effect["stacking"],
                    }
                    for effect in unit["active_spell_effects"]
                ),
                "effective_bonuses": _effective_bonus_observation(unit["effective_bonuses"]),
            }
        )
    obstacles = [
        {
            "stats": item["stats"],
            "spell_created": int(item["spell_created"]),
            "spell_state": item["spell_state"],
            "affected_hexes": tuple(
                np.asarray(hex_id, dtype=np.int64) for hex_id in item["affected_hexes"]
            ),
        }
        for item in raw["obstacles"]
    ]
    observation = {
        "state": state,
        "pending_creature_spell_stack": np.asarray(raw["pending_creature_spell_stack"], dtype=np.int64),
        "pending_creature_spell": np.asarray(raw["pending_creature_spell"], dtype=np.int64),
        "battle_location": raw["battle_location"],
        "town_id": np.asarray(raw["town_id"], dtype=np.int64),
        "replay_allowed": int(raw["replay_allowed"]),
        "side_player_colors": raw["side_player_colors"],
        "side_hero_object_ids": raw["side_hero_object_ids"],
        "side_army_object_ids": raw["side_army_object_ids"],
        "layout_unit_positions": raw["layout_unit_positions"],
        "layout_war_machine_positions": raw["layout_war_machine_positions"],
        "layout_commander_positions": raw["layout_commander_positions"],
        "layout_flags": raw["layout_flags"],
        "walls": raw["wall_states"],
        "siege_tower_damage_ranges": raw["siege_tower_damage_ranges"],
        "town_buildings": tuple(
            np.asarray(values, dtype=np.int64) for values in raw["town_buildings"]
        ),
        "heroes": heroes,
        "hero_types": raw["hero_type_ids"],
        "hero_primary_skills": raw["hero_primary_skills"],
        "hero_secondary_skills": tuple(
            tuple(
                np.asarray(skill, dtype=np.int64)
                for skill in raw["hero_secondary_skills"][side]
            )
            for side in range(2)
        ),
        "hero_morale": raw["hero_morale"],
        "hero_luck": raw["hero_luck"],
        "side_state": raw["side_state"],
        "player_resources": raw["player_resources"],
        "used_spells": tuple(
            tuple(
                np.asarray(spell, dtype=np.int64)
                for spell in raw["used_spells"][side]
            )
            for side in range(2)
        ),
        "battle_effective_bonuses": _effective_bonus_observation(raw["battle_effective_bonuses"]),
        "army_effective_bonuses": tuple(
            _effective_bonus_observation(bonuses)
            for bonuses in raw["army_effective_bonuses"]
        ),
        "hero_effective_bonuses": tuple(
            _effective_bonus_observation(bonuses)
            for bonuses in raw["hero_effective_bonuses"]
        ),
        "hero_spells": tuple(
            tuple(
                np.asarray(spell, dtype=np.int64)
                for spell in raw["hero_spells"][side]
            )
            for side in range(2)
        ),
        "hero_artifacts": tuple(
            tuple(
                np.asarray(artifact, dtype=np.int64)
                for artifact in raw["hero_artifacts"][side]
            )
            for side in range(2)
        ),
        "units": tuple(units),
        "obstacles": tuple(obstacles),
        "action_mask": tuple(1 for _ in range(legal_action_count)),
    }
    if include_persistent_script_state:
        observation["persistent_script_state"] = raw["persistent_script_state"]
    if include_deterministic_rng_state:
        observation["deterministic_rng_state"] = raw["deterministic_rng_state"]
    if include_shared_bonus_source_graph:
        observation["bonus_source_graph_bundle"] = raw["bonus_source_graph_bundle"]
        observation["bonus_source_graph_roots"] = raw["bonus_source_graph_roots"]
    if elapsed_steps is not None:
        observation["elapsed_steps"] = np.asarray(elapsed_steps, dtype=np.int64)
    return observation


class BattleGymEnv(gym.Env):
    """A turn based, single-battle Gymnasium environment.

    Actions are structured native BattleAction values. By default,
    ``info["legal_actions"]`` lists the exact candidates for the current state.
    With index actions, callers can omit those Python dictionaries from per-step
    info and use the observation's action mask instead.
    """

    metadata = {"render_modes": ["ansi"], "render_fps": 1}

    def __init__(
        self,
        config: Optional[Any] = None,
        seed: Optional[int] = None,
        render_mode: Optional[str] = None,
        include_lossless_bonus_data: bool = False,
        include_persistent_script_state: bool = False,
        max_episode_steps: Optional[int] = None,
        include_bonus_details: bool = False,
        reward_perspective: str = "actor",
        reward_scale: float = 1.0,
        action_encoding: str = "native",
        include_native_state_payloads: bool = False,
        include_shared_bonus_source_graph: bool = False,
        include_legal_actions_in_info: bool = True,
        include_deterministic_rng_state: bool = False,
    ) -> None:
        super().__init__()
        if render_mode not in self.metadata["render_modes"] and render_mode is not None:
            raise ValueError(f"unsupported render_mode {render_mode!r}; choose 'ansi' or None")
        if max_episode_steps is not None and (
            not isinstance(max_episode_steps, (int, np.integer))
            or isinstance(max_episode_steps, (bool, np.bool_))
            or max_episode_steps < 1
        ):
            raise ValueError("max_episode_steps must be a positive integer or None")
        if reward_perspective not in {"actor", "attacker", "defender", "none"}:
            raise ValueError("reward_perspective must be actor, attacker, defender, or none")
        if not math.isfinite(reward_scale):
            raise ValueError("reward_scale must be finite")
        if action_encoding not in {"native", "index"}:
            raise ValueError("action_encoding must be native or index")
        if not include_legal_actions_in_info and action_encoding != "index":
            raise ValueError("omitting legal action dictionaries requires action_encoding='index'")
        self.render_mode = render_mode
        self.max_episode_steps = max_episode_steps
        self.reward_perspective = reward_perspective
        self.reward_scale = float(reward_scale)
        self.action_encoding = action_encoding
        self.include_legal_actions_in_info = bool(include_legal_actions_in_info)
        self._episode_steps = 0
        self._current_legal_action_count = 0
        self._current_legal_action_types = np.empty(0, dtype=np.int64)
        self.include_native_state_payloads = bool(include_native_state_payloads)
        self.include_deterministic_rng_state = bool(
            include_deterministic_rng_state or include_native_state_payloads
        )
        self.include_lossless_bonus_data = bool(
            include_lossless_bonus_data or include_native_state_payloads
        )
        self.include_persistent_script_state = bool(
            include_persistent_script_state or include_native_state_payloads
        )
        self.include_bonus_details = bool(include_bonus_details)
        self.include_shared_bonus_source_graph = bool(include_shared_bonus_source_graph)
        super().reset(seed=seed)
        self._config = config if config is not None else ScenarioConfig.default_fixture()
        self._seed_value = self._draw_seed() if seed is None else int(seed)
        self._use_initial_seed = seed is not None
        self._native = NativeBattleEnv(self._config, self._seed_value)
        self._native_action_space = _LegalBattleAction()
        self.action_space = self._native_action_space if action_encoding == "native" else _LegalActionIndex()
        self._current_action_mask = np.empty(0, dtype=np.int8)
        self._current_player = -1
        self._current_state_hash = 0
        self._last_observation: Optional[dict[str, Any]] = None
        self.observation_space = _observation_space(
            self.include_lossless_bonus_data,
            self.include_persistent_script_state,
            self.max_episode_steps is not None,
            self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        )
        self._last_legal_actions: list[dict[str, Any]] = []

    def _draw_seed(self) -> int:
        return int(self.np_random.integers(0, np.iinfo(np.uint64).max, dtype=np.uint64))

    def _ensure_open(self) -> None:
        if getattr(self, "_native", None) is None:
            raise RuntimeError("battle environment is closed")

    def _observation(self) -> dict[str, Any]:
        self._ensure_open()
        raw = self._native.observation(
            self.include_lossless_bonus_data, self.include_persistent_script_state,
            self.include_bonus_details, self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        )
        if self.include_legal_actions_in_info:
            legal = self._native.legal_actions()
            legal_action_count = len(legal)
            self._current_legal_action_types = np.empty(0, dtype=np.int64)
        else:
            legal = []
            self._current_legal_action_types = self._native.legal_action_types()
            legal_action_count = len(self._current_legal_action_types)
        self._last_legal_actions = legal
        self._current_legal_action_count = legal_action_count
        self._native_action_space.set_legal(legal)
        if isinstance(self.action_space, _LegalActionIndex):
            self.action_space.set_count(legal_action_count)
        self._current_action_mask = np.ones(legal_action_count, dtype=np.int8)
        self._current_player = raw["current_player"]
        self._current_state_hash = _episode_state_hash(
            self._native.state_hash(), self._episode_steps, self.max_episode_steps
        )
        observation = _format_observation(
            raw,
            legal_action_count,
            self.include_lossless_bonus_data,
            self.include_persistent_script_state,
            self._episode_steps if self.max_episode_steps is not None else None,
            self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        )
        self._last_observation = observation
        return observation

    def render(self) -> Optional[str]:
        """Render the current battle as a compact, headless ANSI board."""
        if self.render_mode is None:
            return None
        self._ensure_open()
        observation = self._last_observation or self._observation()
        state = observation["state"]
        occupied: dict[int, str] = {}
        for obstacle in observation["obstacles"]:
            for hex_id in obstacle["affected_hexes"]:
                occupied[int(hex_id)] = "oo"

        digits = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        for unit in observation["units"]:
            stats = unit["stats"]
            position = int(stats[4])
            if not 0 <= position < 17 * 11:
                continue
            side = "A" if int(stats[3]) == 0 else "D"
            slot = int(unit["slot"])
            if 0 <= slot < len(digits):
                label = digits[slot]
            else:
                value = int(stats[0])
                label = digits[value % len(digits)]
            active = int(stats[0]) == int(state[4])
            occupied[position] = ("*" if active else side) + label

        rows = []
        for y in range(11):
            cells = []
            for x in range(17):
                hex_id = x + y * 17
                cells.append(occupied.get(hex_id, "##" if x in (0, 16) else ".."))
            rows.append((" " if y % 2 else "") + " ".join(cells))

        winner = int(state[5])
        result = "ongoing" if winner == -2 else {0: "attacker", 1: "defender", -1: "draw"}.get(winner, "unknown")
        phase = f"tactics side={int(state[7])}" if int(state[6]) > 0 else f"active stack={int(state[4])}"
        header = (
            f"VCMI battle {int(state[0])} | round {int(state[1])} | "
            f"player {int(state[2])} | {phase} | result={result}"
        )
        walls = "walls=" + ",".join(str(int(value)) for value in observation["walls"])
        return "\n".join((header, walls, *rows))

    def _info(self) -> dict[str, Any]:
        result = {
            "action_mask": self._current_action_mask,
            "state_hash": self._current_state_hash,
            "seed": self._native.seed(),
            "current_player": self._current_player,
            "elapsed_steps": self._episode_steps,
            "legal_action_count": self._current_legal_action_count,
        }
        if self.include_legal_actions_in_info:
            result["legal_actions"] = self._last_legal_actions
        else:
            result["legal_action_types"] = self._current_legal_action_types
        return result

    def reset(
        self,
        *,
        seed: Optional[int] = None,
        options: Optional[dict[str, Any]] = None,
    ) -> tuple[dict[str, Any], dict[str, Any]]:
        self._ensure_open()
        requested_seed = None if seed is None else int(seed)
        if requested_seed is not None and not 0 <= requested_seed <= np.iinfo(np.uint64).max:
            raise ValueError("seed must fit the native unsigned 64-bit range")
        rng_state = copy.deepcopy(self.np_random.bit_generator.state)
        use_initial_seed = self._use_initial_seed
        try:
            actual_seed = (
                self._seed_value if self._use_initial_seed else self._draw_seed()
            ) if requested_seed is None else requested_seed
            next_config = (options or {}).get("config", self._config)
            self._native.reset(actual_seed, next_config)
        except BaseException:
            self.np_random.bit_generator.state = rng_state
            self._use_initial_seed = use_initial_seed
            raise
        super().reset(seed=requested_seed)
        self._use_initial_seed = False
        self._config = next_config
        self._seed_value = actual_seed
        self._episode_steps = 0
        observation = self._observation()
        return observation, self._info()

    def step(
        self, action: Any
    ) -> tuple[dict[str, Any], float, bool, bool, dict[str, Any]]:
        return self._step(action, forward_only=False)

    def step_forward(
        self, action: Any
    ) -> tuple[dict[str, Any], float, bool, bool, dict[str, Any]]:
        """Advance without an implicit undo frame; restore a saved snapshot to roll back."""
        return self._step(action, forward_only=True)

    def _step(
        self, action: Any, *, forward_only: bool
    ) -> tuple[dict[str, Any], float, bool, bool, dict[str, Any]]:
        self._ensure_open()
        if (isinstance(action, (int, np.integer)) and not isinstance(action, bool)) or (
            isinstance(action, np.ndarray)
            and action.shape == ()
            and action.dtype.kind in "iu"
        ):
            action_index = int(action)
            if action_index < 0 or action_index >= self._current_legal_action_count:
                raise ValueError(f"action index {action_index} is not legal in the current battle state")
            result = self._native.step_gym(
                action_index,
                forward_only,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self.include_bonus_details,
                self.include_shared_bonus_source_graph,
                self.include_legal_actions_in_info,
                self.include_deterministic_rng_state,
            )
        elif isinstance(action, dict):
            canonical = _LegalBattleAction._canonical(action)
            if not self._native_action_space.contains(canonical):
                raise ValueError("action does not match the BattleAction Gym space")
            result = self._native.step_gym_action(
                canonical,
                forward_only,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self.include_bonus_details,
                self.include_shared_bonus_source_graph,
                self.include_legal_actions_in_info,
                self.include_deterministic_rng_state,
            )
            if not result["accepted"]:
                raise ValueError("BattleAction is not legal in the current battle state")
        else:
            raise TypeError("action must be a BattleAction dict or a legal-action index")
        if result["accepted"]:
            self._episode_steps += 1
        truncated = bool(result["truncated"])
        if (
            self.max_episode_steps is not None
            and self._episode_steps >= self.max_episode_steps
            and not result["terminated"]
        ):
            truncated = True
        observation = result.pop("gym_observation")
        if self.include_legal_actions_in_info:
            self._last_legal_actions = result.pop("legal_actions")
            self._current_legal_action_count = len(self._last_legal_actions)
            self._current_legal_action_types = np.empty(0, dtype=np.int64)
        else:
            self._current_legal_action_types = result.pop("legal_action_types")
            self._current_legal_action_count = len(self._current_legal_action_types)
            self._last_legal_actions = []
        self._native_action_space.set_legal(self._last_legal_actions)
        if isinstance(self.action_space, _LegalActionIndex):
            self.action_space.set_count(self._current_legal_action_count)
        self._current_action_mask = np.ones(self._current_legal_action_count, dtype=np.int8)
        self._current_player = int(result["current_player"])
        self._current_state_hash = _episode_state_hash(
            int(result.pop("state_hash")), self._episode_steps, self.max_episode_steps
        )
        if self.max_episode_steps is not None:
            observation["elapsed_steps"] = np.asarray(self._episode_steps, dtype=np.int64)
        self._last_observation = observation
        info = self._info()
        info.update(
            {
                "accepted": result["accepted"],
                "winner": result["winner"],
                "current_player": result["current_player"],
            }
        )
        if result["terminated"]:
            info.update(
                result_type=int(result["result_type"]),
                casualties=tuple(
                    tuple(tuple(int(value) for value in item) for item in side)
                    for side in result["casualties"]
                ),
                experience=np.asarray(result["experience"], dtype=np.int64),
            )
        reward = _scaled_reward(
            result["reward"], int(result["winner"]), self.reward_perspective, self.reward_scale
        )
        return observation, reward, result["terminated"], truncated, info

    def snapshot(self, preserve_legal_actions: bool = False) -> Any:
        self._ensure_open()
        if not isinstance(preserve_legal_actions, bool):
            raise TypeError("preserve_legal_actions must be a bool")
        return _BattleGymEpisodeSnapshot(
            self._native.snapshot(preserve_legal_actions), self._episode_steps, self.max_episode_steps
        )

    def restore(self, snapshot: Any) -> tuple[dict[str, Any], dict[str, Any]]:
        self._ensure_open()
        if isinstance(snapshot, _BattleGymEpisodeSnapshot):
            if snapshot.max_episode_steps != self.max_episode_steps:
                raise ValueError("snapshot uses a different max_episode_steps setting")
            self._native.restore(snapshot.native)
            self._episode_steps = snapshot.episode_steps
        else:
            if self.max_episode_steps is not None:
                raise TypeError("a time-limited battle requires its Gym snapshot")
            self._native.restore(snapshot)
            self._episode_steps = 0
        observation = self._observation()
        return observation, self._info()

    def undo(self) -> bool:
        self._ensure_open()
        restored = self._native.undo()
        if restored:
            self._episode_steps = max(0, self._episode_steps - 1)
            self._observation()
        return restored

    def legal_actions(self) -> list[dict[str, Any]]:
        self._ensure_open()
        if self.include_legal_actions_in_info:
            return list(self._last_legal_actions)
        actions = self._native.legal_actions()
        self._native_action_space.set_legal(actions)
        return actions

    def clone(self) -> "BattleGymEnv":
        self._ensure_open()
        clone = object.__new__(BattleGymEnv)
        gym.Env.__init__(clone)
        clone._seed_value = self._seed_value
        clone.render_mode = self.render_mode
        clone.include_native_state_payloads = self.include_native_state_payloads
        clone.include_deterministic_rng_state = self.include_deterministic_rng_state
        clone.include_lossless_bonus_data = self.include_lossless_bonus_data
        clone.include_persistent_script_state = self.include_persistent_script_state
        clone.include_bonus_details = self.include_bonus_details
        clone.include_shared_bonus_source_graph = self.include_shared_bonus_source_graph
        clone.max_episode_steps = self.max_episode_steps
        clone._episode_steps = self._episode_steps
        clone._use_initial_seed = False
        clone._native = self._native.clone()
        clone._config = clone._native.config
        clone.reward_perspective = self.reward_perspective
        clone.reward_scale = self.reward_scale
        clone.action_encoding = self.action_encoding
        clone.include_legal_actions_in_info = self.include_legal_actions_in_info
        clone._native_action_space = _LegalBattleAction()
        clone.action_space = (
            clone._native_action_space
            if clone.action_encoding == "native"
            else _LegalActionIndex()
        )
        clone._current_action_mask = np.empty(0, dtype=np.int8)
        clone._current_player = -1
        clone._current_state_hash = 0
        clone.observation_space = self.observation_space
        clone._last_legal_actions = []
        clone._last_observation = None
        clone._np_random = np.random.default_rng()
        clone._np_random.bit_generator.state = self.np_random.bit_generator.state
        clone._observation()
        clone.action_space.np_random.bit_generator.state = self.action_space.np_random.bit_generator.state
        return clone

    def state_hash(self) -> int:
        self._ensure_open()
        return _episode_state_hash(
            self._native.state_hash(), self._episode_steps, self.max_episode_steps
        )

    def close(self) -> None:
        native = getattr(self, "_native", None)
        if native is not None:
            self._native = None
            del native
            self._last_legal_actions = []
            self._current_legal_action_count = 0
            self._current_legal_action_types = np.empty(0, dtype=np.int64)
            self._current_action_mask = np.empty(0, dtype=np.int8)
            self._last_observation = None
            self._native_action_space.set_legal([])
            if isinstance(self.action_space, _LegalActionIndex):
                self.action_space.set_count(0)
        super().close()
