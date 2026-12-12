#include "StdInc.h"

#include "lib/GameLibrary.h"
#include "lib/IGameSettings.h"
#include "lib/modding/CModHandler.h"
#if SCRIPTING_ENABLED
#include "lib/ScriptHandler.h"
#endif
#include "lib/BattleFieldHandler.h"
#include "lib/ObstacleHandler.h"
#include "lib/TerrainHandler.h"
#include "lib/CSkillHandler.h"
#include "lib/StartInfo.h"
#include "lib/CRandomGenerator.h"
#include "lib/callback/GameRandomizer.h"
#include "lib/gameState/CGameState.h"
#include "lib/mapping/CMap.h"
#include "lib/mapping/CMapService.h"
#include "lib/mapping/CMapHeader.h"
#include "lib/mapping/MapFormatJson.h"
#include "lib/filesystem/CMemoryBuffer.h"
#include "lib/filesystem/AdapterLoaders.h"
#include "lib/filesystem/Filesystem.h"
#include "lib/filesystem/CZipSaver.h"
#include "lib/battle/BattleAction.h"
#include "lib/battle/BattleInfo.h"
#include "lib/battle/BattleLayout.h"
#include "lib/battle/BattleSide.h"
#include "lib/networkPacks/PacksForClientBattle.h"
#include "lib/entities/faction/CTownHandler.h"
#include "lib/CStack.h"
#include "lib/CPlayerState.h"
#include "lib/bonuses/Bonus.h"
#include "lib/bonuses/BonusParameters.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/mapObjects/MiscObjects.h"
#include "lib/mapObjects/army/CArmedInstance.h"
#include "lib/entities/hero/CHeroHandler.h"
#include "lib/entities/hero/CHeroClass.h"
#include "lib/entities/artifact/CArtifactInstance.h"
#include "lib/entities/artifact/CArtHandler.h"
#include "lib/entities/artifact/ArtifactUtils.h"
#include "lib/LoadProgress.h"
#include "lib/logging/CLogger.h"
#include "server/CGameHandler.h"
#include "server/IGameServer.h"
#include "server/battles/BattleProcessor.h"
#include "BattleSnapshot.h"
#include "BattleGymSession.h"
#include "BattleGymEnvironment.h"
#include "BattleGymVectorEnvironment.h"
#include "BattleGymRuntime.h"

#include <chrono>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

static uint64_t hashBattleGymContentCompatibility(const GameLibrary & library)
{
	uint64_t hash = 14695981039346656037ull;
	auto hashBytes = [&hash](const void * data, size_t size)
	{
		const auto * bytes = static_cast<const uint8_t *>(data);
		for(size_t index = 0; index < size; ++index)
		{
			hash ^= bytes[index];
			hash *= 1099511628211ull;
		}
	};
	auto hashString = [&hashBytes](const std::string & value)
	{
		const uint64_t size = value.size();
		hashBytes(&size, sizeof(size));
		hashBytes(value.data(), value.size());
	};
	static constexpr char pinnedSourceCommit[] = "6901839ae9760dfcd1d5ff2c4aa4ef6968fee752";
	hashString(pinnedSourceCommit);
	const std::string engineSettings = library.engineSettings()->getFullConfig().toCompactString();
	hashString(engineSettings);
	for(const auto & [modName, checksum] : library.modh->getActiveModChecksums())
	{
		hashString(modName);
		hashBytes(&checksum, sizeof(checksum));
	}
#if SCRIPTING_ENABLED
	if(library.scriptHandler)
		for(const auto & [scriptName, script] : library.scriptHandler->objects)
		{
			hashString(scriptName);
			hashString(script->sourcePath);
			hashString(script->getSource());
			hashBytes(&script->implements, sizeof(script->implements));
		}
#endif
	return hash;
}

class HeadlessGameServer final : public IGameServer
{
public:
	explicit HeadlessGameServer(std::shared_ptr<CGameState> state, bool recordActionTrace)
		: state(std::move(state)), recordActionTrace(recordActionTrace)
	{
	}

	void setState(EServerState newState) override { serverState = newState; }
	EServerState getState() const override { return serverState; }
	bool isPlayerHost(const PlayerColor &) const override { return false; }
	bool hasPlayerAt(PlayerColor, GameConnectionID) const override { return true; }
	bool hasBothPlayersAtSameConnection(PlayerColor, PlayerColor) const override { return false; }
	void applyPack(CPackForClient & pack) override
	{
		if(recordActionTrace)
		{
			if(const auto * action = dynamic_cast<const StartAction *>(&pack))
				actionTraceValue.push_back(action->ba);
			if(const auto * effect = dynamic_cast<const BattleTriggerEffect *>(&pack))
			{
				if(effect->effect == BonusType::FEARFUL)
					fearTriggerTraceValue.push_back(static_cast<uint32_t>(effect->stackID));
				if(effect->effect == BonusType::MORALE)
					moraleTriggerTraceValue.push_back(static_cast<uint32_t>(effect->stackID));
			}
			if(const auto * attack = dynamic_cast<const BattleAttack *>(&pack))
			{
				BattleGymAttackTrace trace;
				trace.attackerStack = attack->stackAttacking;
				trace.flags = attack->flags;
				trace.spellID = attack->spellID.getNum();
				trace.targetDamage.reserve(attack->bsa.size());
				for(const auto & target : attack->bsa)
					trace.targetDamage.emplace_back(target.stackAttacked, target.damageAmount);
				attackTraceValue.push_back(std::move(trace));
			}
		}
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto start = std::chrono::steady_clock::now();
#endif
		state->apply(pack);
#if defined(VCMI_GYM_PROFILE_OBSERVATION)
		const auto end = std::chrono::steady_clock::now();
		++battleGymPackApplyProfile.calls;
		battleGymPackApplyProfile.nanoseconds += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
#endif
	}
	void sendPack(CPackForClient &, GameConnectionID) override {}
	const std::vector<BattleAction> & actionTrace() const { return actionTraceValue; }
	const std::vector<uint32_t> & fearTriggerTrace() const { return fearTriggerTraceValue; }
	const std::vector<uint32_t> & moraleTriggerTrace() const { return moraleTriggerTraceValue; }
	const std::vector<BattleGymAttackTrace> & attackTrace() const { return attackTraceValue; }

private:
	std::shared_ptr<CGameState> state;
	EServerState serverState = EServerState::GAMEPLAY;
	bool recordActionTrace;
	std::vector<BattleAction> actionTraceValue;
	std::vector<uint32_t> fearTriggerTraceValue;
	std::vector<uint32_t> moraleTriggerTraceValue;
	std::vector<BattleGymAttackTrace> attackTraceValue;
};

