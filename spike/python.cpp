#include "StdInc.h"

#include "BattleGymRuntime.h"
#include "BattleSnapshot.h"
#include "BattleGymVectorEnvironment.h"

#include "lib/BattleFieldHandler.h"
#include "lib/CCreatureHandler.h"
#include "lib/CSkillHandler.h"
#include "lib/ObstacleHandler.h"
#include "lib/TerrainHandler.h"
#include <vcmi/Entity.h>
#include "lib/entities/building/CBuilding.h"
#include "lib/entities/artifact/CArtHandler.h"
#include "lib/entities/hero/CHeroHandler.h"
#include "lib/entities/faction/CFaction.h"
#include "lib/entities/faction/CTown.h"
#include "lib/entities/faction/CTownHandler.h"
#include "lib/constants/StringConstants.h"
#include "lib/spells/CSpellHandler.h"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <mutex>

namespace py = pybind11;

template<typename Handler, typename MetadataFn>
static py::list entityCatalog(const Handler & handler, MetadataFn addMetadata)
{
	py::list result;
	for(size_t id = 0; id < handler.objects.size(); ++id)
	{
		const auto & entity = handler.objects[id];
		if(!entity)
			continue;
		const Entity & base = *entity;
		py::dict item;
		item["id"] = id;
		item["key"] = base.getJsonKey();
		item["scope"] = base.getModScope();
		item["name"] = base.getNameTranslated();
		addMetadata(item, *entity);
		result.append(std::move(item));
	}
	return result;
}

template<typename Handler>
static py::list entityCatalog(const Handler & handler)
{
	return entityCatalog(handler, [](py::dict &, const auto &) {});
}

static py::list listCatalog(const std::string & kind)
{
	auto & library = initializeBattleGymContent();
	if(kind == "creatures")
		return entityCatalog(*library.creh);
	if(kind == "heroes")
		return entityCatalog(*library.heroh);
	if(kind == "secondary_skills")
		return entityCatalog(*library.skillh);
	if(kind == "artifacts")
		return entityCatalog(*library.arth, [](py::dict & item, const auto & artifact)
		{
			py::list heroSlots;
			const auto & possibleSlots = artifact.getPossibleSlots();
			const auto heroSlotSet = possibleSlots.find(ArtBearer::HERO);
			if(heroSlotSet != possibleSlots.end())
				for(const auto slot : heroSlotSet->second)
					heroSlots.append(slot.getNum());
			item["hero_slots"] = std::move(heroSlots);
			item["hero_equipment_equipable"] = heroSlotSet != possibleSlots.end() && !heroSlotSet->second.empty();
			item["hero_backpack_equipable"] = !artifact.isBig();
			item["charged"] = artifact.isCharged();
			item["combined"] = artifact.isCombined();
			item["scroll"] = artifact.isScroll();
			item["war_machine_creature_id"] = artifact.getWarMachine().getNum();
		});
	if(kind == "town_factions")
		return entityCatalog(*library.townh, [](py::dict & item, const auto & faction)
		{
			item["has_town"] = static_cast<bool>(faction.town);
		});
	if(kind == "terrains")
		return entityCatalog(*library.terrainTypeHandler, [](py::dict & item, const auto & terrain)
		{
			item["water"] = terrain.isWater();
			item["rock"] = terrain.isRock();
		});
	if(kind == "battlefields")
		return entityCatalog(*library.battlefieldsHandler, [](py::dict & item, const auto & battlefield)
		{
			item["special"] = battlefield.isSpecial;
		});
	if(kind == "obstacles")
		return entityCatalog(*library.obstacleHandler, [](py::dict & item, const auto & obstacle)
		{
			item["absolute"] = obstacle.isAbsoluteObstacle;
			py::list terrains;
			for(const auto terrain : obstacle.allowedTerrains)
				terrains.append(terrain.getNum());
			item["allowed_terrains"] = std::move(terrains);
			item["allowed_special_battlefields"] = obstacle.allowedSpecialBfields;
		});
	if(kind == "spells")
		return entityCatalog(*library.spellh, [](py::dict & item, const auto & spell)
		{
			item["level"] = spell.getLevel();
			item["combat"] = spell.isCombat();
			item["adventure"] = spell.isAdventure();
			item["special"] = spell.isSpecial();
			item["creature_ability"] = spell.isCreatureAbility();
		});
	throw std::invalid_argument("Unknown VCMI catalog kind; expected creatures, heroes, spells, "
		"secondary_skills, artifacts, town_factions, terrains, battlefields, or obstacles");
}

static py::list listTownBuildings(int32_t factionID)
{
	auto & library = initializeBattleGymContent();
	if(factionID == -1)
		factionID = FactionID::CASTLE.getNum();
	if(factionID < 0 || factionID >= static_cast<int32_t>(library.townh->objects.size()))
		throw std::invalid_argument("Unknown VCMI town faction ID");
	const auto & faction = library.townh->objects[factionID];
	if(!faction || !faction->town)
		throw std::invalid_argument("VCMI faction does not have a town");
	py::list result;
	for(const auto & [buildingID, building] : faction->town->buildings)
	{
		py::dict item;
		item["id"] = buildingID.getNum();
		item["key"] = building->getJsonKey();
		result.append(std::move(item));
	}
	return result;
}

static py::list listArtifactSlots()
{
	py::list result;
	for(size_t slot = 0; slot < NArtifactPosition::namesHero.size(); ++slot)
	{
		py::dict item;
		item["id"] = slot;
		item["key"] = NArtifactPosition::namesHero[slot];
		result.append(std::move(item));
	}
	return result;
}

template<typename T, size_t N>
static py::array_t<int64_t> numericArrayToPython(const std::array<T, N> & values)
{
	py::array_t<int64_t> result(static_cast<py::ssize_t>(N));
	int64_t * output = result.mutable_data();
	for(size_t index = 0; index < N; ++index)
		output[index] = static_cast<int64_t>(values[index]);
	return result;
}

static py::array_t<int64_t> numericVectorToPython(const std::vector<int32_t> & values)
{
	py::array_t<int64_t> result(static_cast<py::ssize_t>(values.size()));
	int64_t * output = result.mutable_data();
	for(size_t index = 0; index < values.size(); ++index)
		output[index] = values[index];
	return result;
}

template<typename T, size_t Rows, size_t Columns>
static py::array_t<int64_t> numericMatrixToPython(const std::array<std::array<T, Columns>, Rows> & values)
{
	py::array_t<int64_t> result({static_cast<py::ssize_t>(Rows), static_cast<py::ssize_t>(Columns)});
	auto output = result.template mutable_unchecked<2>();
	for(size_t row = 0; row < Rows; ++row)
		for(size_t column = 0; column < Columns; ++column)
			output(static_cast<py::ssize_t>(row), static_cast<py::ssize_t>(column)) =
				static_cast<int64_t>(values[row][column]);
	return result;
}

template<size_t N>
static py::array_t<int8_t> binaryArrayToPython(const std::array<bool, N> & values)
{
	py::array_t<int8_t> result(static_cast<py::ssize_t>(N));
	int8_t * output = result.mutable_data();
	for(size_t index = 0; index < N; ++index)
		output[index] = static_cast<int8_t>(values[index]);
	return result;
}

static py::dict bonusesToPython(const std::vector<BattleGymUnitObservation::EffectiveBonus> & bonuses)
{
	py::array_t<int64_t> stats({static_cast<py::ssize_t>(bonuses.size()), static_cast<py::ssize_t>(16)});
	auto statsView = stats.mutable_unchecked<2>();
	py::list details;
	for(size_t row = 0; row < bonuses.size(); ++row)
	{
		const auto & bonus = bonuses[row];
		for(size_t column = 0; column < bonus.stats.size(); ++column)
			statsView(static_cast<py::ssize_t>(row), static_cast<py::ssize_t>(column)) = bonus.stats[column];
		details.append(*bonus.details);
	}
	py::dict result;
	result["stats"] = std::move(stats);
	result["details"] = std::move(details);
	return result;
}

