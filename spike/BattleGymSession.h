#pragma once

#include "BattleSnapshot.h"

#include "lib/GameLibrary.h"
#include "lib/CStack.h"
#include "lib/bonuses/BonusParameters.h"
#include "lib/bonuses/BonusList.h"
#include "lib/bonuses/BonusSelector.h"
#include "lib/bonuses/Limiters.h"
#include "lib/bonuses/Propagators.h"
#include "lib/bonuses/Updaters.h"
#include "lib/battle/BattleAction.h"
#include "lib/battle/CObstacleInstance.h"
#include "lib/battle/PossiblePlayerBattleAction.h"
#include "lib/entities/building/TownFortifications.h"
#include "lib/mapObjects/CGTownInstance.h"
#include "lib/spells/CSpellHandler.h"
#include "lib/spells/BattleSpellMechanics.h"
#include "lib/spells/ISpellMechanics.h"
#include "lib/spells/Problem.h"
#include "vstd/RNG.h"

#include <algorithm>
#include <array>
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
#include <chrono>
#endif
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

using BattleGymEffectiveBonusDetails = std::array<std::string, 7>;

struct BattleGymUnitObservation
{
	uint32_t id = 0;
	int32_t creatureId = -1;
	int32_t owner = -1;
	int32_t controller = -1;
	int32_t slot = -1;
	int8_t side = -1;
	int16_t position = BattleHex::INVALID;
	int16_t initialPosition = BattleHex::INVALID;
	bool hasBaseStack = false;
	int32_t stackLevel = 0;
	int32_t count = 0;
	int32_t firstHP = 0;
	int64_t totalHealth = 0;
	int32_t shots = 0;
	int32_t totalShots = 0;
	int32_t casts = 0;
	int32_t speed = 0;
	int32_t attack = 0;
	int32_t defense = 0;
	int32_t morale = 0;
	int32_t luck = 0;
	std::array<int32_t, 10> combatStats{}; // melee/ranged damage, ranged attack/defense, attacks, retaliation ammo
	std::array<int32_t, 11> runtimeCounters{}; // stack/health counts, consumed resources, initiative, phase, retaliation cache
	std::array<bool, 10> capabilities{}; // move, shoot, cast, retaliate, frozen, hypnotized, invincible, ghost, shooter, blocked shooting
	std::array<bool, 10> runtimeFlags{}; // moved, defending animation, mana drain, fear, morale, cast, ghost pending, summoned, has clone, ghost
	int32_t cloneId = -1;
	bool alive = false;
	bool doubleWide = false;
	bool defending = false;
	bool waiting = false;
	bool waitedThisTurn = false;
	bool cloned = false;
	std::vector<int32_t> activeSpells;
	std::vector<std::array<int32_t, 16>> activeSpellEffectStats; // native spell bonuses, including duration state
	struct SpellEffect
	{
		std::array<int32_t, 16> stats{}; // spell, type/subtype, value, duration, source and graph-presence flags
		std::string subtype;
		std::string stacking;
	};
	std::vector<SpellEffect> activeSpellEffects;
	struct EffectiveBonus
	{
		std::array<int32_t, 16> stats{}; // type, subtype, value, source IDs, owner and graph-presence flags
		std::shared_ptr<const BattleGymEffectiveBonusDetails> details;
	};
	std::vector<EffectiveBonus> effectiveBonuses;
	std::vector<uint8_t> effectiveBonusSerialized;
	std::vector<uint8_t> sourceBonusGraphSerialized;
};

struct BattleGymBonusSourceGraphNode
{
	int32_t nodeType = 0;
	bool hypothetical = false;
	std::vector<uint32_t> bonuses;
	std::vector<uint32_t> exportedBonuses;
	std::vector<uint32_t> parents;
	std::vector<uint32_t> propagationParents;

	template <typename Handler>
	void serialize(Handler & handler)
	{
		handler & nodeType;
		handler & hypothetical;
		handler & bonuses;
		handler & exportedBonuses;
		handler & parents;
		handler & propagationParents;
	}
};

struct BattleGymBonusSourceGraph
{
	uint32_t formatVersion = 3;
	BonusList bonuses;
	std::vector<BattleGymBonusSourceGraphNode> nodes;

	template <typename Handler>
	void serialize(Handler & handler)
	{
		handler & formatVersion;
		handler & bonuses;
		handler & nodes;
	}
};

struct BattleGymBonusSourceGraphBundle
{
	uint32_t formatVersion = 1;
	BattleGymBonusSourceGraph graph;
	std::vector<int32_t> roots;

	template <typename Handler>
	void serialize(Handler & handler)
	{
		handler & formatVersion;
		handler & graph;
		handler & roots;
	}
};

static BattleGymEffectiveBonusDetails effectiveBonusDetails(const Bonus & bonus)
{
	BattleGymEffectiveBonusDetails details{
		bonus.subtype.toString(), bonus.sid.toString(), bonus.stacking,
		bonus.parameters ? bonus.parameters->toString() : std::string(),
		bonus.limiter ? bonus.limiter->toString() : std::string(),
		bonus.propagator ? std::to_string(static_cast<int32_t>(bonus.propagator->getPropagatorType())) : std::string(),
		(bonus.updater ? bonus.updater->toString() : std::string()) + "|"
			+ (bonus.propagationUpdater ? bonus.propagationUpdater->toString() : std::string())};
	return details;
}

static std::vector<BattleGymUnitObservation::EffectiveBonus> effectiveBonusObservation(const CBonusSystemNode & node,
	std::unordered_map<const Bonus *, std::shared_ptr<const BattleGymEffectiveBonusDetails>> * detailsCache = nullptr)
{
	std::vector<BattleGymUnitObservation::EffectiveBonus> result;
	const auto bonuses = node.getAllBonuses(Selector::all, "gym_effective_bonus_observation");
	result.reserve(bonuses->size());
	for(const auto & bonus : *bonuses)
	{
		BattleGymUnitObservation::EffectiveBonus item;
		item.stats = {
			static_cast<int32_t>(bonus->type), bonus->subtype.getNum(), bonus->val,
			static_cast<int32_t>(bonus->valType), static_cast<int32_t>(bonus->duration), bonus->turnsRemain,
			static_cast<int32_t>(bonus->source), bonus->sid.getNum(),
			static_cast<int32_t>(bonus->targetSourceType), static_cast<int32_t>(bonus->effectRange),
			static_cast<int32_t>(bonus->hidden), bonus->bonusOwner.getNum(),
			static_cast<int32_t>(static_cast<bool>(bonus->limiter)),
			static_cast<int32_t>(bonus->propagator ? bonus->propagator->getPropagatorType() : BonusNodeType::UNKNOWN),
			static_cast<int32_t>(static_cast<bool>(bonus->updater)),
			static_cast<int32_t>(static_cast<bool>(bonus->propagationUpdater))};
		if(detailsCache)
		{
			auto cachedDetails = detailsCache->find(bonus.get());
			if(cachedDetails == detailsCache->end())
				cachedDetails = detailsCache->emplace(bonus.get(),
					std::make_shared<const BattleGymEffectiveBonusDetails>(effectiveBonusDetails(*bonus))).first;
			item.details = cachedDetails->second;
		}
		else
			item.details = std::make_shared<const BattleGymEffectiveBonusDetails>(effectiveBonusDetails(*bonus));
		result.push_back(std::move(item));
	}
	return result;
}

static std::vector<uint8_t> serializeEffectiveBonusObservation(const CBonusSystemNode & node)
{
	const auto bonuses = node.getAllBonuses(Selector::all, "gym_effective_bonus_observation");
	BonusList serializableBonuses;
	for(const auto & bonus : *bonuses)
		serializableBonuses.push_back(bonus);

	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & serializableBonuses;
	std::vector<uint8_t> result;
	result.reserve(bytes.data.size());
	for(const auto value : bytes.data)
		result.push_back(std::to_integer<uint8_t>(value));
	return result;
}

static std::vector<uint8_t> serializeBonusSourceGraphObservation(const CBonusSystemNode & root)
{
	std::vector<const CBonusSystemNode *> nodes{&root};
	std::map<const CBonusSystemNode *, uint32_t> nodeIds{{&root, 0}};
	for(size_t index = 0; index < nodes.size(); ++index)
	{
		const auto addParent = [&](const CBonusSystemNode * parent)
		{
			if(nodeIds.find(parent) == nodeIds.end())
			{
				const auto id = static_cast<uint32_t>(nodes.size());
				nodeIds.emplace(parent, id);
				nodes.push_back(parent);
			}
		};
		for(const auto * parent : nodes[index]->getParentNodes())
			addParent(parent);
		for(const auto * parent : nodes[index]->getPropagationParentNodes())
			addParent(parent);
	}

	BattleGymBonusSourceGraph graph;
	std::map<const Bonus *, uint32_t> bonusIds;
	graph.nodes.reserve(nodes.size());
	for(const auto * node : nodes)
	{
		BattleGymBonusSourceGraphNode record;
		record.nodeType = static_cast<int32_t>(node->getNodeType());
		record.hypothetical = node->isHypothetic();
		const auto addBonusReferences = [&](const BonusList & bonusList, std::vector<uint32_t> & references)
		{
			for(const auto & bonus : bonusList)
			{
				auto found = bonusIds.find(bonus.get());
				if(found == bonusIds.end())
				{
					const auto id = static_cast<uint32_t>(graph.bonuses.size());
					graph.bonuses.push_back(bonus);
					found = bonusIds.emplace(bonus.get(), id).first;
				}
				references.push_back(found->second);
			}
		};
		addBonusReferences(node->getRawBonusList(), record.bonuses);
		addBonusReferences(node->getExportedBonusList(), record.exportedBonuses);
		for(const auto * parent : node->getParentNodes())
			record.parents.push_back(nodeIds.at(parent));
		for(const auto * parent : node->getPropagationParentNodes())
			record.propagationParents.push_back(nodeIds.at(parent));
		graph.nodes.push_back(std::move(record));
	}

	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & graph;
	std::vector<uint8_t> result;
	result.reserve(bytes.data.size());
	for(const auto value : bytes.data)
		result.push_back(std::to_integer<uint8_t>(value));
	return result;
}

/// Serialize several bonus roots in one shared node/bonus namespace. Root IDs
/// correspond to the input order; a null input root uses -1.
[[maybe_unused]] static std::vector<uint8_t> serializeBonusSourceGraphBundleObservation(
	const std::vector<const CBonusSystemNode *> & roots, std::vector<int32_t> * serializedRootIDs = nullptr)
{
	std::vector<const CBonusSystemNode *> nodes;
	std::map<const CBonusSystemNode *, uint32_t> nodeIds;
	BattleGymBonusSourceGraphBundle bundle;
	bundle.roots.reserve(roots.size());
	for(const auto * root : roots)
	{
		if(!root)
		{
			bundle.roots.push_back(-1);
			continue;
		}
		auto found = nodeIds.find(root);
		if(found == nodeIds.end())
		{
			const uint32_t id = static_cast<uint32_t>(nodes.size());
			nodes.push_back(root);
			found = nodeIds.emplace(root, id).first;
		}
		bundle.roots.push_back(static_cast<int32_t>(found->second));
	}
	for(size_t index = 0; index < nodes.size(); ++index)
	{
		const auto addParent = [&](const CBonusSystemNode * parent)
		{
			if(nodeIds.find(parent) == nodeIds.end())
			{
				const uint32_t id = static_cast<uint32_t>(nodes.size());
				nodes.push_back(parent);
				nodeIds.emplace(parent, id);
			}
		};
		for(const auto * parent : nodes[index]->getParentNodes())
			addParent(parent);
		for(const auto * parent : nodes[index]->getPropagationParentNodes())
			addParent(parent);
	}

	std::map<const Bonus *, uint32_t> bonusIds;
	bundle.graph.nodes.reserve(nodes.size());
	for(const auto * node : nodes)
	{
		BattleGymBonusSourceGraphNode record;
		record.nodeType = static_cast<int32_t>(node->getNodeType());
		record.hypothetical = node->isHypothetic();
		const auto addBonusReferences = [&](const BonusList & bonusList, std::vector<uint32_t> & references)
		{
			for(const auto & bonus : bonusList)
			{
				auto found = bonusIds.find(bonus.get());
				if(found == bonusIds.end())
				{
					const auto id = static_cast<uint32_t>(bundle.graph.bonuses.size());
					bundle.graph.bonuses.push_back(bonus);
					found = bonusIds.emplace(bonus.get(), id).first;
				}
				references.push_back(found->second);
			}
		};
		addBonusReferences(node->getRawBonusList(), record.bonuses);
		addBonusReferences(node->getExportedBonusList(), record.exportedBonuses);
		for(const auto * parent : node->getParentNodes())
			record.parents.push_back(nodeIds.at(parent));
		for(const auto * parent : node->getPropagationParentNodes())
			record.propagationParents.push_back(nodeIds.at(parent));
		bundle.graph.nodes.push_back(std::move(record));
	}

	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & bundle;
	if(serializedRootIDs)
		*serializedRootIDs = bundle.roots;
	std::vector<uint8_t> result;
	result.reserve(bytes.data.size());
	for(const auto value : bytes.data)
		result.push_back(std::to_integer<uint8_t>(value));
	return result;
}