class BattleFixtureMapService final : public IMapService
{
public:
	explicit BattleFixtureMapService(GameLibrary & library, const BattleGymScenarioConfig & config)
		: mapName(config.siege.enabled ? "BattleGymSiegeFixture" : "BattleGymFixture"),
		  terrainCode(getTerrainCode(library, config.terrainId)),
		  townFactionKey(config.siege.enabled ? getTownFactionKey(library, config.siege.townFactionId) : std::string())
	{
		auto io = std::make_shared<CProxyIOApi>(&initialBuffer);
		CZipSaver saver(io, "_");
		const int width = config.siege.enabled ? 36 : 8;
		const int height = config.siege.enabled ? 20 : 8;
		addContents(saver, battleMapHeader(width, height), "header.json");
		addContents(saver, battleMapObjects(library, config, townFactionKey), "objects.json");
		addContents(saver, battleMapTerrain(width, height, terrainCode), "surface_terrain.json");
	}

	std::unique_ptr<CMap> loadMap(const ResourcePath &, IGameInfoCallback * callback) const override
	{
		initialBuffer.seek(0);
		CMapLoaderJson loader(&initialBuffer);
		return loader.loadMap(callback);
	}

	std::unique_ptr<CMapHeader> loadMapHeader(const ResourcePath &, bool = false) const override
	{
		initialBuffer.seek(0);
		CMapLoaderJson loader(&initialBuffer);
		return loader.loadMapHeader();
	}

	std::unique_ptr<CMap> loadMap(const ui8 *, int, const std::string &, const std::string &, const std::string &, IGameInfoCallback * callback) const override
	{
		return loadMap(ResourcePath(mapName), callback);
	}

	std::unique_ptr<CMapHeader> loadMapHeader(const ui8 *, int, const std::string &, const std::string &, const std::string &) const override
	{
		return loadMapHeader(ResourcePath(mapName));
	}

	void saveMap(const std::unique_ptr<CMap> &, boost::filesystem::path) const override
	{
		throw std::runtime_error("BattleFixtureMapService does not save maps");
	}

private:
	static std::string getTownFactionKey(GameLibrary & library, int32_t townFactionId)
	{
		if(townFactionId == -1)
			townFactionId = FactionID::CASTLE.getNum();
		if(townFactionId < 0 || townFactionId >= static_cast<int32_t>(library.townh->objects.size()))
			throw std::invalid_argument("Battle scenario contains an unknown VCMI town faction ID");
		const auto & faction = library.townh->objects[townFactionId];
		if(!faction || !faction->town)
			throw std::invalid_argument("Battle scenario town faction has no native VCMI town");
		return faction->getJsonKey();
	}

	static std::string getTerrainCode(GameLibrary & library, int32_t terrainId)
	{
		if(terrainId < 0 || terrainId >= static_cast<int32_t>(library.terrainTypeHandler->objects.size()))
			throw std::invalid_argument("Battle scenario contains an unknown VCMI terrain ID");
		const auto & terrain = library.terrainTypeHandler->objects[terrainId];
		if(!terrain || terrain->shortIdentifier.size() != 2)
			throw std::invalid_argument("Battle scenario terrain has no valid VCMI map identifier");
		return terrain->shortIdentifier;
	}

	static void configureMapHero(JsonNode & object, GameLibrary & library, int32_t heroTypeId)
	{
		if(heroTypeId == -1)
			return;
		if(heroTypeId < 0 || heroTypeId >= static_cast<int32_t>(library.heroh->objects.size()))
			throw std::invalid_argument("Battle scenario contains an unknown VCMI hero ID");
		const auto & hero = library.heroh->objects[heroTypeId];
		if(!hero || !hero->heroClass)
			throw std::invalid_argument("Battle scenario hero has no VCMI hero class");
		object["options"]["type"].String() = hero->getJsonKey();
		object["subtype"].String() = hero->heroClass->getJsonKey();
	}

