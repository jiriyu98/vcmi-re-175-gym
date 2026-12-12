from __future__ import annotations

import copy
import math
from concurrent.futures import Future, ThreadPoolExecutor, TimeoutError as FutureTimeoutError
from threading import local
from typing import Any, Callable, Optional, Sequence

import gymnasium as gym
import numpy as np
from gymnasium import spaces
from gymnasium.vector.utils import batch_space, concatenate, create_empty_array

from ._core import NativeBattleVectorEnv, ScenarioConfig
from .env import (
    _BattleGymEpisodeSnapshot,
    _episode_state_hash,
    _format_observation,
    _int_box,
    _observation_space,
    _scaled_reward,
)


class _LegalActionIndices(spaces.Box):
    """Batched state-local action indexes with a legal sampler."""

    def __init__(self, num_envs: int, action_counts: Callable[[], list[int]]) -> None:
        super().__init__(low=0, high=np.iinfo(np.int64).max, shape=(num_envs,), dtype=np.int64)
        self._action_counts = action_counts

    def sample(self, mask: Optional[np.ndarray] = None) -> np.ndarray:
        if mask is not None:
            raise ValueError("Pass per-lane masks to sample_actions(mask) instead")
        action_counts = self._action_counts()
        if any(count == 0 for count in action_counts):
            raise RuntimeError("Cannot sample an action from a lane with no legal candidates")
        return np.asarray(
            [self.np_random.integers(count) for count in action_counts], dtype=np.int64
        )

    def contains(self, value: Any) -> bool:
        if not super().contains(value):
            return False
        indices = np.asarray(value, dtype=np.int64)
        action_counts = self._action_counts()
        return all(0 <= int(index) < count for index, count in zip(indices, action_counts))