static py::array_t<uint8_t> bytesToPython(const std::vector<uint8_t> & bytes)
{
	py::array_t<uint8_t> result(static_cast<py::ssize_t>(bytes.size()));
	if(!bytes.empty())
		std::copy(bytes.begin(), bytes.end(), result.mutable_data());
	return result;
}

static py::dict unitToPython(const BattleGymUnitObservation & unit, bool includeLosslessBonusData,
	bool includeSharedBonusSourceGraph)
{
	py::dict result;
	const std::array<int64_t, 20> stats{
		unit.id, unit.creatureId, unit.owner, unit.side, unit.position, unit.count, unit.firstHP,
		unit.totalHealth, unit.shots, unit.totalShots, unit.casts, unit.speed, unit.attack, unit.defense,
		unit.alive, unit.doubleWide, unit.defending, unit.waiting, unit.waitedThisTurn, unit.cloned};
	result["stats"] = numericArrayToPython(stats);
	result["controller"] = unit.controller;
	result["slot"] = unit.slot;
	result["initial_position"] = unit.initialPosition;
	result["has_base_stack"] = unit.hasBaseStack;
	result["stack_level"] = unit.stackLevel;
	result["morale"] = unit.morale;
	result["luck"] = unit.luck;
	result["combat_stats"] = numericArrayToPython(unit.combatStats);
	result["runtime_counters"] = numericArrayToPython(unit.runtimeCounters);
	result["capabilities"] = binaryArrayToPython(unit.capabilities);
	result["runtime_flags"] = binaryArrayToPython(unit.runtimeFlags);
	result["clone_id"] = unit.cloneId;
	result["active_spells"] = unit.activeSpells;
	py::list activeSpellEffectStats;
	for(const auto & stats : unit.activeSpellEffectStats)
		activeSpellEffectStats.append(numericArrayToPython(stats));
	result["active_spell_effect_stats"] = std::move(activeSpellEffectStats);
	py::list spellEffects;
	for(const auto & effect : unit.activeSpellEffects)
	{
		py::dict item;
		item["stats"] = numericArrayToPython(effect.stats);
		item["subtype"] = effect.subtype;
		item["stacking"] = effect.stacking;
		spellEffects.append(std::move(item));
	}
	result["active_spell_effects"] = std::move(spellEffects);
	py::dict effectiveBonuses = bonusesToPython(unit.effectiveBonuses);
	if(includeLosslessBonusData)
	{
		effectiveBonuses["serialized"] = bytesToPython(unit.effectiveBonusSerialized);
		if(!includeSharedBonusSourceGraph)
			effectiveBonuses["source_graph_serialized"] = bytesToPython(unit.sourceBonusGraphSerialized);
	}
	result["effective_bonuses"] = std::move(effectiveBonuses);
	return result;
}

static py::dict obstacleToPython(const BattleGymObstacleObservation & obstacle)
{
	py::dict result;
	const std::array<int64_t, 4> stats{obstacle.id, obstacle.type, obstacle.obstacleType, obstacle.position};
	result["stats"] = numericArrayToPython(stats);
	result["spell_created"] = obstacle.spellCreated;
	result["spell_state"] = numericArrayToPython(obstacle.spellState);
	result["affected_hexes"] = obstacle.affectedHexes;
	return result;
}

static py::dict observationToPython(const BattleGymObservation & observation, bool includeLosslessBonusData,
	bool includePersistentScriptState, bool includeSharedBonusSourceGraph = false,
	bool includeDeterministicRngState = false)
{
	py::dict result;
	result["battle_id"] = observation.battleId;
	result["round"] = observation.round;
	result["current_player"] = observation.currentPlayer;
	result["current_side"] = observation.currentSide;
	result["active_stack_id"] = observation.activeStackId;
	result["pending_creature_spell_stack"] = observation.pendingCreatureSpellStack;
	result["pending_creature_spell"] = observation.pendingCreatureSpell;
	result["winner"] = observation.winner;
	result["tactics_distance"] = observation.tacticsDistance;
	result["tactics_side"] = observation.tacticsSide;
	result["battlefield"] = observation.battlefield;
	result["terrain"] = observation.terrain;
	result["town_faction_id"] = observation.townFactionId;
	result["town_id"] = observation.townId;
	result["battle_location"] = numericArrayToPython(observation.battleLocation);
	result["replay_allowed"] = observation.replayAllowed;
	result["side_player_colors"] = numericArrayToPython(observation.sidePlayerColors);
	result["side_hero_object_ids"] = numericArrayToPython(observation.sideHeroObjectIds);
	result["side_army_object_ids"] = numericArrayToPython(observation.sideArmyObjectIds);
	result["layout_unit_positions"] = numericMatrixToPython(observation.layoutUnitPositions);
	result["layout_war_machine_positions"] = numericMatrixToPython(observation.layoutWarMachinePositions);
	result["layout_commander_positions"] = numericArrayToPython(observation.layoutCommanderPositions);
	result["layout_flags"] = binaryArrayToPython(observation.layoutFlags);
	result["gate_state"] = observation.gateState;
	result["wall_states"] = numericArrayToPython(observation.wallStates);
	result["walls_health"] = observation.wallsHealth;
	result["citadel_health"] = observation.citadelHealth;
	result["upper_tower_health"] = observation.upperTowerHealth;
	result["lower_tower_health"] = observation.lowerTowerHealth;
	result["has_moat"] = observation.hasMoat;
	result["siege_tower_damage_ranges"] = numericArrayToPython(observation.siegeTowerDamageRanges);
	result["town_buildings"] = observation.townBuildings;
	result["hero_ids"] = numericArrayToPython(observation.heroIds);
	result["hero_type_ids"] = numericArrayToPython(observation.heroTypeIds);
	result["hero_primary_skills"] = numericMatrixToPython(observation.heroPrimarySkills);
	result["hero_secondary_skills"] = observation.heroSecondarySkills;
	result["hero_morale"] = numericArrayToPython(observation.heroMorale);
	result["hero_luck"] = numericArrayToPython(observation.heroLuck);
	result["hero_mana"] = observation.heroMana;
	result["side_state"] = numericMatrixToPython(observation.sideState);
	result["used_spells"] = observation.usedSpells;
	py::dict battleEffectiveBonuses = bonusesToPython(observation.battleEffectiveBonuses);
	if(includeLosslessBonusData)
	{
		battleEffectiveBonuses["serialized"] = bytesToPython(observation.battleEffectiveBonusSerialized);
		if(!includeSharedBonusSourceGraph)
			battleEffectiveBonuses["source_graph_serialized"] = bytesToPython(observation.battleSourceBonusGraphSerialized);
	}
	result["battle_effective_bonuses"] = std::move(battleEffectiveBonuses);
	py::list armyEffectiveBonuses;
	for(size_t side = 0; side < observation.armyEffectiveBonuses.size(); ++side)
	{
		py::dict bonuses = bonusesToPython(observation.armyEffectiveBonuses[side]);
		if(includeLosslessBonusData)
		{
			bonuses["serialized"] = bytesToPython(observation.armyEffectiveBonusSerialized[side]);
			if(!includeSharedBonusSourceGraph)
				bonuses["source_graph_serialized"] = bytesToPython(observation.armySourceBonusGraphSerialized[side]);
		}
		armyEffectiveBonuses.append(std::move(bonuses));
	}
	result["army_effective_bonuses"] = std::move(armyEffectiveBonuses);
	py::list heroEffectiveBonuses;
	for(size_t side = 0; side < observation.heroEffectiveBonuses.size(); ++side)
	{
		py::dict bonuses = bonusesToPython(observation.heroEffectiveBonuses[side]);
		if(includeLosslessBonusData)
		{
			bonuses["serialized"] = bytesToPython(observation.heroEffectiveBonusSerialized[side]);
			if(!includeSharedBonusSourceGraph)
				bonuses["source_graph_serialized"] = bytesToPython(observation.heroSourceBonusGraphSerialized[side]);
		}
		heroEffectiveBonuses.append(std::move(bonuses));
	}
	result["hero_effective_bonuses"] = std::move(heroEffectiveBonuses);
	result["player_gold"] = observation.playerGold;
	result["player_resources"] = numericMatrixToPython(observation.playerResources);
	result["hero_spells"] = observation.heroSpells;
	result["hero_artifacts"] = observation.heroArtifacts;
	if(includePersistentScriptState)
		result["persistent_script_state"] = bytesToPython(observation.persistentScriptStateSerialized);
	if(includeDeterministicRngState)
		result["deterministic_rng_state"] = bytesToPython(observation.deterministicRngStateSerialized);
	if(includeSharedBonusSourceGraph)
	{
		result["bonus_source_graph_bundle"] = bytesToPython(observation.bonusSourceGraphBundleSerialized);
		result["bonus_source_graph_roots"] = numericVectorToPython(observation.bonusSourceGraphRoots);
	}
	py::list units;
	for(const auto & unit : observation.units)
		units.append(unitToPython(unit, includeLosslessBonusData, includeSharedBonusSourceGraph));
	result["units"] = std::move(units);
	py::list obstacles;
	for(const auto & obstacle : observation.obstacles)
		obstacles.append(obstacleToPython(obstacle));
	result["obstacles"] = std::move(obstacles);
	const std::array<int64_t, 17> state{
		observation.battleId, observation.round, observation.currentPlayer, observation.currentSide,
		observation.activeStackId, observation.winner, observation.tacticsDistance, observation.tacticsSide,
		observation.battlefield, observation.terrain, observation.townFactionId,
		observation.gateState, observation.wallsHealth, observation.citadelHealth,
		observation.upperTowerHealth, observation.lowerTowerHealth, observation.hasMoat};
	result["state"] = numericArrayToPython(state);
	std::array<std::array<int64_t, 3>, 2> heroes{};
	for(size_t side = 0; side < heroes.size(); ++side)
		heroes[side] = {observation.heroIds[side], observation.heroMana[side], observation.playerGold[side]};
	result["heroes"] = numericMatrixToPython(heroes);
	return result;
}