	static std::string battleMapHeader(int width, int height)
	{
		const std::string source = R"json({
			"allowedAbilities": {}, "allowedArtifacts": {}, "allowedHeroes": {}, "allowedSpells": {},
			"defeatIconIndex": 0, "difficulty": "NORMAL",
			"mapLevels": {"surface": {"height": 8, "index": 0, "width": 8}},
			"mods": [], "name": "Battle Gym fixture",
			"players": {
				"blue": {"canPlay": "PlayerOrAI", "mainHero": "christian", "heroes": {"hero_1": {"type": "christian"}}},
				"red": {"canPlay": "PlayerOrAI", "mainHero": "catherine", "heroes": {"hero_0": {"type": "catherine"}}}
			},
			"versionMajor": 1, "versionMinor": 0, "victoryIconIndex": 0
		})json";
		JsonNode header(source.data(), source.size(), "battle-gym-header.json");
		header["mapLevels"]["surface"]["height"].Integer() = height;
		header["mapLevels"]["surface"]["width"].Integer() = width;
		return header.toString();
	}

	static std::string battleMapObjects(GameLibrary & library, const BattleGymScenarioConfig & config,
		const std::string & townFactionKey)
	{
		const std::string source = R"json({
			"hero_0": {"l": 0, "template": {"animation": "AH00_", "editorAnimation": "AH00_E", "mask": ["VV", "AV"], "visitableFrom": ["+++", "+-+", "+++"]}, "x": 2, "y": 2, "type": "hero", "subtype": "knight", "options": {"owner": "red", "type": "catherine"}},
			"hero_1": {"l": 0, "template": {"animation": "AH00_", "editorAnimation": "AH00_E", "mask": ["VV", "AV"], "visitableFrom": ["+++", "+-+", "+++"]}, "x": 6, "y": 2, "type": "hero", "subtype": "knight", "options": {"owner": "blue", "type": "lordHaart"}}
		})json";
		JsonNode objects(source.data(), source.size(), "battle-gym-objects.json");
		// In open battles, blue is the headless attacker. In siege battles, blue
		// owns the defended town and red is the opposing attacker.
		configureMapHero(objects["hero_1"], library, config.attacker.hero.heroTypeId);
		configureMapHero(objects["hero_0"], library, config.defender.hero.heroTypeId);
		const auto addGarrison = [&objects](const std::string & key, const std::string & owner, int x)
		{
			const std::string source = R"json({
				"l": 0,
				"subtype": "normal",
				"template": {"animation": "AVCGAR10", "editorAnimation": "AVCGAR10", "mask": ["VVVV","VBAB"], "visitableFrom": ["+++","+-+","+++"]},
				"type": "garrisonHorizontal", "x": 0, "y": 5,
				"options": {"army": [], "owner": "blue", "removableUnits": true}
			})json";
			JsonNode garrison(source.data(), source.size(), "battle-gym-garrison.json");
			garrison["x"].Integer() = x;
			garrison["options"]["owner"].String() = owner;
			objects[key] = std::move(garrison);
		};
		if(!config.attacker.hero.included)
			addGarrison("garrison_attacker", config.siege.enabled ? "red" : "blue", 3);
		if(!config.siege.enabled && !config.defender.hero.included)
			addGarrison("garrison_defender", "red", 7);
		if(config.siege.enabled)
		{
			const std::string townSource = R"json({
				"l": 0,
				"subtype": "castle",
				"template": {"animation": "AVCCASX0", "editorAnimation": "AVCCASX0", "mask": ["VVVVVV","VVVVVV","VVVVVV","VVBBBV","VBBBBB","VBBABB"], "visitableFrom": ["---","+-+","+++"]},
				"type": "town", "x": 28, "y": 14,
				"options": {"army": [], "buildings": {}, "hasFort": false, "spells": {}, "tightFormation": "tight"}
			})json";
			objects["town_0"] = JsonNode(townSource.data(), townSource.size(), "battle-gym-town.json");
			objects["town_0"]["subtype"].String() = townFactionKey;
		}
		return objects.toString();
	}

	static std::string battleMapTerrain(int width, int height, const std::string & terrainCode)
	{
		JsonNode terrain;
		terrain.setType(JsonNode::JsonType::DATA_VECTOR);
		for(int y = 0; y < height; ++y)
		{
			JsonNode row;
			row.setType(JsonNode::JsonType::DATA_VECTOR);
			for(int x = 0; x < width; ++x)
				row.Vector().emplace_back(terrainCode + "25_");
			terrain.Vector().push_back(std::move(row));
		}
		return terrain.toString();
	}

	void addContents(CZipSaver & saver, const std::string & contents, const std::string & filename)
	{
		auto output = saver.addFile(filename);
		if (output->write(reinterpret_cast<const ui8 *>(contents.data()), contents.size()) != contents.size())
			throw std::runtime_error("Failed to prepare the synthetic VCMI battle map");
	}

	std::string mapName;
	std::string terrainCode;
	std::string townFactionKey;
	mutable CMemoryBuffer initialBuffer;
};

static std::vector<CGHeroInstance *> findStartingHeroes(CGameState & state)
{
	std::vector<CGHeroInstance *> result;
	for (const auto & id : state.getMap().getHeroesOnMap())
	{
		auto * hero = state.getHero(id);
		if (hero && hero->getOwner().isValidPlayer())
			result.push_back(hero);
	}
	return result;
}

static CGGarrison * findScenarioGarrison(CGameState & state, PlayerColor owner)
{
	for(auto & object : state.getMap().objects)
		if(auto garrison = std::dynamic_pointer_cast<CGGarrison>(object); garrison && garrison->getOwner() == owner)
		{
			if(!garrison->cb)
				throw std::runtime_error("Generated battle fixture garrison has no VCMI game callback");
			if(!state.getMap().isInTheMap(garrison->visitablePos()))
			{
				const auto tile = garrison->visitablePos();
				throw std::runtime_error("Generated battle fixture garrison has invalid visitable tile "
					+ std::to_string(tile.x) + "," + std::to_string(tile.y) + "," + std::to_string(tile.z)
					+ " on map " + std::to_string(state.getMap().width) + "x" + std::to_string(state.getMap().height));
			}
			return garrison.get();
		}
	throw std::runtime_error("The generated battle fixture is missing a configured hero-less army garrison");
}

static void installConfiguredArmy(CArmedInstance & army, const BattleGymSideConfig & side);
static void configureHero(GameLibrary & library, CGameHandler & handler, CGHeroInstance & hero, const BattleGymHeroConfig & config);
static void configurePlayerResources(CGameState & state, PlayerColor player, const BattleGymSideConfig & side);
static void installAdjacentSpellcasterBonus(CArmedInstance & army);
static void installWeightedSpellcasterBonuses(CArmedInstance & army);
static void installRandomGenieSpellcasterBonus(CArmedInstance & army);
static void installLongWeaponBonus(CArmedInstance & army);
static void installFearfulBonus(CArmedInstance & army);
static void installSpellMasteryBonusForFixture(CGHeroInstance & hero, SpellID spellID, int32_t mastery);
static void applyInitialObstacleOverrides(CGameState & state, GameLibrary & library, BattleID battleID,
	const std::vector<BattleGymObstacleOverride> & overrides);
static void startMap(CGameState & state, IMapService & mapService, GameRandomizer & randomizer, const std::string & mapName);

static BattleLayout createScenarioBattleLayout(const CGameState & state, const BattleGymScenarioConfig & config,
	const CArmedInstance * attacker, const CArmedInstance * defender)
{
	const JsonNode & layouts = state.getSettings().getValue(EGameSettings::COMBAT_LAYOUTS);
	if(config.layoutName.empty() || layouts[config.layoutName].isNull())
		throw std::invalid_argument("Battle scenario names an unknown native VCMI combat layout: " + config.layoutName);
	return BattleLayout::createLayout(state, config.layoutName, attacker, defender);
}

