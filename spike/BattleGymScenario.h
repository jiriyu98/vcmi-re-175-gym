#pragma once

#include "lib/GameConstants.h"
#include "lib/constants/EntityIdentifiers.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

/// One native VCMI creature stack requested by a battle scenario.
struct BattleGymStackConfig
{
	int32_t creatureId = 0;
	int32_t count = 0;
	/// VCMI army slot; -1 assigns this stack its index in the configured vector.
	int32_t slot = -1;
};

/// One VCMI artifact with optional exact hero slot and starting charges.
/// position defaults to ArtifactPosition::FIRST_AVAILABLE; charges=-1 keeps VCMI defaults.
struct BattleGymArtifactConfig
{
	int32_t artifactId = 0;
	int32_t position = ArtifactPosition::FIRST_AVAILABLE;
	int32_t charges = -1;
};

/// The hero data that participates in battle rules for one side.
struct BattleGymHeroConfig
{
	bool included = true;
	/// VCMI hero entity ID; -1 keeps the fixture map's default hero type.
	int32_t heroTypeId = -1;
	int32_t tacticsSkill = 0;
	/// Each value is -1 to preserve VCMI's fixture default or nonnegative to override it.
	std::array<int32_t, 4> primarySkills{{-1, -1, -1, -1}};
	std::vector<std::pair<int32_t, int32_t>> secondarySkills;
	/// Remove every artifact from the generated map hero before applying this loadout.
	bool clearStartingArtifacts = false;
	std::vector<int32_t> artifacts;
	std::vector<BattleGymArtifactConfig> artifactLoadout;
	bool spellbook = false;
	std::vector<int32_t> spells;
	int32_t mana = -1;
	bool fullMana = false;
	std::vector<int32_t> manuallyControlledCreatures;
};

/// Contents of one VCMI army plus the hero associated with that battle side.
struct BattleGymSideConfig
{
	std::vector<BattleGymStackConfig> army;
	BattleGymHeroConfig hero;
	/// VCMI EArmyFormation value: 0 is loose, 1 is tight.
	int32_t formation = 0;
	/// Initial VCMI resources in GameResID order; -1 keeps the map default.
	std::array<int32_t, GameConstants::RESOURCE_QUANTITY> resources{{-1, -1, -1, -1, -1, -1, -1}};
};

struct BattleGymSiegeConfig
{
	bool enabled = false;
	bool fort = false;
	bool citadel = false;
	bool castle = false;
	/// VCMI faction/town entity ID; -1 keeps the built-in Castle fixture.
	int32_t townFactionId = -1;
	/// Native building IDs from the selected VCMI town's building catalog.
	std::vector<int32_t> buildingIds;
};

/// One static VCMI obstacle placed at a chosen battle hex. Absolute obstacle
/// positions are authored by the VCMI obstacle catalog and use position -1.
struct BattleGymObstacleOverride
{
	int32_t obstacleId = 0;
	int32_t position = -1;
};

/// Scenario input for reset. Creature, spell, and skill numbers are VCMI 1.7.5
/// entity IDs; unspecified army slots map to the stack's vector index.
struct BattleGymScenarioConfig
{
	BattleGymSideConfig attacker;
	BattleGymSideConfig defender;
	BattleGymSiegeConfig siege;
	/// Unset keeps VCMI's seeded static obstacle generation; an empty list clears
	/// generated static obstacles while retaining native siege moats and spell obstacles.
	std::optional<std::vector<BattleGymObstacleOverride>> obstacleOverrides;
	/// VCMI terrain entity ID used by the generated in-memory battle map.
	int32_t terrainId = 0;
	/// Optional VCMI battlefield entity ID. -1 delegates selection to VCMI.
	int32_t battlefieldId = -1;
	/// Key from VCMI's COMBAT_LAYOUTS settings; default uses the ordinary battle layout.
	std::string layoutName = "default";

	uint64_t compatibilityFingerprint() const
	{
		uint64_t hash = 14695981039346656037ull;
		auto add = [&hash](const auto & value)
		{
			using Value = std::remove_cvref_t<decltype(value)>;
			const auto * bytes = reinterpret_cast<const uint8_t *>(&value);
			for(size_t i = 0; i < sizeof(Value); ++i)
			{
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		};
		auto addVector = [&add](const auto & values)
		{
			const uint64_t size = values.size();
			add(size);
			for(const auto & value : values)
				add(value);
		};
		auto addString = [&add](const std::string & value)
		{
			const uint64_t size = value.size();
			add(size);
			for(const unsigned char character : value)
				add(character);
		};
		auto addHero = [&add, &addVector](const BattleGymHeroConfig & hero)
		{
			add(hero.included);
			add(hero.heroTypeId);
			add(hero.tacticsSkill);
			for(const auto skill : hero.primarySkills)
				add(skill);
			const uint64_t secondaryCount = hero.secondarySkills.size();
			add(secondaryCount);
			for(const auto & [skill, level] : hero.secondarySkills)
			{
				add(skill);
				add(level);
			}
			add(hero.clearStartingArtifacts);
			addVector(hero.artifacts);
			const uint64_t artifactLoadoutSize = hero.artifactLoadout.size();
			add(artifactLoadoutSize);
			for(const auto & artifact : hero.artifactLoadout)
			{
				add(artifact.artifactId);
				add(artifact.position);
				add(artifact.charges);
			}
			add(hero.spellbook);
			addVector(hero.spells);
			add(hero.mana);
			add(hero.fullMana);
			addVector(hero.manuallyControlledCreatures);
		};
		auto addSide = [&add, &addHero](const BattleGymSideConfig & side)
		{
			const uint64_t armySize = side.army.size();
			add(armySize);
			for(const auto & stack : side.army)
			{
				add(stack.creatureId);
				add(stack.count);
				add(stack.slot);
			}
			addHero(side.hero);
			add(side.formation);
			for(const auto resource : side.resources)
				add(resource);
		};

		addSide(attacker);
		addSide(defender);
		add(siege.enabled);
		add(siege.fort);
		add(siege.citadel);
		add(siege.castle);
		add(siege.townFactionId);
		addVector(siege.buildingIds);
		add(obstacleOverrides.has_value());
		if(obstacleOverrides)
		{
			const uint64_t obstacleCount = obstacleOverrides->size();
			add(obstacleCount);
			for(const auto & obstacle : *obstacleOverrides)
			{
				add(obstacle.obstacleId);
				add(obstacle.position);
			}
		}
		add(terrainId);
		add(battlefieldId);
		addString(layoutName);
		return hash;
	}

	uint64_t compatibilityFingerprint(uint64_t seed) const
	{
		uint64_t hash = 14695981039346656037ull;
		const uint64_t scenario = compatibilityFingerprint();
		for(const uint64_t value : {scenario, seed})
		{
			const auto * bytes = reinterpret_cast<const uint8_t *>(&value);
			for(size_t i = 0; i < sizeof(value); ++i)
			{
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		}
		return hash;
	}

	static BattleGymScenarioConfig defaultFixture()
	{
		BattleGymScenarioConfig result;
		for(int32_t slot = 0; slot < GameConstants::ARMY_SIZE; ++slot)
		{
			result.attacker.army.push_back({slot, 100});
			result.defender.army.push_back({slot, 100});
		}
		result.attacker.hero.tacticsSkill = 2;
		return result;
	}
};
