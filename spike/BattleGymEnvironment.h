#pragma once

#include "BattleGymSession.h"
#include "BattleGymScenario.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

/// Native attack resolution emitted by VCMI. Exposed only as an optional
/// diagnostic trace so seeded combat branches can be audited and replayed.
struct BattleGymAttackTrace
{
	uint32_t attackerStack = 0;
	uint32_t flags = 0;
	int32_t spellID = -1;
	std::vector<std::pair<uint32_t, int64_t>> targetDamage;
	bool operator==(const BattleGymAttackTrace &) const = default;
};

/// Owns one independent VCMI game runtime. A factory creates a fresh runtime
/// for a scenario and seed; immutable game content can be shared by the factory.
class BattleGymRuntime
{
public:
	virtual ~BattleGymRuntime() = default;
	virtual CGameState & gameState() = 0;
	virtual CGameHandler & gameHandler() = 0;
	virtual GameRandomizer & randomizer() = 0;
	virtual BattleID battleID() const = 0;
	/// Fingerprint of the loaded rule/configuration content used by this runtime.
	/// Zero means that a custom runtime does not provide a content identity.
	virtual uint64_t contentCompatibilityFingerprint() const { return 0; }
	/// Optional diagnostic traces of native action, trigger, and attack packs.
	/// They are empty unless enabled by the runtime factory.
	virtual const std::vector<BattleAction> & actionTrace() const
	{
		static const std::vector<BattleAction> empty;
		return empty;
	}
	virtual const std::vector<uint32_t> & fearTriggerTrace() const
	{
		static const std::vector<uint32_t> empty;
		return empty;
	}
	virtual const std::vector<uint32_t> & moraleTriggerTrace() const
	{
		static const std::vector<uint32_t> empty;
		return empty;
	}
	virtual const std::vector<BattleGymAttackTrace> & attackTrace() const
	{
		static const std::vector<BattleGymAttackTrace> empty;
		return empty;
	}
};

/// Native C++ Gym owner. Its runtime factory captures the battle configuration,
/// while reset and clone always create independent CGameState/CGameHandler pairs.
class BattleGymEnvironment final
{
public:
	using RuntimeFactory = std::function<std::unique_ptr<BattleGymRuntime>(const BattleGymScenarioConfig & config, uint64_t seed)>;

	BattleGymEnvironment(RuntimeFactory runtimeFactory, BattleGymScenarioConfig scenarioConfig, uint64_t seed)
		: runtimeFactory(std::move(runtimeFactory)), scenarioConfigValue(std::move(scenarioConfig)), seedValue(seed),
		  runtimeValue(createRuntime(this->runtimeFactory, this->scenarioConfigValue, seedValue)),
		  sessionValue(createSession(*runtimeValue, this->scenarioConfigValue, seedValue))
	{
	}

	BattleGymEnvironment(RuntimeFactory runtimeFactory, uint64_t seed)
		: BattleGymEnvironment(std::move(runtimeFactory), BattleGymScenarioConfig::defaultFixture(), seed)
	{
	}

	BattleGymEnvironment(const BattleGymEnvironment &) = delete;
	BattleGymEnvironment & operator=(const BattleGymEnvironment &) = delete;

	BattleGymObservation reset()
	{
		return reset(seedValue);
	}

	BattleGymObservation reset(uint64_t seed)
	{
		return reset(scenarioConfigValue, seed);
	}

	BattleGymObservation reset(const BattleGymScenarioConfig & config, uint64_t seed)
	{
		BattleGymScenarioConfig nextConfig = config;
		auto nextRuntime = createRuntime(runtimeFactory, nextConfig, seed);
		auto nextSession = createSession(*nextRuntime, nextConfig, seed);
		auto nextObservation = nextSession->observation(false, false, false);
		sessionValue = std::move(nextSession);
		runtimeValue = std::move(nextRuntime);
		scenarioConfigValue = std::move(nextConfig);
		seedValue = seed;
		return nextObservation;
	}

	std::unique_ptr<BattleGymEnvironment> clone() const
	{
		auto result = std::make_unique<BattleGymEnvironment>(runtimeFactory, scenarioConfigValue, seedValue);
		result->restore(sessionValue->snapshot());
		return result;
	}

	BattleGymObservation observation(bool includeLosslessBonusData = false,
		bool includePersistentScriptState = false, bool includeBonusDetails = false,
		bool includeSharedBonusSourceGraph = false, bool includeDeterministicRngState = false) const
	{
		return sessionValue->observation(includeLosslessBonusData, includePersistentScriptState,
			includeBonusDetails, includeSharedBonusSourceGraph, includeDeterministicRngState);
	}
	std::vector<BattleAction> legalActions() const { return sessionValue->legalActions(); }
	BattleGymStepResult step(size_t actionIndex) { return sessionValue->step(actionIndex); }
	BattleGymStepResult step(const BattleAction & action) { return sessionValue->step(action); }
	BattleGymStepResult stepForward(size_t actionIndex) { return sessionValue->stepForward(actionIndex); }
	BattleGymStepResult stepForward(const BattleAction & action) { return sessionValue->stepForward(action); }
	BattleSnapshot snapshot(bool preserveLegalActions = false) const { return sessionValue->snapshot(preserveLegalActions); }
	void restore(const BattleSnapshot & value) { sessionValue->restore(value); }
	bool undo() { return sessionValue->undo(); }
	BattleGymStepResult status() const { return sessionValue->status(); }
	uint64_t stateHash() const { return sessionValue->stateHash(); }
	uint64_t seed() const { return seedValue; }
	const BattleGymScenarioConfig & scenarioConfig() const { return scenarioConfigValue; }

	BattleGymRuntime & runtime() { return *runtimeValue; }
	const BattleGymRuntime & runtime() const { return *runtimeValue; }
	BattleGymSession & session() { return *sessionValue; }
	const BattleGymSession & session() const { return *sessionValue; }

private:
	static std::unique_ptr<BattleGymRuntime> createRuntime(const RuntimeFactory & factory,
		const BattleGymScenarioConfig & config, uint64_t seed)
	{
		if(!factory)
			throw std::invalid_argument("BattleGymEnvironment requires a runtime factory");
		auto result = factory(config, seed);
		if(!result)
			throw std::runtime_error("BattleGymEnvironment runtime factory returned null");
		return result;
	}

	static std::unique_ptr<BattleGymSession> createSession(BattleGymRuntime & runtime,
		const BattleGymScenarioConfig & config, uint64_t seed)
	{
		const uint64_t scenarioFingerprint = config.compatibilityFingerprint(seed);
		const uint64_t contentFingerprint = runtime.contentCompatibilityFingerprint();
		uint64_t compatibilityFingerprint = scenarioFingerprint;
		if(contentFingerprint != 0)
		{
			compatibilityFingerprint = 14695981039346656037ull;
			for(const uint64_t value : {scenarioFingerprint, contentFingerprint})
				for(size_t byte = 0; byte < sizeof(value); ++byte)
				{
					compatibilityFingerprint ^= static_cast<uint8_t>(value >> (byte * 8));
					compatibilityFingerprint *= 1099511628211ull;
				}
		}
		return std::make_unique<BattleGymSession>(runtime.gameState(), runtime.gameHandler(), runtime.randomizer(),
			runtime.battleID(), seed, compatibilityFingerprint);
	}

	RuntimeFactory runtimeFactory;
	BattleGymScenarioConfig scenarioConfigValue;
	uint64_t seedValue;
	std::unique_ptr<BattleGymRuntime> runtimeValue;
	std::unique_ptr<BattleGymSession> sessionValue;
};
