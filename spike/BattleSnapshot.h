#pragma once

#include "lib/CRandomGenerator.h"
#include "lib/CStack.h"
#include "lib/CPlayerState.h"
#include "lib/callback/GameRandomizer.h"
#include "lib/gameState/CGameState.h"
#include "lib/battle/BattleInfo.h"
#include "lib/battle/BattleLayout.h"
#include "lib/battle/CObstacleInstance.h"
#include "lib/entities/artifact/CArtifact.h"
#include "lib/mapping/CMap.h"
#include "lib/StartInfo.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/battle/BattleAction.h"
#include "lib/serializer/BinaryDeserializer.h"
#include "lib/serializer/BinarySerializer.h"

#include "server/CGameHandler.h"
#include "server/TurnTimerHandler.h"
#include "server/battles/BattleProcessor.h"
#include "server/queries/BattleQueries.h"
#include "server/queries/QueriesProcessor.h"

#include <algorithm>
#include <boost/container/small_vector.hpp>
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
#include <chrono>
#endif
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

static bool isLuaTableGraphReference(const JsonNode & value, size_t tableCount)
{
	static const std::string referenceKey = "__VCMI_GYM_TABLE_REF";
	if(!value.isStruct() || value.Struct().size() != 1 || !value[referenceKey].isNumber()
		|| value[referenceKey].getType() != JsonNode::JsonType::DATA_INTEGER)
		return false;
	const si64 tableID = value[referenceKey].Integer();
	return tableID > 0 && static_cast<size_t>(tableID) <= tableCount;
}

static bool isLuaSnapshotFunctionReference(const JsonNode & value)
{
	static const std::string functionKey = "__VCMI_GYM_FUNCTION_REF";
	if(!value.isStruct() || value.Struct().size() != 1 || !value[functionKey].isStruct())
		return false;
	const JsonNode & descriptor = value[functionKey];
	if(!descriptor["global"].isString() || !descriptor["path"].isVector())
		return false;
	for(const auto & key : descriptor["path"].Vector())
		if(!key.isString() && !key.isBool() && !(key.isNumber() && std::isfinite(key.Float())))
			return false;
	return true;
}

static bool isLuaSnapshotNilValue(const JsonNode & value)
{
	static const std::string nilKey = "__VCMI_GYM_NIL";
	return value.isStruct() && value.Struct().size() == 1 && value[nilKey].isBool() && value[nilKey].Bool();
}

static bool isLuaSnapshotOpaqueReference(const JsonNode & value)
{
	static const std::string referenceKey = "__VCMI_GYM_OPAQUE_REF";
	if(!value.isStruct() || value.Struct().size() != 1 || !value[referenceKey].isString())
		return false;
	static const std::set<std::string> names = {"BATTLE", "EVENT_BUS", "GAME", "SERVER", "SERVICES"};
	return names.count(value[referenceKey].String()) != 0;
}

static bool isLuaSnapshotBytecodeHex(const JsonNode & value)
{
	if(!value.isString() || value.String().empty() || value.String().size() % 2 != 0)
		return false;
	return std::all_of(value.String().begin(), value.String().end(), [](unsigned char character)
	{
		return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f')
			|| (character >= 'A' && character <= 'F');
	});
}

static bool isLuaOpaqueNodeReference(const JsonNode & value, size_t nodeCount)
{
	static const std::string referenceKey = "__VCMI_GYM_OPAQUE_NODE_REF";
	if(!value.isStruct() || value.Struct().size() != 1 || !value[referenceKey].isNumber()
		|| value[referenceKey].getType() != JsonNode::JsonType::DATA_INTEGER)
		return false;
	const si64 nodeID = value[referenceKey].Integer();
	return nodeID > 0 && static_cast<size_t>(nodeID) <= nodeCount;
}

static bool isLuaTableGraphValue(const JsonNode & value, size_t tableCount, size_t opaqueNodeCount)
{
	return value.isBool() || value.isString() || (value.isNumber() && std::isfinite(value.Float()))
		|| isLuaTableGraphReference(value, tableCount) || isLuaSnapshotFunctionReference(value)
		|| isLuaSnapshotOpaqueReference(value) || isLuaOpaqueNodeReference(value, opaqueNodeCount);
}