static std::tuple<BattleID, CGHeroInstance *, CGHeroInstance *> startSyntheticBattle(CGameState & state, CGameHandler & handler,
	GameLibrary & library, const BattleGymScenarioConfig & config, bool addAdjacentSpellcasterBonus = false,
	bool addWeightedSpellcasterBonus = false, bool addRandomGenieSpellcasterBonus = false,
	bool addLongWeaponBonus = false, bool addFearfulBonus = false,
	SpellID fixtureMasterySpell = SpellID::NONE, int32_t fixtureMasteryLevel = -1)
{
	auto heroes = findStartingHeroes(state);
	if(heroes.size() < 2)
		throw std::runtime_error("Generated battle fixture produced " + std::to_string(heroes.size())
			+ " owned heroes across " + std::to_string(state.getMap().objects.size()) + " map objects and "
			+ std::to_string(state.getMap().getHeroesOnMap().size()) + " hero IDs (map "
			+ std::to_string(state.getMap().width) + "x" + std::to_string(state.getMap().height) + ", loaded heroes "
			+ std::to_string(state.getMap().getObjects<CGHeroInstance>().size()) + ", placeholders "
			+ std::to_string(state.getMap().getObjects<CGHeroPlaceholder>().size()) + ")");
	CGHeroInstance * attacker = nullptr;
	for(auto * hero : heroes)
	{
		const auto * player = state.getPlayerState(hero->getOwner());
		if(player && player->isHuman())
		{
			attacker = hero;
			break;
		}
	}
	if(!attacker)
		attacker = heroes.front();
	CGHeroInstance * defender = nullptr;
	for(auto * hero : heroes)
	{
		if(hero != attacker && state.getPlayerRelations(attacker->getOwner(), hero->getOwner()) == PlayerRelations::ENEMIES)
		{
			defender = hero;
			break;
		}
	}
	if(!defender)
		throw std::runtime_error("Selected map did not produce two enemy heroes");
	if(config.attacker.hero.included)
		configureHero(library, handler, *attacker, config.attacker.hero);
	if(config.defender.hero.included)
		configureHero(library, handler, *defender, config.defender.hero);
	if(fixtureMasteryLevel >= 0)
		installSpellMasteryBonusForFixture(*attacker, fixtureMasterySpell, fixtureMasteryLevel);
	CArmedInstance * attackerArmy = config.attacker.hero.included
		? static_cast<CArmedInstance *>(attacker)
		: static_cast<CArmedInstance *>(findScenarioGarrison(state, attacker->getOwner()));
	CArmedInstance * defenderArmy = config.defender.hero.included
		? static_cast<CArmedInstance *>(defender)
		: static_cast<CArmedInstance *>(findScenarioGarrison(state, defender->getOwner()));
	installConfiguredArmy(*attackerArmy, config.attacker);
	installConfiguredArmy(*defenderArmy, config.defender);
	configurePlayerResources(state, attacker->getOwner(), config.attacker);
	configurePlayerResources(state, defender->getOwner(), config.defender);
	if(addAdjacentSpellcasterBonus)
	{
		installAdjacentSpellcasterBonus(*attackerArmy);
		installAdjacentSpellcasterBonus(*defenderArmy);
	}
	if(addWeightedSpellcasterBonus)
		installWeightedSpellcasterBonuses(*attackerArmy);
	if(addRandomGenieSpellcasterBonus)
		installRandomGenieSpellcasterBonus(*attackerArmy);
	if(addLongWeaponBonus)
		installLongWeaponBonus(*attackerArmy);
	if(addFearfulBonus)
		installFearfulBonus(*attackerArmy);
	BattleLayout layout = createScenarioBattleLayout(state, config, attackerArmy, defenderArmy);
	handler.battles->startBattle(attackerArmy, defenderArmy, defender->visitablePos(),
		config.attacker.hero.included ? attacker : nullptr, config.defender.hero.included ? defender : nullptr, layout, nullptr,
		BattleField(config.battlefieldId));
	return {BattleID(state.nextBattleID.getNum() - 1), attacker, defender};
}

static std::tuple<BattleID, CGHeroInstance *, CGHeroInstance *, CGTownInstance *> startSiegeBattle(CGameState & state,
	CGameHandler & handler, GameLibrary & library, const BattleGymScenarioConfig & config,
	SpellID fixtureMasterySpell = SpellID::NONE, int32_t fixtureMasteryLevel = -1)
{
	CGTownInstance * town = nullptr;
	for(const auto & id : state.getMap().getAllTowns())
	{
		if(auto candidate = std::dynamic_pointer_cast<CGTownInstance>(state.getMap().objects.at(id.getNum())))
		{
			town = candidate.get();
			break;
		}
	}
	if(!town)
		throw std::runtime_error("The generated siege fixture map did not contain its configured town");

	auto heroes = findStartingHeroes(state);
	CGHeroInstance * defender = nullptr;
	for(auto * hero : heroes)
	{
		const auto * player = state.getPlayerState(hero->getOwner());
		if(player && player->isHuman())
		{
			defender = hero;
			break;
		}
	}
	if(!defender)
		throw std::runtime_error("The siege fixture has no headless human town defender");
	town->tempOwner = defender->getOwner();
	if(config.siege.fort || config.siege.citadel || config.siege.castle)
		town->addBuilding(BuildingID::FORT);
	if(config.siege.citadel || config.siege.castle)
		town->addBuilding(BuildingID::CITADEL);
	if(config.siege.castle)
		town->addBuilding(BuildingID::CASTLE);
	std::set<int32_t> configuredBuildingIds;
	const auto * townType = town->getTown();
	for(const int32_t buildingValue : config.siege.buildingIds)
	{
		const BuildingID buildingID(buildingValue);
		if(!configuredBuildingIds.insert(buildingValue).second)
			throw std::invalid_argument("Battle scenario repeats a native town building ID");
		if(!townType || townType->buildings.find(buildingID) == townType->buildings.end())
			throw std::invalid_argument("Battle scenario building ID is not in the selected VCMI town catalog");
		town->addBuilding(buildingID);
	}
	CGHeroInstance * attacker = nullptr;
	for(auto * hero : heroes)
		if(hero != defender && state.getPlayerRelations(hero->getOwner(), defender->getOwner()) == PlayerRelations::ENEMIES)
		{
			attacker = hero;
			break;
		}
	if(!attacker)
		throw std::runtime_error("The siege fixture has no enemy attacker hero");

	if(config.attacker.hero.included)
		configureHero(library, handler, *attacker, config.attacker.hero);
	if(config.defender.hero.included)
		configureHero(library, handler, *defender, config.defender.hero);
	if(fixtureMasteryLevel >= 0)
		installSpellMasteryBonusForFixture(*attacker, fixtureMasterySpell, fixtureMasteryLevel);
	CArmedInstance * attackerArmy = config.attacker.hero.included
		? static_cast<CArmedInstance *>(attacker)
		: static_cast<CArmedInstance *>(findScenarioGarrison(state, attacker->getOwner()));
	installConfiguredArmy(*attackerArmy, config.attacker);
	installConfiguredArmy(*town, config.defender);
	configurePlayerResources(state, attacker->getOwner(), config.attacker);
	configurePlayerResources(state, defender->getOwner(), config.defender);
	if((config.siege.fort || config.siege.citadel || config.siege.castle)
		&& town->fortificationsLevel().wallsHealth <= 0)
		throw std::runtime_error("Native FORT building did not give the siege fixture wall health");

	BattleLayout layout = createScenarioBattleLayout(state, config, attackerArmy, town);
	handler.battles->startBattle(attackerArmy, town, town->visitablePos(),
		config.attacker.hero.included ? attacker : nullptr, config.defender.hero.included ? defender : nullptr, layout, town,
		BattleField(config.battlefieldId));
	return {BattleID(state.nextBattleID.getNum() - 1), attacker, defender, town};
}