template<typename T>
static py::array_t<int64_t> numericScalarToPython(T value)
{
	py::array_t<int64_t> result(py::array::ShapeContainer{});
	*result.mutable_data() = static_cast<int64_t>(value);
	return result;
}

template<typename T>
static py::tuple scalarVectorToPython(const std::vector<T> & values)
{
	py::tuple result(static_cast<py::ssize_t>(values.size()));
	for(size_t index = 0; index < values.size(); ++index)
		result[index] = numericScalarToPython(values[index]);
	return result;
}

template<typename T, size_t N>
static py::tuple scalarVectorArrayToPython(const std::array<std::vector<T>, N> & values)
{
	py::tuple result(static_cast<py::ssize_t>(N));
	for(size_t side = 0; side < N; ++side)
		result[side] = scalarVectorToPython(values[side]);
	return result;
}

template<typename T, size_t N>
static py::tuple numericArrayVectorToPython(const std::vector<std::array<T, N>> & values)
{
	py::tuple result(static_cast<py::ssize_t>(values.size()));
	for(size_t index = 0; index < values.size(); ++index)
		result[index] = numericArrayToPython(values[index]);
	return result;
}

template<typename T, size_t N, size_t M>
static py::tuple numericArrayVectorArrayToPython(const std::array<std::vector<std::array<T, M>>, N> & values)
{
	py::tuple result(static_cast<py::ssize_t>(N));
	for(size_t side = 0; side < N; ++side)
		result[side] = numericArrayVectorToPython(values[side]);
	return result;
}

static py::tuple effectiveBonusDetailsToPython(const std::vector<BattleGymUnitObservation::EffectiveBonus> & bonuses)
{
	py::tuple result(static_cast<py::ssize_t>(bonuses.size()));
	for(size_t index = 0; index < bonuses.size(); ++index)
	{
		py::tuple details(static_cast<py::ssize_t>(bonuses[index].details->size()));
		for(size_t field = 0; field < bonuses[index].details->size(); ++field)
			details[field] = (*bonuses[index].details)[field];
		result[index] = std::move(details);
	}
	return result;
}

static py::dict effectiveBonusesToGymPython(const std::vector<BattleGymUnitObservation::EffectiveBonus> & bonuses,
	const std::vector<uint8_t> & serialized, const std::vector<uint8_t> & sourceGraph,
	bool includeLosslessBonusData, bool includeSharedBonusSourceGraph)
{
	py::array_t<int64_t> stats({static_cast<py::ssize_t>(bonuses.size()), static_cast<py::ssize_t>(16)});
	auto statsView = stats.mutable_unchecked<2>();
	for(size_t row = 0; row < bonuses.size(); ++row)
		for(size_t column = 0; column < bonuses[row].stats.size(); ++column)
			statsView(static_cast<py::ssize_t>(row), static_cast<py::ssize_t>(column)) = bonuses[row].stats[column];
	py::dict result;
	result["stats"] = std::move(stats);
	result["details"] = effectiveBonusDetailsToPython(bonuses);
	if(includeLosslessBonusData)
	{
		result["serialized"] = bytesToPython(serialized);
		if(!includeSharedBonusSourceGraph)
			result["source_graph_serialized"] = bytesToPython(sourceGraph);
	}
	return result;
}

static py::dict unitToGymPython(const BattleGymUnitObservation & unit, bool includeLosslessBonusData,
	bool includeSharedBonusSourceGraph)
{
	const std::array<int64_t, 20> stats{
		unit.id, unit.creatureId, unit.owner, unit.side, unit.position, unit.count, unit.firstHP,
		unit.totalHealth, unit.shots, unit.totalShots, unit.casts, unit.speed, unit.attack, unit.defense,
		unit.alive, unit.doubleWide, unit.defending, unit.waiting, unit.waitedThisTurn, unit.cloned};
	py::dict result;
	result["stats"] = numericArrayToPython(stats);
	result["controller"] = numericScalarToPython(unit.controller);
	result["slot"] = numericScalarToPython(unit.slot);
	result["initial_position"] = numericScalarToPython(unit.initialPosition);
	result["has_base_stack"] = static_cast<int>(unit.hasBaseStack);
	result["stack_level"] = numericScalarToPython(unit.stackLevel);
	result["morale"] = numericScalarToPython(unit.morale);
	result["luck"] = numericScalarToPython(unit.luck);
	result["combat_stats"] = numericArrayToPython(unit.combatStats);
	result["runtime_counters"] = numericArrayToPython(unit.runtimeCounters);
	result["capabilities"] = binaryArrayToPython(unit.capabilities);
	result["runtime_flags"] = binaryArrayToPython(unit.runtimeFlags);
	result["clone_id"] = numericScalarToPython(unit.cloneId);
	result["active_spells"] = scalarVectorToPython(unit.activeSpells);
	py::tuple activeSpellEffectStats(static_cast<py::ssize_t>(unit.activeSpellEffectStats.size()));
	for(size_t index = 0; index < unit.activeSpellEffectStats.size(); ++index)
		activeSpellEffectStats[index] = numericArrayToPython(unit.activeSpellEffectStats[index]);
	result["active_spell_effect_stats"] = std::move(activeSpellEffectStats);
	py::tuple effects(static_cast<py::ssize_t>(unit.activeSpellEffects.size()));
	for(size_t index = 0; index < unit.activeSpellEffects.size(); ++index)
	{
		const auto & effect = unit.activeSpellEffects[index];
		py::dict item;
		item["stats"] = numericArrayToPython(effect.stats);
		item["subtype"] = effect.subtype;
		item["stacking"] = effect.stacking;
		effects[index] = std::move(item);
	}
	result["active_spell_effects"] = std::move(effects);
	result["effective_bonuses"] = effectiveBonusesToGymPython(unit.effectiveBonuses,
		unit.effectiveBonusSerialized, unit.sourceBonusGraphSerialized,
		includeLosslessBonusData, includeSharedBonusSourceGraph);
	return result;
}