struct BattleGymObstacleObservation
{
	int32_t id = -1;
	int32_t type = -1;
	int8_t obstacleType = -1;
	int16_t position = BattleHex::INVALID;
	bool spellCreated = false;
	std::array<int32_t, 12> spellState{}; // trigger, duration, caster data, and obstacle behavior flags
	std::vector<int16_t> affectedHexes;
};

struct BattleGymObservation
{
	int32_t battleId = -1;
	int32_t round = 0;
	int32_t currentPlayer = -1;
	int8_t currentSide = -1;
	int64_t activeStackId = -1;
	int64_t pendingCreatureSpellStack = -1;
	int32_t pendingCreatureSpell = -1;
	int8_t winner = -2; // -2 ongoing, -1 draw (BattleSide::NONE), 0 attacker, 1 defender
	int32_t tacticsDistance = 0;
	int8_t tacticsSide = -1;
	int32_t battlefield = -1;
	int32_t terrain = -1;
	int32_t townFactionId = -1;
	int32_t townId = -1;
	std::array<int32_t, 3> battleLocation{};
	bool replayAllowed = false;
	std::array<int32_t, 2> sidePlayerColors{{-1, -1}};
	std::array<int64_t, 2> sideHeroObjectIds{{-1, -1}};
	std::array<int64_t, 2> sideArmyObjectIds{{-1, -1}};
	std::array<std::array<int16_t, GameConstants::ARMY_SIZE>, 2> layoutUnitPositions{};
	std::array<std::array<int16_t, 4>, 2> layoutWarMachinePositions{};
	std::array<int16_t, 2> layoutCommanderPositions{};
	std::array<bool, 2> layoutFlags{}; // tacticsAllowed, obstaclesAllowed
	int8_t gateState = -1;
	std::array<int32_t, 8> wallStates{};
	int32_t wallsHealth = 0;
	int32_t citadelHealth = 0;
	int32_t upperTowerHealth = 0;
	int32_t lowerTowerHealth = 0;
	bool hasMoat = false;
	std::array<int64_t, 4> siegeTowerDamageRanges{}; // tower min/max, keep min/max from native town calculations
	std::vector<int32_t> townBuildings;
	std::array<int64_t, 2> heroIds{{-1, -1}};
	std::array<int32_t, 2> heroTypeIds{{-1, -1}};
	std::array<std::array<int32_t, 4>, 2> heroPrimarySkills{};
	std::array<std::vector<std::array<int32_t, 2>>, 2> heroSecondarySkills;
	std::array<int32_t, 2> heroMorale{};
	std::array<int32_t, 2> heroLuck{};
	std::array<int32_t, 2> heroMana{{0, 0}};
	std::array<std::array<int32_t, 4>, 2> sideState{}; // casts this turn, enchanter counter, initial and additional mana
	std::array<std::vector<int32_t>, 2> usedSpells;
	std::vector<BattleGymUnitObservation::EffectiveBonus> battleEffectiveBonuses;
	std::vector<uint8_t> battleEffectiveBonusSerialized;
	std::vector<uint8_t> battleSourceBonusGraphSerialized;
	std::array<std::vector<BattleGymUnitObservation::EffectiveBonus>, 2> armyEffectiveBonuses;
	std::array<std::vector<uint8_t>, 2> armyEffectiveBonusSerialized;
	std::array<std::vector<uint8_t>, 2> armySourceBonusGraphSerialized;
	std::array<std::vector<BattleGymUnitObservation::EffectiveBonus>, 2> heroEffectiveBonuses;
	std::array<std::vector<uint8_t>, 2> heroEffectiveBonusSerialized;
	std::array<std::vector<uint8_t>, 2> heroSourceBonusGraphSerialized;
	std::vector<uint8_t> persistentScriptStateSerialized;
	std::vector<uint8_t> deterministicRngStateSerialized;
	std::vector<uint8_t> bonusSourceGraphBundleSerialized;
	std::vector<int32_t> bonusSourceGraphRoots;
	std::array<int32_t, 2> playerGold{{0, 0}};
	std::array<std::array<int32_t, GameConstants::RESOURCE_QUANTITY>, 2> playerResources{};
	std::array<std::vector<int32_t>, 2> heroSpells;
	std::array<std::vector<std::array<int64_t, 4>>, 2> heroArtifacts;
	std::vector<BattleGymUnitObservation> units;
	std::vector<BattleGymObstacleObservation> obstacles;
};

struct BattleGymStepResult
{
	bool accepted = false;
	bool terminated = false;
	bool truncated = false; // Reserved for outer time-limit wrappers.
	double reward = 0.0; // Zero-sum terminal outcome for the acting side.
	int8_t winner = -2;
	int8_t resultType = -1; // EBattleResult numeric value, -1 while ongoing or unavailable
	std::array<std::vector<std::array<int32_t, 2>>, 2> casualties; // creature ID, killed count by side
	std::array<int64_t, 2> experience{}; // BattleResult values before post-battle confirmation
	int32_t currentPlayer = -1;
};

#if defined(VCMI_GYM_PROFILE_OBSERVATION)
struct BattleGymObservationProfile
{
	uint64_t calls = 0;
	uint64_t totalNanoseconds = 0;
	uint64_t contextNanoseconds = 0;
	uint64_t bonusDetailNanoseconds = 0;
	uint64_t unitIdentityNanoseconds = 0;
	uint64_t unitHealthNanoseconds = 0;
	uint64_t unitStatNanoseconds = 0;
	uint64_t unitDamageNanoseconds = 0;
	uint64_t unitRangedNanoseconds = 0;
	uint64_t unitAttackCountNanoseconds = 0;
	uint64_t unitRetaliationNanoseconds = 0;
	uint64_t unitRuntimeNanoseconds = 0;
	uint64_t activeSpellNanoseconds = 0;
	uint64_t unitContainerNanoseconds = 0;
	uint64_t obstacleNanoseconds = 0;
	uint64_t siegeNanoseconds = 0;
	uint64_t sideNanoseconds = 0;
	uint64_t heroSpellNanoseconds = 0;
	uint64_t graphNanoseconds = 0;

	BattleGymObservationProfile operator-(const BattleGymObservationProfile & before) const
	{
		return {
			calls - before.calls,
			totalNanoseconds - before.totalNanoseconds,
			contextNanoseconds - before.contextNanoseconds,
			bonusDetailNanoseconds - before.bonusDetailNanoseconds,
			unitIdentityNanoseconds - before.unitIdentityNanoseconds,
			unitHealthNanoseconds - before.unitHealthNanoseconds,
			unitStatNanoseconds - before.unitStatNanoseconds,
			unitDamageNanoseconds - before.unitDamageNanoseconds,
			unitRangedNanoseconds - before.unitRangedNanoseconds,
			unitAttackCountNanoseconds - before.unitAttackCountNanoseconds,
			unitRetaliationNanoseconds - before.unitRetaliationNanoseconds,
			unitRuntimeNanoseconds - before.unitRuntimeNanoseconds,
			activeSpellNanoseconds - before.activeSpellNanoseconds,
			unitContainerNanoseconds - before.unitContainerNanoseconds,
			obstacleNanoseconds - before.obstacleNanoseconds,
			siegeNanoseconds - before.siegeNanoseconds,
			sideNanoseconds - before.sideNanoseconds,
			heroSpellNanoseconds - before.heroSpellNanoseconds,
			graphNanoseconds - before.graphNanoseconds};
	}
};

inline thread_local BattleGymObservationProfile battleGymObservationProfile;

struct BattleGymLegalActionProfile
{
	uint64_t calls = 0;
	uint64_t totalNanoseconds = 0;
	uint64_t availabilityNanoseconds = 0;
	uint64_t fixedActionNanoseconds = 0;
	uint64_t movementNanoseconds = 0;
	uint64_t movementReachabilityNanoseconds = 0;
	uint64_t movementReachabilityCalls = 0;
	uint64_t movementEnumerationNanoseconds = 0;
	uint64_t meleeNanoseconds = 0;
	uint64_t meleeTargetFilterNanoseconds = 0;
	uint64_t meleeDirectionStageNanoseconds = 0;
	uint64_t meleeOriginPrefilterNanoseconds = 0;
	uint64_t meleeFromHexNanoseconds = 0;
	uint64_t meleeTargetsExamined = 0;
	uint64_t meleeTargetsAttackable = 0;
	uint64_t meleeDirectionsChecked = 0;
	uint64_t meleeGeometryAccepted = 0;
	uint64_t meleeOriginPrefilterCalls = 0;
	uint64_t meleeOriginPrefilterAvailable = 0;
	uint64_t meleeFromHexCalls = 0;
	uint64_t meleeActions = 0;
	uint64_t rangedNanoseconds = 0;
	uint64_t supportingNanoseconds = 0;
	uint64_t walkAndCastNanoseconds = 0;
	uint64_t heroSpellNanoseconds = 0;
	uint64_t resultStorageNanoseconds = 0;
	uint64_t candidateActions = 0;
	uint64_t duplicateActions = 0;
	uint64_t retainedActions = 0;

	BattleGymLegalActionProfile operator-(const BattleGymLegalActionProfile & before) const
	{
		return {
			calls - before.calls,
			totalNanoseconds - before.totalNanoseconds,
			availabilityNanoseconds - before.availabilityNanoseconds,
			fixedActionNanoseconds - before.fixedActionNanoseconds,
			movementNanoseconds - before.movementNanoseconds,
			movementReachabilityNanoseconds - before.movementReachabilityNanoseconds,
			movementReachabilityCalls - before.movementReachabilityCalls,
			movementEnumerationNanoseconds - before.movementEnumerationNanoseconds,
			meleeNanoseconds - before.meleeNanoseconds,
			meleeTargetFilterNanoseconds - before.meleeTargetFilterNanoseconds,
			meleeDirectionStageNanoseconds - before.meleeDirectionStageNanoseconds,
			meleeOriginPrefilterNanoseconds - before.meleeOriginPrefilterNanoseconds,
			meleeFromHexNanoseconds - before.meleeFromHexNanoseconds,
			meleeTargetsExamined - before.meleeTargetsExamined,
			meleeTargetsAttackable - before.meleeTargetsAttackable,
			meleeDirectionsChecked - before.meleeDirectionsChecked,
			meleeGeometryAccepted - before.meleeGeometryAccepted,
			meleeOriginPrefilterCalls - before.meleeOriginPrefilterCalls,
			meleeOriginPrefilterAvailable - before.meleeOriginPrefilterAvailable,
			meleeFromHexCalls - before.meleeFromHexCalls,
			meleeActions - before.meleeActions,
			rangedNanoseconds - before.rangedNanoseconds,
			supportingNanoseconds - before.supportingNanoseconds,
			walkAndCastNanoseconds - before.walkAndCastNanoseconds,
			heroSpellNanoseconds - before.heroSpellNanoseconds,
			resultStorageNanoseconds - before.resultStorageNanoseconds,
			candidateActions - before.candidateActions,
			duplicateActions - before.duplicateActions,
			retainedActions - before.retainedActions};
	}
};

inline thread_local BattleGymLegalActionProfile battleGymLegalActionProfile;

struct BattleGymForwardTransitionProfile
{
	static constexpr size_t actionTypeCount = static_cast<size_t>(EActionType::WALK_AND_CAST) + 1;
	uint64_t calls = 0;
	uint64_t totalNanoseconds = 0;
	uint64_t preparationNanoseconds = 0;
	uint64_t nativeActionNanoseconds = 0;
	uint64_t postActionNanoseconds = 0;
	uint64_t resultNanoseconds = 0;
	std::array<uint64_t, actionTypeCount> nativeActionCalls{};
	std::array<uint64_t, actionTypeCount> nativeActionNanosecondsByType{};

