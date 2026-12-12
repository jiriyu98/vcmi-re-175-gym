#include "StdInc.h"

#include "BattleGymRuntime.h"
#include "BattleGymVectorEnvironment.h"

#include "lib/battle/BattleAction.h"
#include "lib/battle/BattleInfo.h"
#include "lib/battle/BattleSide.h"
#include "lib/CStack.h"
#include "lib/events/ApplyDamage.h"
#include "lib/networkPacks/PacksForClientBattle.h"
#include <vcmi/events/EventBus.h>
#if SCRIPTING_ENABLED
#include "lib/ScriptHandler.h"
#endif

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <algorithm>
#include <exception>
#include <future>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace
{
size_t workerCount = 4;
int decisionsPerWorker = 1000;
int mixedDecisionsPerWorker = 1000;
bool scriptAuditEnabled = true;
constexpr int SNAPSHOT_REPLAY_DECISIONS_PER_LANE = 200;

struct WorkerResult
{
	uint64_t initialHash = 0;
	uint64_t finalHash = 0;
};

struct MixedWorkerResult
{
	uint64_t initialHash = 0;
	uint64_t finalHash = 0;
	uint32_t actionTypeMask = 0;
	uint32_t episodeResets = 0;
};

struct SnapshotReplayResult
{
	uint32_t decisions = 0;
	uint32_t episodeResets = 0;
	uint32_t actionTypeMask = 0;
};

struct SnapshotCaptureProfile
{
	double fullSnapshotMedianUs = 0;
	double scriptStateMedianUs = 0;
	double dirtyLuaStateMedianUs = 0;
	size_t scriptStateEntries = 0;
	size_t scriptStatePayloadBytes = 0;
};

static double median(std::vector<double> values)
{
	std::sort(values.begin(), values.end());
	return values.at(values.size() / 2);
}

static SnapshotCaptureProfile profileSnapshotCapture(BattleGymEnvironment & environment, CGameHandler & handler,
	scripting::Context * dirtyProbeContext = nullptr)
{
	constexpr int SAMPLE_COUNT = 5;
	constexpr int FULL_CAPTURE_ITERATIONS = 250;
	constexpr int SCRIPT_CAPTURE_ITERATIONS = 1000;
	SnapshotCaptureProfile result;
	std::vector<double> fullCaptureSamples;
	std::vector<double> scriptCaptureSamples;
	std::vector<double> dirtyLuaStateSamples;
	uint64_t checksum = 0;

	for(int i = 0; i < 16; ++i)
		checksum += handler.saveServerScriptStateForBattleSnapshot().Struct().size();
	for(int i = 0; i < 4; ++i)
		checksum += environment.snapshot().battleData.size();
	if(checksum == 0)
		throw std::runtime_error("Snapshot profile failed to capture battle state");
	auto initialScriptState = handler.saveServerScriptStateForBattleSnapshot();
	result.scriptStateEntries = initialScriptState.Struct().size();
	result.scriptStatePayloadBytes = initialScriptState.toCompactString().size();

	for(int sample = 0; sample < SAMPLE_COUNT; ++sample)
	{
		auto start = std::chrono::steady_clock::now();
		for(int i = 0; i < FULL_CAPTURE_ITERATIONS; ++i)
		{
			auto snapshot = environment.snapshot();
			checksum += snapshot.battleData.size();
		}
		const auto fullElapsed = std::chrono::steady_clock::now() - start;
		fullCaptureSamples.push_back(std::chrono::duration<double, std::micro>(fullElapsed).count() / FULL_CAPTURE_ITERATIONS);

		start = std::chrono::steady_clock::now();
		for(int i = 0; i < SCRIPT_CAPTURE_ITERATIONS; ++i)
		{
			auto state = handler.saveServerScriptStateForBattleSnapshot();
			checksum += state.Struct().size();
		}
		const auto scriptElapsed = std::chrono::steady_clock::now() - start;
		scriptCaptureSamples.push_back(std::chrono::duration<double, std::micro>(scriptElapsed).count() / SCRIPT_CAPTURE_ITERATIONS);

		if(dirtyProbeContext)
		{
			start = std::chrono::steady_clock::now();
			for(int i = 0; i < SCRIPT_CAPTURE_ITERATIONS; ++i)
			{
				dirtyProbeContext->callGlobal("snapshotCacheMutationProbe", JsonNode());
				auto state = dirtyProbeContext->saveSnapshotState();
				checksum += state.Struct().size();
			}
			const auto dirtyLuaStateElapsed = std::chrono::steady_clock::now() - start;
			dirtyLuaStateSamples.push_back(std::chrono::duration<double, std::micro>(dirtyLuaStateElapsed).count()
				/ SCRIPT_CAPTURE_ITERATIONS);
		}
	}

	result.fullSnapshotMedianUs = median(std::move(fullCaptureSamples));
	result.scriptStateMedianUs = median(std::move(scriptCaptureSamples));
	if(!dirtyLuaStateSamples.empty())
		result.dirtyLuaStateMedianUs = median(std::move(dirtyLuaStateSamples));
	return result;
}

static double profileRestoreAndRebuild(BattleGymEnvironment & environment, CGameHandler & handler,
	const BattleSnapshot & snapshot)
{
	constexpr int SAMPLE_COUNT = 5;
	constexpr int RESTORE_ITERATIONS = 10;
	std::vector<double> samples;
	for(int sample = 0; sample < SAMPLE_COUNT; ++sample)
	{
		const auto start = std::chrono::steady_clock::now();
		for(int i = 0; i < RESTORE_ITERATIONS; ++i)
		{
			environment.restore(snapshot);
			handler.initializeServerScriptsForBattleGym();
		}
		const auto elapsed = std::chrono::steady_clock::now() - start;
		samples.push_back(std::chrono::duration<double, std::micro>(elapsed).count() / RESTORE_ITERATIONS);
	}
	return median(std::move(samples));
}

static bool sameAction(const BattleAction & left, const BattleAction & right)
{
	if(left.side != right.side || left.stackNumber != right.stackNumber || left.actionType != right.actionType
		|| left.spell != right.spell || left.target.size() != right.target.size())
		return false;
	for(size_t index = 0; index < left.target.size(); ++index)
		if(left.target[index].unitValue != right.target[index].unitValue
			|| left.target[index].hexValue != right.target[index].hexValue)
			return false;
	return true;
}

static bool sameActions(const std::vector<BattleAction> & left, const std::vector<BattleAction> & right)
{
	if(left.size() != right.size())
		return false;
	for(size_t index = 0; index < left.size(); ++index)
		if(!sameAction(left[index], right[index]))
			return false;
	return true;
}

static bool sameTransition(const BattleGymStepResult & left, const BattleGymStepResult & right)
{
	return left.accepted == right.accepted && left.terminated == right.terminated
		&& left.truncated == right.truncated && left.reward == right.reward
		&& left.winner == right.winner && left.currentPlayer == right.currentPlayer;
}

static WorkerResult runWorker(GameLibrary & library, const BattleGymScenarioConfig & config, uint64_t seed)
{
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t workerSeed)
	{
		return createBattleGymRuntime(library, scenario, workerSeed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, seed);
	WorkerResult result;
	result.initialHash = environment.stateHash();
	for(int index = 0; index < decisionsPerWorker; ++index)
	{
		auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * active = battle ? battle->battleActiveUnit() : nullptr;
		const auto * stack = battle && active ? battle->battleGetStackByID(active->unitId()) : nullptr;
		if(!stack)
			throw std::runtime_error("Concurrent worker lost its active VCMI stack");
		if(!environment.step(BattleAction::makeDefend(stack)).accepted)
			throw std::runtime_error("Concurrent worker's VCMI DEFEND action was rejected");
	}
	result.finalHash = environment.stateHash();
	return result;
}

static std::vector<WorkerResult> runBatch(GameLibrary & library, bool parallel)
{
	auto config = BattleGymScenarioConfig::defaultFixture();
	config.attacker.hero.tacticsSkill = 0;
	std::vector<WorkerResult> results(workerCount);
	if(!parallel)
	{
		for(size_t index = 0; index < workerCount; ++index)
		{
			results[index] = runWorker(library, config, 0x175);
		}
		return results;
	}

	std::atomic<size_t> ready{0};
	std::atomic<bool> start{false};
	std::vector<std::exception_ptr> errors(workerCount);
	std::vector<std::thread> workers;
	workers.reserve(workerCount);
	for(size_t index = 0; index < workerCount; ++index)
		workers.emplace_back([&, index]
		{
			ready.fetch_add(1, std::memory_order_release);
			while(!start.load(std::memory_order_acquire))
				std::this_thread::yield();
			try
			{
				results[index] = runWorker(library, config, 0x175);
			}
			catch(...)
			{
				errors[index] = std::current_exception();
			}
		});
	while(ready.load(std::memory_order_acquire) != workerCount)
		std::this_thread::yield();
	start.store(true, std::memory_order_release);
	for(auto & worker : workers)
		worker.join();
	for(const auto & error : errors)
		if(error)
			std::rethrow_exception(error);
	return results;
}

static std::vector<WorkerResult> runVectorBatch(GameLibrary & library, bool parallel)
{
	auto config = BattleGymScenarioConfig::defaultFixture();
	config.attacker.hero.tacticsSkill = 0;
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	std::vector<uint64_t> seeds(workerCount, 0x175);
	BattleGymVectorEnvironment environments(factory, config, seeds);
	std::vector<WorkerResult> results(workerCount);
	for(size_t lane = 0; lane < workerCount; ++lane)
		results[lane].initialHash = environments.stateHash(lane);

	for(int decision = 0; decision < decisionsPerWorker; ++decision)
	{
		std::vector<std::optional<BattleAction>> actions(workerCount);
		for(size_t lane = 0; lane < workerCount; ++lane)
		{
			auto & environment = environments.environment(lane);
			auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			const auto * active = battle ? battle->battleActiveUnit() : nullptr;
			const auto * stack = battle && active ? battle->battleGetStackByID(active->unitId()) : nullptr;
			if(!stack)
				throw std::runtime_error("Vector lane lost its active VCMI stack");
			actions[lane] = BattleAction::makeDefend(stack);
		}
		const auto result = parallel ? environments.stepActionsParallel(actions, workerCount)
			: environments.stepActions(actions);
		for(const auto & transition : result.transitions)
			if(!transition.accepted)
				throw std::runtime_error("Vector DEFEND action was rejected by VCMI");
		if(decision + 1 == decisionsPerWorker)
			for(size_t lane = 0; lane < workerCount; ++lane)
			{
				const auto & environment = environments.environment(lane);
				if(!sameActions(result.legalActions[lane], environment.legalActions())
					|| result.stateHashes[lane] != environment.stateHash())
					throw std::runtime_error("Batched vector step result disagrees with native lane inspection");
			}
	}
	for(size_t lane = 0; lane < workerCount; ++lane)
		results[lane].finalHash = environments.stateHash(lane);
	return results;
}

static BattleGymScenarioConfig mixedScenario(size_t lane)
{
	auto config = BattleGymScenarioConfig::defaultFixture();
	config.attacker.hero.tacticsSkill = 0;
	config.terrainId = static_cast<int32_t>(lane % 2); // grass and sand from the pinned VCMI entity table
	if(lane == 2)
	{
		config.attacker.hero.included = false;
		config.defender.hero.included = false;
	}
	else
	{
		for(auto * hero : {&config.attacker.hero, &config.defender.hero})
		{
			hero->spellbook = true;
			hero->spells = {static_cast<int32_t>(SpellID::MAGIC_ARROW)};
			hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			hero->primarySkills[2] = 10;
			hero->primarySkills[3] = 100;
			hero->fullMana = true;
		}
	}
	if(lane == 3)
	{
		config.attacker.army.resize(3);
		config.attacker.army[0].slot = 0;
		config.attacker.army[1].slot = 3;
		config.attacker.army[2].slot = 6;
		config.defender.army.resize(3);
		config.defender.army[0].slot = 1;
		config.defender.army[1].slot = 4;
		config.defender.army[2].slot = 6;
	}
	return config;
}

static MixedWorkerResult runMixedWorker(GameLibrary & library, size_t lane, uint64_t seed)
{
	const auto config = mixedScenario(lane);
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t workerSeed)
	{
		return createBattleGymRuntime(library, scenario, workerSeed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, seed);
	std::mt19937_64 policyRandom(seed ^ 0x9e3779b97f4a7c15ull);
	MixedWorkerResult result;
	result.initialHash = environment.stateHash();
	uint64_t episode = 0;
	for(int decision = 0; decision < mixedDecisionsPerWorker; ++decision)
	{
		auto actions = environment.legalActions();
		if(actions.empty())
		{
			const uint64_t nextSeed = seed + (++episode * 0x100000001b3ull);
			environment.reset(nextSeed);
			++result.episodeResets;
			actions = environment.legalActions();
		}
		if(actions.empty())
			throw std::runtime_error("Mixed-action worker reset to a battle with no legal decision");
		std::uniform_int_distribution<size_t> choose(0, actions.size() - 1);
		const auto & action = actions[choose(policyRandom)];
		result.actionTypeMask |= uint32_t{1} << static_cast<uint8_t>(action.actionType);
		const auto transition = environment.step(action);
		if(!transition.accepted)
			throw std::runtime_error("A sampled legal action was rejected during the mixed-action thread audit");
		if(transition.terminated)
		{
			const uint64_t nextSeed = seed + (++episode * 0x100000001b3ull);
			environment.reset(nextSeed);
			++result.episodeResets;
		}
	}
	result.finalHash = environment.stateHash();
	return result;
}

static std::vector<MixedWorkerResult> runMixedBatch(GameLibrary & library, bool parallel)
{
	std::vector<MixedWorkerResult> results(workerCount);
	std::vector<uint64_t> seeds(workerCount);
	for(size_t lane = 0; lane < workerCount; ++lane)
		seeds[lane] = 0x175 + lane * 0x10001;
	if(!parallel)
	{
		for(size_t lane = 0; lane < workerCount; ++lane)
			results[lane] = runMixedWorker(library, lane, seeds[lane]);
		return results;
	}
	std::vector<std::future<MixedWorkerResult>> workers(workerCount);
	for(size_t lane = 0; lane < workerCount; ++lane)
		workers[lane] = std::async(std::launch::async, [&library, lane, seed = seeds[lane]]
		{
			return runMixedWorker(library, lane, seed);
		});
	for(size_t lane = 0; lane < workerCount; ++lane)
		results[lane] = workers[lane].get();
	return results;
}

static SnapshotReplayResult runSnapshotReplayLane(GameLibrary & library, size_t lane)
{
	SnapshotReplayResult result;
	const auto config = mixedScenario(lane);
	const uint64_t seed = 0x175 + lane * 0x10001;
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t workerSeed)
	{
		return createBattleGymRuntime(library, scenario, workerSeed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, seed);
	std::mt19937_64 policyRandom(seed ^ 0x9e3779b97f4a7c15ull);
	uint64_t episode = 0;
	for(int decision = 0; decision < SNAPSHOT_REPLAY_DECISIONS_PER_LANE; ++decision)
	{
		auto actions = environment.legalActions();
		if(actions.empty())
		{
			const uint64_t nextSeed = seed + (++episode * 0x100000001b3ull);
			environment.reset(nextSeed);
			++result.episodeResets;
			actions = environment.legalActions();
		}
		if(actions.empty())
			throw std::runtime_error("Snapshot replay audit reset to a battle with no legal decision");

		std::uniform_int_distribution<size_t> choose(0, actions.size() - 1);
		const BattleAction action = actions[choose(policyRandom)];
		result.actionTypeMask |= uint32_t{1} << static_cast<uint8_t>(action.actionType);
		const auto parent = environment.snapshot();
		const auto parentHash = environment.stateHash();
		const auto firstTransition = environment.step(action);
		if(!firstTransition.accepted)
			throw std::runtime_error("Snapshot replay audit selected a rejected legal action");
		const auto childHash = environment.stateHash();
		const auto childActions = environment.legalActions();

		environment.restore(parent);
		if(environment.stateHash() != parentHash || !sameActions(environment.legalActions(), actions))
			throw std::runtime_error("Restoring a sampled-action parent changed its state or legal actions");
		const auto replayTransition = environment.step(action);
		if(!sameTransition(firstTransition, replayTransition) || environment.stateHash() != childHash
			|| !sameActions(environment.legalActions(), childActions))
			throw std::runtime_error("Restoring and replaying a sampled legal action changed its child");
		++result.decisions;

		if(replayTransition.terminated)
		{
			const uint64_t nextSeed = seed + (++episode * 0x100000001b3ull);
			environment.reset(nextSeed);
			++result.episodeResets;
		}
	}
	return result;
}

static SnapshotReplayResult runSnapshotReplayAudit(GameLibrary & library)
{
	// Exercise capture/restore concurrently with independent handlers and game
	// states sharing the initialized VCMI content library for read-only lookups.
	std::vector<std::future<SnapshotReplayResult>> workers(workerCount);
	for(size_t lane = 0; lane < workerCount; ++lane)
		workers[lane] = std::async(std::launch::async, [&library, lane]
		{
			return runSnapshotReplayLane(library, lane);
		});

	SnapshotReplayResult result;
	for(auto & worker : workers)
	{
		const auto laneResult = worker.get();
		result.decisions += laneResult.decisions;
		result.episodeResets += laneResult.episodeResets;
		result.actionTypeMask |= laneResult.actionTypeMask;
	}
	return result;
}

#if SCRIPTING_ENABLED
static JsonNode luaSnapshotGraphLookup(const JsonNode & scriptSnapshot, const std::string & globalName,
	const std::vector<JsonNode> & keys)
{
	static const std::string referenceKey = "__VCMI_GYM_TABLE_REF";
	JsonNode value = scriptSnapshot["globals"][globalName];
	for(const auto & key : keys)
	{
		if(!value.isStruct() || !value[referenceKey].isNumber())
			throw std::runtime_error("Lua graph audit expected a table reference");
		const si64 tableID = value[referenceKey].Integer();
		const auto & tables = scriptSnapshot["tableGraph"]["tables"].Vector();
		if(tableID <= 0 || static_cast<size_t>(tableID) > tables.size())
			throw std::runtime_error("Lua graph audit found an out-of-range table reference");
		bool found = false;
		for(const auto & entry : tables[static_cast<size_t>(tableID - 1)]["entries"].Vector())
			if(entry[0] == key)
			{
				value = entry[1];
				found = true;
				break;
			}
		if(!found)
			throw std::runtime_error("Lua graph audit could not find a requested table key");
	}
	return value;
}

static JsonNode & luaSnapshotGraphPath(JsonNode & scriptSnapshot, const std::string & globalName,
	const std::vector<JsonNode> & keys)
{
	static const std::string referenceKey = "__VCMI_GYM_TABLE_REF";
	JsonNode * value = &scriptSnapshot["globals"][globalName];
	for(const auto & key : keys)
	{
		if(!value->isStruct() || !(*value)[referenceKey].isNumber())
			throw std::runtime_error("Lua graph mutation expected a table reference");
		const si64 tableID = (*value)[referenceKey].Integer();
		auto & tables = scriptSnapshot["tableGraph"]["tables"].Vector();
		if(tableID <= 0 || static_cast<size_t>(tableID) > tables.size())
			throw std::runtime_error("Lua graph mutation found an out-of-range table reference");
		bool found = false;
		for(auto & entry : tables[static_cast<size_t>(tableID - 1)]["entries"].Vector())
			if(entry[0] == key)
			{
				value = &entry[1];
				found = true;
				break;
			}
		if(!found)
			throw std::runtime_error("Lua graph mutation could not find a requested table key");
	}
	return *value;
}

static void runScriptStateSnapshotAudit(GameLibrary & library)
{
	if(!library.scriptHandler || !library.scriptHandler->lua)
		throw std::runtime_error("Lua scripting is enabled but VCMI did not load its Lua scripting module");
	const bool ermModuleLoaded = static_cast<bool>(library.scriptHandler->erm);
	if(ermModuleLoaded)
	{
		auto ermProbe = std::make_shared<scripting::ScriptImpl>(library.scriptHandler.get());
		ermProbe->identifier = "BattleGymErmCompileAudit";
		ermProbe->sourcePath = "BattleGymErmCompileAudit.erm";
		ermProbe->sourceText = "ZVSE\n";
		ermProbe->host = library.scriptHandler->erm;
		ermProbe->compile(logGlobal);
		if(ermProbe->host != library.scriptHandler->lua || ermProbe->sourceText.empty())
			throw std::runtime_error("VCMI failed to translate the ERM snapshot audit fixture into Lua");
	}
	auto config = BattleGymScenarioConfig::defaultFixture();
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	SnapshotCaptureProfile withoutAuditScript;
	{
		BattleGymEnvironment baseline(factory, config, 0x175);
		withoutAuditScript = profileSnapshotCapture(baseline, baseline.runtime().gameHandler());
	}

	const std::string scriptName = "BattleGymSnapshotStateAudit";
	auto script = std::make_shared<scripting::ScriptImpl>(library.scriptHandler.get());
	script->identifier = scriptName;
	script->host = library.scriptHandler->lua;
	script->sourceText = R"lua(
DATA = DATA or {}
DATA.probe = DATA.probe or 17
snapshotCounter = snapshotCounter or 17
function snapshotCacheMutationProbe()
	snapshotCounter = snapshotCounter + 1
	return snapshotCounter
end
function snapshotHasDamageSubscription()
	return snapshotDamageSubscription ~= nil
end
function snapshotDamageSubscriptionType()
	return type(snapshotDamageSubscription)
end
snapshotTable = snapshotTable or { counter = 17, nested = { value = "before", visits = 0 }, sequence = { 3, 5, 8 }, empty = {} }
snapshotAliasSource = snapshotAliasSource or { value = 1 }
snapshotAliasCopy = snapshotAliasSource
snapshotCycle = snapshotCycle or { value = 9 }
snapshotCycle.self = snapshotCycle
snapshotMetatable = snapshotMetatable or setmetatable({ value = 5 }, { __index = { fallback = 23 } })
snapshotTableKeyLeft = snapshotTableKeyLeft or { name = "left" }
snapshotTableKeyRight = snapshotTableKeyRight or { name = "right" }
snapshotTableKeyMap = snapshotTableKeyMap or {
	[snapshotTableKeyLeft] = { count = 3, key = snapshotTableKeyLeft, peer = snapshotTableKeyRight },
	[snapshotTableKeyRight] = { count = 4, key = snapshotTableKeyRight, peer = snapshotTableKeyLeft },
	label = "identity keys"
}
snapshotTableKeyMap[snapshotTableKeyLeft].root = snapshotTableKeyMap
snapshotTableKeyMap[snapshotTableKeyRight].root = snapshotTableKeyMap
snapshotTableKeyMap[snapshotTableKeyMap] = "self key"
function snapshotReadTableKeyGraph()
	local left = snapshotTableKeyMap[snapshotTableKeyLeft]
	local right = snapshotTableKeyMap[snapshotTableKeyRight]
	local valid = snapshotTableKeyMap.label == "identity keys"
		and left.key == snapshotTableKeyLeft and right.key == snapshotTableKeyRight
		and left.peer == snapshotTableKeyRight and right.peer == snapshotTableKeyLeft
		and left.root == snapshotTableKeyMap and right.root == snapshotTableKeyMap
		and snapshotTableKeyMap[snapshotTableKeyMap] == "self key"
	return left.count * 100 + right.count * 10 + (valid and 1 or 0)
end
function snapshotMutateTableKeyGraph()
	snapshotTableKeyMap[snapshotTableKeyLeft].count = snapshotTableKeyMap[snapshotTableKeyLeft].count + 1
	snapshotTableKeyMap[snapshotTableKeyRight].count = snapshotTableKeyMap[snapshotTableKeyRight].count + 1
	return snapshotReadTableKeyGraph()
end
snapshotFunction = snapshotFunction or function() return 41 end
snapshotFunctionKeyMap = snapshotFunctionKeyMap or { [snapshotFunction] = "function identity key" }
function snapshotReadFunctionKeyMap()
	return snapshotFunctionKeyMap[snapshotFunction]
end
function snapshotMutateFunctionKeyMap()
	snapshotFunctionKeyMap[snapshotFunction] = "function key branch"
	return snapshotReadFunctionKeyMap()
end
snapshotEngineProxyGraph = snapshotEngineProxyGraph or {
	eventBus = EVENT_BUS,
	[EVENT_BUS] = "event bus identity key"
}
function snapshotReadEngineProxyGraph()
	return snapshotEngineProxyGraph.eventBus == EVENT_BUS
		and snapshotEngineProxyGraph[EVENT_BUS] == "event bus identity key"
end
function snapshotMutateEngineProxyGraph()
	snapshotEngineProxyGraph.marker = "engine proxy branch"
	return snapshotReadEngineProxyGraph()
end
local snapshotTopLevelState = { visits = 0 }
snapshotStatefulFunction = snapshotStatefulFunction or function()
	snapshotTopLevelState.visits = snapshotTopLevelState.visits + 1
	return snapshotTopLevelState.visits
end
local snapshotScalarState = 0
function snapshotScalarStatefulFunction()
	snapshotScalarState = snapshotScalarState + 1
	return snapshotScalarState
end
local snapshotSharedSourceState = 0
function snapshotIncrementSharedSourceState()
	snapshotSharedSourceState = snapshotSharedSourceState + 1
	return snapshotSharedSourceState
end
function snapshotReadSharedSourceState() return snapshotSharedSourceState end
local snapshotOptionalState = "present"
function snapshotSetNilClosure()
	snapshotOptionalState = nil
	return snapshotOptionalState == nil
end
function snapshotCheckNilClosure() return snapshotOptionalState == nil end
snapshotUnsupported = snapshotUnsupported or {
	value = 17,
	callback = (function() local visits = 0; return function() visits = visits + 1; return visits end end)()
}
function snapshotChangeUnsupportedValue()
	snapshotUnsupported.value = 19
	return snapshotUnsupported.value
end
function snapshotResetUnsupportedValue()
	snapshotUnsupported.value = 17
	return snapshotUnsupported.value
end
function snapshotChangeUnsupportedClosure() return snapshotUnsupported.callback() end
function snapshotReadUnsupportedValue() return snapshotUnsupported.value end
function snapshotChangeDynamicClosure() return snapshotUnsupported.dynamic() end
function snapshotAddDynamicClosure()
	snapshotUnsupported.dynamic = (function() local visits = 0; return function() visits = visits + 1; return visits end end)()
	dynamicGlobalClosure = (function() local visits = 0; return function() visits = visits + 1; return visits end end)()
	return snapshotUnsupported.dynamic()
end
function snapshotAdvanceGlobalDynamicClosure() return dynamicGlobalClosure() end
function snapshotAddSharedDynamicClosures()
	local visits = 0
	snapshotUnsupported.sharedIncrement = function() visits = visits + 1; return visits end
	snapshotUnsupported.sharedRead = function() return visits end
	return snapshotUnsupported.sharedIncrement()
end
function snapshotReadSharedDynamicClosure() return snapshotUnsupported.sharedRead() end
function snapshotIncrementSharedDynamicClosure() return snapshotUnsupported.sharedIncrement() end
function snapshotChangeTopLevelClosure() return snapshotStatefulFunction() end
function snapshotLoadUncachedModule() require("netpacks.BattleStackMoved") end
for i = 1, 256 do
	_G["snapshotProbe" .. i] = i
end
snapshotEventProbe = 0
snapshotEventUnitID = -1
snapshotEventUnitKeys = {}
local ApplyDamage = require("events.ApplyDamage")
require("battle.Unit")
snapshotDamageSubscription = ApplyDamage.subscribeAfter(EVENT_BUS, function(event)
	snapshotEventProbe = snapshotEventProbe + 1
	local target = event:getTarget()
	if target then
		snapshotEventUnitID = target:unitId()
		snapshotEventUnit = target
		snapshotEventUnitKeys[target] = (snapshotEventUnitKeys[target] or 0) + 1
	end
end)
function snapshotReadEventUnitID()
	return snapshotEventUnit and snapshotEventUnit:unitId() or -1
end
function snapshotHasEventUnitIdentity()
	return snapshotEventUnit ~= nil and snapshotEventUnitKeys[snapshotEventUnit] == 1
end
function snapshotStoreBattleHero(heroID)
	snapshotBattleHero = GAME:getHero(heroID)
	return snapshotBattleHero ~= nil
end
)lua";
	library.scriptHandler->objects[scriptName] = script;
	{
		BattleGymEnvironment environment(factory, config, 0x175);
		auto & handler = environment.runtime().gameHandler();
		JsonNode runtimeClosureAuditSnapshot;
		{
			{
				auto nestedClosureContext = script->createContext(&handler);
				nestedClosureContext->run(JsonNode());
				const JsonNode initialNestedSnapshot = nestedClosureContext->saveSnapshotState();
				if(initialNestedSnapshot["globals"]["snapshotUnsupported"].isNull())
					throw std::runtime_error("Lua snapshot omitted a source-defined function-valued table");
				if(nestedClosureContext->callGlobal("snapshotChangeUnsupportedValue", JsonNode()).Float() != 19)
					throw std::runtime_error("Lua snapshot audit failed to mutate a function-valued table");
				const JsonNode tableSnapshot = nestedClosureContext->saveSnapshotState();
				auto restoredTableContext = script->createContext(&handler);
				restoredTableContext->runSnapshot(tableSnapshot);
				if(restoredTableContext->callGlobal("snapshotReadUnsupportedValue", JsonNode()).Float() != 19)
					throw std::runtime_error("Lua snapshot failed to restore a function-valued table");
				if(restoredTableContext->callGlobal("snapshotChangeUnsupportedClosure", JsonNode()).Float() != 1)
					throw std::runtime_error("Lua snapshot audit failed to mutate a table-held closure");
				const JsonNode nestedClosureSnapshot = restoredTableContext->saveSnapshotState();
				auto restoredNestedClosureContext = script->createContext(&handler);
				restoredNestedClosureContext->runSnapshot(nestedClosureSnapshot);
				if(restoredNestedClosureContext->callGlobal("snapshotChangeUnsupportedClosure", JsonNode()).Float() != 2)
					throw std::runtime_error("Lua snapshot failed to restore a table-held closure upvalue");
			}
			{
				auto dynamicClosureContext = script->createContext(&handler);
				dynamicClosureContext->run(JsonNode());
				if(dynamicClosureContext->callGlobal("snapshotAddDynamicClosure", JsonNode()).Float() != 1)
					throw std::runtime_error("Lua snapshot audit failed to install its dynamic closure fixture");
				if(dynamicClosureContext->callGlobal("snapshotAdvanceGlobalDynamicClosure", JsonNode()).Float() != 1)
					throw std::runtime_error("Lua snapshot audit failed to initialize its dynamic global closure");
				if(dynamicClosureContext->callGlobal("snapshotAddSharedDynamicClosures", JsonNode()).Float() != 1)
					throw std::runtime_error("Lua snapshot audit failed to install shared-upvalue closures");
				const JsonNode dynamicClosureSnapshot = dynamicClosureContext->saveSnapshotState();
				runtimeClosureAuditSnapshot = dynamicClosureSnapshot;
				auto restoredDynamicClosureContext = script->createContext(&handler);
				restoredDynamicClosureContext->runSnapshot(dynamicClosureSnapshot);
				const double restoredTableClosureValue = restoredDynamicClosureContext->callGlobal(
					"snapshotChangeDynamicClosure", JsonNode()).Float();
				const double restoredClosureTableValue = restoredDynamicClosureContext->callGlobal(
					"snapshotReadUnsupportedValue", JsonNode()).Float();
				if(restoredTableClosureValue != 2 || restoredClosureTableValue != 17)
					throw std::runtime_error("Lua runtime closure restore mismatch: closure="
						+ std::to_string(restoredTableClosureValue) + " table=" + std::to_string(restoredClosureTableValue));
				if(restoredDynamicClosureContext->callGlobal("snapshotReadSharedDynamicClosure", JsonNode()).Float() != 1
					|| restoredDynamicClosureContext->callGlobal("snapshotIncrementSharedDynamicClosure", JsonNode()).Float() != 2
					|| restoredDynamicClosureContext->callGlobal("snapshotReadSharedDynamicClosure", JsonNode()).Float() != 2)
					throw std::runtime_error("Lua snapshot did not preserve shared runtime closure upvalues");
				if(restoredDynamicClosureContext->callGlobal("snapshotAdvanceGlobalDynamicClosure", JsonNode()).Float() != 2)
					throw std::runtime_error("Lua snapshot did not restore a runtime-created global closure");
			}
		}
		{
			auto closureContext = script->createContext(&handler);
			closureContext->run(JsonNode());
			if(closureContext->callGlobal("snapshotChangeTopLevelClosure", JsonNode()).Float() != 1)
				throw std::runtime_error("Lua snapshot audit failed to mutate its top-level closure fixture");
			if(closureContext->callGlobal("snapshotScalarStatefulFunction", JsonNode()).Float() != 1)
				throw std::runtime_error("Lua snapshot audit failed to mutate its scalar closure fixture");
			if(closureContext->callGlobal("snapshotIncrementSharedSourceState", JsonNode()).Float() != 1)
				throw std::runtime_error("Lua snapshot audit failed to mutate shared source closure state");
			if(!closureContext->callGlobal("snapshotSetNilClosure", JsonNode()).Bool())
				throw std::runtime_error("Lua snapshot audit failed to clear its captured nil fixture");
			const JsonNode closureSnapshot = closureContext->saveSnapshotState();
			auto restoredClosureContext = script->createContext(&handler);
			restoredClosureContext->runSnapshot(closureSnapshot);
			if(restoredClosureContext->callGlobal("snapshotChangeTopLevelClosure", JsonNode()).Float() != 2)
				throw std::runtime_error("Lua snapshot failed to restore a changed top-level closure upvalue");
			if(restoredClosureContext->callGlobal("snapshotScalarStatefulFunction", JsonNode()).Float() != 2)
				throw std::runtime_error("Lua snapshot failed to restore a scalar closure upvalue");
			if(restoredClosureContext->callGlobal("snapshotReadSharedSourceState", JsonNode()).Float() != 1
				|| restoredClosureContext->callGlobal("snapshotIncrementSharedSourceState", JsonNode()).Float() != 2
				|| restoredClosureContext->callGlobal("snapshotReadSharedSourceState", JsonNode()).Float() != 2)
				throw std::runtime_error("Lua snapshot failed to preserve shared source closure upvalues");
			if(!restoredClosureContext->callGlobal("snapshotCheckNilClosure", JsonNode()).Bool())
				throw std::runtime_error("Lua snapshot failed to restore a captured nil upvalue");
		}
		{
			auto moduleContext = script->createContext(&handler);
			moduleContext->run(JsonNode());
			moduleContext->callGlobal("snapshotLoadUncachedModule", JsonNode());
			const JsonNode moduleSnapshot = moduleContext->saveSnapshotState();
			bool savedUncachedModule = false;
			for(const auto & name : moduleSnapshot["modules"].Vector())
				savedUncachedModule = savedUncachedModule || (name.isString() && name.String() == "netpacks.BattleStackMoved");
			if(!savedUncachedModule)
				throw std::runtime_error("Lua snapshot omitted a dynamically required module");
			auto restoredModuleContext = script->createContext(&handler);
			restoredModuleContext->runSnapshot(moduleSnapshot);
			const JsonNode restoredModuleSnapshot = restoredModuleContext->saveSnapshotState();
			if(restoredModuleSnapshot["modules"].toCompactString() != moduleSnapshot["modules"].toCompactString())
				throw std::runtime_error("Lua snapshot failed to restore the require() module cache");
		}
		{
			auto tableKeyContext = script->createContext(&handler);
			tableKeyContext->run(JsonNode());
			if(!tableKeyContext->callGlobal("snapshotReadEngineProxyGraph", JsonNode()).Bool()
				|| !tableKeyContext->callGlobal("snapshotMutateEngineProxyGraph", JsonNode()).Bool())
				throw std::runtime_error("Lua engine proxy graph fixture did not preserve its original identities");
			if(tableKeyContext->callGlobal("snapshotReadFunctionKeyMap", JsonNode()).String()
				!= "function identity key")
				throw std::runtime_error("Lua function-key snapshot fixture did not resolve its anchored key");
			if(tableKeyContext->callGlobal("snapshotMutateFunctionKeyMap", JsonNode()).String()
				!= "function key branch")
				throw std::runtime_error("Lua function-key snapshot fixture failed to mutate its anchored value");
			if(tableKeyContext->callGlobal("snapshotReadTableKeyGraph", JsonNode()).Float() != 341)
				throw std::runtime_error("Lua table-key snapshot fixture did not initialize its identity graph");
			if(tableKeyContext->callGlobal("snapshotMutateTableKeyGraph", JsonNode()).Float() != 451)
				throw std::runtime_error("Lua table-key snapshot fixture failed to mutate keyed table values");
			const JsonNode tableKeySnapshot = tableKeyContext->saveSnapshotState();
			auto restoredTableKeyContext = script->createContext(&handler);
			restoredTableKeyContext->runSnapshot(tableKeySnapshot);
			if(!restoredTableKeyContext->callGlobal("snapshotReadEngineProxyGraph", JsonNode()).Bool()
				|| restoredTableKeyContext->saveSnapshotState().toCompactString() != tableKeySnapshot.toCompactString())
				throw std::runtime_error("Lua engine proxy references did not rebind across context restore");
			if(restoredTableKeyContext->callGlobal("snapshotReadFunctionKeyMap", JsonNode()).String()
				!= "function key branch")
				throw std::runtime_error("Lua anchored function table key changed across snapshot restore");
			if(restoredTableKeyContext->callGlobal("snapshotReadTableKeyGraph", JsonNode()).Float() != 451)
				throw std::runtime_error("Lua table-valued keys, aliases, or cycles changed across snapshot restore");
			if(restoredTableKeyContext->saveSnapshotState().toCompactString() != tableKeySnapshot.toCompactString())
				throw std::runtime_error("Lua table-key snapshot encoding changed after cross-context restore");
			if(restoredTableKeyContext->callGlobal("snapshotMutateTableKeyGraph", JsonNode()).Float() != 561)
				throw std::runtime_error("Lua table-key graph did not replay after cross-context snapshot restore");
		}
		const auto readScriptState = [&handler, &scriptName]()
		{
			return handler.saveServerScriptStateForBattleSnapshot()[scriptName]["data"]["probe"].Integer();
		};
		const auto readScriptCounter = [&handler, &scriptName]()
		{
			return handler.saveServerScriptStateForBattleSnapshot()[scriptName]["globals"]["snapshotCounter"].Float();
		};
		const auto readScriptProbe = [&handler, &scriptName]()
		{
			return handler.saveServerScriptStateForBattleSnapshot()[scriptName]["globals"]["snapshotProbe256"].Float();
		};
		const auto readSnapshotTable = [&handler, &scriptName]()
		{
			const auto scriptSnapshot = handler.saveServerScriptStateForBattleSnapshot()[scriptName];
			JsonNode table;
			table["counter"] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable", {JsonNode("counter")});
			table["nested"]["value"] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable",
				{JsonNode("nested"), JsonNode("value")});
			table["nested"]["visits"] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable",
				{JsonNode("nested"), JsonNode("visits")});
			table["sequence"][0] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable",
				{JsonNode("sequence"), JsonNode(1.0)});
			table["sequence"][1] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable",
				{JsonNode("sequence"), JsonNode(2.0)});
			table["sequence"][2] = luaSnapshotGraphLookup(scriptSnapshot, "snapshotTable",
				{JsonNode("sequence"), JsonNode(3.0)});
			table["empty"].Struct();
			return table;
		};
		const auto observedScriptState = [&environment]()
		{
			const auto observation = environment.observation(false, true);
			return std::string(observation.persistentScriptStateSerialized.begin(),
				observation.persistentScriptStateSerialized.end());
		};
		const auto initialTable = readSnapshotTable();
		const auto initialScriptSnapshot = handler.saveServerScriptStateForBattleSnapshot()[scriptName];
		const auto initialGlobals = initialScriptSnapshot["globals"];
		const si64 aliasTableID = initialGlobals["snapshotAliasSource"]["__VCMI_GYM_TABLE_REF"].Integer();
		const si64 cycleTableID = initialGlobals["snapshotCycle"]["__VCMI_GYM_TABLE_REF"].Integer();
		const si64 metatableTableID = initialGlobals["snapshotMetatable"]["__VCMI_GYM_TABLE_REF"].Integer();
		const auto emptyTableReference = luaSnapshotGraphLookup(initialScriptSnapshot, "snapshotTable", {JsonNode("empty")});
		const auto & initialTables = initialScriptSnapshot["tableGraph"]["tables"].Vector();
		const si64 emptyTableID = emptyTableReference["__VCMI_GYM_TABLE_REF"].Integer();
		const bool emptyTableRestored = emptyTableID > 0 && static_cast<size_t>(emptyTableID) <= initialTables.size()
			&& initialTables[static_cast<size_t>(emptyTableID - 1)]["entries"].Vector().empty();
		const bool metatableCaptured = metatableTableID > 0 && static_cast<size_t>(metatableTableID) <= initialTables.size()
			&& initialTables[static_cast<size_t>(metatableTableID - 1)]["metatable"]["__VCMI_GYM_TABLE_REF"].Integer() > 0;
		if(readScriptState() != 17 || readScriptCounter() != 17 || readScriptProbe() != 256
			|| initialTable["counter"].Float() != 17 || initialTable["nested"]["value"].String() != "before"
			|| initialTable["nested"]["visits"].Float() != 0 || initialTable["sequence"].Vector().size() != 3
			|| initialTable["sequence"][0].Float() != 3 || initialTable["sequence"][2].Float() != 8
			|| !initialTable["empty"].isStruct() || !initialTable["empty"].Struct().empty()
			|| aliasTableID <= 0 || initialGlobals["snapshotAliasCopy"]["__VCMI_GYM_TABLE_REF"].Integer() != aliasTableID
			|| cycleTableID <= 0 || luaSnapshotGraphLookup(initialScriptSnapshot, "snapshotCycle", {JsonNode("self")})
				["__VCMI_GYM_TABLE_REF"].Integer() != cycleTableID || !emptyTableRestored || !metatableCaptured)
			throw std::runtime_error("The Lua state fixture did not initialize its persistent DATA and global values");
		if(observedScriptState() != handler.saveServerScriptStateForBattleSnapshot().toCompactString()
			|| !environment.observation().persistentScriptStateSerialized.empty())
			throw std::runtime_error("Lossless battle observation did not preserve the optional persistent script DATA payload");
		const auto parent = environment.snapshot();
		const auto parentHash = environment.stateHash();
		auto graphClone = environment.clone();
		const auto cloneScriptSnapshot = graphClone->runtime().gameHandler().saveServerScriptStateForBattleSnapshot()[scriptName];
		const auto cloneGlobals = cloneScriptSnapshot["globals"];
		const si64 cloneAliasID = cloneGlobals["snapshotAliasSource"]["__VCMI_GYM_TABLE_REF"].Integer();
		const si64 cloneCycleID = cloneGlobals["snapshotCycle"]["__VCMI_GYM_TABLE_REF"].Integer();
		if(graphClone->stateHash() != parentHash || cloneAliasID <= 0
			|| cloneGlobals["snapshotAliasCopy"]["__VCMI_GYM_TABLE_REF"].Integer() != cloneAliasID
			|| luaSnapshotGraphLookup(cloneScriptSnapshot, "snapshotCycle", {JsonNode("self")})
				["__VCMI_GYM_TABLE_REF"].Integer() != cloneCycleID)
			throw std::runtime_error("Cross-runtime clone changed a shared Lua table or cyclic table edge");
		const JsonNode * runtimeTableClosure = nullptr;
		std::string runtimeTableClosureKey;
		for(const auto & function : runtimeClosureAuditSnapshot["functionUpvalues"].Struct())
			if(function.second["bytecode"].isString()
				&& function.second["global"].String() == "snapshotUnsupported"
				&& function.second["path"].isVector() && function.second["path"].Vector().size() == 1
				&& function.second["path"][0].isString() && function.second["path"][0].String() == "dynamic")
			{
				runtimeTableClosure = &function.second;
				runtimeTableClosureKey = function.first;
				break;
			}
		if(!runtimeTableClosure)
			throw std::runtime_error("Lua snapshot audit did not produce a table-held runtime closure bytecode record");
		auto validLuaBytecode = parent;
		auto & validLuaPayload = validLuaBytecode.serverScriptState[scriptName];
		validLuaPayload["functionUpvalues"][runtimeTableClosureKey] = *runtimeTableClosure;
		JsonNode runtimeClosureReference;
		runtimeClosureReference["__VCMI_GYM_FUNCTION_REF"]["global"].String()
			= runtimeTableClosure->operator[]("global").String();
		runtimeClosureReference["__VCMI_GYM_FUNCTION_REF"]["path"] = runtimeTableClosure->operator[]("path");
		const si64 runtimeClosureTableID = validLuaPayload["globals"]["snapshotUnsupported"]
			["__VCMI_GYM_TABLE_REF"].Integer();
		auto & validLuaTables = validLuaPayload["tableGraph"]["tables"].Vector();
		if(runtimeClosureTableID <= 0 || static_cast<size_t>(runtimeClosureTableID) > validLuaTables.size())
			throw std::runtime_error("Lua snapshot audit has an invalid runtime closure fixture table ID");
		JsonNode dynamicClosureEntry;
		dynamicClosureEntry.Vector().push_back(JsonNode("dynamic"));
		dynamicClosureEntry.Vector().push_back(std::move(runtimeClosureReference));
		validLuaTables[static_cast<size_t>(runtimeClosureTableID - 1)]["entries"].Vector()
			.push_back(std::move(dynamicClosureEntry));
		environment.restore(validLuaBytecode);
		const JsonNode acceptedLuaBytecode = handler.saveServerScriptStateForBattleSnapshot()[scriptName]
			["functionUpvalues"][runtimeTableClosureKey]["bytecode"];
		if(!acceptedLuaBytecode.isString() || acceptedLuaBytecode.String() != (*runtimeTableClosure)["bytecode"].String())
			throw std::runtime_error("Valid runtime Lua bytecode did not survive battle snapshot preflight");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Battle snapshot restore after Lua bytecode preflight changed the parent state");
		auto malformedGraph = parent;
		malformedGraph.serverScriptState[scriptName]["globals"]["snapshotCycle"]["__VCMI_GYM_TABLE_REF"].Integer()
			= static_cast<si64>(malformedGraph.serverScriptState[scriptName]["tableGraph"]["tables"].Vector().size() + 1);
		bool rejectedMalformedGraph = false;
		try
		{
			environment.restore(malformedGraph);
		}
		catch(const std::runtime_error &)
		{
			rejectedMalformedGraph = true;
		}
		if(!rejectedMalformedGraph || environment.stateHash() != parentHash)
			throw std::runtime_error("Malformed Lua graph restore was not rejected atomically before battle mutation");
		auto malformedTableKeyGraph = parent;
		auto & malformedTableKeyPayload = malformedTableKeyGraph.serverScriptState[scriptName];
		auto & malformedTableRecords = malformedTableKeyPayload["tableGraph"]["tables"].Vector();
		bool corruptedTableKeyReference = false;
		for(auto & table : malformedTableRecords)
			for(auto & entry : table["entries"].Vector())
				if(entry[0].isStruct() && entry[0]["__VCMI_GYM_TABLE_REF"].isNumber())
				{
					entry[0]["__VCMI_GYM_TABLE_REF"].Integer() = static_cast<si64>(malformedTableRecords.size() + 1);
					corruptedTableKeyReference = true;
					break;
				}
		if(!corruptedTableKeyReference)
			throw std::runtime_error("Lua snapshot audit did not find an encoded table-valued key");
		bool rejectedMalformedTableKeyGraph = false;
		try
		{
			environment.restore(malformedTableKeyGraph);
		}
		catch(const std::runtime_error &)
		{
			rejectedMalformedTableKeyGraph = true;
		}
		if(!rejectedMalformedTableKeyGraph || environment.stateHash() != parentHash)
			throw std::runtime_error("Malformed Lua table-key graph was not rejected atomically before battle mutation");
		auto malformedOpaqueReference = parent;
		auto & malformedOpaquePayload = malformedOpaqueReference.serverScriptState[scriptName];
		auto & malformedOpaqueTables = malformedOpaquePayload["tableGraph"]["tables"].Vector();
		bool corruptedOpaqueReference = false;
		for(auto & table : malformedOpaqueTables)
			for(auto & entry : table["entries"].Vector())
				for(size_t edge = 0; edge < 2; ++edge)
					if(entry[edge].isStruct() && entry[edge]["__VCMI_GYM_OPAQUE_REF"].isString())
					{
						entry[edge]["__VCMI_GYM_OPAQUE_REF"].String() = "NOT_AN_ENGINE_PROXY";
						corruptedOpaqueReference = true;
						break;
					}
		if(!corruptedOpaqueReference)
			throw std::runtime_error("Lua snapshot audit did not find an encoded engine proxy reference");
		bool rejectedMalformedOpaqueReference = false;
		try
		{
			environment.restore(malformedOpaqueReference);
		}
		catch(const std::runtime_error &)
		{
			rejectedMalformedOpaqueReference = true;
		}
		if(!rejectedMalformedOpaqueReference || environment.stateHash() != parentHash)
			throw std::runtime_error("Malformed Lua engine proxy reference was not rejected atomically");
		auto malformedClosureBytecode = parent;
		JsonNode invalidClosure;
		invalidClosure["global"].String() = "snapshotCounter";
		invalidClosure["path"].Vector();
		invalidClosure["upvalues"].Vector();
		invalidClosure["bytecode"].String() = "zz";
		const std::string invalidClosureKey = invalidClosure["global"].String() + '\0'
			+ invalidClosure["path"].toCompactString();
		malformedClosureBytecode.serverScriptState[scriptName]["functionUpvalues"][invalidClosureKey] = invalidClosure;
		bool rejectedMalformedClosureBytecode = false;
		try
		{
			environment.restore(malformedClosureBytecode);
		}
		catch(const std::runtime_error &)
		{
			rejectedMalformedClosureBytecode = true;
		}
		if(!rejectedMalformedClosureBytecode || environment.stateHash() != parentHash)
			throw std::runtime_error("Malformed Lua closure bytecode was not rejected atomically before battle mutation");
		auto invalidLuaBytecode = malformedClosureBytecode;
		invalidLuaBytecode.serverScriptState[scriptName]["functionUpvalues"][invalidClosureKey]["bytecode"].String()
			= "deadbeef";
		std::string invalidLuaBytecodeError;
		try
		{
			environment.restore(invalidLuaBytecode);
		}
		catch(const std::runtime_error & error)
		{
			invalidLuaBytecodeError = error.what();
		}
		if(invalidLuaBytecodeError.find("Could not load Lua runtime closure") == std::string::npos
			|| environment.stateHash() != parentHash)
			throw std::runtime_error("Invalid Lua bytecode was not rejected atomically before battle mutation");
		const auto actions = environment.legalActions();
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !environment.step(*defend).accepted)
			throw std::runtime_error("The Lua state fixture could not advance one native battle decision");

		auto changedScriptState = environment.snapshot();
		changedScriptState.serverScriptState[scriptName]["data"]["probe"].Integer() = 29;
		changedScriptState.serverScriptState[scriptName]["globals"]["snapshotCounter"].Integer() = 31;
		luaSnapshotGraphPath(changedScriptState.serverScriptState[scriptName], "snapshotTable", {JsonNode("counter")}).Float() = 43;
		luaSnapshotGraphPath(changedScriptState.serverScriptState[scriptName], "snapshotTable",
			{JsonNode("nested"), JsonNode("value")}).String() = "branch";
		luaSnapshotGraphPath(changedScriptState.serverScriptState[scriptName], "snapshotTable",
			{JsonNode("nested"), JsonNode("visits")}).Float() = 7;
		environment.restore(changedScriptState);
		const auto branchTable = readSnapshotTable();
		if(readScriptState() != 29 || readScriptCounter() != 31 || branchTable["counter"].Float() != 43
			|| branchTable["nested"]["value"].String() != "branch" || branchTable["nested"]["visits"].Float() != 7
			|| environment.stateHash() == parentHash
			|| observedScriptState() != handler.saveServerScriptStateForBattleSnapshot().toCompactString())
			throw std::runtime_error("Battle snapshot restore did not install and hash the saved Lua DATA, scalar, and nested-table state");
		handler.initializeServerScriptsForBattleGym();
		const auto rebuiltTable = readSnapshotTable();
		const auto rebuiltScriptSnapshot = handler.saveServerScriptStateForBattleSnapshot()[scriptName];
		const si64 rebuiltCycleTableID = rebuiltScriptSnapshot["globals"]["snapshotCycle"]["__VCMI_GYM_TABLE_REF"].Integer();
		if(readScriptState() != 29 || readScriptCounter() != 31 || rebuiltTable["counter"].Float() != 43
			|| rebuiltTable["nested"]["value"].String() != "branch" || rebuiltTable["nested"]["visits"].Float() != 7
			|| rebuiltScriptSnapshot["globals"]["snapshotAliasSource"]["__VCMI_GYM_TABLE_REF"].Integer()
				!= rebuiltScriptSnapshot["globals"]["snapshotAliasCopy"]["__VCMI_GYM_TABLE_REF"].Integer())
			throw std::runtime_error("Recreating a Lua context changed its restored DATA, scalar, or nested-table state");
		if(rebuiltCycleTableID <= 0 || luaSnapshotGraphLookup(rebuiltScriptSnapshot, "snapshotCycle", {JsonNode("self")})
			["__VCMI_GYM_TABLE_REF"].Integer() != rebuiltCycleTableID)
			throw std::runtime_error("Recreating a Lua context lost a self-referential table edge");

		environment.restore(parent);
		handler.initializeServerScriptsForBattleGym();
		const auto restoredParentTable = readSnapshotTable();
		if(readScriptState() != 17 || readScriptCounter() != 17 || readScriptProbe() != 256
			|| restoredParentTable["counter"].Float() != 17 || restoredParentTable["nested"]["value"].String() != "before"
			|| restoredParentTable["nested"]["visits"].Float() != 0
			|| environment.stateHash() != parentHash
			|| observedScriptState() != handler.saveServerScriptStateForBattleSnapshot().toCompactString())
			throw std::runtime_error("Restoring the Lua branch parent did not recover its script DATA, globals, and state hash");

		auto dirtyProbeContext = script->createContext(&handler);
		dirtyProbeContext->run(JsonNode());
		const auto cachedProbeState = dirtyProbeContext->saveSnapshotState();
		const auto repeatedProbeState = dirtyProbeContext->saveSnapshotState();
		if(cachedProbeState.toCompactString() != repeatedProbeState.toCompactString())
			throw std::runtime_error("Lua snapshot cache changed unchanged source-defined event subscription state");
		if(!dirtyProbeContext->callGlobal("snapshotHasDamageSubscription", JsonNode()).Bool())
			throw std::runtime_error("Lua event subscription fixture did not retain its global subscription handle");
		const std::string subscriptionType = dirtyProbeContext->callGlobal("snapshotDamageSubscriptionType", JsonNode()).String();
		int nativeEventProbe = 0;
		auto nativeEventSubscription = handler.eventBus()->subscribeAfter<events::ApplyDamage>(
			[&nativeEventProbe](const events::ApplyDamage &) { ++nativeEventProbe; });
		BattleStackAttacked damagePack;
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle || battle->stacks.empty())
			throw std::runtime_error("Lua battle object snapshot fixture has no active stack");
		const auto * attackerHero = battle->getSideHero(BattleSide::ATTACKER);
		if(!attackerHero)
			throw std::runtime_error("Lua battle object snapshot fixture has no attacker hero");
		JsonNode heroParameters;
		heroParameters.Vector().emplace_back(attackerHero->id.getNum());
		if(!dirtyProbeContext->callGlobal("snapshotStoreBattleHero", heroParameters).Bool())
			throw std::runtime_error("Official GAME:getHero did not return the participating battle hero userdata");
		const auto liveBattleHeroScriptSnapshot = dirtyProbeContext->saveSnapshotState();
		const auto & liveBattleHeroNodes = liveBattleHeroScriptSnapshot["tableGraph"]["opaqueNodes"].Vector();
		const bool capturedLiveBattleHero = std::any_of(liveBattleHeroNodes.begin(), liveBattleHeroNodes.end(),
			[&attackerHero](const JsonNode & node)
			{
				return node["kind"].String() == "battleHero"
					&& node["heroID"].Integer() == attackerHero->id.getNum();
			});
		if(!capturedLiveBattleHero)
			throw std::runtime_error("Lua snapshot did not encode the userdata returned by official GAME:getHero");
		const auto * targetStack = battle->stacks.front().get();
		damagePack.stackAttacked = targetStack->unitId();
		std::shared_ptr<battle::Unit> eventTarget(const_cast<CStack *>(targetStack), [](battle::Unit *) {});
		events::CApplyDamage applyDamageEvent(&handler, &damagePack, std::move(eventTarget));
		handler.eventBus()->executeEvent(applyDamageEvent);
		const auto battleUnitParent = environment.snapshot();
		const uint64_t battleUnitParentHash = environment.stateHash();
		auto battleHeroReference = battleUnitParent;
		battleHeroReference.serverScriptState[scriptName] = liveBattleHeroScriptSnapshot;
		auto malformedBattleHeroReference = battleHeroReference;
		auto & malformedBattleHeroNodes = malformedBattleHeroReference.serverScriptState[scriptName]
			["tableGraph"]["opaqueNodes"].Vector();
		bool rejectedMalformedBattleHeroReference = false;
		for(auto & node : malformedBattleHeroNodes)
			if(node["kind"].String() == "battleHero")
			{
				int32_t missingHeroID = attackerHero->id.getNum() + 1;
				while(battleUnitParent.heroMana.count(ObjectInstanceID(missingHeroID)) != 0)
					++missingHeroID;
				node["heroID"].Integer() = missingHeroID;
				try
				{
					environment.restore(malformedBattleHeroReference);
				}
				catch(const std::runtime_error &)
				{
					rejectedMalformedBattleHeroReference = true;
				}
				break;
			}
		if(!rejectedMalformedBattleHeroReference || environment.stateHash() != battleUnitParentHash)
			throw std::runtime_error("Malformed Lua battle-hero reference was not rejected atomically before battle mutation");
		environment.restore(battleHeroReference);
		const auto reboundBattleHeroScript = handler.saveServerScriptStateForBattleSnapshot()[scriptName];
		const si64 reboundBattleHeroNodeID = reboundBattleHeroScript["globals"]["snapshotBattleHero"]
			["__VCMI_GYM_OPAQUE_NODE_REF"].Integer();
		const auto & reboundBattleHeroNodes = reboundBattleHeroScript["tableGraph"]["opaqueNodes"].Vector();
		if(reboundBattleHeroNodeID <= 0 || static_cast<size_t>(reboundBattleHeroNodeID) > reboundBattleHeroNodes.size()
			|| reboundBattleHeroNodes[static_cast<size_t>(reboundBattleHeroNodeID - 1)]["kind"].String() != "battleHero"
			|| reboundBattleHeroNodes[static_cast<size_t>(reboundBattleHeroNodeID - 1)]["heroID"].Integer()
				!= attackerHero->id.getNum())
			throw std::runtime_error("Gym server-script restore did not rebind a battle hero userdata");
		environment.restore(battleUnitParent);
		if(environment.stateHash() != battleUnitParentHash)
			throw std::runtime_error("Restoring the battle-unit parent after a battle-hero branch changed its hash");
		auto malformedBattleUnitReference = battleUnitParent;
		auto & serverScript = malformedBattleUnitReference.serverScriptState[scriptName];
		auto & opaqueNodes = serverScript["tableGraph"]["opaqueNodes"].Vector();
		bool foundBattleUnitNode = false;
		for(auto & node : opaqueNodes)
			if(node["kind"].String() == "battleUnit" && node["unitID"].Integer() == targetStack->unitId())
			{
				node["battleID"].Integer() = node["battleID"].Integer() + 1;
				foundBattleUnitNode = true;
				break;
			}
		if(!foundBattleUnitNode)
			throw std::runtime_error("Gym battle snapshot did not capture the event's battle.Unit userdata (stack="
				+ std::to_string(targetStack->unitId()) + ", nodes="
				+ serverScript["tableGraph"]["opaqueNodes"].toCompactString() + ")");
		bool rejectedMalformedBattleUnitReference = false;
		try
		{
			environment.restore(malformedBattleUnitReference);
		}
		catch(const std::runtime_error &)
		{
			rejectedMalformedBattleUnitReference = true;
		}
		if(!rejectedMalformedBattleUnitReference || environment.stateHash() != battleUnitParentHash)
			throw std::runtime_error("Malformed Lua battle-unit reference was not rejected atomically before battle mutation");
		auto missingBattleUnitReference = battleUnitParent;
		auto & missingOpaqueNodes = missingBattleUnitReference.serverScriptState[scriptName]
			["tableGraph"]["opaqueNodes"].Vector();
		bool foundMissingUnitReference = false;
		for(auto & node : missingOpaqueNodes)
			if(node["kind"].String() == "battleUnit" && node["unitID"].Integer() == targetStack->unitId())
			{
				uint32_t missingUnitID = targetStack->unitId() + 1;
				while(battleUnitParent.stackStates.count(missingUnitID) != 0)
					++missingUnitID;
				node["unitID"].Integer() = missingUnitID;
				foundMissingUnitReference = true;
				break;
			}
		if(!foundMissingUnitReference)
			throw std::runtime_error("Gym battle snapshot lost its battle.Unit node before missing-unit preflight");
		bool rejectedMissingBattleUnitReference = false;
		try
		{
			environment.restore(missingBattleUnitReference);
		}
		catch(const std::runtime_error &)
		{
			rejectedMissingBattleUnitReference = true;
		}
		if(!rejectedMissingBattleUnitReference || environment.stateHash() != battleUnitParentHash)
			throw std::runtime_error("Missing Lua battle-unit reference was not rejected atomically before battle mutation");
		const double observedEventUnitID = dirtyProbeContext->callGlobal("snapshotReadEventUnitID", JsonNode()).Float();
		if(observedEventUnitID != targetStack->unitId())
			throw std::runtime_error("Lua ApplyDamage event target unit ID mismatch (actual="
				+ std::to_string(observedEventUnitID) + ", expected=" + std::to_string(targetStack->unitId()) + ")");
		const auto eventContextSnapshot = dirtyProbeContext->saveSnapshotState();
		auto restoredEventContext = script->createContext(&handler);
		restoredEventContext->runSnapshot(eventContextSnapshot);
		const double restoredEventUnitID = restoredEventContext->callGlobal("snapshotReadEventUnitID", JsonNode()).Float();
		const bool restoredEventUnitIdentity = restoredEventContext->callGlobal("snapshotHasEventUnitIdentity", JsonNode()).Bool();
		if(restoredEventUnitID != targetStack->unitId() || !restoredEventUnitIdentity)
			throw std::runtime_error("Lua battle-unit userdata did not survive a context snapshot restore (unit-id="
				+ std::to_string(restoredEventUnitID) + ", expected=" + std::to_string(targetStack->unitId())
				+ ", table-key-identity=" + (restoredEventUnitIdentity ? "preserved" : "lost") + ")");
		const auto restoredEventContextSnapshot = restoredEventContext->saveSnapshotState();
		if(restoredEventContextSnapshot.toCompactString() != eventContextSnapshot.toCompactString())
			throw std::runtime_error("Lua battle-unit event userdata graph changed after snapshot restore");
		const double eventProbeContext = dirtyProbeContext->saveSnapshotState()["globals"]["snapshotEventProbe"].Float();
		const double eventProbeServer = handler.saveServerScriptStateForBattleSnapshot()[scriptName]["globals"]["snapshotEventProbe"].Float();
		const double mutatedCounter = dirtyProbeContext->callGlobal("snapshotCacheMutationProbe", JsonNode()).Float();
		const double capturedCounter = dirtyProbeContext->saveSnapshotState()["globals"]["snapshotCounter"].Float();
		if(nativeEventProbe != 1 || eventProbeContext != 1 || eventProbeServer != 1
			|| mutatedCounter != 18 || capturedCounter != 18)
			throw std::runtime_error("Lua snapshot cache invalidation mismatch (subscription-type=" + subscriptionType
				+ ", event-context=" + std::to_string(eventProbeContext)
				+ ", event-server=" + std::to_string(eventProbeServer) + ", event-native=" + std::to_string(nativeEventProbe)
				+ ", mutated=" + std::to_string(mutatedCounter)
				+ ", captured=" + std::to_string(capturedCounter) + ")");
		dirtyProbeContext->setGlobal("snapshotCounter", 19);
		if(dirtyProbeContext->saveSnapshotState()["globals"]["snapshotCounter"].Float() != 19)
			throw std::runtime_error("Lua snapshot cache did not invalidate after setGlobal");
		const auto withAuditScript = profileSnapshotCapture(environment, handler, dirtyProbeContext.get());
		const double restoreAndRebuildMedianUs = profileRestoreAndRebuild(environment, handler, parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Script snapshot profiling changed the restored parent state");
		std::cout << "lua_snapshot_profile=passed script_state_entries_without_fixture="
			<< withoutAuditScript.scriptStateEntries << " script_state_entries_with_fixture=" << withAuditScript.scriptStateEntries
			<< " fixture_context_rebuilt_before_profile=1"
			<< " fixture_state_bytes=" << withAuditScript.scriptStatePayloadBytes
			<< " script_capture_median_us_without_fixture=" << withoutAuditScript.scriptStateMedianUs
			<< " script_capture_median_us_with_fixture=" << withAuditScript.scriptStateMedianUs
			<< " dirty_lua_capture_median_us_with_fixture=" << withAuditScript.dirtyLuaStateMedianUs
			<< " full_capture_median_us_without_fixture=" << withoutAuditScript.fullSnapshotMedianUs
			<< " full_capture_median_us_with_fixture=" << withAuditScript.fullSnapshotMedianUs
			<< " restore_rebuild_median_us=" << restoreAndRebuildMedianUs << '\n';

		auto deletedGlobalState = environment.snapshot();
		deletedGlobalState.serverScriptState[scriptName]["globals"].Struct().erase("snapshotCounter");
		deletedGlobalState.serverScriptState[scriptName]["removedGlobals"].Vector().emplace_back("snapshotCounter");
		deletedGlobalState.serverScriptState[scriptName]["removedGlobals"].Vector().emplace_back("_G");
		environment.restore(deletedGlobalState);
		handler.initializeServerScriptsForBattleGym();
		const auto deletedGlobals = handler.saveServerScriptStateForBattleSnapshot()[scriptName]["removedGlobals"].Vector();
		if(readScriptCounter() != 0 || readScriptProbe() != 256
			|| std::find_if(deletedGlobals.begin(), deletedGlobals.end(), [](const JsonNode & name)
				{ return name.isString() && name.String() == "_G"; }) == deletedGlobals.end())
			throw std::runtime_error("Restoring deleted Lua globals failed to use the VM's actual global table");

		environment.restore(parent);
		handler.initializeServerScriptsForBattleGym();
		if(readScriptState() != 17 || readScriptCounter() != 17 || readScriptProbe() != 256
			|| environment.stateHash() != parentHash
			|| observedScriptState() != handler.saveServerScriptStateForBattleSnapshot().toCompactString())
			throw std::runtime_error("Restoring the Lua branch parent did not recover its script DATA, globals, and state hash");
	}
	const std::string cyclicDataScriptName = "BattleGymCyclicDataAudit";
	auto cyclicDataScript = std::make_shared<scripting::ScriptImpl>(library.scriptHandler.get());
	cyclicDataScript->identifier = cyclicDataScriptName;
	cyclicDataScript->host = library.scriptHandler->lua;
	cyclicDataScript->sourceText = "DATA = { self = {} }; DATA.self = DATA";
	library.scriptHandler->objects[cyclicDataScriptName] = cyclicDataScript;
	{
		bool rejectedCyclicData = false;
		try
		{
			BattleGymEnvironment cyclicDataEnvironment(factory, config, 0x175);
			cyclicDataEnvironment.runtime().gameHandler().saveServerScriptStateForBattleSnapshot();
		}
		catch(const std::runtime_error & error)
		{
			rejectedCyclicData = std::string(error.what()).find("Lua script '" + cyclicDataScriptName + "' DATA") != std::string::npos;
		}
		if(!rejectedCyclicData)
			throw std::runtime_error("A cyclic VCMI DATA value was not rejected before JSON snapshot traversal");
	}
	library.scriptHandler->objects.erase(cyclicDataScriptName);
	const auto sequential = runBatch(library, false);
	const auto parallel = runBatch(library, true);
	for(size_t lane = 0; lane < workerCount; ++lane)
	{
		if(sequential[lane].initialHash != parallel[lane].initialHash
			|| sequential[lane].finalHash != parallel[lane].finalHash)
			throw std::runtime_error("Scripted parallel runtimes diverged from their same-seed sequential baseline");
	}
	library.scriptHandler->objects.erase(scriptName);
}
#endif

