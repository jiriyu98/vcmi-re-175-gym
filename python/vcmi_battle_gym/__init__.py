"""Gymnasium bindings for the VCMI 1.7.5 battle engine."""

from ._core import (
    ARTIFACT_BACKPACK_START,
    ARTIFACT_FIRST_AVAILABLE,
    ArtifactConfig,
    HeroConfig,
    ObstacleOverride,
    ScenarioConfig,
    SiegeConfig,
    SideConfig,
    StackConfig,
    list_artifact_slots,
    list_catalog,
    list_town_buildings,
)
from .env import BattleGymEnv
from .vector_env import BattleGymVectorEnv
from gymnasium.envs.registration import register, registry


_ENV_ID = "VCMI-Battle-v1"
if _ENV_ID not in registry:
    register(
        id=_ENV_ID,
        entry_point="vcmi_battle_gym.env:BattleGymEnv",
        vector_entry_point="vcmi_battle_gym.vector_env:BattleGymVectorEnv",
    )

__all__ = [
    "BattleGymEnv",
    "BattleGymVectorEnv",
    "ARTIFACT_BACKPACK_START",
    "ARTIFACT_FIRST_AVAILABLE",
    "ArtifactConfig",
    "HeroConfig",
    "ObstacleOverride",
    "ScenarioConfig",
    "SiegeConfig",
    "SideConfig",
    "StackConfig",
    "list_artifact_slots",
    "list_catalog",
    "list_town_buildings",
]