static void validateServerScriptSnapshotGraph(const JsonNode & scriptState, BattleID battleID,
	const std::map<uint32_t, battle::UnitRuntimeSnapshot> & stackStates,
	const std::map<ObjectInstanceID, int32_t> & heroMana)
{
	static const std::string markerKey = "__VCMI_GYM_SNAPSHOT";
	if(scriptState.isNull())
		return;
	if(!scriptState.isStruct())
		throw std::runtime_error("Malformed server-script state in battle snapshot");
	for(const auto & scriptEntry : scriptState.Struct())
	{
		const JsonNode & payload = scriptEntry.second;
		if(!payload.isStruct() || !payload[markerKey].isBool() || !payload[markerKey].Bool())
			continue; // Legacy DATA-only snapshot.
		const JsonNode & graph = payload["tableGraph"];
		std::set<std::string> moduleNames;
		if(!payload["modules"].isNull())
		{
			if(!payload["modules"].isVector())
				throw std::runtime_error("Malformed server-script module list in battle snapshot");
			for(const auto & module : payload["modules"].Vector())
				if(!module.isString() || !moduleNames.insert(module.String()).second)
					throw std::runtime_error("Malformed server-script module list in battle snapshot");
		}
		if(graph.isNull())
		{
			if(!payload["moduleGraph"].isNull() || !payload["functionUpvalues"].isNull())
				throw std::runtime_error("Malformed server-script graph state in battle snapshot");
			continue; // Snapshot from the scalar-global schema.
		}
		if(!graph.isStruct() || !graph["tables"].isVector() || !payload["globals"].isStruct())
			throw std::runtime_error("Malformed server-script table graph in battle snapshot");
		const auto & tables = graph["tables"].Vector();
		const JsonNode & opaqueNodes = graph["opaqueNodes"];
		if(!opaqueNodes.isNull() && !opaqueNodes.isVector())
			throw std::runtime_error("Malformed server-script opaque node list in battle snapshot");
		if(opaqueNodes.isVector())
			for(const auto & node : opaqueNodes.Vector())
			{
				if(!node.isStruct() || !node["kind"].isString())
					throw std::runtime_error("Malformed Lua opaque node in battle snapshot");
				else if(node["kind"].String() == "battleUnit")
				{
					if(!node["battleID"].isNumber() || node["battleID"].getType() != JsonNode::JsonType::DATA_INTEGER
						|| node["battleID"].Integer() != battleID.getNum() || !node["unitID"].isNumber()
						|| node["unitID"].getType() != JsonNode::JsonType::DATA_INTEGER || node["unitID"].Integer() < 0
						|| node["unitID"].Integer() > std::numeric_limits<uint32_t>::max()
						|| stackStates.count(static_cast<uint32_t>(node["unitID"].Integer())) == 0)
						throw std::runtime_error("Malformed Lua battle-unit reference in battle snapshot");
				}
				else if(node["kind"].String() == "battleHero")
				{
					if(!node["heroID"].isNumber() || node["heroID"].getType() != JsonNode::JsonType::DATA_INTEGER
						|| node["heroID"].Integer() < 0
						|| node["heroID"].Integer() > std::numeric_limits<int32_t>::max()
						|| heroMana.count(ObjectInstanceID(static_cast<int32_t>(node["heroID"].Integer()))) == 0)
						throw std::runtime_error("Malformed Lua battle-hero reference in battle snapshot");
				}
				else
					throw std::runtime_error("Unknown Lua opaque node in battle snapshot");
			}
		const size_t opaqueNodeCount = opaqueNodes.isVector() ? opaqueNodes.Vector().size() : 0;
		if(!payload["moduleGraph"].isNull())
		{
			if(!payload["moduleGraph"].isStruct())
				throw std::runtime_error("Malformed server-script module graph in battle snapshot");
			for(const auto & module : payload["moduleGraph"].Struct())
				if(moduleNames.count(module.first) == 0 || !isLuaTableGraphReference(module.second, tables.size()))
					throw std::runtime_error("Malformed server-script module graph root in battle snapshot");
		}
		if(!payload["functionUpvalues"].isNull())
		{
			if(!payload["functionUpvalues"].isStruct())
				throw std::runtime_error("Malformed server-script closure state in battle snapshot");
			for(const auto & function : payload["functionUpvalues"].Struct())
			{
				if(!function.second.isStruct() || !function.second["global"].isString()
					|| !function.second["path"].isVector() || !function.second["upvalues"].isVector())
					throw std::runtime_error("Malformed server-script closure state in battle snapshot");
				for(const auto & key : function.second["path"].Vector())
					if(!key.isString() && !key.isBool() && !(key.isNumber() && std::isfinite(key.Float())))
						throw std::runtime_error("Malformed server-script closure anchor in battle snapshot");
				const std::string expectedKey = function.second["global"].String() + '\0'
					+ function.second["path"].toCompactString();
				if(function.first != expectedKey)
					throw std::runtime_error("Malformed server-script closure anchor key in battle snapshot");
				if(function.second.Struct().count("bytecode") != 0
					&& !isLuaSnapshotBytecodeHex(function.second["bytecode"]))
					throw std::runtime_error("Malformed Lua runtime closure bytecode in battle snapshot");
				for(const auto & upvalue : function.second["upvalues"].Vector())
					if(!upvalue.isVector() || (upvalue.Vector().size() != 2 && upvalue.Vector().size() != 3)
						|| !upvalue[0].isString()
						|| (!upvalue[1].isNull() && !isLuaSnapshotNilValue(upvalue[1])
							&& !isLuaTableGraphValue(upvalue[1], tables.size(), opaqueNodeCount))
						|| (upvalue.Vector().size() == 3 && (!upvalue[2].isNumber()
							|| upvalue[2].getType() != JsonNode::JsonType::DATA_INTEGER || upvalue[2].Integer() <= 0)))
						throw std::runtime_error("Malformed server-script closure upvalue in battle snapshot");
			}
		}
		for(const auto & global : payload["globals"].Struct())
			if(!isLuaTableGraphValue(global.second, tables.size(), opaqueNodeCount))
				throw std::runtime_error("Malformed server-script global in battle snapshot");
		for(const auto & table : tables)
		{
			if(!table.isStruct() || !table["entries"].isVector())
				throw std::runtime_error("Malformed server-script table node in battle snapshot");
			if(table.Struct().count("metatable") != 0
				&& !isLuaTableGraphReference(table["metatable"], tables.size()))
				throw std::runtime_error("Malformed server-script metatable edge in battle snapshot");
			for(const auto & entry : table["entries"].Vector())
				if(!entry.isVector() || entry.Vector().size() != 2
					|| !isLuaTableGraphValue(entry[0], tables.size(), opaqueNodeCount)
					|| !isLuaTableGraphValue(entry[1], tables.size(), opaqueNodeCount))
					throw std::runtime_error("Malformed server-script table edge in battle snapshot");
		}
	}
}

class SnapshotBytes final : public IBinaryWriter
{
public:
	int write(const std::byte * source, unsigned size) override
	{
		const auto oldSize = data.size();
		data.resize(oldSize + size);
		std::copy_n(source, size, data.data() + oldSize);
		return static_cast<int>(size);
	}

	std::vector<std::byte> data;
};

/// Read an owned snapshot payload in place. Restoring a snapshot should not
/// first duplicate each immutable serialized buffer just to satisfy VCMI's
/// reader interface.
class SnapshotReader final : public IBinaryReader
{
public:
	explicit SnapshotReader(const std::vector<std::byte> & data)
		: data(data)
	{
	}

	int read(std::byte * destination, unsigned size) override
	{
		if(readPosition > data.size() || size > data.size() - readPosition)
			throw std::runtime_error("Battle snapshot read passed its buffer");
		std::copy_n(data.data() + readPosition, size, destination);
		readPosition += size;
		return static_cast<int>(size);
	}

	void requireFullyRead(const char * description) const
	{
		if(readPosition != data.size())
			throw std::runtime_error(std::string("Battle snapshot ") + description + " has trailing bytes");
	}

private:
	const std::vector<std::byte> & data;
	size_t readPosition = 0;
};

#if defined(VCMI_GYM_PROFILE_OBSERVATION)
struct BattleGymSnapshotRestoreProfile
{
	uint64_t calls = 0;
	uint64_t totalNanoseconds = 0;
	uint64_t battleDecodeNanoseconds = 0;
	uint64_t densePointerCount = 0;
	uint64_t densePointerCapacity = 0;
	uint64_t randomizerPreflightNanoseconds = 0;
	uint64_t runtimeRebuildNanoseconds = 0;
	uint64_t handlerCleanupNanoseconds = 0;
	uint64_t battleReplacementNanoseconds = 0;
	uint64_t battleStackDestructionNanoseconds = 0;
	uint64_t battleRootNodeDestructionNanoseconds = 0;
	uint64_t battleRootNodeParentDetachNanoseconds = 0;
	uint64_t battleRootNodeChildDetachNanoseconds = 0;
	uint64_t battleRootBonusPropagationRemovalNanoseconds = 0;
	uint64_t battleLocalInitNanoseconds = 0;
	uint64_t localInitArmyLinksNanoseconds = 0;
	uint64_t localInitStackLinksNanoseconds = 0;
	uint64_t localInitBattleBonusExportNanoseconds = 0;
	uint64_t rawBonusRebuildNanoseconds = 0;
	uint64_t stackRuntimeRestoreNanoseconds = 0;
	uint64_t randomizerCommitNanoseconds = 0;