static void requireIdentical(const std::vector<WorkerResult> & results)
{
	for(const auto & result : results)
		if(result.initialHash != results.front().initialHash || result.finalHash != results.front().finalHash)
			throw std::runtime_error("Same-seed parallel VCMI environments produced different state hashes");
}

static void requireMixedMatch(const std::vector<MixedWorkerResult> & expected,
	const std::vector<MixedWorkerResult> & actual)
{
	if(expected.size() != actual.size())
		throw std::runtime_error("Mixed-action thread audit returned a different worker count");
	for(size_t lane = 0; lane < expected.size(); ++lane)
		if(expected[lane].initialHash != actual[lane].initialHash
			|| expected[lane].finalHash != actual[lane].finalHash
			|| expected[lane].actionTypeMask != actual[lane].actionTypeMask
			|| expected[lane].episodeResets != actual[lane].episodeResets)
			throw std::runtime_error("Mixed-action parallel lane diverged from its same-seed sequential baseline");
}

static size_t parsePositiveInteger(const char * option, const char * value, size_t maximum)
{
	const std::string text(value);
	size_t parsed = 0;
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
	if(error != std::errc{} || end != text.data() + text.size() || parsed == 0 || parsed > maximum)
		throw std::invalid_argument(std::string(option) + " must be between 1 and " + std::to_string(maximum));
	return parsed;
}