	BattleGymForwardTransitionProfile operator-(const BattleGymForwardTransitionProfile & before) const
	{
		BattleGymForwardTransitionProfile result;
		result.calls = calls - before.calls;
		result.totalNanoseconds = totalNanoseconds - before.totalNanoseconds;
		result.preparationNanoseconds = preparationNanoseconds - before.preparationNanoseconds;
		result.nativeActionNanoseconds = nativeActionNanoseconds - before.nativeActionNanoseconds;
		result.postActionNanoseconds = postActionNanoseconds - before.postActionNanoseconds;
		result.resultNanoseconds = resultNanoseconds - before.resultNanoseconds;
		for(size_t index = 0; index < actionTypeCount; ++index)
		{
			result.nativeActionCalls[index] = nativeActionCalls[index] - before.nativeActionCalls[index];
			result.nativeActionNanosecondsByType[index] = nativeActionNanosecondsByType[index]
				- before.nativeActionNanosecondsByType[index];
		}
		return result;
	}
};

inline thread_local BattleGymForwardTransitionProfile battleGymForwardTransitionProfile;

struct BattleGymPackApplyProfile
{
	uint64_t calls = 0;
	uint64_t nanoseconds = 0;

	BattleGymPackApplyProfile operator-(const BattleGymPackApplyProfile & before) const
	{
		return {calls - before.calls, nanoseconds - before.nanoseconds};
	}
};

inline thread_local BattleGymPackApplyProfile battleGymPackApplyProfile;
#endif

/// Synchronous battle-only policy interface over VCMI's native battle engine.
/// The owner keeps the scenario/game objects alive; this class owns snapshots
/// used by step/undo and can also apply forward-only rollout actions.
class BattleGymSession final
{
public:
	BattleGymSession(CGameState & state, CGameHandler & gameHandler, GameRandomizer & randomizer, BattleID battleID,
		uint64_t seed, uint64_t compatibilityFingerprint = 0)
		: state(state), gameHandler(gameHandler), randomizer(randomizer), battleID(battleID),
		  compatibilityFingerprint(compatibilityFingerprint),
		  gymActionRandomizer(std::make_unique<CRandomGenerator>(static_cast<int>(seed % 2147483647ull)))
	{
		if(!battle())
			throw std::runtime_error("BattleGymSession requires an active VCMI battle");
		gymActionRandomizerData = serializeGymActionRandomizer();
		preparePendingCreatureSpell();
		initialState = snapshot();
	}

	BattleGymObservation observation(bool includeLosslessBonusData = false,
		bool includePersistentScriptState = false, bool includeBonusDetails = false,
		bool includeSharedBonusSourceGraph = false, bool includeDeterministicRngState = false) const
	{
		const auto * current = battle();
		if(!current)
			throw std::runtime_error("The battle has left the active battle list");

		BattleGymObservation result;
		if(includeDeterministicRngState)
			result.deterministicRngStateSerialized = serializeDeterministicRngState();
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		using ObservationClock = std::chrono::steady_clock;
		const auto profileStart = ObservationClock::now();
		auto profileMark = profileStart;
		const auto profileAccumulate = [&profileMark](uint64_t & counter)
		{
			const auto now = ObservationClock::now();
			counter += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - profileMark).count());
			profileMark = now;
		};
#endif
		result.units.reserve(current->stacks.size());
		std::unordered_map<const Bonus *, std::shared_ptr<const BattleGymEffectiveBonusDetails>> effectiveBonusDetailsCache;
		if(includeBonusDetails)
			effectiveBonusDetailsCache.reserve(current->stacks.size() * 8);
		if(includePersistentScriptState)
		{
#if SCRIPTING_ENABLED
			const auto scriptState = gameHandler.saveServerScriptStateForBattleSnapshot().toCompactString();
			result.persistentScriptStateSerialized.assign(scriptState.begin(), scriptState.end());
#endif
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileAccumulate(battleGymObservationProfile.contextNanoseconds);
#endif
		if(includeBonusDetails)
			result.battleEffectiveBonuses = effectiveBonusObservation(*current, &effectiveBonusDetailsCache);
		if(includeLosslessBonusData)
		{
			result.battleEffectiveBonusSerialized = serializeEffectiveBonusObservation(*current);
			if(!includeSharedBonusSourceGraph)
				result.battleSourceBonusGraphSerialized = serializeBonusSourceGraphObservation(*current);
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileAccumulate(battleGymObservationProfile.bonusDetailNanoseconds);
#endif
		result.battleId = current->getBattleID().getNum();
		result.round = current->battleGetRound();
		result.tacticsDistance = current->battleGetTacticDist();
		result.tacticsSide = static_cast<int8_t>(current->battleGetTacticsSide());
		result.battlefield = static_cast<int32_t>(current->battleGetBattlefieldType());
		result.terrain = static_cast<int32_t>(current->battleTerrainType());
		result.townId = current->townID.getNum();
		result.battleLocation = {current->tile.x, current->tile.y, current->tile.z};
		result.replayAllowed = current->replayAllowed;
		const auto layout = current->getLayout();
		for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const auto index = static_cast<size_t>(side);
			for(size_t slot = 0; slot < layout.units[side].size(); ++slot)
				result.layoutUnitPositions[index][slot] = layout.units[side][slot].toInt();
			for(size_t slot = 0; slot < layout.warMachines[side].size(); ++slot)
				result.layoutWarMachinePositions[index][slot] = layout.warMachines[side][slot].toInt();
			result.layoutCommanderPositions[index] = layout.commanders[side].toInt();
		}
		result.layoutFlags = {layout.tacticsAllowed, layout.obstaclesAllowed};
		result.gateState = static_cast<int8_t>(current->battleGetGateState());

		if(const auto winner = terminalWinner())
			result.winner = static_cast<int8_t>(*winner);

		if(result.tacticsDistance > 0)
		{
			const auto side = current->battleGetTacticsSide();
			result.currentSide = static_cast<int8_t>(side);
			result.currentPlayer = current->sideToPlayer(side).getNum();
		}
		else if(const auto * active = current->battleActiveUnit())
		{
			result.activeStackId = active->unitId();
			const auto player = current->battleGetOwner(active);
			result.currentPlayer = player.getNum();
			result.currentSide = static_cast<int8_t>(current->playerToSide(player));
		}
		if(pendingCreatureSpell)
		{
			result.pendingCreatureSpellStack = pendingCreatureSpellStack;
			result.pendingCreatureSpell = pendingCreatureSpell->getNum();
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileAccumulate(battleGymObservationProfile.contextNanoseconds);
#endif
		static thread_local const CSelector activeSpellBonusSelector = Selector::sourceType()(BonusSource::SPELL_EFFECT)
			.And(CSelector([](const Bonus * bonus)
			{
				const auto spell = bonus->sid.as<SpellID>().toSpell();
				return bonus->type != BonusType::NONE && spell && !spell->isAdventure();
			}));

		for(const auto & stack : current->stacks)
		{
			BattleGymUnitObservation unit;
			unit.id = stack->unitId();
			unit.creatureId = stack->creatureId().getNum();
			unit.owner = stack->unitOwner().getNum();
			unit.controller = current->battleGetOwner(stack.get()).getNum();
			unit.slot = stack->unitSlot().getNum();
			unit.side = static_cast<int8_t>(stack->unitSide());
			unit.position = stack->getPosition().toInt();
			unit.initialPosition = stack->initialPosition.toInt();
			unit.hasBaseStack = stack->base != nullptr;
			unit.stackLevel = static_cast<int32_t>(stack->level());
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitIdentityNanoseconds);
#endif
			unit.count = stack->getCount();
			unit.firstHP = stack->getFirstHPleft();
			unit.totalHealth = stack->getAvailableHealth();
			unit.shots = stack->shots.available();
			unit.totalShots = stack->shots.total();
			unit.casts = stack->casts.available();
			unit.speed = stack->getMovementRange();
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitHealthNanoseconds);
#endif
			// Prime the pinned attack/defense bonus cache from one shared
			// PRIMARY_SKILL list; the native getters below still apply frenzy.
			(void)stack->getAttackDefenseBonusValues();
			unit.attack = stack->getAttack(false);
			unit.defense = stack->getDefense(false);
			unit.morale = stack->valOfBonuses(BonusType::MORALE);
			unit.luck = stack->valOfBonuses(BonusType::LUCK);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitStatNanoseconds);
#endif
			const auto retaliationCache = stack->counterAttacks.getTotalCacheForSnapshot();
			const auto damageValues = stack->getDamageValues();
			unit.combatStats[0] = damageValues[0];
			unit.combatStats[1] = damageValues[1];
			unit.combatStats[2] = damageValues[2];
			unit.combatStats[3] = damageValues[3];
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitDamageNanoseconds);
#endif
			unit.combatStats[4] = stack->getAttack(true);
			unit.combatStats[5] = stack->getDefense(true);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitRangedNanoseconds);
#endif
			unit.combatStats[6] = stack->getTotalAttacks(false);
			unit.combatStats[7] = stack->getTotalAttacks(true);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitAttackCountNanoseconds);
#endif
			unit.combatStats[8] = stack->counterAttacks.available();
			unit.combatStats[9] = stack->counterAttacks.total();
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitRetaliationNanoseconds);
#endif
			unit.runtimeCounters = {
				stack->unitBaseAmount(), stack->getKilled(), stack->health.getResurrected(),
				stack->health.getFullUnitsForSnapshot(), stack->casts.getUsedForSnapshot(), stack->shots.getUsedForSnapshot(),
				stack->counterAttacks.getUsedForSnapshot(), stack->getInitiative(0),
				stack->getInitiative(1), static_cast<int32_t>(stack->battleQueuePhase(0)), retaliationCache};
			unit.capabilities = {
				stack->canMove(), stack->canShoot(), stack->canCast(), stack->ableToRetaliate(),
				stack->isFrozen(), stack->isHypnotized(), stack->isInvincible(), stack->isGhost(),
				stack->isShooter(), stack->canShootBlocked()};
			unit.runtimeFlags = {
				stack->movedThisRound, stack->defendingAnim, stack->drainedMana, stack->fear,
				stack->hadMorale, stack->castSpellThisTurn, stack->ghostPending, stack->summoned,
				stack->hasClone(), stack->ghost};
			// VCMI's retaliation total lazily updates a stateful per-round cache.
			// Keep observations read-only by restoring that cache after querying it.
			stack->counterAttacks.setTotalCacheForSnapshot(retaliationCache);
			unit.cloneId = stack->cloneID;
			unit.alive = stack->alive();
			unit.doubleWide = stack->doubleWide();
			unit.defending = stack->defending;
			unit.waiting = stack->waiting;
			unit.waitedThisTurn = stack->waitedThisTurn;
			unit.cloned = stack->cloned;
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitRuntimeNanoseconds);
#endif
			const auto activeSpellBonuses = stack->getBonuses(activeSpellBonusSelector, "gym_active_spell_effect_details");
			unit.activeSpells.reserve(activeSpellBonuses->size());
			unit.activeSpellEffectStats.reserve(activeSpellBonuses->size());
			if(includeBonusDetails)
				unit.activeSpellEffects.reserve(activeSpellBonuses->size());
			for(const auto & bonus : *activeSpellBonuses)
			{
				const int32_t spellID = bonus->sid.as<SpellID>().getNum();
				if(std::find(unit.activeSpells.begin(), unit.activeSpells.end(), spellID) == unit.activeSpells.end())
					unit.activeSpells.push_back(spellID);
				BattleGymUnitObservation::SpellEffect effect;
				effect.stats = {
					spellID, static_cast<int32_t>(bonus->type), bonus->subtype.getNum(),
					bonus->val, static_cast<int32_t>(bonus->valType), static_cast<int32_t>(bonus->duration),
					bonus->turnsRemain, static_cast<int32_t>(bonus->source), static_cast<int32_t>(bonus->targetSourceType),
					static_cast<int32_t>(bonus->effectRange), static_cast<int32_t>(bonus->hidden),
					static_cast<int32_t>(static_cast<bool>(bonus->limiter)),
					static_cast<int32_t>(static_cast<bool>(bonus->propagator)),
					static_cast<int32_t>(static_cast<bool>(bonus->updater)),
					static_cast<int32_t>(static_cast<bool>(bonus->propagationUpdater)),
					static_cast<int32_t>(static_cast<bool>(bonus->parameters))};
				unit.activeSpellEffectStats.push_back(effect.stats);
				if(!includeBonusDetails)
					continue;
				effect.subtype = bonus->subtype.toString();
				effect.stacking = bonus->stacking;
				unit.activeSpellEffects.push_back(std::move(effect));
			}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.activeSpellNanoseconds);
