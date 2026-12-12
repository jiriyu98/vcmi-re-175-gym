#pragma once

#include "BattleGymEnvironment.h"

#include "lib/GameLibrary.h"

struct BattleGymRuntimeOptions
{
	/// Keep the native tactics phase visible to the Gym. Benchmarks may skip it
	/// before timing regular-unit decisions.
	bool finishTacticsPhase = false;

	/// Adds an official BonusType fixture to the Harpy for exercising
	/// WALK_AND_CAST. This is for engine coverage; ordinary scenarios should
	/// express abilities through their loaded VCMI creature data.
	bool addAdjacentSpellcasterBonusForFixture = false;

	/// Adds weighted VCMI creature spells to the attacker's first stack to audit
	/// the native random spell selection contract.
	bool addWeightedSpellcasterBonusForFixture = false;

	/// Adds VCMI's random beneficial spell ability to the attacker's first stack
	/// for random genie target and rollback coverage.
	bool addRandomGenieSpellcasterBonusForFixture = false;

	/// Adds VCMI's LONG_WEAPON bonus to the attacker's first stack for target
	/// geometry coverage. Ordinary scenarios use loaded creature bonuses.
	bool addLongWeaponBonusForFixture = false;

	/// Adds the official 10% FEARFUL bonus to the attacker's first stack so the
	/// randomized automatic NO_ACTION branch can be audited.
	bool addFearfulBonusForFixture = false;

	/// Adds VCMI's spell-specific SPELL bonus to the attacking hero. This allows
	/// tests to exercise configured tiers of spells with no school. Spell ID and
	/// mastery must both be -1 (disabled), or a valid spell ID and mastery 0..3.
	int32_t spellMasterySpellIdForFixture = -1;
	int32_t spellMasteryLevelForFixture = -1;

	/// Retains VCMI's emitted action, trigger and attack packs for deterministic
	/// transition audits.
	bool recordActionTrace = false;
};

/// Initialize VCMI's process-wide content library once, using the normal VCMI
/// resource search paths, and return the shared immutable data catalog.
GameLibrary & initializeBattleGymContent();

/// Construct an independent CGameState/CGameHandler battle runtime from a
/// scenario, using generated headless map scaffolding only to satisfy VCMI's
/// native battle setup callbacks. The caller owns and initializes GameLibrary.
std::unique_ptr<BattleGymRuntime> createBattleGymRuntime(GameLibrary & library,
	const BattleGymScenarioConfig & config, uint64_t seed,
	BattleGymRuntimeOptions options = {});

/// Build the factory expected by BattleGymEnvironment and vector environments.
/// The immutable content library must outlive every runtime created by it.
inline BattleGymEnvironment::RuntimeFactory makeBattleGymRuntimeFactory(GameLibrary & library,
	BattleGymRuntimeOptions options = {})
{
	return [&library, options](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed, options);
	};
}