static GameLibrary & initializeContentConcurrently(size_t threadCount)
{
	std::vector<GameLibrary *> libraries(threadCount, nullptr);
	std::vector<std::exception_ptr> errors(threadCount);
	std::atomic<size_t> ready{0};
	std::atomic<bool> start{false};
	std::vector<std::thread> workers;
	workers.reserve(threadCount);
	for(size_t index = 0; index < threadCount; ++index)
		workers.emplace_back([&, index]
		{
			ready.fetch_add(1, std::memory_order_release);
			while(!start.load(std::memory_order_acquire))
				std::this_thread::yield();
			try
			{
				libraries[index] = &initializeBattleGymContent();
			}
			catch(...)
			{
				errors[index] = std::current_exception();
			}
		});
	while(ready.load(std::memory_order_acquire) != threadCount)
		std::this_thread::yield();
	start.store(true, std::memory_order_release);
	for(auto & worker : workers)
		worker.join();
	for(const auto & error : errors)
		if(error)
			std::rethrow_exception(error);
	for(const auto * library : libraries)
		if(library != libraries.front())
			throw std::runtime_error("Concurrent VCMI content initialization returned different GameLibrary instances");
	std::cout << "content_initialization_threads=" << threadCount << " same_library=identical\n";
	return *libraries.front();
}
}