static py::dict obstacleToGymPython(const BattleGymObstacleObservation & obstacle)
{
	const std::array<int64_t, 4> stats{obstacle.id, obstacle.type, obstacle.obstacleType, obstacle.position};
	py::dict result;
	result["stats"] = numericArrayToPython(stats);
	result["spell_created"] = static_cast<int>(obstacle.spellCreated);
	result["spell_state"] = numericArrayToPython(obstacle.spellState);
	result["affected_hexes"] = scalarVectorToPython(obstacle.affectedHexes);
	return result;
}

/// Build the public Gymnasium observation directly from the native record,
/// avoiding an intermediate raw-Python tree and a second Python formatting pass.
static py::dict observationToGymPython(const BattleGymObservation & observation,
	bool includeLosslessBonusData, bool includePersistentScriptState,
	bool includeSharedBonusSourceGraph, size_t legalActionCount,
	bool includeDeterministicRngState = false)
{
	py::dict result;
	const std::array<int64_t, 17> state{
		observation.battleId, observation.round, observation.currentPlayer, observation.currentSide,
		observation.activeStackId, observation.winner, observation.tacticsDistance, observation.tacticsSide,
		observation.battlefield, observation.terrain, observation.townFactionId,
		observation.gateState, observation.wallsHealth, observation.citadelHealth,
		observation.upperTowerHealth, observation.lowerTowerHealth, observation.hasMoat};
	result["state"] = numericArrayToPython(state);
	result["pending_creature_spell_stack"] = numericScalarToPython(observation.pendingCreatureSpellStack);
	result["pending_creature_spell"] = numericScalarToPython(observation.pendingCreatureSpell);
	result["battle_location"] = numericArrayToPython(observation.battleLocation);
	result["town_id"] = numericScalarToPython(observation.townId);
	result["replay_allowed"] = static_cast<int>(observation.replayAllowed);
	result["side_player_colors"] = numericArrayToPython(observation.sidePlayerColors);
	result["side_hero_object_ids"] = numericArrayToPython(observation.sideHeroObjectIds);
	result["side_army_object_ids"] = numericArrayToPython(observation.sideArmyObjectIds);
	result["layout_unit_positions"] = numericMatrixToPython(observation.layoutUnitPositions);
	result["layout_war_machine_positions"] = numericMatrixToPython(observation.layoutWarMachinePositions);
	result["layout_commander_positions"] = numericArrayToPython(observation.layoutCommanderPositions);
	result["layout_flags"] = binaryArrayToPython(observation.layoutFlags);
	result["walls"] = numericArrayToPython(observation.wallStates);
	result["siege_tower_damage_ranges"] = numericArrayToPython(observation.siegeTowerDamageRanges);
	result["town_buildings"] = scalarVectorToPython(observation.townBuildings);
	std::array<std::array<int64_t, 3>, 2> heroes{};
	for(size_t side = 0; side < heroes.size(); ++side)
		heroes[side] = {observation.heroIds[side], observation.heroMana[side], observation.playerGold[side]};
	result["heroes"] = numericMatrixToPython(heroes);
	result["hero_types"] = numericArrayToPython(observation.heroTypeIds);
	result["hero_primary_skills"] = numericMatrixToPython(observation.heroPrimarySkills);
	result["hero_secondary_skills"] = numericArrayVectorArrayToPython(observation.heroSecondarySkills);
	result["hero_morale"] = numericArrayToPython(observation.heroMorale);
	result["hero_luck"] = numericArrayToPython(observation.heroLuck);
	result["side_state"] = numericMatrixToPython(observation.sideState);
	result["player_resources"] = numericMatrixToPython(observation.playerResources);
	result["used_spells"] = scalarVectorArrayToPython(observation.usedSpells);
	result["battle_effective_bonuses"] = effectiveBonusesToGymPython(observation.battleEffectiveBonuses,
		observation.battleEffectiveBonusSerialized, observation.battleSourceBonusGraphSerialized,
		includeLosslessBonusData, includeSharedBonusSourceGraph);
	py::tuple armyBonuses(observation.armyEffectiveBonuses.size());
	py::tuple heroBonuses(observation.heroEffectiveBonuses.size());
	for(size_t side = 0; side < observation.armyEffectiveBonuses.size(); ++side)
	{
		armyBonuses[side] = effectiveBonusesToGymPython(observation.armyEffectiveBonuses[side],
			observation.armyEffectiveBonusSerialized[side], observation.armySourceBonusGraphSerialized[side],
			includeLosslessBonusData, includeSharedBonusSourceGraph);
		heroBonuses[side] = effectiveBonusesToGymPython(observation.heroEffectiveBonuses[side],
			observation.heroEffectiveBonusSerialized[side], observation.heroSourceBonusGraphSerialized[side],
			includeLosslessBonusData, includeSharedBonusSourceGraph);
	}
	result["army_effective_bonuses"] = std::move(armyBonuses);
	result["hero_effective_bonuses"] = std::move(heroBonuses);
	result["hero_spells"] = scalarVectorArrayToPython(observation.heroSpells);
	result["hero_artifacts"] = numericArrayVectorArrayToPython(observation.heroArtifacts);
	if(includePersistentScriptState)
		result["persistent_script_state"] = bytesToPython(observation.persistentScriptStateSerialized);
	if(includeDeterministicRngState)
		result["deterministic_rng_state"] = bytesToPython(observation.deterministicRngStateSerialized);
	if(includeSharedBonusSourceGraph)
	{
		result["bonus_source_graph_bundle"] = bytesToPython(observation.bonusSourceGraphBundleSerialized);
		result["bonus_source_graph_roots"] = numericVectorToPython(observation.bonusSourceGraphRoots);
	}
	py::tuple units(static_cast<py::ssize_t>(observation.units.size()));
	for(size_t index = 0; index < observation.units.size(); ++index)
		units[index] = unitToGymPython(observation.units[index], includeLosslessBonusData, includeSharedBonusSourceGraph);
	result["units"] = std::move(units);
	py::tuple obstacles(static_cast<py::ssize_t>(observation.obstacles.size()));
	for(size_t index = 0; index < observation.obstacles.size(); ++index)
		obstacles[index] = obstacleToGymPython(observation.obstacles[index]);
	result["obstacles"] = std::move(obstacles);
	py::tuple actionMask(static_cast<py::ssize_t>(legalActionCount));
	for(size_t index = 0; index < legalActionCount; ++index)
		actionMask[index] = 1;
	result["action_mask"] = std::move(actionMask);
	return result;
}

static py::dict actionToPython(const BattleAction & action)
{
	py::dict result;
	result["side"] = static_cast<int>(action.side);
	result["stack_number"] = action.stackNumber;
	result["action_type"] = static_cast<int>(action.actionType);
	result["spell"] = action.spell.getNum();
	py::list targets;
	for(const auto & target : action.target)
		targets.append(py::make_tuple(target.unitValue, target.hexValue.toInt()));
	result["targets"] = std::move(targets);
	return result;
}