	BattleGymSnapshotRestoreProfile operator-(const BattleGymSnapshotRestoreProfile & before) const
	{
		return {
			calls - before.calls,
			totalNanoseconds - before.totalNanoseconds,
			battleDecodeNanoseconds - before.battleDecodeNanoseconds,
			densePointerCount - before.densePointerCount,
			densePointerCapacity - before.densePointerCapacity,
			randomizerPreflightNanoseconds - before.randomizerPreflightNanoseconds,
			runtimeRebuildNanoseconds - before.runtimeRebuildNanoseconds,
			handlerCleanupNanoseconds - before.handlerCleanupNanoseconds,
			battleReplacementNanoseconds - before.battleReplacementNanoseconds,
			battleStackDestructionNanoseconds - before.battleStackDestructionNanoseconds,
			battleRootNodeDestructionNanoseconds - before.battleRootNodeDestructionNanoseconds,
			battleRootNodeParentDetachNanoseconds - before.battleRootNodeParentDetachNanoseconds,
			battleRootNodeChildDetachNanoseconds - before.battleRootNodeChildDetachNanoseconds,
			battleRootBonusPropagationRemovalNanoseconds - before.battleRootBonusPropagationRemovalNanoseconds,
			battleLocalInitNanoseconds - before.battleLocalInitNanoseconds,
			localInitArmyLinksNanoseconds - before.localInitArmyLinksNanoseconds,
			localInitStackLinksNanoseconds - before.localInitStackLinksNanoseconds,
			localInitBattleBonusExportNanoseconds - before.localInitBattleBonusExportNanoseconds,
			rawBonusRebuildNanoseconds - before.rawBonusRebuildNanoseconds,
			stackRuntimeRestoreNanoseconds - before.stackRuntimeRestoreNanoseconds,
			randomizerCommitNanoseconds - before.randomizerCommitNanoseconds};
	}
};

inline thread_local BattleGymSnapshotRestoreProfile battleGymSnapshotRestoreProfile;
#endif

class BattleSnapshot
{
public:
	struct SpellObstacleRuntimeState
	{
		// VCMI 1.7.5's binary obstacle serializer omits these mutable fields.
		int32_t uniqueID = -1;
		bool removeOnTrigger = false;
		bool revealed = false;
	};

	struct HeroArtifactState
	{
		ObjectInstanceID heroID;
		ArtifactPosition slot;
		uint16_t charges = 0;
	};

	struct TimerRuntimeState
	{
		bool hasConfiguration = false;
		TurnTimerInfo configuration;
		TurnTimerHandler::BattleGymSnapshotState handler;
		std::map<PlayerColor, TurnTimerInfo> players;

		template<typename Handler>
		void serialize(Handler & h)
		{
			h & hasConfiguration;
			h & configuration;
			h & handler;
			h & players;
		}
	};

	static bool sameTimerConfiguration(const TurnTimerInfo & left, const TurnTimerInfo & right)
	{
		return left.turnTimer == right.turnTimer
			&& left.baseTimer == right.baseTimer
			&& left.battleTimer == right.battleTimer
			&& left.unitTimer == right.unitTimer
			&& left.accumulatingTurnTimer == right.accumulatingTurnTimer
			&& left.accumulatingUnitTimer == right.accumulatingUnitTimer
			&& left.isActive == right.isActive
			&& left.isBattle == right.isBattle
			&& left.remainingMovementPointsPercent == right.remainingMovementPointsPercent
			&& left.isTurnStart == right.isTurnStart
			&& left.isTurnEnded == right.isTurnEnded;
	}

	static BattleSnapshot capture(BattleInfo & battle, CGameHandler & handler, GameRandomizer & randomizer,
		uint64_t compatibilityFingerprint = 0,
		std::shared_ptr<const std::vector<std::byte>> gymActionRandomizerData = {})
	{
		validateQueryBoundary(handler, battle.getBattleID());
		BattleSnapshot result;
		result.battleID = battle.getBattleID();
		result.compatibilityFingerprint = compatibilityFingerprint;
		result.layout = battle.getLayout();
		result.nextQueryID = handler.QID;
#if SCRIPTING_ENABLED
		result.serverScriptState = handler.saveServerScriptStateForBattleSnapshot();
		result.serverScriptStateEpoch = handler.serverScriptSnapshotEpoch();
		result.serverScriptRuntimeID = handler.serverScriptSnapshotRuntimeID();
		result.serverScriptStateFingerprint = handler.serverScriptSnapshotFingerprint();
#endif

		for(const auto & stack : battle.stacks)
		{
			battle::UnitRuntimeSnapshot state;
			stack->saveBattleSnapshot(state);
			result.stackStates.emplace(stack->unitId(), state);
		}
		const auto & exportedBattleBonuses = battle.getExportedBonusList();
		boost::container::small_vector<std::pair<const Bonus *, int32_t>, 16> exportedBattleBonusIndices;
		for(size_t index = 0; index < exportedBattleBonuses.size(); ++index)
			exportedBattleBonusIndices.emplace_back(exportedBattleBonuses[index].get(), static_cast<int32_t>(index));
		for(const auto & bonus : battle.getRawBonusList())
		{
			auto exported = std::find_if(exportedBattleBonusIndices.begin(), exportedBattleBonusIndices.end(),
				[&bonus](const auto & candidate) { return candidate.first == bonus.get(); });
			result.rawBattleBonusLayout.push_back(exported == exportedBattleBonusIndices.end() ? -1 : exported->second);
		}
		for(const auto & obstacle : battle.obstacles)
			if(const auto * spellObstacle = asSpellCreatedObstacle(*obstacle))
				result.spellObstacleStates.push_back({obstacle->uniqueID, spellObstacle->removeOnTrigger, spellObstacle->revealed});

		for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const auto * hero = battle.getSideHero(side);
			if(hero)
			{
				result.heroMana.emplace(hero->id, hero->mana);
				captureHeroArtifacts(*hero, result.heroArtifactStates);
			}
			const PlayerColor playerID = battle.getSidePlayer(side);
			const auto * player = handler.gs->getPlayerState(playerID);
			if(player)
				result.playerResources.emplace(playerID, player->resources);
		}
		if(!handler.turnTimerHandler)
			throw std::runtime_error("Battle snapshot requires VCMI's turn timer handler");
		TimerRuntimeState timerRuntimeState;
		if(const auto * startInfo = handler.gameInfo().getStartInfo())
		{
			timerRuntimeState.hasConfiguration = true;
			timerRuntimeState.configuration = startInfo->turnTimerInfo;
		}
		timerRuntimeState.handler = handler.turnTimerHandler->saveBattleGymSnapshotState();
		for(const auto & [playerID, player] : handler.gs->players)
			timerRuntimeState.players.emplace(playerID, player.turnTimer);