static void applyInitialObstacleOverrides(CGameState & state, GameLibrary & library, BattleID battleID,
	const std::vector<BattleGymObstacleOverride> & overrides)
{
	auto * battle = state.getBattle(battleID);
	if(!battle)
		throw std::runtime_error("Cannot override obstacles without an active VCMI battle");

	const auto accessibility = battle->getAccessibility();
	BattleHexArray blockedTiles;
	std::vector<std::shared_ptr<CObstacleInstance>> configuredObstacles;
	configuredObstacles.reserve(overrides.size());
	std::vector<std::shared_ptr<CObstacleInstance>> retainedObstacles;
	int32_t nextUniqueID = 0;
	for(const auto & obstacle : battle->obstacles)
	{
		if(obstacle->obstacleType == CObstacleInstance::USUAL
			|| obstacle->obstacleType == CObstacleInstance::ABSOLUTE_OBSTACLE)
			continue;
		retainedObstacles.push_back(obstacle);
		nextUniqueID = std::max(nextUniqueID, obstacle->uniqueID + 1);
	}
	bool hasAbsoluteObstacle = false;
	for(size_t index = 0; index < overrides.size(); ++index)
	{
		const auto & configured = overrides[index];
		if(configured.obstacleId < 0 || configured.obstacleId >= static_cast<int32_t>(library.obstacleHandler->size()))
			throw std::invalid_argument("Battle scenario contains an unknown VCMI obstacle ID");
		const auto * info = library.obstacleHandler->getById(Obstacle(configured.obstacleId));
		if(!info || !info->isAppropriate(battle->battleTerrainType(), battle->battleGetBattlefieldType()))
			throw std::invalid_argument("A configured obstacle is not appropriate for the VCMI battle terrain and battlefield");

		if(info->isAbsoluteObstacle)
		{
			if(hasAbsoluteObstacle || configured.position != BattleHex::INVALID)
				throw std::invalid_argument("An absolute VCMI obstacle is unique and uses position -1");
			hasAbsoluteObstacle = true;
		}
		else if(configured.position < 0 || configured.position >= GameConstants::BFIELD_SIZE)
			throw std::invalid_argument("A configured usual obstacle position must be a VCMI battle hex");
		const BattleHex position(static_cast<si16>(configured.position));
		if(!info->isAbsoluteObstacle && (!position.isAvailable() || info->height >= position.getY()
			|| position.getX() + info->width > GameConstants::BFIELD_WIDTH - 2))
			throw std::invalid_argument("A configured usual obstacle has an invalid VCMI anchor hex");

		const auto affected = info->getBlocked(position);
		for(const BattleHex & hex : affected)
		{
			if(!hex.isValid())
				throw std::invalid_argument("A configured VCMI obstacle extends outside the battlefield");
			if(!info->isAbsoluteObstacle)
			{
				const int x = hex.getX();
				if(accessibility[hex.toInt()] == EAccessibility::UNAVAILABLE || x <= 2
					|| x >= GameConstants::BFIELD_WIDTH - 3)
					throw std::invalid_argument("A configured obstacle blocks a hex VCMI excludes from usual obstacle placement");
			}
			if(blockedTiles.contains(hex))
				throw std::invalid_argument("Configured VCMI obstacles overlap each other");
			blockedTiles.insert(hex);
		}

		auto obstacle = std::make_shared<CObstacleInstance>();
		obstacle->ID = configured.obstacleId;
		obstacle->pos = position;
		obstacle->obstacleType = info->isAbsoluteObstacle
			? CObstacleInstance::ABSOLUTE_OBSTACLE : CObstacleInstance::USUAL;
		obstacle->uniqueID = nextUniqueID++;
		configuredObstacles.push_back(std::move(obstacle));
	}

	// Replace only static obstacles. Siege moats and any native spell-created
	// obstacles belong to the battle rules and must survive scenario setup.
	configuredObstacles.insert(configuredObstacles.end(), retainedObstacles.begin(), retainedObstacles.end());
	battle->obstacles = std::move(configuredObstacles);
}

static void endTacticsPhase(CGameState & state, CGameHandler & handler, BattleID battleID)
{
	auto * battle = state.getBattle(battleID);
	if(!battle)
		throw std::runtime_error("VCMI did not retain the started battle");
	while(battle->battleGetTacticDist() > 0)
	{
		const BattleSide side = battle->battleGetTacticsSide();
		if(!handler.battles->makePlayerBattleAction(battleID, battle->sideToPlayer(side), BattleAction::makeEndOFTacticPhase(side)))
			throw std::runtime_error("VCMI rejected the spike tactics action");
		battle = state.getBattle(battleID);
		if(!battle)
			throw std::runtime_error("VCMI ended battle during the tactics phase");
	}
}

class HeadlessBattleRuntime final : public BattleGymRuntime
{
public:
	HeadlessBattleRuntime(GameLibrary & library, const BattleGymScenarioConfig & config, uint64_t seed,
		bool finishTactics, bool addAdjacentSpellcasterBonus = false, bool addWeightedSpellcasterBonus = false,
	bool addRandomGenieSpellcasterBonus = false, bool addLongWeaponBonus = false,
	bool addFearfulBonus = false, bool recordActionTrace = false,
	SpellID fixtureMasterySpell = SpellID::NONE, int32_t fixtureMasteryLevel = -1)
		: library(library), contentFingerprintValue(hashBattleGymContentCompatibility(library)),
		  mapService(library, config), stateValue(std::make_shared<CGameState>())
	{
		stateValue->preInit(&this->library);
		GameRandomizer setupRandomizer(*stateValue);
		setupRandomizer.setSeed(seed);
		const std::string mapName = config.siege.enabled ? "BattleGymSiegeFixture" : "BattleGymFixture";
		startMap(*stateValue, mapService, setupRandomizer, mapName);

		server = std::make_unique<HeadlessGameServer>(stateValue, recordActionTrace);
		handlerValue = std::make_unique<CGameHandler>(*server, stateValue);
		handlerValue->randomizer->setSeed(seed);
#if SCRIPTING_ENABLED
		handlerValue->initializeServerScriptsForBattleGym();
#endif
		if(config.siege.enabled)
			std::tie(activeBattle, std::ignore, std::ignore, std::ignore) = startSiegeBattle(*stateValue,
				*handlerValue, this->library, config, fixtureMasterySpell, fixtureMasteryLevel);
		else
			std::tie(activeBattle, std::ignore, std::ignore) = startSyntheticBattle(*stateValue, *handlerValue,
				this->library, config, addAdjacentSpellcasterBonus, addWeightedSpellcasterBonus,
				addRandomGenieSpellcasterBonus, addLongWeaponBonus, addFearfulBonus,
				fixtureMasterySpell, fixtureMasteryLevel);
		if(config.obstacleOverrides)
			applyInitialObstacleOverrides(*stateValue, this->library, activeBattle, *config.obstacleOverrides);
		if(finishTactics)
			endTacticsPhase(*stateValue, *handlerValue, activeBattle);
	}