class BattleGymVectorEnv(gym.vector.VectorEnv):
    """Gymnasium vector environment backed by VCMI's native worker pool.

    Observations use Gymnasium's ``batch_space`` layout: fixed-shape fields are
    stacked along the lane axis, while ragged ``Sequence`` fields are tuples
    containing one sequence per lane. Actions are row indexes into each lane's
    ``info["legal_actions"]`` by default. Terminal lanes follow Gymnasium's autoreset
    convention; their final observation and info are returned under
    ``final_observation`` and ``final_info``.

    Set ``include_legal_actions_in_info=False`` to return per-lane action counts
    and action types instead; ``legal_actions(lane)`` materializes full actions
    only when a caller needs them.
    """

    metadata = {"render_modes": []}

    def __init__(
        self,
        num_envs: int,
        config: Optional[Any] = None,
        seed: Optional[int] = None,
        workers: int = 0,
        include_lossless_bonus_data: bool = False,
        include_persistent_script_state: bool = False,
        max_episode_steps: Optional[int] = None,
        episode_step_limit: Optional[int] = None,
        include_bonus_details: bool = False,
        reward_perspective: str = "actor",
        reward_scale: float = 1.0,
        include_native_state_payloads: bool = False,
        include_shared_bonus_source_graph: bool = False,
        include_legal_actions_in_info: bool = True,
        include_deterministic_rng_state: bool = False,
    ) -> None:
        if num_envs < 1:
            raise ValueError("num_envs must be positive")
        if episode_step_limit is not None:
            if max_episode_steps is not None and max_episode_steps != episode_step_limit:
                raise ValueError("max_episode_steps and episode_step_limit must match when both are set")
            max_episode_steps = episode_step_limit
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
        self.num_envs = int(num_envs)
        self._episode_limits = [None if max_episode_steps is None else int(max_episode_steps)] * self.num_envs
        self._reward_perspectives = [reward_perspective] * self.num_envs
        self._reward_scales = [float(reward_scale)] * self.num_envs
        self._episode_steps = [0] * self.num_envs
        self.workers = max(0, int(workers))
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
        self.include_legal_actions_in_info = bool(include_legal_actions_in_info)
        self._last_legal_actions: list[list[dict[str, Any]]] = [[] for _ in range(self.num_envs)]
        self._last_legal_action_types: list[np.ndarray] = [
            np.empty(0, dtype=np.int64) for _ in range(self.num_envs)
        ]
        self._last_legal_action_counts = [0] * self.num_envs
        if config is None:
            self._configs = [ScenarioConfig.default_fixture() for _ in range(self.num_envs)]
        elif isinstance(config, Sequence) and not isinstance(config, (str, bytes)):
            self._configs = list(config)
            if len(self._configs) != self.num_envs:
                raise ValueError("scenario config list length must equal num_envs")
        else:
            self._configs = [config for _ in range(self.num_envs)]
        self._rng = np.random.default_rng(seed)
        initial_seeds = self._seeds(seed)
        super().__init__(
            self.num_envs,
            _observation_space(
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                any(limit is not None for limit in self._episode_limits),
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            ),
            _int_box(()),
        )
        self._native = NativeBattleVectorEnv(self._configs, initial_seeds)
        self._np_random = self._rng
        self._last_observations: list[dict[str, Any]] = []
        self._episode_seeds = list(initial_seeds)
        self.action_space = _LegalActionIndices(self.num_envs, self._action_counts_for_space)
        self._step_executor: Optional[ThreadPoolExecutor] = None
        self._pending_operation: Optional[Future] = None
        self._pending_operation_kind: Optional[str] = None
        self._operation_context = local()
        self._last_state_hashes = [0] * self.num_envs
        self._refresh(self._native.observation(
            lane, self.include_lossless_bonus_data, self.include_persistent_script_state,
            self.include_bonus_details, self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        ) for lane in range(self.num_envs))

    def _seeds(self, seed: Optional[int | Sequence[int]]) -> list[int]:
        if isinstance(seed, Sequence) and not isinstance(seed, (str, bytes)):
            result = [int(value) for value in seed]
            if len(result) != self.num_envs:
                raise ValueError("seed list length must equal num_envs")
            self._rng = np.random.default_rng(np.random.SeedSequence(result))
            self._np_random = self._rng
            return result
        if seed is not None:
            self._rng = np.random.default_rng(int(seed))
            self._np_random = self._rng
        return [
            int(value)
            for value in self._rng.integers(
                0, np.iinfo(np.uint64).max, size=self.num_envs, dtype=np.uint64
            )
        ]

    def _ensure_open(self) -> None:
        if self.closed or self._native is None:
            raise RuntimeError("vector environment is closed")

    def _ensure_idle(self) -> None:
        if self._pending_operation is not None and not getattr(self._operation_context, "active", False):
            raise RuntimeError("vector operation called while an asynchronous operation is pending")

    @property
    def max_episode_steps(self):
        self._ensure_idle()
        if all(limit == self._episode_limits[0] for limit in self._episode_limits):
            return self._episode_limits[0]
        return tuple(self._episode_limits)

    @max_episode_steps.setter
    def max_episode_steps(self, value):
        if hasattr(self, "_pending_operation"):
            self._ensure_idle()
        if value is not None and (
            not isinstance(value, (int, np.integer))
            or isinstance(value, (bool, np.bool_))
            or value < 1
        ):
            raise ValueError("max_episode_steps must be a positive integer or None")
        self._episode_limits = [None if value is None else int(value)] * self.num_envs
        if getattr(self, "_native", None) is not None:
            self._refresh_observation_spaces()

    @property
    def reward_perspective(self):
        self._ensure_idle()
        if len(set(self._reward_perspectives)) == 1:
            return self._reward_perspectives[0]
        return tuple(self._reward_perspectives)

    @reward_perspective.setter
    def reward_perspective(self, value):
        if hasattr(self, "_pending_operation"):
            self._ensure_idle()
        if value not in {"actor", "attacker", "defender", "none"}:
            raise ValueError("reward_perspective must be actor, attacker, defender, or none")
        self._reward_perspectives = [value] * self.num_envs

    @property
    def reward_scale(self):
        self._ensure_idle()
        if len(set(self._reward_scales)) == 1:
            return self._reward_scales[0]
        return tuple(self._reward_scales)

    @reward_scale.setter
    def reward_scale(self, value):
        if hasattr(self, "_pending_operation"):
            self._ensure_idle()
        scale = float(value)
        if not math.isfinite(scale):
            raise ValueError("reward_scale must be finite")
        self._reward_scales = [scale] * self.num_envs

    def _action_counts_for_space(self) -> list[int]:
        self._ensure_idle()
        return self._last_legal_action_counts

    def _next_seed(self) -> int:
        value = self._rng.integers(0, np.iinfo(np.uint64).max, dtype=np.uint64)
        return int(value)

    def _refresh(self, raw_observations, inspection=None) -> dict[str, Any]:
        if inspection is None:
            inspect = self._native.inspect if self.include_legal_actions_in_info else self._native.inspect_action_types
            inspection = inspect(self.workers)
        candidates_by_lane, state_hashes = inspection
        observations = []
        for lane, (raw, candidates) in enumerate(zip(raw_observations, candidates_by_lane)):
            action_count = len(candidates)
            observations.append(_format_observation(
                raw,
                action_count,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self._episode_steps[lane] if self._includes_elapsed_steps else None,
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            ))
        if self.include_legal_actions_in_info:
            self._last_legal_actions = candidates_by_lane
            self._last_legal_action_types = [
                np.empty(0, dtype=np.int64) for _ in range(self.num_envs)
            ]
        else:
            self._last_legal_actions = [[] for _ in range(self.num_envs)]
            self._last_legal_action_types = candidates_by_lane
        self._last_legal_action_counts = [len(candidates) for candidates in candidates_by_lane]
        self._last_state_hashes = [
            self._visible_state_hash(lane, int(value))
            for lane, value in enumerate(state_hashes)
        ]
        self._last_observations = observations
        return self._batch_observations()

    def _visible_state_hash(self, lane: int, native_hash: int) -> int:
        return _episode_state_hash(native_hash, self._episode_steps[lane], self._episode_limits[lane])

    @property
    def _includes_elapsed_steps(self) -> bool:
        return any(limit is not None for limit in self._episode_limits)

    def _refresh_observation_spaces(self) -> None:
        self.single_observation_space = _observation_space(
            self.include_lossless_bonus_data,
            self.include_persistent_script_state,
            self._includes_elapsed_steps,
            self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        )
        self.observation_space = batch_space(self.single_observation_space, n=self.num_envs)
        for lane in range(self.num_envs):
            raw = self._native.observation(
                lane,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self.include_bonus_details,
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            )
            self._refresh_lane(lane, raw)

    def _lane_info(
        self, lane: int, raw: Optional[dict[str, Any]], transition: Optional[dict[str, Any]] = None
    ):
        legal = self._last_legal_actions[lane]
        action_count = self._last_legal_action_counts[lane]
        if raw is None:
            if transition is None:
                raise RuntimeError("Native-formatted Gym step omitted its transition metadata")
            current_player = transition["current_player"]
        else:
            current_player = raw["current_player"]
        result = {
            "action_mask": tuple(1 for _ in range(action_count)),
            "state_hash": np.uint64(self._last_state_hashes[lane]),
            "seed": np.uint64(self._episode_seeds[lane]),
            "current_player": current_player,
            "elapsed_steps": self._episode_steps[lane],
        }
        if self.include_legal_actions_in_info:
            result["legal_actions"] = legal
        else:
            result["legal_action_count"] = action_count
            result["legal_action_types"] = self._last_legal_action_types[lane]
        if transition is not None:
            result.update(
                accepted=transition["accepted"],
                winner=transition["winner"],
                current_player=transition["current_player"],
            )
            if transition["terminated"]:
                result.update(
                    result_type=int(transition["result_type"]),
                    casualties=tuple(
                        tuple(tuple(int(value) for value in item) for item in side)
                        for side in transition["casualties"]
                    ),
                    experience=np.asarray(transition["experience"], dtype=np.int64),
                )
        return result

    def _batch_info(self, lane_infos: list[dict[str, Any]]) -> dict[str, Any]:
        result: dict[str, Any] = {}
        for lane, info in enumerate(lane_infos):
            self._add_info(result, info, lane)
        return result

    def _batch_observations(self) -> dict[str, Any]:
        batched = create_empty_array(self.single_observation_space, n=self.num_envs, fn=np.empty)
        return concatenate(self.single_observation_space, self._last_observations, batched)

    def sample_actions(self, masks: Optional[Sequence[Optional[Sequence[int]]]] = None) -> np.ndarray:
        self._ensure_idle()
        if masks is None:
            return self.action_space.sample()
        if len(masks) != self.num_envs:
            raise ValueError("mask list length must equal num_envs")
        indices = []
        for lane, mask in enumerate(masks):
            action_count = self._last_legal_action_counts[lane]
            if mask is None:
                if action_count == 0:
                    raise ValueError(f"lane {lane} has no legal actions")
                indices.append(int(self.action_space.np_random.integers(action_count)))
                continue
            legal_mask = np.asarray(mask, dtype=np.int8)
            if legal_mask.shape != (action_count,):
                raise ValueError(f"lane {lane} mask length does not match its legal-action count")
            choices = np.flatnonzero(legal_mask)
            if not choices.size:
                raise ValueError(f"lane {lane} mask excludes every legal action")
            indices.append(int(self.action_space.np_random.choice(choices)))
        return np.asarray(indices, dtype=np.int64)

    def reset(
        self,
        *,
        seed: Optional[int | Sequence[int]] = None,
        options: Optional[dict[str, Any]] = None,
    ) -> tuple[tuple[dict[str, Any], ...], dict[str, Any]]:
        self._ensure_open()
        self._ensure_idle()
        previous_rng = self._rng
        previous_rng_state = copy.deepcopy(previous_rng.bit_generator.state)
        previous_np_random = self._np_random
        try:
            seeds = self._seeds(seed)
            configs = (options or {}).get("config", self._configs)
            if isinstance(configs, Sequence) and not isinstance(configs, (str, bytes)):
                configs = list(configs)
                if len(configs) != self.num_envs:
                    raise ValueError("scenario config list length must equal num_envs")
            else:
                configs = [configs for _ in range(self.num_envs)]
            if len(seeds) != self.num_envs:
                raise ValueError("seed list length must equal num_envs")
            raw = self._native.reset(
                configs,
                seeds,
                self.workers,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self.include_bonus_details,
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            )
        except BaseException:
            previous_rng.bit_generator.state = previous_rng_state
            self._rng = previous_rng
            self._np_random = previous_np_random
            raise
        self._configs = configs
        self._episode_seeds = seeds
        self._episode_steps = [0] * self.num_envs
        observations = self._refresh(raw)
        infos = [self._lane_info(lane, raw[lane]) for lane in range(self.num_envs)]
        return observations, self._batch_info(infos)

    def reset_lane(
        self, lane: int, *, seed: Optional[int] = None, config: Optional[Any] = None
    ) -> tuple[dict[str, Any], dict[str, Any]]:
        self._ensure_open()
        self._ensure_idle()
        if not 0 <= lane < self.num_envs:
            raise IndexError("lane index is outside the vector environment")
        rng_state = copy.deepcopy(self._rng.bit_generator.state)
        try:
            actual_seed = self._next_seed() if seed is None else int(seed)
            next_config = self._configs[lane] if config is None else config
            raw = self._native.reset_lane(
                lane,
                actual_seed,
                next_config,
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self.include_bonus_details,
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            )
        except BaseException:
            self._rng.bit_generator.state = rng_state
            raise
        self._configs[lane] = next_config
        self._episode_seeds[lane] = actual_seed
        self._episode_steps[lane] = 0
        self._refresh_lane(lane, raw)
        return self._last_observations[lane], self._lane_info(lane, raw)

    def _refresh_lane(
        self,
        lane: int,
        raw: dict[str, Any],
        legal: Optional[Any] = None,
        state_hash: Optional[int] = None,
        formatted: bool = False,
    ) -> None:
        if legal is None:
            legal = (
                self._native.legal_actions(lane)
                if self.include_legal_actions_in_info
                else self._native.legal_action_types(lane)
            )
        if state_hash is None:
            state_hash = self._native.state_hash(lane)
        if self.include_legal_actions_in_info:
            self._last_legal_actions[lane] = legal
            self._last_legal_action_types[lane] = np.empty(0, dtype=np.int64)
        else:
            self._last_legal_actions[lane] = []
            self._last_legal_action_types[lane] = legal
        self._last_legal_action_counts[lane] = len(legal)
        self._last_state_hashes[lane] = self._visible_state_hash(lane, int(state_hash))
        if formatted:
            observation = raw
            if self._includes_elapsed_steps:
                observation["elapsed_steps"] = np.asarray(self._episode_steps[lane], dtype=np.int64)
            self._last_observations[lane] = observation
        else:
            self._last_observations[lane] = _format_observation(
                raw,
                self._last_legal_action_counts[lane],
                self.include_lossless_bonus_data,
                self.include_persistent_script_state,
                self._episode_steps[lane] if self._includes_elapsed_steps else None,
                self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            )

    def step(self, actions: Any):
        self._ensure_idle()
        return self._step(actions, forward_only=False)

    def step_forward(self, actions: Any):
        """Advance lanes without per-step undo frames; use saved lane snapshots to roll back."""
        self._ensure_idle()
        return self._step(actions, forward_only=True)

    def _step(self, actions: Any, *, forward_only: bool, validated: bool = False):
        self._ensure_open()
        indices = actions if validated else self._validate_actions(actions)
        step_method = self._native.step_forward if forward_only else self._native.step
        raw, transitions, legal_by_lane, state_hashes = step_method(
            indices.tolist(), self.workers, self.include_lossless_bonus_data,
            self.include_persistent_script_state, self.include_bonus_details,
            self.include_shared_bonus_source_graph, True,
            self.include_legal_actions_in_info,
            self.include_deterministic_rng_state,
        )
        for lane, transition in enumerate(transitions):
            if transition["accepted"]:
                self._episode_steps[lane] += 1
            if (
                self._episode_limits[lane] is not None
                and self._episode_steps[lane] >= self._episode_limits[lane]
                and not transition["terminated"]
            ):
                transition["truncated"] = True
        rewards = np.zeros(self.num_envs, dtype=np.float64)
        terminated = np.zeros(self.num_envs, dtype=np.bool_)
        truncated = np.zeros(self.num_envs, dtype=np.bool_)
        infos = []
        for lane, transition in enumerate(transitions):
            rewards[lane] = _scaled_reward(
                transition["reward"], int(transition["winner"]),
                self._reward_perspectives[lane], self._reward_scales[lane],
            )
            terminated[lane] = transition["terminated"]
            truncated[lane] = transition["truncated"]
            terminal_observation = None
            terminal_info = None
            if transition["terminated"] or transition["truncated"]:
                self._refresh_lane(lane, raw[lane], legal_by_lane[lane], state_hashes[lane], formatted=True)
                if forward_only:
                    infos.append(self._lane_info(lane, None, transition))
                    continue
                terminal_observation = self._last_observations[lane]
                terminal_info = self._lane_info(lane, None, transition)
                next_seed = self._next_seed()
                raw[lane] = self._native.reset_lane(
                    lane,
                    next_seed,
                    None,
                    self.include_lossless_bonus_data,
                    self.include_persistent_script_state,
                    self.include_bonus_details,
                    self.include_shared_bonus_source_graph,
                    self.include_deterministic_rng_state,
                )
                self._episode_seeds[lane] = next_seed
                self._episode_steps[lane] = 0
                self._refresh_lane(lane, raw[lane])
            else:
                self._refresh_lane(lane, raw[lane], legal_by_lane[lane], state_hashes[lane], formatted=True)
            info = self._lane_info(lane, None, transition)
            if terminal_info is not None:
                info["final_observation"] = terminal_observation
                info["final_info"] = terminal_info
            infos.append(info)
        return self._batch_observations(), rewards, terminated, truncated, self._batch_info(infos)

    def step_async(self, actions: Any) -> None:
        self._ensure_open()
        self._ensure_idle()
        indices = self._validate_actions(actions)
        if self._step_executor is None:
            self._step_executor = ThreadPoolExecutor(
                max_workers=1, thread_name_prefix="vcmi-gym-vector-step"
            )
        self._pending_operation = self._step_executor.submit(
            self._step, indices, forward_only=False, validated=True
        )
        self._pending_operation_kind = "step"

    def step_wait(self, timeout: Optional[float] = None):
        if self._pending_operation is None or self._pending_operation_kind != "step":
            raise RuntimeError("step_wait called without a pending vector step")
        pending = self._pending_operation
        timed_out = False
        try:
            return pending.result(timeout=timeout)
        except FutureTimeoutError:
            timed_out = True
            raise
        finally:
            if not timed_out:
                self._pending_operation = None
                self._pending_operation_kind = None

    def _validate_actions(self, actions: Any) -> np.ndarray:
        indices = np.asarray(actions, dtype=np.int64)
        if indices.shape != (self.num_envs,):
            raise ValueError(f"actions must have shape ({self.num_envs},)")
        if not self.action_space.contains(indices):
            raise ValueError("each action must be a legal candidate index for its lane")
        return indices.copy()

    def snapshot(self, lane: int, preserve_legal_actions: bool = False):
        self._ensure_open()
        self._ensure_idle()
        if not isinstance(preserve_legal_actions, bool):
            raise TypeError("preserve_legal_actions must be a bool")
        return _BattleGymEpisodeSnapshot(
            self._native.snapshot(lane, preserve_legal_actions),
            self._episode_steps[lane], self._episode_limits[lane]
        )

    def restore(self, lane: int, snapshot: Any) -> tuple[dict[str, Any], dict[str, Any]]:
        self._ensure_open()
        self._ensure_idle()
        if isinstance(snapshot, _BattleGymEpisodeSnapshot):
            if snapshot.max_episode_steps != self._episode_limits[lane]:
                raise ValueError("snapshot uses a different max_episode_steps setting")
            self._native.restore(lane, snapshot.native)
            self._episode_steps[lane] = snapshot.episode_steps
        else:
            if self._episode_limits[lane] is not None:
                raise TypeError("a time-limited vector lane requires its Gym snapshot")
            self._native.restore(lane, snapshot)
            self._episode_steps[lane] = 0
        raw = self._native.observation(
            lane, self.include_lossless_bonus_data, self.include_persistent_script_state,
            self.include_bonus_details, self.include_shared_bonus_source_graph,
            self.include_deterministic_rng_state,
        )
        self._refresh_lane(lane, raw)
        return self._last_observations[lane], self._lane_info(lane, raw)

    def undo(self, lane: int) -> bool:
        self._ensure_open()
        self._ensure_idle()
        restored = self._native.undo(lane)
        if restored:
            self._episode_steps[lane] = max(0, self._episode_steps[lane] - 1)
            raw = self._native.observation(
                lane, self.include_lossless_bonus_data, self.include_persistent_script_state,
                self.include_bonus_details, self.include_shared_bonus_source_graph,
                self.include_deterministic_rng_state,
            )
            self._refresh_lane(lane, raw)
        return restored

    def state_hash(self, lane: int) -> int:
        self._ensure_open()
        self._ensure_idle()
        return self._visible_state_hash(lane, int(self._native.state_hash(lane)))

    def legal_actions(self, lane: int) -> list[dict[str, Any]]:
        self._ensure_open()
        self._ensure_idle()
        if not self.include_legal_actions_in_info:
            return self._native.legal_actions(lane)
        return copy.deepcopy(self._last_legal_actions[lane])

    def _call_lane(self, lane: int, name: str, args: tuple[Any, ...], kwargs: dict[str, Any]):
        if name == "state_hash":
            if args or kwargs:
                raise TypeError("state_hash takes no arguments")
            return self.state_hash(lane)
        if name == "legal_actions":
            if args or kwargs:
                raise TypeError("legal_actions takes no arguments")
            return self.legal_actions(lane)
        if name == "snapshot":
            if len(args) == 0 and not kwargs:
                preserve_legal_actions = False
            elif len(args) == 1 and not kwargs:
                preserve_legal_actions = args[0]
            elif not args and set(kwargs) == {"preserve_legal_actions"}:
                preserve_legal_actions = kwargs["preserve_legal_actions"]
            else:
                raise TypeError("snapshot accepts an optional preserve_legal_actions bool")
            return self.snapshot(lane, preserve_legal_actions)
        if name == "undo":
            if args or kwargs:
                raise TypeError("undo takes no arguments")
            return self.undo(lane)
        if name == "restore":
            if len(args) == 1 and not kwargs:
                snapshot = args[0]
            elif not args and set(kwargs) == {"snapshot"}:
                snapshot = kwargs["snapshot"]
            else:
                raise TypeError("restore expects one snapshot")
            return self.restore(lane, snapshot)
        if name == "reset":
            unexpected = set(kwargs) - {"seed", "config"}
            duplicate = (bool(args) and "seed" in kwargs) or (len(args) > 1 and "config" in kwargs)
            if unexpected or duplicate or len(args) > 2:
                raise TypeError("reset accepts only seed and config")
            seed = kwargs.get("seed", args[0] if args else None)
            config = kwargs.get("config", args[1] if len(args) > 1 else None)
            return self.reset_lane(lane, seed=seed, config=config)
        if name in {"clone", "clone_lane"}:
            if args or kwargs:
                raise TypeError("clone takes no arguments")
            return self.clone_lane(lane)

        if args or kwargs:
            raise TypeError(f"lane attribute {name!r} is not callable")
        attributes = {
            "seed": self._episode_seeds[lane],
            "config": self._configs[lane],
            "elapsed_steps": self._episode_steps[lane],
            "max_episode_steps": self._episode_limits[lane],
            "reward_perspective": self._reward_perspectives[lane],
            "reward_scale": self._reward_scales[lane],
            "action_mask": tuple(1 for _ in range(self._last_legal_action_counts[lane])),
            "observation_space": self.single_observation_space,
            "render_mode": None,
            "metadata": self.metadata,
        }
        try:
            return attributes[name]
        except KeyError as error:
            raise AttributeError(f"battle lane has no attribute {name!r}") from error

    def _call_lanes(self, name: str, args: tuple[Any, ...], kwargs: dict[str, Any]):
        if not isinstance(name, str) or not name:
            raise TypeError("call name must be a non-empty string")
        self._ensure_open()
        self._operation_context.active = True
        try:
            return tuple(self._call_lane(lane, name, args, kwargs) for lane in range(self.num_envs))
        finally:
            self._operation_context.active = False

    def call(self, name: str, *args, **kwargs):
        self._ensure_idle()
        return self._call_lanes(name, args, kwargs)

    def call_async(self, name: str, *args, **kwargs) -> None:
        self._ensure_open()
        self._ensure_idle()
        if self._step_executor is None:
            self._step_executor = ThreadPoolExecutor(
                max_workers=1, thread_name_prefix="vcmi-gym-vector-call"
            )
        self._pending_operation = self._step_executor.submit(self._call_lanes, name, args, kwargs)
        self._pending_operation_kind = "call"

    def call_wait(self, timeout: Optional[float] = None):
        if self._pending_operation is None or self._pending_operation_kind != "call":
            raise RuntimeError("call_wait called without a pending call_async")
        pending = self._pending_operation
        timed_out = False
        try:
            return pending.result(timeout=timeout)
        except FutureTimeoutError:
            timed_out = True
            raise
        finally:
            if not timed_out:
                self._pending_operation = None
                self._pending_operation_kind = None

    def get_attr(self, name: str):
        return self.call(name)

    def set_attr(self, name: str, values: Any) -> None:
        self._ensure_open()
        self._ensure_idle()
        if isinstance(values, (list, tuple)):
            lane_values = list(values)
            if len(lane_values) != self.num_envs:
                raise ValueError("attribute values length must equal num_envs")
        else:
            lane_values = [values] * self.num_envs

        if name == "reward_scale":
            try:
                lane_values = [float(value) for value in lane_values]
            except (TypeError, ValueError) as error:
                raise ValueError("reward_scale values must be finite numbers") from error
            if any(not math.isfinite(value) for value in lane_values):
                raise ValueError("reward_scale values must be finite numbers")
            self._reward_scales = lane_values
            return
        if name == "reward_perspective":
            if any(
                not isinstance(value, str) or value not in {"actor", "attacker", "defender", "none"}
                for value in lane_values
            ):
                raise ValueError("reward_perspective values must be actor, attacker, defender, or none")
            self._reward_perspectives = lane_values
            return
        if name == "max_episode_steps":
            normalized_limits = []
            for value in lane_values:
                if value is not None and (
                    not isinstance(value, (int, np.integer))
                    or isinstance(value, (bool, np.bool_))
                    or value < 1
                ):
                    raise ValueError("max_episode_steps values must be positive integers or None")
                normalized_limits.append(None if value is None else int(value))
            has_unlimited = any(value is None for value in normalized_limits)
            has_limited = any(value is not None for value in normalized_limits)
            if has_unlimited and has_limited:
                raise ValueError("all lanes must either use an episode limit or disable it")
            self._episode_limits = normalized_limits
            self._refresh_observation_spaces()
            return
        raise AttributeError(f"battle lanes do not expose a writable attribute {name!r}")

    def clone_lane(self, lane: int):
        self._ensure_open()
        self._ensure_idle()
        from .env import BattleGymEnv

        clone = BattleGymEnv(
            config=self._configs[lane],
            seed=self._episode_seeds[lane],
            include_lossless_bonus_data=self.include_lossless_bonus_data,
            include_persistent_script_state=self.include_persistent_script_state,
            include_bonus_details=self.include_bonus_details,
            include_shared_bonus_source_graph=self.include_shared_bonus_source_graph,
            max_episode_steps=self._episode_limits[lane],
            reward_perspective=self._reward_perspectives[lane],
            reward_scale=self._reward_scales[lane],
            include_native_state_payloads=self.include_native_state_payloads,
            include_deterministic_rng_state=self.include_deterministic_rng_state,
            action_encoding="native" if self.include_legal_actions_in_info else "index",
            include_legal_actions_in_info=self.include_legal_actions_in_info,
        )
        clone.restore(self.snapshot(lane))
        return clone

    def close(self) -> None:
        if getattr(self, "closed", True):
            return
        if self._step_executor is not None:
            self._step_executor.shutdown(wait=True, cancel_futures=False)
            self._step_executor = None
            self._pending_operation = None
            self._pending_operation_kind = None
        if getattr(self, "_native", None) is not None:
            self._native = None
        super().close()