static BattleAction actionFromPython(const py::dict & input)
{
	auto integer = [&input](const char * key, int64_t minimum, int64_t maximum)
	{
		const int64_t value = py::cast<int64_t>(input[key]);
		if(value < minimum || value > maximum)
			throw py::value_error(std::string("BattleAction field is out of range: ") + key);
		return value;
	};
	BattleAction result;
	result.side = static_cast<BattleSide>(integer("side", INT8_MIN, INT8_MAX));
	result.stackNumber = static_cast<uint32_t>(integer("stack_number", 0, UINT32_MAX));
	result.actionType = static_cast<EActionType>(integer("action_type", INT8_MIN, INT8_MAX));
	result.spell = SpellID(static_cast<int32_t>(integer("spell", INT32_MIN, INT32_MAX)));
	const py::sequence targets = py::cast<py::sequence>(input["targets"]);
	result.target.reserve(targets.size());
	for(const py::handle targetValue : targets)
	{
		const py::sequence target = py::cast<py::sequence>(targetValue);
		if(target.size() != 2)
			throw py::value_error("BattleAction targets must be pairs of unit ID and hex ID");
		const int64_t unitID = py::cast<int64_t>(target[0]);
		const int64_t hexID = py::cast<int64_t>(target[1]);
		if(unitID < INT32_MIN || unitID > INT32_MAX || hexID < INT16_MIN || hexID > INT16_MAX)
			throw py::value_error("BattleAction target is out of range");
		BattleAction::DestinationInfo destination{};
		destination.unitValue = static_cast<int32_t>(unitID);
		destination.hexValue = BattleHex(static_cast<si16>(hexID));
		result.target.push_back(destination);
	}
	return result;
}

static void battleOutcomeToPython(py::dict & result, const BattleGymStepResult & value)
{
	result["result_type"] = value.resultType;
	py::list casualtiesBySide;
	for(const auto & side : value.casualties)
	{
		py::list casualties;
		for(const auto & [creatureID, killed] : side)
			casualties.append(py::make_tuple(creatureID, killed));
		casualtiesBySide.append(std::move(casualties));
	}
	result["casualties"] = std::move(casualtiesBySide);
	result["experience"] = numericArrayToPython(value.experience);
}

static py::dict stepResultToPython(const BattleGymStepResult & value)
{
	py::dict result;
	result["accepted"] = value.accepted;
	result["terminated"] = value.terminated;
	result["truncated"] = value.truncated;
	result["reward"] = value.reward;
	result["winner"] = value.winner;
	if(value.terminated)
		battleOutcomeToPython(result, value);
	result["current_player"] = value.currentPlayer;
	return result;
}

class PyBattleGymEnvironment final
{
public:
	struct GymStepPayload
	{
		BattleGymStepResult transition;
		std::optional<BattleGymObservation> observation;
		std::vector<BattleAction> legalActions;
		std::vector<int32_t> legalActionTypes;
		uint64_t stateHash = 0;
	};

	PyBattleGymEnvironment(BattleGymScenarioConfig config, uint64_t seed)
		: library(initializeBattleGymContent()), scenarioConfig(std::move(config)), seedValue(seed),
		  runtimeFactory([library = &this->library](const BattleGymScenarioConfig & input, uint64_t inputSeed)
		  {
			return createBattleGymRuntime(*library, input, inputSeed);
		  }), environment(std::make_unique<BattleGymEnvironment>(runtimeFactory, scenarioConfig, seedValue))
	{
	}

	py::dict reset(uint64_t seed, py::object config)
	{
		std::optional<BattleGymScenarioConfig> nextConfig;
		if(!config.is_none())
			nextConfig = config.cast<BattleGymScenarioConfig>();
		BattleGymObservation value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			if(nextConfig)
			{
				environment->reset(*nextConfig, seed);
				scenarioConfig = std::move(*nextConfig);
			}
			else
				environment->reset(seed);
			seedValue = seed;
			value = environment->observation();
		}
		return observationToPython(value, false, false);
	}

	py::dict step(size_t actionIndex)
	{
		BattleGymStepResult transition;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			transition = environment->step(actionIndex);
		}
		return stepResultToPython(transition);
	}

	py::dict stepAction(const py::dict & action)
	{
		const auto nativeAction = actionFromPython(action);
		BattleGymStepResult transition;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			transition = environment->step(nativeAction);
		}
		return stepResultToPython(transition);
	}

	py::dict stepForward(size_t actionIndex)
	{
		BattleGymStepResult transition;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			transition = environment->stepForward(actionIndex);
		}
		return stepResultToPython(transition);
	}

	py::dict stepForwardAction(const py::dict & action)
	{
		const auto nativeAction = actionFromPython(action);
		BattleGymStepResult transition;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			transition = environment->stepForward(nativeAction);
		}
		return stepResultToPython(transition);
	}

	py::dict stepGym(size_t actionIndex, bool forwardOnly, bool includeLosslessBonusData,
		bool includePersistentScriptState, bool includeBonusDetails, bool includeSharedBonusSourceGraph,
		bool includeLegalActionObjects, bool includeDeterministicRngState)
	{
		GymStepPayload payload;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			payload.transition = forwardOnly
				? environment->stepForward(actionIndex)
				: environment->step(actionIndex);
			if(payload.transition.accepted)
			{
				const auto & actions = environment->session().legalActionsView();
				payload.observation = environment->observation(includeLosslessBonusData,
					includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
					includeDeterministicRngState);
				if(includeLegalActionObjects)
					payload.legalActions = actions;
				else
				{
					payload.legalActionTypes.reserve(actions.size());
					for(const auto & action : actions)
						payload.legalActionTypes.push_back(static_cast<int32_t>(action.actionType));
				}
				payload.stateHash = environment->stateHash();
			}
		}
		return stepGymResult(payload, includeLosslessBonusData, includePersistentScriptState,
			includeBonusDetails, includeSharedBonusSourceGraph, includeLegalActionObjects,
			includeDeterministicRngState);
	}

	py::dict stepGymAction(const py::dict & action, bool forwardOnly, bool includeLosslessBonusData,
		bool includePersistentScriptState, bool includeBonusDetails, bool includeSharedBonusSourceGraph,
		bool includeLegalActionObjects, bool includeDeterministicRngState)
	{
		const auto nativeAction = actionFromPython(action);
		GymStepPayload payload;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			payload.transition = forwardOnly
				? environment->stepForward(nativeAction)
				: environment->step(nativeAction);
			if(payload.transition.accepted)
			{
				const auto & actions = environment->session().legalActionsView();
				payload.observation = environment->observation(includeLosslessBonusData,
					includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
					includeDeterministicRngState);
				if(includeLegalActionObjects)
					payload.legalActions = actions;
				else
				{
					payload.legalActionTypes.reserve(actions.size());
					for(const auto & candidate : actions)
						payload.legalActionTypes.push_back(static_cast<int32_t>(candidate.actionType));
				}
				payload.stateHash = environment->stateHash();
			}
		}
		return stepGymResult(payload, includeLosslessBonusData, includePersistentScriptState,
			includeBonusDetails, includeSharedBonusSourceGraph, includeLegalActionObjects,
			includeDeterministicRngState);
	}

	py::dict observation(bool includeLosslessBonusData = false,
		bool includePersistentScriptState = false, bool includeBonusDetails = false,
		bool includeSharedBonusSourceGraph = false, bool includeDeterministicRngState = false) const
	{
		BattleGymObservation value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			value = environment->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
		}
		return observationToPython(value, includeLosslessBonusData, includePersistentScriptState,
			includeSharedBonusSourceGraph, includeDeterministicRngState);
	}

	py::list legalActions()
	{
		std::vector<BattleAction> actions;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			actions = environment->session().legalActionsView();
		}
		py::list result;
		for(const auto & action : actions)
			result.append(actionToPython(action));
		return result;
	}

	py::array_t<int64_t> legalActionTypes()
	{
		std::vector<int32_t> types;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			const auto & actions = environment->session().legalActionsView();
			types.reserve(actions.size());
			for(const auto & action : actions)
				types.push_back(static_cast<int32_t>(action.actionType));
		}
		return numericVectorToPython(types);
	}

	BattleSnapshot snapshot(bool preserveLegalActions = false) const
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->snapshot(preserveLegalActions);
	}
	void restore(const BattleSnapshot & value)
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		environment->restore(value);
	}
	bool undo()
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->undo();
	}
	uint64_t stateHash() const
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->stateHash();
	}
	uint64_t seed() const
	{
		std::lock_guard lock(operationMutex);
		return seedValue;
	}
	BattleGymScenarioConfig config() const
	{
		std::lock_guard lock(operationMutex);
		return scenarioConfig;
	}

	std::unique_ptr<PyBattleGymEnvironment> clone() const
	{
		BattleGymScenarioConfig configValue;
		uint64_t seed = 0;
		std::optional<BattleSnapshot> snapshotValue;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			configValue = scenarioConfig;
			seed = seedValue;
			snapshotValue = environment->snapshot();
		}
		std::unique_ptr<PyBattleGymEnvironment> result;
		{
			py::gil_scoped_release release;
			result = std::make_unique<PyBattleGymEnvironment>(configValue, seed);
			result->environment->restore(*snapshotValue);
		}
		return result;
	}