	CGameState & gameState() override { return *stateValue; }
	CGameHandler & gameHandler() override { return *handlerValue; }
	GameRandomizer & randomizer() override { return *handlerValue->randomizer; }
	BattleID battleID() const override { return activeBattle; }
	uint64_t contentCompatibilityFingerprint() const override { return contentFingerprintValue; }
	const std::vector<BattleAction> & actionTrace() const override { return server->actionTrace(); }
	const std::vector<uint32_t> & fearTriggerTrace() const override { return server->fearTriggerTrace(); }
	const std::vector<uint32_t> & moraleTriggerTrace() const override { return server->moraleTriggerTrace(); }
	const std::vector<BattleGymAttackTrace> & attackTrace() const override { return server->attackTrace(); }

private:
	GameLibrary & library;
	uint64_t contentFingerprintValue;
	BattleFixtureMapService mapService;
	std::shared_ptr<CGameState> stateValue;
	std::unique_ptr<HeadlessGameServer> server;
	std::unique_ptr<CGameHandler> handlerValue;
	BattleID activeBattle;
};

static void startMap(CGameState & state, IMapService & mapService, GameRandomizer & randomizer, const std::string & mapName)
{
	StartInfo startInfo;
	startInfo.mapname = mapName;
	startInfo.difficulty = 0;
	startInfo.mode = EStartMode::NEW_GAME;

	auto header = mapService.loadMapHeader(ResourcePath(mapName));
	if (!header)
		throw std::runtime_error("Could not load the headless battle fixture map header");

	int headlessHumanColor = -1;
	for (int i = 0; i < header->players.size(); ++i)
	{
		const auto & playerInfo = header->players[i];
		if (!playerInfo.canHumanPlay && !playerInfo.canComputerPlay)
			continue;

		PlayerSettings & player = startInfo.playerInfos[PlayerColor(i)];
		player.color = PlayerColor(i);
		if(playerInfo.canHumanPlay && (headlessHumanColor < 0 || i == PlayerColor::decode("blue")))
			headlessHumanColor = i;
		player.name = "Gym player";
		player.castle = playerInfo.defaultCastle();
		player.hero = playerInfo.defaultHero();
		if (player.hero != HeroTypeID::RANDOM && playerInfo.hasCustomMainHero())
		{
			player.hero = playerInfo.mainCustomHeroId;
			player.heroNameTextId = playerInfo.mainCustomHeroNameTextId;
			player.heroPortrait = HeroTypeID(playerInfo.mainCustomHeroPortrait);
		}
	}
	if(headlessHumanColor < 0)
		throw std::runtime_error("Generated battle map has no player slot for the headless Gym agent");
	startInfo.playerInfos.at(PlayerColor(headlessHumanColor)).connectedPlayerIDs.insert(
		static_cast<PlayerConnectionID>(headlessHumanColor));

	Load::ProgressAccumulator progress;
	state.init(&mapService, &startInfo, randomizer, progress, false);
}

static void installConfiguredArmy(CArmedInstance & army, const BattleGymSideConfig & side)
{
	if(side.formation < static_cast<int32_t>(EArmyFormation::LOOSE)
		|| side.formation > static_cast<int32_t>(EArmyFormation::TIGHT))
		throw std::invalid_argument("Battle scenario army formation must be VCMI LOOSE (0) or TIGHT (1)");
	if(side.army.empty() || side.army.size() > GameConstants::ARMY_SIZE)
		throw std::invalid_argument("A battle side must contain between one and seven army stacks");
	for(size_t slot = 0; slot < GameConstants::ARMY_SIZE; ++slot)
		army.eraseStack(SlotID(static_cast<int32_t>(slot)));
	std::set<int32_t> configuredSlots;
	for(size_t index = 0; index < side.army.size(); ++index)
	{
		const auto & stack = side.army[index];
		const int32_t slot = stack.slot == -1 ? static_cast<int32_t>(index) : stack.slot;
		if(slot < 0 || slot >= GameConstants::ARMY_SIZE || !configuredSlots.insert(slot).second)
			throw std::invalid_argument("Battle scenario army slots must be unique VCMI slots between 0 and 6");
		if(stack.creatureId < 0 || stack.creatureId >= static_cast<int32_t>(LIBRARY->creh->objects.size())
			|| !LIBRARY->creh->objects[stack.creatureId])
			throw std::invalid_argument("Battle scenario contains an unknown VCMI creature ID");
		if(stack.count <= 0)
			throw std::invalid_argument("Battle scenario creature counts must be positive");
		if(!army.setCreature(SlotID(slot), CreatureID(stack.creatureId), stack.count))
			throw std::runtime_error("VCMI refused a configured creature stack");
	}
	army.setFormation(static_cast<EArmyFormation>(side.formation));
}