		SnapshotBytes battleBytes;
		BinarySerializer battleSerializer(&battleBytes);
		battleSerializer.version = ESerializationVersion::CURRENT;
		battle.serializeBattleSnapshot(battleSerializer);
		result.battleData = std::move(battleBytes.data);

		SnapshotBytes timerBytes;
		BinarySerializer timerSerializer(&timerBytes);
		timerSerializer.version = ESerializationVersion::CURRENT;
		timerSerializer & timerRuntimeState;
		result.timerData = std::move(timerBytes.data);

		SnapshotBytes randomBytes;
		BinarySerializer randomSerializer(&randomBytes);
		randomSerializer.version = ESerializationVersion::CURRENT;
		randomizer.serialize(randomSerializer);
		result.randomizerData = std::move(randomBytes.data);
		result.gymActionRandomizerData = std::move(gymActionRandomizerData);
		for(const auto & query : handler.queries->allQueries())
		{
			auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
			if(!battleQuery || battleQuery->battleID != result.battleID || !battleQuery->result)
				continue;
			SnapshotBytes resultBytes;
			BinarySerializer resultSerializer(&resultBytes);
			resultSerializer.version = ESerializationVersion::CURRENT;
			resultSerializer & *battleQuery->result;
			result.battleResultData = std::move(resultBytes.data);
			break;
		}
		return result;
	}

	void restore(CGameState & gameState, CGameHandler & handler, GameRandomizer & randomizer,
		uint64_t expectedCompatibilityFingerprint = 0, std::unique_ptr<CRandomGenerator> * gymActionRandomizer = nullptr) const
	{
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		using SnapshotRestoreClock = std::chrono::steady_clock;
		const auto restoreStart = SnapshotRestoreClock::now();
		auto profileMark = restoreStart;
#endif
#if SCRIPTING_ENABLED
		const bool scriptStatePayloadIntact = hashJsonNode(serverScriptState) == serverScriptStateFingerprint;
		if(!scriptStatePayloadIntact)
		{
			validateServerScriptSnapshotGraph(serverScriptState, battleID, stackStates, heroMana);
			handler.validateServerScriptStateForBattleSnapshot(serverScriptState);
		}
		const bool canReuseCurrentScriptState = scriptStatePayloadIntact
			&& serverScriptRuntimeID == handler.serverScriptSnapshotRuntimeID()
			&& serverScriptStateEpoch == handler.serverScriptSnapshotEpoch();
#else
		validateServerScriptSnapshotGraph(serverScriptState, battleID, stackStates, heroMana);
#endif
		if(compatibilityFingerprint != expectedCompatibilityFingerprint)
			throw std::invalid_argument("Battle snapshot belongs to an incompatible scenario configuration");
		if(!handler.turnTimerHandler)
			throw std::runtime_error("Battle snapshot restore requires VCMI's turn timer handler");
		TimerRuntimeState restoredTimerRuntimeState;
		SnapshotReader timerBytes(timerData);
		BinaryDeserializer timerDeserializer(&timerBytes);
		timerDeserializer.version = ESerializationVersion::CURRENT;
		timerDeserializer & restoredTimerRuntimeState;
		timerBytes.requireFullyRead("timer state payload");
		const auto * currentStartInfo = handler.gameInfo().getStartInfo();
		if(restoredTimerRuntimeState.hasConfiguration != (currentStartInfo != nullptr)
			|| (currentStartInfo && !sameTimerConfiguration(restoredTimerRuntimeState.configuration,
				currentStartInfo->turnTimerInfo)))
			throw std::invalid_argument("Battle snapshot belongs to an incompatible timer configuration");

		auto battleIt = std::find_if(gameState.currentBattles.begin(), gameState.currentBattles.end(), [this](const auto & candidate)
		{
			return candidate && candidate->getBattleID() == battleID;
		});
		if(battleIt == gameState.currentBattles.end())
			throw std::runtime_error("Battle snapshot does not match an active battle");
		validateQueryBoundary(handler, battleID);

		// Decode and validate everything that can be checked without changing the
		// live game. A malformed or mismatched snapshot must not clear queries or
		// replace the active battle before it is rejected.
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileMark = SnapshotRestoreClock::now();
#endif
		auto newBattle = std::make_unique<BattleInfo>(&handler.gameInfo());
		SnapshotReader battleBytes(battleData);
		BinaryDeserializer battleDeserializer(&battleBytes);
		battleDeserializer.version = ESerializationVersion::CURRENT;
		battleDeserializer.cb = &handler.gameInfo();
		battleDeserializer.enableDensePointerLookup(battleData.size());
		newBattle->serializeBattleSnapshot(battleDeserializer);
		battleBytes.requireFullyRead("battle payload");
		newBattle->restoreLayoutForSnapshot(layout);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		auto profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.battleDecodeNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		battleGymSnapshotRestoreProfile.densePointerCount += battleDeserializer.densePointerCountForSnapshot();
		battleGymSnapshotRestoreProfile.densePointerCapacity += battleDeserializer.densePointerCapacityForSnapshot();
		profileMark = profileNow;
#endif
		if(newBattle->getBattleID() != battleID)
			throw std::runtime_error("Battle snapshot payload has a mismatched battle ID");
		for(const int32_t bonusIndex : rawBattleBonusLayout)
			if(bonusIndex < -1 || bonusIndex >= static_cast<int32_t>(newBattle->getExportedBonusList().size()))
				throw std::runtime_error("Battle snapshot raw bonus reference is out of range");
		restoreSpellObstacleState(*newBattle);
		if(newBattle->stacks.size() != stackStates.size())
			throw std::runtime_error("Battle snapshot stack state count mismatch");
		for(const auto & stack : newBattle->stacks)
			if(!stackStates.contains(stack->unitId()))
				throw std::runtime_error("Battle snapshot is missing stack runtime state");
		if(hasPendingCreatureSpell && !stackStates.contains(pendingCreatureSpellStack))
			throw std::runtime_error("Battle snapshot pending creature spell references a missing stack");
		if(gymActionRandomizerData && !gymActionRandomizer)
			throw std::invalid_argument("Battle snapshot contains Gym action RNG state but no target RNG was supplied");
		std::unique_ptr<CRandomGenerator> restoredGymActionRandomizer;
		if(gymActionRandomizerData)
		{
			restoredGymActionRandomizer = std::make_unique<CRandomGenerator>();
			SnapshotReader gymRandomBytes(*gymActionRandomizerData);
			BinaryDeserializer gymRandomDeserializer(&gymRandomBytes);
			gymRandomDeserializer.version = ESerializationVersion::CURRENT;
			restoredGymActionRandomizer->serialize(gymRandomDeserializer);
			gymRandomBytes.requireFullyRead("Gym RNG payload");
		}
		// Validate the handler RNG before changing queries or replacing the live
		// battle. A damaged public snapshot must not fail halfway through restore.
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileMark = SnapshotRestoreClock::now();
#endif
		GameRandomizer validatedRandomizer(handler.gameInfo());
		deserializeRandomizerState(randomizerData, validatedRandomizer);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.randomizerPreflightNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		profileMark = profileNow;
#endif

		for(const auto & [heroID, mana] : heroMana)
			if(!dynamic_cast<CGHeroInstance *>(gameState.getObjInstance(heroID)))
				throw std::runtime_error("Battle snapshot hero no longer exists");
		for(const auto & [artifactID, artifactState] : heroArtifactStates)
		{
			auto * hero = dynamic_cast<CGHeroInstance *>(gameState.getObjInstance(artifactState.heroID));
			const auto * artifact = gameState.getMap().getArtifactInstance(artifactID);
			if(!hero || !artifact || artifact->getId() != artifactID || !artifact->getType())
				throw std::runtime_error("Battle snapshot hero artifact no longer exists");
			const auto currentSlot = hero->getArtPos(artifact);
			if(currentSlot != artifactState.slot)
			{
				const bool backpack = artifactState.slot.getNum() >= ArtifactPosition::BACKPACK_START;
				if(backpack)
				{
					if(currentSlot != ArtifactPosition::PRE_FIRST
						&& currentSlot.getNum() > artifactState.slot.getNum())
						throw std::runtime_error("Battle snapshot artifact backpack order changed unexpectedly");
				}
				else if(currentSlot != ArtifactPosition::PRE_FIRST || !hero->isPositionFree(artifactState.slot))
					throw std::runtime_error("Battle snapshot artifact equipment slot is no longer available");
			}
		}
		for(const auto & [playerID, resources] : playerResources)
			if(!gameState.getPlayerState(playerID))
				throw std::runtime_error("Battle snapshot player no longer exists");
		for(const auto & [playerID, timer] : restoredTimerRuntimeState.players)
			if(!gameState.getPlayerState(playerID))
				throw std::runtime_error("Battle snapshot timer references a missing player");
		for(const auto & timer : restoredTimerRuntimeState.handler.timers)
			if(!gameState.getPlayerState(timer.first))
				throw std::runtime_error("Battle snapshot timer handler references a missing player");
		for(const auto & lastUpdate : restoredTimerRuntimeState.handler.lastUpdate)
			if(!gameState.getPlayerState(lastUpdate.first))
				throw std::runtime_error("Battle snapshot timer update references a missing player");
		for(const auto & allowed : restoredTimerRuntimeState.handler.endTurnAllowed)
			if(!gameState.getPlayerState(allowed.first))
				throw std::runtime_error("Battle snapshot timer turn state references a missing player");
		std::optional<BattleResult> restoredResult;
		std::shared_ptr<CBattleQuery> resultQuery;
		if(!battleResultData.empty())
		{
			for(const auto & query : handler.queries->allQueries())
			{
				auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
				if(battleQuery && battleQuery->battleID == battleID)
				{
					resultQuery = std::move(battleQuery);
					break;
				}
			}
			if(!resultQuery)
				throw std::runtime_error("Battle snapshot result query no longer exists");
			SnapshotReader resultBytes(battleResultData);
			BinaryDeserializer resultDeserializer(&resultBytes);
			resultDeserializer.version = ESerializationVersion::CURRENT;
			resultDeserializer.cb = &handler.gameInfo();
			BattleResult value;
			resultDeserializer & value;
			resultBytes.requireFullyRead("battle result payload");
			restoredResult = std::move(value);
		}

#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileMark = SnapshotRestoreClock::now();
		const auto runtimeRebuildStart = profileMark;
#endif
		resetBattleHandlerState(handler);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.handlerCleanupNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		profileMark = profileNow;
#endif
		(*battleIt)->prepareForSnapshotReplacementDestruction();
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto replacementProfileBefore = getBattleSnapshotRuntimeProfile();
		setBattleSnapshotRuntimeProfiling(true);
#endif
		battleIt->reset();
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		setBattleSnapshotRuntimeProfiling(false);
		const auto replacementProfile = getBattleSnapshotRuntimeProfile();
		battleGymSnapshotRestoreProfile.battleStackDestructionNanoseconds +=
			replacementProfile.stackDestructionNanoseconds - replacementProfileBefore.stackDestructionNanoseconds;
		battleGymSnapshotRestoreProfile.battleRootNodeDestructionNanoseconds +=
			replacementProfile.battleRootNodeDestructionNanoseconds
				- replacementProfileBefore.battleRootNodeDestructionNanoseconds;
		battleGymSnapshotRestoreProfile.battleRootNodeParentDetachNanoseconds +=
			replacementProfile.battleRootNodeParentDetachNanoseconds
				- replacementProfileBefore.battleRootNodeParentDetachNanoseconds;
		battleGymSnapshotRestoreProfile.battleRootNodeChildDetachNanoseconds +=
			replacementProfile.battleRootNodeChildDetachNanoseconds
				- replacementProfileBefore.battleRootNodeChildDetachNanoseconds;
		battleGymSnapshotRestoreProfile.battleRootBonusPropagationRemovalNanoseconds +=
			replacementProfile.battleRootBonusPropagationRemovalNanoseconds
				- replacementProfileBefore.battleRootBonusPropagationRemovalNanoseconds;
#endif
		*battleIt = std::move(newBattle);
		BattleInfo & restoredBattle = **battleIt;
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.battleReplacementNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		profileMark = profileNow;
#endif
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto localInitProfileBefore = getBattleSnapshotRuntimeProfile();
		setBattleSnapshotRuntimeProfiling(true);
		try
		{
			restoredBattle.localInitForSnapshot();
			setBattleSnapshotRuntimeProfiling(false);
		}
		catch(...)
		{
			setBattleSnapshotRuntimeProfiling(false);
			throw;
		}
		const auto localInitProfile = getBattleSnapshotRuntimeProfile();
		battleGymSnapshotRestoreProfile.localInitArmyLinksNanoseconds +=
			localInitProfile.armyLinksNanoseconds - localInitProfileBefore.armyLinksNanoseconds;
		battleGymSnapshotRestoreProfile.localInitStackLinksNanoseconds +=
			localInitProfile.stackLinksNanoseconds - localInitProfileBefore.stackLinksNanoseconds;
		battleGymSnapshotRestoreProfile.localInitBattleBonusExportNanoseconds +=
			localInitProfile.battleBonusExportNanoseconds - localInitProfileBefore.battleBonusExportNanoseconds;
#else
		restoredBattle.localInitForSnapshot();
#endif
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.battleLocalInitNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		profileMark = profileNow;
#endif
		const auto & restoredExportedBonuses = restoredBattle.getExportedBonusList();
		boost::container::small_vector<const Bonus *, 16> restoredExportedBonusPointers;
		for(const auto & bonus : restoredExportedBonuses)
			restoredExportedBonusPointers.push_back(bonus.get());
		std::vector<std::shared_ptr<Bonus>> restoredDerivedBonuses;
		for(const auto & bonus : restoredBattle.getRawBonusList())
			if(std::find(restoredExportedBonusPointers.begin(), restoredExportedBonusPointers.end(), bonus.get())
				== restoredExportedBonusPointers.end())
				restoredDerivedBonuses.push_back(bonus);
		BonusList restoredRawBattleBonuses;
		size_t derivedBonusIndex = 0;
		for(const int32_t bonusIndex : rawBattleBonusLayout)
		{
			if(bonusIndex >= 0)
				restoredRawBattleBonuses.push_back(restoredExportedBonuses[static_cast<size_t>(bonusIndex)]);
			else
			{
				if(derivedBonusIndex >= restoredDerivedBonuses.size())
					throw std::runtime_error("Battle snapshot could not rebuild a raw propagated bonus");
				restoredRawBattleBonuses.push_back(restoredDerivedBonuses[derivedBonusIndex++]);
			}
		}
		if(derivedBonusIndex != restoredDerivedBonuses.size())
			throw std::runtime_error("Battle snapshot rebuilt an unexpected raw propagated bonus");
		restoredBattle.restoreRawBonusListForSnapshot(restoredRawBattleBonuses);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.rawBonusRebuildNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		profileMark = profileNow;
#endif

		for(auto & stack : restoredBattle.stacks)
		{
			auto state = stackStates.find(stack->unitId());
			stack->loadBattleSnapshot(state->second);
			stack->nodeHasChanged();
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.stackRuntimeRestoreNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		battleGymSnapshotRestoreProfile.runtimeRebuildNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - runtimeRebuildStart).count());
#endif

		for(const auto & [heroID, mana] : heroMana)
		{
			auto * hero = dynamic_cast<CGHeroInstance *>(gameState.getObjInstance(heroID));
			hero->mana = mana;
		}
		std::vector<std::pair<ArtifactInstanceID, const HeroArtifactState *>> artifactsToRestore;
		artifactsToRestore.reserve(heroArtifactStates.size());
		for(const auto & [artifactID, artifactState] : heroArtifactStates)
			artifactsToRestore.emplace_back(artifactID, &artifactState);
		std::sort(artifactsToRestore.begin(), artifactsToRestore.end(), [](const auto & left, const auto & right)
		{
			if(left.second->heroID != right.second->heroID)
				return left.second->heroID < right.second->heroID;
			return left.second->slot.getNum() < right.second->slot.getNum();
		});
		for(const auto & [artifactID, artifactStatePointer] : artifactsToRestore)
		{
			const auto & artifactState = *artifactStatePointer;
			auto * hero = dynamic_cast<CGHeroInstance *>(gameState.getObjInstance(artifactState.heroID));
			auto * artifactInstance = gameState.getMap().getArtifactInstance(artifactID);
			const auto currentSlot = hero->getArtPos(artifactInstance);
			if(currentSlot == ArtifactPosition::PRE_FIRST)
				gameState.getMap().putArtifactInstance(*hero, artifactID, artifactState.slot);
			const auto currentCharges = artifactInstance->getCharges();
			if(artifactState.charges != currentCharges)
			{
				if(artifactInstance->getType()->isCharged())
				{
					if(artifactState.charges > currentCharges)
						artifactInstance->addCharges(static_cast<uint16_t>(artifactState.charges - currentCharges));
					else
						artifactInstance->discharge(static_cast<uint16_t>(currentCharges - artifactState.charges));
				}
				else
				{
					auto chargeBonuses = artifactInstance->getBonusesOfType(BonusType::ARTIFACT_CHARGE);
					if(chargeBonuses->empty())
					{
						auto bonus = std::make_shared<Bonus>();
						bonus->type = BonusType::ARTIFACT_CHARGE;
						bonus->sid = BonusSourceID(artifactID);
						bonus->val = artifactState.charges;
						artifactInstance->addNewBonus(bonus);
					}
					else
						chargeBonuses->front()->val = artifactState.charges;
					artifactInstance->nodeHasChanged();
				}
			}
			hero->nodeHasChanged();
		}
		for(const auto & [playerID, resources] : playerResources)
		{
			auto * player = gameState.getPlayerState(playerID);
			player->resources = resources;
		}
		for(const auto & [playerID, timer] : restoredTimerRuntimeState.players)
			gameState.getPlayerState(playerID)->turnTimer = timer;
		handler.turnTimerHandler->restoreBattleGymSnapshotState(std::move(restoredTimerRuntimeState.handler));
		if(restoredResult)
			resultQuery->result = std::move(restoredResult);