private:
	py::dict stepGymResult(const GymStepPayload & payload, bool includeLosslessBonusData,
		bool includePersistentScriptState, bool includeBonusDetails, bool includeSharedBonusSourceGraph,
		bool includeLegalActionObjects, bool includeDeterministicRngState)
	{
		auto result = stepResultToPython(payload.transition);
		if(!payload.transition.accepted)
			return result;
		if(!payload.observation)
			throw std::logic_error("Accepted native battle step has no captured Gym observation");
		const size_t legalActionCount = includeLegalActionObjects
			? payload.legalActions.size() : payload.legalActionTypes.size();
		result["gym_observation"] = observationToGymPython(*payload.observation,
			includeLosslessBonusData, includePersistentScriptState, includeSharedBonusSourceGraph,
			legalActionCount, includeDeterministicRngState);
		if(includeLegalActionObjects)
		{
			py::list actions;
			for(const auto & action : payload.legalActions)
				actions.append(actionToPython(action));
			result["legal_actions"] = std::move(actions);
		}
		else
			result["legal_action_types"] = numericVectorToPython(payload.legalActionTypes);
		result["state_hash"] = py::int_(payload.stateHash);
		return result;
	}

	GameLibrary & library;
	BattleGymScenarioConfig scenarioConfig;
	uint64_t seedValue;
	BattleGymEnvironment::RuntimeFactory runtimeFactory;
	std::unique_ptr<BattleGymEnvironment> environment;
	mutable std::mutex operationMutex;
};

class PyBattleGymVectorEnvironment final
{
public:
	PyBattleGymVectorEnvironment(std::vector<BattleGymScenarioConfig> configs, std::vector<uint64_t> seeds)
		: library(initializeBattleGymContent()),
		  runtimeFactory([library = &this->library](const BattleGymScenarioConfig & input, uint64_t inputSeed)
		  {
			return createBattleGymRuntime(*library, input, inputSeed);
		  }),
		  environment(std::make_unique<BattleGymVectorEnvironment>(runtimeFactory, configs, seeds))
	{
	}

	py::list reset(const std::vector<uint64_t> & seeds, size_t workerCount,
		bool includeLosslessBonusData, bool includePersistentScriptState, bool includeBonusDetails,
		bool includeSharedBonusSourceGraph, bool includeDeterministicRngState)
	{
		std::vector<BattleGymObservation> observations;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			observations = environment->resetParallel(seeds, workerCount,
				includeLosslessBonusData, includePersistentScriptState, includeBonusDetails,
				includeSharedBonusSourceGraph, includeDeterministicRngState);
		}
		return observationsToPython(observations, includeLosslessBonusData, includePersistentScriptState,
			includeSharedBonusSourceGraph, includeDeterministicRngState);
	}

	py::list reset(const std::vector<BattleGymScenarioConfig> & configs,
		const std::vector<uint64_t> & seeds, size_t workerCount,
		bool includeLosslessBonusData, bool includePersistentScriptState, bool includeBonusDetails,
		bool includeSharedBonusSourceGraph, bool includeDeterministicRngState)
	{
		std::vector<BattleGymObservation> observations;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			observations = environment->resetParallel(configs, seeds, workerCount,
				includeLosslessBonusData, includePersistentScriptState, includeBonusDetails,
				includeSharedBonusSourceGraph, includeDeterministicRngState);
		}
		return observationsToPython(observations, includeLosslessBonusData, includePersistentScriptState,
			includeSharedBonusSourceGraph, includeDeterministicRngState);
	}

	py::list step(const std::vector<std::optional<size_t>> & actionIndices, size_t workerCount,
		bool includeLosslessBonusData, bool includePersistentScriptState, bool includeBonusDetails,
		bool includeSharedBonusSourceGraph, bool formatGymObservation, bool includeLegalActionObjects,
		bool includeDeterministicRngState)
	{
		BattleGymVectorEnvironment::StepResult stepResult;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			stepResult = environment->stepParallel(actionIndices, workerCount,
				includeLosslessBonusData, includePersistentScriptState, includeBonusDetails,
				includeSharedBonusSourceGraph, includeLegalActionObjects, includeDeterministicRngState);
		}
		py::list observations;
		for(size_t lane = 0; lane < stepResult.observations.size(); ++lane)
		{
			const auto & observation = stepResult.observations[lane];
			const size_t legalActionCount = includeLegalActionObjects
				? stepResult.legalActions[lane].size()
				: stepResult.legalActionTypes[lane].size();
			if(formatGymObservation)
				observations.append(observationToGymPython(observation, includeLosslessBonusData,
					includePersistentScriptState, includeSharedBonusSourceGraph,
					legalActionCount, includeDeterministicRngState));
			else
				observations.append(observationToPython(observation,
					includeLosslessBonusData, includePersistentScriptState, includeSharedBonusSourceGraph,
					includeDeterministicRngState));
		}
		py::list transitions;
		for(const auto & value : stepResult.transitions)
		{
			py::dict result;
			result["accepted"] = value.accepted;
			result["terminated"] = value.terminated;
			result["truncated"] = value.truncated;
			result["reward"] = value.reward;
			result["winner"] = value.winner;
			if(value.terminated)
				battleOutcomeToPython(result, value);
			result["current_player"] = value.currentPlayer;
			transitions.append(std::move(result));
		}
		py::list actionsByLane;
		for(size_t lane = 0; lane < stepResult.observations.size(); ++lane)
		{
			if(includeLegalActionObjects)
			{
				py::list actions;
				for(const auto & action : stepResult.legalActions[lane])
					actions.append(actionToPython(action));
				actionsByLane.append(std::move(actions));
			}
			else
				actionsByLane.append(numericVectorToPython(stepResult.legalActionTypes[lane]));
		}
		py::list hashes;
		for(const auto hash : stepResult.stateHashes)
			hashes.append(py::int_(hash));
		py::list result;
		result.append(std::move(observations));
		result.append(std::move(transitions));
		result.append(std::move(actionsByLane));
		result.append(std::move(hashes));
		return result;
	}

	py::list stepForward(const std::vector<std::optional<size_t>> & actionIndices, size_t workerCount,
		bool includeLosslessBonusData, bool includePersistentScriptState, bool includeBonusDetails,
		bool includeSharedBonusSourceGraph, bool formatGymObservation, bool includeLegalActionObjects,
		bool includeDeterministicRngState)
	{
		BattleGymVectorEnvironment::StepResult stepResult;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			stepResult = environment->stepForwardParallel(actionIndices, workerCount,
				includeLosslessBonusData, includePersistentScriptState, includeBonusDetails,
				includeSharedBonusSourceGraph, includeLegalActionObjects, includeDeterministicRngState);
		}
		py::list observations;
		for(size_t lane = 0; lane < stepResult.observations.size(); ++lane)
		{
			const auto & observation = stepResult.observations[lane];
			const size_t legalActionCount = includeLegalActionObjects
				? stepResult.legalActions[lane].size()
				: stepResult.legalActionTypes[lane].size();
			if(formatGymObservation)
				observations.append(observationToGymPython(observation, includeLosslessBonusData,
					includePersistentScriptState, includeSharedBonusSourceGraph,
					legalActionCount, includeDeterministicRngState));
			else
				observations.append(observationToPython(observation,
					includeLosslessBonusData, includePersistentScriptState, includeSharedBonusSourceGraph,
					includeDeterministicRngState));
		}
		py::list transitions;
		for(const auto & value : stepResult.transitions)
		{
			py::dict result;
			result["accepted"] = value.accepted;
			result["terminated"] = value.terminated;
			result["truncated"] = value.truncated;
			result["reward"] = value.reward;
			result["winner"] = value.winner;
			if(value.terminated)
				battleOutcomeToPython(result, value);
			result["current_player"] = value.currentPlayer;
			transitions.append(std::move(result));
		}
		py::list actionsByLane;
		for(size_t lane = 0; lane < stepResult.observations.size(); ++lane)
		{
			if(includeLegalActionObjects)
			{
				py::list actions;
				for(const auto & action : stepResult.legalActions[lane])
					actions.append(actionToPython(action));
				actionsByLane.append(std::move(actions));
			}
			else
				actionsByLane.append(numericVectorToPython(stepResult.legalActionTypes[lane]));
		}
		py::list hashes;
		for(const auto hash : stepResult.stateHashes)
			hashes.append(py::int_(hash));
		py::list result;
		result.append(std::move(observations));
		result.append(std::move(transitions));
		result.append(std::move(actionsByLane));
		result.append(std::move(hashes));
		return result;
	}

	py::list stepForwardTransitions(const std::vector<std::optional<size_t>> & actionIndices, size_t workerCount)
	{
		std::vector<BattleGymStepResult> transitions;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			transitions = environment->stepForwardTransitionsParallel(actionIndices, workerCount);
		}
		py::list result;
		for(const auto & transition : transitions)
			result.append(stepResultToPython(transition));
		return result;
	}

	py::dict observation(size_t lane, bool includeLosslessBonusData, bool includePersistentScriptState,
		bool includeBonusDetails, bool includeSharedBonusSourceGraph, bool includeDeterministicRngState) const
	{
		BattleGymObservation value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			value = environment->environment(lane).observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
		}
		return observationToPython(value, includeLosslessBonusData, includePersistentScriptState,
			includeSharedBonusSourceGraph, includeDeterministicRngState);
	}

	py::list legalActions(size_t lane) const
	{
		std::vector<BattleAction> actions;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			actions = environment->environment(lane).legalActions();
		}
		py::list result;
		for(const auto & action : actions)
			result.append(actionToPython(action));
		return result;
	}

	py::array_t<int64_t> legalActionTypes(size_t lane) const
	{
		std::vector<int32_t> actionTypes;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			const auto & actions = environment->environment(lane).session().legalActionsView();
			actionTypes.reserve(actions.size());
			for(const auto & action : actions)
				actionTypes.push_back(static_cast<int32_t>(action.actionType));
		}
		return numericVectorToPython(actionTypes);
	}

	py::tuple inspect(size_t workerCount)
	{
		BattleGymVectorEnvironment::Inspection value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			value = environment->inspectParallel(workerCount);
		}
		py::list actionsByLane;
		for(const auto & laneActions : value.legalActions)
		{
			py::list actions;
			for(const auto & action : laneActions)
				actions.append(actionToPython(action));
			actionsByLane.append(std::move(actions));
		}
		py::list hashes;
		for(const auto hash : value.stateHashes)
			hashes.append(py::int_(hash));
		return py::make_tuple(std::move(actionsByLane), std::move(hashes));
	}

	py::tuple inspectActionTypes(size_t workerCount)
	{
		BattleGymVectorEnvironment::ActionTypeInspection value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			value = environment->inspectActionTypesParallel(workerCount);
		}
		py::list actionTypesByLane;
		for(const auto & laneActionTypes : value.legalActionTypes)
			actionTypesByLane.append(numericVectorToPython(laneActionTypes));
		py::list hashes;
		for(const auto hash : value.stateHashes)
			hashes.append(py::int_(hash));
		return py::make_tuple(std::move(actionTypesByLane), std::move(hashes));
	}

	py::dict resetLane(size_t lane, uint64_t seed, py::object config,
		bool includeLosslessBonusData, bool includePersistentScriptState, bool includeBonusDetails,
		bool includeSharedBonusSourceGraph, bool includeDeterministicRngState)
	{
		std::optional<BattleGymScenarioConfig> nextConfig;
		if(!config.is_none())
			nextConfig = config.cast<BattleGymScenarioConfig>();
		BattleGymObservation value;
		{
			py::gil_scoped_release release;
			std::lock_guard lock(operationMutex);
			if(!nextConfig)
				environment->reset(lane, seed);
			else
				environment->reset(lane, *nextConfig, seed);
			value = environment->environment(lane).observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
		}
		return observationToPython(value, includeLosslessBonusData, includePersistentScriptState,
			includeSharedBonusSourceGraph, includeDeterministicRngState);
	}

	BattleSnapshot snapshot(size_t lane, bool preserveLegalActions = false) const
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->snapshot(lane, preserveLegalActions);
	}

	void restore(size_t lane, const BattleSnapshot & snapshot)
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		environment->restore(lane, snapshot);
	}

	bool undo(size_t lane)
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->undo(lane);
	}

	uint64_t stateHash(size_t lane) const
	{
		py::gil_scoped_release release;
		std::lock_guard lock(operationMutex);
		return environment->stateHash(lane);
	}

	size_t size() const { return environment->size(); }