static void configureHero(GameLibrary & library, CGameHandler & handler, CGHeroInstance & hero,
	const BattleGymHeroConfig & config)
{
	if(config.tacticsSkill < 0 || config.tacticsSkill > 3)
		throw std::invalid_argument("Hero tactics skill must be between 0 and 3");
	if(config.mana < -1 || (config.fullMana && config.mana >= 0))
		throw std::invalid_argument("Hero mana must be unset, explicit, or full, with one mode selected");
	hero.setSecSkillLevel(SecondarySkill(SecondarySkill::TACTICS), config.tacticsSkill, ChangeValueMode::ABSOLUTE);
	for(size_t index = 0; index < config.primarySkills.size(); ++index)
	{
		if(config.primarySkills[index] < -1)
			throw std::invalid_argument("Hero primary skills must be -1 (native default) or a nonnegative value");
		if(config.primarySkills[index] >= 0)
			hero.setPrimarySkill(PrimarySkill(static_cast<int32_t>(index)), config.primarySkills[index], ChangeValueMode::ABSOLUTE);
	}
	std::set<int32_t> configuredSkills;
	for(const auto & [skillID, level] : config.secondarySkills)
	{
		if(skillID < 0 || skillID >= static_cast<int32_t>(library.skillh->objects.size()) || level < 0 || level > 3
			|| skillID == static_cast<int32_t>(SecondarySkill::TACTICS) || !configuredSkills.insert(skillID).second)
			throw std::invalid_argument("Hero secondary skill configuration is invalid");
		hero.setSecSkillLevel(SecondarySkill(skillID), level, ChangeValueMode::ABSOLUTE);
	}
	if(config.clearStartingArtifacts)
	{
		for(ArtifactPosition position(0); position < ArtifactPosition::BACKPACK_START; ++position)
			if(hero.getArt(position))
				hero.cb->gameState().getMap().removeArtifactInstance(hero, position);
		while(!hero.artifactsInBackpack.empty())
		{
			bool removedArtifact = false;
			for(size_t index = 0; index < hero.artifactsInBackpack.size(); ++index)
			{
				const ArtifactPosition position(ArtifactPosition::BACKPACK_START + static_cast<int32_t>(index));
				if(!hero.getArt(position))
					continue;
				hero.cb->gameState().getMap().removeArtifactInstance(hero, position);
				removedArtifact = true;
				break;
			}
			if(!removedArtifact)
				throw std::runtime_error("VCMI could not clear the generated hero's locked artifact loadout");
		}
	}
	if(config.spellbook && !hero.hasSpellbook()
		&& !handler.giveHeroNewArtifact(&hero, ArtifactID::SPELLBOOK, ArtifactPosition::SPELLBOOK))
		throw std::runtime_error("VCMI could not equip the configured spellbook");
	if(!config.spellbook && hero.hasSpellbook())
		hero.removeSpellbook();
	hero.removeAllSpells();
	if(!config.spells.empty() && !config.spellbook)
		throw std::invalid_argument("Configured hero spells require a spellbook");
	for(const int32_t spellID : config.spells)
	{
		if(spellID < 0 || spellID >= static_cast<int32_t>(library.spellh->objects.size()) || !library.spellh->objects[spellID])
			throw std::invalid_argument("Battle scenario contains an unknown VCMI spell ID");
		hero.addSpellToSpellbook(SpellID(spellID));
	}
	for(const int32_t artifactID : config.artifacts)
	{
		if(artifactID < 0 || artifactID >= static_cast<int32_t>(library.arth->objects.size())
			|| !library.arth->objects[artifactID])
			throw std::invalid_argument("Battle scenario contains an unknown VCMI artifact ID");
		if(!handler.giveHeroNewArtifact(&hero, ArtifactID(artifactID), ArtifactPosition::FIRST_AVAILABLE))
			throw std::runtime_error("VCMI could not equip a configured hero artifact");
	}
	for(const auto & artifactConfig : config.artifactLoadout)
	{
		if(artifactConfig.artifactId < 0
			|| artifactConfig.artifactId >= static_cast<int32_t>(library.arth->objects.size())
			|| !library.arth->objects[artifactConfig.artifactId])
			throw std::invalid_argument("Battle scenario contains an unknown VCMI artifact ID");
		if(artifactConfig.charges < -1 || artifactConfig.charges > std::numeric_limits<uint16_t>::max())
			throw std::invalid_argument("Configured artifact charges must be unset or fit the VCMI charge range");
		const auto * artifactType = library.arth->objects[artifactConfig.artifactId].get();
		if(artifactConfig.charges >= 0 && !artifactType->isCharged())
			throw std::invalid_argument("Starting charges can only be set on a VCMI charged artifact");

		const ArtifactPosition position(artifactConfig.position);
		const bool firstAvailable = position == ArtifactPosition::FIRST_AVAILABLE;
		const bool equipmentSlot = position >= ArtifactPosition(0) && position < ArtifactPosition::BACKPACK_START;
		const bool backpackSlot = position >= ArtifactPosition::BACKPACK_START
			&& static_cast<size_t>(position - ArtifactPosition::BACKPACK_START) <= hero.artifactsInBackpack.size();
		if(!firstAvailable && !equipmentSlot && !backpackSlot)
			throw std::invalid_argument("Configured artifact position must be FIRST_AVAILABLE, a hero equipment slot, or a valid backpack insertion index");

		const ArtifactPosition resolvedPosition = firstAvailable
			? ArtifactUtils::getArtAnyPosition(&hero, ArtifactID(artifactConfig.artifactId))
			: position;
		if(!handler.giveHeroNewArtifact(&hero, ArtifactID(artifactConfig.artifactId), position))
			throw std::runtime_error("VCMI could not equip a configured hero artifact at its requested position");
		if(artifactConfig.charges >= 0)
		{
			auto * instance = const_cast<CArtifactInstance *>(hero.getArt(resolvedPosition, false));
			if(!instance || instance->getTypeId().getNum() != artifactConfig.artifactId)
				throw std::runtime_error("VCMI did not place the configured charged artifact at its resolved position");
			const auto targetCharges = static_cast<uint16_t>(artifactConfig.charges);
			const uint16_t currentCharges = instance->getCharges();
			if(currentCharges > targetCharges)
				instance->discharge(currentCharges - targetCharges);
			else if(currentCharges < targetCharges)
				instance->addCharges(targetCharges - currentCharges);
		}
	}
	if(config.fullMana)
		hero.mana = hero.manaLimit();
	else if(config.mana >= 0)
	{
		if(config.mana > hero.manaLimit())
			throw std::invalid_argument("Configured hero mana exceeds the VCMI mana limit");
		hero.mana = config.mana;
	}
	for(const int32_t creatureID : config.manuallyControlledCreatures)
	{
		if(creatureID < 0 || creatureID >= static_cast<int32_t>(library.creh->objects.size()) || !library.creh->objects[creatureID])
			throw std::invalid_argument("Hero manual-control configuration contains an unknown creature ID");
		hero.addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::MANUAL_CONTROL,
			BonusSource::OTHER, 100, BonusSourceID(), BonusSubtypeID(CreatureID(creatureID))));
	}
}