#endif
			if(includeBonusDetails)
				unit.effectiveBonuses = effectiveBonusObservation(*stack, &effectiveBonusDetailsCache);
			if(includeLosslessBonusData)
			{
				unit.effectiveBonusSerialized = serializeEffectiveBonusObservation(*stack);
				if(!includeSharedBonusSourceGraph)
					unit.sourceBonusGraphSerialized = serializeBonusSourceGraphObservation(*stack);
			}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.bonusDetailNanoseconds);
#endif
			result.units.push_back(std::move(unit));
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.unitContainerNanoseconds);
#endif
		}

		const auto allObstacles = current->battleGetAllObstacles();
		result.obstacles.reserve(allObstacles.size());
		for(const auto & obstacle : allObstacles)
		{
			BattleGymObstacleObservation item;
			item.id = obstacle->uniqueID;
			item.type = obstacle->ID;
			item.obstacleType = static_cast<int8_t>(obstacle->obstacleType);
			item.position = obstacle->pos.toInt();
			item.spellState.fill(-1);
			if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get()))
			{
				item.spellCreated = true;
				item.spellState = {
					spellObstacle->getTrigger().getNum(), spellObstacle->turnsRemaining,
					spellObstacle->casterSpellPower, spellObstacle->spellLevel, spellObstacle->minimalDamage,
					static_cast<int32_t>(spellObstacle->casterSide), static_cast<int32_t>(spellObstacle->hidden),
					static_cast<int32_t>(spellObstacle->passable), static_cast<int32_t>(spellObstacle->trap),
					static_cast<int32_t>(spellObstacle->removeOnTrigger), static_cast<int32_t>(spellObstacle->revealed),
					static_cast<int32_t>(spellObstacle->nativeVisible)};
			}
			for(const auto & hex : obstacle->getAffectedTiles())
				item.affectedHexes.push_back(hex.toInt());
			result.obstacles.push_back(std::move(item));
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileAccumulate(battleGymObservationProfile.obstacleNanoseconds);
#endif

		const auto fortifications = current->battleGetFortifications();
		for(int part = 0; part < result.wallStates.size(); ++part)
			result.wallStates[part] = static_cast<int32_t>(current->battleGetWallState(static_cast<EWallPart>(part)));
		result.wallsHealth = fortifications.wallsHealth;
		result.citadelHealth = fortifications.citadelHealth;
		result.upperTowerHealth = fortifications.upperTowerHealth;
		result.lowerTowerHealth = fortifications.lowerTowerHealth;
		result.hasMoat = fortifications.hasMoat;
		if(const auto * town = current->battleGetDefendedTown())
		{
			if(const auto * faction = town->getFaction())
				result.townFactionId = faction->getId().getNum();
			for(const auto & buildingID : town->getBuildings())
				result.townBuildings.push_back(buildingID.getNum());
			const auto towerDamage = town->getTowerDamageRange();
			const auto keepDamage = town->getKeepDamageRange();
			result.siegeTowerDamageRanges = {towerDamage.min, towerDamage.max, keepDamage.min, keepDamage.max};
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileAccumulate(battleGymObservationProfile.siegeNanoseconds);
#endif
		for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const auto index = static_cast<size_t>(side);
			const auto & sideInfo = current->getSide(side);
			result.sidePlayerColors[index] = sideInfo.color.getNum();
			result.sideHeroObjectIds[index] = sideInfo.heroID.getNum();
			result.sideArmyObjectIds[index] = sideInfo.armyObjectID.getNum();
			result.sideState[index] = {
				static_cast<int32_t>(sideInfo.castSpellsCount), sideInfo.enchanterCounter,
				sideInfo.initialMana, sideInfo.additionalMana};
			const auto usedSpells = current->getUsedSpells(side);
			result.usedSpells[index].reserve(usedSpells.size());
			for(const auto spell : usedSpells)
				result.usedSpells[index].push_back(spell.getNum());
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.sideNanoseconds);
#endif
			if(const auto * army = current->getSideArmy(side))
			{
				if(includeBonusDetails)
					result.armyEffectiveBonuses[index] = effectiveBonusObservation(*army, &effectiveBonusDetailsCache);
				if(includeLosslessBonusData)
				{
					result.armyEffectiveBonusSerialized[index] = serializeEffectiveBonusObservation(*army);
					if(!includeSharedBonusSourceGraph)
						result.armySourceBonusGraphSerialized[index] = serializeBonusSourceGraphObservation(*army);
				}
			}
			const auto * hero = current->getSideHero(side);
			if(hero)
			{
				if(includeBonusDetails)
					result.heroEffectiveBonuses[index] = effectiveBonusObservation(*hero, &effectiveBonusDetailsCache);
				if(includeLosslessBonusData)
				{
					result.heroEffectiveBonusSerialized[index] = serializeEffectiveBonusObservation(*hero);
					if(!includeSharedBonusSourceGraph)
						result.heroSourceBonusGraphSerialized[index] = serializeBonusSourceGraphObservation(*hero);
				}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				profileAccumulate(battleGymObservationProfile.bonusDetailNanoseconds);
#endif
				result.heroIds[index] = hero->id.getNum();
				result.heroTypeIds[index] = hero->getHeroTypeID().getNum();
				for(int skill = 0; skill < result.heroPrimarySkills[index].size(); ++skill)
					result.heroPrimarySkills[index][skill] = hero->getPrimSkillLevel(PrimarySkill(skill));
				result.heroSecondarySkills[index].reserve(hero->secSkills.size());
				for(const auto & skill : hero->secSkills)
				{
					const auto skillID = skill.first;
					const int level = hero->getSecSkillLevel(skillID);
					if(level > 0)
						result.heroSecondarySkills[index].push_back({skillID.getNum(), level});
				}
				result.heroMorale[index] = hero->moraleVal();
				result.heroLuck[index] = hero->luckVal();
				result.heroMana[index] = hero->mana;
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				profileAccumulate(battleGymObservationProfile.sideNanoseconds);
#endif
				const auto availableSpells = availableHeroSpells(hero);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				profileAccumulate(battleGymObservationProfile.heroSpellNanoseconds);
#endif
				result.heroSpells[index].reserve(availableSpells.size());
				for(const auto * spell : availableSpells)
					result.heroSpells[index].push_back(spell->id.getNum());
				for(ArtifactPosition slot(0); slot < ArtifactPosition::BACKPACK_START; ++slot)
					if(const auto * artifact = hero->getArt(slot))
						result.heroArtifacts[index].push_back({slot.getNum(), artifact->getTypeId().getNum(),
							artifact->getId().getNum(), artifact->getCharges()});
				for(size_t backpackIndex = 0; backpackIndex < hero->artifactsInBackpack.size(); ++backpackIndex)
					if(const auto * artifact = hero->artifactsInBackpack[backpackIndex].getArt())
						result.heroArtifacts[index].push_back({
							ArtifactPosition::BACKPACK_START + static_cast<int32_t>(backpackIndex),
							artifact->getTypeId().getNum(), artifact->getId().getNum(), artifact->getCharges()});
			}
			if(const auto * player = state.getPlayerState(current->getSidePlayer(side)))
			{
				result.playerGold[index] = player->resources[EGameResID::GOLD];
				for(size_t resource = 0; resource < GameConstants::RESOURCE_QUANTITY; ++resource)
					result.playerResources[index][resource] = player->resources[resource];
			}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			profileAccumulate(battleGymObservationProfile.sideNanoseconds);
#endif
		}
		if(includeSharedBonusSourceGraph)
		{
			std::vector<const CBonusSystemNode *> roots{current};
			roots.reserve(5 + current->stacks.size());
			for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
			{
				roots.push_back(current->getSideArmy(side));
				roots.push_back(current->getSideHero(side));
			}
			for(const auto & stack : current->stacks)
				roots.push_back(stack.get());
			result.bonusSourceGraphBundleSerialized = serializeBonusSourceGraphBundleObservation(
				roots, &result.bonusSourceGraphRoots);
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto profileEnd = ObservationClock::now();
		battleGymObservationProfile.totalNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileEnd - profileStart).count());
		++battleGymObservationProfile.calls;
	#endif
		return result;
	}

	std::vector<BattleAction> legalActions() const
	{
		return legalActionsView();
	}

	/// Reference view for native tree search. It remains valid until this
	/// session successfully steps, restores, or undoes the current state.
	const std::vector<BattleAction> & legalActionsView() const
	{
		if(legalActionsCache)
			return *legalActionsCache;
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		using LegalActionClock = std::chrono::steady_clock;
		struct ProfileScope
		{
			BattleGymLegalActionProfile & profile;
			LegalActionClock::time_point start;
			~ProfileScope()
			{
				profile.totalNanoseconds += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					LegalActionClock::now() - start).count());
				++profile.calls;
			}
		} profileScope{battleGymLegalActionProfile, LegalActionClock::now()};
		auto measureStage = [](uint64_t & elapsed, const auto & operation)
		{
			const auto start = LegalActionClock::now();
			operation();
			elapsed += static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(LegalActionClock::now() - start).count());
		};
	#endif
		auto * current = battle();
		if(!current || terminalWinner())
		{
			legalActionsCache = std::make_shared<const std::vector<BattleAction>>();
			legalActionIndexCache.emplace();
			return *legalActionsCache;
		}

		std::vector<BattleAction> result;
		result.reserve(128);
		ActionHashIndex unique;
		auto add = [&](BattleAction action)
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			++battleGymLegalActionProfile.candidateActions;
		#endif
			result.push_back(std::move(action));
			if(!insertActionIndex(unique, result, result.size() - 1))
			{
				result.pop_back();
			#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				++battleGymLegalActionProfile.duplicateActions;
			#endif
			}
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			else
				++battleGymLegalActionProfile.retainedActions;
		#endif
		};
		auto storeResult = [&]() -> const std::vector<BattleAction> &
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.resultStorageNanoseconds, [&]
			{
		#endif
				legalActionsCache = std::make_shared<const std::vector<BattleAction>>(std::move(result));
				legalActionIndexCache = std::move(unique);
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
		#endif
			return *legalActionsCache;
		};

		const auto tacticsDistance = current->battleGetTacticDist();
		if(tacticsDistance > 0)
		{
			const BattleSide side = current->battleGetTacticsSide();
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.fixedActionNanoseconds, [&]
			{
		#endif
			add(BattleAction::makeEndOFTacticPhase(side));
			appendEndActions(*current, side, add);
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
			measureStage(battleGymLegalActionProfile.movementNanoseconds, [&]
			{
		#endif
			for(const auto & stack : current->stacks)
			{
				if(!stack->alive() || stack->unitSide() != side || stack->getMovementRange() == 0)
					continue;
				const auto availableHexes = current->battleGetAvailableHexes(stack.get(), false);
				for(const auto & tile : availableHexes)
				{
					const auto destination = current->toWhichHexMove(availableHexes, stack.get(), tile);
					if(destination.isValid() && destination != stack->getPosition())
						add(BattleAction::makeMove(stack.get(), destination));
				}
			}
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
		#endif
			return storeResult();
		}

		const auto * active = current->battleActiveUnit();
		if(!active)
		{
			return storeResult();
		}
		const auto * stack = current->battleGetStackByID(active->unitId());
		if(!stack)
		{
			return storeResult();
		}
		const PlayerColor player = current->battleGetOwner(active);
		const BattleSide actorSide = current->playerToSide(player);
		std::optional<BattleHexArray> availableHexes;
		auto getAvailableHexes = [&]() -> const BattleHexArray &
		{
			if(!availableHexes)
			{
			#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				measureStage(battleGymLegalActionProfile.movementReachabilityNanoseconds, [&]
				{
			#endif
				availableHexes.emplace(current->battleGetAvailableHexesForMovement(stack));
			#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				++battleGymLegalActionProfile.movementReachabilityCalls;
				});
			#endif
			}
			return *availableHexes;
		};
		std::optional<SpellID> selectedRandomSpell;
		if(pendingCreatureSpell && pendingCreatureSpellStack == stack->unitId())
			selectedRandomSpell = pendingCreatureSpell;
		ClientActionAvailability clientActions;
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		measureStage(battleGymLegalActionProfile.availabilityNanoseconds, [&]
		{
	#endif
		clientActions = getClientActionAvailability(*current, stack, selectedRandomSpell);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		});
		measureStage(battleGymLegalActionProfile.fixedActionNanoseconds, [&]
		{
	#endif

		add(BattleAction::makeDefend(stack));
		// Match the pinned VCMI client: WAIT is unavailable in tactics mode and
		// after this unit has already waited during the current round.
		if(!stack->waitedThisTurn)
			add(BattleAction::makeWait(stack));
	appendEndActions(*current, actorSide, add);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		});
	#endif

		if(clientActions.moveStack)
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.movementNanoseconds, [&]
			{
		#endif
			const auto & available = getAvailableHexes();
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.movementEnumerationNanoseconds, [&]
			{
			#endif
			for(const auto & tile : available)
			{
				const auto destination = current->toWhichHexMove(available, stack, tile);
				if(destination.isValid() && destination != stack->getPosition())
					add(BattleAction::makeMove(stack, destination));
			}
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
			});
		#endif
		}

		if(clientActions.meleeAttack)
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.meleeNanoseconds, [&]
			{
		#endif
			appendMeleeActions(*current, stack, getAvailableHexes(), add);
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
		#endif
		}
		if(clientActions.shoot)
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			measureStage(battleGymLegalActionProfile.rangedNanoseconds, [&]
			{
		#endif
			appendRangedActions(*current, stack, add);
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			});
		#endif
		}
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		measureStage(battleGymLegalActionProfile.supportingNanoseconds, [&]
		{
	#endif
		if(clientActions.heal)
			appendHealActions(*current, stack, player, add);
		if(clientActions.catapult)
			appendCatapultActions(*current, stack, add);
		{
			appendCreatureSpells(*current, stack, player, actorSide, clientActions, add);
		}
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		});
		measureStage(battleGymLegalActionProfile.walkAndCastNanoseconds, [&]
		{
	#endif
		if(clientActions.walkAndSpellcast)
		{
			appendWalkAndCastActions(*current, stack, getAvailableHexes(), add);
		}
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		});
		measureStage(battleGymLegalActionProfile.heroSpellNanoseconds, [&]
		{
	#endif
		{
		appendHeroSpells(*current, player, actorSide, add);
		}
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		});
	#endif
		return storeResult();
	}

	BattleGymStepResult step(size_t actionIndex)
	{
		const auto & actions = legalActionsView();
		if(actionIndex >= actions.size())
			throw std::out_of_range("BattleGymSession action index is outside legal_actions()");
		if(!battle() || terminalWinner())
			throw std::logic_error("Cannot step a finished battle");
		return stepKnownLegalAction(actions[actionIndex]);
	}

	/// Apply a complete BattleAction only when it is present in this state's
	/// native candidate list. A hash index keeps this check cheap for large,
	/// spell-heavy action lists.
	BattleGymStepResult step(const BattleAction & action)
	{
		if(!battle() || terminalWinner())
			throw std::logic_error("Cannot step a finished battle");
		if(!containsLegalAction(action))
			return result();
		return stepKnownLegalAction(action);
	}

	/// Capture native battle state. Search code may opt into carrying the
	/// already-generated action list when it knows the runtime has not been
	/// mutated outside this session.
	BattleSnapshot snapshot(bool preserveLegalActions = false) const
	{
		return captureSnapshot(preserveLegalActions);
	}