private:
	static py::list observationsToPython(const std::vector<BattleGymObservation> & observations,
		bool includeLosslessBonusData, bool includePersistentScriptState,
		bool includeSharedBonusSourceGraph, bool includeDeterministicRngState)
	{
		py::list result;
		for(const auto & observation : observations)
			result.append(observationToPython(observation, includeLosslessBonusData,
				includePersistentScriptState, includeSharedBonusSourceGraph, includeDeterministicRngState));
		return result;
	}

	GameLibrary & library;
	BattleGymEnvironment::RuntimeFactory runtimeFactory;
	std::unique_ptr<BattleGymVectorEnvironment> environment;
	mutable std::mutex operationMutex;
};

PYBIND11_MODULE(_core, module)
{
	module.doc() = "Native VCMI 1.7.5 battle Gym runtime";

	py::class_<BattleGymStackConfig>(module, "StackConfig")
		.def(py::init<>())
		.def_readwrite("creature_id", &BattleGymStackConfig::creatureId)
		.def_readwrite("count", &BattleGymStackConfig::count)
		.def_readwrite("slot", &BattleGymStackConfig::slot);
	py::class_<BattleGymObstacleOverride>(module, "ObstacleOverride")
		.def(py::init<>())
		.def_readwrite("obstacle_id", &BattleGymObstacleOverride::obstacleId)
		.def_readwrite("position", &BattleGymObstacleOverride::position);
	py::class_<BattleGymArtifactConfig>(module, "ArtifactConfig")
		.def(py::init<>())
		.def_readwrite("artifact_id", &BattleGymArtifactConfig::artifactId)
		.def_readwrite("position", &BattleGymArtifactConfig::position)
		.def_readwrite("charges", &BattleGymArtifactConfig::charges);
	py::class_<BattleGymHeroConfig>(module, "HeroConfig")
		.def(py::init<>())
		.def_readwrite("included", &BattleGymHeroConfig::included)
		.def_readwrite("hero_type_id", &BattleGymHeroConfig::heroTypeId)
		.def_readwrite("tactics_skill", &BattleGymHeroConfig::tacticsSkill)
		.def_readwrite("primary_skills", &BattleGymHeroConfig::primarySkills)
		.def_readwrite("secondary_skills", &BattleGymHeroConfig::secondarySkills)
		.def_readwrite("clear_starting_artifacts", &BattleGymHeroConfig::clearStartingArtifacts)
		.def_readwrite("artifacts", &BattleGymHeroConfig::artifacts)
		.def_readwrite("artifact_loadout", &BattleGymHeroConfig::artifactLoadout)
		.def_readwrite("spellbook", &BattleGymHeroConfig::spellbook)
		.def_readwrite("spells", &BattleGymHeroConfig::spells)
		.def_readwrite("mana", &BattleGymHeroConfig::mana)
		.def_readwrite("full_mana", &BattleGymHeroConfig::fullMana)
		.def_readwrite("manually_controlled_creatures", &BattleGymHeroConfig::manuallyControlledCreatures);
	py::class_<BattleGymSideConfig>(module, "SideConfig")
		.def(py::init<>())
		.def_readwrite("army", &BattleGymSideConfig::army)
		.def_readwrite("hero", &BattleGymSideConfig::hero)
		.def_readwrite("formation", &BattleGymSideConfig::formation)
		.def_readwrite("resources", &BattleGymSideConfig::resources);
	py::class_<BattleGymSiegeConfig>(module, "SiegeConfig")
		.def(py::init<>())
		.def_readwrite("enabled", &BattleGymSiegeConfig::enabled)
		.def_readwrite("fort", &BattleGymSiegeConfig::fort)
		.def_readwrite("citadel", &BattleGymSiegeConfig::citadel)
		.def_readwrite("castle", &BattleGymSiegeConfig::castle)
		.def_readwrite("town_faction_id", &BattleGymSiegeConfig::townFactionId)
		.def_readwrite("building_ids", &BattleGymSiegeConfig::buildingIds);
	py::class_<BattleGymScenarioConfig>(module, "ScenarioConfig")
		.def(py::init<>())
		.def_readwrite("attacker", &BattleGymScenarioConfig::attacker)
		.def_readwrite("defender", &BattleGymScenarioConfig::defender)
		.def_readwrite("siege", &BattleGymScenarioConfig::siege)
		.def_readwrite("obstacle_overrides", &BattleGymScenarioConfig::obstacleOverrides)
		.def_readwrite("terrain_id", &BattleGymScenarioConfig::terrainId)
		.def_readwrite("battlefield_id", &BattleGymScenarioConfig::battlefieldId)
		.def_readwrite("layout_name", &BattleGymScenarioConfig::layoutName)
		.def_static("default_fixture", &BattleGymScenarioConfig::defaultFixture);
	module.def("list_town_buildings", &listTownBuildings, py::arg("town_faction_id"),
		"List native VCMI building IDs and keys available to a town faction.");
	module.def("list_artifact_slots", &listArtifactSlots,
		"List native VCMI hero equipment slots; backpack positions start at 19.");
	module.def("list_catalog", &listCatalog, py::arg("kind"),
		"List loaded VCMI entity IDs, keys, mod scopes, and display names. "
		"Kinds: creatures, heroes, spells, secondary_skills, artifacts, town_factions, terrains, battlefields, obstacles.");
	module.attr("ARTIFACT_FIRST_AVAILABLE") = static_cast<int32_t>(ArtifactPosition::FIRST_AVAILABLE);
	module.attr("ARTIFACT_BACKPACK_START") = static_cast<int32_t>(ArtifactPosition::BACKPACK_START);

	py::class_<BattleSnapshot>(module, "Snapshot");
	py::class_<PyBattleGymEnvironment>(module, "NativeBattleEnv")
		.def(py::init<BattleGymScenarioConfig, uint64_t>(), py::arg("config"), py::arg("seed") = 0)
		.def("reset", &PyBattleGymEnvironment::reset, py::arg("seed") = 0, py::arg("config") = py::none())
		.def("step", &PyBattleGymEnvironment::step, py::arg("action_index"))
		.def("step_forward", &PyBattleGymEnvironment::stepForward, py::arg("action_index"))
		.def("step_action", &PyBattleGymEnvironment::stepAction, py::arg("action"))
		.def("step_forward_action", &PyBattleGymEnvironment::stepForwardAction, py::arg("action"))
		.def("step_gym", &PyBattleGymEnvironment::stepGym,
			py::arg("action_index"), py::arg("forward_only"),
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_legal_action_objects") = true,
			py::arg("include_deterministic_rng_state") = false)
		.def("step_gym_action", &PyBattleGymEnvironment::stepGymAction,
			py::arg("action"), py::arg("forward_only"),
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_legal_action_objects") = true,
			py::arg("include_deterministic_rng_state") = false)
		.def("observation", &PyBattleGymEnvironment::observation,
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_deterministic_rng_state") = false)
		.def("legal_actions", &PyBattleGymEnvironment::legalActions)
		.def("legal_action_types", &PyBattleGymEnvironment::legalActionTypes)
		.def("snapshot", &PyBattleGymEnvironment::snapshot,
			py::arg("preserve_legal_actions") = false)
		.def("restore", &PyBattleGymEnvironment::restore)
		.def("undo", &PyBattleGymEnvironment::undo)
		.def("state_hash", &PyBattleGymEnvironment::stateHash)
		.def("seed", &PyBattleGymEnvironment::seed)
		.def_property_readonly("config", &PyBattleGymEnvironment::config)
		.def("clone", &PyBattleGymEnvironment::clone);
	py::class_<PyBattleGymVectorEnvironment>(module, "NativeBattleVectorEnv")
		.def(py::init<std::vector<BattleGymScenarioConfig>, std::vector<uint64_t>>(),
			py::arg("configs"), py::arg("seeds"))
		.def("size", &PyBattleGymVectorEnvironment::size)
		.def("reset", py::overload_cast<const std::vector<uint64_t> &, size_t, bool, bool, bool, bool, bool>(
			&PyBattleGymVectorEnvironment::reset), py::arg("seeds"), py::arg("worker_count") = 0,
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_deterministic_rng_state") = false)
		.def("reset", py::overload_cast<const std::vector<BattleGymScenarioConfig> &,
			const std::vector<uint64_t> &, size_t, bool, bool, bool, bool, bool>(&PyBattleGymVectorEnvironment::reset),
			py::arg("configs"), py::arg("seeds"), py::arg("worker_count") = 0,
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_deterministic_rng_state") = false)
		.def("step", &PyBattleGymVectorEnvironment::step, py::arg("action_indices"), py::arg("worker_count") = 0,
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("format_gym_observation") = false,
			py::arg("include_legal_action_objects") = true,
			py::arg("include_deterministic_rng_state") = false)
		.def("step_forward", &PyBattleGymVectorEnvironment::stepForward,
			py::arg("action_indices"), py::arg("worker_count") = 0,
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("format_gym_observation") = false,
			py::arg("include_legal_action_objects") = true,
			py::arg("include_deterministic_rng_state") = false)
		.def("step_forward_transitions", &PyBattleGymVectorEnvironment::stepForwardTransitions,
			py::arg("action_indices"), py::arg("worker_count") = 0,
			"Advance forward-only search lanes and return transition results without observations, legal-action lists, or hashes.")
		.def("observation", &PyBattleGymVectorEnvironment::observation,
			py::arg("lane"), py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_deterministic_rng_state") = false)
		.def("legal_actions", &PyBattleGymVectorEnvironment::legalActions)
		.def("legal_action_types", &PyBattleGymVectorEnvironment::legalActionTypes)
		.def("inspect", &PyBattleGymVectorEnvironment::inspect, py::arg("worker_count") = 0)
		.def("inspect_action_types", &PyBattleGymVectorEnvironment::inspectActionTypes,
			py::arg("worker_count") = 0)
		.def("reset_lane", &PyBattleGymVectorEnvironment::resetLane,
			py::arg("lane"), py::arg("seed"), py::arg("config") = py::none(),
			py::arg("include_lossless_bonus_data") = false,
			py::arg("include_persistent_script_state") = false,
			py::arg("include_bonus_details") = false,
			py::arg("include_shared_bonus_source_graph") = false,
			py::arg("include_deterministic_rng_state") = false)
		.def("snapshot", &PyBattleGymVectorEnvironment::snapshot,
			py::arg("lane"), py::arg("preserve_legal_actions") = false)
		.def("restore", &PyBattleGymVectorEnvironment::restore)
		.def("undo", &PyBattleGymVectorEnvironment::undo)
		.def("state_hash", &PyBattleGymVectorEnvironment::stateHash);
}