static void configurePlayerResources(CGameState & state, PlayerColor player, const BattleGymSideConfig & side)
{
	auto * playerState = state.getPlayerState(player);
	if(!playerState)
		throw std::runtime_error("Battle scenario side has no VCMI player state");
	for(size_t resource = 0; resource < side.resources.size(); ++resource)
	{
		const int32_t amount = side.resources[resource];
		if(amount < -1 || amount > GameConstants::PLAYER_RESOURCES_CAP)
			throw std::invalid_argument("Battle scenario resource amounts must be -1 (map default) or within VCMI's resource cap");
		if(amount >= 0)
			playerState->resources[resource] = amount;
	}
}

static void installAdjacentSpellcasterBonus(CArmedInstance & army)
{
	auto * harpy = army.getStackPtr(SlotID(1));
	if(!harpy || harpy->getCreatureID() != CreatureID(72))
		throw std::invalid_argument("The WALK_AND_CAST fixture requires a Harpy in army slot 2");
	harpy->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::CASTS,
		BonusSource::OTHER, 5, BonusSourceID()));
	harpy->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::ADJACENT_SPELLCASTER,
		BonusSource::OTHER, 1, BonusSourceID(), BonusSubtypeID(SpellID(SpellID::MAGIC_ARROW))));
}

static void installWeightedSpellcasterBonuses(CArmedInstance & army)
{
	auto * caster = army.getStackPtr(SlotID(0));
	if(!caster)
		throw std::invalid_argument("The weighted spell fixture requires a stack in army slot 1");
	caster->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::CASTS,
		BonusSource::OTHER, 1, BonusSourceID()));
	for(const auto & [spell, weight] : std::array<std::pair<SpellID, int32_t>, 2>{{
		{SpellID::MAGIC_ARROW, 1}, {SpellID::HASTE, 1}}})
	{
		auto bonus = std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::SPELLCASTER,
			BonusSource::OTHER, 0, BonusSourceID(), BonusSubtypeID(spell));
		bonus->parameters = std::make_shared<BonusParameters>(weight);
		caster->addNewBonus(std::move(bonus));
	}
}

static void installRandomGenieSpellcasterBonus(CArmedInstance & army)
{
	auto * caster = army.getStackPtr(SlotID(0));
	if(!caster)
		throw std::invalid_argument("The random genie fixture requires a stack in army slot 1");
	caster->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::CASTS,
		BonusSource::OTHER, 1, BonusSourceID()));
	caster->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::RANDOM_SPELLCASTER,
		BonusSource::OTHER, 0, BonusSourceID()));
}

static void installLongWeaponBonus(CArmedInstance & army)
{
	auto * stack = army.getStackPtr(SlotID(0));
	if(!stack)
		throw std::invalid_argument("The long-weapon fixture requires a stack in army slot 1");
	stack->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::LONG_WEAPON,
		BonusSource::OTHER, 1, BonusSourceID()));
}

static void installFearfulBonus(CArmedInstance & army)
{
	auto * stack = army.getStackPtr(SlotID(0));
	if(!stack)
		throw std::invalid_argument("The Fear fixture requires a stack in army slot 1");
	stack->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::FEARFUL,
		BonusSource::OTHER, 10, BonusSourceID()));
}

static void installSpellMasteryBonusForFixture(CGHeroInstance & hero, SpellID spellID, int32_t mastery)
{
	if(spellID == SpellID::NONE || !spellID.toSpell() || mastery < 0 || mastery > 3)
		throw std::invalid_argument("Spell mastery fixture requires a valid spell and mastery between 0 and 3");
	hero.addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::SPELL,
		BonusSource::OTHER, mastery, BonusSourceID(), BonusSubtypeID(spellID)));
}

std::unique_ptr<BattleGymRuntime> createBattleGymRuntime(GameLibrary & library,
	const BattleGymScenarioConfig & config, uint64_t seed, BattleGymRuntimeOptions options)
{
	if(!config.siege.enabled && (config.siege.fort || config.siege.citadel || config.siege.castle))
		throw std::invalid_argument("Siege fortification levels require an enabled siege scenario");
	if(!config.siege.enabled && config.siege.townFactionId != -1)
		throw std::invalid_argument("A VCMI town faction can only be configured for a siege scenario");
	if(!config.siege.enabled && !config.siege.buildingIds.empty())
		throw std::invalid_argument("Native town buildings require an enabled siege scenario");
	if(config.battlefieldId < -1)
		throw std::invalid_argument("Battlefield ID must be -1 (VCMI selection) or a VCMI battlefield entity ID");
	if(config.battlefieldId >= 0 && !library.battlefields()->getById(BattleField(config.battlefieldId)))
		throw std::invalid_argument("Battle scenario contains an unknown VCMI battlefield ID");
	const bool masteryFixtureDisabled = options.spellMasterySpellIdForFixture == -1
		&& options.spellMasteryLevelForFixture == -1;
	const int32_t masterySpellId = options.spellMasterySpellIdForFixture;
	const bool masteryFixtureValid = masterySpellId >= 0
		&& static_cast<size_t>(masterySpellId) < library.spellh->objects.size()
		&& library.spellh->objects[masterySpellId]
		&& options.spellMasteryLevelForFixture >= 0 && options.spellMasteryLevelForFixture <= 3;
	if(!masteryFixtureDisabled && !masteryFixtureValid)
		throw std::invalid_argument("Spell mastery fixture must provide a valid spell ID and mastery 0..3 together");
	return std::make_unique<HeadlessBattleRuntime>(library, config, seed, options.finishTacticsPhase,
		options.addAdjacentSpellcasterBonusForFixture, options.addWeightedSpellcasterBonusForFixture,
		options.addRandomGenieSpellcasterBonusForFixture, options.addLongWeaponBonusForFixture,
		options.addFearfulBonusForFixture,
		options.recordActionTrace,
		options.spellMasterySpellIdForFixture >= 0 ? SpellID(options.spellMasterySpellIdForFixture) : SpellID::NONE,
		options.spellMasteryLevelForFixture);
}

GameLibrary & initializeBattleGymContent()
{
	static GameLibrary library;
	static std::once_flag initialized;
	std::call_once(initialized, []
	{
		CLogger::getGlobalLogger()->setLevel(ELogLevel::INFO);
		LIBRARY = &library;
		library.initializeFilesystem(false);
		library.initializeLibrary();
	});
	return library;
}