#if SCRIPTING_ENABLED
		if(!canReuseCurrentScriptState)
		{
			uint64_t restoredScriptEpoch = serverScriptStateEpoch;
			if(!scriptStatePayloadIntact)
			{
				restoredScriptEpoch = serverScriptStateFingerprint ^ hashJsonNode(serverScriptState);
				if(restoredScriptEpoch == serverScriptStateEpoch)
					++restoredScriptEpoch;
			}
			handler.restoreServerScriptStateForBattleSnapshot(serverScriptState, restoredScriptEpoch);
		}
#endif

	#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileMark = SnapshotRestoreClock::now();
	#endif
		deserializeRandomizerState(randomizerData, randomizer);
		if(restoredGymActionRandomizer)
			*gymActionRandomizer = std::move(restoredGymActionRandomizer);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		profileNow = SnapshotRestoreClock::now();
		battleGymSnapshotRestoreProfile.randomizerCommitNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - profileMark).count());
		battleGymSnapshotRestoreProfile.totalNanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(profileNow - restoreStart).count());
		++battleGymSnapshotRestoreProfile.calls;
#endif
	}

	uint64_t fingerprint() const
	{
		uint64_t hash = 14695981039346656037ull;
		hashBytes(hash, &compatibilityFingerprint, sizeof(compatibilityFingerprint));
		hashBytes(hash, battleData.data(), battleData.size());
		hashBytes(hash, timerData.data(), timerData.size());
		const uint64_t rawBattleBonusCount = rawBattleBonusLayout.size();
		hashBytes(hash, &rawBattleBonusCount, sizeof(rawBattleBonusCount));
		for(const auto bonusIndex : rawBattleBonusLayout)
			hashBytes(hash, &bonusIndex, sizeof(bonusIndex));
		const uint64_t obstacleStateCount = spellObstacleStates.size();
		hashBytes(hash, &obstacleStateCount, sizeof(obstacleStateCount));
		for(const auto & obstacle : spellObstacleStates)
		{
			hashBytes(hash, &obstacle.uniqueID, sizeof(obstacle.uniqueID));
			hashBytes(hash, &obstacle.removeOnTrigger, sizeof(obstacle.removeOnTrigger));
			hashBytes(hash, &obstacle.revealed, sizeof(obstacle.revealed));
		}
		hashBytes(hash, randomizerData.data(), randomizerData.size());
		if(gymActionRandomizerData)
			hashBytes(hash, gymActionRandomizerData->data(), gymActionRandomizerData->size());
		hashBytes(hash, battleResultData.data(), battleResultData.size());
		hashBytes(hash, &hasPendingCreatureSpell, sizeof(hasPendingCreatureSpell));
		hashBytes(hash, &pendingCreatureSpellStack, sizeof(pendingCreatureSpellStack));
		hashBytes(hash, &pendingCreatureSpell, sizeof(pendingCreatureSpell));
#if SCRIPTING_ENABLED
		const uint64_t scriptStateHash = hashJsonNode(serverScriptState);
		hashBytes(hash, &scriptStateHash, sizeof(scriptStateHash));
#endif
		for(const auto & [stackID, state] : stackStates)
		{
			hashBytes(hash, &stackID, sizeof(stackID));
			hashUnitState(hash, state);
		}
		for(const auto & [heroID, mana] : heroMana)
		{
			const auto id = heroID.getNum();
			hashBytes(hash, &id, sizeof(id));
			hashBytes(hash, &mana, sizeof(mana));
		}
		for(const auto & [artifactID, artifactState] : heroArtifactStates)
		{
			const auto id = artifactID.getNum();
			hashBytes(hash, &id, sizeof(id));
			const auto heroID = artifactState.heroID.getNum();
			const auto slot = artifactState.slot.getNum();
			hashBytes(hash, &heroID, sizeof(heroID));
			hashBytes(hash, &slot, sizeof(slot));
			hashBytes(hash, &artifactState.charges, sizeof(artifactState.charges));
		}
		for(const auto & [playerID, resources] : playerResources)
		{
			const auto id = playerID.getNum();
			hashBytes(hash, &id, sizeof(id));
			for(const auto amount : resources)
				hashBytes(hash, &amount, sizeof(amount));
		}
		const auto queryID = nextQueryID.getNum();
		hashBytes(hash, &queryID, sizeof(queryID));
		hashLayout(hash, layout);
		return hash;
	}

	/// Measure the binary sections plus compact JSON form of the Lua state.
	/// Typed runtime maps and container/node allocator overhead are excluded.
	size_t serializedSectionBytes() const
	{
		size_t result = battleData.size() + timerData.size() + randomizerData.size() + battleResultData.size();
		if(gymActionRandomizerData)
			result += gymActionRandomizerData->size();
		if(!serverScriptState.isNull())
			result += serverScriptState.toCompactString().size();
		return result;
	}

	BattleID battleID;
	uint64_t compatibilityFingerprint = 0;
	QueryID nextQueryID;
	BattleLayout layout;
	std::map<uint32_t, battle::UnitRuntimeSnapshot> stackStates;
	std::map<ObjectInstanceID, int32_t> heroMana;
	std::map<ArtifactInstanceID, HeroArtifactState> heroArtifactStates;
	std::map<PlayerColor, TResources> playerResources;
	std::vector<SpellObstacleRuntimeState> spellObstacleStates;
	std::vector<std::byte> battleData;
	std::vector<std::byte> timerData;
	boost::container::small_vector<int32_t, 16> rawBattleBonusLayout;
	std::vector<std::byte> randomizerData;
	std::shared_ptr<const std::vector<std::byte>> gymActionRandomizerData;
	std::vector<std::byte> battleResultData;
	bool hasPendingCreatureSpell = false;
	uint32_t pendingCreatureSpellStack = 0;
	int32_t pendingCreatureSpell = -1;