private:
	BattleSnapshot captureSnapshot(bool preserveLegalActions) const
	{
		auto * current = const_cast<BattleInfo *>(battle());
		if(!current)
			throw std::logic_error("Snapshots are only available while the battle is active");
		auto value = BattleSnapshot::capture(*current, gameHandler, randomizer, compatibilityFingerprint,
			gymActionRandomizerData);
		if(pendingCreatureSpell)
		{
			value.hasPendingCreatureSpell = true;
			value.pendingCreatureSpellStack = pendingCreatureSpellStack;
			value.pendingCreatureSpell = pendingCreatureSpell->getNum();
		}
		if(preserveLegalActions && legalActionsCache)
		{
			value.cachedLegalActions = legalActionsCache;
			value.cachedLegalActionsFingerprint = value.fingerprint();
		}
		return value;
	}

public:

	/// Apply a current legal action without recording an implicit undo frame.
	/// Search callers can retain a parent snapshot and restore it after a rollout,
	/// avoiding one full snapshot capture and restore for every edge.
	BattleGymStepResult stepForward(size_t actionIndex)
	{
		const auto & actions = legalActionsView();
		if(actionIndex >= actions.size())
			throw std::out_of_range("BattleGymSession forward action index is outside legal_actions()");
		return stepForwardKnownLegal(actions[actionIndex]);
	}

	/// This path only accepts an action from the current candidate list. A stale
	/// or arbitrary action is rejected before VCMI state changes. Since the
	/// caller owns rollback, an unexpected rejection by VCMI is a logic error.
	BattleGymStepResult stepForward(const BattleAction & action)
	{
		if(!battle() || terminalWinner())
			throw std::logic_error("Cannot step a finished battle");
		if(!containsLegalAction(action))
			return result();
		return stepForwardKnownLegal(action);
	}

	void reset()
	{
		if(!initialState)
			throw std::logic_error("BattleGymSession has no reset state");
		restore(*initialState);
	}

	void restore(const BattleSnapshot & snapshot)
	{
		if(snapshot.battleID != battleID)
			throw std::invalid_argument("Snapshot belongs to a different battle");
		restoreSnapshotData(snapshot);
		undoStack.clear();
	}

	bool undo()
	{
		if(undoStack.empty())
			return false;
		auto parent = std::move(undoStack.back());
		undoStack.pop_back();
		restoreSnapshotData(parent.snapshot);
		legalActionsCache = std::move(parent.legalActions);
		legalActionIndexCache = std::move(parent.legalActionIndex);
		return true;
	}

	BattleGymStepResult status() const { return result(); }

	uint64_t stateHash() const
	{
		auto * current = battle();
		if(!current)
			throw std::logic_error("Cannot hash a battle outside the active battle list");

		uint64_t hash = captureSnapshot(false).fingerprint();
		auto mixBytes = [&hash](const void * data, size_t size)
		{
			const auto * bytes = static_cast<const uint8_t *>(data);
			for(size_t i = 0; i < size; ++i)
			{
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		};

		if(const auto winner = terminalWinner())
		{
			const int8_t winnerValue = static_cast<int8_t>(*winner);
			mixBytes(&winnerValue, sizeof(winnerValue));
			for(const auto & query : gameHandler.queries->allQueries())
			{
				auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
				if(!battleQuery || battleQuery->battleID != battleID || !battleQuery->result)
					continue;
				SnapshotBytes bytes;
				BinarySerializer serializer(&bytes);
				serializer.version = ESerializationVersion::CURRENT;
				serializer & *battleQuery->result;
				mixBytes(bytes.data.data(), bytes.data.size());
				break;
			}
		}
		return hash;
	}

private:
	struct ActionHashIndexSlot
	{
		uint64_t hash = 0;
		size_t actionIndex = std::numeric_limits<size_t>::max();
	};

	/// Compact open-addressed index shared by candidate de-duplication and
	/// action membership checks. Unlike unordered_multimap, it allocates no node
	/// per candidate and stores complete hashes so collisions still use
	/// sameAction() as the authority.
	struct ActionHashIndex
	{
		std::vector<ActionHashIndexSlot> slots;
		size_t size = 0;
	};

	struct UndoFrame
	{
		BattleSnapshot snapshot;
		std::shared_ptr<const std::vector<BattleAction>> legalActions;
		std::optional<ActionHashIndex> legalActionIndex;
	};

	struct ClientActionAvailability
	{
		bool moveStack = false;
		bool meleeAttack = false;
		bool shoot = false;
		bool heal = false;
		bool catapult = false;
		bool walkAndSpellcast = false;
		bool randomGenieSpell = false;
		std::vector<SpellID> creatureSpells;
	};

	BattleInfo * battle() const { return state.getBattle(battleID); }

	static void placeActionIndexSlot(std::vector<ActionHashIndexSlot> & slots, const ActionHashIndexSlot & slot)
	{
		const size_t mask = slots.size() - 1;
		size_t position = static_cast<size_t>(slot.hash) & mask;
		while(slots[position].actionIndex != std::numeric_limits<size_t>::max())
			position = (position + 1) & mask;
		slots[position] = slot;
	}

	static void growActionIndex(ActionHashIndex & index, size_t capacity)
	{
		std::vector<ActionHashIndexSlot> expanded(capacity);
		for(const auto & slot : index.slots)
			if(slot.actionIndex != std::numeric_limits<size_t>::max())
				placeActionIndexSlot(expanded, slot);
		index.slots = std::move(expanded);
	}

	static bool insertActionIndex(ActionHashIndex & index, const std::vector<BattleAction> & actions,
		size_t actionIndex)
	{
		if(index.slots.empty())
			index.slots.resize(256);
		if((index.size + 1) * 2 > index.slots.size())
			growActionIndex(index, index.slots.size() * 2);

		const uint64_t hash = actionHash(actions[actionIndex]);
		const size_t mask = index.slots.size() - 1;
		size_t position = static_cast<size_t>(hash) & mask;
		while(index.slots[position].actionIndex != std::numeric_limits<size_t>::max())
		{
			const auto & slot = index.slots[position];
			if(slot.hash == hash && sameAction(actions[slot.actionIndex], actions[actionIndex]))
				return false;
			position = (position + 1) & mask;
		}
		index.slots[position] = {hash, actionIndex};
		++index.size;
		return true;
	}

	static bool containsActionIndex(const ActionHashIndex & index, const std::vector<BattleAction> & actions,
		const BattleAction & action)
	{
		if(index.slots.empty())
			return false;
		const uint64_t hash = actionHash(action);
		const size_t mask = index.slots.size() - 1;
		size_t position = static_cast<size_t>(hash) & mask;
		while(index.slots[position].actionIndex != std::numeric_limits<size_t>::max())
		{
			const auto & slot = index.slots[position];
			if(slot.hash == hash && sameAction(actions[slot.actionIndex], action))
				return true;
			position = (position + 1) & mask;
		}
		return false;
	}

	bool containsLegalAction(const BattleAction & action) const
	{
		const auto & actions = legalActionsView();
		if(!legalActionIndexCache)
		{
			ActionHashIndex index;
			for(size_t actionIndex = 0; actionIndex < actions.size(); ++actionIndex)
				insertActionIndex(index, actions, actionIndex);
			legalActionIndexCache = std::move(index);
		}
		return containsActionIndex(*legalActionIndexCache, actions, action);
	}

	std::shared_ptr<const std::vector<std::byte>> serializeGymActionRandomizer() const
	{
		SnapshotBytes bytes;
		BinarySerializer serializer(&bytes);
		serializer.version = ESerializationVersion::CURRENT;
		gymActionRandomizer->serialize(serializer);
		return std::make_shared<const std::vector<std::byte>>(std::move(bytes.data));
	}

	std::vector<uint8_t> serializeDeterministicRngState() const
	{
		SnapshotBytes handlerBytes;
		BinarySerializer handlerSerializer(&handlerBytes);
		handlerSerializer.version = ESerializationVersion::CURRENT;
		randomizer.serialize(handlerSerializer);
		if(!gymActionRandomizerData)
			throw std::logic_error("Battle Gym client-action RNG state is unavailable");

		SnapshotBytes stateBytes;
		BinarySerializer serializer(&stateBytes);
		serializer.version = ESerializationVersion::CURRENT;
		uint32_t formatVersion = 1;
		serializer & formatVersion;
		serializer & handlerBytes.data;
		serializer & *gymActionRandomizerData;

		std::vector<uint8_t> result;
		result.reserve(stateBytes.data.size());
		for(const auto value : stateBytes.data)
			result.push_back(std::to_integer<uint8_t>(value));
		return result;
	}

	void restoreSnapshotData(const BattleSnapshot & value)
	{
		legalActionsCache.reset();
		legalActionIndexCache.reset();
		const bool cachedActionsMatchSnapshot = value.cachedLegalActions
			&& value.cachedLegalActionsFingerprint == value.fingerprint();
		if(!value.gymActionRandomizerData)
			throw std::invalid_argument("Battle Gym snapshot is missing its client-action RNG state");
		value.restore(state, gameHandler, randomizer, compatibilityFingerprint, &gymActionRandomizer);
		gymActionRandomizerData = value.gymActionRandomizerData;
		pendingCreatureSpell.reset();
		pendingCreatureSpellStack = 0;
		if(value.hasPendingCreatureSpell)
		{
			pendingCreatureSpellStack = value.pendingCreatureSpellStack;
			pendingCreatureSpell = SpellID(value.pendingCreatureSpell);
		}
		if(cachedActionsMatchSnapshot)
			legalActionsCache = value.cachedLegalActions;
	}

	void preparePendingCreatureSpell()
	{
		pendingCreatureSpell.reset();
		pendingCreatureSpellStack = 0;
		const auto * current = battle();
		if(!current || terminalWinner() || current->battleGetTacticDist() > 0)
			return;
		const auto * active = current->battleActiveUnit();
		const auto * stack = active ? current->battleGetStackByID(active->unitId()) : nullptr;
		if(!stack || !stack->canCast())
			return;
		const auto spellcasterBonuses = stack->getBonusesOfType(BonusType::SPELLCASTER);
		const bool hasWeightedSpell = std::any_of(spellcasterBonuses->begin(), spellcasterBonuses->end(), [](const auto & bonus)
		{
			return bonus->parameters && bonus->parameters->toNumber() > 0;
		});
		if(!hasWeightedSpell)
			return;
		const SpellID selected = current->getRandomCastedSpell(*gymActionRandomizer, stack);
		gymActionRandomizerData = serializeGymActionRandomizer();
		if(selected.hasValue())
		{
			pendingCreatureSpellStack = stack->unitId();
			pendingCreatureSpell = selected;
		}
	}

	bool isUnselectedWeightedSpellAction(const BattleInfo & current, const BattleAction & action) const
	{
		if(action.actionType != EActionType::MONSTER_SPELL)
			return false;
		const auto * stack = current.battleGetStackByID(action.stackNumber);
		if(!stack)
			return false;
		const auto weightedBonus = stack->getBonus(Selector::typeSubtype(BonusType::SPELLCASTER,
			BonusSubtypeID(action.spell)));
		if(!weightedBonus || !weightedBonus->parameters || weightedBonus->parameters->toNumber() <= 0)
			return false;
		return !pendingCreatureSpell || pendingCreatureSpellStack != stack->unitId()
			|| *pendingCreatureSpell != action.spell;
	}

	std::optional<BattleSide> terminalWinner() const
	{
		if(const auto * current = battle())
			if(const auto winner = current->battleIsFinished())
				return winner;
		if(const auto * result = nativeBattleResult())
			return result->winner;
		return std::nullopt;
	}

	const BattleResult * nativeBattleResult() const
	{
		for(const auto & query : gameHandler.queries->allQueries())
		{
			auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
			if(battleQuery && battleQuery->battleID == battleID && battleQuery->result)
				return &*battleQuery->result;
		}
		return nullptr;
	}

	BattleGymStepResult result(bool accepted = false, std::optional<BattleSide> rewardSide = std::nullopt) const
	{
		BattleGymStepResult value;
		value.accepted = accepted;
		if(const auto * current = battle())
		{
			if(const auto winner = terminalWinner())
			{
				value.terminated = true;
				value.winner = static_cast<int8_t>(*winner);
				if(rewardSide && *winner != BattleSide::NONE)
					value.reward = *winner == *rewardSide ? 1.0 : -1.0;
				if(const auto * nativeResult = nativeBattleResult())
				{
					value.resultType = static_cast<int8_t>(nativeResult->result);
					for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
					{
						const auto index = static_cast<size_t>(side);
						value.experience[index] = nativeResult->exp[side];
						for(const auto & [creature, killed] : nativeResult->casualties[side])
							value.casualties[index].push_back({creature.getNum(), killed});
					}
				}
			}
			if(value.terminated)
				return value;
			if(current->battleGetTacticDist() > 0)
				value.currentPlayer = current->sideToPlayer(current->battleGetTacticsSide()).getNum();
			else if(const auto * active = current->battleActiveUnit())
				value.currentPlayer = current->battleGetOwner(active).getNum();
		}
		return value;
	}

	BattleGymStepResult stepKnownLegalAction(const BattleAction & action)
	{
		const auto * current = battle();
		if(isUnselectedWeightedSpellAction(*current, action))
			return result();

		BattleSnapshot parent = captureSnapshot(false);
		const auto * active = current->battleActiveUnit();
		const PlayerColor player = current->battleGetTacticDist() > 0
			? current->sideToPlayer(current->battleGetTacticsSide())
			: current->battleGetOwner(active);
		const BattleSide actingSide = current->playerToSide(player);
		const bool accepted = gameHandler.battles->makePlayerBattleAction(battleID, player, action);
		if(!accepted)
		{
			auto parentActions = std::move(legalActionsCache);
			auto parentActionIndex = std::move(legalActionIndexCache);
			restoreSnapshotData(parent);
			legalActionsCache = std::move(parentActions);
			legalActionIndexCache = std::move(parentActionIndex);
			return result();
		}

		UndoFrame undoFrame;
		undoFrame.snapshot = std::move(parent);
		undoFrame.legalActions = std::move(legalActionsCache);
		undoFrame.legalActionIndex = std::move(legalActionIndexCache);
		legalActionsCache.reset();
		legalActionIndexCache.reset();
		undoStack.push_back(std::move(undoFrame));
		preparePendingCreatureSpell();
		return result(true, actingSide);
	}

	BattleGymStepResult stepForwardKnownLegal(const BattleAction & action)
	{
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		using ForwardTransitionClock = std::chrono::steady_clock;
		const auto transitionStart = ForwardTransitionClock::now();
	#endif
		if(!battle() || terminalWinner())
			throw std::logic_error("Cannot step a finished battle");
		const auto * current = battle();
		const auto * active = current->battleActiveUnit();
		const PlayerColor player = current->battleGetTacticDist() > 0
			? current->sideToPlayer(current->battleGetTacticsSide())
			: current->battleGetOwner(active);
		const BattleSide actingSide = current->playerToSide(player);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto nativeActionStart = ForwardTransitionClock::now();
		battleGymForwardTransitionProfile.preparationNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(nativeActionStart - transitionStart).count());
	#endif
		undoStack.clear();
		const bool accepted = gameHandler.battles->makePlayerBattleAction(battleID, player, action);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto postActionStart = ForwardTransitionClock::now();
		const auto nativeActionNanoseconds = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(postActionStart - nativeActionStart).count());
		battleGymForwardTransitionProfile.nativeActionNanoseconds += nativeActionNanoseconds;
		const size_t actionTypeIndex = static_cast<size_t>(action.actionType);
		if(actionTypeIndex < BattleGymForwardTransitionProfile::actionTypeCount)
		{
			++battleGymForwardTransitionProfile.nativeActionCalls[actionTypeIndex];
			battleGymForwardTransitionProfile.nativeActionNanosecondsByType[actionTypeIndex] += nativeActionNanoseconds;
		}
	#endif
		if(!accepted)
		{
			legalActionsCache.reset();
			legalActionIndexCache.reset();
			throw std::logic_error("VCMI rejected a current legal action on the forward-only step path; restore a caller-owned snapshot");
		}
		legalActionsCache.reset();
		legalActionIndexCache.reset();
		preparePendingCreatureSpell();
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto resultStart = ForwardTransitionClock::now();
		battleGymForwardTransitionProfile.postActionNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(resultStart - postActionStart).count());
	#endif
		auto stepResult = result(true, actingSide);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto transitionEnd = ForwardTransitionClock::now();
		battleGymForwardTransitionProfile.resultNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(transitionEnd - resultStart).count());
		battleGymForwardTransitionProfile.totalNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(transitionEnd - transitionStart).count());
		++battleGymForwardTransitionProfile.calls;
	#endif
		return stepResult;
	}

	template <typename AddActionFn>
	void appendEndActions(const BattleInfo & battle, BattleSide side, const AddActionFn & add) const
	{
		const auto player = battle.sideToPlayer(side);
		if(battle.battleCanFlee(player))
			add(BattleAction::makeRetreat(side));
		const int surrenderCost = battle.battleGetSurrenderCost(player);
		const auto * playerState = state.getPlayerState(player);
		if(surrenderCost >= 0 && playerState && playerState->resources[EGameResID::GOLD] >= surrenderCost)
			add(BattleAction::makeSurrender(side));
	}

	template <typename AddActionFn>
	static void appendMeleeActions(const BattleInfo & battle, const CStack * attacker,
		const BattleHexArray & available, const AddActionFn & add)
	{
		if(!attacker->isMeleeAttacker())
			return;
		// The pinned battleCanAttackUnit callback rejects tactical attacks and
		// non-melee attackers for every target. Check those invariant conditions
		// once here, then preserve its target-specific checks in the loop below.
		if(battle.battleTacticDist())
			return;
		// The pinned battleMatchOwner(Unit, Unit) overload resolves the
		// attacker's owner for each target. Cache that same owner and use its
		// PlayerColor overload after preserving the unit-ID self-attack check.
		const PlayerColor attackerOwner = battle.battleGetOwner(attacker);

		const bool doubleWide = attacker->doubleWide();
		const bool canReturn = attacker->hasBonusOfType(BonusType::RETURN_AFTER_STRIKE);
		const bool canUseLongWeapon = attacker->hasBonusOfType(BonusType::LONG_WEAPON);
	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		using MeleeProfileClock = std::chrono::steady_clock;
	#endif
		for(const auto & target : battle.stacks)
		{
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			const auto targetFilterStart = MeleeProfileClock::now();
			++battleGymLegalActionProfile.meleeTargetsExamined;
		#endif
			const bool canAttackTarget = target->alive() && !target->isInvincible()
				&& attacker != target.get() && attacker->unitId() != target->unitId()
				&& battle.battleMatchOwner(attackerOwner, target.get());
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			battleGymLegalActionProfile.meleeTargetFilterNanoseconds += static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(MeleeProfileClock::now() - targetFilterStart).count());
		#endif
			if(!canAttackTarget)
				continue;
		#if defined(VCMI_GYM_PROFILE_OBSERVATION)
			++battleGymLegalActionProfile.meleeTargetsAttackable;
		#endif
			for(const auto & targetHex : target->getHexes())
			{
			#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				const auto directionStageStart = MeleeProfileClock::now();
			#endif
				for(int direction = 0; direction < 8; ++direction)
				{
					const auto attackDirection = static_cast<BattleHex::EDir>(direction);
					// In the pinned callback, fromWhichHexAttack returns INVALID
					// for these two directions on single-wide units, and its
					// long-weapon path excludes them as well.
					if(!doubleWide
						&& (attackDirection == BattleHex::TOP || attackDirection == BattleHex::BOTTOM))
						continue;
				#if defined(VCMI_GYM_PROFILE_OBSERVATION)
					++battleGymLegalActionProfile.meleeDirectionsChecked;
				#endif
					BattleHex from = BattleHex::INVALID;
					if(!canUseLongWeapon)
					{
						// Without LONG_WEAPON, the pinned callback first computes
						// this adjacent origin and returns false if it is unavailable.
						// Preserve that check here and reuse the origin after geometry
						// validation; keep the native callback for obstacle and corpse rules.
					#if defined(VCMI_GYM_PROFILE_OBSERVATION)
						const auto originPrefilterStart = MeleeProfileClock::now();
						++battleGymLegalActionProfile.meleeOriginPrefilterCalls;
					#endif
						from = battle.fromWhichHexAttack(attacker, targetHex, attackDirection, false);
						const bool originAvailable = from.isValid() && available.contains(from);
					#if defined(VCMI_GYM_PROFILE_OBSERVATION)
						battleGymLegalActionProfile.meleeOriginPrefilterNanoseconds += static_cast<uint64_t>(
							std::chrono::duration_cast<std::chrono::nanoseconds>(MeleeProfileClock::now() - originPrefilterStart).count());
						if(originAvailable)
							++battleGymLegalActionProfile.meleeOriginPrefilterAvailable;
					#endif
						if(!originAvailable)
							continue;
					}
					if(!battle.battleCanAttackHex(available, attacker, targetHex, attackDirection))
						continue;
				#if defined(VCMI_GYM_PROFILE_OBSERVATION)
					++battleGymLegalActionProfile.meleeGeometryAccepted;
					const auto fromHexStart = MeleeProfileClock::now();
				#endif
					if(canUseLongWeapon)
						from = battle.fromWhichHexAttack(attacker, targetHex, attackDirection, false);
				#if defined(VCMI_GYM_PROFILE_OBSERVATION)
					battleGymLegalActionProfile.meleeFromHexNanoseconds += static_cast<uint64_t>(
						std::chrono::duration_cast<std::chrono::nanoseconds>(MeleeProfileClock::now() - fromHexStart).count());
					++battleGymLegalActionProfile.meleeFromHexCalls;
				#endif
					if(from.isValid() && available.contains(from))
					{
					#if defined(VCMI_GYM_PROFILE_OBSERVATION)
						++battleGymLegalActionProfile.meleeActions;
					#endif
						add(BattleAction::makeMeleeAttack(attacker, targetHex, from, false));
						if(canReturn)
						{
						#if defined(VCMI_GYM_PROFILE_OBSERVATION)
							++battleGymLegalActionProfile.meleeActions;
						#endif
							add(BattleAction::makeMeleeAttack(attacker, targetHex, from, true));
						}
					}
					if(canUseLongWeapon)
					{
					#if defined(VCMI_GYM_PROFILE_OBSERVATION)
						const auto longFromHexStart = MeleeProfileClock::now();
					#endif
						const auto longFrom = battle.fromWhichHexAttack(attacker, targetHex, attackDirection, true);
					#if defined(VCMI_GYM_PROFILE_OBSERVATION)
						battleGymLegalActionProfile.meleeFromHexNanoseconds += static_cast<uint64_t>(
							std::chrono::duration_cast<std::chrono::nanoseconds>(MeleeProfileClock::now() - longFromHexStart).count());
						++battleGymLegalActionProfile.meleeFromHexCalls;
					#endif
						if(longFrom.isValid() && available.contains(longFrom))
						{
						#if defined(VCMI_GYM_PROFILE_OBSERVATION)
							++battleGymLegalActionProfile.meleeActions;
						#endif
							add(BattleAction::makeMeleeAttack(attacker, targetHex, longFrom, false));
							if(canReturn)
							{
							#if defined(VCMI_GYM_PROFILE_OBSERVATION)
								++battleGymLegalActionProfile.meleeActions;
							#endif
								add(BattleAction::makeMeleeAttack(attacker, targetHex, longFrom, true));
							}
						}
					}
				}
			#if defined(VCMI_GYM_PROFILE_OBSERVATION)
				battleGymLegalActionProfile.meleeDirectionStageNanoseconds += static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::nanoseconds>(MeleeProfileClock::now() - directionStageStart).count());
			#endif
			}
		}
	}

	static BattleAction makeHexAction(const CStack * stack, EActionType type, const BattleHex & hex)
	{
		BattleAction action;
		action.side = stack->unitSide();
		action.stackNumber = stack->unitId();
		action.actionType = type;
		action.aimToHex(hex);
		return action;
	}

	static bool canBeCastAtAfterCanBeCast(const spells::Mechanics & mechanics,
		const spells::BattleSpellMechanics * battleMechanics, const spells::Target & target,
		spells::Problem & problem)
	{
		return battleMechanics
			? battleMechanics->canBeCastAtAfterCanBeCast(target, problem)
			: mechanics.canBeCastAt(target, problem);
	}

	static const spells::BattleSpellMechanics * getUnextendedBattleMechanics(const spells::Mechanics & mechanics)
	{
		if(typeid(mechanics) != typeid(spells::BattleSpellMechanics))
			return nullptr;
		return static_cast<const spells::BattleSpellMechanics *>(&mechanics);
	}

	template <typename AddActionFn>
	static void appendRangedActions(const BattleInfo & battle, const CStack * stack, const AddActionFn & add)
	{
		if(!battle.battleCanShoot(stack))
			return;
		const auto spellLikeBonus = stack->getBonus(Selector::type()(BonusType::SPELL_LIKE_ATTACK));
		const CSpell * spellLike = spellLikeBonus ? spellLikeBonus->subtype.as<SpellID>().toSpell() : nullptr;
		std::unique_ptr<spells::Mechanics> spellMechanics;
		const spells::BattleSpellMechanics * battleSpellMechanics = nullptr;
		if(spellLike)
		{
			spells::BattleCast cast(&battle, stack, spells::Mode::SPELL_LIKE_ATTACK, spellLike);
			spellMechanics = spellLike->battleMechanics(&cast);
			battleSpellMechanics = getUnextendedBattleMechanics(*spellMechanics);
		}
		const bool targetEmptyHex = spellMechanics && battle.battleCanTargetEmptyHex(stack);
		bool spellLikeCanCast = false;
		if(targetEmptyHex)
		{
			spells::detail::ProblemImpl problem;
			spellLikeCanCast = spellMechanics->canBeCast(problem);
		}
		auto appendTargetHex = [&](const BattleHex & targetHex)
		{
			if(!battle.battleCanShoot(stack, targetHex, targetEmptyHex))
				return;
			const auto * target = battle.battleGetStackByPos(targetHex, true);
			if(target && !target->isInvincible())
				add(makeHexAction(stack, EActionType::SHOOT, targetHex));
			else if(spellMechanics && spellLikeCanCast && targetEmptyHex)
			{
				spells::Target target{spells::Destination(targetHex)};
				spells::detail::ProblemImpl problem;
				if(canBeCastAtAfterCanBeCast(*spellMechanics, battleSpellMechanics, target, problem))
					add(makeHexAction(stack, EActionType::SHOOT, targetHex));
			}
		};
		if(targetEmptyHex)
		{
			for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				appendTargetHex(BattleHex(hex));
		}
		else
		{
			std::array<bool, GameConstants::BFIELD_SIZE> occupiedHexes{};
			for(const auto & target : battle.stacks)
			{
				if(!target->alive() || target->isGhost())
					continue;
				for(const auto & targetHex : target->getHexes())
					if(targetHex.isAvailable())
						occupiedHexes[targetHex.toInt()] = true;
			}
			for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				if(occupiedHexes[hex])
					appendTargetHex(BattleHex(hex));
		}
	}

	template <typename AddActionFn>
	static void appendHealActions(const BattleInfo & battle, const CStack * healer, PlayerColor player, const AddActionFn & add)
	{
		if(!healer->hasBonusOfType(BonusType::HEALER))
			return;
		for(const auto & target : battle.stacks)
			if(target->alive() && target->unitOwner() == player && target->canBeHealed())
				add(BattleAction::makeHeal(healer, target.get()));
	}

	template <typename AddActionFn>
	static void appendCatapultActions(const BattleInfo & battle, const CStack * stack, const AddActionFn & add)
	{
		const auto * siegedTown = battle.battleGetDefendedTown();
		if(!stack->hasBonusOfType(BonusType::CATAPULT) || !siegedTown || siegedTown->fortificationsLevel().wallsHealth <= 0)
			return;
		for(const auto & hex : battle.getAttackableWallParts())
			add(makeHexAction(stack, EActionType::CATAPULT, hex));
	}

	static ClientActionAvailability getClientActionAvailability(BattleInfo & battle,
		const CStack * stack, const std::optional<SpellID> & selectedRandomSpell)
	{
		BattleClientInterfaceData clientData;
		clientData.tacticsMode = false;
		if(stack->canCast())
		{
			// The pinned client treats parameterless entries as fixed spells and
			// supplies the weighted spell selected when this stack activates.
			const auto spellcasterBonuses = stack->getBonusesOfType(BonusType::SPELLCASTER);
			for(const auto & bonus : *spellcasterBonuses)
			{
				const SpellID spellID = bonus->subtype.as<SpellID>();
				if(spellID != SpellID::NONE && !bonus->parameters)
					clientData.creatureSpellsToCast.push_back(spellID);
			}
			if(selectedRandomSpell)
				clientData.creatureSpellsToCast.push_back(*selectedRandomSpell);
		}
		ClientActionAvailability result;
		const auto nativeActions = battle.getClientActionsForStack(stack, clientData);
		result.creatureSpells.reserve(nativeActions.size());
		for(const auto & action : nativeActions)
			switch(action.get())
			{
			case PossiblePlayerBattleAction::MOVE_STACK:
				result.moveStack = true;
				break;
			case PossiblePlayerBattleAction::ATTACK:
			case PossiblePlayerBattleAction::LONG_WEAPON_ATTACK:
			case PossiblePlayerBattleAction::WALK_AND_ATTACK:
			case PossiblePlayerBattleAction::ATTACK_AND_RETURN:
				result.meleeAttack = true;
				break;
			case PossiblePlayerBattleAction::SHOOT:
				result.shoot = true;
				break;
			case PossiblePlayerBattleAction::CATAPULT:
				result.catapult = true;
				break;
			case PossiblePlayerBattleAction::HEAL:
				result.heal = true;
				break;
			case PossiblePlayerBattleAction::WALK_AND_SPELLCAST:
				result.walkAndSpellcast = true;
				break;
			case PossiblePlayerBattleAction::RANDOM_GENIE_SPELL:
				result.randomGenieSpell = true;
				break;
			case PossiblePlayerBattleAction::NO_LOCATION:
			case PossiblePlayerBattleAction::ANY_LOCATION:
			case PossiblePlayerBattleAction::OBSTACLE:
			case PossiblePlayerBattleAction::TELEPORT:
			case PossiblePlayerBattleAction::SACRIFICE:
			case PossiblePlayerBattleAction::FREE_LOCATION:
			case PossiblePlayerBattleAction::AIMED_SPELL_CREATURE:
				result.creatureSpells.push_back(action.spell());
				break;
			default:
				break;
			}
		std::sort(result.creatureSpells.begin(), result.creatureSpells.end());
		result.creatureSpells.erase(std::unique(result.creatureSpells.begin(), result.creatureSpells.end()),
			result.creatureSpells.end());
		return result;
	}

	template <typename AddActionFn>
	static void appendCreatureSpells(BattleInfo & battle, const CStack * stack, PlayerColor player, BattleSide actorSide,
		const ClientActionAvailability & clientActions, const AddActionFn & add)
	{
		for(const SpellID spellID : clientActions.creatureSpells)
			appendSpellActions(battle, spellID.toSpell(), stack, spells::Mode::CREATURE_ACTIVE,
				actorSide, static_cast<int32_t>(stack->unitId()), EActionType::MONSTER_SPELL, add);

		if(clientActions.randomGenieSpell)
		{
			DeterministicActionRng rng;
			for(const auto & target : battle.stacks)
			{
				if(!target->alive() || target->unitOwner() != player || target.get() == stack)
					continue;
				if(battle.getRandomBeneficialSpell(rng, stack, target.get()) == SpellID::NONE)
					continue;
				spells::Target spellTarget{spells::Destination(target.get())};
				BattleAction action = BattleAction::makeCreatureSpellcast(stack, spellTarget, SpellID::NONE);
				action.side = actorSide;
				add(std::move(action));
			}
		}
	}

	template <typename AddActionFn>
	static void appendWalkAndCastActions(const BattleInfo & battle, const CStack * caster,
		const BattleHexArray & available, const AddActionFn & add)
	{
		if(!caster->canCast() || !caster->hasBonusOfType(BonusType::ADJACENT_SPELLCASTER))
			return;
		const auto bonus = caster->getBonus(Selector::type()(BonusType::ADJACENT_SPELLCASTER));
		if(!bonus)
			return;
		const SpellID spellID = bonus->subtype.as<SpellID>();
		const CSpell * spell = spellID.toSpell();
		if(!spell)
			return;
		spells::BattleCast cast(&battle, caster, spells::Mode::CREATURE_ACTIVE, spell);
		cast.setSpellLevel(std::max(0, bonus->val));
		auto mechanics = spell->battleMechanics(&cast);
		const auto * battleMechanics = getUnextendedBattleMechanics(*mechanics);
		spells::detail::ProblemImpl canCastProblem;
		if(!mechanics->canBeCast(canCastProblem))
			return;
		for(const auto & target : battle.stacks)
		{
			if(target.get() == caster)
				continue;
			for(const auto & targetHex : target->getHexes())
			{
				spells::Target spellTarget{spells::Destination(targetHex)};
				spells::detail::ProblemImpl problem;
				if(!canBeCastAtAfterCanBeCast(*mechanics, battleMechanics, spellTarget, problem)
					|| !battle.battleCanAttackHex(available, caster, targetHex))
					continue;
				for(int direction = 0; direction < 8; ++direction)
				{
					const auto from = battle.fromWhichHexAttack(caster, targetHex, static_cast<BattleHex::EDir>(direction));
					if(from.isValid() && available.contains(from))
						add(BattleAction::makeWalkAndCast(caster, from, target.get(), spellID));
				}
			}
		}
	}

	template <typename AddActionFn>
	static void appendHeroSpells(const BattleInfo & battle, PlayerColor player, BattleSide actorSide, const AddActionFn & add)
	{
		const auto * active = battle.battleActiveUnit();
		if(!active)
			return;
		const auto * hero = battle.battleGetFightingHero(battle.playerToSide(player));
		if(!hero)
			return;
		for(const auto * spell : availableHeroSpells(hero))
		{
			const SpellID spellID = spell->id;
			BattleAction action;
			action.side = actorSide;
			action.stackNumber = actorSide == BattleSide::ATTACKER ? -1 : -2;
			action.actionType = EActionType::HERO_SPELL;
			action.spell = spellID;
			appendSpellActions(battle, spell, hero, spells::Mode::HERO, actorSide,
				action.stackNumber, EActionType::HERO_SPELL, add, action);
		}
	}

	static std::vector<const CSpell *> availableHeroSpells(const CGHeroInstance * hero)
	{
		std::vector<const CSpell *> result;
		if(!hero || !LIBRARY || !LIBRARY->spellh)
			return result;

		// CGHeroInstance::getSourcesForSpell() can grant spells from the book,
		// direct SPELL bonuses, or broad school/level bonuses. Build a catalog
		// ordered candidate set from those exact source categories, then leave
		// canCastThisSpell() authoritative for broad grants and restrictions.
		std::set<SpellID> candidateSpellIDs;
		std::set<SpellID> guaranteedSpellIDs;
		const auto & knownSpells = hero->getSpellsInSpellbook();
		candidateSpellIDs.insert(knownSpells.begin(), knownSpells.end());
		if(hero->hasSpellbook())
			guaranteedSpellIDs.insert(knownSpells.begin(), knownSpells.end());
		for(const auto & bonus : *hero->getBonusesOfType(BonusType::SPELL))
		{
			const SpellID spellID = bonus->subtype.as<SpellID>();
			if(spellID.hasValue())
			{
				candidateSpellIDs.insert(spellID);
				guaranteedSpellIDs.insert(spellID);
			}
		}
		std::set<SpellSchool> grantedSchools;
		for(const SpellSchool school : {SpellSchool::AIR, SpellSchool::FIRE, SpellSchool::WATER, SpellSchool::EARTH})
			if(!hero->getBonusesOfType(BonusType::SPELLS_OF_SCHOOL, school)->empty())
				grantedSchools.insert(school);
		std::set<int32_t> grantedLevels;
		for(int32_t level = 0; level <= GameConstants::SPELL_LEVELS; ++level)
			if(!hero->getBonusesOfType(BonusType::SPELLS_OF_LEVEL, BonusCustomSubtype::spellLevel(level))->empty())
				grantedLevels.insert(level);
		if(candidateSpellIDs.empty() && grantedSchools.empty() && grantedLevels.empty())
			return result;
		const auto appendCandidateSpell = [&](const CSpell * spell)
		{
			if(!spell || !candidateSpellIDs.contains(spell->id) || !spell->isCombat()
				|| spell->isSpecial() || spell->isCreatureAbility())
				return;
			if(!guaranteedSpellIDs.contains(spell->id) && !hero->canCastThisSpell(spell))
				return;
			result.push_back(spell);
		};
		if(grantedSchools.empty() && grantedLevels.empty())
		{
			// Without broad school/level grants, the ordered candidate set already
			// contains every possible spell. Spell IDs follow the same catalog index
			// order as CSpellHandler::objects, so avoid scanning unrelated spells.
			for(const SpellID spellID : candidateSpellIDs)
			{
				const int32_t index = spellID.getNum();
				if(index < 0 || static_cast<size_t>(index) >= LIBRARY->spellh->objects.size())
					continue;
				appendCandidateSpell(LIBRARY->spellh->objects[static_cast<size_t>(index)].get());
			}
			return result;
		}
		for(const auto & spell : LIBRARY->spellh->objects)
		{
			bool broadGrant = grantedLevels.contains(spell->getLevel());
			if(!broadGrant && !grantedSchools.empty())
				spell->forEachSchool([&](const SpellSchool & school, bool & stop)
				{
					if(grantedSchools.contains(school))
					{
						broadGrant = true;
						stop = true;
					}
				});
			if(broadGrant)
				candidateSpellIDs.insert(spell->id);
			appendCandidateSpell(spell.get());
		}
		return result;
	}

	template <typename AddActionFn>
	static void appendSpellActions(const BattleInfo & battle, const CSpell * spell, const spells::Caster * caster,
		spells::Mode mode, BattleSide actorSide, int32_t stackNumber, EActionType actionType, const AddActionFn & add,
		const std::optional<BattleAction> & actionTemplate = std::nullopt,
		std::optional<int32_t> explicitSpellLevel = std::nullopt)
	{
		if(!spell)
			return;
		spells::BattleCast cast(&battle, caster, mode, spell);
		const int32_t spellLevel = explicitSpellLevel.value_or(caster->getSpellSchoolLevel(spell, nullptr));
		if(explicitSpellLevel)
			cast.setSpellLevel(spellLevel);
		auto mechanics = spell->battleMechanics(&cast);
		const auto * battleMechanics = getUnextendedBattleMechanics(*mechanics);
		spells::detail::ProblemImpl canCastProblem;
		if(!mechanics->canBeCast(canCastProblem))
			return;
		const CSpell::TargetInfo targetInfo(spell, spellLevel, mode);
		if(spell->id == SpellID::TELEPORT || spell->id == SpellID::SACRIFICE)
		{
			appendTwoStageSpellActions(battle, spell, mode, actorSide, stackNumber, actionType, *mechanics, add, actionTemplate);
			return;
		}
		// Spell mechanics consume the target synchronously. Reuse this storage
		spells::Target target;
		target.reserve(1);
		auto appendTargetHex = [&](const BattleHex & hex)
		{
			target.clear();
			target.emplace_back(hex);
			spells::detail::ProblemImpl problem;
			if(!canBeCastAtAfterCanBeCast(*mechanics, battleMechanics, target, problem))
				return;
			BattleAction action = actionTemplate.value_or(BattleAction{});
			action.side = actorSide;
			action.stackNumber = stackNumber;
			action.actionType = actionType;
			action.spell = spell->id;
			action.aimToHex(hex);
			add(std::move(action));
		};
		if(targetInfo.massive || targetInfo.type == spells::AimType::NO_TARGET)
			appendTargetHex(BattleHex::INVALID);
		else if(targetInfo.type == spells::AimType::CREATURE)
		{
			for(const auto & stack : battle.stacks)
				for(const auto & hex : stack->getHexes())
					appendTargetHex(hex);
		}
		else
			for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				appendTargetHex(BattleHex(hex));
	}

	template <typename AddActionFn>
	static void appendTwoStageSpellActions(const BattleInfo & battle, const CSpell * spell, spells::Mode mode,
		BattleSide actorSide, int32_t stackNumber, EActionType actionType, spells::Mechanics & mechanics,
		const AddActionFn & add, const std::optional<BattleAction> & actionTemplate)
	{
		const auto * active = battle.battleActiveUnit();
		const bool heroCast = mode == spells::Mode::HERO;
		const PlayerColor actor = battle.sideToPlayer(actorSide);
		const auto * battleMechanics = getUnextendedBattleMechanics(mechanics);
		// Both two-stage target checks are synchronous; keep their tiny target
		// vectors allocated while iterating selected units and destination hexes.
		spells::Target target;
		target.reserve(2);
		for(const auto & selected : battle.stacks)
		{
			for(const auto & selectedHex : selected->getHexes())
			{
				if(spell->id == SpellID::TELEPORT)
				{
					for(int destination = 0; destination < GameConstants::BFIELD_SIZE; ++destination)
					{
						const BattleHex destinationHex(destination);
						target.clear();
						target.emplace_back(heroCast
							? spells::Destination(selected.get())
							: spells::Destination(selectedHex));
						target.emplace_back(destinationHex);
						spells::detail::ProblemImpl problem;
						if(!canBeCastAtAfterCanBeCast(mechanics, battleMechanics, target, problem))
							continue;
						BattleAction action = actionTemplate.value_or(BattleAction{});
						action.side = actorSide;
						action.stackNumber = stackNumber;
						action.actionType = actionType;
						action.spell = spell->id;
						if(heroCast)
							action.aimToUnit(selected.get());
						else
							action.aimToHex(selectedHex);
						action.aimToHex(destinationHex);
						add(std::move(action));
					}
				}
				else
				{
					for(const auto & victim : battle.stacks)
					{
						if(!victim->alive() || victim.get() == selected.get()
							|| victim->unitOwner() != actor
							|| !victim->unitType()->isLiving()
							|| victim->hasBonusOfType(BonusType::MECHANICAL))
							continue;
						for(const auto & victimHex : victim->getHexes())
						{
							target.clear();
							target.emplace_back(selectedHex);
							target.emplace_back(heroCast
								? spells::Destination(victim.get())
								: spells::Destination(victimHex));
							spells::detail::ProblemImpl problem;
							if(!canBeCastAtAfterCanBeCast(mechanics, battleMechanics, target, problem))
								continue;
							BattleAction action = actionTemplate.value_or(BattleAction{});
							action.side = actorSide;
							action.stackNumber = stackNumber;
							action.actionType = actionType;
							action.spell = spell->id;
							action.aimToHex(selectedHex);
							if(heroCast)
								action.aimToUnit(victim.get());
							else
								action.aimToHex(victimHex);
							add(std::move(action));
						}
					}
				}
			}
		}
		(void)active;
	}

	static uint64_t actionHash(const BattleAction & action)
	{
		uint64_t hash = 14695981039346656037ull;
		const auto add = [&hash](uint32_t value)
		{
			hash ^= value;
			hash *= 1099511628211ull;
		};
		add(static_cast<uint32_t>(action.side));
		add(static_cast<uint32_t>(action.stackNumber));
		add(static_cast<uint32_t>(action.actionType));
		add(static_cast<uint32_t>(action.spell.getNum()));
		add(static_cast<uint32_t>(action.target.size()));
		for(const auto & destination : action.target)
		{
			add(static_cast<uint32_t>(destination.unitValue));
			add(static_cast<uint32_t>(destination.hexValue.toInt()));
		}
		return hash;
	}

	static bool sameAction(const BattleAction & left, const BattleAction & right)
	{
		if(left.side != right.side || left.stackNumber != right.stackNumber
			|| left.actionType != right.actionType || left.spell != right.spell
			|| left.target.size() != right.target.size())
			return false;
		for(size_t i = 0; i < left.target.size(); ++i)
			if(left.target[i].unitValue != right.target[i].unitValue
				|| left.target[i].hexValue != right.target[i].hexValue)
				return false;
		return true;
	}

	class DeterministicActionRng final : public vstd::RNG
	{
	public:
		int nextInt(int lower, int) override { return lower; }
		int64_t nextInt64(int64_t lower, int64_t) override { return lower; }
		double nextDouble(double lower, double) override { return lower; }
		int nextInt(int) override { return 0; }
		int64_t nextInt64(int64_t) override { return 0; }
		double nextDouble(double) override { return 0.0; }
		int nextInt() override { return 0; }
		int nextBinomialInt(int, double) override { return 0; }
	};

	CGameState & state;
	CGameHandler & gameHandler;
	GameRandomizer & randomizer;
	BattleID battleID;
	uint64_t compatibilityFingerprint;
	std::unique_ptr<CRandomGenerator> gymActionRandomizer;
	std::shared_ptr<const std::vector<std::byte>> gymActionRandomizerData;
	uint32_t pendingCreatureSpellStack = 0;
	std::optional<SpellID> pendingCreatureSpell;
	std::optional<BattleSnapshot> initialState;
	std::vector<UndoFrame> undoStack;
	mutable std::shared_ptr<const std::vector<BattleAction>> legalActionsCache;
	mutable std::optional<ActionHashIndex> legalActionIndexCache;
};