int main(int argc, char ** argv)
{
	try
	{
		for(int index = 1; index < argc; ++index)
		{
			const std::string option(argv[index]);
			if(option == "--help")
			{
				std::cout << "Usage: vcmi_175_battle_thread_spike [--workers N] [--decisions N] [--skip-script-audit]\n";
				return 0;
			}
			if(option == "--skip-script-audit")
			{
				scriptAuditEnabled = false;
				continue;
			}
			if((option == "--workers" || option == "--decisions") && index + 1 < argc)
			{
				const size_t maximum = option == "--workers"
					? std::numeric_limits<size_t>::max() : 1000000;
				const size_t value = parsePositiveInteger(option.c_str(), argv[++index], maximum);
				if(option == "--workers")
					workerCount = value;
				else
					decisionsPerWorker = mixedDecisionsPerWorker = static_cast<int>(value);
				continue;
			}
			throw std::invalid_argument("Unknown or incomplete option: " + option);
		}
		auto & library = initializeContentConcurrently(workerCount);
		const auto sequentialStart = std::chrono::steady_clock::now();
		const auto sequential = runBatch(library, false);
		const auto sequentialTime = std::chrono::steady_clock::now() - sequentialStart;
		requireIdentical(sequential);

		const auto parallelStart = std::chrono::steady_clock::now();
		const auto parallel = runBatch(library, true);
		const auto parallelTime = std::chrono::steady_clock::now() - parallelStart;
		requireIdentical(parallel);
		if(sequential.front().initialHash != parallel.front().initialHash
			|| sequential.front().finalHash != parallel.front().finalHash)
			throw std::runtime_error("Parallel VCMI batch diverged from the sequential deterministic baseline");

		const double sequentialSeconds = std::chrono::duration<double>(sequentialTime).count();
		const double parallelSeconds = std::chrono::duration<double>(parallelTime).count();
		const double decisions = static_cast<double>(workerCount * decisionsPerWorker);
		std::cout << "upstream=6901839ae9760dfcd1d5ff2c4aa4ef6968fee752 workers=" << workerCount
			<< " decisions_per_worker=" << decisionsPerWorker
			<< " sequential_decisions_per_second=" << decisions / sequentialSeconds
			<< " parallel_decisions_per_second=" << decisions / parallelSeconds
			<< " speedup=" << sequentialSeconds / parallelSeconds
			<< " same_seed_hashes=identical\n";

		const auto vectorSequentialStart = std::chrono::steady_clock::now();
		const auto vectorSequential = runVectorBatch(library, false);
		const auto vectorSequentialTime = std::chrono::steady_clock::now() - vectorSequentialStart;
		requireIdentical(vectorSequential);
		const auto vectorParallelStart = std::chrono::steady_clock::now();
		const auto vectorParallel = runVectorBatch(library, true);
		const auto vectorParallelTime = std::chrono::steady_clock::now() - vectorParallelStart;
		requireIdentical(vectorParallel);
		if(vectorSequential.front().initialHash != vectorParallel.front().initialHash
			|| vectorSequential.front().finalHash != vectorParallel.front().finalHash)
			throw std::runtime_error("Parallel vector API diverged from its sequential deterministic baseline");
		const double vectorSequentialSeconds = std::chrono::duration<double>(vectorSequentialTime).count();
		const double vectorParallelSeconds = std::chrono::duration<double>(vectorParallelTime).count();
		std::cout << "vector_lanes=" << workerCount << " decisions_per_lane=" << decisionsPerWorker
			<< " sequential_decisions_per_second=" << decisions / vectorSequentialSeconds
			<< " stepActionsParallel_decisions_per_second=" << decisions / vectorParallelSeconds
			<< " speedup=" << vectorSequentialSeconds / vectorParallelSeconds
			<< " same_seed_hashes=identical\n";

		const auto mixedStart = std::chrono::steady_clock::now();
		const auto mixedSequential = runMixedBatch(library, false);
		const auto mixedSequentialTime = std::chrono::steady_clock::now() - mixedStart;
		const auto mixedParallelStart = std::chrono::steady_clock::now();
		const auto mixedParallel = runMixedBatch(library, true);
		const auto mixedParallelTime = std::chrono::steady_clock::now() - mixedParallelStart;
		requireMixedMatch(mixedSequential, mixedParallel);
		const double mixedDecisions = static_cast<double>(workerCount * mixedDecisionsPerWorker);
		uint32_t aggregateActionTypeMask = 0;
		uint32_t aggregateEpisodeResets = 0;
		for(const auto & result : mixedSequential)
		{
			aggregateActionTypeMask |= result.actionTypeMask;
			aggregateEpisodeResets += result.episodeResets;
		}
		std::cout << "mixed_action_audit=passed decisions=" << mixedDecisions
			<< " sparse_army_slot_lane=3"
			<< " action_type_mask=" << aggregateActionTypeMask
			<< " episode_resets=" << aggregateEpisodeResets
			<< " sequential_decisions_per_second="
			<< mixedDecisions / std::chrono::duration<double>(mixedSequentialTime).count()
			<< " parallel_decisions_per_second="
			<< mixedDecisions / std::chrono::duration<double>(mixedParallelTime).count()
			<< " same_seed_per_lane=identical\n";

		const auto replayStart = std::chrono::steady_clock::now();
		const auto snapshotReplay = runSnapshotReplayAudit(library);
		const auto replayElapsed = std::chrono::steady_clock::now() - replayStart;
		std::cout << "snapshot_replay_audit=passed decisions=" << snapshotReplay.decisions
			<< " concurrent_lanes=" << workerCount
			<< " action_type_mask=" << snapshotReplay.actionTypeMask
			<< " episode_resets=" << snapshotReplay.episodeResets
			<< " decisions_per_second=" << snapshotReplay.decisions / std::chrono::duration<double>(replayElapsed).count()
			<< " parent_child_hashes_legal_actions_transitions=identical\n";
#if SCRIPTING_ENABLED
		if(scriptAuditEnabled)
		{
			runScriptStateSnapshotAudit(library);
			std::cout << "lua_snapshot_state_audit=passed persistent_DATA_scalar_nested_table_globals_and_deletion=restored"
				<< " shared_aliases_cycles_metatables=restored cyclic_DATA=fail_fast"
				<< " table_identity_and_anchored_function_keys=restored_cross_context_and_replay"
				<< " stable_api_proxy_refs=table_values_and_keys_rebound"
				<< " source_and_runtime_lua_closures=restored shared_upvalue_cells=preserved"
				<< " runtime_bytecode_preflight=accept_valid_reject_invalid"
				<< " unsupported_runtime_values=fail_fast"
				<< " top_level_closure_upvalues=restored"
				<< " changed_require_cache=restored_and_replayed"
				<< " observation_payload=matches_native_before_and_after_restore"
				<< " state_hash=includes_script_state"
				<< " event_bus_and_context=rebuilt erm_module=" << (library.scriptHandler->erm ? "loaded" : "disabled")
				<< " erm_translation=" << (library.scriptHandler->erm ? "passed" : "skipped") << '\n';
			std::cout << "lua_thread_audit=passed concurrent_context_creation_destruction=identical\n";
		}
#endif
		return 0;
	}
	catch(const std::exception & error)
	{
		std::cerr << "thread safety spike failed: " << error.what() << '\n';
		return 1;
	}
}