#if SCRIPTING_ENABLED
	JsonNode serverScriptState;
	uint64_t serverScriptStateEpoch = 0;
	uint64_t serverScriptRuntimeID = 0;
	uint64_t serverScriptStateFingerprint = 0;
#endif

private:
	friend class BattleGymSession;

	// Legal actions are a derived, state-local cache. Keep them only as a
	// private optimization hint; they are not part of the native state hash.
	std::shared_ptr<const std::vector<BattleAction>> cachedLegalActions;
	uint64_t cachedLegalActionsFingerprint = 0;

	static void validateQueryBoundary(CGameHandler & handler, const BattleID & expectedBattleID)
	{
		std::set<const CQuery *> visited;
		bool foundBattleQuery = false;
		for(const auto & query : handler.queries->allQueries())
		{
			if(!query)
				throw std::runtime_error("Battle snapshot cannot include a null query");
			if(!visited.insert(query.get()).second)
				continue;

			if(const auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query))
			{
				if(battleQuery->battleID != expectedBattleID)
					throw std::runtime_error("Battle snapshot cannot include a query for another battle");
				foundBattleQuery = true;
				continue;
			}
			if(const auto dialogQuery = std::dynamic_pointer_cast<CBattleDialogQuery>(query))
			{
				if(dialogQuery->isForBattle(expectedBattleID))
					continue;
				throw std::runtime_error("Battle snapshot cannot include a dialog query for another battle");
			}
			throw std::runtime_error("Battle snapshot cannot include a query outside its battle context");
		}
		if(!foundBattleQuery)
			throw std::runtime_error("Battle snapshot requires its battle query to remain active");
	}

	static uint64_t hashJsonNode(const JsonNode & value)
	{
		return value.fingerprint();
	}

	static void captureHeroArtifacts(const CGHeroInstance & hero,
		std::map<ArtifactInstanceID, HeroArtifactState> & output)
	{
		const auto capture = [&hero, &output](ArtifactPosition slot, const CArtifactInstance * artifact)
		{
			if(artifact)
				output.emplace(artifact->getId(), HeroArtifactState{hero.id, slot, artifact->getCharges()});
		};
		for(const auto & [slot, artifactInfo] : hero.artifactsWorn)
			if(!artifactInfo.locked)
				capture(slot, artifactInfo.getArt());
		for(size_t index = 0; index < hero.artifactsInBackpack.size(); ++index)
			if(!hero.artifactsInBackpack[index].locked)
				capture(ArtifactPosition(ArtifactPosition::BACKPACK_START + static_cast<int32_t>(index)),
					hero.artifactsInBackpack[index].getArt());
	}

	static void deserializeRandomizerState(const std::vector<std::byte> & data, GameRandomizer & target)
	{
		SnapshotReader bytes(data);
		BinaryDeserializer deserializer(&bytes);
		deserializer.version = ESerializationVersion::CURRENT;
		target.serialize(deserializer);
		bytes.requireFullyRead("handler RNG payload");
	}

	static const SpellCreatedObstacle * asSpellCreatedObstacle(const CObstacleInstance & obstacle)
	{
		if(obstacle.obstacleType != CObstacleInstance::SPELL_CREATED && obstacle.obstacleType != CObstacleInstance::MOAT)
			return nullptr;
		return dynamic_cast<const SpellCreatedObstacle *>(&obstacle);
	}

	static SpellCreatedObstacle * asSpellCreatedObstacle(CObstacleInstance & obstacle)
	{
		if(obstacle.obstacleType != CObstacleInstance::SPELL_CREATED && obstacle.obstacleType != CObstacleInstance::MOAT)
			return nullptr;
		return dynamic_cast<SpellCreatedObstacle *>(&obstacle);
	}

	void restoreSpellObstacleState(BattleInfo & battle) const
	{
		std::map<int32_t, const SpellObstacleRuntimeState *> statesByID;
		for(const auto & state : spellObstacleStates)
			if(!statesByID.emplace(state.uniqueID, &state).second)
				throw std::runtime_error("Battle snapshot contains duplicate spell obstacle state IDs");

		for(const auto & obstacle : battle.obstacles)
		{
			auto * spellObstacle = asSpellCreatedObstacle(*obstacle);
			if(!spellObstacle)
				continue;
			auto state = statesByID.find(obstacle->uniqueID);
			if(state == statesByID.end())
				throw std::runtime_error("Battle snapshot is missing spell obstacle runtime state");
			spellObstacle->removeOnTrigger = state->second->removeOnTrigger;
			spellObstacle->revealed = state->second->revealed;
			statesByID.erase(state);
		}
		if(!statesByID.empty())
			throw std::runtime_error("Battle snapshot spell obstacle runtime state does not match its battle data");
	}

	void resetBattleHandlerState(CGameHandler & handler) const
	{
		std::set<const CQuery *> seen;
		for(const auto & query : handler.queries->allQueries())
		{
			if(!query || !seen.insert(query.get()).second)
				continue;

			if(auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query); battleQuery && battleQuery->battleID == battleID)
				battleQuery->result.reset();

			if(auto dialogQuery = std::dynamic_pointer_cast<CBattleDialogQuery>(query); dialogQuery && dialogQuery->isForBattle(battleID))
				handler.queries->removeQueryWithoutCallbacks(query);
		}
		handler.battles->clearForBattleSnapshot(battleID);
		handler.QID = nextQueryID;
	}

	static void hashBytes(uint64_t & hash, const void * data, size_t size)
	{
		const auto * bytes = static_cast<const unsigned char *>(data);
		for(size_t i = 0; i < size; ++i)
		{
			hash ^= bytes[i];
			hash *= 1099511628211ull;
		}
	}

	static void hashLayout(uint64_t & hash, const BattleLayout & value)
	{
		for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			for(const auto & hex : value.units[side])
			{
				const int16_t position = hex.toInt();
				hashBytes(hash, &position, sizeof(position));
			}
			for(const auto & hex : value.warMachines[side])
			{
				const int16_t position = hex.toInt();
				hashBytes(hash, &position, sizeof(position));
			}
			const int16_t commander = value.commanders[side].toInt();
			hashBytes(hash, &commander, sizeof(commander));
		}
		hashBytes(hash, &value.tacticsAllowed, sizeof(value.tacticsAllowed));
		hashBytes(hash, &value.obstaclesAllowed, sizeof(value.obstaclesAllowed));
	}

	static void hashUnitState(uint64_t & hash, const battle::UnitRuntimeSnapshot & state)
	{
		hashBytes(hash, &state.cloned, sizeof(state.cloned));
		hashBytes(hash, &state.defending, sizeof(state.defending));
		hashBytes(hash, &state.defendingAnim, sizeof(state.defendingAnim));
		hashBytes(hash, &state.drainedMana, sizeof(state.drainedMana));
		hashBytes(hash, &state.fear, sizeof(state.fear));
		hashBytes(hash, &state.hadMorale, sizeof(state.hadMorale));
		hashBytes(hash, &state.castSpellThisTurn, sizeof(state.castSpellThisTurn));
		hashBytes(hash, &state.ghost, sizeof(state.ghost));
		hashBytes(hash, &state.ghostPending, sizeof(state.ghostPending));
		hashBytes(hash, &state.movedThisRound, sizeof(state.movedThisRound));
		hashBytes(hash, &state.summoned, sizeof(state.summoned));
		hashBytes(hash, &state.waiting, sizeof(state.waiting));
		hashBytes(hash, &state.waitedThisTurn, sizeof(state.waitedThisTurn));
		hashBytes(hash, &state.castsUsed, sizeof(state.castsUsed));
		hashBytes(hash, &state.counterAttacksUsed, sizeof(state.counterAttacksUsed));
		hashBytes(hash, &state.counterAttackTotalCache, sizeof(state.counterAttackTotalCache));
		hashBytes(hash, &state.firstHPleft, sizeof(state.firstHPleft));
		hashBytes(hash, &state.fullUnits, sizeof(state.fullUnits));
		hashBytes(hash, &state.resurrected, sizeof(state.resurrected));
		hashBytes(hash, &state.shotsUsed, sizeof(state.shotsUsed));
		hashBytes(hash, &state.cloneID, sizeof(state.cloneID));
		const int16_t position = state.position.toInt();
		hashBytes(hash, &position, sizeof(position));
	}
};
