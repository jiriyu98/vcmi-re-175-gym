#include "StdInc.h"

#include "lib/GameLibrary.h"
#include "lib/GameSettings.h"
#include "lib/BattleFieldHandler.h"
#include "lib/entities/artifact/CArtHandler.h"
#include "lib/entities/hero/CHeroHandler.h"
#include "lib/CSkillHandler.h"
#include "lib/ObstacleHandler.h"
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
#include "lib/battle/CObstacleInstance.h"
#include "lib/entities/faction/CTownHandler.h"
#include "lib/entities/faction/CTown.h"
#include "lib/networkPacks/BattleChanges.h"
#include "lib/CStack.h"
#include "lib/CPlayerState.h"
#include "lib/bonuses/Bonus.h"
#include "lib/bonuses/Limiters.h"
#include "lib/bonuses/Updaters.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/mapObjects/army/CArmedInstance.h"
#include "lib/LoadProgress.h"
#include "server/CGameHandler.h"
#include "server/IGameServer.h"
#include "server/battles/BattleProcessor.h"
#include "BattleSnapshot.h"
#include "BattleGymSession.h"
#include "BattleGymEnvironment.h"
#include "BattleGymVectorEnvironment.h"
#include "BattleGymRuntime.h"

#include <array>
#include <chrono>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <set>
#include <tuple>

class BattleGymFingerprintOverrideRuntime final : public BattleGymRuntime
{
public:
	BattleGymFingerprintOverrideRuntime(std::unique_ptr<BattleGymRuntime> runtime, uint64_t fingerprint)
		: runtime(std::move(runtime)), fingerprint(fingerprint)
	{
	}

	CGameState & gameState() override { return runtime->gameState(); }
	CGameHandler & gameHandler() override { return runtime->gameHandler(); }
	GameRandomizer & randomizer() override { return runtime->randomizer(); }
	BattleID battleID() const override { return runtime->battleID(); }
	uint64_t contentCompatibilityFingerprint() const override { return fingerprint; }
	const std::vector<BattleAction> & actionTrace() const override { return runtime->actionTrace(); }
	const std::vector<uint32_t> & fearTriggerTrace() const override { return runtime->fearTriggerTrace(); }
	const std::vector<uint32_t> & moraleTriggerTrace() const override { return runtime->moraleTriggerTrace(); }
	const std::vector<BattleGymAttackTrace> & attackTrace() const override { return runtime->attackTrace(); }

private:
	std::unique_ptr<BattleGymRuntime> runtime;
	uint64_t fingerprint;
};

static std::vector<std::byte> serializeBattleResult(CGameHandler & handler, BattleID battleID)
{
	for(const auto & query : handler.queries->allQueries())
	{
		auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
		if(!battleQuery || battleQuery->battleID != battleID || !battleQuery->result)
			continue;

		SnapshotBytes bytes;
		BinarySerializer serializer(&bytes);
		serializer.version = ESerializationVersion::CURRENT;
		serializer & *battleQuery->result;
		return std::move(bytes.data);
	}
	throw std::runtime_error("VCMI has not produced a battle result for the terminal branch");
}

static std::vector<std::byte> serializeBattleActions(const std::vector<BattleAction> & actions)
{
	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	uint32_t actionCount = static_cast<uint32_t>(actions.size());
	serializer & actionCount;
	for(auto action : actions)
		serializer & action;
	return std::move(bytes.data);
}

static void auditDenseSnapshotPointerGuard()
{
	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	std::shared_ptr<Bonus> source = std::make_shared<Bonus>();
	serializer & source;

	SnapshotReader reader(bytes.data);
	BinaryDeserializer deserializer(&reader);
	deserializer.version = ESerializationVersion::CURRENT;
	deserializer.enableDensePointerLookup(0);
	std::shared_ptr<Bonus> restored;
	bool rejected = false;
	try
	{
		deserializer & restored;
	}
	catch(const std::runtime_error &)
	{
		rejected = true;
	}
	if(!rejected)
		throw std::runtime_error("Dense snapshot pointer lookup accepted an ID outside its payload bound");
}

static void auditAutomaticBadMoraleReplay(GameLibrary & library)
{
	const Creature * skeleton = nullptr;
	const Creature * moraleSensitiveCreature = nullptr;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(!creature || creature->getModScope() != "core" || creature->getBaseHitPoints() <= 0
			|| creature->getFightValue() <= 0)
			return;
		const auto * nativeCreature = dynamic_cast<const CCreature *>(creature);
		if(!nativeCreature)
			return;
		if(creature->getId().getNum() == CreatureID::SKELETON)
			skeleton = creature;
		if(!moraleSensitiveCreature && !nativeCreature->hasBonusOfType(BonusType::UNDEAD)
			&& !nativeCreature->hasBonusOfType(BonusType::NON_LIVING)
			&& !nativeCreature->hasBonusOfType(BonusType::MECHANICAL))
			moraleSensitiveCreature = creature;
	});
	if(!skeleton || !moraleSensitiveCreature)
		throw std::runtime_error("Pinned core catalog lacks the undead and morale-sensitive creatures for BAD_MORALE audit");

	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{skeleton->getId().getNum(), 2},
		{moraleSensitiveCreature->getId().getNum(), 2}};
	scenario.defender.army = {{moraleSensitiveCreature->getId().getNum(), 2}};
	scenario.attacker.hero.included = false;
	scenario.defender.hero.included = false;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xBAD175);
	const auto * initialBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!initialBattle)
		throw std::runtime_error("VCMI did not retain the BAD_MORALE audit battle");
	const auto living = std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[&](const auto & stack)
		{
			return stack->unitSide() == BattleSide::ATTACKER
				&& stack->unitType()->getId().getNum() == moraleSensitiveCreature->getId().getNum();
		});
	const auto * livingStack = living != initialBattle->stacks.end() ? living->get() : nullptr;
	if(!livingStack || livingStack->moraleVal() >= 0)
		throw std::runtime_error("Mixed undead core army did not give its living stack negative VCMI morale");

	for(size_t decision = 0; decision < 512; ++decision)
	{
		const auto observation = environment.observation();
		const auto actions = environment.legalActions();
		const auto defend = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND && action.stackNumber == observation.activeStackId;
		});
		if(defend == actions.end())
			throw std::runtime_error("BAD_MORALE audit could not find the current stack's native DEFEND action");
		const BattleAction action = *defend;
		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected a DEFEND action in BAD_MORALE audit");
		const uint64_t childHash = environment.stateHash();
		const auto & firstTrace = environment.runtime().actionTrace();
		if(firstTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during BAD_MORALE audit");
		std::vector<BattleAction> firstBranchTrace(firstTrace.begin() + traceBefore, firstTrace.end());
		const auto badMorale = std::find_if(firstBranchTrace.begin(), firstBranchTrace.end(), [](const BattleAction & emitted)
		{
			return emitted.actionType == EActionType::BAD_MORALE;
		});
		if(badMorale == firstBranchTrace.end())
			continue;
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * penalizedStack = battle ? battle->battleGetStackByID(badMorale->stackNumber) : nullptr;
		if(!penalizedStack || penalizedStack->unitType()->getId().getNum() != moraleSensitiveCreature->getId().getNum()
			|| penalizedStack->moraleVal() >= 0)
			throw std::runtime_error("VCMI emitted BAD_MORALE for a stack without negative morale in the audit fixture");

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the native BAD_MORALE transition");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-BAD_MORALE snapshot changed its parent state");
		const auto replayTraceStart = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("BAD_MORALE branch replay diverged after restoring native RNG state");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during BAD_MORALE replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(firstBranchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("BAD_MORALE native action trace differed after snapshot restore");
		std::cout << "automatic_bad_morale=emitted_and_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << badMorale->stackNumber
			<< " native_actions=" << firstBranchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	throw std::runtime_error("Seeded BAD_MORALE audit did not observe the native automatic action in 512 decisions");
}

static void auditAutomaticGoodMoraleReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{0, 100, 0}};
	scenario.defender.army = {{0, 100, 0}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::LEADERSHIP), 3}};
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = 0;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 1);
	const auto * initialBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto moraleStackPosition = initialBattle ? std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[](const auto & stack)
		{
			return stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(0);
		}) : std::vector<std::unique_ptr<CStack>>::const_iterator{};
	if(!initialBattle || moraleStackPosition == initialBattle->stacks.end())
		throw std::runtime_error("Good Morale fixture did not create its Leadership stack");
	const uint32_t stackID = (*moraleStackPosition)->unitId();
	if((*moraleStackPosition)->moraleVal() <= 0 || (*moraleStackPosition)->hadMorale)
		throw std::runtime_error("Leadership III did not give the initial stack positive unused morale");
	const auto actions = environment.legalActions();
	const auto actionPosition = std::find_if(actions.begin(), actions.end(), [stackID](const BattleAction & action)
	{
		return action.stackNumber == stackID && action.actionType == EActionType::WALK;
	});
	if(actionPosition == actions.end())
		throw std::runtime_error("Good Morale fixture did not offer a legal stack movement action");
	const BattleAction action = *actionPosition;
	const BattleSnapshot parent = environment.snapshot();
	const uint64_t parentHash = environment.stateHash();
	const size_t actionTraceStart = environment.runtime().actionTrace().size();
	const size_t moraleTraceStart = environment.runtime().moraleTriggerTrace().size();
	if(!environment.step(action).accepted)
		throw std::runtime_error("VCMI rejected the Leadership stack's legal WALK action");
	const uint64_t childHash = environment.stateHash();
	const auto & actionTrace = environment.runtime().actionTrace();
	const auto & moraleTrace = environment.runtime().moraleTriggerTrace();
	if(actionTrace.size() <= actionTraceStart || moraleTrace.size() != moraleTraceStart + 1
		|| moraleTrace.back() != stackID)
		throw std::runtime_error("Pinned Good Morale roll did not emit its native MORALE trigger for the acting stack");
	const auto * childBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto * moraleStack = childBattle ? childBattle->battleGetStackByID(stackID) : nullptr;
	if(!moraleStack || !moraleStack->hadMorale || !childBattle->battleActiveUnit()
		|| childBattle->battleActiveUnit()->unitId() != stackID)
		throw std::runtime_error("Good Morale did not grant the same VCMI stack its extra turn");
	const std::vector<BattleAction> branchTrace(actionTrace.begin() + actionTraceStart, actionTrace.end());

	if(!environment.undo() || environment.stateHash() != parentHash)
		throw std::runtime_error("Undo failed to roll back the native Good Morale trigger and extra turn");
	environment.restore(parent);
	if(environment.stateHash() != parentHash)
		throw std::runtime_error("Restoring the pre-morale snapshot changed its parent state");
	const size_t replayActionStart = environment.runtime().actionTrace().size();
	const size_t replayMoraleStart = environment.runtime().moraleTriggerTrace().size();
	if(!environment.step(action).accepted || environment.stateHash() != childHash)
		throw std::runtime_error("Native Good Morale action diverged after snapshot restore");
	const auto & replayActionTrace = environment.runtime().actionTrace();
	const auto & replayMoraleTrace = environment.runtime().moraleTriggerTrace();
	if(replayActionTrace.size() < replayActionStart || replayMoraleTrace.size() != replayMoraleStart + 1
		|| replayMoraleTrace.back() != stackID)
		throw std::runtime_error("Good Morale trigger trace diverged after snapshot restore");
	const std::vector<BattleAction> replayBranchTrace(replayActionTrace.begin() + replayActionStart,
		replayActionTrace.end());
	if(serializeBattleActions(branchTrace) != serializeBattleActions(replayBranchTrace))
		throw std::runtime_error("Good Morale native action trace differed after snapshot restore");
	std::cout << "automatic_good_morale=extra_turn_replayed seed=" << environment.seed()
		<< " decision=0 stack=" << stackID << " native_trigger=morale"
		<< " native_actions=" << branchTrace.size() << " state_hash=" << childHash << '\n';
}

static void auditAttackFlagReplay(GameLibrary & library, BattleGymScenarioConfig scenario,
	const Creature & attackerCreature, uint32_t expectedFlag, const std::string & label,
	bool requirePositiveLuck, bool allowCounterAttack = false,
	BattleSide watchedSide = BattleSide::ATTACKER, bool finishTacticsPhase = true,
	int32_t expectedSpellID = -1)
{
	BattleGymRuntimeOptions options{.finishTacticsPhase = finishTacticsPhase, .recordActionTrace = true};
	BattleGymEnvironment::RuntimeFactory factory = [&library, options](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed, options);
	};
	uint64_t matchingAttacks = 0;
	uint64_t allAttackPacks = 0;
	uint64_t attackerAttackPacks = 0;
	uint32_t observedAttackFlags = 0;
	for(uint64_t seed = 1; seed <= 128; ++seed)
	{
		BattleGymEnvironment environment(factory, scenario, seed);
		auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto stackPosition = battle ? std::find_if(battle->stacks.begin(), battle->stacks.end(),
			[watchedSide](const auto & stack)
			{
				return stack->unitSide() == watchedSide && stack->unitSlot() == SlotID(0);
			}) : std::vector<std::unique_ptr<CStack>>::iterator{};
		if(!battle || stackPosition == battle->stacks.end())
			throw std::runtime_error(label + " fixture did not create its attacker stack");
		if((*stackPosition)->unitType()->getId().getNum() != attackerCreature.getId().getNum())
			throw std::runtime_error(label + " fixture created a different native attacker creature");
		const uint32_t attackerStackID = (*stackPosition)->unitId();
		if(requirePositiveLuck && (*stackPosition)->luckVal() <= 0)
			throw std::runtime_error("Expert Luck did not give the native attacker stack positive luck");
		if(expectedFlag == BattleAttack::DEATH_BLOW
			&& (*stackPosition)->valOfBonuses(BonusType::DOUBLE_DAMAGE_CHANCE) != 20)
			throw std::runtime_error("Pinned Dread Knight stack lost its native 20% DOUBLE_DAMAGE_CHANCE bonus");
		if(expectedFlag == BattleAttack::BALLISTA_DOUBLE_DMG
			&& (*stackPosition)->valOfBonuses(BonusType::BONUS_DAMAGE_CHANCE) != 100)
			throw std::runtime_error("Pinned Artillery fixture did not give Ballista guaranteed native double damage");
		if(expectedFlag == BattleAttack::LIFE_DRAIN
			&& (*stackPosition)->valOfBonuses(BonusType::LIFE_DRAIN) <= 0)
			throw std::runtime_error("Pinned Life Drain fixture lost its native creature bonus");
		if(expectedFlag == BattleAttack::SPELL_LIKE
			&& !(*stackPosition)->hasBonusOfType(BonusType::SPELL_LIKE_ATTACK))
			throw std::runtime_error("Pinned spell-like attack fixture lost its native creature bonus");
		if(expectedFlag == BattleAttack::SPELL_LIKE && seed == 1)
		{
			const CStack * stack = stackPosition->get();
			const auto * immutableSettings = dynamic_cast<const GameSettings *>(library.engineSettings());
			if(!immutableSettings)
				throw std::runtime_error("The pinned runtime is not using the official GameSettings implementation");
			auto * mutableSettings = const_cast<GameSettings *>(immutableSettings);
			const JsonNode officialSettings = immutableSettings->getFullConfig();
			struct RestoreGameSettings
			{
				GameSettings & settings;
				JsonNode original;
				~RestoreGameSettings()
				{
					settings.loadBase(original);
				}
			} restoreSettings{*mutableSettings, officialSettings};

			auto verifyTargetsAndTime = [&](bool canTargetEmptyHex)
			{
				const bool nativeTargetCheck = battle->battleCanTargetEmptyHex(stack);
				if(nativeTargetCheck != canTargetEmptyHex)
					throw std::runtime_error("Area-shot fixture setting did not reach VCMI's native target check");
				for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				{
					const BattleHex target(hex);
					if(battle->battleCanShoot(stack, target)
						!= battle->battleCanShoot(stack, target, canTargetEmptyHex))
						throw std::runtime_error("Cached area-shot eligibility changed VCMI's native target decision at hex "
							+ std::to_string(hex));
				}

				volatile uint64_t acceptedTargets = 0;
				auto timeTargets = [&](bool useCachedEligibility)
				{
					const auto start = std::chrono::steady_clock::now();
					for(int repetition = 0; repetition < 16; ++repetition)
						for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
							acceptedTargets += useCachedEligibility
								? battle->battleCanShoot(stack, BattleHex(hex), canTargetEmptyHex)
								: battle->battleCanShoot(stack, BattleHex(hex));
					return std::chrono::duration<double, std::micro>(
						std::chrono::steady_clock::now() - start).count();
				};
				const double referenceMicroseconds = timeTargets(false);
				const double cachedMicroseconds = timeTargets(true);
				std::cout << "area_shot_target_profile=official_acceptance_equal"
					<< " empty_hex_targets=" << canTargetEmptyHex
					<< " reference_us=" << referenceMicroseconds
					<< " cached_eligibility_us=" << cachedMicroseconds
					<< " samples=" << 16 * GameConstants::BFIELD_SIZE
					<< " accepted=" << acceptedTargets << '\n';
			};

			const uint64_t originalStateHash = environment.stateHash();
			const auto originalBattleSnapshot = environment.snapshot();
			verifyTargetsAndTime(false);
			auto enabledAreaShotSettings = officialSettings;
			enabledAreaShotSettings["combat"]["areaShotCanTargetEmptyHex"] = JsonNode(true);
			mutableSettings->loadBase(enabledAreaShotSettings);
			verifyTargetsAndTime(true);
			if(!battle->battleActiveUnit() || battle->battleActiveUnit()->unitId() != stack->unitId())
				throw std::runtime_error("Magog must be active to verify its Gym area-shot candidate list");
			const auto nativeActions = environment.legalActions();
			std::set<int> nativeTargets;
			for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				if(battle->battleCanShoot(stack, BattleHex(hex), true))
					nativeTargets.insert(hex);
			std::set<int> gymTargets;
			for(const auto & action : nativeActions)
				if(action.actionType == EActionType::SHOOT && action.stackNumber == stack->unitId()
					&& !action.target.empty())
					gymTargets.insert(action.target.front().hexValue.toInt());
			int emptyGymTargets = 0;
			for(const int target : gymTargets)
			{
				if(!nativeTargets.contains(target))
					throw std::runtime_error("Gym emitted a Magog SHOOT target rejected by VCMI's native callback");
				if(!battle->battleGetStackByPos(BattleHex(static_cast<si16>(target)), true))
					++emptyGymTargets;
			}
			if(emptyGymTargets == 0)
				throw std::runtime_error("Native area-shot setting did not produce any empty-hex Gym SHOOT targets");
			std::cout << "area_shot_gym_targets=native_accepted count=" << gymTargets.size()
				<< " empty=" << emptyGymTargets << '\n';
			mutableSettings->loadBase(officialSettings);
			environment.restore(originalBattleSnapshot);
			if(environment.stateHash() != originalStateHash)
				throw std::runtime_error("Area-shot settings audit changed the fixture's restored battle state");
		}

		for(int decision = 0; decision < 256; ++decision)
		{
			battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			if(!battle || battle->stacks.empty())
				break;
			const auto * active = battle->battleActiveUnit();
			const auto * activeStack = active ? battle->battleGetStackByID(active->unitId()) : nullptr;
			if(!activeStack)
			{
				if(finishTacticsPhase)
					break;
				const auto tacticActions = environment.legalActions();
				const auto endTactics = std::find_if(tacticActions.begin(), tacticActions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::END_TACTIC_PHASE;
				});
				if(endTactics == tacticActions.end())
					break;
				if(!environment.step(*endTactics).accepted)
					throw std::runtime_error("VCMI rejected END_TACTIC_PHASE while searching for " + label);
				continue;
			}
			const auto actions = environment.legalActions();
			if(actions.empty())
				break;

			const BattleAction * selected = nullptr;
			for(const auto & action : actions)
				if(action.stackNumber == activeStack->unitId()
					&& (action.actionType == EActionType::SHOOT || action.actionType == EActionType::WALK_AND_ATTACK))
				{
					selected = &action;
					break;
				}
			if(!selected)
			{
				const CStack * targetStack = nullptr;
				uint16_t targetDistance = std::numeric_limits<uint16_t>::max();
				for(const auto & candidate : battle->stacks)
					if(candidate->alive() && candidate->unitSide() != activeStack->unitSide())
					{
						const uint16_t distance = BattleHex::getDistance(activeStack->getPosition(), candidate->getPosition());
						if(distance < targetDistance)
						{
							targetStack = candidate.get();
							targetDistance = distance;
						}
					}
				uint16_t bestWalkDistance = targetDistance;
				for(const auto & action : actions)
					if(action.stackNumber == activeStack->unitId()
						&& action.actionType == EActionType::WALK && !action.target.empty() && targetStack)
					{
						const uint16_t distance = BattleHex::getDistance(action.target.front().hexValue,
							targetStack->getPosition());
						if(distance < bestWalkDistance)
						{
							selected = &action;
							bestWalkDistance = distance;
						}
					}
			}
			if(!selected)
			{
				const auto defend = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
				{
					return action.stackNumber == activeStack->unitId() && action.actionType == EActionType::DEFEND;
				});
				if(defend != actions.end())
					selected = &*defend;
			}
			if(!selected)
				throw std::runtime_error(label + " fixture could not select a native action for its active stack");

			const BattleAction action = *selected;
			const BattleSnapshot parent = environment.snapshot();
			const uint64_t parentHash = environment.stateHash();
			const size_t attackTraceStart = environment.runtime().attackTrace().size();
			if(!environment.step(action).accepted)
				throw std::runtime_error("VCMI rejected a legal action while searching for " + label);
			const auto & attacks = environment.runtime().attackTrace();
			if(attacks.size() <= attackTraceStart)
				continue;
			const std::vector<BattleGymAttackTrace> branchTrace(attacks.begin() + attackTraceStart, attacks.end());
			allAttackPacks += branchTrace.size();
			for(const auto & attack : branchTrace)
				if(attack.attackerStack == attackerStackID)
				{
					++attackerAttackPacks;
					observedAttackFlags |= attack.flags;
					if((attack.flags & BattleAttack::COUNTER) == 0)
						++matchingAttacks;
				}
			const auto triggeredAttack = std::find_if(branchTrace.begin(), branchTrace.end(),
				[attackerStackID, expectedFlag, allowCounterAttack](const auto & attack)
				{
					return attack.attackerStack == attackerStackID && (attack.flags & expectedFlag) != 0
						&& (allowCounterAttack || (attack.flags & BattleAttack::COUNTER) == 0);
				});
			if(triggeredAttack == branchTrace.end())
				continue;
			if(triggeredAttack->targetDamage.empty()
				|| std::none_of(triggeredAttack->targetDamage.begin(), triggeredAttack->targetDamage.end(),
					[](const auto & target) { return target.second > 0; }))
				throw std::runtime_error("VCMI emitted " + label + " without positive native target damage");
			if(expectedSpellID >= 0 && triggeredAttack->spellID != expectedSpellID)
				throw std::runtime_error("VCMI emitted " + label + " with a different native attack spell ID");
			const uint64_t childHash = environment.stateHash();
			if(!environment.undo() || environment.stateHash() != parentHash)
				throw std::runtime_error("Undo failed to roll back " + label);
			environment.restore(parent);
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Restoring the pre-" + label + " snapshot changed its parent state");
			const size_t replayTraceStart = environment.runtime().attackTrace().size();
			if(!environment.step(action).accepted || environment.stateHash() != childHash)
				throw std::runtime_error(label + " damage branch diverged after snapshot restore");
			const auto & replayAttacks = environment.runtime().attackTrace();
			if(replayAttacks.size() < replayTraceStart)
				throw std::runtime_error("Native attack trace shrank during " + label + " replay");
			const std::vector<BattleGymAttackTrace> replayTrace(replayAttacks.begin() + replayTraceStart,
				replayAttacks.end());
			if(branchTrace != replayTrace)
				throw std::runtime_error(label + " attack flags or damage results differed after snapshot restore");
			std::cout << label << "=attack_replayed seed=" << environment.seed()
				<< " decision=" << decision << " attacker=" << attackerStackID
				<< " flags=" << triggeredAttack->flags << " spell_id=" << triggeredAttack->spellID
				<< " targets=" << triggeredAttack->targetDamage.size()
				<< " state_hash=" << childHash << '\n';
			return;
		}
	}
	throw std::runtime_error("Seeded " + label + " audit did not observe its native attack in 128 seeds (attacks="
		+ std::to_string(matchingAttacks) + ", attacker_packs=" + std::to_string(attackerAttackPacks)
		+ ", all_packs=" + std::to_string(allAttackPacks) + ", flags=" + std::to_string(observedAttackFlags) + ")");
}

static const Creature * findCoreCreature(GameLibrary & library, const std::string & jsonKey)
{
	const Creature * result = nullptr;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(creature && creature->getModScope() == "core" && creature->getJsonKey() == "core:" + jsonKey)
			result = creature;
	});
	return result;
}

static int32_t findCoreBattlefield(GameLibrary & library, const std::string & jsonKey)
{
	int32_t result = -1;
	library.battlefields()->forEach([&](const auto * battlefield, bool &)
	{
		if(battlefield && battlefield->getModScope() == "core"
			&& battlefield->getJsonKey() == "core:" + jsonKey)
			result = battlefield->getId().getNum();
	});
	if(result < 0)
		throw std::runtime_error("Pinned core battlefield catalog is missing " + jsonKey);
	return result;
}

static void auditAttackLuckReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{0, 100, 0}};
	scenario.defender.army = {{0, 100, 0}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::LUCK), 3}};
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = findCoreBattlefield(library, "grass_hills");
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	const Creature * attacker = findCoreCreature(library, "pikeman");
	if(!attacker)
		throw std::runtime_error("Pinned core creature catalog is missing Pikeman for the Luck audit");
	auditAttackFlagReplay(library, std::move(scenario), *attacker, BattleAttack::LUCKY,
		"attack_good_luck", true);
}

static void auditDeathBlowReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{0, 100, 0}};
	scenario.defender.army = {{0, 100, 0}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = 0;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	const Creature * attacker = findCoreCreature(library, "dreadKnight");
	if(!attacker)
		throw std::runtime_error("Pinned core creature catalog is missing Dread Knight for the Death Blow audit");
	scenario.attacker.army.front().creatureId = attacker->getId().getNum();
	auditAttackFlagReplay(library, std::move(scenario), *attacker, BattleAttack::DEATH_BLOW,
		"attack_death_blow", false, true);
}

static void auditBallistaDoubleDamageReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	const Creature * pikeman = findCoreCreature(library, "pikeman");
	const Creature * archer = findCoreCreature(library, "archer");
	if(!pikeman || !archer)
		throw std::runtime_error("Pinned core creature catalog is missing Pikeman or Archer for the Artillery audit");
	scenario.attacker.army = {{0, 1, 0}, {pikeman->getId().getNum(), 10, 1}};
	scenario.defender.army = {{0, 100, 0}, {archer->getId().getNum(), 10, 1}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::ARTILLERY), 3}};
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = 0;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	const Creature * ballista = findCoreCreature(library, "ballista");
	if(!ballista)
		throw std::runtime_error("Pinned core creature catalog is missing Ballista for the Artillery audit");
	scenario.attacker.army.front().creatureId = ballista->getId().getNum();
	auditAttackFlagReplay(library, std::move(scenario), *ballista, BattleAttack::BALLISTA_DOUBLE_DMG,
		"attack_ballista_double_damage", false, false, BattleSide::ATTACKER, false);
}

static void auditLifeDrainReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	const Creature * pikeman = findCoreCreature(library, "pikeman");
	const Creature * archer = findCoreCreature(library, "archer");
	const Creature * vampireLord = findCoreCreature(library, "vampireLord");
	if(!pikeman || !archer || !vampireLord)
		throw std::runtime_error("Pinned core creature catalog is missing Pikeman, Archer or Vampire Lord for Life Drain");
	scenario.attacker.army = {{pikeman->getId().getNum(), 1, 0}, {archer->getId().getNum(), 1, 1}};
	scenario.defender.army = {{vampireLord->getId().getNum(), 10, 0}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = 0;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	auditAttackFlagReplay(library, std::move(scenario), *vampireLord, BattleAttack::LIFE_DRAIN,
		"attack_life_drain", false, true, BattleSide::DEFENDER);
}

static void auditSpellLikeAttackReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario;
	const Creature * magog = findCoreCreature(library, "magog");
	const Creature * pikeman = findCoreCreature(library, "pikeman");
	const Creature * archer = findCoreCreature(library, "archer");
	int32_t fireballAbilityID = -1;
	for(const auto & spell : library.spellh->objects)
		if(spell && spell->getModScope() == "core" && spell->getJsonKey() == "core:fireballAbility")
			fireballAbilityID = spell->getId().getNum();
	if(!magog || !pikeman || !archer || fireballAbilityID < 0)
		throw std::runtime_error("Pinned core catalog is missing Magog, Fireball Ability or target creatures");
	scenario.attacker.army = {{magog->getId().getNum(), 10, 0}, {pikeman->getId().getNum(), 10, 1}};
	scenario.defender.army = {{pikeman->getId().getNum(), 100, 0}, {archer->getId().getNum(), 10, 1}};
	scenario.attacker.hero.tacticsSkill = 0;
	scenario.defender.hero.tacticsSkill = 0;
	scenario.attacker.resources.fill(1000);
	scenario.defender.resources.fill(1000);
	scenario.battlefieldId = 0;
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	auditAttackFlagReplay(library, std::move(scenario), *magog, BattleAttack::SPELL_LIKE,
		"attack_spell_like", false, false, BattleSide::ATTACKER, true, fireballAbilityID);
}

static void auditAutomaticFearSkipReplay(GameLibrary & library)
{
	const Creature * fearfulCreature = nullptr;
	const Creature * opposingCreature = nullptr;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(!creature || creature->getModScope() != "core" || creature->getBaseHitPoints() <= 0
			|| creature->getFightValue() <= 0)
			return;
		const auto * nativeCreature = dynamic_cast<const CCreature *>(creature);
		if(!nativeCreature)
			return;
		if(!fearfulCreature && !nativeCreature->hasBonusOfType(BonusType::UNDEAD)
			&& !nativeCreature->hasBonusOfType(BonusType::NON_LIVING)
			&& !nativeCreature->hasBonusOfType(BonusType::MECHANICAL))
			fearfulCreature = creature;
		if(!opposingCreature && creature->getId().getNum() != (fearfulCreature ? fearfulCreature->getId().getNum() : -1)
			&& !nativeCreature->hasBonusOfType(BonusType::UNDEAD)
			&& !nativeCreature->hasBonusOfType(BonusType::NON_LIVING)
			&& !nativeCreature->hasBonusOfType(BonusType::MECHANICAL))
			opposingCreature = creature;
	});
	if(!fearfulCreature || !opposingCreature)
		throw std::runtime_error("Pinned core catalog lacks two living creatures for the FEARFUL audit fixture");

	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{fearfulCreature->getId().getNum(), 2}};
	scenario.defender.army = {{opposingCreature->getId().getNum(), 2}};
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = false, .addFearfulBonusForFixture = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xFEA2175);
	for(size_t decision = 0; decision < 512; ++decision)
	{
		const auto observation = environment.observation();
		const auto actions = environment.legalActions();
		auto selected = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::END_TACTIC_PHASE;
		});
		if(selected == actions.end())
			selected = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND && action.stackNumber == observation.activeStackId;
		});
		if(selected == actions.end())
			throw std::runtime_error("Fear audit could not find an END_TACTIC_PHASE or active-stack DEFEND action");
		const BattleAction action = *selected;
		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		const size_t fearTraceBefore = environment.runtime().fearTriggerTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected an action in Fear audit");
		const uint64_t childHash = environment.stateHash();
		const auto & firstTrace = environment.runtime().actionTrace();
		if(firstTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during Fear audit");
		std::vector<BattleAction> firstBranchTrace(firstTrace.begin() + traceBefore, firstTrace.end());
		const auto & firstFearTrace = environment.runtime().fearTriggerTrace();
		if(firstFearTrace.size() < fearTraceBefore)
			throw std::runtime_error("Fear-trigger trace shrank during Fear audit");
		const std::vector<uint32_t> firstBranchFearTrace(firstFearTrace.begin() + fearTraceBefore, firstFearTrace.end());
		if(firstBranchFearTrace.empty())
			continue;
		const auto skipped = std::find_if(firstBranchTrace.begin(), firstBranchTrace.end(), [&](const BattleAction & emitted)
		{
			return emitted.actionType == EActionType::NO_ACTION
				&& std::find(firstBranchFearTrace.begin(), firstBranchFearTrace.end(), emitted.stackNumber)
					!= firstBranchFearTrace.end();
		});
		if(skipped == firstBranchTrace.end())
			continue;
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * fearfulStack = battle ? battle->battleGetStackByID(skipped->stackNumber) : nullptr;
		if(!fearfulStack || fearfulStack->unitType()->getId().getNum() != fearfulCreature->getId().getNum()
			|| fearfulStack->valOfBonuses(BonusType::FEARFUL) < 10)
			throw std::runtime_error("VCMI emitted NO_ACTION for stack=" + std::to_string(skipped->stackNumber)
				+ " creature=" + (fearfulStack ? std::to_string(fearfulStack->unitType()->getId().getNum()) : "missing")
				+ " fearfulChance=" + (fearfulStack ? std::to_string(fearfulStack->valOfBonuses(BonusType::FEARFUL)) : "missing")
				+ " expectedCreature=" + std::to_string(fearfulCreature->getId().getNum()));

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the native Fear-triggered NO_ACTION transition");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-Fear snapshot changed its parent state");
		const auto replayTraceStart = environment.runtime().actionTrace().size();
		const auto replayFearTraceStart = environment.runtime().fearTriggerTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("Fear-triggered NO_ACTION replay diverged after restoring native RNG state");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during Fear replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(firstBranchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("Fear-triggered native action trace differed after snapshot restore");
		const auto & replayFearTrace = environment.runtime().fearTriggerTrace();
		if(replayFearTrace.size() < replayFearTraceStart
			|| replayFearTrace.size() - replayFearTraceStart != firstBranchFearTrace.size()
			|| !std::equal(firstBranchFearTrace.begin(), firstBranchFearTrace.end(),
				replayFearTrace.begin() + replayFearTraceStart))
			throw std::runtime_error("Native FEARFUL trigger trace differed after snapshot restore");
		std::cout << "automatic_fear_no_action=emitted_and_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << skipped->stackNumber
			<< " native_actions=" << firstBranchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	throw std::runtime_error("Seeded Fear audit did not observe the native automatic NO_ACTION in 512 decisions");
}

static void auditAutomaticBerserkReplay(GameLibrary & library)
{
	std::vector<const Creature *> creatures;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(!creature || creature->getModScope() != "core" || creature->getBaseHitPoints() <= 0
			|| creature->getFightValue() <= 0)
			return;
		const auto * nativeCreature = dynamic_cast<const CCreature *>(creature);
		if(nativeCreature && !nativeCreature->hasBonusOfType(BonusType::UNDEAD)
			&& !nativeCreature->hasBonusOfType(BonusType::NON_LIVING)
			&& !nativeCreature->hasBonusOfType(BonusType::MECHANICAL))
			creatures.push_back(creature);
	});
	if(creatures.size() < 2)
		throw std::runtime_error("Pinned core catalog lacks two living creatures for the Berserk audit fixture");

	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{creatures[0]->getId().getNum(), 10}, {creatures[1]->getId().getNum(), 10}};
	scenario.defender.army = {{creatures[0]->getId().getNum(), 10}, {creatures[1]->getId().getNum(), 10}};
	for(auto * hero : {&scenario.attacker.hero, &scenario.defender.hero})
	{
		hero->spellbook = true;
		hero->spells = {static_cast<int32_t>(SpellID::BERSERK)};
		hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		hero->primarySkills[2] = 100;
		hero->primarySkills[3] = 10;
		hero->fullMana = true;
	}
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xB3E5E7);
	std::optional<uint32_t> berserkerID;
	bool berserkWasCast = false;

	for(size_t decision = 0; decision < 512; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("VCMI did not retain the Berserk audit battle");
		const auto * active = battle->battleActiveUnit();
		const BattleAction * selected = nullptr;
		std::optional<uint32_t> castTargetID;
		if(!berserkWasCast && active)
		{
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::HERO_SPELL || action.spell != SpellID::BERSERK
					|| action.target.empty())
					continue;
				const auto * target = battle->battleGetStackByPos(action.target.front().hexValue, true);
				if(!target || target->unitId() == active->unitId())
					continue;
				selected = &action;
				castTargetID = target->unitId();
				break;
			}
		}
		if(!selected)
		{
			const auto defend = std::find_if(actions.begin(), actions.end(), [active](const BattleAction & action)
			{
				return active && action.actionType == EActionType::DEFEND && action.stackNumber == active->unitId();
			});
			if(defend != actions.end())
				selected = &*defend;
		}
		if(!selected)
			throw std::runtime_error("Berserk audit could not find a spell or active-stack DEFEND action");
		const BattleAction action = *selected;
		std::optional<ForcedAction> expectedForcedAction;
		if(berserkerID)
		{
			const auto * berserker = battle->battleGetStackByID(*berserkerID);
			if(!berserker || !berserker->hasBonusOfType(BonusType::ATTACKS_NEAREST_CREATURE))
				throw std::runtime_error("Berserk status disappeared before its automatic turn");
			expectedForcedAction = battle->getBerserkForcedAction(berserker);
		}

		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected an action in the Berserk automatic-turn audit");
		const uint64_t childHash = environment.stateHash();
		const auto & fullTrace = environment.runtime().actionTrace();
		if(fullTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during Berserk audit");
		const std::vector<BattleAction> branchTrace(fullTrace.begin() + traceBefore, fullTrace.end());
		if(castTargetID)
		{
			const auto * afterBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			const auto * target = afterBattle ? afterBattle->battleGetStackByID(*castTargetID) : nullptr;
			if(!target || !target->hasBonusOfType(BonusType::ATTACKS_NEAREST_CREATURE))
				throw std::runtime_error("Native Berserk spell did not install the forced-attack bonus");
			berserkerID = *castTargetID;
			berserkWasCast = true;
		}
		if(!berserkerID || !expectedForcedAction)
			continue;
		const auto automatic = std::find_if(branchTrace.begin(), branchTrace.end(), [&](const BattleAction & emitted)
		{
			return emitted.stackNumber == *berserkerID && emitted.actionType != EActionType::HERO_SPELL
				&& emitted.actionType != EActionType::DEFEND;
		});
		if(automatic == branchTrace.end())
			continue;

		const auto & expected = *expectedForcedAction;
		bool matchesPinnedForcedAction = automatic->actionType == expected.type;
		if(expected.type == EActionType::SHOOT)
			matchesPinnedForcedAction = matchesPinnedForcedAction && expected.target && !automatic->target.empty()
				&& automatic->target.front().unitValue == static_cast<int32_t>(expected.target->unitId());
		else if(expected.type == EActionType::WALK)
			matchesPinnedForcedAction = matchesPinnedForcedAction && !automatic->target.empty()
				&& automatic->target.front().hexValue == expected.position;
		else if(expected.type == EActionType::WALK_AND_ATTACK)
			matchesPinnedForcedAction = matchesPinnedForcedAction && expected.target && automatic->target.size() >= 2
				&& automatic->target[0].hexValue == expected.position
				&& automatic->target[1].unitValue == static_cast<int32_t>(expected.target->unitId());
		if(!matchesPinnedForcedAction)
			throw std::runtime_error("Berserk automatic action diverged from CBattleInfoCallback::getBerserkForcedAction");
		if(expected.type == EActionType::WALK)
			continue; // The pinned Berserk path moves first, then attacks on a later turn.
		if(expected.type != EActionType::WALK_AND_ATTACK && expected.type != EActionType::SHOOT)
			throw std::runtime_error("Berserk fixture did not reach a native attack action");

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the native Berserk forced attack transition");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-Berserk snapshot changed its parent state");
		const size_t replayTraceStart = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("Native Berserk automatic action diverged after snapshot restore");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during Berserk replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(branchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("Berserk automatic action trace differed after snapshot restore");
		std::cout << "automatic_berserk=spell_forced_action_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << *berserkerID
			<< " action_type=" << static_cast<int>(automatic->actionType)
			<< " native_actions=" << branchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	throw std::runtime_error("Seeded Berserk audit did not observe an automatic action in 512 decisions");
}

static void auditAutomaticCpuControlledReplay(GameLibrary & library)
{
	std::vector<const Creature *> creatures;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(!creature || creature->getModScope() != "core" || creature->getBaseHitPoints() <= 0
			|| creature->getFightValue() <= 0)
			return;
		const auto * nativeCreature = dynamic_cast<const CCreature *>(creature);
		if(nativeCreature && !nativeCreature->hasBonusOfType(BonusType::UNDEAD)
			&& !nativeCreature->hasBonusOfType(BonusType::NON_LIVING)
			&& !nativeCreature->hasBonusOfType(BonusType::MECHANICAL))
			creatures.push_back(creature);
	});
	if(creatures.size() < 2)
		throw std::runtime_error("Pinned core catalog lacks two living creatures for the CPU-control fixture");
	const CreatureID ballistaID(CreatureID::BALLISTA);
	const auto * ballista = library.creatures()->getById(ballistaID);
	const auto * nativeBallista = dynamic_cast<const CCreature *>(ballista);
	if(!nativeBallista || !nativeBallista->hasBonusOfType(BonusType::CPU_CONTROLLED))
		throw std::runtime_error("Pinned core Ballista lacks its native CPU_CONTROLLED bonus");

	BattleGymScenarioConfig scenario;
	scenario.attacker.army = {{ballistaID.getNum(), 1}, {creatures[0]->getId().getNum(), 10}};
	scenario.defender.army = {{creatures[0]->getId().getNum(), 10}, {creatures[1]->getId().getNum(), 10}};
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = false, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xC0FFEE);
	const auto * initialBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto cpuStackPosition = initialBattle ? std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[](const auto & stack)
		{
			return stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(0);
		}) : std::vector<std::unique_ptr<CStack>>::const_iterator{};
	const uint32_t cpuStackID = initialBattle && cpuStackPosition != initialBattle->stacks.end()
		? (*cpuStackPosition)->unitId() : std::numeric_limits<uint32_t>::max();
	if(cpuStackID == std::numeric_limits<uint32_t>::max()
		|| !(*cpuStackPosition)->hasBonusOfType(BonusType::CPU_CONTROLLED))
		throw std::runtime_error("The attacker fixture stack lacks native CPU_CONTROLLED state");
	std::vector<int> observedCpuActionTypes;
	for(const auto & emitted : environment.runtime().actionTrace())
		if(emitted.stackNumber == cpuStackID)
			observedCpuActionTypes.push_back(static_cast<int>(emitted.actionType));

	for(size_t decision = 0; decision < 512; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("VCMI did not retain the CPU-control audit battle");
		const auto * active = battle->battleActiveUnit();
		auto selected = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::END_TACTIC_PHASE;
		});
		if(selected == actions.end())
			selected = std::find_if(actions.begin(), actions.end(), [active](const BattleAction & action)
			{
				return active && action.actionType == EActionType::DEFEND && action.stackNumber == active->unitId();
			});
		if(selected == actions.end())
			throw std::runtime_error("CPU-control audit could not find an END_TACTIC_PHASE or active-stack DEFEND action");
		const BattleAction action = *selected;
		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected an action in the CPU-control audit");
		const uint64_t childHash = environment.stateHash();
		const auto & completeTrace = environment.runtime().actionTrace();
		if(completeTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during CPU-control audit");
		const std::vector<BattleAction> branchTrace(completeTrace.begin() + traceBefore, completeTrace.end());
		for(const auto & emitted : branchTrace)
			if(emitted.stackNumber == cpuStackID)
				observedCpuActionTypes.push_back(static_cast<int>(emitted.actionType));
		const auto automatic = std::find_if(branchTrace.begin(), branchTrace.end(), [&](const BattleAction & emitted)
		{
			return emitted.stackNumber == cpuStackID && emitted.actionType == EActionType::SHOOT;
		});
		if(automatic == branchTrace.end())
			continue;

		const auto * afterBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * cpuStack = afterBattle ? afterBattle->battleGetStackByID(cpuStackID) : nullptr;
		if(!cpuStack || !cpuStack->hasBonusOfType(BonusType::CPU_CONTROLLED)
			|| automatic->side != cpuStack->unitSide())
			throw std::runtime_error("Forced CPU action lost its native controller or side");
		const uint32_t targetID = !automatic->target.empty()
			? static_cast<uint32_t>(automatic->target.front().unitValue) : std::numeric_limits<uint32_t>::max();
		const auto * target = afterBattle->battleGetStackByID(targetID);
		if(targetID == std::numeric_limits<uint32_t>::max() || !target
			|| target->unitSide() == cpuStack->unitSide())
			throw std::runtime_error("Forced CPU shot did not target an enemy stack");

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the forced CPU attack transition");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-CPU-action snapshot changed its parent state");
		const size_t replayTraceStart = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("Forced CPU action diverged after snapshot restore");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during forced CPU replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(branchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("Forced CPU action trace differed after snapshot restore");
		std::cout << "automatic_cpu_control=forced_attack_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << cpuStackID
			<< " target=" << targetID << " action_type=" << static_cast<int>(automatic->actionType)
			<< " native_actions=" << branchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	std::string observedTypes;
	for(const int type : observedCpuActionTypes)
		observedTypes += std::to_string(type) + ",";
	const auto * finalBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto * finalCpuStack = finalBattle ? finalBattle->battleGetStackByID(cpuStackID) : nullptr;
	throw std::runtime_error("Seeded CPU-control audit did not observe an automatic attack in 512 decisions; actions="
		+ observedTypes + " creature=" + (finalCpuStack ? std::to_string(finalCpuStack->unitType()->getId().getNum()) : "missing")
		+ " alive=" + (finalCpuStack && finalCpuStack->alive() ? "true" : "false")
		+ " canShoot=" + (finalCpuStack && finalBattle->battleCanShoot(finalCpuStack) ? "true" : "false")
		+ " melee=" + (finalCpuStack && finalCpuStack->isMeleeAttacker() ? "true" : "false")
		+ " round=" + (finalBattle ? std::to_string(finalBattle->battleGetRound()) : "ended")
		+ " units=" + (finalBattle ? std::to_string(finalBattle->stacks.size()) : "0"));
}

static void auditAutomaticCatapultReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario = BattleGymScenarioConfig::defaultFixture();
	scenario.siege = {.enabled = true, .castle = true};
	scenario.defender.army = {{0, 100, 0}, {static_cast<int32_t>(CreatureID::CATAPULT), 1, 1}};
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xCA7A9);
	const auto * initialBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto catapultPosition = initialBattle ? std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[](const auto & stack)
		{
			return stack->unitType()->getId() == CreatureID::CATAPULT;
		}) : std::vector<std::unique_ptr<CStack>>::const_iterator{};
	const uint32_t catapultID = initialBattle && catapultPosition != initialBattle->stacks.end()
		? (*catapultPosition)->unitId() : std::numeric_limits<uint32_t>::max();
	if(catapultID == std::numeric_limits<uint32_t>::max())
		throw std::runtime_error("Castle siege fixture did not create its configured native Catapult stack");
	const BattleSide catapultSide = (*catapultPosition)->unitSide();

	for(size_t decision = 0; decision < 512; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("VCMI did not retain the automatic Catapult audit battle");
		const auto * active = battle->battleActiveUnit();
		auto selected = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::END_TACTIC_PHASE;
		});
		if(selected == actions.end())
			selected = std::find_if(actions.begin(), actions.end(), [active](const BattleAction & action)
			{
				return active && action.actionType == EActionType::DEFEND && action.stackNumber == active->unitId();
			});
		if(selected == actions.end())
			throw std::runtime_error("Catapult audit could not find an END_TACTIC_PHASE or active-stack DEFEND action");
		const BattleAction action = *selected;
		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected an action in the automatic Catapult audit");
		const uint64_t childHash = environment.stateHash();
		const auto & completeTrace = environment.runtime().actionTrace();
		if(completeTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during automatic Catapult audit");
		const std::vector<BattleAction> branchTrace(completeTrace.begin() + traceBefore, completeTrace.end());
		const auto automatic = std::find_if(branchTrace.begin(), branchTrace.end(), [catapultID](const BattleAction & emitted)
		{
			return emitted.stackNumber == catapultID && emitted.actionType == EActionType::CATAPULT;
		});
		if(automatic == branchTrace.end())
			continue;
		if(automatic->side != catapultSide)
			throw std::runtime_error("Native Catapult action was emitted for the wrong battle side");

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the native Catapult action");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-Catapult Gym snapshot changed its parent state");
		const size_t replayTraceStart = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("Native Catapult action diverged after snapshot restore");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during Catapult replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(branchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("Native Catapult action trace differed after snapshot restore");
		std::cout << "automatic_catapult=wall_attack_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << catapultID
			<< " native_actions=" << branchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	throw std::runtime_error("Seeded siege audit did not observe an automatic Catapult action in 512 decisions");
}

static void auditAutomaticFirstAidTentReplay(GameLibrary & library)
{
	BattleGymScenarioConfig scenario = BattleGymScenarioConfig::defaultFixture();
	scenario.attacker.army = {
		{static_cast<int32_t>(CreatureID::FIRST_AID_TENT), 1, 0},
		{0, 100, 1}
	};
	scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed,
			{.finishTacticsPhase = true, .recordActionTrace = true});
	};
	BattleGymEnvironment environment(factory, scenario, 0xF1A1D);
	const auto * initialBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const auto tentPosition = initialBattle ? std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[](const auto & stack)
		{
			return stack->unitType()->getId() == CreatureID::FIRST_AID_TENT;
		}) : std::vector<std::unique_ptr<CStack>>::const_iterator{};
	const auto allyPosition = initialBattle ? std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(),
		[](const auto & stack)
		{
			return stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(1);
		}) : std::vector<std::unique_ptr<CStack>>::const_iterator{};
	if(!initialBattle || tentPosition == initialBattle->stacks.end() || allyPosition == initialBattle->stacks.end())
		throw std::runtime_error("First Aid Tent fixture did not create its tent and living ally stacks");
	const uint32_t tentID = (*tentPosition)->unitId();
	const BattleSide tentSide = (*tentPosition)->unitSide();
	const uint32_t allyID = (*allyPosition)->unitId();
	const uint32_t tentCreatureID = (*tentPosition)->unitType()->getId().getNum();
	if(tentCreatureID != static_cast<int32_t>(CreatureID::FIRST_AID_TENT)
		|| !(*tentPosition)->hasBonusOfType(BonusType::HEALER))
		throw std::runtime_error("Pinned First Aid Tent fixture lacks VCMI's native healer ability");

	const auto actionTargetsStack = [](const BattleAction & action, uint32_t targetID, const CBattleInfoCallback & battle)
	{
		if(action.actionType != EActionType::SHOOT && action.actionType != EActionType::WALK_AND_ATTACK)
			return false;
		for(const auto & destination : action.target)
		{
			if(destination.unitValue >= 0)
			{
				if(static_cast<uint32_t>(destination.unitValue) == targetID)
					return true;
			}
			else if(destination.hexValue.isValid())
			{
				const auto * target = battle.battleGetStackByPos(destination.hexValue);
				if(target && target->unitId() == targetID)
					return true;
			}
		}
		return false;
	};
	std::vector<uint32_t> tentSideTargets;
	for(const auto & stack : initialBattle->stacks)
		if(stack->unitSide() == tentSide && stack->unitId() != tentID && stack->isValidTarget())
			tentSideTargets.push_back(stack->unitId());
	if(std::find(tentSideTargets.begin(), tentSideTargets.end(), allyID) == tentSideTargets.end())
		throw std::runtime_error("First Aid Tent fixture ally is not a valid native target");

	for(size_t decision = 0; decision < 768; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("VCMI did not retain the First Aid Tent audit battle");
		const auto * active = battle->battleActiveUnit();
		if(!active)
			throw std::runtime_error("First Aid Tent audit has no active unit before battle completion");
		auto selected = actions.end();
		if(active->unitSide() != tentSide)
		{
			for(const uint32_t targetID : tentSideTargets)
			{
				selected = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
				{
					return actionTargetsStack(action, targetID, *battle);
				});
				if(selected != actions.end())
					break;
			}
		}
		if(selected == actions.end())
			selected = std::find_if(actions.begin(), actions.end(), [active](const BattleAction & action)
			{
				return active && action.actionType == EActionType::DEFEND && action.stackNumber == active->unitId();
			});
		if(selected == actions.end())
			throw std::runtime_error("First Aid Tent audit could not find a valid attack or active-stack DEFEND action");
		const BattleAction action = *selected;
		const BattleSnapshot parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const size_t traceBefore = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected an action in the First Aid Tent audit");
		const uint64_t childHash = environment.stateHash();
		const auto & completeTrace = environment.runtime().actionTrace();
		if(completeTrace.size() < traceBefore)
			throw std::runtime_error("Native action trace shrank during First Aid Tent audit");
		const std::vector<BattleAction> branchTrace(completeTrace.begin() + traceBefore, completeTrace.end());
		const auto automatic = std::find_if(branchTrace.begin(), branchTrace.end(), [tentID](const BattleAction & emitted)
		{
			return emitted.stackNumber == tentID && emitted.actionType == EActionType::STACK_HEAL;
		});
		if(automatic == branchTrace.end())
			continue;
		if(automatic->side != tentSide || automatic->target.empty())
			throw std::runtime_error("Automatic First Aid Tent action omitted its native side or healing target");
		const uint32_t healedID = static_cast<uint32_t>(automatic->target.front().unitValue);
		const auto * afterBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * healedStack = afterBattle ? afterBattle->battleGetStackByID(healedID) : nullptr;
		const auto * nativeTent = afterBattle ? afterBattle->battleGetStackByID(tentID) : nullptr;
		if(!healedStack || healedStack->unitSide() != tentSide || healedStack->unitId() == tentID
			|| !nativeTent || !nativeTent->hasBonusOfType(BonusType::HEALER))
			throw std::runtime_error("Automatic First Aid Tent action did not select a valid allied creature");

		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Undo failed to roll back the native First Aid Tent action");
		environment.restore(parent);
		if(environment.stateHash() != parentHash)
			throw std::runtime_error("Restoring the pre-heal Gym snapshot changed its parent state");
		const size_t replayTraceStart = environment.runtime().actionTrace().size();
		if(!environment.step(action).accepted || environment.stateHash() != childHash)
			throw std::runtime_error("Native First Aid Tent action diverged after snapshot restore");
		const auto & replayTrace = environment.runtime().actionTrace();
		if(replayTrace.size() < replayTraceStart)
			throw std::runtime_error("Native action trace shrank during First Aid Tent replay");
		const std::vector<BattleAction> replayBranchTrace(replayTrace.begin() + replayTraceStart, replayTrace.end());
		if(serializeBattleActions(branchTrace) != serializeBattleActions(replayBranchTrace))
			throw std::runtime_error("Native First Aid Tent action trace differed after snapshot restore");
		std::cout << "automatic_first_aid=healing_action_replayed seed=" << environment.seed()
			<< " decision=" << decision << " stack=" << tentID << " target=" << healedID
			<< " native_actions=" << branchTrace.size() << " state_hash=" << childHash << '\n';
		return;
	}
	throw std::runtime_error("Seeded battle did not observe automatic First Aid healing in 768 decisions");
}

static bool hasBattleResult(CGameHandler & handler, BattleID battleID)
{
	for(const auto & query : handler.queries->allQueries())
	{
		auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
		if(battleQuery && battleQuery->battleID == battleID && battleQuery->result)
			return true;
	}
	return false;
}

/// Preserve the pinned VCMI 1.7.5 battleIsFinished implementation as a
/// behavioral oracle for the local early-exit optimization.
static uint64_t battleFinishedReferenceChecks = 0;
static uint64_t bonusCollectionReferenceChecks = 0;

/// Reproduce the pinned 1.7.5 recursive bonus collection and limiter pass as
/// an oracle for the allocation-reduced implementation in CBonusSystemNode.
static void collectPinnedBonusListReference(const CBonusSystemNode & node, BonusList & out)
{
	BonusList beforeUpdate;
	for(const auto * parent : node.getParentNodes())
		collectPinnedBonusListReference(*parent, beforeUpdate);
	node.getRawBonusList().getAllBonuses(beforeUpdate);
	for(const auto & bonus : beforeUpdate)
	{
		auto updated = bonus->updater
			? bonus->updater->createUpdatedBonus(bonus, node)
			: bonus;
		out.push_back(updated);
	}
}

static BonusList pinnedEffectiveBonusListReference(const CBonusSystemNode & node)
{
	BonusList allBonuses;
	collectPinnedBonusListReference(node, allBonuses);

	BonusList undecided = allBonuses;
	BonusList accepted;
	while(true)
	{
		const int undecidedCount = static_cast<int>(undecided.size());
		for(int i = 0; i < undecided.size(); ++i)
		{
			const auto bonus = undecided[i];
			const BonusLimitationContext context = {*bonus, node, accepted, undecided};
			const auto decision = bonus->limiter
				? bonus->limiter->limit(context)
				: ILimiter::EDecision::ACCEPT;
			if(decision == ILimiter::EDecision::DISCARD || decision == ILimiter::EDecision::NOT_APPLICABLE)
			{
				undecided.erase(i);
				--i;
			}
			else if(decision == ILimiter::EDecision::ACCEPT)
			{
				accepted.push_back(bonus);
				undecided.erase(i);
				--i;
			}
			else
				assert(decision == ILimiter::EDecision::NOT_SURE);
		}
		if(undecided.size() == undecidedCount)
			break;
	}
	accepted.stackBonuses();
	return accepted;
}

static std::vector<uint8_t> serializeBonusListForReference(BonusList & bonuses)
{
	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & bonuses;
	std::vector<uint8_t> result;
	result.reserve(bytes.data.size());
	for(const auto value : bytes.data)
		result.push_back(std::to_integer<uint8_t>(value));
	return result;
}

static std::pair<int, int> pinnedSpellRangeGotoDir(const std::pair<int, int> & xy, int direction)
{
	const auto [x, y] = xy;
	switch(direction)
	{
	case 0: return {(y % 2) ? x - 1 : x, y - 1};
	case 1: return {(y % 2) ? x : x + 1, y - 1};
	case 2: return {x + 1, y};
	case 3: return {(y % 2) ? x : x + 1, y + 1};
	case 4: return {(y % 2) ? x - 1 : x, y + 1};
	case 5: return {x - 1, y};
	default: throw std::runtime_error("Invalid direction in the pinned spell-range reference");
	}
}

static BattleHexArray pinnedSpellRangeReference(const BattleHex & center, const std::vector<int> & ranges)
{
	BattleHexArray result;
	for(const int range : ranges)
	{
		std::set<ui16> layer;
		if(range == 0)
			layer.insert(static_cast<ui16>(center.toInt()));

		std::array<std::pair<int, int>, 6> mainPoints;
		const std::pair<int, int> centerXY{center.getX(), center.getY()};
		mainPoints.fill(centerXY);
		for(int distance = 1; distance <= range; ++distance)
		{
			for(int direction = 0; direction < 6; ++direction)
				mainPoints[static_cast<size_t>(direction)] = pinnedSpellRangeGotoDir(
					mainPoints[static_cast<size_t>(direction)], direction);

			if(distance < range)
				continue;

			for(int side = 0; side < 6; ++side)
			{
				auto hex = mainPoints[static_cast<size_t>(side)];
				for(int step = 0; step < distance; ++step)
				{
					if(hex.first >= 0 && hex.first < GameConstants::BFIELD_WIDTH
						&& hex.second >= 0 && hex.second < GameConstants::BFIELD_HEIGHT)
						layer.insert(static_cast<ui16>(hex.first + GameConstants::BFIELD_WIDTH * hex.second));
					hex = pinnedSpellRangeGotoDir(hex, (side + 2) % 6);
				}
			}
		}
		for(const ui16 hex : layer)
			result.insert(BattleHex(static_cast<si16>(hex)));
	}
	return result;
}

static BattleHexArray pinnedSpellAffectedHexesReference(const BattleHex & center,
	const std::vector<int> & ranges, const spells::Mechanics & mechanics)
{
	if(mechanics.isMassive() || !center.isValid())
		return {};

	spells::Target spellTarget;
	for(const auto & hex : pinnedSpellRangeReference(center, ranges))
		spellTarget.emplace_back(spells::Destination(hex));
	if(spellTarget.empty())
		spellTarget.emplace_back(spells::Destination(BattleHex::INVALID));

	BattleHexArray affectedHexes;
	mechanics.forEachEffect([&](const spells::effects::Effect & effect)
	{
		if(!effect.indirect)
			effect.adjustAffectedHexes(affectedHexes, &mechanics, spellTarget);
		return false;
	});
	return affectedHexes;
}

static size_t verifySpellRangeMatchesPinnedReference(BattleInfo & battle, GameLibrary & library)
{
	const auto * hero = battle.battleGetFightingHero(BattleSide::ATTACKER);
	if(!hero || !library.spellh)
		throw std::runtime_error("Pinned spell-range reference audit requires an attacker hero and spell catalog");

	size_t checks = 0;
	for(const auto & spellEntry : library.spellh->objects)
	{
		const auto * spell = spellEntry.get();
		if(!spell || !spell->isCombat() || spell->isSpecial() || spell->isCreatureAbility())
			continue;

		for(int level = 0; level < GameConstants::SPELL_SCHOOL_LEVELS; ++level)
		{
			spells::BattleCast cast(&battle, hero, spells::Mode::HERO, spell);
			cast.setSpellLevel(level);
			auto mechanics = spell->battleMechanics(&cast);
			const int rangeLevel = mechanics->getRangeLevel();
			const auto & ranges = spell->getLevelInfo(rangeLevel).range;
			for(int center = 0; center < GameConstants::BFIELD_SIZE; ++center)
			{
				const BattleHex centralHex(static_cast<si16>(center));
				const auto expected = pinnedSpellAffectedHexesReference(centralHex, ranges, *mechanics);
				const auto actual = mechanics->rangeInHexes(centralHex);
				if(actual.size() != expected.size() || !std::equal(actual.begin(), actual.end(), expected.begin()))
				{
					std::string rangesText = "[";
					for(size_t index = 0; index < ranges.size(); ++index)
					{
						if(index)
							rangesText += ",";
						rangesText += std::to_string(ranges[index]);
					}
					rangesText += "]";
					throw std::runtime_error("Optimized spell-range output differs from the official 1.7.5 algorithm for spell "
						+ spell->identifier + " at level " + std::to_string(level) + " and center "
						+ std::to_string(center) + " rangeLevel=" + std::to_string(rangeLevel)
						+ " ranges=" + rangesText + " actual=" + actual.toString() + " expected=" + expected.toString());
				}
				++checks;
			}
		}
	}
	return checks;
}

static void verifyBattleBonusCollectionMatchesPinnedReference(BattleGymEnvironment & environment)
{
	const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Bonus collection reference audit has no active battle");
	for(const auto & stack : battle->stacks)
	{
		const auto actual = stack->getAllBonuses(Selector::all, "gym_bonus_collection_reference");
		BonusList actualCopy;
		actual->getAllBonuses(actualCopy);
		auto expected = pinnedEffectiveBonusListReference(*stack);
		if(serializeBonusListForReference(actualCopy) != serializeBonusListForReference(expected))
			throw std::runtime_error("Optimized bonus collection differs from the pinned VCMI 1.7.5 reference");
		++bonusCollectionReferenceChecks;
	}
}

static std::optional<BattleSide> officialBattleIsFinishedReference(const CBattleInfoCallback & battle)
{
	auto units = battle.battleGetUnitsIf([](const battle::Unit * unit)
	{
		return unit->alive() && !unit->isTurret() && !unit->hasBonusOfType(BonusType::SIEGE_WEAPON);
	});

	BattleSideArray<bool> hasUnit = {false, false};
	for(const auto * unit : units)
	{
		hasUnit.at(unit->unitSide()) = true;
		if(hasUnit[BattleSide::ATTACKER] && hasUnit[BattleSide::DEFENDER])
			return std::nullopt;
	}

	hasUnit = {false, false};
	for(const auto * unit : units)
	{
		if(!unit->isClone() && !unit->acquireState()->summoned && !dynamic_cast<const CCommanderInstance *>(unit))
			hasUnit.at(unit->unitSide()) = true;
	}

	if(!hasUnit[BattleSide::ATTACKER] && !hasUnit[BattleSide::DEFENDER])
		return BattleSide::NONE;
	if(!hasUnit[BattleSide::DEFENDER])
		return BattleSide::ATTACKER;
	return BattleSide::DEFENDER;
}

static void verifyBattleIsFinishedMatchesOfficialReference(BattleGymEnvironment & environment,
	bool verifyBonusCollections = true)
{
	const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(battle)
	{
		++battleFinishedReferenceChecks;
		if(battle->battleIsFinished() != officialBattleIsFinishedReference(*battle))
			throw std::runtime_error("Optimized battleIsFinished differs from the pinned VCMI 1.7.5 reference");
		if(verifyBonusCollections)
			verifyBattleBonusCollectionMatchesPinnedReference(environment);
	}
}

static void verifyBattleContextObservation(BattleGymEnvironment & environment)
{
	const auto observation = environment.observation();
	const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Battle context observation audit has no native battle");
	const auto layout = battle->getLayout();
	int64_t activeStackID = -1;
	int32_t currentPlayer = -1;
	int8_t currentSide = -1;
	if(battle->battleGetTacticDist() > 0)
	{
		const auto tacticsSide = battle->battleGetTacticsSide();
		currentPlayer = battle->sideToPlayer(tacticsSide).getNum();
		currentSide = static_cast<int8_t>(tacticsSide);
	}
	else if(const auto * active = battle->battleActiveUnit())
	{
		activeStackID = active->unitId();
		const auto player = battle->battleGetOwner(active);
		currentPlayer = player.getNum();
		currentSide = static_cast<int8_t>(battle->playerToSide(player));
	}
	const int8_t winner = battle->battleIsFinished()
		? static_cast<int8_t>(*battle->battleIsFinished()) : -2;
	if(observation.battleId != battle->getBattleID().getNum()
		|| observation.round != battle->battleGetRound()
		|| observation.currentPlayer != currentPlayer
		|| observation.currentSide != currentSide
		|| observation.activeStackId != activeStackID
		|| observation.winner != winner
		|| observation.tacticsDistance != battle->battleGetTacticDist()
		|| observation.tacticsSide != static_cast<int8_t>(battle->battleGetTacticsSide())
		|| observation.battlefield != static_cast<int32_t>(battle->battleGetBattlefieldType())
		|| observation.terrain != static_cast<int32_t>(battle->battleTerrainType())
		|| observation.townId != battle->townID.getNum()
		|| observation.battleLocation != std::array<int32_t, 3>{battle->tile.x, battle->tile.y, battle->tile.z}
		|| observation.replayAllowed != battle->replayAllowed
		|| observation.layoutFlags != std::array<bool, 2>{layout.tacticsAllowed, layout.obstaclesAllowed}
		|| observation.gateState != static_cast<int8_t>(battle->battleGetGateState()))
		throw std::runtime_error("Battle context observation omitted native BattleInfo metadata");
	const auto fortifications = battle->battleGetFortifications();
	if(observation.wallsHealth != fortifications.wallsHealth
		|| observation.citadelHealth != fortifications.citadelHealth
		|| observation.upperTowerHealth != fortifications.upperTowerHealth
		|| observation.lowerTowerHealth != fortifications.lowerTowerHealth
		|| observation.hasMoat != fortifications.hasMoat)
		throw std::runtime_error("Battle context observation omitted native fortification state");
	for(int part = 0; part < observation.wallStates.size(); ++part)
		if(observation.wallStates[part] != static_cast<int32_t>(
			battle->battleGetWallState(static_cast<EWallPart>(part))))
			throw std::runtime_error("Battle context observation omitted a native siege wall state");
	std::vector<int32_t> nativeTownBuildings;
	int32_t nativeTownFaction = -1;
	if(const auto * town = battle->battleGetDefendedTown())
	{
		if(const auto * faction = town->getFaction())
			nativeTownFaction = faction->getId().getNum();
		for(const auto & buildingID : town->getBuildings())
			nativeTownBuildings.push_back(buildingID.getNum());
		const auto towerDamage = town->getTowerDamageRange();
		const auto keepDamage = town->getKeepDamageRange();
		if(observation.siegeTowerDamageRanges != std::array<int64_t, 4>{
			towerDamage.min, towerDamage.max, keepDamage.min, keepDamage.max})
			throw std::runtime_error("Battle context observation omitted native town damage ranges");
	}
	if(observation.townFactionId != nativeTownFaction || observation.townBuildings != nativeTownBuildings)
		throw std::runtime_error("Battle context observation omitted native town building IDs");
	for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const auto index = static_cast<size_t>(side);
		const auto & sideInfo = battle->getSide(side);
		if(observation.sidePlayerColors[index] != sideInfo.color.getNum()
			|| observation.sideHeroObjectIds[index] != sideInfo.heroID.getNum()
			|| observation.sideArmyObjectIds[index] != sideInfo.armyObjectID.getNum()
			|| observation.heroIds[index] != (battle->getSideHero(side) ? battle->getSideHero(side)->id.getNum() : -1))
			throw std::runtime_error("Battle context observation omitted native SideInBattle identity");
		if(observation.sideState[index] != std::array<int32_t, 4>{
			static_cast<int32_t>(sideInfo.castSpellsCount), sideInfo.enchanterCounter,
			sideInfo.initialMana, sideInfo.additionalMana})
			throw std::runtime_error("Battle context observation omitted mutable native side spell state");
		std::vector<int32_t> nativeUsedSpells;
		for(const auto spell : battle->getUsedSpells(side))
			nativeUsedSpells.push_back(spell.getNum());
		if(observation.usedSpells[index] != nativeUsedSpells)
			throw std::runtime_error("Battle context observation omitted native used-spell history");
		const auto * hero = battle->getSideHero(side);
		if(hero)
		{
			std::array<int32_t, 4> primarySkills{};
			for(int skill = 0; skill < primarySkills.size(); ++skill)
				primarySkills[skill] = hero->getPrimSkillLevel(PrimarySkill(skill));
			std::vector<std::array<int32_t, 2>> secondarySkills;
			for(const auto & skill : hero->secSkills)
				if(const int level = hero->getSecSkillLevel(skill.first); level > 0)
					secondarySkills.push_back({skill.first.getNum(), level});
			std::vector<std::array<int64_t, 4>> artifacts;
			for(ArtifactPosition slot(0); slot < ArtifactPosition::BACKPACK_START; ++slot)
				if(const auto * artifact = hero->getArt(slot))
					artifacts.push_back({slot.getNum(), artifact->getTypeId().getNum(),
						artifact->getId().getNum(), artifact->getCharges()});
			for(size_t slot = 0; slot < hero->artifactsInBackpack.size(); ++slot)
				if(const auto * artifact = hero->artifactsInBackpack[slot].getArt())
					artifacts.push_back({ArtifactPosition::BACKPACK_START + static_cast<int32_t>(slot),
						artifact->getTypeId().getNum(), artifact->getId().getNum(), artifact->getCharges()});
			if(observation.heroTypeIds[index] != hero->getHeroTypeID().getNum()
				|| observation.heroPrimarySkills[index] != primarySkills
				|| observation.heroSecondarySkills[index] != secondarySkills
				|| observation.heroMorale[index] != hero->moraleVal()
				|| observation.heroLuck[index] != hero->luckVal()
				|| observation.heroMana[index] != hero->mana
				|| observation.heroArtifacts[index] != artifacts)
				throw std::runtime_error("Battle context observation omitted native hero state used by battle rules");
		}
		else if(observation.heroTypeIds[index] != -1 || observation.heroMana[index] != 0
			|| !observation.heroSecondarySkills[index].empty() || !observation.heroArtifacts[index].empty())
			throw std::runtime_error("Battle context observation exposed hero state on a side without a fighting hero");
		const auto * player = environment.runtime().gameState().getPlayerState(sideInfo.color);
		if(!player)
			throw std::runtime_error("Battle context observation side has no native player state");
		for(size_t resource = 0; resource < GameConstants::RESOURCE_QUANTITY; ++resource)
			if(observation.playerResources[index][resource] != player->resources[resource])
				throw std::runtime_error("Battle context observation omitted a native player resource");
		auto * mutablePlayer = environment.runtime().gameState().getPlayerState(sideInfo.color);
		const auto beforeResource = mutablePlayer->resources[0];
		const auto beforeHash = environment.stateHash();
		mutablePlayer->resources[0] = beforeResource + 1;
		const auto resourceObservation = environment.observation();
		const auto changedHash = environment.stateHash();
		mutablePlayer->resources[0] = beforeResource;
		if(resourceObservation.playerResources[index][0] != beforeResource + 1
			|| changedHash == beforeHash || environment.stateHash() != beforeHash)
			throw std::runtime_error("Player-resource observation/hash failed a live-state mutation round trip");
		for(size_t slot = 0; slot < layout.units[side].size(); ++slot)
			if(observation.layoutUnitPositions[index][slot] != layout.units[side][slot].toInt())
				throw std::runtime_error("Battle context observation changed a native initial unit position");
		for(size_t slot = 0; slot < layout.warMachines[side].size(); ++slot)
			if(observation.layoutWarMachinePositions[index][slot] != layout.warMachines[side][slot].toInt())
				throw std::runtime_error("Battle context observation changed a native war-machine position");
		if(observation.layoutCommanderPositions[index] != layout.commanders[side].toInt())
			throw std::runtime_error("Battle context observation changed a native commander position");
	}
}

static void verifyUnitObservationMatchesNative(BattleGymEnvironment & environment)
{
	const auto parentHash = environment.stateHash();
	const auto observation = environment.observation(false, false, true);
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle || observation.units.size() != battle->stacks.size())
		throw std::runtime_error("BattleGym unit observation has a different native stack count");
	for(const auto & unit : observation.units)
	{
		const auto nativeStack = std::find_if(battle->stacks.begin(), battle->stacks.end(), [&](const auto & stack)
		{
			return stack->unitId() == unit.id;
		});
		if(nativeStack == battle->stacks.end())
			throw std::runtime_error("BattleGym unit observation refers to a missing native stack");
		auto * native = nativeStack->get();
		const auto batchedAttackDefenseBonuses = native->getAttackDefenseBonusValues();
		static const std::array<CSelector, 4> directAttackDefenseSelectors = []
		{
			const CSelector selectorMelee = Selector::effectRange()(BonusLimitEffect::NO_LIMIT)
				.Or(Selector::effectRange()(BonusLimitEffect::ONLY_MELEE_FIGHT));
			const CSelector selectorRanged = Selector::effectRange()(BonusLimitEffect::NO_LIMIT)
				.Or(Selector::effectRange()(BonusLimitEffect::ONLY_DISTANCE_FIGHT));
			const CSelector attack = Selector::typeSubtype(BonusType::PRIMARY_SKILL,
				BonusSubtypeID(PrimarySkill::ATTACK));
			const CSelector defence = Selector::typeSubtype(BonusType::PRIMARY_SKILL,
				BonusSubtypeID(PrimarySkill::DEFENSE));
			return std::array<CSelector, 4>{attack.And(selectorMelee), attack.And(selectorRanged),
				defence.And(selectorMelee), defence.And(selectorRanged)};
		}();
		const auto primarySkillBonuses = native->getBonuses(Selector::type()(BonusType::PRIMARY_SKILL),
			"gym_verify_attack_defense_bonus_batch");
		std::array<int, 4> directAttackDefenseBonuses{};
		for(size_t index = 0; index < directAttackDefenseBonuses.size(); ++index)
			directAttackDefenseBonuses[index] = primarySkillBonuses->valOfBonuses(directAttackDefenseSelectors[index]);
		if(batchedAttackDefenseBonuses != directAttackDefenseBonuses)
			throw std::runtime_error("Batched attack/defense bonus values differ from direct official selectors");
		const auto retaliationCache = native->counterAttacks.getTotalCacheForSnapshot();
		const int32_t retaliationsAvailable = native->counterAttacks.available();
		const int32_t retaliationsTotal = native->counterAttacks.total();
		const bool canRetaliate = native->ableToRetaliate();
		native->counterAttacks.setTotalCacheForSnapshot(retaliationCache);
		static const std::array<CSelector, 4> directDamageSelectors = []
		{
			const CSelector selectorMelee = Selector::effectRange()(BonusLimitEffect::NO_LIMIT)
				.Or(Selector::effectRange()(BonusLimitEffect::ONLY_MELEE_FIGHT));
			const CSelector selectorRanged = Selector::effectRange()(BonusLimitEffect::NO_LIMIT)
				.Or(Selector::effectRange()(BonusLimitEffect::ONLY_DISTANCE_FIGHT));
			const CSelector minDamage = Selector::typeSubtype(BonusType::CREATURE_DAMAGE,
				BonusCustomSubtype::creatureDamageBoth)
				.Or(Selector::typeSubtype(BonusType::CREATURE_DAMAGE, BonusCustomSubtype::creatureDamageMin));
			const CSelector maxDamage = Selector::typeSubtype(BonusType::CREATURE_DAMAGE,
				BonusCustomSubtype::creatureDamageBoth)
				.Or(Selector::typeSubtype(BonusType::CREATURE_DAMAGE, BonusCustomSubtype::creatureDamageMax));
			return std::array<CSelector, 4>{minDamage.And(selectorMelee), maxDamage.And(selectorMelee),
				minDamage.And(selectorRanged), maxDamage.And(selectorRanged)};
		}();
		std::array<int32_t, 4> uncachedDamageValues{};
		for(size_t index = 0; index < uncachedDamageValues.size(); ++index)
			uncachedDamageValues[index] = native->getAllBonuses(directDamageSelectors[index])->totalValue();
		std::vector<int32_t> nativeActiveSpells;
		for(const auto spell : native->activeSpells())
			nativeActiveSpells.push_back(spell.getNum());
		const std::array<int32_t, 10> nativeCombatStats = {
			native->getMinDamage(false), native->getMaxDamage(false), native->getMinDamage(true),
			native->getMaxDamage(true), native->getAttack(true), native->getDefense(true),
			native->getTotalAttacks(false), native->getTotalAttacks(true), retaliationsAvailable, retaliationsTotal};
		const std::array<int32_t, 11> nativeRuntimeCounters = {
			native->unitBaseAmount(), native->getKilled(), native->health.getResurrected(),
			native->health.getFullUnitsForSnapshot(), native->casts.getUsedForSnapshot(), native->shots.getUsedForSnapshot(),
			native->counterAttacks.getUsedForSnapshot(), native->getInitiative(0), native->getInitiative(1),
			static_cast<int32_t>(native->battleQueuePhase(0)), retaliationCache};
		const std::array<bool, 10> nativeCapabilities = {
			native->canMove(), native->canShoot(), native->canCast(), canRetaliate, native->isFrozen(),
			native->isHypnotized(), native->isInvincible(), native->isGhost(), native->isShooter(),
			native->canShootBlocked()};
		const std::array<bool, 10> nativeRuntimeFlags = {
			native->movedThisRound, native->defendingAnim, native->drainedMana, native->fear,
			native->hadMorale, native->castSpellThisTurn, native->ghostPending, native->summoned,
			native->hasClone(), native->ghost};
		const auto nativeBonuses = effectiveBonusObservation(*native);
		const auto activeSpellBonuses = native->getBonuses(
			Selector::sourceType()(BonusSource::SPELL_EFFECT).And(CSelector([](const Bonus * bonus)
			{
				const auto spell = bonus->sid.as<SpellID>().toSpell();
				return bonus->type != BonusType::NONE && spell && !spell->isAdventure();
			})), "gym_verify_active_spell_effect_observation");
		std::vector<BattleGymUnitObservation::SpellEffect> nativeSpellEffects;
		for(const auto & bonus : *activeSpellBonuses)
		{
			const int32_t spellID = bonus->sid.as<SpellID>().getNum();
			BattleGymUnitObservation::SpellEffect effect;
			effect.stats = {
				spellID, static_cast<int32_t>(bonus->type), bonus->subtype.getNum(), bonus->val,
				static_cast<int32_t>(bonus->valType), static_cast<int32_t>(bonus->duration), bonus->turnsRemain,
				static_cast<int32_t>(bonus->source), static_cast<int32_t>(bonus->targetSourceType),
				static_cast<int32_t>(bonus->effectRange), static_cast<int32_t>(bonus->hidden),
				static_cast<int32_t>(static_cast<bool>(bonus->limiter)),
				static_cast<int32_t>(static_cast<bool>(bonus->propagator)),
				static_cast<int32_t>(static_cast<bool>(bonus->updater)),
				static_cast<int32_t>(static_cast<bool>(bonus->propagationUpdater)),
				static_cast<int32_t>(static_cast<bool>(bonus->parameters))};
			effect.subtype = bonus->subtype.toString();
			effect.stacking = bonus->stacking;
			nativeSpellEffects.push_back(std::move(effect));
		}
		const bool bonusRowsMatch = unit.effectiveBonuses.size() == nativeBonuses.size()
			&& std::equal(unit.effectiveBonuses.begin(), unit.effectiveBonuses.end(), nativeBonuses.begin(),
				[](const auto & left, const auto & right)
				{ return left.stats == right.stats && left.details && right.details
					&& *left.details == *right.details; });
		const bool spellEffectRowsMatch = unit.activeSpellEffects.size() == nativeSpellEffects.size()
			&& std::equal(unit.activeSpellEffects.begin(), unit.activeSpellEffects.end(), nativeSpellEffects.begin(),
				[](const auto & left, const auto & right)
				{ return left.stats == right.stats && left.subtype == right.subtype && left.stacking == right.stacking; });
		std::vector<std::array<int32_t, 16>> nativeSpellEffectStats;
		nativeSpellEffectStats.reserve(nativeSpellEffects.size());
		for(const auto & effect : nativeSpellEffects)
			nativeSpellEffectStats.push_back(effect.stats);
		const bool compactSpellEffectRowsMatch = unit.activeSpellEffectStats == nativeSpellEffectStats;
		if(unit.id != native->unitId() || unit.creatureId != native->creatureId().getNum()
			|| unit.owner != native->unitOwner().getNum() || unit.controller != battle->battleGetOwner(native).getNum()
			|| unit.slot != native->unitSlot().getNum() || unit.side != static_cast<int8_t>(native->unitSide())
			|| unit.position != native->getPosition().toInt()
			|| unit.initialPosition != native->initialPosition.toInt()
			|| unit.hasBaseStack != (native->base != nullptr)
			|| unit.stackLevel != static_cast<int32_t>(native->level()) || unit.count != native->getCount()
			|| unit.firstHP != native->getFirstHPleft() || unit.totalHealth != native->getAvailableHealth()
			|| unit.shots != native->shots.available() || unit.totalShots != native->shots.total()
			|| unit.casts != native->casts.available() || unit.speed != static_cast<int32_t>(native->getMovementRange())
			|| unit.attack != native->getAttack(false) || unit.defense != native->getDefense(false)
			|| unit.morale != native->valOfBonuses(BonusType::MORALE)
			|| unit.luck != native->valOfBonuses(BonusType::LUCK)
			|| !std::equal(unit.combatStats.begin(), unit.combatStats.begin() + uncachedDamageValues.size(),
				uncachedDamageValues.begin())
			|| unit.combatStats != nativeCombatStats || unit.runtimeCounters != nativeRuntimeCounters
			|| unit.capabilities != nativeCapabilities || unit.runtimeFlags != nativeRuntimeFlags
			|| unit.alive != native->alive() || unit.doubleWide != native->doubleWide()
			|| unit.defending != native->defending || unit.waiting != native->waiting
			|| unit.waitedThisTurn != native->waitedThisTurn || unit.cloned != native->cloned
			|| unit.activeSpells != nativeActiveSpells || unit.cloneId != native->cloneID
			|| !bonusRowsMatch || !spellEffectRowsMatch || !compactSpellEffectRowsMatch)
			throw std::runtime_error("BattleGym unit observation diverged from native VCMI runtime state");
	}
	if(!battle->stacks.empty())
	{
		auto * stack = battle->stacks.front().get();
		const int32_t previousCache = stack->counterAttacks.getTotalCacheForSnapshot();
		const uint64_t previousHash = environment.stateHash();
		const int32_t probeCache = previousCache + 13;
		stack->counterAttacks.setTotalCacheForSnapshot(probeCache);
		const auto cacheObservation = environment.observation();
		const uint64_t changedHash = environment.stateHash();
		const auto observedStack = std::find_if(cacheObservation.units.begin(), cacheObservation.units.end(),
			[stack](const auto & unit) { return unit.id == stack->unitId(); });
		stack->counterAttacks.setTotalCacheForSnapshot(previousCache);
		if(observedStack == cacheObservation.units.end() || observedStack->runtimeCounters[10] != probeCache
			|| changedHash == previousHash || environment.stateHash() != previousHash)
			throw std::runtime_error("Retaliation-cache observation/hash failed a live-state mutation round trip");
	}
	if(environment.stateHash() != parentHash)
		throw std::runtime_error("Native unit observation audit changed the battle runtime state");
}

static std::vector<std::byte> serializeBonusForAudit(const std::shared_ptr<Bonus> & bonus)
{
	BonusList singleBonus;
	singleBonus.push_back(bonus);
	SnapshotBytes bytes;
	BinarySerializer serializer(&bytes);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & singleBonus;
	return std::move(bytes.data);
}

static void verifyEffectiveBonusPayload(const std::vector<uint8_t> & serialized,
	const CBonusSystemNode & nativeNode,
	const std::vector<BattleGymUnitObservation::EffectiveBonus> & observed)
{
	const auto nativeBonuses = nativeNode.getAllBonuses(Selector::all, "gym_verify_lossless_bonus_payload");
	if(nativeBonuses->size() != observed.size() || (serialized.empty() && !nativeBonuses->empty()))
		throw std::runtime_error("Effective bonus observation omitted native records or serialized payload");
	for(size_t index = 0; index < nativeBonuses->size(); ++index)
	{
		const auto & bonus = (*nativeBonuses)[index];
		const std::array<int32_t, 16> expectedStats{
				static_cast<int32_t>(bonus->type), bonus->subtype.getNum(), bonus->val,
				static_cast<int32_t>(bonus->valType), static_cast<int32_t>(bonus->duration), bonus->turnsRemain,
				static_cast<int32_t>(bonus->source), bonus->sid.getNum(),
				static_cast<int32_t>(bonus->targetSourceType), static_cast<int32_t>(bonus->effectRange),
				static_cast<int32_t>(bonus->hidden), bonus->bonusOwner.getNum(),
				static_cast<int32_t>(static_cast<bool>(bonus->limiter)),
				static_cast<int32_t>(bonus->propagator
					? bonus->propagator->getPropagatorType() : BonusNodeType::UNKNOWN),
				static_cast<int32_t>(static_cast<bool>(bonus->updater)),
				static_cast<int32_t>(static_cast<bool>(bonus->propagationUpdater))};
		const BattleGymEffectiveBonusDetails expectedDetails{
				bonus->subtype.toString(), bonus->sid.toString(), bonus->stacking,
				bonus->parameters ? bonus->parameters->toString() : std::string(),
				bonus->limiter ? bonus->limiter->toString() : std::string(),
				bonus->propagator ? std::to_string(static_cast<int32_t>(bonus->propagator->getPropagatorType())) : std::string(),
				(bonus->updater ? bonus->updater->toString() : std::string()) + "|"
					+ (bonus->propagationUpdater ? bonus->propagationUpdater->toString() : std::string())};
		if(observed[index].stats != expectedStats || !observed[index].details
			|| *observed[index].details != expectedDetails)
			throw std::runtime_error("Effective bonus observation differs from the native bonus value");
	}
	if(serialized.empty())
		return;
	std::vector<std::byte> input;
	input.reserve(serialized.size());
	for(const auto value : serialized)
		input.push_back(static_cast<std::byte>(value));
	SnapshotReader inputReader(input);
	BinaryDeserializer deserializer(&inputReader);
	deserializer.version = ESerializationVersion::CURRENT;
	BonusList decoded;
	deserializer & decoded;
	if(decoded.size() != nativeBonuses->size())
		throw std::runtime_error("Effective bonus payload changed the native record count");
	for(size_t index = 0; index < decoded.size(); ++index)
		if(serializeBonusForAudit(decoded[index]) != serializeBonusForAudit((*nativeBonuses)[index]))
			throw std::runtime_error("Effective bonus payload differs from the native serialized bonus value");
	SnapshotBytes output;
	BinarySerializer serializer(&output);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & decoded;
	if(output.data != input)
		throw std::runtime_error("Effective bonus payload did not round-trip byte-for-byte");
}

static void verifyBonusSourceGraphRoundTrip(const std::vector<uint8_t> & serialized,
	const CBonusSystemNode & nativeRoot)
{
	if(serialized.empty())
		throw std::runtime_error("Bonus source graph observation is empty");
	std::vector<std::byte> input;
	input.reserve(serialized.size());
	for(const auto value : serialized)
		input.push_back(static_cast<std::byte>(value));
	SnapshotReader inputReader(input);
	BinaryDeserializer deserializer(&inputReader);
	deserializer.version = ESerializationVersion::CURRENT;
	BattleGymBonusSourceGraph decoded;
	deserializer & decoded;
	if(decoded.formatVersion != 3 || decoded.nodes.empty()
		|| decoded.nodes.front().nodeType != static_cast<int32_t>(nativeRoot.getNodeType()))
		throw std::runtime_error("Bonus source graph serialization lost its format or root node");
	std::vector<const CBonusSystemNode *> nativeNodes{&nativeRoot};
	std::map<const CBonusSystemNode *, uint32_t> nativeNodeIds{{&nativeRoot, 0}};
	for(size_t index = 0; index < nativeNodes.size(); ++index)
	{
		const auto addParent = [&](const CBonusSystemNode * parent)
		{
			if(!nativeNodeIds.contains(parent))
			{
				nativeNodeIds.emplace(parent, static_cast<uint32_t>(nativeNodes.size()));
				nativeNodes.push_back(parent);
			}
		};
		for(const auto * parent : nativeNodes[index]->getParentNodes())
			addParent(parent);
		for(const auto * parent : nativeNodes[index]->getPropagationParentNodes())
			addParent(parent);
	}
	if(decoded.nodes.size() != nativeNodes.size())
		throw std::runtime_error("Bonus source graph omitted or invented a native parent node");
	std::map<const Bonus *, uint32_t> nativeBonusIds;
	for(size_t index = 0; index < nativeNodes.size(); ++index)
	{
		const auto * nativeNode = nativeNodes[index];
		const auto & record = decoded.nodes[index];
		std::vector<uint32_t> expectedParents;
		for(const auto * parent : nativeNode->getParentNodes())
			expectedParents.push_back(nativeNodeIds.at(parent));
		std::vector<uint32_t> expectedPropagationParents;
		for(const auto * parent : nativeNode->getPropagationParentNodes())
			expectedPropagationParents.push_back(nativeNodeIds.at(parent));
		if(record.nodeType != static_cast<int32_t>(nativeNode->getNodeType())
			|| record.hypothetical != nativeNode->isHypothetic()
			|| record.parents != expectedParents
			|| record.propagationParents != expectedPropagationParents
			|| record.bonuses.size() != nativeNode->getRawBonusList().size()
			|| record.exportedBonuses.size() != nativeNode->getExportedBonusList().size())
			throw std::runtime_error("Bonus source graph differs from a native node or parent edge");
		auto verifyBonusReferences = [&](const BonusList & nativeBonuses, const std::vector<uint32_t> & references)
		{
			for(size_t bonusIndex = 0; bonusIndex < nativeBonuses.size(); ++bonusIndex)
			{
				const auto & nativeBonus = nativeBonuses[bonusIndex];
				auto found = nativeBonusIds.find(nativeBonus.get());
				if(found == nativeBonusIds.end())
					found = nativeBonusIds.emplace(nativeBonus.get(),
						static_cast<uint32_t>(nativeBonusIds.size())).first;
				const uint32_t bonusID = references[bonusIndex];
				if(bonusID != found->second || bonusID >= decoded.bonuses.size()
					|| serializeBonusForAudit(nativeBonus) != serializeBonusForAudit(decoded.bonuses[bonusID]))
					throw std::runtime_error("Bonus source graph changed a native bonus or its shared reference");
			}
		};
		verifyBonusReferences(nativeNode->getRawBonusList(), record.bonuses);
		verifyBonusReferences(nativeNode->getExportedBonusList(), record.exportedBonuses);
	}
	if(nativeBonusIds.size() != decoded.bonuses.size())
		throw std::runtime_error("Bonus source graph contains an unreferenced or missing native bonus");
	SnapshotBytes output;
	BinarySerializer serializer(&output);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & decoded;
	if(output.data != input)
		throw std::runtime_error("Bonus source graph serialization did not round-trip byte-for-byte");
}

static void verifyBonusSourceGraphBundleRoundTrip(const std::vector<uint8_t> & serialized,
	const std::vector<const CBonusSystemNode *> & roots)
{
	std::vector<std::byte> input;
	input.reserve(serialized.size());
	for(const auto value : serialized)
		input.push_back(static_cast<std::byte>(value));
	SnapshotReader inputReader(input);
	BinaryDeserializer deserializer(&inputReader);
	deserializer.version = ESerializationVersion::CURRENT;
	BattleGymBonusSourceGraphBundle decoded;
	deserializer & decoded;
	if(decoded.formatVersion != 1 || decoded.graph.formatVersion != 3 || decoded.roots.size() != roots.size())
		throw std::runtime_error("Bonus source graph bundle changed its format or root list");

	std::vector<const CBonusSystemNode *> nativeNodes;
	std::map<const CBonusSystemNode *, uint32_t> nativeNodeIds;
	std::vector<int32_t> nativeRootIds;
	nativeRootIds.reserve(roots.size());
	for(const auto * root : roots)
	{
		if(!root)
		{
			nativeRootIds.push_back(-1);
			continue;
		}
		auto found = nativeNodeIds.find(root);
		if(found == nativeNodeIds.end())
		{
			const uint32_t id = static_cast<uint32_t>(nativeNodes.size());
			nativeNodes.push_back(root);
			found = nativeNodeIds.emplace(root, id).first;
		}
		nativeRootIds.push_back(static_cast<int32_t>(found->second));
	}
	for(size_t index = 0; index < nativeNodes.size(); ++index)
	{
		const auto addParent = [&](const CBonusSystemNode * parent)
		{
			if(nativeNodeIds.find(parent) == nativeNodeIds.end())
			{
				const uint32_t id = static_cast<uint32_t>(nativeNodes.size());
				nativeNodes.push_back(parent);
				nativeNodeIds.emplace(parent, id);
			}
		};
		for(const auto * parent : nativeNodes[index]->getParentNodes())
			addParent(parent);
		for(const auto * parent : nativeNodes[index]->getPropagationParentNodes())
			addParent(parent);
	}
	if(decoded.roots != nativeRootIds || decoded.graph.nodes.size() != nativeNodes.size())
		throw std::runtime_error("Bonus source graph bundle omitted a root or native graph node");

	std::map<const Bonus *, uint32_t> nativeBonusIds;
	for(size_t index = 0; index < nativeNodes.size(); ++index)
	{
		const auto * nativeNode = nativeNodes[index];
		const auto & record = decoded.graph.nodes[index];
		std::vector<uint32_t> expectedParents;
		for(const auto * parent : nativeNode->getParentNodes())
			expectedParents.push_back(nativeNodeIds.at(parent));
		std::vector<uint32_t> expectedPropagationParents;
		for(const auto * parent : nativeNode->getPropagationParentNodes())
			expectedPropagationParents.push_back(nativeNodeIds.at(parent));
		if(record.nodeType != static_cast<int32_t>(nativeNode->getNodeType())
			|| record.hypothetical != nativeNode->isHypothetic()
			|| record.parents != expectedParents || record.propagationParents != expectedPropagationParents
			|| record.bonuses.size() != nativeNode->getRawBonusList().size()
			|| record.exportedBonuses.size() != nativeNode->getExportedBonusList().size())
			throw std::runtime_error("Bonus source graph bundle differs from native node topology");
		auto verifyBonusReferences = [&](const BonusList & nativeBonuses, const std::vector<uint32_t> & references)
		{
			for(size_t bonusIndex = 0; bonusIndex < nativeBonuses.size(); ++bonusIndex)
			{
				const auto & nativeBonus = nativeBonuses[bonusIndex];
				auto found = nativeBonusIds.find(nativeBonus.get());
				if(found == nativeBonusIds.end())
					found = nativeBonusIds.emplace(nativeBonus.get(),
						static_cast<uint32_t>(nativeBonusIds.size())).first;
				const uint32_t bonusID = references[bonusIndex];
				if(bonusID != found->second || bonusID >= decoded.graph.bonuses.size()
					|| serializeBonusForAudit(nativeBonus) != serializeBonusForAudit(decoded.graph.bonuses[bonusID]))
					throw std::runtime_error("Bonus source graph bundle changed a bonus or shared reference");
			}
		};
		verifyBonusReferences(nativeNode->getRawBonusList(), record.bonuses);
		verifyBonusReferences(nativeNode->getExportedBonusList(), record.exportedBonuses);
	}
	if(nativeBonusIds.size() != decoded.graph.bonuses.size())
		throw std::runtime_error("Bonus source graph bundle contains an unreferenced or missing native bonus");
	SnapshotBytes output;
	BinarySerializer serializer(&output);
	serializer.version = ESerializationVersion::CURRENT;
	serializer & decoded;
	if(output.data != input)
		throw std::runtime_error("Bonus source graph bundle did not round-trip byte-for-byte");
}

static bool sameBonusSourceGraphs(const BattleGymObservation & left, const BattleGymObservation & right)
{
	if(left.battleSourceBonusGraphSerialized != right.battleSourceBonusGraphSerialized
		|| left.armySourceBonusGraphSerialized != right.armySourceBonusGraphSerialized
		|| left.heroSourceBonusGraphSerialized != right.heroSourceBonusGraphSerialized
		|| left.units.size() != right.units.size())
		return false;
	for(const auto & unit : left.units)
	{
		auto match = std::find_if(right.units.begin(), right.units.end(), [&unit](const auto & candidate)
		{
			return candidate.id == unit.id;
		});
		if(match == right.units.end() || unit.sourceBonusGraphSerialized != match->sourceBonusGraphSerialized)
			return false;
	}
	return true;
}

static bool sameEffectiveBonusValues(
	const std::vector<BattleGymUnitObservation::EffectiveBonus> & left,
	const std::vector<BattleGymUnitObservation::EffectiveBonus> & right)
{
	if(left.size() != right.size())
		return false;
	for(size_t index = 0; index < left.size(); ++index)
		if(left[index].stats != right[index].stats || !left[index].details || !right[index].details
			|| *left[index].details != *right[index].details)
			return false;
	return true;
}

static void verifyCachedBonusObservationMatchesNative(BattleGymEnvironment & environment)
{
	const auto observation = environment.observation(false, false, true);
	const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	std::unordered_map<const Bonus *, std::shared_ptr<const BattleGymEffectiveBonusDetails>> sharedDetails;
	sharedDetails.reserve(512);
	auto verifyDetailSharing = [&sharedDetails](const CBonusSystemNode & node,
		const std::vector<BattleGymUnitObservation::EffectiveBonus> & observed)
	{
		const auto bonuses = node.getAllBonuses(Selector::all, "gym_verify_shared_bonus_details");
		if(bonuses->size() != observed.size())
			throw std::runtime_error("Shared bonus detail verification found a mismatched record count");
		for(size_t index = 0; index < bonuses->size(); ++index)
		{
			if(!observed[index].details)
				throw std::runtime_error("Bonus observation contains a missing detail owner");
			const auto [found, inserted] = sharedDetails.emplace((*bonuses)[index].get(), observed[index].details);
			if(!inserted && found->second != observed[index].details)
				throw std::runtime_error("Repeated native bonus records do not share their detail storage");
		}
	};
	if(!battle || !sameEffectiveBonusValues(observation.battleEffectiveBonuses, effectiveBonusObservation(*battle)))
		throw std::runtime_error("Cached battle bonus details differ from uncached VCMI bonus details");
	verifyDetailSharing(*battle, observation.battleEffectiveBonuses);
	for(const auto & unitObservation : observation.units)
	{
		const auto * stack = battle->battleGetStackByID(unitObservation.id);
		if(!stack || !sameEffectiveBonusValues(unitObservation.effectiveBonuses, effectiveBonusObservation(*stack)))
			throw std::runtime_error("Cached unit bonus details differ from uncached VCMI bonus details");
		verifyDetailSharing(*stack, unitObservation.effectiveBonuses);
	}
	for(BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const size_t index = static_cast<size_t>(side);
		if(const auto * army = battle->getSideArmy(side))
		{
			if(!sameEffectiveBonusValues(observation.armyEffectiveBonuses[index], effectiveBonusObservation(*army)))
				throw std::runtime_error("Cached army bonus details differ from uncached VCMI bonus details");
			verifyDetailSharing(*army, observation.armyEffectiveBonuses[index]);
		}
		if(const auto * hero = battle->getSideHero(side))
		{
			if(!sameEffectiveBonusValues(observation.heroEffectiveBonuses[index], effectiveBonusObservation(*hero)))
				throw std::runtime_error("Cached hero bonus details differ from uncached VCMI bonus details");
			verifyDetailSharing(*hero, observation.heroEffectiveBonuses[index]);
		}
	}
}

struct ChargedSpellFixture
{
	int32_t artifactID = -1;
	SpellID spell;
	uint16_t chargeCost = 0;
};

static std::optional<ChargedSpellFixture> findChargedSpellFixture(const GameLibrary & library)
{
	if(!library.arth || !library.spellh)
		return std::nullopt;
	for(const auto & artifactEntry : library.arth->objects)
	{
		const auto * artifact = artifactEntry.get();
		if(!artifact || !artifact->isCharged()
			|| artifact->getDischargeCondition() != DischargeArtifactCondition::SPELLCAST
			|| artifact->getDefaultStartCharges() == 0)
			continue;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(!spell || !spell->isCombat())
				continue;
			const auto cost = artifact->getChargeCost(spell->id);
			if(cost && *cost > 0 && *cost <= artifact->getDefaultStartCharges())
				return ChargedSpellFixture{artifact->getId().getNum(), spell->id, *cost};
		}
	}
	return std::nullopt;
}

static size_t verifyLegalActionsAtCurrentState(BattleGymEnvironment & environment, std::set<EActionType> & observedTypes,
	bool * observedReturnAfterStrike = nullptr, std::map<EActionType, size_t> * actionCounts = nullptr)
{
	const auto parentHash = environment.stateHash();
	const auto actions = environment.legalActions();
	for(size_t index = 0; index < actions.size(); ++index)
	{
		observedTypes.insert(actions[index].actionType);
		if(actionCounts)
			++(*actionCounts)[actions[index].actionType];
		if(observedReturnAfterStrike && actions[index].actionType == EActionType::WALK_AND_ATTACK
			&& actions[index].target.size() >= 3)
			*observedReturnAfterStrike = true;
		if(!environment.step(index).accepted)
			throw std::runtime_error("Gym exposed a native action rejected by VCMI at index " + std::to_string(index));
		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Gym action/undo changed the decision state at index " + std::to_string(index));
	}
	return actions.size();
}

static std::vector<int32_t> battleActionKey(const BattleAction & action)
{
	std::vector<int32_t> key{
		static_cast<int32_t>(action.side), static_cast<int32_t>(action.stackNumber),
		static_cast<int32_t>(action.actionType), action.spell.getNum(), static_cast<int32_t>(action.target.size())};
	for(const auto & target : action.target)
	{
		key.push_back(target.unitValue);
		key.push_back(target.hexValue.toInt());
	}
	return key;
}

struct ActionTargetAuditCounts
{
	size_t tried = 0;
	size_t accepted = 0;
	size_t randomGenieProbes = 0;
	size_t randomGenieAccepted = 0;
};

class ActionAuditRng final : public vstd::RNG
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

/// Compare Gym's target candidates with VCMI's native action processor over
/// every board hex and every reachable melee origin for this decision state.
/// VCMI's BattleInfo is replaced by snapshot restore after each rejected or
/// undone probe, so this builds all candidate actions before applying them.
static ActionTargetAuditCounts verifyActionTargetCompleteness(BattleGymEnvironment & environment, bool includeMelee,
	std::optional<SpellID> focusedSpell = std::nullopt)
{
	const auto parentHash = environment.stateHash();
	const auto exposed = environment.legalActions();
	std::set<std::vector<int32_t>> exposedKeys;
	for(const auto & action : exposed)
		exposedKeys.insert(battleActionKey(action));

	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle || battle->battleGetTacticDist() > 0)
		throw std::runtime_error("Exhaustive action-target audit requires a regular battle decision");
	const auto * activeUnit = battle->battleActiveUnit();
	const auto * active = activeUnit ? battle->battleGetStackByID(activeUnit->unitId()) : nullptr;
	if(!active)
		throw std::runtime_error("Exhaustive action-target audit has no active stack");

	BattleClientInterfaceData clientData;
	clientData.tacticsMode = false;
	for(const auto & bonus : *active->getBonusesOfType(BonusType::SPELLCASTER))
	{
		const SpellID spellID = bonus->subtype.as<SpellID>();
		if(spellID.hasValue() && !bonus->parameters)
			clientData.creatureSpellsToCast.push_back(spellID);
	}
	for(const auto & action : exposed)
		if(action.actionType == EActionType::MONSTER_SPELL && action.spell.hasValue())
			clientData.creatureSpellsToCast.push_back(action.spell);
	const auto clientActions = battle->getClientActionsForStack(active, clientData);
	auto hasClientAction = [&](PossiblePlayerBattleAction::Actions possibleAction)
	{
		return std::any_of(clientActions.begin(), clientActions.end(), [possibleAction](const auto & action)
		{
			return action.get() == possibleAction;
		});
	};
	const bool canMove = hasClientAction(PossiblePlayerBattleAction::MOVE_STACK);
	const bool canShoot = hasClientAction(PossiblePlayerBattleAction::SHOOT);
	const bool canCatapult = hasClientAction(PossiblePlayerBattleAction::CATAPULT);
	const bool canHeal = hasClientAction(PossiblePlayerBattleAction::HEAL);
	const bool canCastRandomGenieSpell = hasClientAction(PossiblePlayerBattleAction::RANDOM_GENIE_SPELL);
	const auto walkCastMode = std::find_if(clientActions.begin(), clientActions.end(), [](const auto & action)
	{
		return action.get() == PossiblePlayerBattleAction::WALK_AND_SPELLCAST;
	});
	const bool canMelee = hasClientAction(PossiblePlayerBattleAction::ATTACK)
		|| hasClientAction(PossiblePlayerBattleAction::LONG_WEAPON_ATTACK)
		|| hasClientAction(PossiblePlayerBattleAction::WALK_AND_ATTACK)
		|| hasClientAction(PossiblePlayerBattleAction::ATTACK_AND_RETURN);

	std::vector<BattleAction> probes;
	std::set<std::vector<int32_t>> probeKeys;
	auto addProbe = [&](BattleAction action)
	{
		if(probeKeys.insert(battleActionKey(action)).second)
			probes.push_back(std::move(action));
	};
	auto makeHexAction = [&](EActionType type, BattleHex hex)
	{
		BattleAction action;
		action.side = active->unitSide();
		action.stackNumber = active->unitId();
		action.actionType = type;
		action.aimToHex(hex);
		return action;
	};

	if(!focusedSpell && (canMove || canShoot))
		for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
		{
			const BattleHex target(hex);
			// The pinned client rejects clicks on live occupied hexes, then
			// canonicalizes double-wide movement clicks through toWhichHexMove
			// before sending WALK. Probe the action the client actually sends;
			// the server also accepts some noncanonical shifted destinations.
			if(canMove && !battle->battleGetStackByPos(target, true))
			{
				const auto destination = battle->toWhichHexMove(active, target);
				if(destination.isValid())
					addProbe(BattleAction::makeMove(active, destination));
			}
			if(canShoot)
				addProbe(makeHexAction(EActionType::SHOOT, target));
		}
	if(!focusedSpell && canCatapult)
		for(const auto & hex : battle->getAttackableWallParts())
			addProbe(makeHexAction(EActionType::CATAPULT, hex));

	if(!focusedSpell && canHeal)
	{
		const PlayerColor player = battle->battleGetOwner(activeUnit);
		for(const auto & target : battle->stacks)
			if(target->unitOwner() == player && target->alive() && target->canBeHealed())
				addProbe(BattleAction::makeHeal(active, target.get()));
	}
	if(!focusedSpell && canCastRandomGenieSpell)
	{
		ActionAuditRng eligibilityRng;
		const PlayerColor player = battle->battleGetOwner(activeUnit);
		for(const auto & target : battle->stacks)
		{
			if(!target->alive() || target->unitOwner() != player || target.get() == active)
				continue;
			if(battle->getRandomBeneficialSpell(eligibilityRng, active, target.get()) == SpellID::NONE)
				continue;
			auto action = BattleAction::makeCreatureSpellcast(active,
				spells::Target{spells::Destination(target.get())}, SpellID::NONE);
			action.side = active->unitSide();
			addProbe(std::move(action));
		}
	}
	if(!focusedSpell && walkCastMode != clientActions.end())
	{
		const SpellID spellID = walkCastMode->spell();
		const CSpell * spell = spellID.toSpell();
		const auto adjacentCasterBonus = active->getBonus(Selector::type()(BonusType::ADJACENT_SPELLCASTER));
		if(spell && adjacentCasterBonus && active->canCast())
		{
			const auto available = battle->battleGetAvailableHexes(active, false);
			spells::BattleCast cast(battle, active, spells::Mode::CREATURE_ACTIVE, spell);
			cast.setSpellLevel(std::max(0, adjacentCasterBonus->val));
			auto mechanics = spell->battleMechanics(&cast);
			for(const auto & targetStack : battle->stacks)
			{
				if(targetStack.get() == active)
					continue;
				for(const auto & targetHex : targetStack->getHexes())
				{
					spells::Target target{spells::Destination(targetHex)};
					if(!mechanics->canBeCastAt(target) || !battle->battleCanAttackHex(available, active, targetHex))
						continue;
					for(int direction = 0; direction < 8; ++direction)
					{
						const auto from = battle->fromWhichHexAttack(active, targetHex,
							static_cast<BattleHex::EDir>(direction));
						if(from.isValid() && available.contains(from))
							addProbe(BattleAction::makeWalkAndCast(active, from, targetStack.get(), spellID));
					}
				}
			}
		}
	}

	std::vector<BattleAction> spellPrototypes;
	std::set<std::pair<EActionType, SpellID>> spellPrototypeKeys;
	auto addSpellPrototype = [&](EActionType actionType, SpellID spellID, int32_t stackNumber)
	{
		if(!spellID.hasValue() || (focusedSpell && spellID != *focusedSpell)
			|| !spellPrototypeKeys.emplace(actionType, spellID).second)
			return;
		BattleAction action;
		action.side = active->unitSide();
		action.stackNumber = stackNumber;
		action.actionType = actionType;
		action.spell = spellID;
		spellPrototypes.push_back(std::move(action));
	};
	for(const auto & action : clientActions)
		if(action.get() != PossiblePlayerBattleAction::WALK_AND_SPELLCAST)
			addSpellPrototype(EActionType::MONSTER_SPELL, action.spell(), static_cast<int32_t>(active->unitId()));
	const auto * fightingHero = battle->battleGetFightingHero(active->unitSide());
	if(fightingHero && LIBRARY && LIBRARY->spellh)
		for(const auto & spellEntry : LIBRARY->spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->isCombat() && !spell->isSpecial() && !spell->isCreatureAbility()
				&& fightingHero->canCastThisSpell(spell))
				addSpellPrototype(EActionType::HERO_SPELL, spell->id,
					active->unitSide() == BattleSide::ATTACKER ? -1 : -2);
		}
	for(const auto & action : exposed)
	{
		if((action.actionType != EActionType::HERO_SPELL && action.actionType != EActionType::MONSTER_SPELL)
			|| action.spell == SpellID::NONE)
			continue;
		addSpellPrototype(action.actionType, action.spell, action.stackNumber);
	}
	for(const auto & action : spellPrototypes)
	{
		const CSpell * spell = action.spell.toSpell();
		const spells::Mode mode = action.actionType == EActionType::HERO_SPELL
			? spells::Mode::HERO : spells::Mode::CREATURE_ACTIVE;
		const spells::Caster * caster = action.actionType == EActionType::HERO_SPELL
			? static_cast<const spells::Caster *>(fightingHero) : static_cast<const spells::Caster *>(active);
		if(!spell || !caster)
			continue;
		if(spell->id == SpellID::TELEPORT || spell->id == SpellID::SACRIFICE)
			continue; // audited below with the client's complete two-target command
		// TELEPORT and SACRIFICE are two-click client actions. The server may
		// accept an intermediate one-target action while the client is selecting
		// its first target; only the completed two-target command is a Gym move.
		const int32_t spellLevel = caster->getSpellSchoolLevel(spell, nullptr);
		const CSpell::TargetInfo targetInfo(spell, spellLevel, mode);
		spells::BattleCast cast(battle, caster, mode, spell);
		auto mechanics = spell->battleMechanics(&cast);
		std::vector<BattleHex> targetHexes;
		if(targetInfo.massive || targetInfo.type == spells::AimType::NO_TARGET)
			targetHexes.emplace_back(BattleHex::INVALID);
		else if(targetInfo.type == spells::AimType::CREATURE)
		{
			for(const auto & target : battle->stacks)
				for(const auto & hex : target->getHexes())
					targetHexes.push_back(hex);
		}
		else
			for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
				targetHexes.emplace_back(hex);
		for(const auto & hex : targetHexes)
		{
			spells::Target target{spells::Destination(hex)};
			if(!mechanics->canBeCastAt(target))
				continue;
			addProbe([&]
			{
				auto result = action;
				result.target.clear();
				result.aimToHex(hex);
				return result;
			}());
		}
	}

	std::set<std::pair<EActionType, SpellID>> auditedTwoStageSpells;
	for(const auto & action : spellPrototypes)
	{
		if((action.actionType != EActionType::HERO_SPELL && action.actionType != EActionType::MONSTER_SPELL)
			|| (action.spell != SpellID::TELEPORT && action.spell != SpellID::SACRIFICE)
			|| !auditedTwoStageSpells.insert({action.actionType, action.spell}).second)
			continue;

		const CSpell * spell = action.spell.toSpell();
		const spells::Mode mode = action.actionType == EActionType::HERO_SPELL
			? spells::Mode::HERO : spells::Mode::CREATURE_ACTIVE;
		const bool heroCast = mode == spells::Mode::HERO;
		const spells::Caster * caster = active;
		if(heroCast)
			caster = battle->battleGetFightingHero(action.side);
		if(!spell || !caster)
			continue;
		spells::BattleCast cast(battle, caster, mode, spell);
		auto mechanics = spell->battleMechanics(&cast);
		const PlayerColor actor = battle->sideToPlayer(action.side);
		for(const auto & selected : battle->stacks)
			for(const auto & selectedHex : selected->getHexes())
			{
				if(spell->id == SpellID::TELEPORT)
				{
					for(int destination = 0; destination < GameConstants::BFIELD_SIZE; ++destination)
					{
						const BattleHex destinationHex(destination);
						spells::Target target;
						target.emplace_back(heroCast ? spells::Destination(selected.get())
							: spells::Destination(selectedHex));
						target.emplace_back(destinationHex);
						if(!mechanics->canBeCastAt(target))
							continue;
						BattleAction candidate = action;
						candidate.target.clear();
						if(heroCast)
							candidate.aimToUnit(selected.get());
						else
							candidate.aimToHex(selectedHex);
						candidate.aimToHex(destinationHex);
						addProbe(std::move(candidate));
					}
					continue;
				}

				for(const auto & victim : battle->stacks)
				{
					if(!victim->alive() || victim.get() == selected.get() || victim->unitOwner() != actor
						|| !victim->unitType()->isLiving() || victim->hasBonusOfType(BonusType::MECHANICAL))
						continue;
					for(const auto & victimHex : victim->getHexes())
					{
						spells::Target target;
						target.emplace_back(selectedHex);
						target.emplace_back(heroCast ? spells::Destination(victim.get())
							: spells::Destination(victimHex));
						if(!mechanics->canBeCastAt(target))
							continue;
						BattleAction candidate = action;
						candidate.target.clear();
						candidate.aimToHex(selectedHex);
						if(heroCast)
							candidate.aimToUnit(victim.get());
						else
							candidate.aimToHex(victimHex);
						addProbe(std::move(candidate));
					}
				}
			}
	}

	if(!focusedSpell && includeMelee && canMelee && active->isMeleeAttacker())
	{
		const auto available = battle->battleGetAvailableHexes(active, false);
		for(const auto & target : battle->stacks)
		{
			if(!target->alive() || !battle->battleCanAttackUnit(active, target.get()))
				continue;
			for(const auto & targetHex : target->getHexes())
			{
				if(!battle->battleCanAttackHex(available, active, targetHex))
					continue;
				for(int direction = 0; direction < 8; ++direction)
				{
					const auto attackDirection = static_cast<BattleHex::EDir>(direction);
					if(!battle->battleCanAttackHex(available, active, targetHex, attackDirection))
						continue;
					for(const bool allowLongWeapon : {false, true})
					{
						if(allowLongWeapon && !active->hasBonusOfType(BonusType::LONG_WEAPON))
							continue;
						const auto attackFrom = battle->fromWhichHexAttack(active, targetHex, attackDirection, allowLongWeapon);
						if(!attackFrom.isValid() || !available.contains(attackFrom))
							continue;
						for(const bool returnAfterAttack : {false, true})
							addProbe(BattleAction::makeMeleeAttack(active, targetHex, attackFrom, returnAfterAttack));
					}
				}
			}
		}
	}

	ActionTargetAuditCounts counts;
	for(const auto & probe : probes)
	{
		++counts.tried;
		const auto key = battleActionKey(probe);
		const bool randomGenieProbe = probe.actionType == EActionType::MONSTER_SPELL
			&& probe.spell == SpellID::NONE;
		if(randomGenieProbe)
			++counts.randomGenieProbes;
		if(!environment.step(probe).accepted)
			continue;
		++counts.accepted;
		if(randomGenieProbe)
			++counts.randomGenieAccepted;
		const bool missing = !exposedKeys.contains(key);
		if(!environment.undo() || environment.stateHash() != parentHash)
			throw std::runtime_error("Exhaustive action-target probe did not restore its exact parent");
		if(missing)
		{
			std::string details;
			for(const auto value : key)
				details += " " + std::to_string(value);
			if(probe.actionType == EActionType::HERO_SPELL || probe.actionType == EActionType::MONSTER_SPELL)
			{
				const auto * spell = probe.spell.toSpell();
				details += spell ? " spell=" + spell->identifier : " spell=unknown";
				for(const auto & candidate : exposed)
					if(candidate.actionType == probe.actionType && candidate.stackNumber == probe.stackNumber
						&& candidate.spell == probe.spell)
					for(const auto & target : candidate.target)
						details += " exposed_target=" + std::to_string(target.unitValue) + "@"
							+ std::to_string(target.hexValue.toInt());
			}
			throw std::runtime_error("VCMI accepted an action target omitted by the Gym enumerator; key=" + details);
		}
	}
	if(environment.stateHash() != parentHash)
		throw std::runtime_error("Exhaustive action-target audit changed its parent decision state");
	return counts;
}

/// Audit every canonical tactics move destination emitted from a client click.
/// The native processor remains the authority on tactic-range and path rules.
static ActionTargetAuditCounts verifyTacticsTargetCompleteness(BattleGymSession & session, BattleInfo & battle)
{
	const auto parentHash = session.stateHash();
	const auto exposed = session.legalActions();
	std::set<std::vector<int32_t>> exposedKeys;
	for(const auto & action : exposed)
		exposedKeys.insert(battleActionKey(action));

	if(battle.battleGetTacticDist() <= 0)
		throw std::runtime_error("Tactics target audit requires a native VCMI tactics phase");
	const BattleSide side = battle.battleGetTacticsSide();
	BattleClientInterfaceData clientData;
	clientData.tacticsMode = true;
	std::vector<BattleAction> probes;
	std::set<std::vector<int32_t>> probeKeys;
	for(const auto & stack : battle.stacks)
	{
		if(!stack->alive() || stack->unitSide() != side || stack->getMovementRange() == 0)
			continue;
		const auto clientActions = battle.getClientActionsForStack(stack.get(), clientData);
		if(std::none_of(clientActions.begin(), clientActions.end(), [](const auto & action)
			{ return action.get() == PossiblePlayerBattleAction::MOVE_TACTICS; }))
			continue;
		for(int hex = 0; hex < GameConstants::BFIELD_SIZE; ++hex)
		{
			const BattleHex clicked(hex);
			if(battle.battleGetStackByPos(clicked, true))
				continue;
			const auto destination = battle.toWhichHexMove(stack.get(), clicked);
			if(!destination.isValid() || destination == stack->getPosition())
				continue;
			auto action = BattleAction::makeMove(stack.get(), destination);
			if(probeKeys.insert(battleActionKey(action)).second)
				probes.push_back(std::move(action));
		}
	}

	ActionTargetAuditCounts counts;
	for(const auto & probe : probes)
	{
		++counts.tried;
		const auto key = battleActionKey(probe);
		if(!session.step(probe).accepted)
			continue;
		++counts.accepted;
		const bool missing = !exposedKeys.contains(key);
		if(!session.undo() || session.stateHash() != parentHash)
			throw std::runtime_error("Tactics target probe did not restore its exact parent");
		if(missing)
			throw std::runtime_error("VCMI accepted a canonical tactics move omitted by the Gym enumerator");
	}
	if(session.stateHash() != parentHash)
		throw std::runtime_error("Tactics target audit changed its parent decision state");
	return counts;
}

static std::pair<PlayerColor, BattleAction> selectDefendAction(const BattleInfo & battle)
{
	if (battle.battleGetTacticDist() > 0)
	{
		const BattleSide side = battle.battleGetTacticsSide();
		return {battle.sideToPlayer(side), BattleAction::makeEndOFTacticPhase(side)};
	}

	const auto * active = battle.battleActiveUnit();
	if (!active)
		throw std::runtime_error("VCMI has no active unit at a policy decision boundary");
	return {active->unitOwner(), BattleAction::makeDefend(active)};
}

static bool selectRangedAttack(BattleInfo & battle, PlayerColor & player, BattleAction & action)
{
	const auto * active = battle.battleActiveUnit();
	if (!active)
		return false;
	const CStack * shooter = battle.getStack(active->unitId());
	if (!shooter || !shooter->canShoot() || !battle.battleCanShoot(shooter))
		return false;

	for (const auto & target : battle.stacks)
	{
		if (!target->alive() || target->unitSide() == shooter->unitSide())
			continue;
		if (!battle.battleCanShoot(shooter, target->getPosition()))
			continue;
		player = shooter->unitOwner();
		action = BattleAction::makeShotAttack(shooter, target.get());
		return true;
	}
	return false;
}

static void verifyWeightedCreatureSpellSelection(GameLibrary & library)
{
	BattleGymScenarioConfig config;
	config.attacker.army = {{0, 1}};
	config.defender.army = {{24, 10}};
	config.attacker.hero.included = false;
	config.defender.hero.included = false;
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed,
			{.addWeightedSpellcasterBonusForFixture = true});
	};
	BattleGymEnvironment environment(factory, config, 0x175);
	const std::set<SpellID> weightedSpellIDs{SpellID::MAGIC_ARROW, SpellID::HASTE};
	for(int decision = 0; decision < 32; ++decision)
	{
		auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * active = battle ? battle->battleActiveUnit() : nullptr;
		const auto * stack = battle && active ? battle->battleGetStackByID(active->unitId()) : nullptr;
		if(!stack)
			throw std::runtime_error("Weighted spell fixture lost its active stack");
		if(stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(0))
		{
			const auto & actions = environment.session().legalActionsView();
			std::vector<BattleAction> weightedActions;
			for(const auto & action : actions)
				if(action.actionType == EActionType::MONSTER_SPELL && weightedSpellIDs.contains(action.spell))
					weightedActions.push_back(action);
			std::set<SpellID> exposedWeightedSpells;
			for(const auto & action : weightedActions)
				exposedWeightedSpells.insert(action.spell);
			if(exposedWeightedSpells.size() != 1)
				throw std::runtime_error("Gym exposed " + std::to_string(weightedActions.size())
					+ " weighted spell targets across " + std::to_string(exposedWeightedSpells.size())
					+ " distinct spell choices");
			const auto selectedSpell = *exposedWeightedSpells.begin();
			const uint32_t selectedStackID = stack->unitId();
			const auto selectedObservation = environment.observation();
			if(selectedObservation.pendingCreatureSpellStack != selectedStackID
				|| selectedObservation.pendingCreatureSpell != selectedSpell.getNum())
				throw std::runtime_error("Weighted creature spell observation diverged from the selected native action");

			const auto parent = environment.snapshot();
			const auto parentHash = environment.stateHash();
			const auto actionList = serializeBattleActions(actions);
			if(serializeBattleActions(environment.legalActions()) != actionList
				|| environment.stateHash() != parentHash)
				throw std::runtime_error("Repeated legal-action enumeration consumed or changed the pending spell choice");
			BattleAction unselectedWeightedSpell = weightedActions.front();
			unselectedWeightedSpell.spell = *weightedSpellIDs.begin() == unselectedWeightedSpell.spell
				? *weightedSpellIDs.rbegin() : *weightedSpellIDs.begin();
			if(environment.step(unselectedWeightedSpell).accepted || environment.stateHash() != parentHash)
				throw std::runtime_error("Direct native-action stepping allowed the policy to override a random spell selection");
			auto clone = environment.clone();
			if(clone->stateHash() != parentHash
				|| serializeBattleActions(clone->legalActions()) != actionList
				|| clone->observation().pendingCreatureSpellStack != selectedStackID
				|| clone->observation().pendingCreatureSpell != selectedSpell.getNum())
				throw std::runtime_error("Cross-runtime clone lost the weighted spell selection or action RNG state");
			if(!environment.step(weightedActions.front()).accepted)
				throw std::runtime_error("VCMI rejected the weighted creature spell selected by the Gym");
			const auto childHash = environment.stateHash();
			if(!clone->step(weightedActions.front()).accepted || clone->stateHash() != childHash)
				throw std::runtime_error("Cross-runtime weighted spell branch diverged from its source clone");
			environment.restore(parent);
			if(environment.stateHash() != parentHash
				|| serializeBattleActions(environment.legalActions()) != actionList
				|| environment.observation().pendingCreatureSpellStack != selectedStackID
				|| environment.observation().pendingCreatureSpell != selectedSpell.getNum()
				|| !environment.step(weightedActions.front()).accepted
				|| environment.stateHash() != childHash)
				throw std::runtime_error("Weighted creature spell snapshot replay changed the random choice or child state");
			return;
		}

		const auto actions = environment.legalActions();
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !environment.step(*defend).accepted)
			throw std::runtime_error("Could not advance the weighted spell fixture to its caster turn");
	}
	throw std::runtime_error("Weighted spell fixture did not reach its configured caster turn");
}

static void verifyNativeSpellObstacleLifecycle(GameLibrary & library)
{
	BattleGymScenarioConfig config;
	config.attacker.army = {{0, 1000}};
	config.defender.army = {{24, 1000}};
	config.attacker.hero.tacticsSkill = 0;
	config.attacker.hero.spellbook = true;
	config.attacker.hero.spells = {static_cast<int32_t>(SpellID::LAND_MINE)};
	config.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
	config.attacker.hero.primarySkills[2] = 10;
	config.attacker.hero.primarySkills[3] = 100;
	config.attacker.hero.fullMana = true;
	config.defender.hero.included = false;
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, 0x175);
	BattleAction castLandMine;
	bool foundCast = false;
	for(int decision = 0; decision < 16 && !foundCast; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto spellAction = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::LAND_MINE;
		});
		if(spellAction != actions.end())
		{
			castLandMine = *spellAction;
			foundCast = true;
			break;
		}
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !environment.step(*defend).accepted)
			throw std::runtime_error("Could not advance to the native Land Mine casting turn");
	}
	if(!foundCast)
	{
		auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const auto * hero = battle ? battle->battleGetFightingHero(BattleSide::ATTACKER) : nullptr;
		const auto * spell = SpellID(SpellID::LAND_MINE).toSpell();
		std::cerr << "landmine-diagnostic hero=" << static_cast<bool>(hero)
			<< " spellbook=" << (hero && hero->hasSpellbook())
			<< " known=" << (hero && hero->spellbookContainsSpell(SpellID::LAND_MINE))
			<< " can_cast=" << (hero && spell && hero->canCastThisSpell(spell))
			<< " combat=" << (spell && spell->isCombat())
			<< " special=" << (spell && spell->isSpecial())
			<< " creature_ability=" << (spell && spell->isCreatureAbility())
			<< " mana=" << (hero ? hero->mana : -1) << '\n';
		throw std::runtime_error("Pinned VCMI did not expose configured Land Mine as a legal hero spell");
	}

	const auto beforeCastHash = environment.stateHash();
	const auto beforeCast = environment.snapshot();
	if(!environment.step(castLandMine).accepted)
		throw std::runtime_error("VCMI rejected the generated Land Mine hero spell action");
	const auto afterCastHash = environment.stateHash();
	auto getLandMines = [](BattleInfo & battle)
	{
		std::vector<const SpellCreatedObstacle *> result;
		for(const auto & obstacle : battle.obstacles)
			if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
				spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::LAND_MINE))
				result.push_back(spellObstacle);
		return result;
	};
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Battle ended while resolving the native Land Mine spell");
	const auto mines = getLandMines(*battle);
	if(mines.size() != 4)
		throw std::runtime_error("Native base-level Land Mine did not create its four configured obstacles");
	std::set<int32_t> mineIDs;
	std::set<int32_t> mineHexes;
	for(const auto * mine : mines)
	{
		if(!mine->removeOnTrigger || !mine->hidden || mine->revealed || mine->turnsRemaining != -1)
			throw std::runtime_error("Native Land Mine creation lost its hidden, persistent trigger state");
		mineIDs.insert(mine->uniqueID);
		for(const auto & hex : mine->getAffectedTiles())
			mineHexes.insert(hex.toInt());
	}
	if(mineHexes.empty())
		throw std::runtime_error("Native Land Mine creation produced no trigger hexes");
	const auto obstacleSnapshot = environment.snapshot();
	auto clone = environment.clone();
	if(clone->stateHash() != afterCastHash || clone->legalActions().empty())
		throw std::runtime_error("Cross-runtime clone did not preserve native Land Mine obstacles");
	environment.restore(beforeCast);
	if(environment.stateHash() != beforeCastHash || !environment.step(castLandMine).accepted
		|| environment.stateHash() != afterCastHash)
		throw std::runtime_error("Native Land Mine spell creation did not replay from its pre-cast snapshot");
	environment.restore(obstacleSnapshot);
	if(environment.stateHash() != afterCastHash)
		throw std::runtime_error("Native Land Mine obstacle snapshot did not restore its post-cast state");

	BattleSnapshot triggerParent;
	BattleAction triggerAction;
	uint64_t triggerParentHash = 0;
	uint64_t triggerChildHash = 0;
	bool triggeredMine = false;
	for(int decision = 0; decision < 128 && !triggeredMine; ++decision)
	{
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			break;
		const auto actions = environment.legalActions();
		if(actions.empty())
			break;
		const auto * active = battle->battleActiveUnit();
		const auto * activeStack = active ? battle->battleGetStackByID(active->unitId()) : nullptr;
		if(!activeStack)
			throw std::runtime_error("Land Mine trigger fixture lost its active stack");
		const BattleAction * selected = nullptr;
		int bestDistance = std::numeric_limits<int>::max();
		if(activeStack->unitSide() == BattleSide::DEFENDER)
		{
			const int currentDistance = [&]
			{
				int value = std::numeric_limits<int>::max();
				for(const int32_t hex : mineHexes)
					value = std::min(value, static_cast<int>(BattleHex::getDistance(activeStack->getPosition(), BattleHex(hex))));
				return value;
			}();
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::WALK || action.target.empty())
					continue;
				const BattleHex destination = action.target.front().hexValue;
				if(mineHexes.contains(destination.toInt()))
				{
					selected = &action;
					break;
				}
				int distance = std::numeric_limits<int>::max();
				for(const int32_t hex : mineHexes)
					distance = std::min(distance, static_cast<int>(BattleHex::getDistance(destination, BattleHex(hex))));
				if(distance < bestDistance && distance < currentDistance)
				{
					bestDistance = distance;
					selected = &action;
				}
			}
		}
		if(!selected)
		{
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("Land Mine trigger fixture found no legal move or DEFEND action");
			selected = &*defend;
		}
		const auto parent = environment.snapshot();
		const auto parentHash = environment.stateHash();
		const auto activeUnitId = activeStack->unitId();
		const auto activeUnitHealth = activeStack->getAvailableHealth();
		triggerAction = *selected;
		if(!environment.step(triggerAction).accepted)
			throw std::runtime_error("VCMI rejected a native action while approaching a Land Mine");
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Battle ended while a stack approached a Land Mine");
		const auto currentMines = getLandMines(*battle);
		const bool mineRemoved = std::any_of(mineIDs.begin(), mineIDs.end(), [&](int32_t id)
		{
			return std::none_of(currentMines.begin(), currentMines.end(), [id](const auto * mine)
			{
				return mine->uniqueID == id;
			});
		});
		if(mineRemoved)
		{
			const auto * triggeredUnit = battle->battleGetStackByID(activeUnitId);
			if(!triggeredUnit || triggeredUnit->getAvailableHealth() >= activeUnitHealth)
				throw std::runtime_error("Native Land Mine trigger removed its obstacle without damaging the moving unit");
			triggeredMine = true;
			triggerParent = parent;
			triggerParentHash = parentHash;
			triggerChildHash = environment.stateHash();
		}
	}
	if(!triggeredMine)
		throw std::runtime_error("Defender did not trigger a native Land Mine within 128 decisions");
	environment.restore(triggerParent);
	if(environment.stateHash() != triggerParentHash || !environment.step(triggerAction).accepted
		|| environment.stateHash() != triggerChildHash)
		throw std::runtime_error("Native Land Mine trigger did not replay identically after snapshot restore");
}

static void verifyNativeTemporarySpellObstacleSnapshots(GameLibrary & library)
{
	for(const auto [spellID, expectedPassable, expectedTrigger] : {
		std::tuple{SpellID::FORCE_FIELD, false, false},
		std::tuple{SpellID::FIRE_WALL, true, true}})
	{
		BattleGymScenarioConfig config;
		config.attacker.army = {{0, 1000}};
		config.defender.army = {{24, 1000}};
		config.attacker.hero.tacticsSkill = 0;
		config.attacker.hero.spellbook = true;
		config.attacker.hero.spells = {static_cast<int32_t>(spellID)};
		config.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		config.attacker.hero.primarySkills[2] = 10;
		config.attacker.hero.primarySkills[3] = 100;
		config.attacker.hero.fullMana = true;
		config.defender.hero.included = false;
		config.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
		BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
		{
			return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
		};
		BattleGymEnvironment environment(factory, config, 0x177 + static_cast<uint64_t>(spellID));

		BattleAction cast;
		bool foundCast = false;
		for(int decision = 0; decision < 16 && !foundCast; ++decision)
		{
			const auto actions = environment.legalActions();
			auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			const CStack * defender = nullptr;
			if(battle)
				for(const auto & stack : battle->stacks)
					if(stack->alive() && stack->unitSide() == BattleSide::DEFENDER)
					{
						defender = stack.get();
						break;
					}
			const auto spellAction = std::min_element(actions.begin(), actions.end(),
				[spellID, defender](const BattleAction & left, const BattleAction & right)
			{
				auto score = [spellID, defender](const BattleAction & action)
				{
					if(action.actionType != EActionType::HERO_SPELL || action.spell != spellID)
						return std::numeric_limits<int>::max();
					if(!defender || action.target.empty() || !action.target.front().hexValue.isValid())
						return 0;
					return static_cast<int>(BattleHex::getDistance(defender->getPosition(), action.target.front().hexValue));
				};
				return score(left) < score(right);
			});
			if(spellAction != actions.end() && spellAction->actionType == EActionType::HERO_SPELL
				&& spellAction->spell == spellID)
			{
				cast = *spellAction;
				foundCast = true;
				break;
			}
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !environment.step(*defend).accepted)
				throw std::runtime_error("Could not advance to a native temporary-obstacle casting turn");
		}
		if(!foundCast)
			throw std::runtime_error("Pinned VCMI did not expose the configured temporary obstacle spell as legal");

		auto * preCastBattle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		const CStack * preCastDefender = nullptr;
		if(preCastBattle)
			for(const auto & stack : preCastBattle->stacks)
				if(stack->alive() && stack->unitSide() == BattleSide::DEFENDER)
				{
					preCastDefender = stack.get();
					break;
				}
		if(!preCastBattle || !preCastDefender)
			throw std::runtime_error("Temporary obstacle fixture lost its defender before casting");
		const auto defenderReachableBeforeCast = preCastBattle->battleGetAvailableHexes(preCastDefender, false);
		const auto preCastHash = environment.stateHash();
		const auto preCast = environment.snapshot();
		if(!environment.step(cast).accepted)
			throw std::runtime_error("VCMI rejected a legal temporary obstacle spell action");
		const auto postCastHash = environment.stateHash();
		auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Battle ended while resolving a temporary obstacle spell");

		std::vector<const SpellCreatedObstacle *> created;
		for(const auto & obstacle : battle->obstacles)
			if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
				spellObstacle && spellObstacle->ID == static_cast<int32_t>(spellID))
				created.push_back(spellObstacle);
		if(created.empty())
			throw std::runtime_error("Native temporary obstacle spell did not create any spell obstacle instances");
		std::set<int32_t> affectedHexes;
		for(const auto * obstacle : created)
		{
			const auto triggerID = obstacle->getTrigger();
			const auto * triggerSpell = expectedTrigger ? triggerID.toSpell() : nullptr;
			const bool triggerMatches = expectedTrigger
				? triggerSpell && triggerSpell->getJsonKey() == "core:fireWallTrigger"
				: triggerID == SpellID::NONE;
			if(obstacle->turnsRemaining != 2 || obstacle->passable != expectedPassable
				|| !triggerMatches || obstacle->trap
				|| obstacle->removeOnTrigger || obstacle->hidden)
				throw std::runtime_error("Native temporary spell obstacle lost its configured lifetime or trigger state");
			for(const auto & hex : obstacle->getAffectedTiles())
				affectedHexes.insert(hex.toInt());
		}
		if(affectedHexes.empty())
			throw std::runtime_error("Native temporary obstacle spell produced no affected battlefield hexes");
		if(std::any_of(created.begin(), created.end(), [expectedPassable](const auto * obstacle)
			{ return obstacle->blocksTiles() == expectedPassable || obstacle->stopsMovement(); }))
			throw std::runtime_error("Temporary spell obstacle exposed the wrong native movement-blocking behavior");

		const auto postCast = environment.snapshot();
		auto clone = environment.clone();
		if(clone->stateHash() != postCastHash || clone->legalActions().empty())
			throw std::runtime_error("Cross-runtime clone did not preserve temporary spell obstacles");
		environment.restore(preCast);
		if(environment.stateHash() != preCastHash || !environment.step(cast).accepted
			|| environment.stateHash() != postCastHash)
			throw std::runtime_error("Temporary spell obstacle creation did not replay from its pre-cast snapshot");
		environment.restore(postCast);
		if(environment.stateHash() != postCastHash)
			throw std::runtime_error("Temporary spell obstacle snapshot did not restore its post-cast state");

		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Temporary spell obstacle snapshot lost its battle before duration audit");
		const CStack * currentDefender = nullptr;
		for(const auto & stack : battle->stacks)
			if(stack->alive() && stack->unitSide() == BattleSide::DEFENDER)
			{
				currentDefender = stack.get();
				break;
			}
		if(!currentDefender)
			throw std::runtime_error("Temporary spell obstacle snapshot lost its defender after restore");
		const auto defenderReachableAfterCast = battle->battleGetAvailableHexes(currentDefender, false);
		if(spellID == SpellID::FORCE_FIELD
			&& std::none_of(affectedHexes.begin(), affectedHexes.end(), [&](int32_t hex)
			{
				const BattleHex position(hex);
				return defenderReachableBeforeCast.contains(position)
					&& !defenderReachableAfterCast.contains(position);
			}))
			throw std::runtime_error("Native Force Field did not remove an affected hex from defender movement reachability");
		if(spellID == SpellID::FIRE_WALL)
		{
			BattleSnapshot triggerParent;
			BattleAction triggerAction;
			uint64_t triggerParentHash = 0;
			uint64_t triggerChildHash = 0;
			bool triggered = false;
			for(int decision = 0; decision < 128 && !triggered; ++decision)
			{
				battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
				if(!battle)
					throw std::runtime_error("Battle ended before a stack reached native Fire Wall");
				const auto actions = environment.legalActions();
				if(actions.empty())
					throw std::runtime_error("Native Fire Wall trigger fixture reached a state without legal actions");
				const auto * active = battle->battleActiveUnit();
				const auto * activeStack = active ? battle->battleGetStackByID(active->unitId()) : nullptr;
				if(!activeStack)
					throw std::runtime_error("Native Fire Wall trigger fixture lost its active stack");
				const BattleAction * selected = nullptr;
				int currentDistance = std::numeric_limits<int>::max();
				for(const int32_t hex : affectedHexes)
					currentDistance = std::min(currentDistance,
						static_cast<int>(BattleHex::getDistance(activeStack->getPosition(), BattleHex(hex))));
				int bestDistance = currentDistance;
				if(activeStack->unitSide() == BattleSide::DEFENDER)
					for(const auto & action : actions)
					{
						if(action.actionType != EActionType::WALK || action.target.empty())
							continue;
						const BattleHex destination = action.target.front().hexValue;
						if(affectedHexes.contains(destination.toInt()))
						{
							selected = &action;
							break;
						}
						int distance = std::numeric_limits<int>::max();
						for(const int32_t hex : affectedHexes)
							distance = std::min(distance,
								static_cast<int>(BattleHex::getDistance(destination, BattleHex(hex))));
						if(distance < bestDistance)
						{
							bestDistance = distance;
							selected = &action;
						}
					}
				if(!selected)
				{
					const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
					{
						return action.actionType == EActionType::DEFEND;
					});
					if(defend == actions.end())
						throw std::runtime_error("Native Fire Wall trigger fixture found no approach or DEFEND action");
					selected = &*defend;
				}
				const uint32_t activeUnitID = activeStack->unitId();
				const int64_t healthBefore = activeStack->getAvailableHealth();
				const auto parent = environment.snapshot();
				const uint64_t parentHash = environment.stateHash();
				const BattleAction action = *selected;
				if(!environment.step(action).accepted)
					throw std::runtime_error("VCMI rejected a native action while approaching Fire Wall");
				battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
				if(!battle)
					throw std::runtime_error("Battle ended while approaching native Fire Wall");
				const auto * afterStack = battle->battleGetStackByID(activeUnitID);
				if(afterStack && afterStack->getAvailableHealth() < healthBefore)
				{
					triggerParent = parent;
					triggerAction = action;
					triggerParentHash = parentHash;
					triggerChildHash = environment.stateHash();
					triggered = true;
				}
			}
			if(!triggered)
				throw std::runtime_error("No stack triggered native Fire Wall within 128 decisions");
			environment.restore(triggerParent);
			if(environment.stateHash() != triggerParentHash || !environment.step(triggerAction).accepted
				|| environment.stateHash() != triggerChildHash)
				throw std::runtime_error("Native Fire Wall damage did not replay after snapshot restore");
			environment.restore(postCast);
			if(environment.stateHash() != postCastHash)
				throw std::runtime_error("Native Fire Wall trigger branch did not restore its parent state");
		}
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Temporary spell obstacle parent disappeared before duration audit");
		const auto castRound = battle->getRound();
		BattleSnapshot expiryParent;
		BattleAction expiryAction;
		uint64_t expiryParentHash = 0;
		uint64_t expiryChildHash = 0;
		bool expired = false;
		for(int decision = 0; decision < 64 && !expired; ++decision)
		{
			battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			if(!battle)
				throw std::runtime_error("Battle ended before temporary obstacle duration expired");
			std::vector<const SpellCreatedObstacle *> remaining;
			for(const auto & obstacle : battle->obstacles)
				if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
					spellObstacle && spellObstacle->ID == static_cast<int32_t>(spellID))
					remaining.push_back(spellObstacle);
			if(remaining.empty())
			{
				if(battle->getRound() != castRound + 2)
					throw std::runtime_error("Temporary spell obstacle expired on an unexpected battle round");
				expired = true;
				break;
			}
			if(battle->getRound() == castRound + 1
				&& std::any_of(remaining.begin(), remaining.end(), [](const auto * obstacle)
					{ return obstacle->turnsRemaining != 1; }))
				throw std::runtime_error("Temporary spell obstacle did not decrement once at the next round");

			const auto actions = environment.legalActions();
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("No native DEFEND action can advance temporary obstacle expiration");
			const auto parent = environment.snapshot();
			const auto parentHash = environment.stateHash();
			const auto selected = *defend;
			if(!environment.step(selected).accepted)
				throw std::runtime_error("VCMI rejected DEFEND while advancing temporary obstacle expiration");
			battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			if(!battle)
				throw std::runtime_error("Battle ended while expiring a temporary spell obstacle");
			const bool stillPresent = std::any_of(battle->obstacles.begin(), battle->obstacles.end(),
				[spellID](const auto & obstacle)
				{
					const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
					return spellObstacle && spellObstacle->ID == static_cast<int32_t>(spellID);
				});
			if(!stillPresent)
			{
				expiryParent = parent;
				expiryAction = selected;
				expiryParentHash = parentHash;
				expiryChildHash = environment.stateHash();
				expired = true;
			}
		}
		if(!expired)
			throw std::runtime_error("Temporary spell obstacle did not expire within 64 native decisions");
		environment.restore(expiryParent);
		if(environment.stateHash() != expiryParentHash || !environment.step(expiryAction).accepted
			|| environment.stateHash() != expiryChildHash)
			throw std::runtime_error("Temporary spell obstacle expiration did not replay after snapshot restore");
	}
}

static void verifyNativeMoatLifecycle(GameLibrary & library)
{
	size_t moatFactionCount = 0;
	std::set<std::string> moatTriggerKeys;
	auto verifyFactionMoat = [&](const CFaction & faction, uint64_t seed)
	{
	BattleGymScenarioConfig config;
	config.attacker.army = {{static_cast<int32_t>(CreatureID::ARCHER), 1000}};
	config.defender.army = {{static_cast<int32_t>(CreatureID::ARCHER), 1000}};
	config.attacker.hero.included = false;
	config.defender.hero.included = false;
	config.siege.enabled = true;
	config.siege.castle = true;
	config.siege.townFactionId = faction.getId().getNum();
	config.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, seed);
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Native town Moat fixture has no active battle for " + faction.getJsonKey());
	if(!battle->battleGetFortifications().hasMoat)
		throw std::runtime_error("Native town Moat fixture did not initialize its official moat fortification for "
			+ faction.getJsonKey());

	const auto moatSpell = battle->battleGetFortifications().moatSpell;
	auto collectMoats = [moatSpell](BattleInfo & current)
	{
		std::vector<const SpellCreatedObstacle *> moats;
		for(const auto & obstacle : current.obstacles)
			if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
				spellObstacle && spellObstacle->ID == moatSpell.getNum())
				moats.push_back(spellObstacle);
		return moats;
	};
	const auto initialMoats = collectMoats(*battle);
	if(initialMoats.empty())
		throw std::runtime_error("Official town Moat setup did not create native obstacles for " + faction.getJsonKey());
	const int32_t expectedDamage = initialMoats.front()->minimalDamage;
	if(!moatSpell.hasValue() || expectedDamage <= 0)
		throw std::runtime_error("Native town Moat fixture omitted its configured spell or damage for " + faction.getJsonKey());
	const auto * exampleTrigger = initialMoats.front()->getTrigger().toSpell();
	if(!exampleTrigger)
		throw std::runtime_error("Native town Moat obstacle has no loaded trigger spell for " + faction.getJsonKey());
	const bool mineStyleMoat = exampleTrigger->getJsonKey() == "core:landMineTrigger";
	const bool shouldStopMovement = !mineStyleMoat;
	std::set<int32_t> moatHexes;
	for(const auto * moat : initialMoats)
	{
		const auto * triggerSpell = moat->getTrigger().toSpell();
		const bool triggerValid = triggerSpell && triggerSpell->getModScope() == "core"
			&& (mineStyleMoat ? triggerSpell->getJsonKey() == "core:landMineTrigger"
				: triggerSpell->getJsonKey().find("MoatTrigger") != std::string::npos);
		if(!triggerValid
			|| moat->ID != moatSpell.getNum()
			|| moat->turnsRemaining != -1 || !moat->passable
			|| moat->trap != shouldStopMovement || moat->removeOnTrigger != mineStyleMoat
			|| moat->minimalDamage != expectedDamage || moat->hidden != mineStyleMoat
			|| moat->blocksTiles() || moat->stopsMovement() != shouldStopMovement
			|| (mineStyleMoat && moat->obstacleType != CObstacleInstance::SPELL_CREATED)
			|| (!mineStyleMoat && moat->obstacleType != CObstacleInstance::MOAT))
			throw std::runtime_error("Native town Moat obstacle lost its configured trigger, lifetime, damage, or movement behavior for "
				+ faction.getJsonKey());
		moatTriggerKeys.insert(triggerSpell->getJsonKey());
		for(const auto & hex : moat->getAffectedTiles())
			moatHexes.insert(hex.toInt());
	}
	if(moatHexes.empty())
		throw std::runtime_error("Native town Moat setup produced no affected hexes for " + faction.getJsonKey());
	const auto initialHash = environment.stateHash();
	auto clone = environment.clone();
	if(clone->stateHash() != initialHash || clone->legalActions().empty())
		throw std::runtime_error("Cross-runtime clone did not preserve the native town Moat state for " + faction.getJsonKey());

	BattleSnapshot triggerParent;
	BattleAction triggerAction;
	uint64_t triggerParentHash = 0;
	uint64_t triggerChildHash = 0;
	bool triggered = false;
	for(int decision = 0; decision < 256 && !triggered; ++decision)
	{
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Battle ended before an attacker reached the native Moat of " + faction.getJsonKey());
		const auto actions = environment.legalActions();
		if(actions.empty())
			throw std::runtime_error("Native town Moat fixture reached a state without legal actions for " + faction.getJsonKey());
		const auto * active = battle->battleActiveUnit();
		const auto * activeStack = active ? battle->battleGetStackByID(active->unitId()) : nullptr;
		if(!activeStack)
			throw std::runtime_error("Native town Moat fixture lost its active stack for " + faction.getJsonKey());

		const BattleAction * selected = nullptr;
		if(activeStack->unitSide() == BattleSide::ATTACKER)
		{
			int currentDistance = std::numeric_limits<int>::max();
			for(const int32_t hex : moatHexes)
				currentDistance = std::min(currentDistance,
					static_cast<int>(BattleHex::getDistance(activeStack->getPosition(), BattleHex(hex))));
			int bestDistance = currentDistance;
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::WALK || action.target.empty())
					continue;
				const BattleHex destination = action.target.front().hexValue;
				if(moatHexes.contains(destination.toInt()))
				{
					selected = &action;
					break;
				}
				int distance = std::numeric_limits<int>::max();
				for(const int32_t hex : moatHexes)
					distance = std::min(distance,
						static_cast<int>(BattleHex::getDistance(destination, BattleHex(hex))));
				if(distance < bestDistance)
				{
					bestDistance = distance;
					selected = &action;
				}
			}
		}
		if(!selected)
		{
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("Native town Moat approach found no WALK or DEFEND action for " + faction.getJsonKey());
			selected = &*defend;
		}

		const uint32_t activeUnitID = activeStack->unitId();
		const auto activeSide = activeStack->unitSide();
		const int64_t healthBefore = activeStack->getAvailableHealth();
		const auto parent = environment.snapshot();
		const uint64_t parentHash = environment.stateHash();
		const BattleAction action = *selected;
		if(!environment.step(action).accepted)
			throw std::runtime_error("VCMI rejected a native action while approaching town Moat " + faction.getJsonKey());
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Battle ended while approaching the native Moat of " + faction.getJsonKey());
		const auto * afterStack = battle->battleGetStackByID(activeUnitID);
		if(activeSide == BattleSide::ATTACKER && afterStack
			&& afterStack->getAvailableHealth() < healthBefore)
		{
			const size_t remainingMoatCount = collectMoats(*battle).size();
			if(remainingMoatCount > initialMoats.size())
				throw std::runtime_error("Native town Moat created unexpected obstacles while triggering for " + faction.getJsonKey());
			const size_t triggeredMoatCount = mineStyleMoat ? initialMoats.size() - remainingMoatCount : 1;
			if(triggeredMoatCount == 0
				|| healthBefore - afterStack->getAvailableHealth()
					!= expectedDamage * static_cast<int64_t>(triggeredMoatCount))
				throw std::runtime_error("Native town Moat did not apply its configured minimum damage for " + faction.getJsonKey());
			if(shouldStopMovement && !moatHexes.contains(afterStack->getPosition().toInt()))
				throw std::runtime_error("Town Moat damaged an attacker without stopping it on a moat hex for " + faction.getJsonKey());
			triggerParent = parent;
			triggerAction = action;
			triggerParentHash = parentHash;
			triggerChildHash = environment.stateHash();
			triggered = true;
		}
	}
	if(!triggered)
		throw std::runtime_error("No attacker triggered native town Moat within 256 decisions for " + faction.getJsonKey());
	battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	const size_t remainingMoats = battle ? collectMoats(*battle).size() : 0;
	if(!battle || (mineStyleMoat ? remainingMoats >= initialMoats.size() : remainingMoats != initialMoats.size()))
		throw std::runtime_error("Native town Moat was removed by a damage trigger for " + faction.getJsonKey());
	environment.restore(triggerParent);
	if(environment.stateHash() != triggerParentHash || !environment.step(triggerAction).accepted
		|| environment.stateHash() != triggerChildHash)
		throw std::runtime_error("Native town Moat damage and movement stop did not replay after snapshot restore for "
			+ faction.getJsonKey());
	};
	for(const auto & faction : library.townh->objects)
	{
		if(!faction || faction->getModScope() != "core" || !faction->town
			|| !faction->town->fortifications.moatSpell.hasValue())
			continue;
		verifyFactionMoat(*faction, 0x17A + moatFactionCount);
		++moatFactionCount;
	}
	if(moatFactionCount != 9 || moatTriggerKeys.size() != 8)
		throw std::runtime_error("Native core town Moat audit did not cover all nine factions and eight trigger variants");
}

static void verifyNativeRemoveObstacleLifecycle(GameLibrary & library)
{
	auto makeFactory = [&library](SpellID masterySpell, int32_t masteryLevel)
	{
		BattleGymRuntimeOptions options{.finishTacticsPhase = true,
			.spellMasterySpellIdForFixture = masterySpell == SpellID::NONE ? -1 : masterySpell.getNum(),
			.spellMasteryLevelForFixture = masteryLevel};
		return BattleGymEnvironment::RuntimeFactory([&library, options](const BattleGymScenarioConfig & scenario, uint64_t seed)
		{
			return createBattleGymRuntime(library, scenario, seed, options);
		});
	};
	auto factory = makeFactory(SpellID::NONE, -1);
	auto makeScenario = [](std::vector<int32_t> spells, int32_t earthMagic)
	{
		BattleGymScenarioConfig scenario;
		scenario.attacker.army = {{0, 1000}};
		scenario.defender.army = {{24, 1000}};
		scenario.attacker.hero.spellbook = true;
		scenario.attacker.hero.spells = std::move(spells);
		scenario.attacker.hero.secondarySkills = {
			{static_cast<int32_t>(SecondarySkill::WISDOM), 3},
			{static_cast<int32_t>(SecondarySkill::EARTH_MAGIC), earthMagic}};
		scenario.attacker.hero.primarySkills[2] = 10;
		scenario.attacker.hero.primarySkills[3] = 100;
		scenario.attacker.hero.fullMana = true;
		scenario.defender.hero.included = false;
		return scenario;
	};
	auto findSpellAction = [](const std::vector<BattleAction> & actions, SpellID spellID,
		const std::set<int32_t> * requiredHexes = nullptr) -> const BattleAction *
	{
		for(const auto & action : actions)
		{
			if(action.actionType != EActionType::HERO_SPELL || action.spell != spellID)
				continue;
			if(!requiredHexes)
				return &action;
			if(std::any_of(action.target.begin(), action.target.end(), [requiredHexes](const auto & target)
				{ return requiredHexes->contains(target.hexValue.toInt()); }))
				return &action;
		}
		return nullptr;
	};
	auto advanceRound = [](BattleGymEnvironment & environment, int32_t targetRound)
	{
		for(int decision = 0; decision < 128; ++decision)
		{
			auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			if(!battle)
				throw std::runtime_error("Remove Obstacle fixture lost its battle while advancing a round");
			if(battle->getRound() >= targetRound)
				return;
			const auto actions = environment.legalActions();
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !environment.step(*defend).accepted)
				throw std::runtime_error("Remove Obstacle fixture could not advance with native DEFEND actions");
		}
		throw std::runtime_error("Remove Obstacle fixture did not reach the requested native battle round");
	};
	auto seekSpellAction = [&](BattleGymEnvironment & environment, SpellID spellID,
		const std::set<int32_t> * requiredHexes = nullptr, int32_t maxDecisions = 64) -> std::optional<BattleAction>
	{
		for(int decision = 0; decision < maxDecisions; ++decision)
		{
			const auto actions = environment.legalActions();
			if(const auto * action = findSpellAction(actions, spellID, requiredHexes))
				return *action;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !environment.step(*defend).accepted)
				return std::nullopt;
		}
		return std::nullopt;
	};
	auto verifyReplay = [](BattleGymEnvironment & environment, const BattleSnapshot & parent,
		const BattleAction & action, uint64_t parentHash, uint64_t childHash, const std::string & label)
	{
		auto clone = environment.clone();
		const auto childActions = environment.legalActions();
		if(clone->stateHash() != childHash
			|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(childActions))
			throw std::runtime_error(label + " cross-runtime clone changed its native obstacle branch");
		environment.restore(parent);
		if(environment.stateHash() != parentHash || !environment.step(action).accepted
			|| environment.stateHash() != childHash)
			throw std::runtime_error(label + " native obstacle removal did not replay after snapshot restore");
	};

	// Base Remove Obstacle removes a native USUAL obstacle at the selected hex.
	auto probeScenario = BattleGymScenarioConfig::defaultFixture();
	auto probe = createBattleGymRuntime(library, probeScenario, 0x17B,
		{.finishTacticsPhase = true});
	auto * probeBattle = probe->gameState().getBattle(probe->battleID());
	if(!probeBattle)
		throw std::runtime_error("Remove Obstacle base-level probe lost its VCMI battle");
	std::optional<BattleGymObstacleOverride> usualOverride;
	std::set<int32_t> usualHexes;
	const auto accessibility = probeBattle->getAccessibility();
	for(const auto & info : library.obstacleHandler->objects)
	{
		if(!info || info->isAbsoluteObstacle
			|| !info->isAppropriate(probeBattle->battleTerrainType(), probeBattle->battleGetBattlefieldType()))
			continue;
		for(int hex = 0; hex < GameConstants::BFIELD_SIZE && !usualOverride; ++hex)
		{
			const BattleHex position(hex);
			if(!position.isAvailable() || info->height >= position.getY()
				|| position.getX() + info->width > GameConstants::BFIELD_WIDTH - 2)
				continue;
			const auto affected = info->getBlocked(position);
			const bool valid = std::all_of(affected.begin(), affected.end(), [&](const BattleHex & blocked)
				{ return blocked.isValid() && accessibility[blocked.toInt()] != EAccessibility::UNAVAILABLE
					&& blocked.getX() > 2 && blocked.getX() < GameConstants::BFIELD_WIDTH - 3; });
			if(!valid)
				continue;
			usualOverride = BattleGymObstacleOverride{info->getId().getNum(), hex};
			for(const auto & blocked : affected)
				usualHexes.insert(blocked.toInt());
		}
		if(usualOverride)
			break;
	}
	if(!usualOverride)
		throw std::runtime_error("Remove Obstacle fixture has no suitable native USUAL obstacle in the loaded catalog");
	auto baseScenario = makeScenario({static_cast<int32_t>(SpellID::REMOVE_OBSTACLE)}, 0);
	baseScenario.battlefieldId = probeBattle->battleGetBattlefieldType().getNum();
	baseScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{*usualOverride};
	BattleGymEnvironment baseEnvironment(factory, baseScenario, 0x17B);
	const auto baseRemove = seekSpellAction(baseEnvironment, SpellID::REMOVE_OBSTACLE, &usualHexes);
	if(!baseRemove)
		throw std::runtime_error("Base Remove Obstacle did not expose a target on its native USUAL obstacle");
	const BattleAction baseAction = *baseRemove;
	const auto baseParent = baseEnvironment.snapshot();
	const uint64_t baseParentHash = baseEnvironment.stateHash();
	if(!baseEnvironment.step(baseAction).accepted)
		throw std::runtime_error("VCMI rejected base Remove Obstacle on a native USUAL obstacle");
	auto * baseChildBattle = baseEnvironment.runtime().gameState().getBattle(baseEnvironment.runtime().battleID());
	if(!baseChildBattle || std::any_of(baseChildBattle->obstacles.begin(), baseChildBattle->obstacles.end(),
		[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::USUAL; }))
		throw std::runtime_error("Base Remove Obstacle did not remove the selected native USUAL obstacle");
	const uint64_t baseChildHash = baseEnvironment.stateHash();
	verifyReplay(baseEnvironment, baseParent, baseAction, baseParentHash, baseChildHash, "Base Remove Obstacle");

	// Advanced Remove Obstacle removes the selected Fire Wall instance.
	auto advancedScenario = makeScenario({static_cast<int32_t>(SpellID::FIRE_WALL),
		static_cast<int32_t>(SpellID::REMOVE_OBSTACLE)}, 0);
	advancedScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment advancedEnvironment(makeFactory(SpellID::REMOVE_OBSTACLE, 2), advancedScenario, 0x17C);
	const auto fireWallAction = seekSpellAction(advancedEnvironment, SpellID::FIRE_WALL);
	if(!fireWallAction)
		throw std::runtime_error("Advanced Remove Obstacle fixture could not cast native Fire Wall");
	const BattleAction castFireWall = *fireWallAction;
	if(!advancedEnvironment.step(castFireWall).accepted)
		throw std::runtime_error("VCMI rejected Fire Wall in the advanced Remove Obstacle fixture");
	std::set<int32_t> firewallHexes;
	auto * advancedBattle = advancedEnvironment.runtime().gameState().getBattle(advancedEnvironment.runtime().battleID());
	if(!advancedBattle)
		throw std::runtime_error("Advanced Remove Obstacle fixture lost its battle after Fire Wall");
	for(const auto & obstacle : advancedBattle->obstacles)
		if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::FIRE_WALL))
		{
			firewallHexes.insert(spellObstacle->pos.toInt());
			for(const auto & hex : spellObstacle->getAffectedTiles())
				firewallHexes.insert(hex.toInt());
		}
	if(firewallHexes.empty())
		throw std::runtime_error("Native Fire Wall created no targetable hexes for advanced removal");
	const int32_t firewallRound = advancedBattle->getRound();
	advanceRound(advancedEnvironment, firewallRound + 1);
	const auto advancedRemove = seekSpellAction(advancedEnvironment, SpellID::REMOVE_OBSTACLE, &firewallHexes, 16);
	if(!advancedRemove)
		throw std::runtime_error("Advanced Remove Obstacle did not expose a Fire Wall target");
	const BattleAction advancedAction = *advancedRemove;
	advancedBattle = advancedEnvironment.runtime().gameState().getBattle(advancedEnvironment.runtime().battleID());
	if(!advancedBattle || advancedBattle->getRound() != firewallRound + 1)
		throw std::runtime_error("Advanced Remove Obstacle advanced beyond Fire Wall's next-round lifetime");
	const auto fireWallCountBeforeRemoval = static_cast<size_t>(std::count_if(advancedBattle->obstacles.begin(),
		advancedBattle->obstacles.end(), [](const auto & obstacle)
		{
			const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			return spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::FIRE_WALL);
		}));
	const auto advancedParent = advancedEnvironment.snapshot();
	const uint64_t advancedParentHash = advancedEnvironment.stateHash();
	if(!advancedEnvironment.step(advancedAction).accepted)
		throw std::runtime_error("VCMI rejected advanced Remove Obstacle on Fire Wall");
	advancedBattle = advancedEnvironment.runtime().gameState().getBattle(advancedEnvironment.runtime().battleID());
	const auto fireWallCountAfterRemoval = advancedBattle ? static_cast<size_t>(std::count_if(
		advancedBattle->obstacles.begin(), advancedBattle->obstacles.end(), [](const auto & obstacle)
		{
			const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			return spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::FIRE_WALL);
		})) : fireWallCountBeforeRemoval;
	if(!advancedBattle || fireWallCountAfterRemoval >= fireWallCountBeforeRemoval)
		throw std::runtime_error("Advanced Remove Obstacle did not remove its selected native Fire Wall obstacle");
	const auto advancedChildHash = advancedEnvironment.stateHash();
	verifyReplay(advancedEnvironment, advancedParent, advancedAction, advancedParentHash,
		advancedChildHash, "Advanced Remove Obstacle");

	// Expert Remove Obstacle can remove every spell obstacle covering its selected hex, but leaves native MOATs.
	auto expertScenario = makeScenario({static_cast<int32_t>(SpellID::FIRE_WALL),
		static_cast<int32_t>(SpellID::REMOVE_OBSTACLE)}, 0);
	expertScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	expertScenario.siege.enabled = true;
	expertScenario.siege.castle = true;
	expertScenario.siege.townFactionId = FactionID::CASTLE.getNum();
	BattleGymEnvironment expertEnvironment(makeFactory(SpellID::REMOVE_OBSTACLE, 3), expertScenario, 0x17D);
	auto castNext = [&](SpellID spellID)
	{
		const auto selected = seekSpellAction(expertEnvironment, spellID);
		if(!selected)
			throw std::runtime_error("Expert Remove Obstacle fixture did not expose spell "
				+ std::to_string(static_cast<int32_t>(spellID)));
		const BattleAction action = *selected;
		if(!expertEnvironment.step(action).accepted)
			throw std::runtime_error("VCMI rejected spell " + std::to_string(static_cast<int32_t>(spellID))
				+ " in the expert Remove Obstacle fixture");
	};
	castNext(SpellID::FIRE_WALL);
	auto * expertBattle = expertEnvironment.runtime().gameState().getBattle(expertEnvironment.runtime().battleID());
	if(!expertBattle)
		throw std::runtime_error("Expert Remove Obstacle fixture lost its battle after Fire Wall");
	const auto moatCount = static_cast<size_t>(std::count_if(expertBattle->obstacles.begin(), expertBattle->obstacles.end(),
		[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::MOAT; }));
	const int32_t expertFirewallCount = static_cast<int32_t>(std::count_if(expertBattle->obstacles.begin(),
		expertBattle->obstacles.end(), [](const auto & obstacle)
		{
			const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			return spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::FIRE_WALL);
		}));
	if(moatCount == 0 || expertFirewallCount == 0)
		throw std::runtime_error("Expert Remove Obstacle fixture lacks its native moat or Fire Wall before clearing");
	advanceRound(expertEnvironment, expertBattle->getRound() + 1);
	const auto expertRemove = seekSpellAction(expertEnvironment, SpellID::REMOVE_OBSTACLE, nullptr, 16);
	if(!expertRemove)
		throw std::runtime_error("Expert Remove Obstacle did not expose its spell obstacle action");
	const BattleAction expertAction = *expertRemove;
	expertBattle = expertEnvironment.runtime().gameState().getBattle(expertEnvironment.runtime().battleID());
	if(!expertBattle)
		throw std::runtime_error("Expert Remove Obstacle lost the battle before its native removal action");
	const auto spellCreatedCountBeforeRemoval = static_cast<size_t>(std::count_if(expertBattle->obstacles.begin(),
		expertBattle->obstacles.end(), [](const auto & obstacle)
			{ return dynamic_cast<const SpellCreatedObstacle *>(obstacle.get()) != nullptr; }));
	const auto expertParent = expertEnvironment.snapshot();
	const uint64_t expertParentHash = expertEnvironment.stateHash();
	if(!expertEnvironment.step(expertAction).accepted)
		throw std::runtime_error("VCMI rejected Expert Remove Obstacle on its native spell obstacles");
	expertBattle = expertEnvironment.runtime().gameState().getBattle(expertEnvironment.runtime().battleID());
	if(!expertBattle
		|| static_cast<size_t>(std::count_if(expertBattle->obstacles.begin(), expertBattle->obstacles.end(),
			[](const auto & obstacle) { return dynamic_cast<const SpellCreatedObstacle *>(obstacle.get()) != nullptr; }))
			>= spellCreatedCountBeforeRemoval
		|| static_cast<size_t>(std::count_if(expertBattle->obstacles.begin(), expertBattle->obstacles.end(),
			[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::MOAT; })) != moatCount)
		throw std::runtime_error("Expert Remove Obstacle did not remove a spell obstacle while preserving native MOATs");
	const uint64_t expertChildHash = expertEnvironment.stateHash();
	verifyReplay(expertEnvironment, expertParent, expertAction, expertParentHash,
		expertChildHash, "Expert Remove Obstacle");

	// Expert Dispel uses VCMI's X range to remove every SPELL_CREATED obstacle
	// across the battlefield, while native MOAT obstacles remain separate.
	auto dispelScenario = makeScenario({static_cast<int32_t>(SpellID::FIRE_WALL),
		static_cast<int32_t>(SpellID::DISPEL)}, 0);
	dispelScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	dispelScenario.siege.enabled = true;
	dispelScenario.siege.castle = true;
	dispelScenario.siege.townFactionId = FactionID::CASTLE.getNum();
	BattleGymEnvironment dispelEnvironment(makeFactory(SpellID::DISPEL, 3), dispelScenario, 0x17E);
	const auto fireWallForDispel = seekSpellAction(dispelEnvironment, SpellID::FIRE_WALL);
	if(!fireWallForDispel || !dispelEnvironment.step(*fireWallForDispel).accepted)
		throw std::runtime_error("Expert Dispel fixture could not create native Fire Wall obstacles");
	auto * dispelBattle = dispelEnvironment.runtime().gameState().getBattle(dispelEnvironment.runtime().battleID());
	if(!dispelBattle)
		throw std::runtime_error("Expert Dispel fixture lost its native siege battle after Fire Wall");
	const auto dispelMoatCount = static_cast<size_t>(std::count_if(dispelBattle->obstacles.begin(),
		dispelBattle->obstacles.end(), [](const auto & obstacle)
			{ return obstacle->obstacleType == CObstacleInstance::MOAT; }));
	const auto dispelSpellObstacleCount = static_cast<size_t>(std::count_if(dispelBattle->obstacles.begin(),
		dispelBattle->obstacles.end(), [](const auto & obstacle)
			{ return obstacle->obstacleType == CObstacleInstance::SPELL_CREATED; }));
	if(dispelMoatCount == 0 || dispelSpellObstacleCount == 0)
		throw std::runtime_error("Expert Dispel fixture lacks native MOAT and spell-created obstacles");
	advanceRound(dispelEnvironment, dispelBattle->getRound() + 1);
	const auto dispelAction = seekSpellAction(dispelEnvironment, SpellID::DISPEL);
	if(!dispelAction)
		throw std::runtime_error("Expert Dispel did not expose its native battlefield-wide obstacle action");
	const BattleAction dispelNativeAction = *dispelAction;
	const auto dispelParent = dispelEnvironment.snapshot();
	const uint64_t dispelParentHash = dispelEnvironment.stateHash();
	if(!dispelEnvironment.step(dispelNativeAction).accepted)
		throw std::runtime_error("VCMI rejected Expert Dispel on native spell-created obstacles");
	dispelBattle = dispelEnvironment.runtime().gameState().getBattle(dispelEnvironment.runtime().battleID());
	const size_t remainingDispelSpellObstacles = dispelBattle ? static_cast<size_t>(std::count_if(
		dispelBattle->obstacles.begin(), dispelBattle->obstacles.end(), [](const auto & obstacle)
			{ return obstacle->obstacleType == CObstacleInstance::SPELL_CREATED; })) : 0;
	const size_t remainingDispelMoats = dispelBattle ? static_cast<size_t>(std::count_if(
		dispelBattle->obstacles.begin(), dispelBattle->obstacles.end(),
			[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::MOAT; })) : 0;
	if(!dispelBattle || remainingDispelSpellObstacles != 0 || remainingDispelMoats != dispelMoatCount)
		throw std::runtime_error("Expert Dispel did not clear all spell-created obstacles while preserving native MOATs");
	const uint64_t dispelChildHash = dispelEnvironment.stateHash();
	verifyReplay(dispelEnvironment, dispelParent, dispelNativeAction, dispelParentHash,
		dispelChildHash, "Expert Dispel Obstacle");

	// Tower's native moat is dispellable SPELL_CREATED land-mine state.
	auto towerDispelScenario = dispelScenario;
	towerDispelScenario.attacker.hero.spells = {static_cast<int32_t>(SpellID::DISPEL)};
	towerDispelScenario.siege.townFactionId = FactionID::TOWER.getNum();
	BattleGymEnvironment towerDispelEnvironment(makeFactory(SpellID::DISPEL, 3), towerDispelScenario, 0x17F);
	auto * towerBattle = towerDispelEnvironment.runtime().gameState().getBattle(towerDispelEnvironment.runtime().battleID());
	if(!towerBattle || !towerBattle->battleGetFortifications().hasMoat)
		throw std::runtime_error("Tower Expert Dispel fixture did not initialize its native moat ability");
	const SpellID towerMoatSpell = towerBattle->battleGetFortifications().moatSpell;
	const auto towerMoatCount = static_cast<size_t>(std::count_if(towerBattle->obstacles.begin(),
		towerBattle->obstacles.end(), [&](const auto & obstacle)
		{
			const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			return spellObstacle && spellObstacle->ID == towerMoatSpell.getNum();
		}));
	if(towerMoatCount == 0 || std::any_of(towerBattle->obstacles.begin(), towerBattle->obstacles.end(),
		[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::MOAT; }))
		throw std::runtime_error("Tower Expert Dispel fixture did not create only its dispellable spell-created moat");
	advanceRound(towerDispelEnvironment, towerBattle->getRound() + 1);
	const auto towerDispelAction = seekSpellAction(towerDispelEnvironment, SpellID::DISPEL);
	if(!towerDispelAction)
		throw std::runtime_error("Expert Dispel did not expose an action against Tower's native mine moat");
	const BattleAction towerDispelNativeAction = *towerDispelAction;
	const auto towerDispelParent = towerDispelEnvironment.snapshot();
	const uint64_t towerDispelParentHash = towerDispelEnvironment.stateHash();
	if(!towerDispelEnvironment.step(towerDispelNativeAction).accepted)
		throw std::runtime_error("VCMI rejected Expert Dispel against Tower's native mine moat");
	towerBattle = towerDispelEnvironment.runtime().gameState().getBattle(towerDispelEnvironment.runtime().battleID());
	if(!towerBattle || std::any_of(towerBattle->obstacles.begin(), towerBattle->obstacles.end(),
		[](const auto & obstacle) { return obstacle->obstacleType == CObstacleInstance::SPELL_CREATED; }))
		throw std::runtime_error("Expert Dispel did not clear Tower's SPELL_CREATED moat instances");
	const uint64_t towerDispelChildHash = towerDispelEnvironment.stateHash();
	verifyReplay(towerDispelEnvironment, towerDispelParent, towerDispelNativeAction,
		towerDispelParentHash, towerDispelChildHash, "Tower Moat Expert Dispel");
}

static void verifyNativeQuicksandReveal(GameLibrary & library)
{
	BattleGymScenarioConfig config;
	config.attacker.army = {{0, 1000}};
	config.defender.army = {{24, 1000}};
	config.attacker.hero.tacticsSkill = 0;
	config.attacker.hero.spellbook = true;
	config.attacker.hero.spells = {static_cast<int32_t>(SpellID::QUICKSAND)};
	config.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
	config.attacker.hero.primarySkills[2] = 10;
	config.attacker.hero.primarySkills[3] = 100;
	config.attacker.hero.fullMana = true;
	config.defender.hero.included = false;
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, config, 0x176);
	BattleAction castQuicksand;
	bool foundCast = false;
	for(int decision = 0; decision < 16 && !foundCast; ++decision)
	{
		const auto actions = environment.legalActions();
		const auto spellAction = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::QUICKSAND;
		});
		if(spellAction != actions.end())
		{
			castQuicksand = *spellAction;
			foundCast = true;
			break;
		}
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !environment.step(*defend).accepted)
			throw std::runtime_error("Could not advance to the native Quicksand casting turn");
	}
	if(!foundCast)
		throw std::runtime_error("Pinned VCMI did not expose configured Quicksand as a legal hero spell");
	const auto preCastHash = environment.stateHash();
	const auto preCast = environment.snapshot();
	if(!environment.step(castQuicksand).accepted)
		throw std::runtime_error("VCMI rejected the generated Quicksand hero spell action");
	const auto postCastHash = environment.stateHash();
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Battle ended while resolving the native Quicksand spell");
	std::vector<const SpellCreatedObstacle *> quicksands;
	for(const auto & obstacle : battle->obstacles)
		if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
			spellObstacle && spellObstacle->ID == static_cast<int32_t>(SpellID::QUICKSAND))
			quicksands.push_back(spellObstacle);
	if(quicksands.size() != 4)
		throw std::runtime_error("Native base-level Quicksand did not create its four configured obstacles");
	std::set<int32_t> quicksandIDs;
	std::set<int32_t> quicksandHexes;
	for(const auto * quicksand : quicksands)
	{
		if(quicksand->removeOnTrigger || !quicksand->hidden || quicksand->revealed || !quicksand->trap
			|| !quicksand->passable || quicksand->turnsRemaining != -1)
			throw std::runtime_error("Native Quicksand creation lost its hidden persistent trap state");
		quicksandIDs.insert(quicksand->uniqueID);
		for(const auto & hex : quicksand->getAffectedTiles())
			quicksandHexes.insert(hex.toInt());
	}
	if(quicksandHexes.empty())
		throw std::runtime_error("Native Quicksand creation produced no affected hexes");
	const auto postCast = environment.snapshot();
	auto clone = environment.clone();
	if(clone->stateHash() != postCastHash || clone->legalActions().empty())
		throw std::runtime_error("Cross-runtime clone did not preserve native Quicksand obstacles");
	environment.restore(preCast);
	if(environment.stateHash() != preCastHash || !environment.step(castQuicksand).accepted
		|| environment.stateHash() != postCastHash)
		throw std::runtime_error("Native Quicksand spell creation did not replay from its pre-cast snapshot");
	environment.restore(postCast);

	BattleSnapshot revealParent;
	BattleAction revealAction;
	uint64_t revealParentHash = 0;
	uint64_t revealChildHash = 0;
	bool revealedQuicksand = false;
	for(int decision = 0; decision < 128 && !revealedQuicksand; ++decision)
	{
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			break;
		const auto actions = environment.legalActions();
		if(actions.empty())
			break;
		const auto * active = battle->battleActiveUnit();
		const auto * activeStack = active ? battle->battleGetStackByID(active->unitId()) : nullptr;
		if(!activeStack)
			throw std::runtime_error("Quicksand reveal fixture lost its active stack");
		const BattleAction * selected = nullptr;
		if(activeStack->unitSide() == BattleSide::DEFENDER)
		{
			int currentDistance = std::numeric_limits<int>::max();
			for(const int32_t hex : quicksandHexes)
				currentDistance = std::min(currentDistance, static_cast<int>(BattleHex::getDistance(activeStack->getPosition(), BattleHex(hex))));
			int bestDistance = currentDistance;
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::WALK || action.target.empty())
					continue;
				const BattleHex destination = action.target.front().hexValue;
				if(quicksandHexes.contains(destination.toInt()))
				{
					selected = &action;
					break;
				}
				int distance = std::numeric_limits<int>::max();
				for(const int32_t hex : quicksandHexes)
					distance = std::min(distance, static_cast<int>(BattleHex::getDistance(destination, BattleHex(hex))));
				if(distance < bestDistance)
				{
					bestDistance = distance;
					selected = &action;
				}
			}
		}
		if(!selected)
		{
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("Quicksand reveal fixture found no legal move or DEFEND action");
			selected = &*defend;
		}
		const auto parent = environment.snapshot();
		const auto parentHash = environment.stateHash();
		revealAction = *selected;
		if(!environment.step(revealAction).accepted)
			throw std::runtime_error("VCMI rejected a native action while approaching Quicksand");
		battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
		if(!battle)
			throw std::runtime_error("Battle ended while a stack approached Quicksand");
		for(const auto & obstacle : battle->obstacles)
			if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
				spellObstacle && quicksandIDs.contains(spellObstacle->uniqueID) && spellObstacle->revealed)
			{
				if(spellObstacle->removeOnTrigger)
					throw std::runtime_error("Revealed Quicksand was removed instead of remaining in battle state");
				revealedQuicksand = true;
				revealParent = parent;
				revealParentHash = parentHash;
				revealChildHash = environment.stateHash();
				break;
			}
	}
	if(!revealedQuicksand)
		throw std::runtime_error("Defender did not reveal a native Quicksand obstacle within 128 decisions");
	environment.restore(revealParent);
	if(environment.stateHash() != revealParentHash || !environment.step(revealAction).accepted
		|| environment.stateHash() != revealChildHash)
		throw std::runtime_error("Native Quicksand reveal did not replay identically after snapshot restore");
}

struct SearchTraversalMetrics
{
	uint64_t nodes = 0;
	uint64_t candidates = 0;
	std::chrono::steady_clock::duration elapsed{};
	std::chrono::steady_clock::duration legalActionsElapsed{};
	std::chrono::steady_clock::duration observationElapsed{};
	std::chrono::steady_clock::duration stepElapsed{};
	std::chrono::steady_clock::duration undoElapsed{};
	std::chrono::steady_clock::duration restoredRootLegalActionsElapsed{};
	std::vector<BattleAction> actionTrace;
};

struct MovementGeometryMetrics
{
	int samples = 0;
	int pathDistance = 0;
	std::chrono::steady_clock::duration accessibilityElapsed{};
	std::chrono::steady_clock::duration pathElapsed{};
};

struct BattleFinishedMetrics
{
	int samples = 0;
	std::chrono::steady_clock::duration cachedElapsed{};
	std::chrono::steady_clock::duration invalidatedElapsed{};
};

struct TurnOrderMetrics
{
	int samples = 0;
	std::chrono::steady_clock::duration cachedElapsed{};
	std::chrono::steady_clock::duration invalidatedElapsed{};
};

struct TurnOrderGetterMetrics
{
	int samples = 0;
	std::array<std::chrono::steady_clock::duration, 5> elapsed{};
	std::array<int64_t, 5> checksums{};
};

static SearchTraversalMetrics benchmarkSearchTraversal(BattleGymEnvironment & environment,
	int rollouts, int maxDepth, uint64_t policySeed, bool includeBonusDetails = true)
{
	const auto rootHash = environment.stateHash();
	std::mt19937_64 policyRandom(policySeed);
	std::vector<BattleAction> path;
	path.reserve(maxDepth);
	SearchTraversalMetrics result;
	for(int rollout = 0; rollout < rollouts; ++rollout)
	{
		path.clear();
		const auto traversalStart = std::chrono::steady_clock::now();
		for(int depth = 0; depth < maxDepth; ++depth)
		{
			auto phaseStart = std::chrono::steady_clock::now();
			const auto & actions = environment.session().legalActionsView();
			result.legalActionsElapsed += std::chrono::steady_clock::now() - phaseStart;
			if(actions.empty())
				break;
			phaseStart = std::chrono::steady_clock::now();
			(void)environment.observation(false, false, includeBonusDetails);
			result.observationElapsed += std::chrono::steady_clock::now() - phaseStart;
			result.candidates += actions.size();
			const auto action = actions[policyRandom() % actions.size()];
			phaseStart = std::chrono::steady_clock::now();
			const auto transition = environment.step(action);
			result.stepElapsed += std::chrono::steady_clock::now() - phaseStart;
			if(!transition.accepted)
				throw std::runtime_error("C++ search-path benchmark selected an action rejected by VCMI");
			path.push_back(action);
			++result.nodes;
			if(transition.terminated || transition.truncated)
				break;
		}
		const auto undoStart = std::chrono::steady_clock::now();
		for(size_t depth = path.size(); depth > 0; --depth)
			if(!environment.undo())
				throw std::runtime_error("C++ search-path benchmark could not unwind its native decision stack");
		result.undoElapsed += std::chrono::steady_clock::now() - undoStart;
		result.elapsed += std::chrono::steady_clock::now() - traversalStart;
		if(environment.stateHash() != rootHash)
			throw std::runtime_error("C++ search-path benchmark failed to restore its root decision state");
	}
	return result;
}

/// Measure rollouts that keep one caller-owned root snapshot and restore it
/// once per path, rather than snapshotting/restoring at every decision.
static SearchTraversalMetrics benchmarkForwardSearchTraversal(BattleGymEnvironment & environment,
	int rollouts, int maxDepth, uint64_t policySeed, bool preserveRootLegalActions, bool includeBonusDetails)
{
	const auto setupStart = std::chrono::steady_clock::now();
	auto phaseStart = std::chrono::steady_clock::now();
	const size_t rootActionCount = environment.session().legalActionsView().size();
	SearchTraversalMetrics result;
	result.legalActionsElapsed += std::chrono::steady_clock::now() - phaseStart;
	const auto root = environment.snapshot(preserveRootLegalActions);
	result.elapsed += std::chrono::steady_clock::now() - setupStart;
	const auto rootHash = environment.stateHash();
	std::mt19937_64 policyRandom(policySeed);
	result.actionTrace.reserve(static_cast<size_t>(rollouts) * static_cast<size_t>(maxDepth));
	for(int rollout = 0; rollout < rollouts; ++rollout)
	{
		const auto traversalStart = std::chrono::steady_clock::now();
		for(int depth = 0; depth < maxDepth; ++depth)
		{
			phaseStart = std::chrono::steady_clock::now();
			const auto & actions = environment.session().legalActionsView();
			const auto actionQueryElapsed = std::chrono::steady_clock::now() - phaseStart;
			result.legalActionsElapsed += actionQueryElapsed;
			if(depth == 0 && rollout > 0)
			{
				result.restoredRootLegalActionsElapsed += actionQueryElapsed;
				if(actions.size() != rootActionCount)
					throw std::runtime_error("Restoring the root snapshot changed its cached legal-action count");
			}
			if(actions.empty())
				break;
			phaseStart = std::chrono::steady_clock::now();
			(void)environment.observation(false, false, includeBonusDetails);
			result.observationElapsed += std::chrono::steady_clock::now() - phaseStart;
			result.candidates += actions.size();
			const size_t actionIndex = static_cast<size_t>(policyRandom() % actions.size());
			result.actionTrace.emplace_back(actions[actionIndex]);
			phaseStart = std::chrono::steady_clock::now();
			const auto transition = environment.stepForward(actionIndex);
			result.stepElapsed += std::chrono::steady_clock::now() - phaseStart;
			if(!transition.accepted)
				throw std::runtime_error("Forward search selected an action rejected before VCMI processing");
			++result.nodes;
			if(transition.terminated || transition.truncated)
				break;
		}
		const auto restoreStart = std::chrono::steady_clock::now();
		environment.restore(root);
		result.undoElapsed += std::chrono::steady_clock::now() - restoreStart;
		result.elapsed += std::chrono::steady_clock::now() - traversalStart;
		if(environment.stateHash() != rootHash)
			throw std::runtime_error("Forward search failed to restore its caller-owned root snapshot");
	}
	return result;
}

/// Time the official, read-only movement geometry queries used by VCMI's
/// native moveStack() path, keeping the battle unchanged.
static MovementGeometryMetrics benchmarkMovementGeometry(BattleGymEnvironment & environment, int samples)
{
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Movement geometry benchmark has no active battle");
	const auto & actions = environment.session().legalActionsView();
	const auto action = std::find_if(actions.begin(), actions.end(), [](const BattleAction & candidate)
	{
		return candidate.actionType == EActionType::WALK && !candidate.target.empty();
	});
	if(action == actions.end())
		throw std::runtime_error("Movement geometry benchmark has no legal WALK action");
	const auto rootHash = environment.stateHash();
	const auto * stack = battle->battleGetStackByID(action->stackNumber);
	if(!stack)
		throw std::runtime_error("Movement geometry benchmark cannot find its moving stack");
	const BattleHex destination = action->target.front().hexValue;
	MovementGeometryMetrics result;
	for(int sample = 0; sample < samples; ++sample)
	{
		auto start = std::chrono::steady_clock::now();
		const auto accessibility = battle->getAccessibility(stack);
		result.accessibilityElapsed += std::chrono::steady_clock::now() - start;
		if(!accessibility.accessible(destination, stack))
			throw std::runtime_error("Official accessibility query rejected the legal WALK destination");

		start = std::chrono::steady_clock::now();
		const auto path = battle->getPath(stack->getPosition(), destination, stack);
		result.pathElapsed += std::chrono::steady_clock::now() - start;
		if(path.first.empty() || path.second <= 0)
			throw std::runtime_error("Official path query could not reach the legal WALK destination");
		result.pathDistance = path.second;
		++result.samples;
	}
	if(environment.stateHash() != rootHash)
		throw std::runtime_error("Read-only movement geometry benchmark changed the battle state");
	return result;
}

/// Measure the native terminal check with warm bonus caches and after
/// invalidating the battle bonus-tree versions as a movement does.
static BattleFinishedMetrics benchmarkBattleFinished(BattleGymEnvironment & environment, int samples)
{
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Battle-finished benchmark has no active battle");
	const auto rootHash = environment.stateHash();
	BattleFinishedMetrics result;
	for(int sample = 0; sample < samples; ++sample)
	{
		auto start = std::chrono::steady_clock::now();
		if(battle->battleIsFinished())
			throw std::runtime_error("Battle-finished benchmark unexpectedly found a terminal state");
		result.cachedElapsed += std::chrono::steady_clock::now() - start;

		battle->nodeHasChanged();
		start = std::chrono::steady_clock::now();
		if(battle->battleIsFinished())
			throw std::runtime_error("Invalidated battle-finished benchmark unexpectedly found a terminal state");
		result.invalidatedElapsed += std::chrono::steady_clock::now() - start;
		++result.samples;
	}
	if(environment.stateHash() != rootHash)
		throw std::runtime_error("Battle-finished cache benchmark changed the battle state");
	return result;
}

/// Time the native next-unit turn queue with warm bonus caches and after
/// invalidating the battle bonus-tree versions as a movement does.
static TurnOrderMetrics benchmarkTurnOrder(BattleGymEnvironment & environment, int samples)
{
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Turn-order benchmark has no active battle");
	const auto rootHash = environment.stateHash();
	TurnOrderMetrics result;
	const battle::Unit * expectedNext = nullptr;
	for(int sample = 0; sample < samples; ++sample)
	{
		std::vector<battle::Units> turns;
		auto start = std::chrono::steady_clock::now();
		battle->battleGetTurnOrder(turns, 1, 0, -1);
		result.cachedElapsed += std::chrono::steady_clock::now() - start;
		if(turns.empty() || turns.front().empty())
			throw std::runtime_error("Native turn-order benchmark returned no next unit");
		const auto * next = turns.front().front();
		if(expectedNext && expectedNext != next)
			throw std::runtime_error("Native turn-order result changed in an unchanged battle state");
		expectedNext = next;

		battle->nodeHasChanged();
		turns.clear();
		start = std::chrono::steady_clock::now();
		battle->battleGetTurnOrder(turns, 1, 0, -1);
		result.invalidatedElapsed += std::chrono::steady_clock::now() - start;
		if(turns.empty() || turns.front().empty() || turns.front().front() != expectedNext)
			throw std::runtime_error("Invalidated native turn-order query changed its next unit");
		++result.samples;
	}
	if(environment.stateHash() != rootHash)
		throw std::runtime_error("Turn-order cache benchmark changed the battle state");
	return result;
}

template<typename Getter>
static std::chrono::steady_clock::duration benchmarkInvalidatedTurnOrderGetter(
	BattleInfo & battle, int samples, Getter getter, int64_t & checksum)
{
	std::chrono::steady_clock::duration elapsed{};
	for(int sample = 0; sample < samples; ++sample)
	{
		battle.nodeHasChanged();
		const auto start = std::chrono::steady_clock::now();
		for(const auto & unit : battle.stacks)
			checksum += getter(*unit);
		elapsed += std::chrono::steady_clock::now() - start;
	}
	return elapsed;
}

/// Measure the bonus-backed unit getters used by battleGetTurnOrder after
/// invalidation, isolating them from its filtering and phase-sort work.
static TurnOrderGetterMetrics benchmarkTurnOrderGetters(BattleGymEnvironment & environment, int samples)
{
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle)
		throw std::runtime_error("Turn-order getter benchmark has no active battle");
	const auto rootHash = environment.stateHash();
	TurnOrderGetterMetrics result;
	result.samples = samples;
	result.elapsed[0] = benchmarkInvalidatedTurnOrderGetter(*battle, samples,
		[](const battle::Unit & unit) { return unit.willMove(100000); }, result.checksums[0]);
	result.elapsed[1] = benchmarkInvalidatedTurnOrderGetter(*battle, samples,
		[](const battle::Unit & unit) { return unit.willMove(); }, result.checksums[1]);
	result.elapsed[2] = benchmarkInvalidatedTurnOrderGetter(*battle, samples,
		[](const battle::Unit & unit) { return unit.canMove(1); }, result.checksums[2]);
	result.elapsed[3] = benchmarkInvalidatedTurnOrderGetter(*battle, samples,
		[](const battle::Unit & unit) { return unit.battleQueuePhase(0); }, result.checksums[3]);
	result.elapsed[4] = benchmarkInvalidatedTurnOrderGetter(*battle, samples,
		[](const battle::Unit & unit) { return unit.getInitiative(0); }, result.checksums[4]);
	if(environment.stateHash() != rootHash)
		throw std::runtime_error("Turn-order getter benchmark changed the battle state");
	return result;
}

static void printSearchTraversalMetrics(const char * fixture, int rollouts, int maxDepth,
	const SearchTraversalMetrics & metrics)
{
	const double elapsedSeconds = std::chrono::duration<double>(metrics.elapsed).count();
	std::cout << "search_fixture=" << fixture
		<< " search_rollouts=" << rollouts
		<< " search_depth_limit=" << maxDepth
		<< " search_nodes=" << metrics.nodes
		<< " search_candidates_per_node=" << (metrics.nodes ? static_cast<double>(metrics.candidates) / metrics.nodes : 0.0)
		<< " search_legal_observation_step_undo_us="
			<< (metrics.nodes ? std::chrono::duration<double, std::micro>(metrics.elapsed).count() / metrics.nodes : 0.0)
		<< " search_legal_actions_us="
			<< (metrics.nodes ? std::chrono::duration<double, std::micro>(metrics.legalActionsElapsed).count() / metrics.nodes : 0.0)
		<< " search_observation_us="
			<< (metrics.nodes ? std::chrono::duration<double, std::micro>(metrics.observationElapsed).count() / metrics.nodes : 0.0)
		<< " search_apply_us="
			<< (metrics.nodes ? std::chrono::duration<double, std::micro>(metrics.stepElapsed).count() / metrics.nodes : 0.0)
		<< " search_unwind_us="
			<< (metrics.nodes ? std::chrono::duration<double, std::micro>(metrics.undoElapsed).count() / metrics.nodes : 0.0)
		<< " search_restored_root_legal_actions_us="
			<< (rollouts > 1 ? std::chrono::duration<double, std::micro>(
				metrics.restoredRootLegalActionsElapsed).count() / (rollouts - 1) : 0.0)
		<< " search_nodes_per_second=" << (elapsedSeconds > 0.0 ? metrics.nodes / elapsedSeconds : 0.0)
		<< " search_root_restore=identical\n";
}

static void printLegalActionProfile(const char * fixture, const BattleGymLegalActionProfile & profile)
{
	if(profile.calls == 0)
		return;
	const auto averageMicroseconds = [calls = profile.calls](uint64_t nanoseconds)
	{
		return static_cast<double>(nanoseconds) / static_cast<double>(calls) / 1000.0;
	};
	std::cout << "legal_action_profile=" << fixture
		<< " calls=" << profile.calls
		<< " total_us=" << averageMicroseconds(profile.totalNanoseconds)
		<< " availability_us=" << averageMicroseconds(profile.availabilityNanoseconds)
		<< " fixed_us=" << averageMicroseconds(profile.fixedActionNanoseconds)
		<< " movement_us=" << averageMicroseconds(profile.movementNanoseconds)
		<< " movement_reachability_us_per_legal_action="
			<< averageMicroseconds(profile.movementReachabilityNanoseconds)
		<< " movement_reachability_calls=" << profile.movementReachabilityCalls
		<< " movement_reachability_us_per_call="
			<< (profile.movementReachabilityCalls
				? static_cast<double>(profile.movementReachabilityNanoseconds)
					/ static_cast<double>(profile.movementReachabilityCalls) / 1000.0
				: 0.0)
		<< " movement_enumeration_us=" << averageMicroseconds(profile.movementEnumerationNanoseconds)
		<< " melee_us=" << averageMicroseconds(profile.meleeNanoseconds)
		<< " melee_target_filter_us=" << averageMicroseconds(profile.meleeTargetFilterNanoseconds)
		<< " melee_direction_stage_us=" << averageMicroseconds(profile.meleeDirectionStageNanoseconds)
		<< " melee_origin_prefilter_us=" << averageMicroseconds(profile.meleeOriginPrefilterNanoseconds)
		<< " melee_origin_prefilter_calls_per_call="
			<< static_cast<double>(profile.meleeOriginPrefilterCalls) / profile.calls
		<< " melee_origin_prefilter_available_per_call="
			<< static_cast<double>(profile.meleeOriginPrefilterAvailable) / profile.calls
		<< " melee_from_hex_us=" << averageMicroseconds(profile.meleeFromHexNanoseconds)
		<< " melee_targets_per_call=" << static_cast<double>(profile.meleeTargetsExamined) / profile.calls
		<< " melee_attackable_targets_per_call=" << static_cast<double>(profile.meleeTargetsAttackable) / profile.calls
		<< " melee_directions_per_call=" << static_cast<double>(profile.meleeDirectionsChecked) / profile.calls
		<< " melee_geometry_accepts_per_call=" << static_cast<double>(profile.meleeGeometryAccepted) / profile.calls
		<< " melee_from_hex_calls_per_call=" << static_cast<double>(profile.meleeFromHexCalls) / profile.calls
		<< " melee_candidate_actions_per_call=" << static_cast<double>(profile.meleeActions) / profile.calls
		<< " ranged_us=" << averageMicroseconds(profile.rangedNanoseconds)
		<< " supporting_us=" << averageMicroseconds(profile.supportingNanoseconds)
		<< " walk_cast_us=" << averageMicroseconds(profile.walkAndCastNanoseconds)
		<< " hero_spells_us=" << averageMicroseconds(profile.heroSpellNanoseconds)
		<< " result_storage_us=" << averageMicroseconds(profile.resultStorageNanoseconds)
		<< " unclassified_us=" << averageMicroseconds(profile.totalNanoseconds
			- profile.availabilityNanoseconds - profile.fixedActionNanoseconds - profile.movementNanoseconds
			- profile.meleeNanoseconds - profile.rangedNanoseconds - profile.supportingNanoseconds
			- profile.walkAndCastNanoseconds - profile.heroSpellNanoseconds - profile.resultStorageNanoseconds)
		<< " candidates_per_call=" << static_cast<double>(profile.candidateActions) / profile.calls
		<< " retained_per_call=" << static_cast<double>(profile.retainedActions) / profile.calls
		<< " duplicates_per_call=" << static_cast<double>(profile.duplicateActions) / profile.calls
		<< '\n';
}

static void printObservationProfile(const char * fixture, const BattleGymObservationProfile & profile)
{
	if(profile.calls == 0)
		return;
	const auto averageMicroseconds = [calls = profile.calls](uint64_t nanoseconds)
	{
		return static_cast<double>(nanoseconds) / static_cast<double>(calls) / 1000.0;
	};
	std::cout << "observation_profile=" << fixture
		<< " calls=" << profile.calls
		<< " total_us=" << averageMicroseconds(profile.totalNanoseconds)
		<< " context_us=" << averageMicroseconds(profile.contextNanoseconds)
		<< " unit_identity_us=" << averageMicroseconds(profile.unitIdentityNanoseconds)
		<< " unit_health_us=" << averageMicroseconds(profile.unitHealthNanoseconds)
		<< " unit_stats_us=" << averageMicroseconds(profile.unitStatNanoseconds)
		<< " unit_damage_us=" << averageMicroseconds(profile.unitDamageNanoseconds)
		<< " unit_ranged_us=" << averageMicroseconds(profile.unitRangedNanoseconds)
		<< " unit_attack_count_us=" << averageMicroseconds(profile.unitAttackCountNanoseconds)
		<< " unit_retaliation_us=" << averageMicroseconds(profile.unitRetaliationNanoseconds)
		<< " unit_runtime_us=" << averageMicroseconds(profile.unitRuntimeNanoseconds)
		<< " active_spells_us=" << averageMicroseconds(profile.activeSpellNanoseconds)
		<< " bonus_details_us=" << averageMicroseconds(profile.bonusDetailNanoseconds)
		<< " unit_container_us=" << averageMicroseconds(profile.unitContainerNanoseconds)
		<< " obstacles_us=" << averageMicroseconds(profile.obstacleNanoseconds)
		<< " siege_us=" << averageMicroseconds(profile.siegeNanoseconds)
		<< " side_fields_us=" << averageMicroseconds(profile.sideNanoseconds)
		<< " hero_spell_catalog_us=" << averageMicroseconds(profile.heroSpellNanoseconds)
		<< " bonus_graph_us=" << averageMicroseconds(profile.graphNanoseconds)
		<< '\n';
}

static void printForwardTransitionProfile(const char * fixture,
	const BattleGymForwardTransitionProfile & profile)
{
	if(profile.calls == 0)
		return;
	const auto averageMicroseconds = [calls = profile.calls](uint64_t nanoseconds)
	{
		return static_cast<double>(nanoseconds) / static_cast<double>(calls) / 1000.0;
	};
	std::cout << "forward_transition_profile=" << fixture
		<< " calls=" << profile.calls
		<< " total_us=" << averageMicroseconds(profile.totalNanoseconds)
		<< " preparation_us=" << averageMicroseconds(profile.preparationNanoseconds)
		<< " native_action_us=" << averageMicroseconds(profile.nativeActionNanoseconds)
		<< " post_action_us=" << averageMicroseconds(profile.postActionNanoseconds)
		<< " result_us=" << averageMicroseconds(profile.resultNanoseconds)
		<< " native_action_type_mean_us=";
	static constexpr std::array<const char *, BattleGymForwardTransitionProfile::actionTypeCount> actionTypeNames{
		"no_action", "end_tactic_phase", "retreat", "surrender", "hero_spell", "walk", "wait", "defend",
		"walk_and_attack", "shoot", "catapult", "monster_spell", "bad_morale", "stack_heal", "walk_and_cast"};
	bool first = true;
	for(size_t index = 0; index < BattleGymForwardTransitionProfile::actionTypeCount; ++index)
	{
		if(profile.nativeActionCalls[index] == 0)
			continue;
		const double actionAverageMicroseconds = static_cast<double>(
			profile.nativeActionNanosecondsByType[index]) / profile.nativeActionCalls[index] / 1000.0;
		std::cout << (first ? "" : ",") << actionTypeNames[index] << ':' << profile.nativeActionCalls[index] << ':'
			<< actionAverageMicroseconds;
		first = false;
	}
	std::cout << '\n';
}

static void printPackApplyProfile(const char * fixture, const BattleGymPackApplyProfile & profile,
	uint64_t transitions)
{
	if(profile.calls == 0 || transitions == 0)
		return;
	std::cout << "pack_apply_profile=" << fixture
		<< " total_calls=" << profile.calls
		<< " calls_per_transition=" << static_cast<double>(profile.calls) / transitions
		<< " apply_us_per_transition="
			<< std::chrono::duration<double, std::micro>(std::chrono::nanoseconds(profile.nanoseconds)).count() / transitions
		<< '\n';
}

static void verifyHeroSpellObservationMatchesNativeCatalog(BattleGymEnvironment & environment)
{
	const auto observation = environment.observation();
	const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle || !LIBRARY || !LIBRARY->spellh)
		throw std::runtime_error("Cannot audit hero spell observation without native battle spell data");
	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		std::vector<int32_t> expected;
		const auto * hero = battle->getSideHero(side);
		if(hero)
			for(const auto & spell : LIBRARY->spellh->objects)
				if(spell->isCombat() && !spell->isSpecial() && !spell->isCreatureAbility()
					&& hero->canCastThisSpell(spell.get()))
					expected.push_back(spell->id.getNum());
		if(expected != observation.heroSpells[static_cast<size_t>(side)])
			throw std::runtime_error("Optimized hero spell observation differs from pinned VCMI catalog eligibility");
	}
}

static void verifyHeroSpellBonusSources(BattleGymEnvironment & environment)
{
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	auto * hero = battle ? const_cast<CGHeroInstance *>(battle->getSideHero(BattleSide::ATTACKER)) : nullptr;
	if(!hero)
		throw std::runtime_error("Hero spell source fixture has no attacker hero");
	const BonusSourceID fixtureSource(BonusCustomSource(175));
	auto verifySource = [&](BonusType type, BonusSubtypeID subtype)
	{
		hero->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, type,
			BonusSource::OTHER, 1, fixtureSource, subtype));
		verifyHeroSpellObservationMatchesNativeCatalog(environment);
		hero->removeBonuses(Selector::source(BonusSource::OTHER, fixtureSource));
		verifyHeroSpellObservationMatchesNativeCatalog(environment);
	};
	verifySource(BonusType::SPELL, BonusSubtypeID(SpellID(SpellID::FIREBALL)));
	verifySource(BonusType::SPELLS_OF_SCHOOL, BonusSubtypeID(SpellSchool::FIRE));
	verifySource(BonusType::SPELLS_OF_LEVEL, BonusSubtypeID(BonusCustomSubtype::spellLevel(2)));
}

static void verifyInitialObstacleOverrides(GameLibrary & library)
{
	const auto baseConfig = BattleGymScenarioConfig::defaultFixture();
	auto baseRuntime = createBattleGymRuntime(library, baseConfig, 0x175, {.finishTacticsPhase = true});
	auto * baseBattle = baseRuntime->gameState().getBattle(baseRuntime->battleID());
	if(!baseBattle)
		throw std::runtime_error("Obstacle override fixture lost its VCMI battle");

	std::optional<BattleGymObstacleOverride> selected;
	const auto accessibility = baseBattle->getAccessibility();
	for(const auto & info : library.obstacleHandler->objects)
	{
		if(!info || info->isAbsoluteObstacle
			|| !info->isAppropriate(baseBattle->battleTerrainType(), baseBattle->battleGetBattlefieldType()))
			continue;
		for(int hex = 0; hex < GameConstants::BFIELD_SIZE && !selected; ++hex)
		{
			const BattleHex position(hex);
			if(!position.isAvailable() || info->height >= position.getY()
				|| position.getX() + info->width > GameConstants::BFIELD_WIDTH - 2)
				continue;
			const auto affected = info->getBlocked(position);
			const bool valid = std::all_of(affected.begin(), affected.end(), [&](const BattleHex & blocked)
			{
				return blocked.isValid() && accessibility[blocked.toInt()] != EAccessibility::UNAVAILABLE
					&& blocked.getX() > 2 && blocked.getX() < GameConstants::BFIELD_WIDTH - 3;
			});
			if(valid)
				selected = BattleGymObstacleOverride{info->getId().getNum(), hex};
		}
		if(selected)
			break;
	}
	if(!selected)
		throw std::runtime_error("The loaded VCMI catalog has no usual obstacle suitable for the fixture battlefield");
	std::optional<int32_t> absoluteObstacleID;
	for(const auto & info : library.obstacleHandler->objects)
		if(info && info->isAbsoluteObstacle
			&& info->isAppropriate(baseBattle->battleTerrainType(), baseBattle->battleGetBattlefieldType()))
		{
			absoluteObstacleID = info->getId().getNum();
			break;
		}
	if(!absoluteObstacleID)
		throw std::runtime_error("The loaded VCMI catalog has no absolute obstacle suitable for the fixture battlefield");

	auto configured = baseConfig;
	configured.battlefieldId = baseBattle->battleGetBattlefieldType().getNum();
	configured.obstacleOverrides = std::vector<BattleGymObstacleOverride>{*selected};
	BattleGymEnvironment::RuntimeFactory factory = [&library](const BattleGymScenarioConfig & scenario, uint64_t seed)
	{
		return createBattleGymRuntime(library, scenario, seed, {.finishTacticsPhase = true});
	};
	BattleGymEnvironment environment(factory, configured, 0x175);
	auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
	if(!battle || battle->obstacles.size() != 1
		|| battle->obstacles.front()->ID != selected->obstacleId
		|| battle->obstacles.front()->pos.toInt() != selected->position)
		throw std::runtime_error("VCMI did not install the configured static obstacle ID and position");
	const auto parentHash = environment.stateHash();
	const auto parentActions = environment.legalActions();
	if(parentActions.empty() || !environment.step(parentActions.front()).accepted || !environment.undo()
		|| environment.stateHash() != parentHash)
		throw std::runtime_error("Configured obstacle battle did not preserve native step/undo state");

	auto absoluteConfig = configured;
	absoluteConfig.obstacleOverrides = std::vector<BattleGymObstacleOverride>{{*absoluteObstacleID, BattleHex::INVALID}};
	BattleGymEnvironment absoluteEnvironment(factory, absoluteConfig, 0x175);
	auto * absoluteBattle = absoluteEnvironment.runtime().gameState().getBattle(absoluteEnvironment.runtime().battleID());
	if(!absoluteBattle || absoluteBattle->obstacles.size() != 1
		|| absoluteBattle->obstacles.front()->ID != *absoluteObstacleID
		|| absoluteBattle->obstacles.front()->obstacleType != CObstacleInstance::ABSOLUTE_OBSTACLE
		|| absoluteBattle->obstacles.front()->pos.isValid())
		throw std::runtime_error("VCMI did not install the configured absolute obstacle from its catalog coordinates");
	const auto absoluteHash = absoluteEnvironment.stateHash();
	const auto absoluteActions = absoluteEnvironment.legalActions();
	if(absoluteActions.empty() || !absoluteEnvironment.step(absoluteActions.front()).accepted
		|| !absoluteEnvironment.undo() || absoluteEnvironment.stateHash() != absoluteHash)
		throw std::runtime_error("Configured absolute-obstacle battle did not preserve native step/undo state");

	auto noObstacles = configured;
	noObstacles.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment emptyEnvironment(factory, noObstacles, 0x175);
	if(!emptyEnvironment.runtime().gameState().getBattle(emptyEnvironment.runtime().battleID())->obstacles.empty())
		throw std::runtime_error("An explicitly empty obstacle override did not suppress random static obstacles");
	const auto emptyHash = emptyEnvironment.stateHash();
	bool incompatibleRejected = false;
	try
	{
		emptyEnvironment.restore(environment.snapshot());
	}
	catch(const std::invalid_argument &)
	{
		incompatibleRejected = true;
	}
	if(!incompatibleRejected || emptyEnvironment.stateHash() != emptyHash)
		throw std::runtime_error("Obstacle override mismatch was not rejected atomically during snapshot restore");
}

static void verifyResetFailureAtomicity(const BattleGymEnvironment::RuntimeFactory & factory,
	const BattleGymScenarioConfig & config)
{
	BattleGymEnvironment environment(factory, config, 0x175);
	const uint64_t originalHash = environment.stateHash();
	const uint64_t originalConfig = environment.scenarioConfig().compatibilityFingerprint();
	const auto originalActions = serializeBattleActions(environment.legalActions());
	const auto originalSeed = environment.seed();
	auto verifyRejectedReset = [&](BattleGymScenarioConfig invalid, uint64_t attemptedSeed, const char * label)
	{
		bool rejected = false;
		try
		{
			(void)environment.reset(invalid, attemptedSeed);
		}
		catch(const std::invalid_argument &)
		{
			rejected = true;
		}
		if(!rejected || environment.stateHash() != originalHash
			|| environment.scenarioConfig().compatibilityFingerprint() != originalConfig
			|| environment.seed() != originalSeed
			|| serializeBattleActions(environment.legalActions()) != originalActions)
			throw std::runtime_error(std::string("Failed ") + label
				+ " reset changed the live Gym state, scenario, seed, or action list");
	};
	auto invalidHero = config;
	invalidHero.attacker.hero.mana = std::numeric_limits<int32_t>::max();
	verifyRejectedReset(std::move(invalidHero), 0x176, "invalid-hero");
	auto invalidPrimarySkill = config;
	invalidPrimarySkill.attacker.hero.primarySkills[0] = -2;
	verifyRejectedReset(std::move(invalidPrimarySkill), 0x177, "invalid-primary-skill");
	auto invalidCreature = config;
	invalidCreature.attacker.army.front().creatureId = std::numeric_limits<int32_t>::max();
	verifyRejectedReset(std::move(invalidCreature), 0x178, "invalid-creature");
	auto invalidLayout = config;
	invalidLayout.layoutName = "missing-native-layout";
	verifyRejectedReset(std::move(invalidLayout), 0x17a, "invalid-layout");

	BattleGymEnvironment expected(factory, config, 0x179);
	(void)environment.reset(config, 0x179);
	if(environment.stateHash() != expected.stateHash()
		|| serializeBattleActions(environment.legalActions()) != serializeBattleActions(expected.legalActions()))
		throw std::runtime_error("A valid Gym reset after failed resets diverged from a fresh seeded runtime");
	std::cout << "single_reset_failure_atomicity=invalid_hero_mana_primary_skill_creature_and_layout_preserve_state_config_seed\n";
}

static void verifyNativeBattleLayouts(const BattleGymEnvironment::RuntimeFactory & factory,
	const BattleGymScenarioConfig & defaultConfig)
{
	BattleGymEnvironment defaultEnvironment(factory, defaultConfig, 0x180);
	const auto defaultHash = defaultEnvironment.stateHash();

	auto narrowConfig = defaultConfig;
	narrowConfig.layoutName = "creatureBankNarrow";
	BattleGymEnvironment narrowEnvironment(factory, narrowConfig, 0x180);
	const auto narrow = narrowEnvironment.observation();
	if(narrow.layoutUnitPositions[0][0] != 57 || narrow.layoutUnitPositions[1][0] != 15
		|| narrow.layoutFlags != std::array<bool, 2>{false, false})
		throw std::runtime_error("The Gym did not use VCMI's native creatureBankNarrow combat layout");

	auto wideConfig = defaultConfig;
	wideConfig.layoutName = "creatureBankWide";
	BattleGymEnvironment wideEnvironment(factory, wideConfig, 0x180);
	const auto wide = wideEnvironment.observation();
	if(wide.layoutUnitPositions[0][0] != 57 || wide.layoutUnitPositions[1][0] != 15
		|| narrow.layoutUnitPositions[1][2] != 172 || wide.layoutUnitPositions[1][2] != 171
		|| wide.layoutFlags != std::array<bool, 2>{false, false})
		throw std::runtime_error("The Gym did not use VCMI's native creatureBankWide combat layout");

	bool incompatibleLayoutRejected = false;
	try
	{
		defaultEnvironment.restore(narrowEnvironment.snapshot());
	}
	catch(const std::invalid_argument &)
	{
		incompatibleLayoutRejected = true;
	}
	if(!incompatibleLayoutRejected || defaultEnvironment.stateHash() != defaultHash)
		throw std::runtime_error("Snapshot compatibility ignored the selected native combat layout");
	std::cout << "native_layouts=default_creatureBankNarrow_creatureBankWide_fingerprinted_and_observed\n";
}

static void verifyRuntimeContentCompatibility(const BattleGymEnvironment::RuntimeFactory & factory,
	const BattleGymScenarioConfig & scenario)
{
	constexpr uint64_t seed = 0xC017E17;
	BattleGymEnvironment source(factory, scenario, seed);
	BattleGymEnvironment matchingTarget(factory, scenario, seed);
	const uint64_t contentFingerprint = source.runtime().contentCompatibilityFingerprint();
	if(contentFingerprint == 0 || matchingTarget.runtime().contentCompatibilityFingerprint() != contentFingerprint)
		throw std::runtime_error("Equivalent VCMI content libraries produced different snapshot compatibility fingerprints");

	const auto parentSnapshot = source.snapshot();
	const uint64_t parentHash = source.stateHash();
	matchingTarget.restore(parentSnapshot);
	if(matchingTarget.stateHash() != parentHash
		|| serializeBattleActions(matchingTarget.legalActions()) != serializeBattleActions(source.legalActions()))
		throw std::runtime_error("Matching content-library snapshot transfer changed state or legal actions");

	BattleGymEnvironment::RuntimeFactory changedContentFactory = [factory, contentFingerprint](
		const BattleGymScenarioConfig & config, uint64_t runtimeSeed)
	{
		auto runtime = factory(config, runtimeSeed);
		return std::make_unique<BattleGymFingerprintOverrideRuntime>(std::move(runtime), contentFingerprint ^ 1ull);
	};
	BattleGymEnvironment changedContentTarget(changedContentFactory, scenario, seed);
	const uint64_t targetHash = changedContentTarget.stateHash();
	const auto targetActions = serializeBattleActions(changedContentTarget.legalActions());
	bool incompatibleContentRejected = false;
	try
	{
		changedContentTarget.restore(parentSnapshot);
	}
	catch(const std::invalid_argument &)
	{
		incompatibleContentRejected = true;
	}
	if(!incompatibleContentRejected || changedContentTarget.stateHash() != targetHash
		|| serializeBattleActions(changedContentTarget.legalActions()) != targetActions)
		throw std::runtime_error("Restore accepted a mismatched content fingerprint or changed its target before rejection");
	std::cout << "snapshot_content_compatibility=matching_transfer_identical_mismatched_preflight_rejected\n";
}

int main(int argc, char ** argv)
try
{
	std::cout << std::unitbuf;
	auditDenseSnapshotPointerGuard();
	const bool auditAutomaticBadMorale = argc > 1 && std::string(argv[1]) == "--audit-automatic-bad-morale";
	const bool auditAutomaticGoodMorale = argc > 1 && std::string(argv[1]) == "--audit-automatic-good-morale";
	const bool auditAttackLuck = argc > 1 && std::string(argv[1]) == "--audit-attack-luck";
	const bool auditDeathBlow = argc > 1 && std::string(argv[1]) == "--audit-death-blow";
	const bool auditBallistaDoubleDamage = argc > 1
		&& std::string(argv[1]) == "--audit-ballista-double-damage";
	const bool auditLifeDrain = argc > 1 && std::string(argv[1]) == "--audit-life-drain";
	const bool auditSpellLikeAttack = argc > 1 && std::string(argv[1]) == "--audit-attack-spell-like";
	const bool auditAutomaticFearSkip = argc > 1 && std::string(argv[1]) == "--audit-automatic-fear-skip";
	const bool auditAutomaticBerserk = argc > 1 && std::string(argv[1]) == "--audit-automatic-berserk";
	const bool auditAutomaticCpuControl = argc > 1 && std::string(argv[1]) == "--audit-automatic-cpu-control";
	const bool auditAutomaticCatapult = argc > 1 && std::string(argv[1]) == "--audit-automatic-catapult";
	const bool auditAutomaticFirstAid = argc > 1 && std::string(argv[1]) == "--audit-automatic-first-aid";
	const bool auditCoreCreatureRoster = argc > 1 && std::string(argv[1]) == "--audit-core-creatures";
	const bool auditHeroCatalog = argc > 1 && std::string(argv[1]) == "--audit-hero-catalog";
	const bool auditSkillArtifactCross = argc > 1 && std::string(argv[1]) == "--audit-skill-artifact-cross";
	const bool auditHeroCreatureCross = argc > 1 && std::string(argv[1]) == "--audit-hero-creature-cross";
	const bool auditHeroArtifactCross = argc > 1 && std::string(argv[1]) == "--audit-hero-artifact-cross";
	const bool auditHeroSkillCross = argc > 1 && std::string(argv[1]) == "--audit-hero-skill-cross";
	const bool auditHeroCreatureArtifactSkillPairs = argc > 1
		&& std::string(argv[1]) == "--audit-hero-creature-artifact-skill-pairs";
	const bool auditCreatureSpellCross = argc > 1 && std::string(argv[1]) == "--audit-creature-spell-cross";
	const bool auditCreatureSpellTargetCross = argc > 1
		&& std::string(argv[1]) == "--audit-creature-spell-target-cross";
	const bool auditArtifactSpellCross = argc > 1 && std::string(argv[1]) == "--audit-artifact-spell-cross";
	const bool auditArtifactPairCross = argc > 1 && std::string(argv[1]) == "--audit-artifact-pair-cross";
	const bool auditArtifactTripleCover = argc > 1 && std::string(argv[1]) == "--audit-artifact-triple-cover";
	const bool auditCombinedArtifacts = argc > 1 && std::string(argv[1]) == "--audit-combined-artifacts";
	const bool auditCombinedArtifactCross = argc > 1 && std::string(argv[1]) == "--audit-combined-artifact-cross";
	const bool auditCombinedArtifactCreaturePairs = argc > 1
		&& std::string(argv[1]) == "--audit-combined-artifact-creature-pairs";
	const bool auditSkillSpellCross = argc > 1 && std::string(argv[1]) == "--audit-skill-spell-cross";
	const bool auditTerrainSpellCross = argc > 1 && std::string(argv[1]) == "--audit-terrain-spell-cross";
	const bool auditObstacleSpellCross = argc > 1 && std::string(argv[1]) == "--audit-obstacle-spell-cross";
	const bool auditSiegeSpellCross = argc > 1 && std::string(argv[1]) == "--audit-siege-spell-cross";
	const bool auditHeroSpellCross = argc > 1 && std::string(argv[1]) == "--audit-hero-spell-cross";
	const bool auditSiegeCatalog = argc > 1 && std::string(argv[1]) == "--audit-siege-catalog";
	const bool auditCreatureSiegeCross = argc > 1 && std::string(argv[1]) == "--audit-creature-siege-cross";
	const bool auditHeroSiegeCross = argc > 1 && std::string(argv[1]) == "--audit-hero-siege-cross";
	const bool auditArtifactSiegeCross = argc > 1 && std::string(argv[1]) == "--audit-artifact-siege-cross";
	const bool auditArtifactPairSiegeCross = argc > 1
		&& std::string(argv[1]) == "--audit-artifact-pair-siege-cross";
	const bool auditCombinedArtifactSiegeCross = argc > 1
		&& std::string(argv[1]) == "--audit-combined-artifact-siege-cross";
	const bool auditCombinedArtifactHeroSiegeCross = argc > 1
		&& std::string(argv[1]) == "--audit-combined-artifact-hero-siege-cross";
	const int requestedSteps = (auditAutomaticBadMorale || auditAutomaticGoodMorale || auditAttackLuck || auditDeathBlow
		|| auditBallistaDoubleDamage || auditLifeDrain || auditSpellLikeAttack
		|| auditAutomaticFearSkip || auditAutomaticBerserk
		|| auditAutomaticCpuControl || auditAutomaticCatapult || auditAutomaticFirstAid
		|| auditCoreCreatureRoster || auditHeroCatalog || auditSkillArtifactCross
		|| auditHeroCreatureCross || auditHeroArtifactCross || auditHeroSkillCross
		|| auditHeroCreatureArtifactSkillPairs
		|| auditCreatureSpellCross || auditCreatureSpellTargetCross
		|| auditArtifactSpellCross
		|| auditArtifactPairCross
		|| auditArtifactTripleCover
		|| auditCombinedArtifacts
		|| auditCombinedArtifactCross
		|| auditCombinedArtifactCreaturePairs
		|| auditSkillSpellCross
		|| auditTerrainSpellCross || auditObstacleSpellCross || auditSiegeSpellCross || auditHeroSpellCross
		|| auditSiegeCatalog || auditCreatureSiegeCross || auditHeroSiegeCross
		|| auditArtifactSiegeCross || auditArtifactPairSiegeCross
		|| auditCombinedArtifactSiegeCross || auditCombinedArtifactHeroSiegeCross) ? 1000
		: argc > 1 ? std::max(1, std::stoi(argv[1])) : 1000;

	const auto contentLoadStart = std::chrono::steady_clock::now();
	GameLibrary & library = initializeBattleGymContent();
	const auto contentLoadElapsed = std::chrono::steady_clock::now() - contentLoadStart;
	if(auditAutomaticBadMorale)
	{
		auditAutomaticBadMoraleReplay(library);
		return 0;
	}
	if(auditAutomaticGoodMorale)
	{
		auditAutomaticGoodMoraleReplay(library);
		return 0;
	}
	if(auditAttackLuck)
	{
		auditAttackLuckReplay(library);
		return 0;
	}
	if(auditDeathBlow)
	{
		auditDeathBlowReplay(library);
		return 0;
	}
	if(auditBallistaDoubleDamage)
	{
		auditBallistaDoubleDamageReplay(library);
		return 0;
	}
	if(auditLifeDrain)
	{
		auditLifeDrainReplay(library);
		return 0;
	}
	if(auditSpellLikeAttack)
	{
		auditSpellLikeAttackReplay(library);
		return 0;
	}
	if(auditAutomaticFearSkip)
	{
		auditAutomaticFearSkipReplay(library);
		return 0;
	}
	if(auditAutomaticBerserk)
	{
		auditAutomaticBerserkReplay(library);
		return 0;
	}
	if(auditAutomaticCpuControl)
	{
		auditAutomaticCpuControlledReplay(library);
		return 0;
	}
	if(auditAutomaticCatapult)
	{
		auditAutomaticCatapultReplay(library);
		return 0;
	}
	if(auditAutomaticFirstAid)
	{
		auditAutomaticFirstAidTentReplay(library);
		return 0;
	}
	verifyInitialObstacleOverrides(library);
	verifyWeightedCreatureSpellSelection(library);
	verifyNativeSpellObstacleLifecycle(library);
	verifyNativeTemporarySpellObstacleSnapshots(library);
	verifyNativeMoatLifecycle(library);
	verifyNativeRemoveObstacleLifecycle(library);
	verifyNativeQuicksandReveal(library);
	std::cout << "weighted_spell_selection=single_native_weighted_result pure_enumeration=identical"
		<< " initial_static_obstacle_override=usual_and_absolute_setup_step_undo_verified_empty_list_clears"
		<< " snapshot_clone_branch_replay=identical native_spell_obstacle_lifecycle=created_damaged_triggered_removed_replayed"
		<< " native_temporary_spell_obstacles=force_field_movement_fire_wall_damage_and_round_expiry_replayed"
		<< " native_town_moats=9_factions_8_trigger_variants_damage_movement_snapshot_replay"
		<< " native_remove_obstacle=base_usual_advanced_fire_wall_expert_selected_spell_except_moat_replayed"
		<< " native_expert_dispel=castle_moat_preserved_tower_mine_moat_removed_replayed"
		<< " native_quicksand_reveal=created_revealed_persistent_replayed"
		<< " hero_spell_catalog=full_scan_and_bonus_sources_equivalent\n";

	int tacticsGymActions = 0;
	ActionTargetAuditCounts tacticsTargetAudit;
	std::set<EActionType> tacticsActionTypes;
	const BattleGymScenarioConfig defaultScenario = BattleGymScenarioConfig::defaultFixture();
	const uint64_t defaultScenarioFingerprint = defaultScenario.compatibilityFingerprint();
	BattleGymEnvironment::RuntimeFactory runtimeFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
	};
	verifyResetFailureAtomicity(runtimeFactory, defaultScenario);
	verifyNativeBattleLayouts(runtimeFactory, defaultScenario);
	verifyRuntimeContentCompatibility(runtimeFactory, defaultScenario);
	// Drive a complete, ordinary victory through the same native candidate-action
	// path exposed to policies. This fixture deliberately discovers creatures from
	// the pinned core catalog instead of relying on IDs from a later VCMI version.
	std::vector<const Creature *> strongCoreCreatures;
	const Creature * fragileCoreCreature = nullptr;
	library.creatures()->forEach([&](const Creature * creature, bool &)
	{
		if(!creature || creature->getModScope() != "core" || creature->getBaseHitPoints() <= 0
			|| creature->getFightValue() <= 0)
			return;
		switch(creature->getId().getNum())
		{
		case CreatureID::CATAPULT:
		case CreatureID::BALLISTA:
		case CreatureID::FIRST_AID_TENT:
		case CreatureID::AMMO_CART:
		case CreatureID::ARROW_TOWERS:
			return;
		default:
			break;
		}
		strongCoreCreatures.push_back(creature);
		if(!fragileCoreCreature || creature->getBaseHitPoints() < fragileCoreCreature->getBaseHitPoints()
			|| (creature->getBaseHitPoints() == fragileCoreCreature->getBaseHitPoints()
				&& creature->getFightValue() < fragileCoreCreature->getFightValue()))
			fragileCoreCreature = creature;
	});
	std::sort(strongCoreCreatures.begin(), strongCoreCreatures.end(), [](const Creature * left, const Creature * right)
	{
		if(left->getFightValue() != right->getFightValue())
			return left->getFightValue() > right->getFightValue();
		if(left->getBaseSpeed() != right->getBaseSpeed())
			return left->getBaseSpeed() > right->getBaseSpeed();
		return left->getId().getNum() < right->getId().getNum();
	});
	if(strongCoreCreatures.size() < 2 || !fragileCoreCreature
		|| strongCoreCreatures[0] == fragileCoreCreature || strongCoreCreatures[1] == fragileCoreCreature)
		throw std::runtime_error("Could not select two distinct strong core creatures and a fragile core creature for the native NORMAL-result fixture");
	BattleGymScenarioConfig normalVictoryScenario;
	normalVictoryScenario.attacker.army = {
		{strongCoreCreatures[0]->getId().getNum(), 25},
		{strongCoreCreatures[1]->getId().getNum(), 25}};
	for(int slot = 0; slot < GameConstants::ARMY_SIZE; ++slot)
		normalVictoryScenario.defender.army.push_back({fragileCoreCreature->getId().getNum(), 1});
	normalVictoryScenario.attacker.hero.included = false;
	normalVictoryScenario.defender.hero.included = false;
	normalVictoryScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
	BattleGymEnvironment normalVictory(runtimeFactory, normalVictoryScenario, 0x175);
	const auto normalVictoryParent = normalVictory.snapshot();
	const auto normalVictoryParentHash = normalVictory.stateHash();
	std::vector<BattleAction> normalVictoryBranch;
	std::vector<uint64_t> normalVictoryBranchHashes;
	BattleGymStepResult normalVictoryTerminal;
	for(int decision = 0; decision < 256; ++decision)
	{
		verifyBattleIsFinishedMatchesOfficialReference(normalVictory);
		const auto observation = normalVictory.observation();
		const auto actions = normalVictory.legalActions();
		if(actions.empty())
			throw std::runtime_error("Native NORMAL-result fixture ran out of legal actions before victory");
		const BattleAction * selected = nullptr;
		if(observation.currentSide == static_cast<int8_t>(BattleSide::ATTACKER))
		{
			for(const auto & action : actions)
				if(action.actionType == EActionType::WALK_AND_ATTACK || action.actionType == EActionType::SHOOT)
				{
					selected = &action;
					break;
				}
			if(!selected)
			{
				const auto active = std::find_if(observation.units.begin(), observation.units.end(), [&](const auto & unit)
				{
					return unit.alive && static_cast<int64_t>(unit.id) == observation.activeStackId;
				});
				const auto target = std::find_if(observation.units.begin(), observation.units.end(), [](const auto & unit)
				{
					return unit.alive && unit.side == static_cast<int8_t>(BattleSide::DEFENDER);
				});
				if(active != observation.units.end() && target != observation.units.end())
				{
					uint16_t bestDistance = std::numeric_limits<uint16_t>::max();
					for(const auto & action : actions)
					{
						if(action.actionType != EActionType::WALK || action.target.empty())
							continue;
						const uint16_t distance = BattleHex::getDistance(action.target.front().hexValue,
							BattleHex(static_cast<si16>(target->position)));
						if(distance < bestDistance)
						{
							bestDistance = distance;
							selected = &action;
						}
					}
				}
			}
		}
		if(!selected)
		{
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("Native NORMAL-result fixture could not choose a defensive/legal action");
			selected = &*defend;
		}
		const BattleAction chosen = *selected;
		const auto stepResult = normalVictory.step(chosen);
		verifyBattleIsFinishedMatchesOfficialReference(normalVictory);
		if(!stepResult.accepted)
			throw std::runtime_error("VCMI rejected a candidate action in the native NORMAL-result fixture");
		normalVictoryBranch.push_back(chosen);
		normalVictoryBranchHashes.push_back(normalVictory.stateHash());
		if(stepResult.terminated)
		{
			normalVictoryTerminal = stepResult;
			break;
		}
	}
	if(!normalVictoryTerminal.terminated || normalVictoryTerminal.truncated
		|| normalVictoryBranch.size() < 8 || normalVictory.observation().round < 2
		|| normalVictoryTerminal.resultType != static_cast<int8_t>(EBattleResult::NORMAL)
		|| normalVictoryTerminal.winner != static_cast<int8_t>(BattleSide::ATTACKER)
		|| normalVictoryTerminal.casualties[static_cast<size_t>(BattleSide::DEFENDER)].empty()
		|| normalVictoryTerminal.experience[static_cast<size_t>(BattleSide::ATTACKER)] <= 0)
		throw std::runtime_error("Gym NORMAL victory omitted its native result type, winner, defender casualties, or attacker experience");
	std::optional<BattleResult> nativeNormalResult;
	for(const auto & query : normalVictory.runtime().gameHandler().queries->allQueries())
	{
		const auto battleQuery = std::dynamic_pointer_cast<CBattleQuery>(query);
		if(battleQuery && battleQuery->battleID == normalVictory.runtime().battleID() && battleQuery->result)
		{
			nativeNormalResult = battleQuery->result;
			break;
		}
	}
	if(!nativeNormalResult || nativeNormalResult->result != EBattleResult::NORMAL
		|| static_cast<int8_t>(nativeNormalResult->winner) != normalVictoryTerminal.winner)
		throw std::runtime_error("Gym NORMAL-result fields differ from VCMI's native BattleResult");
	for(const auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		if(static_cast<int64_t>(nativeNormalResult->exp[side])
			!= normalVictoryTerminal.experience[static_cast<size_t>(side)])
			throw std::runtime_error("Gym experience values differ from VCMI's native BattleResult");
		std::vector<std::array<int32_t, 2>> nativeCasualties;
		for(const auto & [creatureID, count] : nativeNormalResult->casualties[side])
			nativeCasualties.push_back({creatureID.getNum(), count});
		if(nativeCasualties != normalVictoryTerminal.casualties[static_cast<size_t>(side)])
			throw std::runtime_error("Gym casualty entries differ from VCMI's native BattleResult");
	}
	const uint64_t normalVictoryTerminalHash = normalVictory.stateHash();
	const auto normalVictoryTerminalSnapshot = normalVictory.snapshot();
	for(size_t step = normalVictoryBranch.size(); step > 0; --step)
	{
		if(!normalVictory.undo())
			throw std::runtime_error("NORMAL victory branch could not undo every native decision");
		const uint64_t expectedHash = step == 1 ? normalVictoryParentHash : normalVictoryBranchHashes[step - 2];
		if(normalVictory.stateHash() != expectedHash)
			throw std::runtime_error("Undo changed an intermediate state in the multi-step NORMAL victory branch");
	}
	if(normalVictory.stateHash() != normalVictoryParentHash)
		throw std::runtime_error("Undoing the NORMAL victory branch did not return to its root snapshot");
	normalVictory.restore(normalVictoryTerminalSnapshot);
	if(normalVictory.stateHash() != normalVictoryTerminalHash)
		throw std::runtime_error("Restoring the terminal NORMAL-result snapshot changed its state");
	normalVictory.restore(normalVictoryParent);
	if(normalVictory.stateHash() != normalVictoryParentHash)
		throw std::runtime_error("Restoring the NORMAL-result fixture root snapshot changed its state");
	for(size_t step = 0; step < normalVictoryBranch.size(); ++step)
	{
		const auto replayed = normalVictory.step(normalVictoryBranch[step]);
		if(!replayed.accepted)
			throw std::runtime_error("Snapshot replay rejected an action in the native NORMAL-result branch");
		if(normalVictory.stateHash() != normalVictoryBranchHashes[step])
			throw std::runtime_error("Snapshot replay diverged at an intermediate state in the NORMAL victory branch");
	}
	if(normalVictory.stateHash() != normalVictoryTerminalHash)
		throw std::runtime_error("Snapshot replay changed the native NORMAL-result terminal state");
	std::cout << "bonus_collection_reference_checks=" << bonusCollectionReferenceChecks << " result=identical\n";
	std::cout << "native_normal_result=verified result_type=NORMAL winner=ATTACKER casualties=matched"
		<< " experience=" << normalVictoryTerminal.experience[static_cast<size_t>(BattleSide::ATTACKER)]
		<< " branch_actions=" << normalVictoryBranch.size() << " branch_rounds=" << normalVictory.observation().round
		<< " undo_all=identical snapshot_replay=identical"
		<< " attacker_creatures=" << strongCoreCreatures[0]->getJsonKey() << ',' << strongCoreCreatures[1]->getJsonKey()
		<< " defender_creature=" << fragileCoreCreature->getJsonKey() << '\n';
	if(auditSkillArtifactCross)
	{
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		if(skills.empty() || artifacts.empty())
			throw std::runtime_error("Skill/artifact cross audit found an empty core catalog");
		size_t fixtures = 0;
		size_t candidateCount = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(const auto & skill : skills)
		{
			for(const int32_t artifactID : artifacts)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.hero.tacticsSkill = 0;
				if(skill.tactics)
					scenario.attacker.hero.tacticsSkill = skill.level;
				else
					scenario.attacker.hero.secondarySkills = {{skill.id, skill.level}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifactID};
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(runtimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Skill/artifact cross fixture has no legal VCMI actions");
				candidateCount += actions;
				const auto currentTargets = verifyActionTargetCompleteness(environment, true);
				targetCounts.tried += currentTargets.tried;
				targetCounts.accepted += currentTargets.accepted;
				++fixtures;
			}
			std::cout << "skill_artifact_group skill=" << skill.id << " level=" << skill.level
				<< " fixtures=" << artifacts.size() << " cumulative=" << fixtures << '\n';
		}
		std::cout << "skill_artifact_cross_setups=" << fixtures
			<< " core_skills=" << skills.size() << " core_hero_artifacts=" << artifacts.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " omitted=0 replay=identical\n";
		return 0;
	}
	if(auditHeroCreatureCross)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<const Creature *> creatures;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				return; // VCMI creates these through hero equipment or siege setup.
			default:
				break;
			}
			creatures.push_back(creature);
		});
		if(heroes.empty() || creatures.empty())
			throw std::runtime_error("Hero/creature cross audit found an empty core catalog");

		BattleGymEnvironment::RuntimeFactory heroCreatureRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		const auto * targetAuditHero = heroes.front();
		const auto * targetAuditCreature = creatures.front();
		for(const auto * hero : heroes)
		{
			for(const auto * creature : creatures)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{creature->getId().getNum(), 20}};
				scenario.defender.army = scenario.attacker.army;
				scenario.attacker.hero.included = true;
				scenario.attacker.hero.heroTypeId = hero->getId().getNum();
				scenario.attacker.hero.tacticsSkill = 0;
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(heroCreatureRuntimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const auto actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Hero/creature cross fixture has no legal actions for "
						+ hero->getJsonKey() + " with " + creature->getJsonKey());
				candidateCount += actions;

				// The full cross-product checks native observation and action application.
				// Exhaustive target probing is limited to one complete catalog row and column;
				// standalone hero and creature audits cover the remaining marginals.
				if(hero == targetAuditHero || creature == targetAuditCreature)
				{
					const auto parentActions = environment.legalActions();
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Hero/creature clone changed native state or actions for "
							+ hero->getJsonKey() + " with " + creature->getJsonKey());
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Hero/creature clone rejected its first forward candidate");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash)
						throw std::runtime_error("Hero/creature snapshot restore changed its parent state");
					const auto replay = clone->step(parentActions.front());
					if(!replay.accepted || clone->stateHash() != childHash)
						throw std::runtime_error("Hero/creature snapshot replay changed its child state");
					++snapshotCloneReplayFixtures;

					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Hero/creature candidate apply/undo changed the parent state for "
						+ hero->getJsonKey() + " with " + creature->getJsonKey());
				++fixtures;
			}
			if(fixtures % (creatures.size() * 16) == 0 || fixtures == heroes.size() * creatures.size())
				std::cout << "hero_creature_progress heroes=" << (fixtures / creatures.size())
					<< '/' << heroes.size() << " fixtures=" << fixtures << '\n';
		}
		std::cout << "hero_creature_cross_setups=" << fixtures
			<< " core_heroes=" << heroes.size() << " core_creatures=" << creatures.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditHeroArtifactCross)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		if(heroes.empty() || artifacts.empty())
			throw std::runtime_error("Hero/artifact cross audit found an empty core catalog");

		BattleGymEnvironment::RuntimeFactory heroArtifactRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		const auto * targetAuditHero = heroes.front();
		const int32_t targetAuditArtifact = artifacts.front();
		for(const auto * hero : heroes)
		{
			for(const int32_t artifactID : artifacts)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.included = true;
				scenario.attacker.hero.heroTypeId = hero->getId().getNum();
				scenario.attacker.hero.tacticsSkill = 0;
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifactID};
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(heroArtifactRuntimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const auto actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Hero/artifact cross fixture has no legal actions for "
						+ hero->getJsonKey() + " with artifact " + std::to_string(artifactID));
				candidateCount += actions;

				// Exhaustively probe one complete hero row and artifact column. The full
				// matrix still validates native bonuses, spells, actions, and rollback.
				if(hero == targetAuditHero || artifactID == targetAuditArtifact)
				{
					const auto parentActions = environment.legalActions();
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Hero/artifact clone changed native state or actions for "
							+ hero->getJsonKey() + " with artifact " + std::to_string(artifactID));
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Hero/artifact clone rejected its first forward candidate");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash)
						throw std::runtime_error("Hero/artifact snapshot restore changed its parent state");
					const auto replay = clone->step(parentActions.front());
					if(!replay.accepted || clone->stateHash() != childHash)
						throw std::runtime_error("Hero/artifact snapshot replay changed its child state");
					++snapshotCloneReplayFixtures;

					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Hero/artifact candidate apply/undo changed its parent state for "
						+ hero->getJsonKey() + " with artifact " + std::to_string(artifactID));
				++fixtures;
			}
			if(fixtures % (artifacts.size() * 16) == 0 || fixtures == heroes.size() * artifacts.size())
				std::cout << "hero_artifact_progress heroes=" << (fixtures / artifacts.size())
					<< '/' << heroes.size() << " fixtures=" << fixtures << '\n';
		}
		std::cout << "hero_artifact_cross_setups=" << fixtures
			<< " core_heroes=" << heroes.size() << " core_hero_artifacts=" << artifacts.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditHeroSkillCross)
	{
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		if(heroes.empty() || skills.empty())
			throw std::runtime_error("Hero/skill cross audit found an empty core catalog");

		BattleGymEnvironment::RuntimeFactory heroSkillRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		const auto * targetAuditHero = heroes.front();
		const SkillSetup targetAuditSkill = skills.front();
		for(const auto * hero : heroes)
		{
			for(const auto & skill : skills)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.included = true;
				scenario.attacker.hero.heroTypeId = hero->getId().getNum();
				scenario.attacker.hero.tacticsSkill = skill.tactics ? skill.level : 0;
				if(!skill.tactics)
					scenario.attacker.hero.secondarySkills = {{skill.id, skill.level}};
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(heroSkillRuntimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const auto actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Hero/skill cross fixture has no legal actions for "
						+ hero->getJsonKey() + " with skill " + std::to_string(skill.id)
						+ " level " + std::to_string(skill.level));
				candidateCount += actions;

				if(hero == targetAuditHero || (skill.id == targetAuditSkill.id
					&& skill.level == targetAuditSkill.level))
				{
					const auto parentActions = environment.legalActions();
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Hero/skill clone changed native state or actions for "
							+ hero->getJsonKey() + " with skill " + std::to_string(skill.id));
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Hero/skill clone rejected its first forward candidate");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash)
						throw std::runtime_error("Hero/skill snapshot restore changed its parent state");
					const auto replay = clone->step(parentActions.front());
					if(!replay.accepted || clone->stateHash() != childHash)
						throw std::runtime_error("Hero/skill snapshot replay changed its child state");
					++snapshotCloneReplayFixtures;

					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Hero/skill candidate apply/undo changed its parent state for "
						+ hero->getJsonKey() + " with skill " + std::to_string(skill.id));
				++fixtures;
			}
			if(fixtures % (skills.size() * 16) == 0 || fixtures == heroes.size() * skills.size())
				std::cout << "hero_skill_progress heroes=" << (fixtures / skills.size())
					<< '/' << heroes.size() << " fixtures=" << fixtures << '\n';
		}
		std::cout << "hero_skill_cross_setups=" << fixtures
			<< " core_heroes=" << heroes.size() << " core_skill_levels=" << skills.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditHeroCreatureArtifactSkillPairs)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<const Creature *> creatures;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				return;
			default:
				break;
			}
			creatures.push_back(creature);
		});
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		if(heroes.size() != 163 || creatures.size() != 145 || artifacts.size() != 120 || skills.size() != 84)
			throw std::runtime_error("Pinned core catalogs changed; pairwise audit assignment needs review");

		BattleGymEnvironment::RuntimeFactory crossRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<size_t, size_t>> heroCreaturePairs;
		std::set<std::pair<size_t, size_t>> heroArtifactPairs;
		std::set<std::pair<size_t, size_t>> heroSkillPairs;
		std::set<std::pair<size_t, size_t>> creatureArtifactPairs;
		std::set<std::pair<size_t, size_t>> creatureSkillPairs;
		std::set<std::pair<size_t, size_t>> artifactSkillPairs;
		for(size_t heroIndex = 0; heroIndex < heroes.size(); ++heroIndex)
		{
			for(size_t creatureIndex = 0; creatureIndex < creatures.size(); ++creatureIndex)
			{
				const size_t artifactIndex = (heroIndex + creatureIndex) % artifacts.size();
				const size_t skillIndex = (heroIndex + creatureIndex) % skills.size();
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{creatures[creatureIndex]->getId().getNum(), 20}};
				scenario.defender.army = scenario.attacker.army;
				scenario.attacker.hero.included = true;
				scenario.attacker.hero.heroTypeId = heroes[heroIndex]->getId().getNum();
				scenario.attacker.hero.tacticsSkill = skills[skillIndex].tactics ? skills[skillIndex].level : 0;
				if(!skills[skillIndex].tactics)
					scenario.attacker.hero.secondarySkills = {{skills[skillIndex].id, skills[skillIndex].level}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifacts[artifactIndex]};
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(crossRuntimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Hero/creature/artifact/skill pairwise fixture has no legal actions");
				candidateCount += actions;
				heroCreaturePairs.emplace(heroIndex, creatureIndex);
				heroArtifactPairs.emplace(heroIndex, artifactIndex);
				heroSkillPairs.emplace(heroIndex, skillIndex);
				creatureArtifactPairs.emplace(creatureIndex, artifactIndex);
				creatureSkillPairs.emplace(creatureIndex, skillIndex);
				artifactSkillPairs.emplace(artifactIndex, skillIndex);

				// The full matrix validates every pairwise level combination by candidate apply/undo.
				// A full first row and column also receive the expensive target and clone replay checks.
				if(heroIndex == 0 || creatureIndex == 0)
				{
					const auto parentActions = environment.legalActions();
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Pairwise hero/creature/artifact/skill clone changed actions or parent hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Pairwise hero/creature/artifact/skill clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash)
						throw std::runtime_error("Pairwise hero/creature/artifact/skill restore changed the parent hash");
					const auto replay = clone->step(parentActions.front());
					if(!replay.accepted || clone->stateHash() != childHash)
						throw std::runtime_error("Pairwise hero/creature/artifact/skill replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Pairwise hero/creature/artifact/skill apply/undo changed its parent hash");
				++fixtures;
			}
			if(fixtures % (creatures.size() * 16) == 0 || fixtures == heroes.size() * creatures.size())
				std::cout << "hero_creature_artifact_skill_progress heroes=" << fixtures / creatures.size()
					<< '/' << heroes.size() << " fixtures=" << fixtures << '\n';
		}
		size_t additionalArtifactSkillFixtures = 0;
		for(size_t artifactIndex = 0; artifactIndex < artifacts.size(); ++artifactIndex)
		{
			for(size_t skillIndex = 0; skillIndex < skills.size(); ++skillIndex)
			{
				if(artifactSkillPairs.contains({artifactIndex, skillIndex}))
					continue;
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{creatures.front()->getId().getNum(), 20}};
				scenario.defender.army = scenario.attacker.army;
				scenario.attacker.hero.included = true;
				scenario.attacker.hero.heroTypeId = heroes.front()->getId().getNum();
				scenario.attacker.hero.tacticsSkill = skills[skillIndex].tactics ? skills[skillIndex].level : 0;
				if(!skills[skillIndex].tactics)
					scenario.attacker.hero.secondarySkills = {{skills[skillIndex].id, skills[skillIndex].level}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifacts[artifactIndex]};
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(crossRuntimeFactory, scenario, 0x175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Missing artifact/skill pair fixture has no legal actions");
				candidateCount += actions;
				heroCreaturePairs.emplace(0, 0);
				heroArtifactPairs.emplace(0, artifactIndex);
				heroSkillPairs.emplace(0, skillIndex);
				creatureArtifactPairs.emplace(0, artifactIndex);
				creatureSkillPairs.emplace(0, skillIndex);
				artifactSkillPairs.emplace(artifactIndex, skillIndex);

				if(additionalArtifactSkillFixtures % 256 == 0)
				{
					const auto parentActions = environment.legalActions();
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Artifact/skill supplement clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Artifact/skill supplement clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					const uint64_t restoredHash = clone->stateHash();
					const auto replay = clone->step(parentActions.front());
					const uint64_t replayHash = clone->stateHash();
					if(restoredHash != parentHash || !replay.accepted || replayHash != childHash)
					{
						std::ostringstream details;
						details << "Artifact/skill supplement snapshot replay mismatch artifact=" << artifacts[artifactIndex]
							<< " skill=" << skills[skillIndex].id << ':' << skills[skillIndex].level
							<< " parent=" << parentHash << " restored=" << restoredHash
							<< " forward_child=" << childHash << " replay_child=" << replayHash
							<< " accepted=" << replay.accepted;
						throw std::runtime_error(details.str());
					}
					++snapshotCloneReplayFixtures;
					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Artifact/skill supplement apply/undo changed its parent hash");
				++additionalArtifactSkillFixtures;
				++fixtures;
			}
		}
		if(heroCreaturePairs.size() != heroes.size() * creatures.size()
			|| heroArtifactPairs.size() != heroes.size() * artifacts.size()
			|| heroSkillPairs.size() != heroes.size() * skills.size()
			|| creatureArtifactPairs.size() != creatures.size() * artifacts.size()
			|| creatureSkillPairs.size() != creatures.size() * skills.size()
			|| artifactSkillPairs.size() != artifacts.size() * skills.size())
			throw std::runtime_error("Pairwise hero/creature/artifact/skill assignment missed a core catalog pair");
		std::cout << "hero_creature_artifact_skill_pairwise_setups=" << fixtures
			<< " core_heroes=" << heroes.size() << " core_creatures=" << creatures.size()
			<< " core_hero_artifacts=" << artifacts.size() << " core_skill_levels=" << skills.size()
			<< " additional_artifact_skill_setups=" << additionalArtifactSkillFixtures
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " pairwise_combinations=" << heroCreaturePairs.size() + heroArtifactPairs.size()
				+ heroSkillPairs.size() + creatureArtifactPairs.size() + creatureSkillPairs.size()
				+ artifactSkillPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCreatureSpellCross || auditCreatureSpellTargetCross)
	{
		std::vector<const Creature *> creatures;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				return;
			default:
				break;
			}
			creatures.push_back(creature);
		});
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(creatures.size() != 145 || spells.size() != 59)
			throw std::runtime_error("Pinned core catalogs changed; creature/spell audit needs review");

		BattleGymEnvironment::RuntimeFactory creatureSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<size_t, size_t>> creatureSpellPairs;
		for(size_t spellIndex = 0; spellIndex < spells.size(); ++spellIndex)
		{
			for(size_t creatureIndex = 0; creatureIndex < creatures.size(); ++creatureIndex)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{creatures[creatureIndex]->getId().getNum(), 20}};
				scenario.defender.army = scenario.attacker.army;
				auto configureSpellHero = [&](BattleGymHeroConfig & hero)
				{
					hero.spellbook = true;
					hero.spells = {spells[spellIndex]};
					hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
					hero.primarySkills[2] = 100;
					hero.primarySkills[3] = 100;
					hero.fullMana = true;
				};
				configureSpellHero(scenario.attacker.hero);
				configureSpellHero(scenario.defender.hero);
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(creatureSpellRuntimeFactory, scenario, 0xC5E1 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Creature/spell fixture has no legal actions for creature "
						+ creatures[creatureIndex]->getJsonKey() + " and spell "
						+ std::to_string(spells[spellIndex]));
				candidateCount += acceptedCandidates;
				heroSpellCandidates += std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::HERO_SPELL;
				});
				creatureSpellPairs.emplace(creatureIndex, spellIndex);

				// The exhaustive mode probes all targets in every creature/spell pair.
				if(auditCreatureSpellTargetCross || spellIndex == 0 || creatureIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Creature/spell clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Creature/spell clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Creature/spell snapshot restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, false);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Creature/spell candidate apply/undo changed its parent hash");
				++fixtures;
			}
			std::cout << "creature_spell_progress spell=" << spells[spellIndex]
				<< " fixtures=" << fixtures << '/' << creatures.size() * spells.size() << '\n';
		}
		if(creatureSpellPairs.size() != creatures.size() * spells.size())
			throw std::runtime_error("Creature/spell audit missed a core catalog pair");
		std::cout << "creature_spell_cross_setups=" << fixtures
			<< " core_creatures=" << creatures.size() << " core_combat_spells=" << spells.size()
			<< " target_audit_scope=" << (auditCreatureSpellTargetCross ? "all_pairs" : "spell_row_and_creature_column")
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " creature_spell_pairs=" << creatureSpellPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditArtifactSpellCross)
	{
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(artifacts.size() != 120 || spells.size() != 59)
			throw std::runtime_error("Pinned core catalogs changed; artifact/spell audit needs review");

		BattleGymEnvironment::RuntimeFactory artifactSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<size_t, size_t>> artifactSpellPairs;
		for(size_t artifactIndex = 0; artifactIndex < artifacts.size(); ++artifactIndex)
		{
			for(size_t spellIndex = 0; spellIndex < spells.size(); ++spellIndex)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifacts[artifactIndex]};
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				auto configureSpellHero = [&](BattleGymHeroConfig & hero)
				{
					hero.spellbook = true;
					hero.spells = {spells[spellIndex]};
					hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
					hero.primarySkills[2] = 100;
					hero.primarySkills[3] = 100;
					hero.fullMana = true;
				};
				configureSpellHero(scenario.attacker.hero);
				configureSpellHero(scenario.defender.hero);
				BattleGymEnvironment environment(artifactSpellRuntimeFactory, scenario, 0xA275 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				const auto & attackerArtifacts = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
				if(std::none_of(attackerArtifacts.begin(), attackerArtifacts.end(), [&](const auto & artifact)
					{ return artifact[1] == artifacts[artifactIndex]; }))
					throw std::runtime_error("Artifact/spell fixture did not preserve configured native artifact "
						+ std::to_string(artifacts[artifactIndex]));
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Artifact/spell fixture has no legal actions for artifact "
						+ std::to_string(artifacts[artifactIndex]) + " and spell "
						+ std::to_string(spells[spellIndex]));
				candidateCount += acceptedCandidates;
				heroSpellCandidates += std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::HERO_SPELL;
				});
				artifactSpellPairs.emplace(artifactIndex, spellIndex);

				// A complete artifact row and spell column receive board-wide target and replay checks.
				if(artifactIndex == 0 || spellIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Artifact/spell clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Artifact/spell clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Artifact/spell snapshot restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, false);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Artifact/spell apply/undo changed its parent hash");
				++fixtures;
			}
			std::cout << "artifact_spell_progress artifact=" << artifacts[artifactIndex]
				<< " fixtures=" << fixtures << '/' << artifacts.size() * spells.size() << '\n';
		}
		if(artifactSpellPairs.size() != artifacts.size() * spells.size())
			throw std::runtime_error("Artifact/spell audit missed a core catalog pair");
		std::cout << "artifact_spell_cross_setups=" << fixtures
			<< " core_hero_artifacts=" << artifacts.size() << " core_combat_spells=" << spells.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " artifact_spell_pairs=" << artifactSpellPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditArtifactPairCross)
	{
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		if(artifacts.size() != 120)
			throw std::runtime_error("Pinned core artifact catalog changed; artifact-pair audit needs review");
		BattleGymEnvironment::RuntimeFactory artifactPairRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		size_t combinedLoadouts = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<int32_t, int32_t>> artifactPairs;
		for(size_t firstIndex = 0; firstIndex < artifacts.size(); ++firstIndex)
		{
			for(size_t secondIndex = firstIndex + 1; secondIndex < artifacts.size(); ++secondIndex)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifacts[firstIndex], artifacts[secondIndex]};
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(artifactPairRuntimeFactory, scenario, 0xA2175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				verifyCachedBonusObservationMatchesNative(environment);
				const auto & equipped = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
				std::set<int32_t> equippedTypeIDs;
				for(const auto & entry : equipped)
					equippedTypeIDs.insert(static_cast<int32_t>(entry[1]));
				const bool firstPreserved = equippedTypeIDs.contains(artifacts[firstIndex]);
				const bool secondPreserved = equippedTypeIDs.contains(artifacts[secondIndex]);
				std::set<int32_t> expectedCombinations;
				for(const auto & artifactEntry : library.arth->objects)
				{
					const auto * combinedArtifact = artifactEntry.get();
					if(!combinedArtifact || !combinedArtifact->isCombined()
						|| combinedArtifact->getConstituents().size() != 2)
						continue;
					const auto & parts = combinedArtifact->getConstituents();
					const int32_t part0 = parts[0]->getId().getNum();
					const int32_t part1 = parts[1]->getId().getNum();
					if((part0 == artifacts[firstIndex] && part1 == artifacts[secondIndex])
						|| (part1 == artifacts[firstIndex] && part0 == artifacts[secondIndex]))
						expectedCombinations.insert(combinedArtifact->getId().getNum());
				}
				const bool combined = std::any_of(expectedCombinations.begin(), expectedCombinations.end(),
					[&](int32_t typeID) { return equippedTypeIDs.contains(typeID); });
				if(!combined && (!firstPreserved || !secondPreserved))
					throw std::runtime_error("VCMI did not preserve or combine artifact pair "
						+ std::to_string(artifacts[firstIndex]) + ',' + std::to_string(artifacts[secondIndex]));
				if(combined)
					++combinedLoadouts;
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Artifact-pair fixture has no legal VCMI actions");
				if(equippedTypeIDs.size() != 2 && !combined)
					throw std::runtime_error("Controlled artifact-pair loadout contains unexpected starting artifacts");
				candidateCount += acceptedCandidates;
				artifactPairs.emplace(artifacts[firstIndex], artifacts[secondIndex]);

				// A complete first-artifact row receives board-wide target and branch checks.
				if(firstIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Artifact-pair clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Artifact-pair clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Artifact-pair snapshot restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, false);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Artifact-pair apply/undo changed its parent hash");
				++fixtures;
			}
			std::cout << "artifact_pair_progress artifact=" << artifacts[firstIndex]
				<< " fixtures=" << fixtures << '/' << (artifacts.size() * (artifacts.size() - 1) / 2) << '\n';
		}
		const size_t expectedPairs = artifacts.size() * (artifacts.size() - 1) / 2;
		if(artifactPairs.size() != expectedPairs)
			throw std::runtime_error("Artifact-pair audit missed a core catalog pair");
		std::cout << "artifact_pair_cross_setups=" << fixtures
			<< " core_hero_artifacts=" << artifacts.size()
			<< " combined_loadouts=" << combinedLoadouts
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " distinct_artifact_pairs=" << artifactPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditArtifactTripleCover)
	{
		std::vector<int32_t> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact->getId().getNum());
		}
		if(artifacts.size() != 120)
			throw std::runtime_error("Pinned core artifact catalog changed; artifact-triple audit needs review");
		BattleGymEnvironment::RuntimeFactory artifactTripleRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::tuple<int32_t, int32_t, int32_t>> artifactTriples;
		std::set<std::pair<int32_t, int32_t>> coveredArtifactPairs;
		for(size_t firstIndex = 0; firstIndex < artifacts.size(); ++firstIndex)
		{
			for(size_t secondIndex = firstIndex + 1; secondIndex < artifacts.size(); ++secondIndex)
			{
				size_t thirdIndex = (firstIndex + secondIndex + 1) % artifacts.size();
				while(thirdIndex == firstIndex || thirdIndex == secondIndex)
					thirdIndex = (thirdIndex + 1) % artifacts.size();
				const std::array<int32_t, 3> requestedArtifacts = {
					artifacts[firstIndex], artifacts[secondIndex], artifacts[thirdIndex]};
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts.assign(requestedArtifacts.begin(), requestedArtifacts.end());
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(artifactTripleRuntimeFactory, scenario, 0xA3175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				verifyCachedBonusObservationMatchesNative(environment);
				const auto & equipped = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
				std::set<int32_t> equippedTypeIDs;
				for(const auto & entry : equipped)
					equippedTypeIDs.insert(static_cast<int32_t>(entry[1]));
				for(const int32_t artifactID : requestedArtifacts)
					if(!equippedTypeIDs.contains(artifactID))
						throw std::runtime_error("VCMI did not preserve a configured artifact in triple fixture "
							+ std::to_string(artifacts[firstIndex]) + ',' + std::to_string(artifacts[secondIndex])
							+ ',' + std::to_string(artifacts[thirdIndex]));
				if(equippedTypeIDs.size() != requestedArtifacts.size())
					throw std::runtime_error("Controlled artifact-triple loadout contains unexpected starting artifacts");
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Artifact-triple fixture has no legal VCMI actions");
				candidateCount += acceptedCandidates;
				auto sortedTriple = requestedArtifacts;
				std::sort(sortedTriple.begin(), sortedTriple.end());
				artifactTriples.emplace(sortedTriple[0], sortedTriple[1], sortedTriple[2]);
				const auto pair = std::minmax(artifacts[firstIndex], artifacts[secondIndex]);
				coveredArtifactPairs.emplace(pair.first, pair.second);

				// One fixture per pair row covers three-item loadouts in branch and target audits.
				if(secondIndex == firstIndex + 1)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Artifact-triple clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Artifact-triple clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Artifact-triple snapshot restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
				}
				if(firstIndex == 0)
				{
					const auto targets = verifyActionTargetCompleteness(environment, false);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Artifact-triple apply/undo changed its parent hash");
				++fixtures;
			}
			std::cout << "artifact_triple_progress artifact=" << artifacts[firstIndex]
				<< " fixtures=" << fixtures << '/' << (artifacts.size() * (artifacts.size() - 1) / 2) << '\n';
		}
		const size_t expectedPairs = artifacts.size() * (artifacts.size() - 1) / 2;
		if(coveredArtifactPairs.size() != expectedPairs)
			throw std::runtime_error("Artifact-triple audit did not cover every core artifact pair");
		std::cout << "artifact_triple_cover_setups=" << fixtures
			<< " core_hero_artifacts=" << artifacts.size()
			<< " distinct_three_item_loadouts=" << artifactTriples.size()
			<< " distinct_pairs_with_third=" << coveredArtifactPairs.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCombinedArtifacts)
	{
		std::vector<const CArtifact *> combinedArtifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core" || !artifact->isCombined())
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				combinedArtifacts.push_back(artifact);
		}
		if(combinedArtifacts.size() != 12)
			throw std::runtime_error("Pinned core catalog changed; combination-artifact audit needs review");
		BattleGymEnvironment::RuntimeFactory combinedArtifactRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t snapshotCloneReplayFixtures = 0;
		size_t targetProbes = 0;
		size_t nativeAcceptedTargets = 0;
		size_t fusedArtifacts = 0;
		std::set<EActionType> observedTypes;
		for(size_t index = 0; index < combinedArtifacts.size(); ++index)
		{
			const auto * artifact = combinedArtifacts[index];
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.army = {{0, 20}};
			scenario.defender.army = {{0, 20}};
			scenario.attacker.hero.clearStartingArtifacts = true;
			scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			BattleGymEnvironment environment(combinedArtifactRuntimeFactory, scenario, 0xC0A175 + index);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			verifyCachedBonusObservationMatchesNative(environment);
			const auto & loadout = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
			if(std::none_of(loadout.begin(), loadout.end(), [&](const auto & entry)
				{ return entry[1] == artifact->getId().getNum(); }))
				throw std::runtime_error("VCMI did not preserve configured combined artifact " + artifact->getJsonKey());
			auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
			const auto * hero = battle ? battle->getSideHero(BattleSide::ATTACKER) : nullptr;
			const ArtifactPosition artifactPosition = hero
				? hero->getArtPos(artifact->getId(), false, false) : ArtifactPosition::PRE_FIRST;
			const auto * instance = hero && artifactPosition != ArtifactPosition::PRE_FIRST
				? hero->getArt(artifactPosition, false) : nullptr;
			if(!instance || !instance->isCombined())
				throw std::runtime_error("VCMI combined artifact instance lost its native component state");
			if(artifact->isFused())
				++fusedArtifacts;
			else if(!instance->hasParts())
				throw std::runtime_error("Non-fused VCMI combination artifact omitted its native parts");

			const uint64_t parentHash = environment.stateHash();
			const auto actions = environment.legalActions();
			const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(acceptedCandidates == 0)
				throw std::runtime_error("Combination-artifact battle has no legal VCMI actions");
			candidateCount += acceptedCandidates;
			heroSpellCandidates += std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL;
			});
			const auto parentSnapshot = environment.snapshot();
			auto clone = environment.clone();
			if(clone->stateHash() != parentHash
				|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
				throw std::runtime_error("Combination-artifact clone changed actions or parent hash");
			const auto forward = clone->stepForward(0);
			if(!forward.accepted)
				throw std::runtime_error("Combination-artifact clone rejected its first action");
			const uint64_t childHash = clone->stateHash();
			clone->restore(parentSnapshot);
			if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
				|| clone->stateHash() != childHash)
				throw std::runtime_error("Combination-artifact snapshot restore/replay changed its child hash");
			++snapshotCloneReplayFixtures;
			const auto targets = verifyActionTargetCompleteness(environment, false);
			targetProbes += targets.tried;
			nativeAcceptedTargets += targets.accepted;
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Combination-artifact audit changed the decision parent");
			std::cout << "combined_artifact_progress artifact=" << artifact->getJsonKey()
				<< " components=" << artifact->getConstituents().size() << '\n';
		}
		std::cout << "combined_artifact_setups=" << combinedArtifacts.size()
			<< " core_combined_hero_artifacts=" << combinedArtifacts.size()
			<< " fused_artifacts=" << fusedArtifacts
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetProbes
			<< " native_accepted=" << nativeAcceptedTargets
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCombinedArtifactCross)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		std::vector<const CArtifact *> combinedArtifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core" || !artifact->isCombined())
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				combinedArtifacts.push_back(artifact);
		}
		if(heroes.size() != 163 || skills.size() != 84 || spells.size() != 59 || combinedArtifacts.size() != 12)
			throw std::runtime_error("Pinned core catalogs changed; combined-artifact covering array needs review");

		struct Fixture
		{
			size_t heroIndex;
			size_t skillIndex;
			size_t spellIndex;
			size_t artifactIndex;
		};
		std::vector<Fixture> fixtures;
		std::set<std::pair<size_t, size_t>> heroSkillPairs;
		std::set<std::pair<size_t, size_t>> heroSpellPairs;
		std::set<std::pair<size_t, size_t>> heroArtifactPairs;
		std::set<std::pair<size_t, size_t>> skillSpellPairs;
		std::set<std::pair<size_t, size_t>> skillArtifactPairs;
		std::set<std::pair<size_t, size_t>> spellArtifactPairs;
		const auto addFixture = [&](size_t heroIndex, size_t skillIndex, size_t spellIndex, size_t artifactIndex)
		{
			fixtures.push_back({heroIndex, skillIndex, spellIndex, artifactIndex});
			heroSkillPairs.emplace(heroIndex, skillIndex);
			heroSpellPairs.emplace(heroIndex, spellIndex);
			heroArtifactPairs.emplace(heroIndex, artifactIndex);
			skillSpellPairs.emplace(skillIndex, spellIndex);
			skillArtifactPairs.emplace(skillIndex, artifactIndex);
			spellArtifactPairs.emplace(spellIndex, artifactIndex);
		};
		// Cover every hero/skill pair. The cyclic spell/artifact assignments cover
		// all pairs involving a hero or skill; a short supplement closes spell/artifact.
		for(size_t heroIndex = 0; heroIndex < heroes.size(); ++heroIndex)
			for(size_t skillIndex = 0; skillIndex < skills.size(); ++skillIndex)
				addFixture(heroIndex, skillIndex, (heroIndex + skillIndex) % spells.size(),
					(heroIndex + skillIndex) % combinedArtifacts.size());
		for(size_t spellIndex = 0; spellIndex < spells.size(); ++spellIndex)
			for(size_t artifactIndex = 0; artifactIndex < combinedArtifacts.size(); ++artifactIndex)
				if(!spellArtifactPairs.contains({spellIndex, artifactIndex}))
					addFixture(0, spellIndex, spellIndex, artifactIndex);
		if(heroSkillPairs.size() != heroes.size() * skills.size()
			|| heroSpellPairs.size() != heroes.size() * spells.size()
			|| heroArtifactPairs.size() != heroes.size() * combinedArtifacts.size()
			|| skillSpellPairs.size() != skills.size() * spells.size()
			|| skillArtifactPairs.size() != skills.size() * combinedArtifacts.size()
			|| spellArtifactPairs.size() != spells.size() * combinedArtifacts.size())
			throw std::runtime_error("Combined-artifact covering array failed to cover every catalog pair");

		BattleGymEnvironment::RuntimeFactory combinedCrossRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<size_t> deepAuditedArtifacts;
		for(size_t fixtureIndex = 0; fixtureIndex < fixtures.size(); ++fixtureIndex)
		{
			const auto & fixture = fixtures[fixtureIndex];
			const auto * heroType = heroes[fixture.heroIndex];
			const auto & skill = skills[fixture.skillIndex];
			const auto * artifact = combinedArtifacts[fixture.artifactIndex];
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.army = {{0, 20}};
			scenario.defender.army = {{0, 20}};
			auto configureSpellHero = [&](BattleGymHeroConfig & hero)
			{
				hero.clearStartingArtifacts = true;
				hero.spellbook = true;
				hero.spells = {spells[fixture.spellIndex]};
				hero.tacticsSkill = skill.tactics ? skill.level : 0;
				hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
				if(!skill.tactics)
				{
					if(skill.id == static_cast<int32_t>(SecondarySkill::WISDOM))
						hero.secondarySkills.front().second = skill.level;
					else
						hero.secondarySkills.push_back({skill.id, skill.level});
				}
				hero.primarySkills[2] = 100;
				hero.primarySkills[3] = 100;
				hero.fullMana = true;
			};
			configureSpellHero(scenario.attacker.hero);
			configureSpellHero(scenario.defender.hero);
			scenario.attacker.hero.heroTypeId = heroType->getId().getNum();
			scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			BattleGymEnvironment environment(combinedCrossRuntimeFactory, scenario, 0x4C0A175 + fixtureIndex);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			verifyCachedBonusObservationMatchesNative(environment);
			const auto & equipped = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
			std::set<int64_t> equippedTypeIDs;
			for(const auto & item : equipped)
				equippedTypeIDs.insert(item[1]);
			if(!equippedTypeIDs.contains(artifact->getId().getNum())
				|| equippedTypeIDs.size() != 2
				|| !equippedTypeIDs.contains(ArtifactID(ArtifactID::SPELLBOOK).getNum()))
				throw std::runtime_error("Combined-artifact covering fixture changed the configured hero loadout");
			const auto & attackerSpells = observation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)];
			const uint64_t parentHash = environment.stateHash();
			const auto actions = environment.legalActions();
			const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(acceptedCandidates == 0)
				throw std::runtime_error("Combined-artifact covering fixture has no legal actions");
			candidateCount += acceptedCandidates;
			for(const auto & action : actions)
				if(action.actionType == EActionType::HERO_SPELL)
				{
					++heroSpellCandidates;
					if(std::find(attackerSpells.begin(), attackerSpells.end(), action.spell.getNum()) == attackerSpells.end())
						throw std::runtime_error("Combined-artifact candidate uses a spell absent from native hero eligibility");
				}

			if(deepAuditedArtifacts.insert(fixture.artifactIndex).second)
			{
				const auto parentSnapshot = environment.snapshot();
				auto clone = environment.clone();
				if(clone->stateHash() != parentHash
					|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
					throw std::runtime_error("Combined-artifact covering clone changed actions or parent hash");
				const auto forward = clone->stepForward(0);
				if(!forward.accepted)
					throw std::runtime_error("Combined-artifact covering clone rejected its first action");
				const uint64_t childHash = clone->stateHash();
				clone->restore(parentSnapshot);
				if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
					|| clone->stateHash() != childHash)
					throw std::runtime_error("Combined-artifact covering restore/replay changed its child hash");
				++snapshotCloneReplayFixtures;
				const auto targets = verifyActionTargetCompleteness(environment, false);
				targetCounts.tried += targets.tried;
				targetCounts.accepted += targets.accepted;
				++targetAuditFixtures;
			}
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Combined-artifact covering candidate audit changed its parent");
			if((fixtureIndex + 1) % 1000 == 0 || fixtureIndex + 1 == fixtures.size())
				std::cout << "combined_artifact_cover_progress fixtures=" << fixtureIndex + 1
					<< '/' << fixtures.size() << '\n';
		}
		std::cout << "combined_artifact_pairwise_setups=" << fixtures.size()
			<< " core_heroes=" << heroes.size() << " core_skill_levels=" << skills.size()
			<< " core_combat_spells=" << spells.size() << " core_combined_artifacts=" << combinedArtifacts.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " pairwise_combinations=" << heroSkillPairs.size() + heroSpellPairs.size()
				+ heroArtifactPairs.size() + skillSpellPairs.size() + skillArtifactPairs.size() + spellArtifactPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCombinedArtifactCreaturePairs)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		std::vector<const Creature *> creatures;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				return;
			default:
				break;
			}
			creatures.push_back(creature);
		});
		std::vector<const CArtifact *> combinedArtifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core" || !artifact->isCombined())
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				combinedArtifacts.push_back(artifact);
		}
		std::vector<std::pair<int32_t, int32_t>> terrainBattlefields;
		std::set<std::pair<int32_t, int32_t>> uniqueTerrainBattlefields;
		for(size_t terrainId = 0; terrainId < library.terrainTypeHandler->objects.size(); ++terrainId)
		{
			const auto & terrain = library.terrainTypeHandler->objects[terrainId];
			if(!terrain)
				continue;
			for(const auto & battlefield : terrain->battleFields)
				if(uniqueTerrainBattlefields.emplace(static_cast<int32_t>(terrainId), battlefield.getNum()).second)
					terrainBattlefields.emplace_back(static_cast<int32_t>(terrainId), battlefield.getNum());
		}
		if(heroes.size() != 163 || skills.size() != 84 || spells.size() != 59
			|| creatures.size() != 145 || combinedArtifacts.size() != 12 || terrainBattlefields.size() != 14)
			throw std::runtime_error("Pinned core catalogs changed; terrain covering array needs review");

		struct Fixture
		{
			size_t heroIndex;
			size_t creatureIndex;
			size_t skillIndex;
			size_t spellIndex;
			size_t artifactIndex;
			size_t terrainIndex;
		};
		std::vector<Fixture> fixtures;
		std::set<std::pair<size_t, size_t>> heroCreaturePairs;
		std::set<std::pair<size_t, size_t>> heroSkillPairs;
		std::set<std::pair<size_t, size_t>> heroSpellPairs;
		std::set<std::pair<size_t, size_t>> heroArtifactPairs;
		std::set<std::pair<size_t, size_t>> creatureSkillPairs;
		std::set<std::pair<size_t, size_t>> creatureSpellPairs;
		std::set<std::pair<size_t, size_t>> creatureArtifactPairs;
		std::set<std::pair<size_t, size_t>> skillSpellPairs;
		std::set<std::pair<size_t, size_t>> skillArtifactPairs;
		std::set<std::pair<size_t, size_t>> spellArtifactPairs;
		std::set<std::pair<size_t, size_t>> heroTerrainPairs;
		std::set<std::pair<size_t, size_t>> creatureTerrainPairs;
		std::set<std::pair<size_t, size_t>> skillTerrainPairs;
		std::set<std::pair<size_t, size_t>> spellTerrainPairs;
		std::set<std::pair<size_t, size_t>> artifactTerrainPairs;
		const auto addFixture = [&](size_t heroIndex, size_t creatureIndex, size_t skillIndex,
			size_t spellIndex, size_t artifactIndex, size_t terrainIndex)
		{
			fixtures.push_back({heroIndex, creatureIndex, skillIndex, spellIndex, artifactIndex, terrainIndex});
			heroCreaturePairs.emplace(heroIndex, creatureIndex);
			heroSkillPairs.emplace(heroIndex, skillIndex);
			heroSpellPairs.emplace(heroIndex, spellIndex);
			heroArtifactPairs.emplace(heroIndex, artifactIndex);
			creatureSkillPairs.emplace(creatureIndex, skillIndex);
			creatureSpellPairs.emplace(creatureIndex, spellIndex);
			creatureArtifactPairs.emplace(creatureIndex, artifactIndex);
			skillSpellPairs.emplace(skillIndex, spellIndex);
			skillArtifactPairs.emplace(skillIndex, artifactIndex);
			spellArtifactPairs.emplace(spellIndex, artifactIndex);
			heroTerrainPairs.emplace(heroIndex, terrainIndex);
			creatureTerrainPairs.emplace(creatureIndex, terrainIndex);
			skillTerrainPairs.emplace(skillIndex, terrainIndex);
			spellTerrainPairs.emplace(spellIndex, terrainIndex);
			artifactTerrainPairs.emplace(artifactIndex, terrainIndex);
		};
		// Cross every hero and creature. Modular assignments cover almost all
		// pairs; small supplements close the skill/artifact/terrain intersections.
		for(size_t heroIndex = 0; heroIndex < heroes.size(); ++heroIndex)
			for(size_t creatureIndex = 0; creatureIndex < creatures.size(); ++creatureIndex)
				addFixture(heroIndex, creatureIndex, (heroIndex + 5 * creatureIndex) % skills.size(),
					(heroIndex + 2 * creatureIndex) % spells.size(),
					(5 * heroIndex + creatureIndex) % combinedArtifacts.size(),
					(heroIndex + 3 * creatureIndex) % terrainBattlefields.size());
		for(size_t skillIndex = 0; skillIndex < skills.size(); ++skillIndex)
			for(size_t artifactIndex = 0; artifactIndex < combinedArtifacts.size(); ++artifactIndex)
				if(!skillArtifactPairs.contains({skillIndex, artifactIndex}))
					addFixture(skillIndex, 0, skillIndex, skillIndex % spells.size(), artifactIndex,
						(skillIndex) % terrainBattlefields.size());
		for(size_t skillIndex = 0; skillIndex < skills.size(); ++skillIndex)
			for(size_t terrainIndex = 0; terrainIndex < terrainBattlefields.size(); ++terrainIndex)
				if(!skillTerrainPairs.contains({skillIndex, terrainIndex}))
					addFixture(skillIndex, 0, skillIndex, skillIndex % spells.size(),
						(5 * skillIndex) % combinedArtifacts.size(), terrainIndex);
		for(size_t artifactIndex = 0; artifactIndex < combinedArtifacts.size(); ++artifactIndex)
			for(size_t terrainIndex = 0; terrainIndex < terrainBattlefields.size(); ++terrainIndex)
				if(!artifactTerrainPairs.contains({artifactIndex, terrainIndex}))
					addFixture(0, 0, 0, 0, artifactIndex, terrainIndex);
		if(heroCreaturePairs.size() != heroes.size() * creatures.size()
			|| heroSkillPairs.size() != heroes.size() * skills.size()
			|| heroSpellPairs.size() != heroes.size() * spells.size()
			|| heroArtifactPairs.size() != heroes.size() * combinedArtifacts.size()
			|| creatureSkillPairs.size() != creatures.size() * skills.size()
			|| creatureSpellPairs.size() != creatures.size() * spells.size()
			|| creatureArtifactPairs.size() != creatures.size() * combinedArtifacts.size()
			|| skillSpellPairs.size() != skills.size() * spells.size()
			|| skillArtifactPairs.size() != skills.size() * combinedArtifacts.size()
			|| spellArtifactPairs.size() != spells.size() * combinedArtifacts.size()
			|| heroTerrainPairs.size() != heroes.size() * terrainBattlefields.size()
			|| creatureTerrainPairs.size() != creatures.size() * terrainBattlefields.size()
			|| skillTerrainPairs.size() != skills.size() * terrainBattlefields.size()
			|| spellTerrainPairs.size() != spells.size() * terrainBattlefields.size()
			|| artifactTerrainPairs.size() != combinedArtifacts.size() * terrainBattlefields.size())
			throw std::runtime_error("Six-factor covering array failed to cover every catalog pair");

		BattleGymEnvironment::RuntimeFactory terrainCrossRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<size_t> deepAuditedArtifacts;
		for(size_t fixtureIndex = 0; fixtureIndex < fixtures.size(); ++fixtureIndex)
		{
			const auto & fixture = fixtures[fixtureIndex];
			const auto * heroType = heroes[fixture.heroIndex];
			const auto * creature = creatures[fixture.creatureIndex];
			const auto & skill = skills[fixture.skillIndex];
			const auto * artifact = combinedArtifacts[fixture.artifactIndex];
			const auto [terrainId, battlefieldId] = terrainBattlefields[fixture.terrainIndex];
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.terrainId = terrainId;
			scenario.battlefieldId = battlefieldId;
			scenario.attacker.army = {{creature->getId().getNum(), 20}};
			scenario.defender.army = scenario.attacker.army;
			auto configureHero = [&](BattleGymHeroConfig & hero)
			{
				hero.clearStartingArtifacts = true;
				hero.spellbook = true;
				hero.spells = {spells[fixture.spellIndex]};
				hero.tacticsSkill = skill.tactics ? skill.level : 0;
				hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
				if(!skill.tactics)
				{
					if(skill.id == static_cast<int32_t>(SecondarySkill::WISDOM))
						hero.secondarySkills.front().second = skill.level;
					else
						hero.secondarySkills.push_back({skill.id, skill.level});
				}
				hero.primarySkills[2] = 100;
				hero.primarySkills[3] = 100;
				hero.fullMana = true;
			};
			configureHero(scenario.attacker.hero);
			configureHero(scenario.defender.hero);
			scenario.attacker.hero.heroTypeId = heroType->getId().getNum();
			scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			BattleGymEnvironment environment(terrainCrossRuntimeFactory, scenario, 0x5FA175 + fixtureIndex);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			verifyCachedBonusObservationMatchesNative(environment);
			const auto & equipped = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
			std::set<int64_t> equippedTypeIDs;
			for(const auto & item : equipped)
				equippedTypeIDs.insert(item[1]);
			if(equippedTypeIDs.size() != 2
				|| !equippedTypeIDs.contains(artifact->getId().getNum())
				|| !equippedTypeIDs.contains(ArtifactID(ArtifactID::SPELLBOOK).getNum()))
				throw std::runtime_error("Terrain covering fixture changed its combined-artifact hero loadout");
			const auto & attackerSpells = observation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)];
			const uint64_t parentHash = environment.stateHash();
			const auto actions = environment.legalActions();
			const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(acceptedCandidates == 0)
				throw std::runtime_error("Terrain covering fixture has no legal native actions");
			candidateCount += acceptedCandidates;
			for(const auto & action : actions)
				if(action.actionType == EActionType::HERO_SPELL)
				{
					++heroSpellCandidates;
					if(std::find(attackerSpells.begin(), attackerSpells.end(), action.spell.getNum()) == attackerSpells.end())
						throw std::runtime_error("Terrain covering action uses a spell absent from native hero eligibility");
				}

			if(deepAuditedArtifacts.insert(fixture.artifactIndex).second)
			{
				const auto parentSnapshot = environment.snapshot();
				auto clone = environment.clone();
				if(clone->stateHash() != parentHash
					|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
					throw std::runtime_error("Terrain covering clone changed actions or parent hash");
				const auto forward = clone->stepForward(0);
				if(!forward.accepted)
					throw std::runtime_error("Terrain covering clone rejected its first action");
				const uint64_t childHash = clone->stateHash();
				clone->restore(parentSnapshot);
				if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
					|| clone->stateHash() != childHash)
					throw std::runtime_error("Terrain covering restore/replay changed its child hash");
				++snapshotCloneReplayFixtures;
				const auto targets = verifyActionTargetCompleteness(environment, false);
				targetCounts.tried += targets.tried;
				targetCounts.accepted += targets.accepted;
				++targetAuditFixtures;
			}
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Terrain covering apply/undo changed the decision parent");
			if((fixtureIndex + 1) % 1000 == 0 || fixtureIndex + 1 == fixtures.size())
				std::cout << "combined_artifact_creature_terrain_progress fixtures=" << fixtureIndex + 1
					<< '/' << fixtures.size() << '\n';
		}
		std::cout << "combined_artifact_creature_terrain_pairwise_setups=" << fixtures.size()
			<< " core_heroes=" << heroes.size() << " core_creatures=" << creatures.size()
			<< " core_skill_levels=" << skills.size() << " core_combat_spells=" << spells.size()
			<< " core_combined_artifacts=" << combinedArtifacts.size()
			<< " terrain_battlefield_pairs=" << terrainBattlefields.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " pairwise_combinations=" << heroCreaturePairs.size() + heroSkillPairs.size()
				+ heroSpellPairs.size() + heroArtifactPairs.size() + creatureSkillPairs.size()
				+ creatureSpellPairs.size() + creatureArtifactPairs.size() + skillSpellPairs.size()
				+ skillArtifactPairs.size() + spellArtifactPairs.size() + heroTerrainPairs.size()
				+ creatureTerrainPairs.size() + skillTerrainPairs.size() + spellTerrainPairs.size()
				+ artifactTerrainPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditSkillSpellCross)
	{
		struct SkillSetup
		{
			int32_t id;
			int32_t level;
			bool tactics;
		};
		std::vector<SkillSetup> skills;
		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core")
				continue;
			for(int32_t level = 1; level <= 3; ++level)
				skills.push_back({skill->getId().getNum(), level, skill->getId() == SecondarySkill::TACTICS});
		}
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(skills.size() != 84 || spells.size() != 59)
			throw std::runtime_error("Pinned core catalogs changed; skill/spell audit needs review");

		BattleGymEnvironment::RuntimeFactory skillSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<size_t, size_t>> skillSpellPairs;
		for(size_t skillIndex = 0; skillIndex < skills.size(); ++skillIndex)
		{
			for(size_t spellIndex = 0; spellIndex < spells.size(); ++spellIndex)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				auto configureSkillSpellHero = [&](BattleGymHeroConfig & hero)
				{
					hero.spellbook = true;
					hero.spells = {spells[spellIndex]};
					hero.tacticsSkill = skills[skillIndex].tactics ? skills[skillIndex].level : 0;
					hero.secondarySkills.clear();
					if(!skills[skillIndex].tactics)
						hero.secondarySkills = {{skills[skillIndex].id, skills[skillIndex].level}};
					hero.primarySkills[2] = 100;
					hero.primarySkills[3] = 100;
					hero.fullMana = true;
				};
				configureSkillSpellHero(scenario.attacker.hero);
				configureSkillSpellHero(scenario.defender.hero);
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				BattleGymEnvironment environment(skillSpellRuntimeFactory, scenario, 0x5175 + fixtures);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Skill/spell fixture has no legal actions for skill "
						+ std::to_string(skills[skillIndex].id) + ':' + std::to_string(skills[skillIndex].level)
						+ " and spell " + std::to_string(spells[spellIndex]));
				candidateCount += acceptedCandidates;
				const auto spellCandidates = std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::HERO_SPELL;
				});
				heroSpellCandidates += spellCandidates;
				const auto & attackerSpells = observation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)];
				for(const auto & action : actions)
					if(action.actionType == EActionType::HERO_SPELL
						&& std::find(attackerSpells.begin(), attackerSpells.end(), action.spell.getNum()) == attackerSpells.end())
						throw std::runtime_error("Skill/spell candidate uses a spell absent from native eligible spell observation");
				skillSpellPairs.emplace(skillIndex, spellIndex);

				// A complete skill row and spell column receive target and snapshot replay checks.
				if(skillIndex == 0 || spellIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Skill/spell clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Skill/spell clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Skill/spell snapshot restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, false);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Skill/spell apply/undo changed its parent hash");
				++fixtures;
			}
			std::cout << "skill_spell_progress skill=" << skills[skillIndex].id << ':' << skills[skillIndex].level
				<< " fixtures=" << fixtures << '/' << skills.size() * spells.size() << '\n';
		}
		if(skillSpellPairs.size() != skills.size() * spells.size())
			throw std::runtime_error("Skill/spell audit missed a core catalog pair");
		std::cout << "skill_spell_cross_setups=" << fixtures
			<< " core_skill_levels=" << skills.size() << " core_combat_spells=" << spells.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " skill_spell_pairs=" << skillSpellPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditTerrainSpellCross)
	{
		std::vector<std::pair<int32_t, int32_t>> terrainBattlefields;
		std::set<std::pair<int32_t, int32_t>> uniqueTerrainBattlefields;
		for(size_t terrainId = 0; terrainId < library.terrainTypeHandler->objects.size(); ++terrainId)
		{
			const auto & terrain = library.terrainTypeHandler->objects[terrainId];
			if(!terrain)
				continue;
			for(const auto & battlefield : terrain->battleFields)
				if(uniqueTerrainBattlefields.emplace(static_cast<int32_t>(terrainId), battlefield.getNum()).second)
					terrainBattlefields.emplace_back(static_cast<int32_t>(terrainId), battlefield.getNum());
		}
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(terrainBattlefields.empty() || spells.empty())
			throw std::runtime_error("Terrain/spell cross audit found an empty core terrain or spell catalog");

		BattleGymEnvironment::RuntimeFactory terrainSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(const auto & [terrainId, battlefieldId] : terrainBattlefields)
		{
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.terrainId = terrainId;
			scenario.battlefieldId = battlefieldId;
			scenario.attacker.hero.spellbook = true;
			scenario.attacker.hero.spells = spells;
			scenario.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			scenario.attacker.hero.primarySkills[2] = 100;
			scenario.attacker.hero.primarySkills[3] = 100;
			scenario.attacker.hero.fullMana = true;
			scenario.defender.hero.spellbook = true;
			scenario.defender.hero.spells = spells;
			scenario.defender.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			scenario.defender.hero.primarySkills[2] = 100;
			scenario.defender.hero.primarySkills[3] = 100;
			scenario.defender.hero.fullMana = true;
			BattleGymEnvironment environment(terrainSpellRuntimeFactory, scenario, 0xA175 + fixtures);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			if(observation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].empty()
				|| observation.heroSpells[static_cast<size_t>(BattleSide::DEFENDER)].empty())
				throw std::runtime_error("Terrain/spell fixture lost the native combat-spell catalog for terrain "
					+ std::to_string(terrainId) + " battlefield " + std::to_string(battlefieldId));
			const uint64_t parentHash = environment.stateHash();
			const auto actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(actions == 0)
				throw std::runtime_error("Terrain/spell fixture has no legal action for terrain "
					+ std::to_string(terrainId) + " battlefield " + std::to_string(battlefieldId));
			candidateCount += actions;

			const auto parentActions = environment.legalActions();
			const auto parentSnapshot = environment.snapshot();
			auto clone = environment.clone();
			if(clone->stateHash() != parentHash
				|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
				throw std::runtime_error("Terrain/spell clone changed native state or actions");
			const auto forward = clone->stepForward(0);
			if(!forward.accepted)
				throw std::runtime_error("Terrain/spell clone rejected its first forward candidate");
			const uint64_t childHash = clone->stateHash();
			clone->restore(parentSnapshot);
			if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
				|| clone->stateHash() != childHash)
				throw std::runtime_error("Terrain/spell snapshot restore/replay changed its child state");
			++snapshotCloneReplayFixtures;

			const auto targets = verifyActionTargetCompleteness(environment, false);
			targetCounts.tried += targets.tried;
			targetCounts.accepted += targets.accepted;
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Terrain/spell target audit changed its parent state");
			++fixtures;
			std::cout << "terrain_spell_progress terrain=" << terrainId << " battlefield=" << battlefieldId
				<< " fixtures=" << fixtures << '/' << terrainBattlefields.size() << '\n';
		}
		std::cout << "terrain_spell_cross_setups=" << fixtures
			<< " terrain_battlefield_pairs=" << terrainBattlefields.size()
			<< " core_combat_spells=" << spells.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditObstacleSpellCross)
	{
		std::vector<std::pair<int32_t, int32_t>> terrainBattlefields;
		std::set<std::pair<int32_t, int32_t>> uniqueTerrainBattlefields;
		for(size_t terrainIndex = 0; terrainIndex < library.terrainTypeHandler->objects.size(); ++terrainIndex)
		{
			const auto & terrain = library.terrainTypeHandler->objects[terrainIndex];
			if(!terrain || terrain->getModScope() != "core")
				continue;
			for(const auto & battlefieldInfo : library.battlefieldsHandler->objects)
			{
				if(!battlefieldInfo || battlefieldInfo->getModScope() != "core")
					continue;
				const int32_t battlefieldID = battlefieldInfo->getId().getNum();
				if(uniqueTerrainBattlefields.emplace(static_cast<int32_t>(terrainIndex), battlefieldID).second)
					terrainBattlefields.emplace_back(static_cast<int32_t>(terrainIndex), battlefieldID);
			}
		}
		std::vector<const CSpell *> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell);
		}
		if(terrainBattlefields.empty() || spells.size() != 59)
			throw std::runtime_error("Pinned obstacle/spell audit catalogs changed; review the fixture matrix");

		struct ObstacleSetup
		{
			const ObstacleInfo * info = nullptr;
			int32_t terrain = -1;
			int32_t battlefield = -1;
			int32_t position = BattleHex::INVALID;
			uint64_t seed = 0;
		};
		std::vector<ObstacleSetup> obstacles;
		std::vector<std::string> nativelyIneligibleObstacles;
		std::set<int32_t> obstacleIDs;
		for(const auto & obstacleEntry : library.obstacleHandler->objects)
		{
			const auto * info = obstacleEntry.get();
			if(!info || info->getModScope() != "core")
				continue;
			if(!obstacleIDs.insert(info->getId().getNum()).second)
				throw std::runtime_error("Pinned core obstacle catalog contains a duplicate obstacle ID");
			bool selected = false;
			bool appropriateSomewhere = false;
			for(const auto & [terrainID, battlefieldID] : terrainBattlefields)
			{
				if(!info->isAppropriate(TerrainId(terrainID), BattleField(battlefieldID)))
					continue;
				appropriateSomewhere = true;
				const uint64_t seed = 0x0B57175 + obstacles.size();
				auto boardConfig = defaultScenario;
				boardConfig.terrainId = terrainID;
				boardConfig.battlefieldId = battlefieldID;
				boardConfig.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				auto boardRuntime = createBattleGymRuntime(library, boardConfig, seed, {.finishTacticsPhase = true});
				auto * board = boardRuntime->gameState().getBattle(boardRuntime->battleID());
				if(!board)
					throw std::runtime_error("Obstacle/spell placement probe lost its native battle");
				int32_t position = BattleHex::INVALID;
				if(info->isAbsoluteObstacle)
				{
					const auto affected = info->getBlocked(BattleHex::INVALID);
					if(!affected.empty() && std::all_of(affected.begin(), affected.end(), [](const BattleHex & hex)
						{ return hex.isValid(); }))
						selected = true;
				}
				else
				{
					const auto accessibility = board->getAccessibility();
					for(int hex = 0; hex < GameConstants::BFIELD_SIZE && !selected; ++hex)
					{
						const BattleHex anchor(hex);
						if(!anchor.isAvailable() || info->height >= anchor.getY()
							|| anchor.getX() + info->width > GameConstants::BFIELD_WIDTH - 2)
							continue;
						const auto affected = info->getBlocked(anchor);
						const bool valid = !affected.empty() && std::all_of(affected.begin(), affected.end(),
							[&](const BattleHex & blocked)
							{
								return blocked.isValid()
									&& accessibility[blocked.toInt()] != EAccessibility::UNAVAILABLE
									&& blocked.getX() > 2 && blocked.getX() < GameConstants::BFIELD_WIDTH - 3;
							});
						if(valid)
						{
							position = hex;
							selected = true;
						}
					}
				}
				if(selected)
				{
					obstacles.push_back({info, terrainID, battlefieldID, position, seed});
					break;
				}
			}
			if(!selected && !appropriateSomewhere)
				nativelyIneligibleObstacles.push_back(info->getJsonKey());
			else if(!selected)
				throw std::runtime_error("No legal scenario placement found for core obstacle "
					+ info->getJsonKey());
		}
		if(obstacles.empty())
			throw std::runtime_error("Obstacle/spell audit found no core obstacles");

		BattleGymEnvironment::RuntimeFactory obstacleSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		std::set<std::pair<int32_t, int32_t>> obstacleSpellPairs;
		for(const auto & obstacle : obstacles)
		{
			const BattleHex anchor(static_cast<si16>(obstacle.position));
			const auto expectedAffected = obstacle.info->getBlocked(anchor);
			std::set<int16_t> expectedAffectedHexes;
			for(const auto & hex : expectedAffected)
				expectedAffectedHexes.insert(hex.toInt());
			if(expectedAffectedHexes.empty())
				throw std::runtime_error("Core obstacle has an empty VCMI footprint: " + obstacle.info->getJsonKey());
			for(size_t spellIndex = 0; spellIndex < spells.size(); ++spellIndex)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.terrainId = obstacle.terrain;
				scenario.battlefieldId = obstacle.battlefield;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{
					{obstacle.info->getId().getNum(), obstacle.position}};
				auto configureSpellHero = [&](BattleGymHeroConfig & hero)
				{
					hero.spellbook = true;
					hero.spells = {spells[spellIndex]->id.getNum()};
					hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
					hero.primarySkills[2] = 100;
					hero.primarySkills[3] = 100;
					hero.fullMana = true;
				};
				configureSpellHero(scenario.attacker.hero);
				configureSpellHero(scenario.defender.hero);
				BattleGymEnvironment environment(obstacleSpellRuntimeFactory, scenario,
					obstacle.seed + spellIndex);
				auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
				if(!battle || battle->obstacles.size() != 1
					|| battle->obstacles.front()->ID != obstacle.info->getId().getNum()
					|| battle->obstacles.front()->pos.toInt() != obstacle.position)
					throw std::runtime_error("VCMI did not retain the configured static obstacle in spell fixture");
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				if(observation.obstacles.size() != 1
					|| observation.obstacles.front().type != obstacle.info->getId().getNum()
					|| observation.obstacles.front().position != obstacle.position
					|| observation.obstacles.front().spellCreated
					|| std::set<int16_t>(observation.obstacles.front().affectedHexes.begin(),
						observation.obstacles.front().affectedHexes.end()) != expectedAffectedHexes)
					throw std::runtime_error("Static obstacle observation lost its VCMI ID, position, or affected hexes");
				if(!obstacleSpellPairs.emplace(obstacle.info->getId().getNum(), spells[spellIndex]->id.getNum()).second)
					throw std::runtime_error("Obstacle/spell covering assignment repeated a catalog pair");
				const uint64_t parentHash = environment.stateHash();
				const auto actions = environment.legalActions();
				const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(acceptedCandidates == 0)
					throw std::runtime_error("Obstacle/spell fixture has no legal native action");
				candidateCount += acceptedCandidates;
				heroSpellCandidates += std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::HERO_SPELL;
				});

				if(spellIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
						throw std::runtime_error("Obstacle/spell snapshot clone changed actions or parent hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Obstacle/spell clone rejected its first forward action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Obstacle/spell snapshot replay changed its child hash");
					++snapshotCloneReplayFixtures;
				}

				const auto targets = verifyActionTargetCompleteness(environment, false, spells[spellIndex]->id);
				targetCounts.tried += targets.tried;
				targetCounts.accepted += targets.accepted;
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Obstacle/spell target audit changed its parent state");
				++fixtures;
			}
			std::cout << "obstacle_spell_progress obstacle=" << obstacle.info->getJsonKey()
				<< " fixtures=" << fixtures << '/' << obstacles.size() * spells.size() << '\n';
		}
		if(obstacleSpellPairs.size() != obstacles.size() * spells.size())
			throw std::runtime_error("Obstacle/spell audit missed a core catalog pair");
		std::cout << "obstacle_spell_cross_setups=" << fixtures
			<< " core_obstacles=" << obstacles.size() << " core_combat_spells=" << spells.size()
			<< " native_ineligible_obstacles=" << nativelyIneligibleObstacles.size()
			<< " obstacle_spell_pairs=" << obstacleSpellPairs.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_audit_fixtures=" << fixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		if(!nativelyIneligibleObstacles.empty())
		{
			std::cout << "native_ineligible_obstacle_ids=";
			for(size_t index = 0; index < nativelyIneligibleObstacles.size(); ++index)
				std::cout << (index ? "," : "") << nativelyIneligibleObstacles[index];
			std::cout << '\n';
		}
		return 0;
	}
	if(auditSiegeSpellCross)
	{
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(towns.empty() || spells.empty())
			throw std::runtime_error("Siege/spell cross audit found an empty core town or spell catalog");

		BattleGymEnvironment::RuntimeFactory siegeSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		ActionTargetAuditCounts siegeActionCounts;
		std::set<EActionType> observedTypes;
		for(const auto * faction : towns)
		{
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.siege.enabled = true;
			scenario.siege.castle = true;
			scenario.siege.townFactionId = faction->getId().getNum();
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			auto configureSpellHero = [&](BattleGymHeroConfig & hero)
			{
				hero.spellbook = true;
				hero.spells = spells;
				hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
				hero.primarySkills[2] = 100;
				hero.primarySkills[3] = 100;
				hero.fullMana = true;
			};
			configureSpellHero(scenario.attacker.hero);
			configureSpellHero(scenario.defender.hero);
			BattleGymEnvironment environment(siegeSpellRuntimeFactory, scenario, 0x5EE0 + fixtures);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
				if(observation.heroSpells[static_cast<size_t>(side)].empty())
					throw std::runtime_error("Siege/spell fixture lost the native combat-spell catalog for town "
						+ faction->getJsonKey());
			const uint64_t parentHash = environment.stateHash();
			std::map<EActionType, size_t> siegeActions;
			const auto actions = verifyLegalActionsAtCurrentState(environment, observedTypes,
				nullptr, &siegeActions);
			if(actions == 0)
				throw std::runtime_error("Siege/spell fixture has no legal action for town " + faction->getJsonKey());
			candidateCount += actions;
			for(const auto & [type, count] : siegeActions)
				if(type == EActionType::CATAPULT || type == EActionType::HERO_SPELL)
					siegeActionCounts.tried += count;
			if(siegeActions[EActionType::HERO_SPELL] == 0)
				throw std::runtime_error("Siege/spell fixture has no native hero spell candidates for town "
					+ faction->getJsonKey());

			const auto parentActions = environment.legalActions();
			const auto parentSnapshot = environment.snapshot();
			auto clone = environment.clone();
			if(clone->stateHash() != parentHash
				|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
				throw std::runtime_error("Siege/spell clone changed native state or actions for town " + faction->getJsonKey());
			const auto forward = clone->stepForward(0);
			if(!forward.accepted)
				throw std::runtime_error("Siege/spell clone rejected its first forward candidate");
			const uint64_t childHash = clone->stateHash();
			clone->restore(parentSnapshot);
			if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
				|| clone->stateHash() != childHash)
				throw std::runtime_error("Siege/spell snapshot restore/replay changed its child state");
			++snapshotCloneReplayFixtures;

			const auto targets = verifyActionTargetCompleteness(environment, false);
			targetCounts.tried += targets.tried;
			targetCounts.accepted += targets.accepted;
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Siege/spell target audit changed its parent state for town "
					+ faction->getJsonKey());
			++fixtures;
			std::cout << "siege_spell_progress town=" << faction->getJsonKey()
				<< " fixtures=" << fixtures << '/' << towns.size() << '\n';
		}
		std::cout << "siege_spell_cross_setups=" << fixtures
			<< " core_towns=" << towns.size() << " core_combat_spells=" << spells.size()
			<< " fortification=castle"
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " siege_spell_candidates=" << siegeActionCounts.tried
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditHeroSpellCross)
	{
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<int32_t> spells;
		for(const auto & spellEntry : library.spellh->objects)
		{
			const auto * spell = spellEntry.get();
			if(spell && spell->getModScope() == "core" && spell->isCombat()
				&& !spell->isSpecial() && !spell->isCreatureAbility())
				spells.push_back(spell->id.getNum());
		}
		if(heroes.empty() || spells.empty())
			throw std::runtime_error("Hero/spell cross audit found an empty core hero or spell catalog");

		BattleGymEnvironment::RuntimeFactory heroSpellRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		size_t fixtures = 0;
		size_t candidateCount = 0;
		size_t heroSpellCandidates = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(const auto * hero : heroes)
		{
			BattleGymScenarioConfig scenario = defaultScenario;
			auto configureSpellHero = [&](BattleGymHeroConfig & heroConfig)
			{
				heroConfig.heroTypeId = hero->getId().getNum();
				heroConfig.spellbook = true;
				heroConfig.spells = spells;
				heroConfig.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
				heroConfig.primarySkills[2] = 100;
				heroConfig.primarySkills[3] = 100;
				heroConfig.fullMana = true;
			};
			configureSpellHero(scenario.attacker.hero);
			configureSpellHero(scenario.defender.hero);
			BattleGymEnvironment environment(heroSpellRuntimeFactory, scenario, 0x5E11 + fixtures);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			verifyUnitObservationMatchesNative(environment);
			const auto observation = environment.observation();
			for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
				if(observation.heroSpells[static_cast<size_t>(side)].empty())
					throw std::runtime_error("Hero/spell fixture lost the native spell catalog for " + hero->getJsonKey());
			const uint64_t parentHash = environment.stateHash();
			const auto actions = environment.legalActions();
			const size_t acceptedCandidates = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(acceptedCandidates == 0)
				throw std::runtime_error("Hero/spell fixture has no legal actions for " + hero->getJsonKey());
			candidateCount += acceptedCandidates;
			const size_t currentSpellCandidates = std::count_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL;
			});
			if(currentSpellCandidates == 0)
				throw std::runtime_error("Hero/spell fixture has no native hero spell candidates for " + hero->getJsonKey());
			heroSpellCandidates += currentSpellCandidates;

			const auto parentSnapshot = environment.snapshot();
			auto clone = environment.clone();
			if(clone->stateHash() != parentHash
				|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(actions))
				throw std::runtime_error("Hero/spell clone changed native state or actions for " + hero->getJsonKey());
			const auto forward = clone->stepForward(0);
			if(!forward.accepted)
				throw std::runtime_error("Hero/spell clone rejected its first forward candidate");
			const uint64_t childHash = clone->stateHash();
			clone->restore(parentSnapshot);
			if(clone->stateHash() != parentHash || !clone->step(actions.front()).accepted
				|| clone->stateHash() != childHash)
				throw std::runtime_error("Hero/spell snapshot restore/replay changed its child state");
			++snapshotCloneReplayFixtures;

			const auto targets = verifyActionTargetCompleteness(environment, false);
			targetCounts.tried += targets.tried;
			targetCounts.accepted += targets.accepted;
			if(environment.stateHash() != parentHash)
				throw std::runtime_error("Hero/spell target audit changed its parent state for " + hero->getJsonKey());
			++fixtures;
			if(fixtures % 16 == 0 || fixtures == heroes.size())
				std::cout << "hero_spell_progress heroes=" << fixtures << '/' << heroes.size() << '\n';
		}
		std::cout << "hero_spell_cross_setups=" << fixtures
			<< " core_heroes=" << heroes.size() << " core_combat_spells=" << spells.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " hero_spell_candidates=" << heroSpellCandidates
			<< " action_types=" << observedTypes.size()
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCreatureSiegeCross)
	{
		std::vector<const Creature *> creatures;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				return; // VCMI creates these through hero equipment or siege setup.
			default:
				break;
			}
			creatures.push_back(creature);
		});
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(creatures.empty() || towns.empty())
			throw std::runtime_error("Creature/siege cross audit found an empty core catalog");
		BattleGymEnvironment::RuntimeFactory creatureSiegeRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed);
		};
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t terminalAtResetCount = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(const auto * faction : towns)
		{
			for(const auto * creature : creatures)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{creature->getId().getNum(), 1000}};
				scenario.defender.army = scenario.attacker.army;
				scenario.attacker.hero.included = false;
				scenario.defender.hero.included = false;
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				scenario.siege.enabled = true;
				scenario.siege.castle = true;
				scenario.siege.townFactionId = faction->getId().getNum();
				BattleGymEnvironment environment(creatureSiegeRuntimeFactory, scenario, 0x175 + fixtureCount);
				verifyBattleContextObservation(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto parentHash = environment.stateHash();
				const auto parentActions = environment.legalActions();
				if(parentActions.empty())
				{
					const auto observation = environment.observation();
					const auto terminal = environment.status();
					if(observation.winner == -2 || !terminal.terminated
						|| terminal.winner != observation.winner)
						throw std::runtime_error("Creature/siege fixture has no legal action in a nonterminal state for "
							+ creature->getJsonKey() + " vs " + faction->getJsonKey());
					const auto terminalSnapshot = environment.snapshot();
					auto terminalClone = environment.clone();
					if(terminalClone->stateHash() != parentHash)
						throw std::runtime_error("Creature/siege terminal clone changed its native result");
					environment.restore(terminalSnapshot);
					if(environment.stateHash() != parentHash)
						throw std::runtime_error("Creature/siege terminal snapshot restore changed its native result");
					++terminalAtResetCount;
					++fixtureCount;
					continue;
				}
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Creature/siege fixture exposed no candidates for "
						+ creature->getJsonKey() + " vs " + faction->getJsonKey());
				candidateCount += actions;
				const auto currentTargets = verifyActionTargetCompleteness(environment, true);
				targetCounts.tried += currentTargets.tried;
				targetCounts.accepted += currentTargets.accepted;
				auto clone = environment.clone();
				if(clone->stateHash() != parentHash
					|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
					throw std::runtime_error("Creature/siege clone changed state or legal actions for "
						+ creature->getJsonKey() + " vs " + faction->getJsonKey());
				if(!environment.step(parentActions.front()).accepted || !environment.undo()
					|| environment.stateHash() != parentHash)
					throw std::runtime_error("Creature/siege apply/undo replay diverged for "
						+ creature->getJsonKey() + " vs " + faction->getJsonKey());
				++fixtureCount;
			}
		}
		std::cout << "creature_siege_cross_setups=" << fixtureCount
			<< " core_creatures=" << creatures.size()
			<< " core_towns=" << towns.size()
			<< " fortification=castle"
			<< " terminal_at_reset=" << terminalAtResetCount
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " omitted=0 clone_and_replay=identical\n";
		return 0;
	}
	if(auditHeroSiegeCross)
	{
		struct FortificationLevel
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<FortificationLevel, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(heroes.empty() || towns.empty())
			throw std::runtime_error("Hero/siege cross audit found an empty core catalog");

		BattleGymEnvironment::RuntimeFactory heroSiegeRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		std::set<std::tuple<int32_t, int32_t, size_t>> heroTownFortificationCases;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(size_t heroIndex = 0; heroIndex < heroes.size(); ++heroIndex)
		{
			const auto * hero = heroes[heroIndex];
			for(size_t townIndex = 0; townIndex < towns.size(); ++townIndex)
			{
				const auto * faction = towns[townIndex];
				for(size_t levelIndex = 0; levelIndex < fortificationLevels.size(); ++levelIndex)
				{
					const auto & level = fortificationLevels[levelIndex];
					BattleGymScenarioConfig scenario = defaultScenario;
					scenario.attacker.hero.heroTypeId = hero->getId().getNum();
					scenario.defender.hero.heroTypeId = hero->getId().getNum();
					scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
					scenario.siege.enabled = true;
					scenario.siege.fort = level.fort;
					scenario.siege.citadel = level.citadel;
					scenario.siege.castle = level.castle;
					scenario.siege.townFactionId = faction->getId().getNum();
					const uint64_t seed = 0x51E6E175ull + fixtureCount;
					BattleGymEnvironment environment(heroSiegeRuntimeFactory, scenario, seed);
					verifyBattleContextObservation(environment);
					verifyHeroSpellObservationMatchesNativeCatalog(environment);
					verifyUnitObservationMatchesNative(environment);
					const auto observation = environment.observation();
					const auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
					const auto * town = battle ? battle->battleGetDefendedTown() : nullptr;
					if(!town || town->getFaction() != faction
						|| town->hasBuilt(BuildingID::FORT) != (levelIndex > 0)
						|| town->hasBuilt(BuildingID::CITADEL) != (levelIndex > 1)
						|| town->hasBuilt(BuildingID::CASTLE) != (levelIndex > 2)
						|| observation.heroTypeIds != std::array<int32_t, 2>{hero->getId().getNum(), hero->getId().getNum()})
						throw std::runtime_error(
							"Hero/siege fixture did not preserve the requested VCMI hero, town, or fortification setup");
					const uint64_t parentHash = environment.stateHash();
					const auto parentActions = environment.legalActions();
					if(parentActions.empty())
						throw std::runtime_error("Hero/siege fixture has no legal action for hero "
							+ hero->getJsonKey() + " and town " + faction->getJsonKey());
					const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
					if(actions == 0)
						throw std::runtime_error("Hero/siege fixture exposed no candidates for hero "
							+ hero->getJsonKey() + " and town " + faction->getJsonKey());
					candidateCount += actions;
					heroTownFortificationCases.emplace(hero->getId().getNum(), faction->getId().getNum(), levelIndex);

					// Probe every hero against Castle walls and every town/fortification
					// pair against one hero. This gives each dimension a full target audit.
					if((townIndex == 0 && levelIndex == 3) || heroIndex == 0)
					{
						const auto parentSnapshot = environment.snapshot();
						auto clone = environment.clone();
						if(clone->stateHash() != parentHash
							|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
							throw std::runtime_error("Hero/siege clone changed its parent state or legal actions");
						const auto forward = clone->stepForward(0);
						if(!forward.accepted)
							throw std::runtime_error("Hero/siege clone rejected its first native candidate");
						const uint64_t childHash = clone->stateHash();
						clone->restore(parentSnapshot);
						if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
							|| clone->stateHash() != childHash)
							throw std::runtime_error("Hero/siege snapshot restore/replay changed its child hash");
						++snapshotCloneReplayFixtures;
						const auto targets = verifyActionTargetCompleteness(environment, true);
						targetCounts.tried += targets.tried;
						targetCounts.accepted += targets.accepted;
						++targetAuditFixtures;
					}
					if(environment.stateHash() != parentHash)
						throw std::runtime_error("Hero/siege candidate or target audit changed its parent state");
					++fixtureCount;
				}
			}
			if((heroIndex + 1) % 25 == 0 || heroIndex + 1 == heroes.size())
				std::cout << "hero_siege_progress heroes=" << heroIndex + 1 << '/' << heroes.size()
					<< " fixtures=" << fixtureCount << '\n';
		}
		const size_t expectedFixtures = heroes.size() * towns.size() * fortificationLevels.size();
		if(fixtureCount != expectedFixtures || heroTownFortificationCases.size() != expectedFixtures
			|| candidateCount == 0 || targetAuditFixtures == 0)
			throw std::runtime_error("Hero/siege cross audit did not cover the full hero/town/fortification product");
		std::cout << "hero_siege_cross_setups=" << fixtureCount
			<< " core_heroes=" << heroes.size() << " core_towns=" << towns.size()
			<< " fortification_levels=" << fortificationLevels.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditArtifactSiegeCross)
	{
		struct FortificationLevel
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<FortificationLevel, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		std::vector<const CArtifact *> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact);
		}
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(artifacts.size() != 120 || towns.size() != 9)
			throw std::runtime_error("Pinned core artifact or town catalog changed; artifact/siege cross needs review");

		BattleGymEnvironment::RuntimeFactory artifactSiegeRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		std::set<std::tuple<int32_t, int32_t, size_t>> artifactTownFortificationCases;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(size_t artifactIndex = 0; artifactIndex < artifacts.size(); ++artifactIndex)
		{
			const auto * artifact = artifacts[artifactIndex];
			for(size_t townIndex = 0; townIndex < towns.size(); ++townIndex)
			{
				const auto * faction = towns[townIndex];
				for(size_t levelIndex = 0; levelIndex < fortificationLevels.size(); ++levelIndex)
				{
					const auto & level = fortificationLevels[levelIndex];
					BattleGymScenarioConfig scenario = defaultScenario;
					scenario.attacker.hero.clearStartingArtifacts = true;
					scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
					scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
					scenario.siege.enabled = true;
					scenario.siege.fort = level.fort;
					scenario.siege.citadel = level.citadel;
					scenario.siege.castle = level.castle;
					scenario.siege.townFactionId = faction->getId().getNum();
					BattleGymEnvironment environment(artifactSiegeRuntimeFactory, scenario,
						0xA1751E6Eull + fixtureCount);
					verifyBattleContextObservation(environment);
					verifyHeroSpellObservationMatchesNativeCatalog(environment);
					verifyUnitObservationMatchesNative(environment);
					const auto observation = environment.observation();
					verifyCachedBonusObservationMatchesNative(environment);
					const auto & loadout = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
					if(std::none_of(loadout.begin(), loadout.end(), [&](const auto & item)
						{ return item[1] == artifact->getId().getNum(); }))
						throw std::runtime_error("Artifact/siege fixture did not preserve configured artifact "
							+ artifact->getJsonKey());
					auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
					const auto * town = battle ? battle->battleGetDefendedTown() : nullptr;
					if(!town || town->getFaction() != faction
						|| town->hasBuilt(BuildingID::FORT) != (levelIndex > 0)
						|| town->hasBuilt(BuildingID::CITADEL) != (levelIndex > 1)
						|| town->hasBuilt(BuildingID::CASTLE) != (levelIndex > 2))
						throw std::runtime_error("Artifact/siege fixture did not preserve the requested VCMI town and fortification setup");
					const uint64_t parentHash = environment.stateHash();
					const auto parentActions = environment.legalActions();
					if(parentActions.empty())
						throw std::runtime_error("Artifact/siege fixture has no legal action for artifact "
							+ artifact->getJsonKey() + " and town " + faction->getJsonKey());
					const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
					if(actions == 0)
						throw std::runtime_error("Artifact/siege fixture exposed no candidates for artifact "
							+ artifact->getJsonKey() + " and town " + faction->getJsonKey());
					candidateCount += actions;
					artifactTownFortificationCases.emplace(artifact->getId().getNum(), faction->getId().getNum(), levelIndex);

					// Audit the full artifact row against one town and all town/fortification
					// pairs against one artifact.
					if((townIndex == 0 && levelIndex == 3) || artifactIndex == 0)
					{
						const auto parentSnapshot = environment.snapshot();
						auto clone = environment.clone();
						if(clone->stateHash() != parentHash
							|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
							throw std::runtime_error("Artifact/siege clone changed its parent state or legal actions");
						const auto forward = clone->stepForward(0);
						if(!forward.accepted)
							throw std::runtime_error("Artifact/siege clone rejected its first native candidate");
						const uint64_t childHash = clone->stateHash();
						clone->restore(parentSnapshot);
						if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
							|| clone->stateHash() != childHash)
							throw std::runtime_error("Artifact/siege snapshot restore/replay changed its child hash");
						++snapshotCloneReplayFixtures;
						const auto targets = verifyActionTargetCompleteness(environment, true);
						targetCounts.tried += targets.tried;
						targetCounts.accepted += targets.accepted;
						++targetAuditFixtures;
					}
					if(environment.stateHash() != parentHash)
						throw std::runtime_error("Artifact/siege candidate or target audit changed its parent state");
					++fixtureCount;
				}
			}
			if((artifactIndex + 1) % 20 == 0 || artifactIndex + 1 == artifacts.size())
				std::cout << "artifact_siege_progress artifacts=" << artifactIndex + 1 << '/' << artifacts.size()
					<< " fixtures=" << fixtureCount << '\n';
		}
		const size_t expectedFixtures = artifacts.size() * towns.size() * fortificationLevels.size();
		if(fixtureCount != expectedFixtures || artifactTownFortificationCases.size() != expectedFixtures
			|| candidateCount == 0 || targetAuditFixtures == 0)
			throw std::runtime_error("Artifact/siege cross audit did not cover the full artifact/town/fortification product");
		std::cout << "artifact_siege_cross_setups=" << fixtureCount
			<< " core_hero_artifacts=" << artifacts.size() << " core_towns=" << towns.size()
			<< " fortification_levels=" << fortificationLevels.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditArtifactPairSiegeCross)
	{
		struct FortificationLevel
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<FortificationLevel, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		std::vector<const CArtifact *> artifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				artifacts.push_back(artifact);
		}
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(artifacts.size() != 120 || towns.size() != 9)
			throw std::runtime_error("Pinned core artifact or town catalog changed; artifact-pair/siege cross needs review");

		BattleGymEnvironment::RuntimeFactory artifactPairSiegeRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		std::set<std::pair<int32_t, int32_t>> artifactPairs;
		std::set<std::pair<int32_t, int32_t>> artifactTownPairs;
		std::set<std::pair<int32_t, size_t>> artifactFortificationPairs;
		std::set<std::pair<int32_t, size_t>> townFortificationPairs;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		size_t combinedLoadouts = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(size_t firstIndex = 0; firstIndex < artifacts.size(); ++firstIndex)
		{
			for(size_t secondIndex = firstIndex + 1; secondIndex < artifacts.size(); ++secondIndex)
			{
				const size_t townIndex = (firstIndex + secondIndex) % towns.size();
				const size_t levelIndex = fixtureCount % fortificationLevels.size();
				const auto * firstArtifact = artifacts[firstIndex];
				const auto * secondArtifact = artifacts[secondIndex];
				const auto * faction = towns[townIndex];
				const auto & level = fortificationLevels[levelIndex];
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {
					firstArtifact->getId().getNum(), secondArtifact->getId().getNum()};
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				scenario.siege.enabled = true;
				scenario.siege.fort = level.fort;
				scenario.siege.citadel = level.citadel;
				scenario.siege.castle = level.castle;
				scenario.siege.townFactionId = faction->getId().getNum();
				BattleGymEnvironment environment(artifactPairSiegeRuntimeFactory, scenario,
					0xA271F175ull + fixtureCount);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				verifyCachedBonusObservationMatchesNative(environment);
				const auto & loadout = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
				std::set<int32_t> equippedTypeIDs;
				for(const auto & item : loadout)
					equippedTypeIDs.insert(static_cast<int32_t>(item[1]));
				const bool firstPreserved = equippedTypeIDs.contains(firstArtifact->getId().getNum());
				const bool secondPreserved = equippedTypeIDs.contains(secondArtifact->getId().getNum());
				std::set<int32_t> expectedCombinations;
				for(const auto & artifactEntry : library.arth->objects)
				{
					const auto * combinedArtifact = artifactEntry.get();
					if(!combinedArtifact || !combinedArtifact->isCombined()
						|| combinedArtifact->getConstituents().size() != 2)
						continue;
					const auto & parts = combinedArtifact->getConstituents();
					const int32_t part0 = parts[0]->getId().getNum();
					const int32_t part1 = parts[1]->getId().getNum();
					if((part0 == firstArtifact->getId().getNum() && part1 == secondArtifact->getId().getNum())
						|| (part1 == firstArtifact->getId().getNum() && part0 == secondArtifact->getId().getNum()))
						expectedCombinations.insert(combinedArtifact->getId().getNum());
				}
				const bool combined = std::any_of(expectedCombinations.begin(), expectedCombinations.end(),
					[&](int32_t typeID) { return equippedTypeIDs.contains(typeID); });
				if(!combined && (!firstPreserved || !secondPreserved))
					throw std::runtime_error("VCMI did not preserve or combine artifact pair in a siege: "
						+ std::to_string(firstArtifact->getId().getNum()) + ','
						+ std::to_string(secondArtifact->getId().getNum()));
				if(!combined && equippedTypeIDs.size() != 2)
					throw std::runtime_error("Artifact-pair/siege fixture contains unexpected starting artifacts");
				if(combined)
					++combinedLoadouts;
				auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
				const auto * town = battle ? battle->battleGetDefendedTown() : nullptr;
				if(!town || town->getFaction() != faction
					|| town->hasBuilt(BuildingID::FORT) != (levelIndex > 0)
					|| town->hasBuilt(BuildingID::CITADEL) != (levelIndex > 1)
					|| town->hasBuilt(BuildingID::CASTLE) != (levelIndex > 2))
					throw std::runtime_error("Artifact-pair/siege fixture did not preserve the requested native siege setup");
				const uint64_t parentHash = environment.stateHash();
				const auto parentActions = environment.legalActions();
				if(parentActions.empty())
					throw std::runtime_error("Artifact-pair/siege fixture has no legal VCMI actions");
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Artifact-pair/siege fixture exposed no native legal candidates");
				candidateCount += actions;
				artifactPairs.emplace(firstArtifact->getId().getNum(), secondArtifact->getId().getNum());
				for(const int32_t artifactID : {firstArtifact->getId().getNum(), secondArtifact->getId().getNum()})
				{
					artifactTownPairs.emplace(artifactID, faction->getId().getNum());
					artifactFortificationPairs.emplace(artifactID, levelIndex);
				}
				townFortificationPairs.emplace(faction->getId().getNum(), levelIndex);

				// The first artifact row covers every second artifact; its cyclic
				// siege assignments cover every town and fortification combination.
				if(firstIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Artifact-pair/siege clone changed parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Artifact-pair/siege clone rejected its first candidate");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Artifact-pair/siege restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Artifact-pair/siege apply/undo changed its parent state");
				++fixtureCount;
			}
			std::cout << "artifact_pair_siege_progress first_artifact=" << artifacts[firstIndex]->getId().getNum()
				<< " fixtures=" << fixtureCount << '/' << (artifacts.size() * (artifacts.size() - 1) / 2) << '\n';
		}
		const size_t expectedArtifactPairs = artifacts.size() * (artifacts.size() - 1) / 2;
		if(fixtureCount != expectedArtifactPairs || artifactPairs.size() != expectedArtifactPairs
			|| artifactTownPairs.size() != artifacts.size() * towns.size()
			|| artifactFortificationPairs.size() != artifacts.size() * fortificationLevels.size()
			|| townFortificationPairs.size() != towns.size() * fortificationLevels.size()
			|| targetAuditFixtures != artifacts.size() - 1)
			throw std::runtime_error("Artifact-pair/siege covering array missed a required pairwise catalog combination");
		std::cout << "artifact_pair_siege_cross_setups=" << fixtureCount
			<< " core_hero_artifacts=" << artifacts.size() << " core_towns=" << towns.size()
			<< " fortification_levels=" << fortificationLevels.size()
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " combined_loadouts=" << combinedLoadouts
			<< " action_types=" << observedTypes.size()
			<< " artifact_pairs=" << artifactPairs.size()
			<< " artifact_town_pairs=" << artifactTownPairs.size()
			<< " artifact_fortification_pairs=" << artifactFortificationPairs.size()
			<< " town_fortification_pairs=" << townFortificationPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCombinedArtifactSiegeCross)
	{
		struct FortificationLevel
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<FortificationLevel, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		std::vector<const CArtifact *> combinedArtifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core" || !artifact->isCombined())
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				combinedArtifacts.push_back(artifact);
		}
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(combinedArtifacts.size() != 12 || towns.size() != 9)
			throw std::runtime_error("Pinned core combined-artifact or town catalog changed; combined-artifact/siege cross needs review");

		BattleGymEnvironment::RuntimeFactory combinedArtifactSiegeRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		std::set<std::tuple<int32_t, int32_t, size_t>> combinedArtifactTownFortificationCases;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		size_t fusedArtifacts = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(size_t artifactIndex = 0; artifactIndex < combinedArtifacts.size(); ++artifactIndex)
		{
			const auto * artifact = combinedArtifacts[artifactIndex];
			for(size_t townIndex = 0; townIndex < towns.size(); ++townIndex)
			{
				const auto * faction = towns[townIndex];
				for(size_t levelIndex = 0; levelIndex < fortificationLevels.size(); ++levelIndex)
				{
					const auto & level = fortificationLevels[levelIndex];
					BattleGymScenarioConfig scenario = defaultScenario;
					scenario.attacker.army = {{0, 20}};
					scenario.defender.army = {{0, 20}};
					scenario.attacker.hero.clearStartingArtifacts = true;
					scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
					scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
					scenario.siege.enabled = true;
					scenario.siege.fort = level.fort;
					scenario.siege.citadel = level.citadel;
					scenario.siege.castle = level.castle;
					scenario.siege.townFactionId = faction->getId().getNum();
					BattleGymEnvironment environment(combinedArtifactSiegeRuntimeFactory, scenario,
						0xC0A57E175ull + fixtureCount);
					verifyBattleContextObservation(environment);
					verifyHeroSpellObservationMatchesNativeCatalog(environment);
					verifyUnitObservationMatchesNative(environment);
					const auto observation = environment.observation();
					verifyCachedBonusObservationMatchesNative(environment);
					const auto & loadout = observation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)];
					if(std::none_of(loadout.begin(), loadout.end(), [&](const auto & entry)
						{ return entry[1] == artifact->getId().getNum(); }))
						throw std::runtime_error("VCMI did not preserve configured combined artifact in siege: "
							+ artifact->getJsonKey());
					auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
					const auto * hero = battle ? battle->getSideHero(BattleSide::ATTACKER) : nullptr;
					const ArtifactPosition artifactPosition = hero
						? hero->getArtPos(artifact->getId(), false, false) : ArtifactPosition::PRE_FIRST;
					const auto * instance = hero && artifactPosition != ArtifactPosition::PRE_FIRST
						? hero->getArt(artifactPosition, false) : nullptr;
					if(!instance || !instance->isCombined())
						throw std::runtime_error("VCMI combined artifact instance lost its native component state in siege");
					if(artifact->isFused())
						++fusedArtifacts;
					else if(!instance->hasParts())
						throw std::runtime_error("Non-fused combined artifact lost native parts in siege");
					const auto * defendedTown = battle ? battle->battleGetDefendedTown() : nullptr;
					if(!defendedTown || defendedTown->getFaction() != faction
						|| defendedTown->hasBuilt(BuildingID::FORT) != (levelIndex > 0)
						|| defendedTown->hasBuilt(BuildingID::CITADEL) != (levelIndex > 1)
						|| defendedTown->hasBuilt(BuildingID::CASTLE) != (levelIndex > 2))
						throw std::runtime_error("Combined-artifact/siege fixture changed the requested town or fortification setup");
					const uint64_t parentHash = environment.stateHash();
					const auto parentActions = environment.legalActions();
					if(parentActions.empty())
						throw std::runtime_error("Combined-artifact/siege fixture has no legal VCMI actions");
					const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
					if(actions == 0)
						throw std::runtime_error("Combined-artifact/siege fixture exposed no native legal candidates");
					candidateCount += actions;
					combinedArtifactTownFortificationCases.emplace(artifact->getId().getNum(),
						faction->getId().getNum(), levelIndex);

					if((townIndex == 0 && levelIndex == 3) || artifactIndex == 0)
					{
						const auto parentSnapshot = environment.snapshot();
						auto clone = environment.clone();
						if(clone->stateHash() != parentHash
							|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
							throw std::runtime_error("Combined-artifact/siege clone changed its parent state or legal actions");
						const auto forward = clone->stepForward(0);
						if(!forward.accepted)
							throw std::runtime_error("Combined-artifact/siege clone rejected its first native candidate");
						const uint64_t childHash = clone->stateHash();
						clone->restore(parentSnapshot);
						if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
							|| clone->stateHash() != childHash)
							throw std::runtime_error("Combined-artifact/siege snapshot replay changed its child hash");
						++snapshotCloneReplayFixtures;
						const auto targets = verifyActionTargetCompleteness(environment, true);
						targetCounts.tried += targets.tried;
						targetCounts.accepted += targets.accepted;
						++targetAuditFixtures;
					}
					if(environment.stateHash() != parentHash)
						throw std::runtime_error("Combined-artifact/siege audit changed its parent state");
					++fixtureCount;
				}
			}
			std::cout << "combined_artifact_siege_progress artifact=" << artifact->getJsonKey()
				<< " fixtures=" << fixtureCount << '/' << combinedArtifacts.size() * towns.size() * fortificationLevels.size()
				<< '\n';
		}
		const size_t expectedFixtures = combinedArtifacts.size() * towns.size() * fortificationLevels.size();
		if(fixtureCount != expectedFixtures || combinedArtifactTownFortificationCases.size() != expectedFixtures
			|| targetAuditFixtures != towns.size() * fortificationLevels.size() + combinedArtifacts.size() - 1)
			throw std::runtime_error("Combined-artifact/siege audit missed a town/fortification fixture");
		std::cout << "combined_artifact_siege_cross_setups=" << fixtureCount
			<< " core_combined_artifacts=" << combinedArtifacts.size() << " core_towns=" << towns.size()
			<< " fortification_levels=" << fortificationLevels.size()
			<< " fused_artifacts=" << fusedArtifacts
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCombinedArtifactHeroSiegeCross)
	{
		struct FortificationLevel
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<FortificationLevel, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		std::vector<const CHero *> heroes;
		for(const auto & heroEntry : library.heroh->objects)
			if(heroEntry && heroEntry->getModScope() == "core")
				heroes.push_back(heroEntry.get());
		std::vector<const CArtifact *> combinedArtifacts;
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core" || !artifact->isCombined())
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots != artifact->getPossibleSlots().end() && !heroSlots->second.empty())
				combinedArtifacts.push_back(artifact);
		}
		std::vector<const CFaction *> towns;
		for(const auto & faction : library.townh->objects)
			if(faction && faction->getModScope() == "core" && faction->town)
				towns.push_back(faction.get());
		if(heroes.size() != 163 || combinedArtifacts.size() != 12 || towns.size() != 9)
			throw std::runtime_error("Pinned core hero, combination-artifact, or town catalogs changed; covering array needs review");

		BattleGymEnvironment::RuntimeFactory runtimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		std::set<std::pair<int32_t, int32_t>> heroArtifactPairs;
		std::set<std::pair<int32_t, int32_t>> heroTownPairs;
		std::set<std::pair<int32_t, size_t>> heroFortificationPairs;
		std::set<std::pair<int32_t, int32_t>> artifactTownPairs;
		std::set<std::pair<int32_t, size_t>> artifactFortificationPairs;
		std::set<std::pair<int32_t, size_t>> townFortificationPairs;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		size_t targetAuditFixtures = 0;
		size_t snapshotCloneReplayFixtures = 0;
		size_t fusedArtifacts = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(size_t heroIndex = 0; heroIndex < heroes.size(); ++heroIndex)
		{
			const auto * heroType = heroes[heroIndex];
			for(size_t artifactIndex = 0; artifactIndex < combinedArtifacts.size(); ++artifactIndex)
			{
				const auto * artifact = combinedArtifacts[artifactIndex];
				const size_t townIndex = (heroIndex + artifactIndex) % towns.size();
				const size_t levelIndex = (heroIndex + artifactIndex) % fortificationLevels.size();
				const auto * faction = towns[townIndex];
				const auto & level = fortificationLevels[levelIndex];
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.army = {{0, 20}};
				scenario.defender.army = {{0, 20}};
				scenario.attacker.hero.heroTypeId = heroType->getId().getNum();
				scenario.defender.hero.heroTypeId = heroType->getId().getNum();
				scenario.attacker.hero.clearStartingArtifacts = true;
				scenario.defender.hero.clearStartingArtifacts = true;
				scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
				scenario.defender.hero.artifacts = {artifact->getId().getNum()};
				scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
				scenario.siege.enabled = true;
				scenario.siege.fort = level.fort;
				scenario.siege.citadel = level.citadel;
				scenario.siege.castle = level.castle;
				scenario.siege.townFactionId = faction->getId().getNum();
				BattleGymEnvironment environment(runtimeFactory, scenario, 0xC0A57E175ull + fixtureCount);
				verifyBattleContextObservation(environment);
				verifyHeroSpellObservationMatchesNativeCatalog(environment);
				verifyUnitObservationMatchesNative(environment);
				const auto observation = environment.observation();
				verifyCachedBonusObservationMatchesNative(environment);
				if(observation.heroTypeIds != std::array<int32_t, 2>{
					heroType->getId().getNum(), heroType->getId().getNum()})
					throw std::runtime_error("Combined-artifact/hero/siege fixture changed its requested hero types");
				for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
				{
					const auto & loadout = observation.heroArtifacts[static_cast<size_t>(side)];
					if(std::none_of(loadout.begin(), loadout.end(), [&](const auto & entry)
						{ return entry[1] == artifact->getId().getNum(); }))
						throw std::runtime_error("VCMI did not preserve a configured combination artifact on both sides");
					const auto * hero = environment.runtime().gameState().getBattle(environment.runtime().battleID())
						->getSideHero(side);
					const ArtifactPosition position = hero
						? hero->getArtPos(artifact->getId(), false, false) : ArtifactPosition::PRE_FIRST;
					const auto * instance = hero && position != ArtifactPosition::PRE_FIRST
						? hero->getArt(position, false) : nullptr;
					if(!instance || !instance->isCombined()
						|| (!artifact->isFused() && !instance->hasParts()))
						throw std::runtime_error("VCMI combination artifact lost its native component state on one side");
				}
				if(artifact->isFused())
					++fusedArtifacts;
				auto * battle = environment.runtime().gameState().getBattle(environment.runtime().battleID());
				const auto * defendedTown = battle ? battle->battleGetDefendedTown() : nullptr;
				if(!defendedTown || defendedTown->getFaction() != faction
					|| defendedTown->hasBuilt(BuildingID::FORT) != (levelIndex > 0)
					|| defendedTown->hasBuilt(BuildingID::CITADEL) != (levelIndex > 1)
					|| defendedTown->hasBuilt(BuildingID::CASTLE) != (levelIndex > 2))
					throw std::runtime_error("Combined-artifact/hero/siege fixture changed town or fortification state");
				const uint64_t parentHash = environment.stateHash();
				const auto parentActions = environment.legalActions();
				if(parentActions.empty())
					throw std::runtime_error("Combined-artifact/hero/siege fixture has no native legal actions");
				const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
				if(actions == 0)
					throw std::runtime_error("Combined-artifact/hero/siege fixture exposed no legal candidates");
				candidateCount += actions;
				const int32_t heroID = heroType->getId().getNum();
				const int32_t artifactID = artifact->getId().getNum();
				heroArtifactPairs.emplace(heroID, artifactID);
				heroTownPairs.emplace(heroID, faction->getId().getNum());
				heroFortificationPairs.emplace(heroID, levelIndex);
				artifactTownPairs.emplace(artifactID, faction->getId().getNum());
				artifactFortificationPairs.emplace(artifactID, levelIndex);
				townFortificationPairs.emplace(faction->getId().getNum(), levelIndex);

				if(heroIndex == 0 || artifactIndex == 0)
				{
					const auto parentSnapshot = environment.snapshot();
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Combined-artifact/hero/siege clone changed its parent actions or hash");
					const auto forward = clone->stepForward(0);
					if(!forward.accepted)
						throw std::runtime_error("Combined-artifact/hero/siege clone rejected its first action");
					const uint64_t childHash = clone->stateHash();
					clone->restore(parentSnapshot);
					if(clone->stateHash() != parentHash || !clone->step(parentActions.front()).accepted
						|| clone->stateHash() != childHash)
						throw std::runtime_error("Combined-artifact/hero/siege restore/replay changed its child hash");
					++snapshotCloneReplayFixtures;
					const auto targets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += targets.tried;
					targetCounts.accepted += targets.accepted;
					++targetAuditFixtures;
				}
				if(environment.stateHash() != parentHash)
					throw std::runtime_error("Combined-artifact/hero/siege audit changed its parent state");
				++fixtureCount;
			}
			if((heroIndex + 1) % 25 == 0 || heroIndex + 1 == heroes.size())
				std::cout << "combined_artifact_hero_siege_progress heroes=" << heroIndex + 1
					<< '/' << heroes.size() << " fixtures=" << fixtureCount << '\n';
		}
		const size_t expectedFixtures = heroes.size() * combinedArtifacts.size();
		if(fixtureCount != expectedFixtures || heroArtifactPairs.size() != expectedFixtures
			|| heroTownPairs.size() != heroes.size() * towns.size()
			|| heroFortificationPairs.size() != heroes.size() * fortificationLevels.size()
			|| artifactTownPairs.size() != combinedArtifacts.size() * towns.size()
			|| artifactFortificationPairs.size() != combinedArtifacts.size() * fortificationLevels.size()
			|| townFortificationPairs.size() != towns.size() * fortificationLevels.size()
			|| targetAuditFixtures != heroes.size() + combinedArtifacts.size() - 1)
			throw std::runtime_error("Combined-artifact/hero/siege covering array missed a required pairwise catalog combination");
		std::cout << "combined_artifact_hero_siege_pairwise_setups=" << fixtureCount
			<< " core_heroes=" << heroes.size() << " core_combined_artifacts=" << combinedArtifacts.size()
			<< " core_towns=" << towns.size() << " fortification_levels=" << fortificationLevels.size()
			<< " fused_artifact_appearances=" << fusedArtifacts
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " hero_artifact_pairs=" << heroArtifactPairs.size()
			<< " hero_town_pairs=" << heroTownPairs.size()
			<< " hero_fortification_pairs=" << heroFortificationPairs.size()
			<< " artifact_town_pairs=" << artifactTownPairs.size()
			<< " artifact_fortification_pairs=" << artifactFortificationPairs.size()
			<< " town_fortification_pairs=" << townFortificationPairs.size()
			<< " target_audit_fixtures=" << targetAuditFixtures
			<< " snapshot_clone_forward_replay=" << snapshotCloneReplayFixtures
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " target_omitted=0 replay=identical\n";
		return 0;
	}
	if(auditSiegeCatalog)
	{
		struct SiegeFortification
		{
			bool fort;
			bool citadel;
			bool castle;
		};
		const std::array<SiegeFortification, 4> fortificationLevels{{
			{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}}};
		size_t townCount = 0;
		size_t buildingCount = 0;
		size_t fixtureCount = 0;
		size_t candidateCount = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		for(const auto & faction : library.townh->objects)
		{
			if(!faction || faction->getModScope() != "core" || !faction->town)
				continue;
			++townCount;
			std::vector<int32_t> additionalBuildings;
			for(const auto & [buildingID, building] : faction->town->buildings)
			{
				if(!building || buildingID == BuildingID::FORT || buildingID == BuildingID::CITADEL
					|| buildingID == BuildingID::CASTLE)
					continue;
				additionalBuildings.push_back(buildingID.getNum());
			}
			for(const auto & fortification : fortificationLevels)
			{
				std::vector<std::optional<int32_t>> buildingCases{std::nullopt};
				for(const int32_t buildingID : additionalBuildings)
					buildingCases.emplace_back(buildingID);
				for(const auto buildingCase : buildingCases)
				{
					BattleGymScenarioConfig scenario = defaultScenario;
					scenario.attacker.army = {{0, 20}};
					scenario.defender.army = {{0, 20}};
					scenario.attacker.hero.included = false;
					scenario.defender.hero.included = false;
					scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
					scenario.siege.enabled = true;
					scenario.siege.fort = fortification.fort;
					scenario.siege.citadel = fortification.citadel;
					scenario.siege.castle = fortification.castle;
					scenario.siege.townFactionId = faction->getId().getNum();
					if(buildingCase)
						scenario.siege.buildingIds = {*buildingCase};
					BattleGymEnvironment environment(runtimeFactory, scenario, 0x175 + fixtureCount);
					verifyBattleContextObservation(environment);
					verifyUnitObservationMatchesNative(environment);
					const auto parentHash = environment.stateHash();
					const auto parentActions = environment.legalActions();
					if(parentActions.empty())
						throw std::runtime_error("Native siege catalog fixture has no legal action for town "
							+ faction->getJsonKey());
					const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
					if(actions == 0)
						throw std::runtime_error("Native siege catalog fixture exposed no actions for town "
							+ faction->getJsonKey());
					candidateCount += actions;
					const auto currentTargets = verifyActionTargetCompleteness(environment, true);
					targetCounts.tried += currentTargets.tried;
					targetCounts.accepted += currentTargets.accepted;
					auto clone = environment.clone();
					if(clone->stateHash() != parentHash
						|| serializeBattleActions(clone->legalActions()) != serializeBattleActions(parentActions))
						throw std::runtime_error("Native siege catalog clone changed town state or legal actions for "
							+ faction->getJsonKey());
					if(!environment.step(parentActions.front()).accepted || !environment.undo()
						|| environment.stateHash() != parentHash)
						throw std::runtime_error("Native siege catalog snapshot/undo replay diverged for town "
							+ faction->getJsonKey());
					++fixtureCount;
					if(buildingCase)
						++buildingCount;
				}
			}
		}
		if(townCount == 0 || fixtureCount == 0)
			throw std::runtime_error("Native siege catalog audit found no core town factions");
		std::cout << "core_siege_towns=" << townCount
			<< " fortification_levels=" << fortificationLevels.size()
			<< " catalog_buildings=" << buildingCount
			<< " fixtures=" << fixtureCount
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " omitted=0 clone_and_replay=identical\n";
		return 0;
	}
	if(auditHeroCatalog)
	{
		size_t skillCount = 0;
		size_t artifactCount = 0;
		size_t heroTypeCount = 0;
		size_t candidateCount = 0;
		ActionTargetAuditCounts targetCounts;
		std::set<EActionType> observedTypes;
		uint64_t fixtureIndex = 0;
		auto auditScenario = [&](BattleGymScenarioConfig scenario)
		{
			scenario.attacker.army = {{0, 20}};
			scenario.defender.army = {{0, 20}};
			scenario.attacker.hero.included = true;
			scenario.attacker.hero.tacticsSkill = 0;
			scenario.defender.hero.included = false;
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			BattleGymEnvironment environment(runtimeFactory, scenario, 0x175 + fixtureIndex++);
			verifyBattleContextObservation(environment);
			verifyHeroSpellObservationMatchesNativeCatalog(environment);
			const size_t actions = verifyLegalActionsAtCurrentState(environment, observedTypes);
			if(actions == 0)
				throw std::runtime_error("Hero catalog fixture has no legal VCMI actions");
			candidateCount += actions;
			const auto currentTargets = verifyActionTargetCompleteness(environment, true);
			targetCounts.tried += currentTargets.tried;
			targetCounts.accepted += currentTargets.accepted;
		};

		for(const auto & skillEntry : library.skillh->objects)
		{
			const auto * skill = skillEntry.get();
			if(!skill || skill->getModScope() != "core"
				|| skill->getId() == SecondarySkill::TACTICS)
				continue;
			for(int32_t level = 1; level <= 3; ++level)
			{
				BattleGymScenarioConfig scenario = defaultScenario;
				scenario.attacker.hero.secondarySkills = {{skill->getId().getNum(), level}};
				auditScenario(std::move(scenario));
				++skillCount;
			}
		}
		for(int32_t level = 1; level <= 3; ++level)
		{
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.hero.tacticsSkill = level;
			auditScenario(std::move(scenario));
			++skillCount;
		}
		for(const auto & artifactEntry : library.arth->objects)
		{
			const auto * artifact = artifactEntry.get();
			if(!artifact || artifact->getModScope() != "core"
				|| !library.arth->legalArtifact(artifact->getId()))
				continue;
			const auto heroSlots = artifact->getPossibleSlots().find(ArtBearer::HERO);
			if(heroSlots == artifact->getPossibleSlots().end() || heroSlots->second.empty())
				continue;
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.hero.clearStartingArtifacts = true;
			scenario.attacker.hero.artifacts = {artifact->getId().getNum()};
			auditScenario(std::move(scenario));
			++artifactCount;
		}
		for(const auto & heroEntry : library.heroh->objects)
		{
			const auto * hero = heroEntry.get();
			if(!hero || hero->getModScope() != "core")
				continue;
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.hero.heroTypeId = hero->getId().getNum();
			auditScenario(std::move(scenario));
			++heroTypeCount;
		}
		if(skillCount == 0 || artifactCount == 0 || heroTypeCount == 0 || candidateCount == 0)
			throw std::runtime_error("Hero type/skill/artifact catalog audit found no testable setups");
		std::cout << "core_skill_setups=" << skillCount
			<< " core_hero_artifacts=" << artifactCount
			<< " core_hero_types=" << heroTypeCount
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << observedTypes.size()
			<< " target_probes=" << targetCounts.tried
			<< " native_accepted=" << targetCounts.accepted
			<< " omitted=0 replay=identical\n";
		return 0;
	}
	if(auditCoreCreatureRoster)
	{
		size_t creatureCount = 0;
		size_t excludedWarMachineCount = 0;
		size_t candidateCount = 0;
		ActionTargetAuditCounts rosterTargetCounts;
		std::set<EActionType> rosterActionTypes;
		library.creatures()->forEach([&](const Creature * creature, bool &)
		{
			if(!creature || creature->getModScope() != "core")
				return;
			switch(creature->getId().getNum())
			{
			case CreatureID::CATAPULT:
			case CreatureID::BALLISTA:
			case CreatureID::FIRST_AID_TENT:
			case CreatureID::AMMO_CART:
			case CreatureID::ARROW_TOWERS:
				++excludedWarMachineCount;
				return; // VCMI creates these through heroes or town siege setup, not army slots.
			default:
				break;
			}
			BattleGymScenarioConfig scenario = defaultScenario;
			scenario.attacker.army = {{creature->getId().getNum(), 20}};
			scenario.defender.army = scenario.attacker.army;
			scenario.attacker.hero.included = false;
			scenario.defender.hero.included = false;
			scenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};
			BattleGymEnvironment environment(runtimeFactory, scenario,
				0x175 + static_cast<uint64_t>(creature->getId().getNum()));
			const auto actions = environment.legalActions();
			if(actions.empty())
				throw std::runtime_error("Core creature roster fixture has no legal actions for " + creature->getJsonKey());
			candidateCount += verifyLegalActionsAtCurrentState(environment, rosterActionTypes);
			const auto targets = verifyActionTargetCompleteness(environment, true);
			rosterTargetCounts.tried += targets.tried;
			rosterTargetCounts.accepted += targets.accepted;
			++creatureCount;
		});
		if(creatureCount == 0 || candidateCount == 0)
			throw std::runtime_error("Core creature roster audit found no testable creatures or candidates");
		std::cout << "core_creature_roster=" << creatureCount
			<< " excluded_native_war_machines=" << excludedWarMachineCount
			<< " legal_candidates_applied_and_undone=" << candidateCount
			<< " action_types=" << rosterActionTypes.size()
			<< " target_probes=" << rosterTargetCounts.tried
			<< " native_accepted=" << rosterTargetCounts.accepted
			<< " omitted=0 replay=identical\n";
		return 0;
	}
	{
		BattleGymEnvironment::RuntimeFactory resourceRuntimeFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = false});
		};
		BattleGymScenarioConfig zeroGoldScenario = defaultScenario;
		zeroGoldScenario.attacker.hero.tacticsSkill = 2;
		zeroGoldScenario.attacker.resources[6] = 0; // GameResID::GOLD
		BattleGymEnvironment zeroGoldEnvironment(resourceRuntimeFactory, zeroGoldScenario, 0x175);
		auto * zeroGoldBattle = zeroGoldEnvironment.runtime().gameState().getBattle(zeroGoldEnvironment.runtime().battleID());
		if(!zeroGoldBattle || zeroGoldBattle->battleGetTacticDist() <= 0)
			throw std::runtime_error("Resource setup fixture did not remain in the VCMI tactics phase");
		const auto attackerPlayer = zeroGoldBattle->sideToPlayer(BattleSide::ATTACKER);
		const auto surrenderCost = zeroGoldBattle->battleGetSurrenderCost(attackerPlayer);
		const auto zeroGoldObservation = zeroGoldEnvironment.observation();
		const auto zeroGoldActions = zeroGoldEnvironment.legalActions();
		if(surrenderCost <= 0
			|| zeroGoldObservation.playerResources[static_cast<size_t>(BattleSide::ATTACKER)][6] != 0
			|| std::any_of(zeroGoldActions.begin(), zeroGoldActions.end(), [](const BattleAction & action)
				{ return action.actionType == EActionType::SURRENDER; }))
			throw std::runtime_error("Configured VCMI gold did not control native surrender availability");
		BattleGymScenarioConfig fundedScenario = zeroGoldScenario;
		fundedScenario.attacker.resources[6] = surrenderCost;
		BattleGymEnvironment fundedEnvironment(resourceRuntimeFactory, fundedScenario, 0x175);
		const auto fundedActions = fundedEnvironment.legalActions();
		if(fundedEnvironment.observation().playerResources[static_cast<size_t>(BattleSide::ATTACKER)][6] != surrenderCost
			|| std::none_of(fundedActions.begin(), fundedActions.end(), [](const BattleAction & action)
				{ return action.actionType == EActionType::SURRENDER; }))
			throw std::runtime_error("Configured VCMI gold did not enable native surrender at its calculated cost");
		const auto fundedHash = fundedEnvironment.stateHash();
		bool rejectedDifferentResourceSnapshot = false;
		try
		{
			fundedEnvironment.restore(zeroGoldEnvironment.snapshot());
		}
		catch(const std::invalid_argument &)
		{
			rejectedDifferentResourceSnapshot = true;
		}
		if(!rejectedDifferentResourceSnapshot || fundedEnvironment.stateHash() != fundedHash)
			throw std::runtime_error("Snapshot compatibility omitted configured starting resources");
		BattleGymEnvironment differentSeedEnvironment(resourceRuntimeFactory, zeroGoldScenario, 0x176);
		const auto differentSeedHash = differentSeedEnvironment.stateHash();
		bool rejectedDifferentSeedSnapshot = false;
		try
		{
			differentSeedEnvironment.restore(zeroGoldEnvironment.snapshot());
		}
		catch(const std::invalid_argument &)
		{
			rejectedDifferentSeedSnapshot = true;
		}
		if(!rejectedDifferentSeedSnapshot || differentSeedEnvironment.stateHash() != differentSeedHash)
			throw std::runtime_error("Snapshot compatibility omitted the seeded fixture state");
		std::cout << "scenario_resources=all_seven_configurable gold_controls_native_surrender=verified\n";
	}
	bool heroArtifactSnapshotVerified = false;
	bool nativeChargedArtifactSpellVerified = false;
	{
		BattleGymScenarioConfig artifactStateScenario = defaultScenario;
		artifactStateScenario.attacker.hero.clearStartingArtifacts = true;
		artifactStateScenario.attacker.hero.artifacts = {7}; // pinned catalog Centaur's Axe
		artifactStateScenario.attacker.hero.tacticsSkill = 0;
		BattleGymEnvironment artifactStateEnvironment(runtimeFactory, artifactStateScenario, 0x175);
		auto * artifactBattle = artifactStateEnvironment.runtime().gameState().getBattle(
			artifactStateEnvironment.runtime().battleID());
		if(!artifactBattle)
			throw std::runtime_error("Artifact snapshot fixture has no active VCMI battle");
		const auto * artifactHero = artifactBattle->battleGetFightingHero(BattleSide::ATTACKER);
		if(!artifactHero)
			throw std::runtime_error("Artifact snapshot fixture has no attacker hero");
		auto * mutableHero = const_cast<CGHeroInstance *>(artifactHero);
		const CArtifactInstance * artifact = nullptr;
		for(const auto & [slot, artifactInfo] : artifactHero->artifactsWorn)
			if(const auto * item = artifactInfo.getArt(); item && item->getTypeId().getNum() == 7)
				artifact = item;
		for(const auto & artifactInfo : artifactHero->artifactsInBackpack)
			if(const auto * item = artifactInfo.getArt(); item && item->getTypeId().getNum() == 7)
				artifact = item;
		if(!artifact)
			throw std::runtime_error("Artifact snapshot fixture did not equip the configured VCMI artifact");
		auto * mutableArtifact = const_cast<CArtifactInstance *>(artifact);
		mutableArtifact->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT,
			BonusType::ARTIFACT_CHARGE, BonusSource::OTHER, 2, BonusSourceID(artifact->getId())));
		const ArtifactInstanceID artifactID = artifact->getId();
		const ArtifactPosition artifactSlot = artifactHero->getArtPos(artifact);
		const auto artifactParent = artifactStateEnvironment.snapshot();
		const auto artifactParentHash = artifactStateEnvironment.stateHash();
		const auto mutateArtifactBranch = [&]()
		{
			mutableArtifact->discharge(1);
			mutableHero->nodeHasChanged();
			artifactStateEnvironment.runtime().gameState().getMap().removeArtifactInstance(
				*mutableHero, artifactSlot);
			mutableHero->nodeHasChanged();
		};
		mutateArtifactBranch();
		const auto artifactChildHash = artifactStateEnvironment.stateHash();
		if(artifactChildHash == artifactParentHash
			|| artifactHero->getArtByInstanceId(artifactID)
			|| artifactStateEnvironment.runtime().gameState().getMap().getArtifactInstance(artifactID)->getCharges() != 1)
			throw std::runtime_error("Artifact snapshot fixture did not change inventory and charge state");
		artifactStateEnvironment.restore(artifactParent);
		const auto * restoredArtifactHero = artifactStateEnvironment.runtime().gameState().getHero(artifactHero->id);
		const auto * restoredArtifact = restoredArtifactHero ? restoredArtifactHero->getArtByInstanceId(artifactID) : nullptr;
		if(artifactStateEnvironment.stateHash() != artifactParentHash || !restoredArtifact
			|| restoredArtifactHero->getArtPos(restoredArtifact) != artifactSlot || restoredArtifact->getCharges() != 2)
			throw std::runtime_error("Snapshot restore did not return artifact inventory and charges to the parent state");
		mutableArtifact = const_cast<CArtifactInstance *>(artifactStateEnvironment.runtime().gameState().getMap().getArtifactInstance(artifactID));
		mutateArtifactBranch();
		if(artifactStateEnvironment.stateHash() != artifactChildHash)
			throw std::runtime_error("Artifact charge/removal replay diverged after snapshot restore");
		heroArtifactSnapshotVerified = true;
	}
	if(const auto fixture = findChargedSpellFixture(library))
	{
		BattleGymScenarioConfig chargedScenario = defaultScenario;
		chargedScenario.attacker.hero.artifactLoadout = {{fixture->artifactID,
			ArtifactPosition::FIRST_AVAILABLE, static_cast<int32_t>(fixture->chargeCost)}};
		chargedScenario.attacker.hero.fullMana = true;
		chargedScenario.attacker.hero.tacticsSkill = 0;
		BattleGymEnvironment chargedEnvironment(runtimeFactory, chargedScenario, 0x175);
		auto & chargedGym = chargedEnvironment.session();
		auto * chargedBattle = chargedEnvironment.runtime().gameState().getBattle(chargedEnvironment.runtime().battleID());
		if(!chargedBattle)
			throw std::runtime_error("Charged-artifact fixture has no active VCMI battle");
		const auto * chargedHero = chargedBattle->battleGetFightingHero(BattleSide::ATTACKER);
		if(!chargedHero)
			throw std::runtime_error("Charged-artifact fixture has no attacker hero");
		const CArtifactInstance * chargedArtifact = nullptr;
		for(const auto & [slot, artifactInfo] : chargedHero->artifactsWorn)
			if(const auto * artifact = artifactInfo.getArt(); artifact && artifact->getTypeId().getNum() == fixture->artifactID)
				chargedArtifact = artifact;
		for(const auto & artifactInfo : chargedHero->artifactsInBackpack)
			if(const auto * artifact = artifactInfo.getArt(); artifact && artifact->getTypeId().getNum() == fixture->artifactID)
				chargedArtifact = artifact;
		if(!chargedArtifact || chargedArtifact->getCharges() < fixture->chargeCost)
			throw std::runtime_error("VCMI did not give the charged-artifact fixture its configured starting charges");
		const auto chargedArtifactID = chargedArtifact->getId();
		const auto chargedObservation = chargedGym.observation();
		if(std::none_of(chargedObservation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)].begin(),
			chargedObservation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)].end(),
			[&](const auto & artifact)
			{
				return artifact[2] == chargedArtifactID.getNum() && artifact[3] == chargedArtifact->getCharges();
			}))
			throw std::runtime_error("Hero artifact observations omitted the VCMI charge count or instance ID");

		std::optional<BattleAction> chargedSpellAction;
		for(int decision = 0; decision < 40 && !chargedSpellAction; ++decision)
		{
			const auto actions = chargedGym.legalActions();
			auto cast = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL && action.spell == fixture->spell;
			});
			if(cast != actions.end())
			{
				chargedSpellAction = *cast;
				break;
			}
			auto progress = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::END_TACTIC_PHASE || action.actionType == EActionType::DEFEND;
			});
			if(progress == actions.end())
				break;
			const auto progressResult = chargedGym.step(*progress);
			if(!progressResult.accepted || progressResult.terminated)
				break;
		}
		if(!chargedSpellAction)
			throw std::runtime_error("VCMI did not expose the configured charged artifact spell as a legal hero action");
		const auto chargedParentHash = chargedGym.stateHash();
		const auto chargedParentCharges = chargedArtifact->getCharges();
		if(!chargedGym.step(*chargedSpellAction).accepted)
			throw std::runtime_error("VCMI rejected its legal charged-artifact hero spell action");
		const auto chargedChildHash = chargedGym.stateHash();
		const auto * chargedArtifactInstance = chargedEnvironment.runtime().gameState().getMap().getArtifactInstance(chargedArtifactID);
		if(chargedChildHash == chargedParentHash || chargedArtifactInstance->getCharges() != chargedParentCharges - fixture->chargeCost)
			throw std::runtime_error("Native charged-artifact spell did not consume the VCMI charge cost");
		if(!chargedGym.undo() || chargedGym.stateHash() != chargedParentHash)
			throw std::runtime_error("Battle snapshot restore failed to return a charged artifact to its parent state");
		const auto * restoredHero = chargedEnvironment.runtime().gameState().getHero(chargedHero->id);
		const auto * restoredArtifact = restoredHero ? restoredHero->getArtByInstanceId(chargedArtifactID) : nullptr;
		if(!restoredArtifact || restoredArtifact->getCharges() != chargedParentCharges)
			throw std::runtime_error("Battle snapshot restore failed to reattach or recharge a depleted VCMI artifact");
		if(!chargedGym.step(*chargedSpellAction).accepted || chargedGym.stateHash() != chargedChildHash)
			throw std::runtime_error("Charged-artifact spell replay diverged after snapshot undo");
		nativeChargedArtifactSpellVerified = true;
	}
	{
		auto tacticsRuntime = createBattleGymRuntime(library, defaultScenario, 0x175);
		auto & tacticsState = tacticsRuntime->gameState();
		auto & tacticsHandler = tacticsRuntime->gameHandler();
		auto * tacticsBattle = tacticsState.getBattle(tacticsRuntime->battleID());
		if(!tacticsBattle)
			throw std::runtime_error("VCMI did not retain the tactics fixture battle");
		if(tacticsBattle->battleGetTacticDist() > 0)
		{
			const BattleSide tacticsSide = tacticsBattle->battleGetTacticsSide();
			const PlayerColor tacticsPlayer = tacticsBattle->sideToPlayer(tacticsSide);
			const int32_t tacticsSurrenderCost = tacticsBattle->battleGetSurrenderCost(tacticsPlayer);
			auto * tacticsPlayerState = tacticsState.getPlayerState(tacticsPlayer);
			if(!tacticsBattle->battleCanFlee(tacticsPlayer) || tacticsSurrenderCost < 0 || !tacticsPlayerState)
				throw std::runtime_error("Tactics fixture does not permit retreat and surrender under VCMI rules");
			tacticsPlayerState->resources[EGameResID::GOLD] = std::max(
				tacticsPlayerState->resources[EGameResID::GOLD], tacticsSurrenderCost);
			BattleGymSession tacticsGym(tacticsState, tacticsHandler, tacticsRuntime->randomizer(), tacticsRuntime->battleID(), 0x175);
			const auto tacticsActions = tacticsGym.legalActions();
			tacticsGymActions = static_cast<int>(tacticsActions.size());
			const auto tacticsHash = tacticsGym.stateHash();
			const auto hasAction = [&](EActionType type)
			{
				return std::any_of(tacticsActions.begin(), tacticsActions.end(), [type](const BattleAction & action)
				{
					return action.actionType == type;
				});
			};
			if(!hasAction(EActionType::RETREAT))
				throw std::runtime_error("Tactics actions omitted VCMI's legal retreat action");
			if(tacticsPlayerState->resources[EGameResID::GOLD] >= tacticsSurrenderCost
				&& !hasAction(EActionType::SURRENDER))
				throw std::runtime_error("Tactics actions omitted VCMI's legal surrender action");
			if(tacticsActions.empty())
				throw std::runtime_error("BattleGymSession returned no actions during the VCMI tactics phase");
			tacticsTargetAudit = verifyTacticsTargetCompleteness(tacticsGym, *tacticsBattle);
			for(size_t actionIndex = 0; actionIndex < tacticsActions.size(); ++actionIndex)
			{
				tacticsActionTypes.insert(tacticsActions[actionIndex].actionType);
				if(!tacticsGym.step(actionIndex).accepted)
					throw std::runtime_error("BattleGymSession exposed a rejected tactics action at index " + std::to_string(actionIndex));
				if(!tacticsGym.undo() || tacticsGym.stateHash() != tacticsHash)
					throw std::runtime_error("BattleGymSession tactics action/undo failed to reproduce its parent state");
			}
		}
	}
	{
		BattleGymEnvironment resetProbe(runtimeFactory, 0x175);
		const auto initialResetHash = resetProbe.stateHash();
		const auto resetObservation = resetProbe.reset(0x175);
		if(resetProbe.stateHash() != initialResetHash || resetObservation.units.empty())
			throw std::runtime_error("BattleGymEnvironment reset(seed) did not reproduce the seeded fixture");
		BattleGymScenarioConfig customScenario = defaultScenario;
		customScenario.terrainId = 1; // official VCMI terrain ID: sand
		if(library.terrainTypeHandler->objects[customScenario.terrainId]->battleFields.empty())
			throw std::runtime_error("Sand terrain has no VCMI battlefield options for explicit battlefield fixture");
		customScenario.battlefieldId = library.terrainTypeHandler->objects[customScenario.terrainId]->battleFields.front().getNum();
		customScenario.attacker.hero.heroTypeId = 0;
		customScenario.defender.hero.heroTypeId = 1;
		customScenario.attacker.hero.artifactLoadout = {{7, ArtifactPosition::RIGHT_HAND, -1}}; // official VCMI Centaur's Axe
		customScenario.attacker.army = {{72, 19, 4}};
		customScenario.defender.army = {{24, 7, 1}, {0, 3, 5}};
		customScenario.attacker.formation = static_cast<int32_t>(EArmyFormation::TIGHT);
		customScenario.defender.formation = static_cast<int32_t>(EArmyFormation::TIGHT);
		const auto customObservation = resetProbe.reset(customScenario, 0x175);
		auto hasConfiguredStack = [&](int8_t side, int32_t creature, int32_t count, int32_t slot)
		{
			return std::any_of(customObservation.units.begin(), customObservation.units.end(), [&](const auto & unit)
			{
				return unit.side == side && unit.creatureId == creature && unit.count == count && unit.slot == slot;
			});
		};
		auto * customBattle = resetProbe.runtime().gameState().getBattle(resetProbe.runtime().battleID());
		if(customObservation.terrain != TerrainId(1).getNum()
			|| !customBattle || customBattle->battleGetBattlefieldType().getNum() != customScenario.battlefieldId
			|| customObservation.heroTypeIds[static_cast<size_t>(BattleSide::ATTACKER)] != 0
			|| customObservation.heroTypeIds[static_cast<size_t>(BattleSide::DEFENDER)] != 1
			|| !customBattle->battleGetFightingHero(BattleSide::ATTACKER)
			|| customBattle->battleGetFightingHero(BattleSide::ATTACKER)->getHeroTypeID().getNum() != 0
			|| !customBattle->battleGetFightingHero(BattleSide::DEFENDER)
			|| customBattle->battleGetFightingHero(BattleSide::DEFENDER)->getHeroTypeID().getNum() != 1
			|| customBattle->battleGetArmyObject(BattleSide::ATTACKER)->formation != EArmyFormation::TIGHT
			|| customBattle->battleGetArmyObject(BattleSide::DEFENDER)->formation != EArmyFormation::TIGHT)
			throw std::runtime_error("BattleGym reset did not apply configured VCMI terrain and army formations");
		if(std::none_of(customObservation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)].begin(),
			customObservation.heroArtifacts[static_cast<size_t>(BattleSide::ATTACKER)].end(),
			[](const auto & artifact) { return artifact[0] == ArtifactPosition::RIGHT_HAND && artifact[1] == 7; }))
			throw std::runtime_error("BattleGym reset did not place the configured VCMI artifact in its requested hero slot");
		if(customObservation.units.size() != 3 || !hasConfiguredStack(0, 72, 19, 4)
			|| !hasConfiguredStack(1, 24, 7, 1) || !hasConfiguredStack(1, 0, 3, 5))
		{
			std::string observed;
			for(const auto & unit : customObservation.units)
				observed += " side=" + std::to_string(unit.side) + " creature=" + std::to_string(unit.creatureId)
					+ " count=" + std::to_string(unit.count);
			throw std::runtime_error("BattleGymEnvironment reset(config, seed) did not install requested armies:" + observed);
		}
		const auto customHash = resetProbe.stateHash();
		auto customClone = resetProbe.clone();
		if(customClone->stateHash() != customHash || customClone->scenarioConfig().attacker.army.size() != 1)
			throw std::runtime_error("Cloning a configured battle lost its scenario or native battle state");
		if(customClone->reset(0x175).units.size() != 3 || customClone->stateHash() != customHash)
			throw std::runtime_error("Resetting a cloned battle did not retain its custom scenario configuration");
		bool duplicateArmySlotRejected = false;
		try
		{
			auto invalidArmy = customScenario;
			invalidArmy.attacker.army.push_back({24, 1, 4});
			BattleGymEnvironment rejectedArmy(runtimeFactory, invalidArmy, 0x175);
		}
		catch(const std::invalid_argument &)
		{
			duplicateArmySlotRejected = true;
		}
		if(!duplicateArmySlotRejected)
			throw std::runtime_error("Battle scenario accepted two stacks assigned to the same VCMI army slot");
		std::cout << "scenario_sparse_army_slots=reset_observation_clone_duplicate_guard_verified\n";
		auto * obstacleBattle = resetProbe.runtime().gameState().getBattle(resetProbe.runtime().battleID());
		if(!obstacleBattle)
			throw std::runtime_error("Configured fixture lost its VCMI battle before obstacle observation check");
		std::set<int16_t> occupiedHexes;
		for(const auto & stack : obstacleBattle->stacks)
			if(stack->alive())
				for(const auto & hex : stack->getHexes())
					occupiedHexes.insert(hex.toInt());
		BattleHex obstacleHex = BattleHex::INVALID;
		for(int16_t index = 0; index < GameConstants::BFIELD_SIZE; ++index)
			if(!occupiedHexes.contains(index))
			{
				obstacleHex = BattleHex(index);
				break;
			}
		if(!obstacleHex.isValid())
			throw std::runtime_error("Could not choose an empty hex for the spell obstacle observation fixture");
		SpellCreatedObstacle fixtureObstacle;
		fixtureObstacle.uniqueID = obstacleBattle->nextObstacleId();
		fixtureObstacle.ID = static_cast<int32_t>(SpellID::FORCE_FIELD);
		fixtureObstacle.pos = obstacleHex;
		fixtureObstacle.customSize.insert(obstacleHex);
		fixtureObstacle.turnsRemaining = 3;
		fixtureObstacle.casterSpellPower = 5;
		fixtureObstacle.spellLevel = 2;
		fixtureObstacle.minimalDamage = 17;
		fixtureObstacle.casterSide = BattleSide::ATTACKER;
		fixtureObstacle.trigger = SpellID::FIRE_WALL;
		fixtureObstacle.hidden = true;
		fixtureObstacle.passable = true;
		fixtureObstacle.trap = true;
		fixtureObstacle.removeOnTrigger = true;
		fixtureObstacle.revealed = true;
		fixtureObstacle.nativeVisible = false;
		ObstacleChanges obstacleChanges(fixtureObstacle.uniqueID, BattleChanges::EOperation::ADD);
		fixtureObstacle.toInfo(obstacleChanges);
		obstacleBattle->addObstacle(obstacleChanges);
		const auto obstacleHash = resetProbe.stateHash();
		const auto obstacleObservation = resetProbe.session().observation();
		const auto observedFixtureObstacle = std::find_if(obstacleObservation.obstacles.begin(), obstacleObservation.obstacles.end(),
			[&](const auto & item) { return item.id == fixtureObstacle.uniqueID; });
		if(resetProbe.stateHash() != obstacleHash || observedFixtureObstacle == obstacleObservation.obstacles.end()
			|| !observedFixtureObstacle->spellCreated || observedFixtureObstacle->spellState[0] != static_cast<int32_t>(SpellID::FIRE_WALL)
			|| observedFixtureObstacle->spellState[1] != 3 || observedFixtureObstacle->spellState[2] != 5
			|| observedFixtureObstacle->spellState[3] != 2 || observedFixtureObstacle->spellState[4] != 17
			|| observedFixtureObstacle->spellState[5] != static_cast<int32_t>(BattleSide::ATTACKER)
			|| observedFixtureObstacle->spellState[6] != 1 || observedFixtureObstacle->spellState[7] != 1
			|| observedFixtureObstacle->spellState[8] != 1 || observedFixtureObstacle->spellState[9] != 1
			|| observedFixtureObstacle->spellState[10] != 1 || observedFixtureObstacle->spellState[11] != 0
			|| std::find(observedFixtureObstacle->affectedHexes.begin(), observedFixtureObstacle->affectedHexes.end(), obstacleHex.toInt())
				== observedFixtureObstacle->affectedHexes.end())
			throw std::runtime_error("Spell-created obstacle observation lost VCMI runtime fields or mutated battle state");
		const auto obstacleSnapshot = resetProbe.snapshot();
		auto liveObstacle = std::find_if(obstacleBattle->obstacles.begin(), obstacleBattle->obstacles.end(),
			[&](const auto & obstacle) { return obstacle->uniqueID == fixtureObstacle.uniqueID; });
		auto * liveSpellObstacle = liveObstacle == obstacleBattle->obstacles.end()
			? nullptr : dynamic_cast<SpellCreatedObstacle *>(liveObstacle->get());
		if(!liveSpellObstacle || !liveSpellObstacle->removeOnTrigger || !liveSpellObstacle->revealed)
			throw std::runtime_error("Spell-created obstacle fixture did not retain its configured runtime flags");
		liveSpellObstacle->removeOnTrigger = false;
		if(resetProbe.stateHash() == obstacleHash)
			throw std::runtime_error("Battle state hash omitted the spell obstacle removeOnTrigger flag");
		liveSpellObstacle->removeOnTrigger = true;
		liveSpellObstacle->revealed = false;
		if(resetProbe.stateHash() == obstacleHash)
			throw std::runtime_error("Battle state hash omitted the spell obstacle revealed flag");
		resetProbe.restore(obstacleSnapshot);
		obstacleBattle = resetProbe.runtime().gameState().getBattle(resetProbe.runtime().battleID());
		liveSpellObstacle = dynamic_cast<SpellCreatedObstacle *>(obstacleBattle->obstacles.back().get());
		if(!liveSpellObstacle || !liveSpellObstacle->removeOnTrigger || !liveSpellObstacle->revealed
			|| resetProbe.stateHash() != obstacleHash)
			throw std::runtime_error("Battle snapshot did not restore spell obstacle remove/reveal runtime flags");
		auto obstacleClone = resetProbe.clone();
		auto * clonedBattle = obstacleClone->runtime().gameState().getBattle(obstacleClone->runtime().battleID());
		if(!clonedBattle)
			throw std::runtime_error("Cross-runtime obstacle snapshot clone lost its battle");
		auto clonedObstacle = std::find_if(clonedBattle->obstacles.begin(), clonedBattle->obstacles.end(),
			[&](const auto & obstacle) { return obstacle->uniqueID == fixtureObstacle.uniqueID; });
		if(clonedObstacle == clonedBattle->obstacles.end())
			throw std::runtime_error("Cross-runtime obstacle snapshot clone omitted the configured spell obstacle");
		auto * clonedSpellObstacle = dynamic_cast<SpellCreatedObstacle *>(clonedObstacle->get());
		if(!clonedSpellObstacle || !clonedSpellObstacle->removeOnTrigger || !clonedSpellObstacle->revealed
			|| obstacleClone->stateHash() != obstacleHash)
			throw std::runtime_error("Cross-runtime clone changed spell obstacle runtime flags or hash");
	}
	{
		BattleGymVectorEnvironment vectorEnvironment(runtimeFactory, {0x175, 0x175});
		const auto vectorInitialHash = vectorEnvironment.stateHash(0);
		if(vectorEnvironment.size() != 2 || vectorInitialHash != vectorEnvironment.stateHash(1))
			throw std::runtime_error("BattleGymVectorEnvironment did not create matching independent lanes");
		bool invalidBatchRejected = false;
		try
		{
			(void)vectorEnvironment.step({size_t{0}, std::numeric_limits<size_t>::max()});
		}
		catch(const std::out_of_range &)
		{
			invalidBatchRejected = true;
		}
		if(!invalidBatchRejected || vectorEnvironment.stateHash(0) != vectorInitialHash
			|| vectorEnvironment.stateHash(1) != vectorInitialHash)
			throw std::runtime_error("Invalid vector action index partially advanced a lane");
		const auto actions = vectorEnvironment.legalActions();
		std::vector<std::optional<BattleAction>> batchActions(2);
		for(size_t lane = 0; lane < batchActions.size(); ++lane)
		{
			const auto action = std::find_if(actions[lane].begin(), actions[lane].end(), [](const BattleAction & candidate)
			{
				return candidate.actionType == EActionType::DEFEND;
			});
			if(action == actions[lane].end())
				throw std::runtime_error("Vector lane did not expose the native DEFEND action");
			batchActions[lane] = *action;
		}
		const auto batchResult = vectorEnvironment.stepActions(batchActions);
		if(!batchResult.transitions[0].accepted || !batchResult.transitions[1].accepted
			|| vectorEnvironment.stateHash(0) != vectorEnvironment.stateHash(1))
			throw std::runtime_error("Batched native actions diverged across matching lanes");
		batchActions[1].reset();
		const auto nextActions = vectorEnvironment.legalActions();
		const auto nextDefend = std::find_if(nextActions[0].begin(), nextActions[0].end(), [](const BattleAction & candidate)
		{
			return candidate.actionType == EActionType::DEFEND;
		});
		if(nextDefend == nextActions[0].end())
			throw std::runtime_error("Advanced vector lane did not expose its next DEFEND action");
		batchActions[0] = *nextDefend;
		const auto partialResult = vectorEnvironment.stepActions(batchActions);
		if(!partialResult.transitions[0].accepted || partialResult.transitions[1].accepted
			|| vectorEnvironment.stateHash(0) == vectorEnvironment.stateHash(1))
			throw std::runtime_error("A paused vector lane changed while another lane advanced");
		if(!vectorEnvironment.undo(0) || vectorEnvironment.stateHash(0) != vectorEnvironment.stateHash(1)
			|| !vectorEnvironment.undo(0) || !vectorEnvironment.undo(1)
			|| vectorEnvironment.stateHash(0) != vectorEnvironment.stateHash(1))
			throw std::runtime_error("Vector lane undo did not restore independent parent states");
		const auto resetObservations = vectorEnvironment.reset({0x175, 0x175});
		if(resetObservations.size() != 2 || vectorEnvironment.stateHash(0) != vectorInitialHash
			|| vectorEnvironment.stateHash(1) != vectorInitialHash)
			throw std::runtime_error("Vector reset did not atomically restore reproducible seeded lanes");
		BattleGymScenarioConfig vectorCustomScenario = defaultScenario;
		vectorCustomScenario.attacker.army = {{72, 19}};
		vectorCustomScenario.defender.army = {{24, 7}};
		const auto configuredLanes = vectorEnvironment.reset({vectorCustomScenario, defaultScenario}, {0x175, 0x175});
		if(configuredLanes.size() != 2 || configuredLanes[0].units.size() != 2 || configuredLanes[1].units.size() != 14)
			throw std::runtime_error("Vector reset(configs, seeds) did not initialize distinct lane scenarios");
		const auto configuredLaneHashes = std::array<uint64_t, 2>{vectorEnvironment.stateHash(0), vectorEnvironment.stateHash(1)};
		(void)vectorEnvironment.reset({0x175, 0x175});
		if(vectorEnvironment.stateHash(0) != configuredLaneHashes[0] || vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Vector reset(seeds) did not preserve each lane's configured scenario");
		const auto parallelReset = vectorEnvironment.resetParallel({0x175, 0x175}, 2);
		if(parallelReset.size() != 2 || vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Parallel vector reset changed a lane's configured scenario or seed state");
		const std::array<uint64_t, 2> resetParentHashes = {
			vectorEnvironment.stateHash(0), vectorEnvironment.stateHash(1)};
		const std::array<uint64_t, 2> resetParentConfigs = {
			vectorEnvironment.environment(0).scenarioConfig().compatibilityFingerprint(),
			vectorEnvironment.environment(1).scenarioConfig().compatibilityFingerprint()};
		const std::array<uint64_t, 2> resetParentSeeds = {
			vectorEnvironment.environment(0).seed(), vectorEnvironment.environment(1).seed()};
		const auto resetParentActions = vectorEnvironment.legalActions();
		std::array<std::vector<std::byte>, 2> resetParentActionBytes = {
			serializeBattleActions(resetParentActions[0]), serializeBattleActions(resetParentActions[1])};
		auto invalidVectorConfigs = std::vector<BattleGymScenarioConfig>{
			vectorEnvironment.environment(0).scenarioConfig(), vectorEnvironment.environment(1).scenarioConfig()};
		invalidVectorConfigs[1].attacker.hero.mana = std::numeric_limits<int32_t>::max();
		auto assertVectorResetPreservedParents = [&](const char * resetKind)
		{
			const auto currentActions = vectorEnvironment.legalActions();
			for(size_t lane = 0; lane < 2; ++lane)
				if(vectorEnvironment.stateHash(lane) != resetParentHashes[lane]
					|| vectorEnvironment.environment(lane).scenarioConfig().compatibilityFingerprint() != resetParentConfigs[lane]
					|| vectorEnvironment.environment(lane).seed() != resetParentSeeds[lane]
					|| serializeBattleActions(currentActions[lane]) != resetParentActionBytes[lane])
					throw std::runtime_error(std::string("Failed ") + resetKind
						+ " vector reset changed a live lane's state, config, seed, or legal actions");
		};
		bool invalidVectorResetRejected = false;
		try
		{
			(void)vectorEnvironment.reset(invalidVectorConfigs, {0x185, 0x186});
		}
		catch(const std::invalid_argument &)
		{
			invalidVectorResetRejected = true;
		}
		if(!invalidVectorResetRejected)
			throw std::runtime_error("Vector reset accepted an invalid late-lane hero configuration");
		assertVectorResetPreservedParents("serial");
		bool invalidParallelResetRejected = false;
		try
		{
			(void)vectorEnvironment.resetParallel(invalidVectorConfigs, {0x187, 0x188}, 2);
		}
		catch(const std::invalid_argument &)
		{
			invalidParallelResetRejected = true;
		}
		if(!invalidParallelResetRejected)
			throw std::runtime_error("Parallel vector reset accepted an invalid late-lane hero configuration");
		assertVectorResetPreservedParents("parallel");
		std::cout << "vector_reset_failure_atomicity=serial_and_parallel_preserve_all_lanes\n";
		const auto parallelLegal = vectorEnvironment.legalActions();
		std::vector<std::optional<size_t>> parallelIndices(2);
		std::vector<std::optional<BattleAction>> parallelNativeActions(2);
		for(size_t lane = 0; lane < 2; ++lane)
		{
			const auto defend = std::find_if(parallelLegal[lane].begin(), parallelLegal[lane].end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == parallelLegal[lane].end())
				throw std::runtime_error("Parallel vector lane did not expose DEFEND");
			parallelIndices[lane] = static_cast<size_t>(std::distance(parallelLegal[lane].begin(), defend));
			parallelNativeActions[lane] = *defend;
		}
		const auto parallelIndexedResult = vectorEnvironment.stepParallel(parallelIndices, 2);
		if(!parallelIndexedResult.transitions[0].accepted || !parallelIndexedResult.transitions[1].accepted
			|| !vectorEnvironment.undo(0) || !vectorEnvironment.undo(1)
			|| vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Parallel indexed vector stepping did not reversibly preserve its distinct lanes");
		const auto parallelNativeResult = vectorEnvironment.stepActionsParallel(parallelNativeActions, 2);
		if(!parallelNativeResult.transitions[0].accepted || !parallelNativeResult.transitions[1].accepted
			|| !vectorEnvironment.undo(0) || !vectorEnvironment.undo(1)
			|| vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Parallel native-action vector stepping did not restore its lane states");
		auto invalidForwardIndices = parallelIndices;
		invalidForwardIndices[1] = std::numeric_limits<size_t>::max();
		bool invalidForwardBatchRejected = false;
		try
		{
			(void)vectorEnvironment.stepForwardParallel(invalidForwardIndices, 2);
		}
		catch(const std::out_of_range &)
		{
			invalidForwardBatchRejected = true;
		}
		if(!invalidForwardBatchRejected || vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Invalid forward vector index partially advanced a lane");
		const std::array<BattleSnapshot, 2> forwardParents = {
			vectorEnvironment.snapshot(0, true), vectorEnvironment.snapshot(1, true)};
		const auto trackedResult = vectorEnvironment.stepParallel(parallelIndices, 2);
		const std::array<uint64_t, 2> trackedHashes = {
			vectorEnvironment.stateHash(0), vectorEnvironment.stateHash(1)};
		if(!trackedResult.transitions[0].accepted || !trackedResult.transitions[1].accepted
			|| !vectorEnvironment.undo(0) || !vectorEnvironment.undo(1)
			|| vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Tracked vector parity branch did not restore both lane parents");
		const auto forwardResult = vectorEnvironment.stepForwardParallel(parallelIndices, 2);
		for(size_t lane = 0; lane < 2; ++lane)
			if(!forwardResult.transitions[lane].accepted
				|| forwardResult.transitions[lane].terminated != trackedResult.transitions[lane].terminated
				|| forwardResult.transitions[lane].reward != trackedResult.transitions[lane].reward
				|| vectorEnvironment.stateHash(lane) != trackedHashes[lane]
				|| vectorEnvironment.undo(lane))
				throw std::runtime_error("Forward vector transition diverged from tracked stepping or retained undo history");
		for(size_t lane = 0; lane < 2; ++lane)
		{
			vectorEnvironment.restore(lane, forwardParents[lane]);
			if(vectorEnvironment.stateHash(lane) != configuredLaneHashes[lane]
				|| serializeBattleActions(vectorEnvironment.environment(lane).legalActions())
					!= serializeBattleActions(parallelLegal[lane]))
				throw std::runtime_error("Caller snapshot failed to restore a forward vector lane");
		}
		const auto fullForwardResult = vectorEnvironment.stepForwardParallel(parallelIndices, 2);
		const std::array<uint64_t, 2> fullForwardHashes = {
			vectorEnvironment.stateHash(0), vectorEnvironment.stateHash(1)};
		for(size_t lane = 0; lane < 2; ++lane)
			vectorEnvironment.restore(lane, forwardParents[lane]);
		const auto transitionOnlyResult = vectorEnvironment.stepForwardTransitionsParallel(parallelIndices, 2);
		for(size_t lane = 0; lane < 2; ++lane)
		{
			const auto & full = fullForwardResult.transitions[lane];
			const auto & transitionOnly = transitionOnlyResult[lane];
			if(full.accepted != transitionOnly.accepted || full.terminated != transitionOnly.terminated
				|| full.truncated != transitionOnly.truncated || full.reward != transitionOnly.reward
				|| full.winner != transitionOnly.winner || full.resultType != transitionOnly.resultType
				|| full.casualties != transitionOnly.casualties || full.experience != transitionOnly.experience
				|| full.currentPlayer != transitionOnly.currentPlayer
				|| vectorEnvironment.stateHash(lane) != fullForwardHashes[lane])
				throw std::runtime_error("Transition-only vector stepping diverged from full forward results");
		}
		for(size_t lane = 0; lane < 2; ++lane)
			vectorEnvironment.restore(lane, forwardParents[lane]);
		auto pausedIndices = parallelIndices;
		pausedIndices[1] = std::nullopt;
		const auto pausedHash = vectorEnvironment.stateHash(1);
		const auto pausedResult = vectorEnvironment.stepForwardTransitionsParallel(pausedIndices, 2);
		if(!pausedResult[0].accepted || pausedResult[1].accepted
			|| vectorEnvironment.stateHash(1) != pausedHash)
			throw std::runtime_error("Transition-only vector stepping advanced a paused lane");
		for(size_t lane = 0; lane < 2; ++lane)
			vectorEnvironment.restore(lane, forwardParents[lane]);
		bool invalidTransitionBatchRejected = false;
		try
		{
			(void)vectorEnvironment.stepForwardTransitionsParallel(invalidForwardIndices, 2);
		}
		catch(const std::out_of_range &)
		{
			invalidTransitionBatchRejected = true;
		}
		if(!invalidTransitionBatchRejected || vectorEnvironment.stateHash(0) != configuredLaneHashes[0]
			|| vectorEnvironment.stateHash(1) != configuredLaneHashes[1])
			throw std::runtime_error("Invalid transition-only vector index partially advanced a lane");
		std::cout << "vector_transition_only_parity_pause_and_atomicity=verified\n";
	}
	int verifiedActionStates = 0;
	std::set<EActionType> ordinaryActionTypes;
	{
		BattleGymEnvironment coverageEnvironment(runtimeFactory, 0x175);
		for(int decision = 0; decision < 24; ++decision)
		{
			(void)verifyLegalActionsAtCurrentState(coverageEnvironment, ordinaryActionTypes);
			const auto actions = coverageEnvironment.legalActions();
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !coverageEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance the action-coverage fixture with native DEFEND");
			++verifiedActionStates;
		}
	}
	std::set<EActionType> specialActionTypes;
	std::map<EActionType, size_t> specialActionCounts;
	ActionTargetAuditCounts targetAuditTotals;
	ActionTargetAuditCounts randomGenieTargetAudit;
	std::set<uint64_t> targetAuditParentHashes;
	size_t targetAuditPasses = 0;
	std::set<EActionType> scenarioMatrixActionTypes;
	size_t scenarioMatrixStates = 0;
	size_t scenarioMatrixScenarios = 0;
	size_t scenarioMatrixTargetAuditStates = 0;
	size_t movementReachabilityParityStates = 0;
	std::vector<std::pair<int32_t, int32_t>> scenarioMatrixTerrainBattlefields;
	std::set<std::pair<int32_t, int32_t>> uniqueTerrainBattlefields;
	for(size_t terrainId = 0; terrainId < library.terrainTypeHandler->objects.size(); ++terrainId)
	{
		const auto & terrain = library.terrainTypeHandler->objects[terrainId];
		if(terrain && !terrain->battleFields.empty())
			for(const auto & battlefield : terrain->battleFields)
			{
				const auto combination = std::make_pair(static_cast<int32_t>(terrainId), battlefield.getNum());
				if(uniqueTerrainBattlefields.insert(combination).second)
					scenarioMatrixTerrainBattlefields.push_back(combination);
			}
	}
	if(scenarioMatrixTerrainBattlefields.empty())
		throw std::runtime_error("Pinned VCMI catalog has no terrain/battlefield combination for action coverage");
	const std::array<int32_t, GameConstants::ARMY_SIZE> matrixCreatures = {37, 72, 127, 147, 136, 24, 0};
	for(size_t battlefieldIndex = 0; battlefieldIndex < scenarioMatrixTerrainBattlefields.size(); ++battlefieldIndex)
		for(int32_t formation = 0; formation <= 1; ++formation)
		{
			const size_t scenarioIndex = battlefieldIndex * 2 + static_cast<size_t>(formation);
			BattleGymScenarioConfig matrixScenario = defaultScenario;
			matrixScenario.terrainId = scenarioMatrixTerrainBattlefields[battlefieldIndex].first;
			matrixScenario.battlefieldId = scenarioMatrixTerrainBattlefields[battlefieldIndex].second;
			matrixScenario.attacker.formation = formation;
			matrixScenario.defender.formation = 1 - formation;
			matrixScenario.attacker.army.clear();
			matrixScenario.defender.army.clear();
			for(size_t slot = 0; slot < GameConstants::ARMY_SIZE; ++slot)
			{
				matrixScenario.attacker.army.push_back({matrixCreatures[slot], static_cast<int32_t>(2 + slot % 4)});
				const size_t defenderCreature = (slot + 3) % matrixCreatures.size();
				matrixScenario.defender.army.push_back({matrixCreatures[defenderCreature], static_cast<int32_t>(1 + slot % 3)});
			}
			if(scenarioIndex % 2 == 0)
			{
				for(auto * hero : {&matrixScenario.attacker.hero, &matrixScenario.defender.hero})
				{
					hero->spellbook = true;
					hero->spells = {static_cast<int32_t>(SpellID::MAGIC_ARROW),
						static_cast<int32_t>(SpellID::SLOW), static_cast<int32_t>(SpellID::BLESS)};
					hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
					hero->fullMana = true;
				}
				matrixScenario.attacker.hero.clearStartingArtifacts = true;
				matrixScenario.attacker.hero.artifacts = {7}; // VCMI Centaur's Axe.
			}
			if(scenarioIndex % 3 == 0)
				matrixScenario.obstacleOverrides = std::vector<BattleGymObstacleOverride>{};

			BattleGymEnvironment matrixEnvironment(runtimeFactory, matrixScenario, 0x175 + scenarioIndex);
			++scenarioMatrixScenarios;
			for(int decision = 0; decision < 12; ++decision)
			{
				const auto actions = matrixEnvironment.legalActions();
				if(actions.empty())
					break;
				verifyBattleIsFinishedMatchesOfficialReference(matrixEnvironment, false);
				auto * matrixBattle = matrixEnvironment.runtime().gameState().getBattle(
					matrixEnvironment.runtime().battleID());
				if(matrixBattle && matrixBattle->battleGetTacticDist() <= 0)
				{
					const auto * activeUnit = matrixBattle->battleActiveUnit();
					if(activeUnit)
					{
						const auto nativeReachable = matrixBattle->battleGetAvailableHexes(activeUnit, false);
						const auto boundedReachable = matrixBattle->battleGetAvailableHexesForMovement(activeUnit);
						if(nativeReachable.size() != boundedReachable.size()
							|| !std::equal(nativeReachable.begin(), nativeReachable.end(), boundedReachable.begin()))
							throw std::runtime_error("Bounded movement reachability differs from the official VCMI result");
						++movementReachabilityParityStates;
					}
				}
				(void)verifyLegalActionsAtCurrentState(matrixEnvironment, scenarioMatrixActionTypes);
				++scenarioMatrixStates;
				++verifiedActionStates;
				const auto targetCounts = verifyActionTargetCompleteness(matrixEnvironment, true);
				targetAuditTotals.tried += targetCounts.tried;
				targetAuditTotals.accepted += targetCounts.accepted;
				targetAuditParentHashes.insert(matrixEnvironment.stateHash());
				++targetAuditPasses;
				++scenarioMatrixTargetAuditStates;
				const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(defend == actions.end())
					throw std::runtime_error("Scenario-matrix battle decision has no legal VCMI DEFEND action");
				const auto transition = matrixEnvironment.step(*defend);
				if(!transition.accepted)
					throw std::runtime_error("VCMI rejected DEFEND while advancing scenario-matrix action coverage");
				if(transition.terminated)
					break;
			}
		}
	{
		BattleGymScenarioConfig sandScenario = defaultScenario;
		sandScenario.terrainId = TerrainId(1).getNum(); // VCMI sand terrain.
		if(library.terrainTypeHandler->objects[sandScenario.terrainId]->battleFields.empty())
			throw std::runtime_error("Sand target-audit fixture has no official VCMI battlefield");
		sandScenario.battlefieldId = library.terrainTypeHandler->objects[sandScenario.terrainId]->battleFields.front().getNum();
		sandScenario.attacker.army = {{72, 19}, {0, 3}};
		sandScenario.defender.army = {{24, 7}, {37, 2}};
		sandScenario.attacker.hero.included = false;
		sandScenario.defender.hero.included = false;
		BattleGymEnvironment sandEnvironment(runtimeFactory, sandScenario, 0x175);
		const auto sandObservation = sandEnvironment.observation();
		if(sandObservation.terrain != sandScenario.terrainId
			|| sandObservation.heroIds[static_cast<size_t>(BattleSide::ATTACKER)] != -1
			|| sandObservation.heroIds[static_cast<size_t>(BattleSide::DEFENDER)] != -1)
			throw std::runtime_error("Sand/no-hero target-audit fixture did not retain its configured battle context");
		const auto counts = verifyActionTargetCompleteness(sandEnvironment, true);
		if(counts.accepted == 0)
			throw std::runtime_error("Sand/no-hero target-audit fixture did not produce a native-accepted target probe");
		targetAuditTotals.tried += counts.tried;
		targetAuditTotals.accepted += counts.accepted;
		targetAuditParentHashes.insert(sandEnvironment.stateHash());
		++targetAuditPasses;
	}
	{
		BattleGymScenarioConfig genieScenario = defaultScenario;
		genieScenario.attacker.army = {{0, 12}, {24, 9}, {24, 9}};
		genieScenario.defender.army = {{37, 12}, {72, 9}};
		genieScenario.attacker.hero.included = false;
		genieScenario.defender.hero.included = false;
		BattleGymEnvironment::RuntimeFactory genieRuntimeFactory = [&library](
			const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed,
				{.finishTacticsPhase = true, .addRandomGenieSpellcasterBonusForFixture = true});
		};
		BattleGymEnvironment genieEnvironment(genieRuntimeFactory, genieScenario, 0x175);
		bool genieBranchVerified = false;
		for(int decision = 0; decision < 32 && !genieBranchVerified; ++decision)
		{
			auto * genieBattle = genieEnvironment.runtime().gameState().getBattle(genieEnvironment.runtime().battleID());
			const auto * active = genieBattle ? genieBattle->battleActiveUnit() : nullptr;
			const auto * stack = active && genieBattle ? genieBattle->battleGetStackByID(active->unitId()) : nullptr;
			if(!stack)
				throw std::runtime_error("Random genie fixture lost its active VCMI stack");
			if(stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(0))
			{
				const auto actions = genieEnvironment.legalActions();
				std::vector<BattleAction> genieActions;
				std::set<int32_t> exposedTargetIDs;
				for(const auto & action : actions)
					if(action.actionType == EActionType::MONSTER_SPELL && action.spell == SpellID::NONE)
					{
						if(action.target.empty())
							throw std::runtime_error("RANDOM_SPELLCASTER exposed a targetless action");
						exposedTargetIDs.insert(action.target.front().unitValue);
						genieActions.push_back(action);
					}
				if(genieActions.size() < 2)
					throw std::runtime_error("RANDOM_SPELLCASTER did not expose both same-species friendly stacks independently");
				std::set<int32_t> expectedTargetIDs;
				const PlayerColor geniePlayer = genieBattle->sideToPlayer(BattleSide::ATTACKER);
				for(const auto & candidate : genieBattle->stacks)
					if(candidate->alive() && candidate.get() != stack && candidate->unitOwner() == geniePlayer)
						expectedTargetIDs.insert(static_cast<int32_t>(candidate->unitId()));
				if(exposedTargetIDs != expectedTargetIDs || expectedTargetIDs.size() != 2)
					throw std::runtime_error("RANDOM_SPELLCASTER did not expose exactly the two eligible friendly stack IDs");
				randomGenieTargetAudit = verifyActionTargetCompleteness(genieEnvironment, true);
				if(randomGenieTargetAudit.randomGenieProbes != genieActions.size()
					|| randomGenieTargetAudit.randomGenieAccepted != genieActions.size())
					throw std::runtime_error("RANDOM_SPELLCASTER native target oracle disagreed with the Gym candidate list");
				targetAuditTotals.tried += randomGenieTargetAudit.tried;
				targetAuditTotals.accepted += randomGenieTargetAudit.accepted;
				targetAuditParentHashes.insert(genieEnvironment.stateHash());
				++targetAuditPasses;

				const BattleSnapshot parent = genieEnvironment.snapshot();
				const uint64_t parentHash = genieEnvironment.stateHash();
				const auto parentActions = serializeBattleActions(genieEnvironment.legalActions());
				const BattleAction action = genieActions.front();
				if(!genieEnvironment.step(action).accepted)
					throw std::runtime_error("VCMI rejected a native-eligible random genie spell target");
				const uint64_t childHash = genieEnvironment.stateHash();
				genieEnvironment.restore(parent);
				if(genieEnvironment.stateHash() != parentHash
					|| serializeBattleActions(genieEnvironment.legalActions()) != parentActions
					|| !genieEnvironment.step(action).accepted || genieEnvironment.stateHash() != childHash
					|| !genieEnvironment.undo() || genieEnvironment.stateHash() != parentHash)
					throw std::runtime_error("Random genie spell snapshot/undo replay changed its VCMI result");
				genieBranchVerified = true;
				break;
			}
			const auto actions = genieEnvironment.legalActions();
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !genieEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance the random genie fixture to its native caster turn");
		}
		if(!genieBranchVerified)
			throw std::runtime_error("Random genie fixture did not schedule its configured VCMI caster");
	}
	{
		BattleGymScenarioConfig noHeroBase = defaultScenario;
		noHeroBase.attacker.army = {{72, 19, 4}};
		noHeroBase.defender.army = {{24, 7, 1}};
		noHeroBase.attacker.hero.included = false;
		noHeroBase.defender.hero.included = false;
		BattleGymEnvironment noHeroBaseEnvironment(runtimeFactory, noHeroBase, 0x175);
		BattleGymScenarioConfig hiddenArtifact = noHeroBase;
		hiddenArtifact.attacker.hero.artifacts = {7}; // VCMI Centaur's Axe must not equip when no hero fights.
		BattleGymEnvironment hiddenArtifactEnvironment(runtimeFactory, hiddenArtifact, 0x175);
		auto attackerCreature = [](const BattleGymObservation & observation) -> const BattleGymUnitObservation &
		{
			const auto found = std::find_if(observation.units.begin(), observation.units.end(), [](const auto & unit)
			{
				return unit.side == static_cast<int8_t>(BattleSide::ATTACKER) && unit.creatureId == 72;
			});
			if(found == observation.units.end())
				throw std::runtime_error("No-hero artifact fixture is missing its attacker creature");
			return *found;
		};
		const auto noHeroBaseObservation = noHeroBaseEnvironment.observation();
		const auto hiddenArtifactObservation = hiddenArtifactEnvironment.observation();
		if(hiddenArtifactObservation.heroIds[static_cast<size_t>(BattleSide::ATTACKER)] != -1
			|| attackerCreature(noHeroBaseObservation).attack != attackerCreature(hiddenArtifactObservation).attack)
			throw std::runtime_error("A non-fighting map hero's artifact changed its garrison army's combat attack");

		BattleGymScenarioConfig fightingHeroBase = noHeroBase;
		fightingHeroBase.attacker.hero.included = true;
		fightingHeroBase.attacker.hero.primarySkills = {0, 0, 0, 0};
		BattleGymEnvironment fightingHeroBaseEnvironment(runtimeFactory, fightingHeroBase, 0x175);
		BattleGymScenarioConfig fightingHeroArtifact = fightingHeroBase;
		fightingHeroArtifact.attacker.hero.artifactLoadout = {{7, ArtifactPosition::RIGHT_HAND, -1}};
		BattleGymEnvironment fightingHeroArtifactEnvironment(runtimeFactory, fightingHeroArtifact, 0x175);
		const int32_t baseAttack = attackerCreature(fightingHeroBaseEnvironment.observation()).attack;
		const int32_t artifactAttack = attackerCreature(fightingHeroArtifactEnvironment.observation()).attack;
		if(artifactAttack != baseAttack + 2)
			throw std::runtime_error("Centaur's Axe did not retain its native +2 attack effect when its hero fights");
		std::cout << "hero_exclusion=garrison_army_ignores_hidden_hero_artifacts fighting_hero_artifacts_remain_native\n";
	}
	{
		BattleGymScenarioConfig specialScenario = defaultScenario;
		const std::array<int32_t, GameConstants::ARMY_SIZE> specialCreatures = {37, 72, 127, 147, 136, 24, 0};
		for(int32_t slot = 0; slot < GameConstants::ARMY_SIZE; ++slot)
		{
			specialScenario.attacker.army[slot].creatureId = specialCreatures[slot];
			specialScenario.defender.army[slot].creatureId = specialCreatures[slot];
		}
		for(auto * hero : {&specialScenario.attacker.hero, &specialScenario.defender.hero})
		{
			hero->spellbook = true;
			hero->spells = {static_cast<int32_t>(SpellID::MAGIC_ARROW), static_cast<int32_t>(SpellID::ARMAGEDDON)};
			hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			hero->primarySkills[2] = 10;
			hero->primarySkills[3] = 100;
			hero->fullMana = true;
			hero->manuallyControlledCreatures = {static_cast<int32_t>(CreatureID::FIRST_AID_TENT)};
		}
		BattleGymEnvironment::RuntimeFactory specialRuntimeFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed,
				{.finishTacticsPhase = true, .addAdjacentSpellcasterBonusForFixture = true});
		};
		BattleGymEnvironment specialEnvironment(specialRuntimeFactory, specialScenario, 0x175);
		verifyHeroSpellObservationMatchesNativeCatalog(specialEnvironment);
		verifyHeroSpellBonusSources(specialEnvironment);
		constexpr int searchRollouts = 32;
		constexpr int searchMaxDepth = 16;
		const auto spellSearchMetrics = benchmarkSearchTraversal(specialEnvironment, searchRollouts,
			searchMaxDepth, 0xA176);
		printSearchTraversalMetrics("hero_spell_special_units", searchRollouts, searchMaxDepth, spellSearchMetrics);
		BattleGymScenarioConfig specialNoHeroSpellsScenario = specialScenario;
		for(auto * hero : {&specialNoHeroSpellsScenario.attacker.hero, &specialNoHeroSpellsScenario.defender.hero})
		{
			hero->spellbook = false;
			hero->spells.clear();
		}
		BattleGymEnvironment specialNoHeroSpellsEnvironment(specialRuntimeFactory, specialNoHeroSpellsScenario, 0x175);
		verifyHeroSpellObservationMatchesNativeCatalog(specialNoHeroSpellsEnvironment);
		const auto noHeroSpellSearchMetrics = benchmarkSearchTraversal(specialNoHeroSpellsEnvironment,
			searchRollouts, searchMaxDepth, 0xA176);
		printSearchTraversalMetrics("special_units_no_hero_spells", searchRollouts, searchMaxDepth, noHeroSpellSearchMetrics);
		for(const auto [spell, fixture] : {
			std::pair{SpellID::MAGIC_ARROW, "special_units_magic_arrow"},
			std::pair{SpellID::ARMAGEDDON, "special_units_armageddon"}})
		{
			BattleGymScenarioConfig oneHeroSpellScenario = specialScenario;
			for(auto * hero : {&oneHeroSpellScenario.attacker.hero, &oneHeroSpellScenario.defender.hero})
				hero->spells = {static_cast<int32_t>(spell)};
			BattleGymEnvironment oneHeroSpellEnvironment(specialRuntimeFactory, oneHeroSpellScenario, 0x175);
			verifyHeroSpellObservationMatchesNativeCatalog(oneHeroSpellEnvironment);
			const auto oneHeroSpellMetrics = benchmarkSearchTraversal(oneHeroSpellEnvironment,
				searchRollouts, searchMaxDepth, 0xA176);
			printSearchTraversalMetrics(fixture, searchRollouts, searchMaxDepth, oneHeroSpellMetrics);
		}
		bool appliedDamageAction = false;
		bool observedReturnAfterStrike = false;
		bool observedNoTargetHeroSpell = false;
		bool auditedMeleeTargets = false;
		for(int decision = 0; decision < 40; ++decision)
		{
			(void)verifyLegalActionsAtCurrentState(specialEnvironment, specialActionTypes,
				&observedReturnAfterStrike, &specialActionCounts);
			const auto actions = specialEnvironment.legalActions();
			if(!auditedMeleeTargets && std::any_of(actions.begin(), actions.end(), [](const BattleAction & action)
				{ return action.actionType == EActionType::WALK_AND_ATTACK; }))
			{
				const auto counts = verifyActionTargetCompleteness(specialEnvironment, true);
				targetAuditTotals.tried += counts.tried;
				targetAuditTotals.accepted += counts.accepted;
				targetAuditParentHashes.insert(specialEnvironment.stateHash());
				++targetAuditPasses;
				auditedMeleeTargets = true;
			}
			for(const auto & action : actions)
				if(action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::ARMAGEDDON
					&& action.target.size() == 1 && !action.target.front().hexValue.isValid())
					observedNoTargetHeroSpell = true;
			auto selected = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & action)
			{
				return !appliedDamageAction && action.actionType == EActionType::SHOOT;
			});
			const auto * specialBattle = specialEnvironment.runtime().gameState().getBattle(specialEnvironment.runtime().battleID());
			const auto * activeUnit = specialBattle ? specialBattle->battleActiveUnit() : nullptr;
			const auto * activeStack = activeUnit && specialBattle ? specialBattle->battleGetStackByID(activeUnit->unitId()) : nullptr;
			if(selected == actions.end() && activeStack && activeStack->creatureId() == CreatureID(72))
			{
				selected = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::WALK_AND_ATTACK && action.target.size() >= 3;
				});
				if(selected == actions.end())
				{
					selected = std::find_if(actions.begin(), actions.end(), [&](const BattleAction & lhs)
					{
						return lhs.actionType == EActionType::WALK && lhs.stackNumber == activeStack->unitId();
					});
					if(selected != actions.end())
					{
						auto distanceToEnemy = [&](const BattleAction & action)
						{
							const BattleHex destination = action.target.front().hexValue;
							uint8_t bestDistance = std::numeric_limits<uint8_t>::max();
							for(const auto & target : specialBattle->stacks)
								if(target->alive() && target->unitSide() != activeStack->unitSide())
									bestDistance = std::min(bestDistance, BattleHex::getDistance(destination, target->getPosition()));
							return bestDistance;
						};
						for(auto it = std::next(selected); it != actions.end(); ++it)
							if(it->actionType == EActionType::WALK && it->stackNumber == activeStack->unitId()
								&& distanceToEnemy(*it) < distanceToEnemy(*selected))
								selected = it;
					}
				}
			}
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(selected != actions.end())
			{
				if(!specialEnvironment.step(*selected).accepted)
					throw std::runtime_error("VCMI rejected a selected action in the special-army fixture");
				appliedDamageAction = appliedDamageAction || selected->actionType == EActionType::SHOOT;
			}
			else if(defend != actions.end())
			{
				if(!specialEnvironment.step(*defend).accepted)
					throw std::runtime_error("VCMI rejected DEFEND in the special-army fixture");
			}
			else
				throw std::runtime_error("Special-army fixture has no ordinary decision action");
		}
		if(!appliedDamageAction || !observedReturnAfterStrike || !observedNoTargetHeroSpell
			|| !specialActionTypes.contains(EActionType::STACK_HEAL)
			|| !specialActionTypes.contains(EActionType::MONSTER_SPELL)
			|| specialActionCounts[EActionType::WALK_AND_CAST] == 0
			|| !specialActionTypes.contains(EActionType::HERO_SPELL)
			|| !specialActionTypes.contains(EActionType::SHOOT))
		{
			std::cerr << "special-coverage applied-shoot=" << appliedDamageAction
				<< " return-strike=" << observedReturnAfterStrike << " no-target="
				<< observedNoTargetHeroSpell << " stack-heal="
				<< specialActionTypes.contains(EActionType::STACK_HEAL) << " hero-spell="
				<< specialActionTypes.contains(EActionType::HERO_SPELL) << " types=";
			for(const auto type : specialActionTypes)
				std::cerr << static_cast<int>(type) << ',';
			std::cerr << '\n';
			throw std::runtime_error("Special-army fixture did not expose ranged, spell, heal, and return-after-strike actions");
		}
		if(!auditedMeleeTargets)
			throw std::runtime_error("Special-army fixture did not reach a melee target-completeness audit state");

		size_t branchTargetAuditStates = 0;
		size_t branchTargetAuditProbes = 0;
		size_t branchTargetAuditAccepted = 0;
		size_t branchActionsAccepted = 0;
		std::set<EActionType> branchActionTypes;
		constexpr size_t branchRollouts = 4;
		constexpr size_t branchDepth = 12;
		for(size_t rollout = 0; rollout < branchRollouts; ++rollout)
		{
			BattleGymEnvironment branchEnvironment(specialRuntimeFactory, specialScenario, 0xB175 + rollout);
			uint64_t branchRng = 0xB1750000ull + rollout;
			for(size_t decision = 0; decision < branchDepth; ++decision)
			{
				const auto actions = branchEnvironment.legalActions();
				if(actions.empty())
					break;
				const auto targetCounts = verifyActionTargetCompleteness(branchEnvironment, true);
				targetAuditTotals.tried += targetCounts.tried;
				targetAuditTotals.accepted += targetCounts.accepted;
				targetAuditParentHashes.insert(branchEnvironment.stateHash());
				++targetAuditPasses;
				++branchTargetAuditStates;
				branchTargetAuditProbes += targetCounts.tried;
				branchTargetAuditAccepted += targetCounts.accepted;

				std::vector<const BattleAction *> branchChoices;
				branchChoices.reserve(actions.size());
				for(const auto & action : actions)
					if(action.actionType != EActionType::RETREAT && action.actionType != EActionType::SURRENDER)
						branchChoices.push_back(&action);
				if(branchChoices.empty())
					throw std::runtime_error("Random legal-action branch has no non-terminal policy action");
				branchRng ^= branchRng >> 12;
				branchRng ^= branchRng << 25;
				branchRng ^= branchRng >> 27;
				const size_t choice = (branchRng * 2685821657736338717ull) % branchChoices.size();
				const BattleAction & action = *branchChoices[choice];
				const auto transition = branchEnvironment.step(action);
				if(!transition.accepted)
					throw std::runtime_error("A sampled legal action was rejected during native branch exploration");
				++branchActionsAccepted;
				branchActionTypes.insert(action.actionType);
				if(transition.terminated)
					break;
			}
		}
		if(branchTargetAuditStates < branchRollouts * 4 || branchActionsAccepted < branchTargetAuditStates - branchRollouts
			|| branchActionTypes.size() < 3)
			throw std::runtime_error("Seeded legal-action branches did not explore enough distinct native decision states");
		std::cout << "random_branch_target_audit_rollouts=" << branchRollouts
			<< " states=" << branchTargetAuditStates << " probes=" << branchTargetAuditProbes
			<< " native_accepted=" << branchTargetAuditAccepted
			<< " branch_actions=" << branchActionsAccepted
			<< " action_types=" << branchActionTypes.size() << " result=identical\n";
	}
	bool longWeaponGeometryVerified = false;
	{
		BattleGymScenarioConfig longWeaponScenario = defaultScenario;
		longWeaponScenario.attacker.army = {{0, 20}};
		longWeaponScenario.defender.army = {{24, 20}};
		longWeaponScenario.attacker.hero.included = false;
		longWeaponScenario.defender.hero.included = false;
		longWeaponScenario.attacker.hero.tacticsSkill = 0;
		BattleGymEnvironment::RuntimeFactory longWeaponFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed,
				{.finishTacticsPhase = true, .addLongWeaponBonusForFixture = true});
		};
		BattleGymEnvironment longWeaponEnvironment(longWeaponFactory, longWeaponScenario, 0x175);
		const auto * initialBattle = longWeaponEnvironment.runtime().gameState().getBattle(longWeaponEnvironment.runtime().battleID());
		const auto longWeaponStack = std::find_if(initialBattle->stacks.begin(), initialBattle->stacks.end(), [](const auto & stack)
		{
			return stack->hasBonusOfType(BonusType::LONG_WEAPON);
		});
		if(longWeaponStack == initialBattle->stacks.end())
			throw std::runtime_error("The LONG_WEAPON fixture did not install its official bonus");
		const uint32_t longWeaponStackID = (*longWeaponStack)->unitId();
		int longWeaponTurns = 0;
		for(int decision = 0; decision < 80 && !longWeaponGeometryVerified; ++decision)
		{
			const auto * battle = longWeaponEnvironment.runtime().gameState().getBattle(longWeaponEnvironment.runtime().battleID());
			const auto * activeUnit = battle ? battle->battleActiveUnit() : nullptr;
			const auto * active = activeUnit && battle ? battle->battleGetStackByID(activeUnit->unitId()) : nullptr;
			if(!battle || !active)
				throw std::runtime_error("The LONG_WEAPON fixture lost its active stack");
			const auto actions = longWeaponEnvironment.legalActions();
			if(active->unitId() == longWeaponStackID)
			{
				++longWeaponTurns;
				for(const auto & action : actions)
				{
					if(action.actionType != EActionType::WALK_AND_ATTACK || action.target.size() < 2)
						continue;
					const auto * target = battle->battleGetStackByPos(action.target[1].hexValue, true);
					if(target && battle->isLongWeaponAttack(active, target)
						&& BattleHex::getDistance(action.target[0].hexValue, action.target[1].hexValue) > 1)
						longWeaponGeometryVerified = true;
				}
				if(longWeaponGeometryVerified)
				{
					const auto counts = verifyActionTargetCompleteness(longWeaponEnvironment, true);
					targetAuditTotals.tried += counts.tried;
					targetAuditTotals.accepted += counts.accepted;
					targetAuditParentHashes.insert(longWeaponEnvironment.stateHash());
					++targetAuditPasses;
					break;
				}
			}

			const BattleAction * selected = nullptr;
			uint8_t bestDistance = std::numeric_limits<uint8_t>::max();
			if(active->unitId() == longWeaponStackID)
			{
				std::vector<BattleHex> longAttackOrigins;
				for(const auto & target : battle->stacks)
					if(target->alive() && target->unitSide() != active->unitSide())
						for(const auto & targetHex : target->getHexes())
							for(int direction = 0; direction < 6; ++direction)
								try
								{
									const auto middle = targetHex.cloneInDirection(static_cast<BattleHex::EDir>(direction), false);
									if(battle->getAccessibility()[middle.toInt()] != EAccessibility::ACCESSIBLE)
										continue;
									longAttackOrigins.push_back(middle.cloneInDirection(static_cast<BattleHex::EDir>(direction), false));
								}
								catch(const std::out_of_range &)
								{
								}
				for(const auto & action : actions)
				{
					if(action.actionType != EActionType::WALK || action.stackNumber != longWeaponStackID
						|| action.target.empty())
						continue;
					uint8_t distance = std::numeric_limits<uint8_t>::max();
					for(const auto & origin : longAttackOrigins)
						distance = std::min(distance, BattleHex::getDistance(action.target.front().hexValue, origin));
					if(distance < bestDistance)
					{
						bestDistance = distance;
						selected = &action;
					}
				}
			}
			if(!selected)
			{
				const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(defend != actions.end())
					selected = &*defend;
			}
			if(!selected || !longWeaponEnvironment.step(*selected).accepted)
				throw std::runtime_error("VCMI rejected a policy action while staging LONG_WEAPON coverage");
		}
		if(!longWeaponGeometryVerified)
		{
			const auto * battle = longWeaponEnvironment.runtime().gameState().getBattle(longWeaponEnvironment.runtime().battleID());
			const auto * activeUnit = battle ? battle->battleActiveUnit() : nullptr;
			const auto * active = activeUnit && battle ? battle->battleGetStackByID(activeUnit->unitId()) : nullptr;
			const auto * longStack = battle ? battle->battleGetStackByID(longWeaponStackID) : nullptr;
			std::ostringstream details;
			details << "LONG_WEAPON fixture never exposed a long-range melee target; active-turns=" << longWeaponTurns
				<< " long-stack=" << (longStack ? longStack->getPosition().toInt() : -1)
				<< " active=" << (active ? active->unitId() : -1);
			if(longStack)
				details << " has-bonus=" << longStack->hasBonusOfType(BonusType::LONG_WEAPON);
			if(battle)
			{
				for(const auto & stack : battle->stacks)
					details << " stack=" << stack->unitId() << '@' << stack->getPosition().toInt() << ':' << stack->alive();
			}
			throw std::runtime_error(details.str());
		}
	}
	{
		BattleGymScenarioConfig twoStageScenario = defaultScenario;
		twoStageScenario.attacker.army = {{0, 1}, {1, 10}};
		twoStageScenario.defender.army = {{24, 10}};
		twoStageScenario.attacker.hero.spellbook = true;
		twoStageScenario.attacker.hero.spells = {
			static_cast<int32_t>(SpellID::TELEPORT), static_cast<int32_t>(SpellID::SACRIFICE)
		};
		twoStageScenario.attacker.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		twoStageScenario.attacker.hero.primarySkills[2] = 10;
		twoStageScenario.attacker.hero.primarySkills[3] = 100;
		twoStageScenario.attacker.hero.fullMana = true;
		twoStageScenario.defender.hero.spellbook = true;
		twoStageScenario.defender.hero.spells = {static_cast<int32_t>(SpellID::MAGIC_ARROW)};
		twoStageScenario.defender.hero.secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		twoStageScenario.defender.hero.primarySkills[2] = 100;
		twoStageScenario.defender.hero.primarySkills[3] = 100;
		twoStageScenario.defender.hero.fullMana = true;
		BattleGymEnvironment::RuntimeFactory twoStageRuntimeFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		BattleGymEnvironment twoStageEnvironment(twoStageRuntimeFactory, twoStageScenario, 0x175);
	for(int attempt = 0; attempt < 20; ++attempt)
	{
		const auto * battle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
		if(!battle || (battle->battleGetTacticDist() == 0 && battle->battleActiveUnit()
			&& battle->battleActiveUnit()->unitSide() == BattleSide::DEFENDER))
			break;
		const auto actions = twoStageEnvironment.legalActions();
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !twoStageEnvironment.step(*defend).accepted)
			throw std::runtime_error("Could not advance to the defender's two-stage spell setup turn");
	}
	auto * twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
	if(!twoStageBattle || !twoStageBattle->battleActiveUnit()
		|| twoStageBattle->battleActiveUnit()->unitSide() != BattleSide::DEFENDER)
		throw std::runtime_error("Two-stage fixture did not schedule the defender before the casualty spell");
	const auto casualty = std::find_if(twoStageBattle->stacks.begin(), twoStageBattle->stacks.end(), [&](const auto & stack)
	{
		return stack->unitSide() == BattleSide::ATTACKER && stack->unitSlot() == SlotID(0);
	});
	if(casualty == twoStageBattle->stacks.end())
		throw std::runtime_error("Two-stage fixture is missing the configured Sacrifice casualty stack");
	const auto * sacrificeCasualty = casualty->get();
	const auto defenderActions = twoStageEnvironment.legalActions();
	const auto killCasualty = std::find_if(defenderActions.begin(), defenderActions.end(), [&](const BattleAction & action)
	{
		if(action.actionType != EActionType::HERO_SPELL || action.spell != SpellID::MAGIC_ARROW || action.target.empty())
			return false;
		const auto * target = twoStageBattle->battleGetStackByPos(action.target.front().hexValue, true);
		return target && target->unitId() == sacrificeCasualty->unitId();
	});
	if(killCasualty == defenderActions.end() || !twoStageEnvironment.step(*killCasualty).accepted)
		throw std::runtime_error("Could not create the Sacrifice corpse with a native Magic Arrow action");
	if(sacrificeCasualty->alive())
		throw std::runtime_error("The casualty Magic Arrow did not kill its configured one-unit stack");
	verifyUnitObservationMatchesNative(twoStageEnvironment);
	for(int attempt = 0; attempt < 20; ++attempt)
	{
		twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
		if(!twoStageBattle || !twoStageBattle->battleActiveUnit()
			|| twoStageBattle->battleActiveUnit()->unitSide() == BattleSide::ATTACKER)
			break;
		const auto actions = twoStageEnvironment.legalActions();
		const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(defend == actions.end() || !twoStageEnvironment.step(*defend).accepted)
			throw std::runtime_error("Could not advance to the attacker Sacrifice decision");
	}
	twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
	if(!twoStageBattle || !twoStageBattle->battleActiveUnit()
		|| twoStageBattle->battleActiveUnit()->unitSide() != BattleSide::ATTACKER)
		throw std::runtime_error("Two-stage fixture did not reach an attacker decision after the casualty");
		std::set<EActionType> twoStageActionTypes;
		(void)verifyLegalActionsAtCurrentState(twoStageEnvironment, twoStageActionTypes);
		twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
		if(!twoStageBattle)
			throw std::runtime_error("Two-stage fixture lost its native battle after action/undo audit");
		bool teleport = false;
		bool sacrifice = false;
		for(const auto & action : twoStageEnvironment.legalActions())
		{
			if(action.actionType != EActionType::HERO_SPELL || action.target.size() != 2)
				continue;
			teleport |= action.spell == SpellID::TELEPORT;
			sacrifice |= action.spell == SpellID::SACRIFICE;
		}
		if(!teleport || !sacrifice)
			throw std::runtime_error("Two-stage teleport/sacrifice spell actions were not exposed");
		for(const SpellID spell : {SpellID::TELEPORT, SpellID::SACRIFICE})
		{
			const auto counts = verifyActionTargetCompleteness(twoStageEnvironment, false, spell);
			targetAuditTotals.tried += counts.tried;
			targetAuditTotals.accepted += counts.accepted;
			targetAuditParentHashes.insert(twoStageEnvironment.stateHash());
			++targetAuditPasses;
		}
		twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
		if(!twoStageBattle)
			throw std::runtime_error("Two-stage fixture lost its native battle after spell target audits");
		const auto sacrificeActions = twoStageEnvironment.legalActions();
		const auto sacrificeAction = std::find_if(sacrificeActions.begin(), sacrificeActions.end(),
			[](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::SACRIFICE
					&& action.target.size() == 2;
			});
		if(sacrificeAction == sacrificeActions.end())
			throw std::runtime_error("Two-stage fixture has no legal Sacrifice action for resurrection-state audit");
		const BattleAction resurrectionAction = *sacrificeAction;
		const auto * sacrificedUnit = twoStageBattle->battleGetStackByID(resurrectionAction.target[1].unitValue, true);
		if(!sacrificedUnit)
			throw std::runtime_error("Sacrifice action does not resolve its living victim stack");
		const uint32_t sacrificedUnitId = sacrificedUnit->unitId();
		const auto resurrectionParent = twoStageEnvironment.snapshot();
		const auto resurrectionParentHash = twoStageEnvironment.stateHash();
		if(!twoStageEnvironment.step(resurrectionAction).accepted)
			throw std::runtime_error("Native VCMI rejected the audited Sacrifice action");
		verifyUnitObservationMatchesNative(twoStageEnvironment);
		twoStageBattle = twoStageEnvironment.runtime().gameState().getBattle(twoStageEnvironment.runtime().battleID());
		const auto resurrectedObservation = twoStageEnvironment.observation();
		const auto resurrectedUnit = std::find_if(resurrectedObservation.units.begin(), resurrectedObservation.units.end(),
			[](const auto & unit) { return unit.side == static_cast<int8_t>(BattleSide::ATTACKER) && unit.slot == 0; });
		const auto removedVictim = std::find_if(resurrectedObservation.units.begin(), resurrectedObservation.units.end(),
			[sacrificedUnitId](const auto & unit) { return unit.id == sacrificedUnitId; });
		if(!twoStageBattle || resurrectedUnit == resurrectedObservation.units.end() || !resurrectedUnit->alive
			|| resurrectedUnit->count != resurrectedUnit->runtimeCounters[0] || resurrectedUnit->totalHealth == 0
			|| removedVictim == resurrectedObservation.units.end() || removedVictim->alive
			|| removedVictim->count != 0 || removedVictim->totalHealth != 0)
			throw std::runtime_error("Dynamic unit observation omitted VCMI's Sacrifice resurrection state");
		const auto resurrectionChildHash = twoStageEnvironment.stateHash();
		twoStageEnvironment.restore(resurrectionParent);
		if(twoStageEnvironment.stateHash() != resurrectionParentHash
			|| !twoStageEnvironment.step(resurrectionAction).accepted
			|| twoStageEnvironment.stateHash() != resurrectionChildHash)
			throw std::runtime_error("Sacrifice snapshot replay did not reproduce the resurrected child state");
		verifyUnitObservationMatchesNative(twoStageEnvironment);
	}
	size_t catalogHeroSpellCount = 0;
	size_t catalogHeroSpellsWithTargets = 0;
	size_t catalogHeroSpellActionCount = 0;
	double catalogLegalActionsUs = 0.0;
	{
		BattleGymScenarioConfig allSpellsScenario = defaultScenario;
		allSpellsScenario.attacker.hero.spellbook = true;
		allSpellsScenario.attacker.hero.secondarySkills = {
			{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		allSpellsScenario.attacker.hero.primarySkills[2] = 100;
		allSpellsScenario.attacker.hero.primarySkills[3] = 100;
		allSpellsScenario.attacker.hero.fullMana = true;
		for(const auto & spell : library.spellh->objects)
			if(spell && spell->isCombat() && !spell->isSpecial() && !spell->isCreatureAbility())
				allSpellsScenario.attacker.hero.spells.push_back(spell->id.getNum());
		BattleGymEnvironment allSpellsEnvironment(runtimeFactory, allSpellsScenario, 0xA175);
		verifyHeroSpellObservationMatchesNativeCatalog(allSpellsEnvironment);
		const auto allSpellsObservation = allSpellsEnvironment.observation();
		catalogHeroSpellCount = allSpellsObservation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].size();
		const auto parentHash = allSpellsEnvironment.stateHash();
		const auto catalogLegalActionsStart = std::chrono::steady_clock::now();
		const auto actions = allSpellsEnvironment.legalActions();
		catalogLegalActionsUs = std::chrono::duration<double, std::micro>(
			std::chrono::steady_clock::now() - catalogLegalActionsStart).count();
		std::set<SpellID> exposedHeroSpells;
		for(const auto & action : actions)
			if(action.actionType == EActionType::HERO_SPELL)
			{
				if(!allSpellsObservation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].empty()
					&& std::find(allSpellsObservation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].begin(),
						allSpellsObservation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].end(),
						action.spell.getNum())
						== allSpellsObservation.heroSpells[static_cast<size_t>(BattleSide::ATTACKER)].end())
					throw std::runtime_error("Hero spell candidate is absent from VCMI's native spell catalog observation");
				exposedHeroSpells.insert(action.spell);
				++catalogHeroSpellActionCount;
			}
		catalogHeroSpellsWithTargets = exposedHeroSpells.size();
		if(catalogHeroSpellCount == 0 || catalogHeroSpellActionCount == 0)
			throw std::runtime_error("All-spell catalog fixture exposed no VCMI hero spell candidates");
		const auto completeCatalogCounts = verifyActionTargetCompleteness(allSpellsEnvironment, false);
		targetAuditTotals.tried += completeCatalogCounts.tried;
		targetAuditTotals.accepted += completeCatalogCounts.accepted;
		targetAuditParentHashes.insert(allSpellsEnvironment.stateHash());
		++targetAuditPasses;
		for(const SpellID spell : {SpellID::CLONE, SpellID::HYPNOTIZE})
		{
			const auto counts = verifyActionTargetCompleteness(allSpellsEnvironment, false, spell);
			targetAuditTotals.tried += counts.tried;
			targetAuditTotals.accepted += counts.accepted;
			targetAuditParentHashes.insert(allSpellsEnvironment.stateHash());
			++targetAuditPasses;
		}
		const auto spellEffectParent = allSpellsEnvironment.snapshot();
		const auto spellEffectParentHash = allSpellsEnvironment.stateHash();
		for(const auto [spell, fixture] : {
			std::pair{SpellID::SLOW, "slow"},
			std::pair{SpellID::BLIND, "blind"},
			std::pair{SpellID::DISRUPTING_RAY, "disrupting_ray"},
			std::pair{SpellID::FORGETFULNESS, "forgetfulness"}})
		{
			const auto counts = verifyActionTargetCompleteness(allSpellsEnvironment, false, spell);
			if(counts.accepted == 0)
				throw std::runtime_error(std::string("The ") + fixture + " fixture exposed no target accepted by native VCMI");
			targetAuditTotals.tried += counts.tried;
			targetAuditTotals.accepted += counts.accepted;
			targetAuditParentHashes.insert(allSpellsEnvironment.stateHash());
			++targetAuditPasses;

			const auto effectActions = allSpellsEnvironment.legalActions();
			const auto effectAction = std::find_if(effectActions.begin(), effectActions.end(), [spell](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL && action.spell == spell;
			});
			if(effectAction == effectActions.end())
				throw std::runtime_error(std::string("The ") + fixture + " fixture lost its native-accepted hero spell action");
			const BattleAction action = *effectAction;
			if(!allSpellsEnvironment.step(action).accepted)
				throw std::runtime_error(std::string("VCMI rejected the audited ") + fixture + " spell action");
			verifyUnitObservationMatchesNative(allSpellsEnvironment);
			const auto effectObservation = allSpellsEnvironment.observation();
			const bool observedEffect = std::any_of(effectObservation.units.begin(), effectObservation.units.end(), [spell](const auto & unit)
			{
				return std::find(unit.activeSpells.begin(), unit.activeSpells.end(), static_cast<int32_t>(spell))
					!= unit.activeSpells.end();
			});
			if(!observedEffect)
				throw std::runtime_error(std::string("Unit observation omitted VCMI's ") + fixture + " spell effect");
			const auto childHash = allSpellsEnvironment.stateHash();
			allSpellsEnvironment.restore(spellEffectParent);
			if(allSpellsEnvironment.stateHash() != spellEffectParentHash
				|| !allSpellsEnvironment.step(action).accepted
				|| allSpellsEnvironment.stateHash() != childHash)
				throw std::runtime_error(std::string("Snapshot replay changed VCMI's ") + fixture + " spell effect branch");
			verifyUnitObservationMatchesNative(allSpellsEnvironment);
			allSpellsEnvironment.restore(spellEffectParent);
		}
		std::set<EActionType> allSpellActionTypes;
		(void)verifyLegalActionsAtCurrentState(allSpellsEnvironment, allSpellActionTypes);
		if(!allSpellActionTypes.contains(EActionType::HERO_SPELL)
			|| allSpellsEnvironment.stateHash() != parentHash)
			throw std::runtime_error("All-spell action/undo audit failed to restore its parent");

		auto * castingBattle = allSpellsEnvironment.runtime().gameState().getBattle(
			allSpellsEnvironment.runtime().battleID());
		const auto * casterHero = castingBattle
			? castingBattle->battleGetFightingHero(BattleSide::ATTACKER) : nullptr;
		if(!castingBattle || !casterHero
			|| castingBattle->battleCanCastSpell(casterHero, spells::Mode::HERO) != ESpellCastProblem::OK)
			throw std::runtime_error("All-spell fixture is not ready for the native hero spell turn-limit audit");
		const auto castActions = allSpellsEnvironment.legalActions();
		const auto haste = std::find_if(castActions.begin(), castActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::HASTE;
		});
		const auto magicArrow = std::find_if(castActions.begin(), castActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::MAGIC_ARROW;
		});
		if(haste == castActions.end())
			throw std::runtime_error("All-spell fixture has no legal Haste action for dynamic spell-effect observation audit");
		if(magicArrow == castActions.end())
			throw std::runtime_error("All-spell fixture has no legal Magic Arrow action for the spell turn-limit audit");
		const BattleAction hasteAction = *haste;
		const BattleAction magicArrowAction = *magicArrow;
		const auto preHasteSnapshot = allSpellsEnvironment.snapshot();
		const auto preHasteHash = allSpellsEnvironment.stateHash();
		if(!allSpellsEnvironment.step(hasteAction).accepted)
			throw std::runtime_error("Native VCMI rejected the audited Haste action");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		const auto hasteObservation = allSpellsEnvironment.observation();
		if(std::none_of(hasteObservation.units.begin(), hasteObservation.units.end(), [](const auto & unit)
			{ return std::find(unit.activeSpells.begin(), unit.activeSpells.end(), static_cast<int32_t>(SpellID::HASTE))
				!= unit.activeSpells.end(); }))
			throw std::runtime_error("Dynamic unit observation did not report VCMI's active Haste spell");
		allSpellsEnvironment.restore(preHasteSnapshot);
		if(allSpellsEnvironment.stateHash() != preHasteHash)
			throw std::runtime_error("Restoring the Haste probe snapshot did not recover its parent state");
		const auto preCastSnapshot = allSpellsEnvironment.snapshot();
		const auto preCastHash = allSpellsEnvironment.stateHash();
		const auto castResult = allSpellsEnvironment.step(magicArrowAction);
		if(!castResult.accepted)
			throw std::runtime_error("Native VCMI rejected the audited Magic Arrow action");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		const auto afterCastHash = allSpellsEnvironment.stateHash();
		castingBattle = allSpellsEnvironment.runtime().gameState().getBattle(
			allSpellsEnvironment.runtime().battleID());
		const auto afterCastObservation = allSpellsEnvironment.observation();
		const auto attackerIndex = static_cast<size_t>(BattleSide::ATTACKER);
		if(!castingBattle || castingBattle->battleCastSpells(BattleSide::ATTACKER) != 1
			|| afterCastObservation.sideState[attackerIndex][0] != 1
			|| castingBattle->battleCanCastSpell(casterHero, spells::Mode::HERO)
				!= ESpellCastProblem::CASTS_PER_TURN_LIMIT)
			throw std::runtime_error("Hero spell cast count or native per-turn limit did not update after casting");
		for(const auto & action : allSpellsEnvironment.legalActions())
			if(action.actionType == EActionType::HERO_SPELL)
				throw std::runtime_error("Gym exposed a hero spell after VCMI's per-turn cast limit was reached");
		allSpellsEnvironment.restore(preCastSnapshot);
		if(allSpellsEnvironment.stateHash() != preCastHash)
			throw std::runtime_error("Restoring the pre-cast snapshot did not recover the parent battle state");
		const auto replayResult = allSpellsEnvironment.step(magicArrowAction);
		if(!replayResult.accepted || allSpellsEnvironment.stateHash() != afterCastHash)
			throw std::runtime_error("Magic Arrow snapshot replay did not reproduce the native child state");
		const int32_t castRound = allSpellsEnvironment.observation().round;
		int defendTransitions = 0;
		while(allSpellsEnvironment.observation().round == castRound && defendTransitions < 128)
		{
			const auto roundActions = allSpellsEnvironment.legalActions();
			const auto defend = std::find_if(roundActions.begin(), roundActions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == roundActions.end() || !allSpellsEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance VCMI battle turns to verify the hero spell round reset");
			++defendTransitions;
		}
		castingBattle = allSpellsEnvironment.runtime().gameState().getBattle(
			allSpellsEnvironment.runtime().battleID());
		const auto nextRoundObservation = allSpellsEnvironment.observation();
		if(!castingBattle || nextRoundObservation.round <= castRound || defendTransitions >= 128
			|| castingBattle->battleCastSpells(BattleSide::ATTACKER) != 0
			|| nextRoundObservation.sideState[attackerIndex][0] != 0
			|| castingBattle->battleCanCastSpell(casterHero, spells::Mode::HERO) != ESpellCastProblem::OK)
			throw std::runtime_error("VCMI's next-round transition did not reset the hero spell cast counter");
		bool attackerSpellActionReturned = false;
		for(int transition = 0; transition < 128 && !attackerSpellActionReturned; ++transition)
		{
			const auto roundActions = allSpellsEnvironment.legalActions();
			attackerSpellActionReturned = std::any_of(roundActions.begin(), roundActions.end(),
				[](const BattleAction & action)
				{
					return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::MAGIC_ARROW;
				});
			if(attackerSpellActionReturned)
				break;
			const auto defend = std::find_if(roundActions.begin(), roundActions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == roundActions.end() || !allSpellsEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance to the attacker's new-round spell decision");
		}
		if(!attackerSpellActionReturned)
			throw std::runtime_error("Gym did not expose Magic Arrow on the attacker's next-round turn");

		const auto summonParentSnapshot = allSpellsEnvironment.snapshot();
		const auto summonParentHash = allSpellsEnvironment.stateHash();
		const auto summonActions = allSpellsEnvironment.legalActions();
		const auto clone = std::find_if(summonActions.begin(), summonActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::CLONE;
		});
		const auto hypnotize = std::find_if(summonActions.begin(), summonActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::HYPNOTIZE;
		});
		const auto summon = std::find_if(summonActions.begin(), summonActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::SUMMON_FIRE_ELEMENTAL;
		});
		if(clone == summonActions.end() || hypnotize == summonActions.end())
			throw std::runtime_error("All-spell fixture has no legal Clone or Hypnotize action for dynamic ownership audit");
		if(summon == summonActions.end())
			throw std::runtime_error("All-spell fixture has no legal summon action for dynamic stack observation audit");
		const BattleAction cloneAction = *clone;
		const BattleAction hypnotizeAction = *hypnotize;
		const BattleAction summonAction = *summon;
		if(!allSpellsEnvironment.step(cloneAction).accepted)
			throw std::runtime_error("Native VCMI rejected the audited Clone action");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		const auto cloneObservation = allSpellsEnvironment.observation();
		const bool observedCloneLink = std::any_of(cloneObservation.units.begin(), cloneObservation.units.end(),
			[&](const auto & original)
			{
				return original.cloneId >= 0 && original.runtimeFlags[8]
					&& std::any_of(cloneObservation.units.begin(), cloneObservation.units.end(), [&](const auto & cloneUnit)
						{ return cloneUnit.id == static_cast<uint32_t>(original.cloneId) && cloneUnit.cloned; });
			});
		if(!observedCloneLink)
			throw std::runtime_error("Dynamic unit observation omitted VCMI's original/clone stack link");
		const auto cloneChildHash = allSpellsEnvironment.stateHash();
		allSpellsEnvironment.restore(summonParentSnapshot);
		if(!allSpellsEnvironment.step(cloneAction).accepted || allSpellsEnvironment.stateHash() != cloneChildHash)
			throw std::runtime_error("Clone snapshot replay did not reproduce the cloned child state");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		{
			auto cloneOnlyTerminal = allSpellsEnvironment.clone();
			auto * terminalBattle = cloneOnlyTerminal->runtime().gameState().getBattle(
				cloneOnlyTerminal->runtime().battleID());
			if(!terminalBattle)
				throw std::runtime_error("Clone-only terminal audit has no native battle");
			bool hasLivingClone = false;
			for(auto & stack : terminalBattle->stacks)
			{
				const bool keepAlive = stack->alive() && stack->isClone();
				hasLivingClone = hasLivingClone || keepAlive;
				if(!keepAlive)
					stack->health.setForSnapshot(0, 0, 0);
			}
			if(!hasLivingClone)
				throw std::runtime_error("Clone-only terminal audit did not retain a living clone");
			verifyBattleIsFinishedMatchesOfficialReference(*cloneOnlyTerminal, false);
			if(terminalBattle->battleIsFinished() != BattleSide::NONE)
				throw std::runtime_error("Official VCMI terminal logic did not classify a clone-only army as a draw");
		}
		allSpellsEnvironment.restore(summonParentSnapshot);
		if(!allSpellsEnvironment.step(hypnotizeAction).accepted)
			throw std::runtime_error("Native VCMI rejected the audited Hypnotize action");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		const auto hypnotizeObservation = allSpellsEnvironment.observation();
		const auto * hypnosisBattle = allSpellsEnvironment.runtime().gameState().getBattle(
			allSpellsEnvironment.runtime().battleID());
		const int32_t attackerController = hypnosisBattle
			? hypnosisBattle->sideToPlayer(BattleSide::ATTACKER).getNum() : -1;
		if(std::none_of(hypnotizeObservation.units.begin(), hypnotizeObservation.units.end(),
			[attackerController](const auto & unit)
			{
				return unit.side == static_cast<int8_t>(BattleSide::DEFENDER)
					&& unit.owner != attackerController && unit.controller == attackerController;
			}))
			throw std::runtime_error("Dynamic unit observation omitted VCMI's Hypnotize control change");
		const auto hypnotizeChildHash = allSpellsEnvironment.stateHash();
		allSpellsEnvironment.restore(summonParentSnapshot);
		if(!allSpellsEnvironment.step(hypnotizeAction).accepted
			|| allSpellsEnvironment.stateHash() != hypnotizeChildHash)
			throw std::runtime_error("Hypnotize snapshot replay did not reproduce the control-change child state");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		allSpellsEnvironment.restore(summonParentSnapshot);
		const auto unitsBeforeSummon = allSpellsEnvironment.observation().units.size();
		if(!allSpellsEnvironment.step(summonAction).accepted)
			throw std::runtime_error("Native VCMI rejected the audited summon action");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		const auto summonObservation = allSpellsEnvironment.observation();
		const bool observedSummonedStack = summonObservation.units.size() > unitsBeforeSummon
			&& std::any_of(summonObservation.units.begin(), summonObservation.units.end(), [](const auto & unit)
				{ return unit.runtimeFlags[7]; });
		if(!observedSummonedStack)
			throw std::runtime_error("Dynamic unit observation omitted the VCMI-summoned stack");
		const auto summonChildHash = allSpellsEnvironment.stateHash();
		allSpellsEnvironment.restore(summonParentSnapshot);
		if(allSpellsEnvironment.stateHash() != summonParentHash
			|| !allSpellsEnvironment.step(summonAction).accepted
			|| allSpellsEnvironment.stateHash() != summonChildHash)
			throw std::runtime_error("Summon snapshot replay did not reproduce the child battle state");
		verifyUnitObservationMatchesNative(allSpellsEnvironment);
		{
			auto summonOnlyTerminal = allSpellsEnvironment.clone();
			auto * terminalBattle = summonOnlyTerminal->runtime().gameState().getBattle(
				summonOnlyTerminal->runtime().battleID());
			if(!terminalBattle)
				throw std::runtime_error("Summon-only terminal audit has no native battle");
			bool hasLivingSummoned = false;
			for(auto & stack : terminalBattle->stacks)
			{
				const bool keepAlive = stack->alive() && stack->acquireState()->summoned;
				hasLivingSummoned = hasLivingSummoned || keepAlive;
				if(!keepAlive)
					stack->health.setForSnapshot(0, 0, 0);
			}
			if(!hasLivingSummoned)
				throw std::runtime_error("Summon-only terminal audit did not retain a living summoned stack");
			verifyBattleIsFinishedMatchesOfficialReference(*summonOnlyTerminal, false);
			if(terminalBattle->battleIsFinished() != BattleSide::NONE)
				throw std::runtime_error("Official VCMI terminal logic did not classify a summon-only army as a draw");
		}
	}
	bool timedSpellExpirationVerified = false;
	bool compactSpellExpiryStateVerified = false;
	bool dispelReplayVerified = false;
	bool hasteCounterReplayVerified = false;
	bool refreshVerified = false;
	bool reverseHasteCounterVerified = false;
	bool fortuneMisfortuneCounterVerified = false;
	bool blessingCounterPairsVerified = false;
	bool berserkHypnotizeCounterVerified = false;
	{
		BattleGymScenarioConfig durationScenario = defaultScenario;
		durationScenario.attacker.army = {{0, 20}};
		durationScenario.defender.army = {{24, 20}};
		for(auto * hero : {&durationScenario.attacker.hero, &durationScenario.defender.hero})
		{
			hero->spellbook = true;
			hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			hero->primarySkills[2] = 2; // VCMI PrimarySkill::SPELL_POWER determines timed spell duration.
			hero->primarySkills[3] = 10; // VCMI PrimarySkill::KNOWLEDGE supplies enough mana.
			hero->fullMana = true;
		}
		durationScenario.attacker.hero.spells = {
			static_cast<int32_t>(SpellID::SLOW), static_cast<int32_t>(SpellID::FORTUNE),
			static_cast<int32_t>(SpellID::BLESS), static_cast<int32_t>(SpellID::BLOODLUST),
			static_cast<int32_t>(SpellID::MIRTH)};
		durationScenario.defender.hero.spells = {
			static_cast<int32_t>(SpellID::DISPEL), static_cast<int32_t>(SpellID::HASTE),
			static_cast<int32_t>(SpellID::MISFORTUNE), static_cast<int32_t>(SpellID::CURSE),
			static_cast<int32_t>(SpellID::WEAKNESS), static_cast<int32_t>(SpellID::SORROW)};
		BattleGymEnvironment durationEnvironment(runtimeFactory, durationScenario, 0xD175);
		std::optional<BattleAction> slowAction;
		for(int decision = 0; decision < 64 && !slowAction; ++decision)
		{
			const auto actions = durationEnvironment.legalActions();
			const auto slow = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::SLOW;
			});
			if(slow != actions.end())
			{
				slowAction = *slow;
				break;
			}
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not stage the VCMI timed-spell lifecycle fixture");
		}
		if(!slowAction || slowAction->target.empty() || !slowAction->target.front().hexValue.isValid())
			throw std::runtime_error("The timed-spell fixture did not expose a targetable VCMI Slow action");
		auto * durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
		const auto * slowedStack = durationBattle
			? durationBattle->battleGetStackByPos(slowAction->target.front().hexValue, true) : nullptr;
		if(!slowedStack)
			throw std::runtime_error("VCMI Slow action did not resolve to a native target stack");
		const uint32_t slowedStackID = slowedStack->unitId();
		const auto preSlowSnapshot = durationEnvironment.snapshot();
		const auto preSlowHash = durationEnvironment.stateHash();
		const int32_t slowCastRound = durationEnvironment.observation(false, false, true).round;
		if(!durationEnvironment.step(*slowAction).accepted)
			throw std::runtime_error("VCMI rejected the timed-spell fixture's Slow action");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto effectTurnsRemaining = [slowedStackID](const BattleGymObservation & observation, SpellID spell)
			-> std::optional<int32_t>
		{
			const auto unit = std::find_if(observation.units.begin(), observation.units.end(), [slowedStackID](const auto & value)
			{
				return value.id == slowedStackID;
			});
			if(unit == observation.units.end())
				return std::nullopt;
			const auto effect = std::find_if(unit->activeSpellEffectStats.begin(), unit->activeSpellEffectStats.end(), [spell](const auto & value)
			{
				return value[0] == static_cast<int32_t>(spell);
			});
			return effect == unit->activeSpellEffectStats.end()
				? std::nullopt : std::optional<int32_t>((*effect)[6]);
		};
		const auto initialEffectTurns = effectTurnsRemaining(durationEnvironment.observation(), SpellID::SLOW);
		if(!initialEffectTurns || *initialEffectTurns != 2)
			throw std::runtime_error("Compact Gym observation did not expose VCMI Slow's native two-round duration");
		const auto slowChildSnapshot = durationEnvironment.snapshot();
		const auto slowChildHash = durationEnvironment.stateHash();
		const auto twoTurnObservation = durationEnvironment.observation();
		const auto twoTurnActions = serializeBattleActions(durationEnvironment.legalActions());
		auto * mutableSlowedStack = const_cast<CStack *>(slowedStack);
		const auto spellEffectBonuses = mutableSlowedStack->getBonuses(
			Selector::sourceType()(BonusSource::SPELL_EFFECT), "gym_markov_active_spell_duration");
		const auto slowBonus = std::find_if(spellEffectBonuses->begin(), spellEffectBonuses->end(), [](const auto & bonus)
		{
			return bonus->sid.template as<SpellID>() == SpellID::SLOW;
		});
		if(slowBonus == spellEffectBonuses->end())
			throw std::runtime_error("Native Slow bonus was not available for the observation duration collision audit");

		// Use a normal 14-stack scenario for the performance measurement. The
		// spell is cast by VCMI, then a clone loses only the target's Slow bonus.
		BattleGymScenarioConfig observationBenchmarkScenario = defaultScenario;
		observationBenchmarkScenario.attacker.hero.spellbook = true;
		observationBenchmarkScenario.attacker.hero.secondarySkills = {
			{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
		observationBenchmarkScenario.attacker.hero.primarySkills[2] = 2;
		observationBenchmarkScenario.attacker.hero.primarySkills[3] = 10;
		observationBenchmarkScenario.attacker.hero.fullMana = true;
		observationBenchmarkScenario.attacker.hero.spells = {static_cast<int32_t>(SpellID::SLOW)};
		BattleGymEnvironment observationBenchmarkEnvironment(runtimeFactory, observationBenchmarkScenario, 0x51A0175);
		std::optional<BattleAction> observationBenchmarkSlowAction;
		for(int decision = 0; decision < 128 && !observationBenchmarkSlowAction; ++decision)
		{
			const auto actions = observationBenchmarkEnvironment.legalActions();
			const auto slow = std::find_if(actions.begin(), actions.end(), [](const auto & action)
			{
				return action.actionType == EActionType::HERO_SPELL && action.spell == SpellID::SLOW;
			});
			if(slow != actions.end())
			{
				observationBenchmarkSlowAction = *slow;
				break;
			}
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const auto & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !observationBenchmarkEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not stage the 14-stack active-spell observation benchmark");
		}
		if(!observationBenchmarkSlowAction || observationBenchmarkSlowAction->target.empty())
			throw std::runtime_error("The 14-stack observation benchmark did not expose a native Slow action");
		if(!observationBenchmarkEnvironment.step(*observationBenchmarkSlowAction).accepted)
			throw std::runtime_error("VCMI rejected Slow in the 14-stack observation benchmark");
		verifyUnitObservationMatchesNative(observationBenchmarkEnvironment);
		auto * benchmarkBattle = observationBenchmarkEnvironment.runtime().gameState().getBattle(
			observationBenchmarkEnvironment.runtime().battleID());
		const auto * benchmarkSlowedStack = benchmarkBattle
			? benchmarkBattle->battleGetStackByPos(observationBenchmarkSlowAction->target.front().hexValue, true) : nullptr;
		if(!benchmarkSlowedStack)
			throw std::runtime_error("The 14-stack native Slow action lost its target");
		const uint32_t benchmarkSlowedStackID = benchmarkSlowedStack->unitId();
		auto noSlowObservationEnvironment = observationBenchmarkEnvironment.clone();
		auto * noSlowBattle = noSlowObservationEnvironment->runtime().gameState().getBattle(
			noSlowObservationEnvironment->runtime().battleID());
		auto * noSlowStack = noSlowBattle
			? const_cast<CStack *>(noSlowBattle->getStack(benchmarkSlowedStackID)) : nullptr;
		if(!noSlowStack)
			throw std::runtime_error("Could not clone the 14-stack native Slow observation benchmark target");
		const auto noSlowBonuses = noSlowStack->getBonuses(
			Selector::sourceType()(BonusSource::SPELL_EFFECT), "gym_spell_observation_benchmark");
		const auto noSlowBonus = std::find_if(noSlowBonuses->begin(), noSlowBonuses->end(), [](const auto & bonus)
		{
			return bonus->sid.template as<SpellID>() == SpellID::SLOW;
		});
		if(noSlowBonus == noSlowBonuses->end())
			throw std::runtime_error("The cloned native Slow bonus was missing from the observation benchmark");
		noSlowStack->removeBonus(*noSlowBonus);
		const auto noSlowObservation = noSlowObservationEnvironment->observation();
		const auto slowObservation = observationBenchmarkEnvironment.observation();
		const auto countObservedSpellRows = [](const BattleGymObservation & observation)
		{
			size_t count = 0;
			for(const auto & unit : observation.units)
				count += unit.activeSpellEffectStats.size();
			return count;
		};
		if(noSlowObservation.units.size() != 14 || slowObservation.units.size() != 14
			|| countObservedSpellRows(noSlowObservation) + 1 != countObservedSpellRows(slowObservation))
			throw std::runtime_error("The paired spell observation benchmark did not differ by exactly one native spell row");
		struct SpellObservationTiming
		{
			double wallMicroseconds = 0.0;
			double activeSpellMicroseconds = 0.0;
			uint64_t checksum = 0;
		};
		const auto timeSpellObservations = [](BattleGymEnvironment & environment, int samples)
		{
			(void)environment.observation(); // Warm bonus and handler caches outside the timed region.
			uint64_t checksum = 0;
			const auto profileBefore = battleGymObservationProfile;
			const auto start = std::chrono::steady_clock::now();
			for(int sample = 0; sample < samples; ++sample)
			{
				const auto observation = environment.observation();
				checksum += observation.units.size();
				for(const auto & unit : observation.units)
					checksum += (static_cast<uint64_t>(unit.id) + 1) * unit.activeSpellEffectStats.size();
			}
			const auto elapsed = std::chrono::steady_clock::now() - start;
			const auto profile = battleGymObservationProfile - profileBefore;
			if(profile.calls != static_cast<uint64_t>(samples))
				throw std::runtime_error("Spell observation benchmark profiling lost samples");
			return SpellObservationTiming{
				static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count())
					/ static_cast<double>(samples) / 1000.0,
				static_cast<double>(profile.activeSpellNanoseconds) / static_cast<double>(samples) / 1000.0,
				checksum};
		};
		constexpr int spellObservationBenchmarkSamples = 10000;
		constexpr int spellObservationBenchmarkRepeats = 15;
		std::vector<double> noSpellWallSamples;
		std::vector<double> activeSpellWallSamples;
		std::vector<double> noSpellPhaseSamples;
		std::vector<double> activeSpellPhaseSamples;
		std::vector<double> pairedTotalDeltas;
		std::vector<double> pairedPhaseDeltas;
		uint64_t noSpellBenchmarkChecksum = 0;
		uint64_t activeSpellBenchmarkChecksum = 0;
		for(int repeat = 0; repeat < spellObservationBenchmarkRepeats; ++repeat)
		{
			const auto measureNoSpell = [&]()
			{
				const auto sample = timeSpellObservations(*noSlowObservationEnvironment, spellObservationBenchmarkSamples);
				noSpellWallSamples.push_back(sample.wallMicroseconds);
				noSpellPhaseSamples.push_back(sample.activeSpellMicroseconds);
				noSpellBenchmarkChecksum += sample.checksum;
			};
			const auto measureActiveSpell = [&]()
			{
				const auto sample = timeSpellObservations(observationBenchmarkEnvironment, spellObservationBenchmarkSamples);
				activeSpellWallSamples.push_back(sample.wallMicroseconds);
				activeSpellPhaseSamples.push_back(sample.activeSpellMicroseconds);
				activeSpellBenchmarkChecksum += sample.checksum;
			};
			if(repeat % 2 == 0)
			{
				measureNoSpell();
				measureActiveSpell();
			}
			else
			{
				measureActiveSpell();
				measureNoSpell();
			}
			pairedTotalDeltas.push_back(activeSpellWallSamples.back() - noSpellWallSamples.back());
			pairedPhaseDeltas.push_back(activeSpellPhaseSamples.back() - noSpellPhaseSamples.back());
		}
		const auto median = [](std::vector<double> samples)
		{
			std::sort(samples.begin(), samples.end());
			return samples[samples.size() / 2];
		};
		const auto noSpellTotalMedian = median(noSpellWallSamples);
		const auto activeSpellTotalMedian = median(activeSpellWallSamples);
		const auto noSpellPhaseMedian = median(noSpellPhaseSamples);
		const auto activeSpellPhaseMedian = median(activeSpellPhaseSamples);
		const auto pairedTotalDeltaMedian = median(pairedTotalDeltas);
		const auto pairedPhaseDeltaMedian = median(pairedPhaseDeltas);
		const auto noSpellTotalRange = std::minmax_element(noSpellWallSamples.begin(), noSpellWallSamples.end());
		const auto activeSpellTotalRange = std::minmax_element(activeSpellWallSamples.begin(), activeSpellWallSamples.end());
		const auto noSpellPhaseRange = std::minmax_element(noSpellPhaseSamples.begin(), noSpellPhaseSamples.end());
		const auto activeSpellPhaseRange = std::minmax_element(activeSpellPhaseSamples.begin(), activeSpellPhaseSamples.end());
		const auto pairedTotalDeltaRange = std::minmax_element(pairedTotalDeltas.begin(), pairedTotalDeltas.end());
		const auto pairedPhaseDeltaRange = std::minmax_element(pairedPhaseDeltas.begin(), pairedPhaseDeltas.end());
		std::cout << "spell_observation_benchmark=paired_same_post_cast_14_stack_state"
			<< " samples_per_repeat=" << spellObservationBenchmarkSamples
			<< " repeats=" << spellObservationBenchmarkRepeats
			<< " no_spell_total_us=" << noSpellTotalMedian
			<< " no_spell_total_range_us=" << *noSpellTotalRange.first << ',' << *noSpellTotalRange.second
			<< " active_slow_total_us=" << activeSpellTotalMedian
			<< " active_slow_total_range_us=" << *activeSpellTotalRange.first << ',' << *activeSpellTotalRange.second
			<< " paired_total_delta_us=" << pairedTotalDeltaMedian
			<< " paired_total_delta_range_us=" << *pairedTotalDeltaRange.first << ',' << *pairedTotalDeltaRange.second
			<< " no_spell_active_phase_us=" << noSpellPhaseMedian
			<< " no_spell_phase_range_us=" << *noSpellPhaseRange.first << ',' << *noSpellPhaseRange.second
			<< " active_slow_phase_us=" << activeSpellPhaseMedian
			<< " active_slow_phase_range_us=" << *activeSpellPhaseRange.first << ',' << *activeSpellPhaseRange.second
			<< " paired_active_phase_delta_us=" << pairedPhaseDeltaMedian
			<< " paired_active_phase_delta_range_us=" << *pairedPhaseDeltaRange.first << ',' << *pairedPhaseDeltaRange.second
			<< " checksum_no_spell=" << noSpellBenchmarkChecksum
			<< " checksum_active_slow=" << activeSpellBenchmarkChecksum << '\n';

		(*slowBonus)->turnsRemain = 1;
		mutableSlowedStack->nodeHasChanged();
		const auto oneTurnObservation = durationEnvironment.observation();
		const auto oneTurnActions = serializeBattleActions(durationEnvironment.legalActions());
		const auto twoTurnUnit = std::find_if(twoTurnObservation.units.begin(), twoTurnObservation.units.end(),
			[slowedStackID](const auto & unit) { return unit.id == slowedStackID; });
		const auto oneTurnUnit = std::find_if(oneTurnObservation.units.begin(), oneTurnObservation.units.end(),
			[slowedStackID](const auto & unit) { return unit.id == slowedStackID; });
		if(twoTurnUnit == twoTurnObservation.units.end() || oneTurnUnit == oneTurnObservation.units.end())
			throw std::runtime_error("Duration collision audit lost the slowed stack observation");
		if(twoTurnObservation.round != oneTurnObservation.round
			|| twoTurnObservation.activeStackId != oneTurnObservation.activeStackId
			|| twoTurnObservation.currentSide != oneTurnObservation.currentSide
			|| twoTurnUnit->activeSpells != oneTurnUnit->activeSpells
			|| effectTurnsRemaining(twoTurnObservation, SpellID::SLOW) != std::optional<int32_t>(2)
			|| effectTurnsRemaining(oneTurnObservation, SpellID::SLOW) != std::optional<int32_t>(1)
			|| twoTurnUnit->activeSpellEffectStats == oneTurnUnit->activeSpellEffectStats
			|| twoTurnActions != oneTurnActions || slowChildHash == durationEnvironment.stateHash())
			throw std::runtime_error("Compact Gym state did not distinguish equal active spells with different expiry state");
		const auto oneTurnSnapshot = durationEnvironment.snapshot();
		const auto advanceOneRound = [&durationEnvironment]()
		{
			struct RoundBranch
			{
				BattleGymObservation observation;
				std::vector<std::vector<std::byte>> actions;
			};
			RoundBranch result;
			const int32_t initialRound = durationEnvironment.observation().round;
			for(int decision = 0; decision < 256; ++decision)
			{
				const auto observation = durationEnvironment.observation();
				if(observation.round > initialRound)
				{
					result.observation = observation;
					return result;
				}
				const auto actions = durationEnvironment.legalActions();
				const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
					throw std::runtime_error("Could not follow the identical DEFEND path to the next round");
				result.actions.push_back(serializeBattleActions(std::vector<BattleAction>{*defend}));
			}
			throw std::runtime_error("The spell-duration branch did not advance to the next VCMI round");
		};
		durationEnvironment.restore(slowChildSnapshot);
		if(durationEnvironment.stateHash() != slowChildHash
			|| serializeBattleActions(durationEnvironment.legalActions()) != twoTurnActions)
			throw std::runtime_error("Restoring the two-round spell state changed its compact observation or actions");
		const auto twoTurnNextRound = advanceOneRound();
		durationEnvironment.restore(oneTurnSnapshot);
		const auto oneTurnNextRound = advanceOneRound();
		if(twoTurnNextRound.actions != oneTurnNextRound.actions
			|| effectTurnsRemaining(twoTurnNextRound.observation, SpellID::SLOW) != std::optional<int32_t>(1)
			|| effectTurnsRemaining(oneTurnNextRound.observation, SpellID::SLOW))
			throw std::runtime_error("Equal legal DEFEND paths did not diverge at the native spell expiry boundary");
		compactSpellExpiryStateVerified = true;
		durationEnvironment.restore(slowChildSnapshot);

		std::optional<BattleAction> dispelAction;
		std::optional<BattleAction> hasteAction;
		std::optional<BattleSnapshot> counterParentSnapshot;
		uint64_t counterParentHash = 0;
		for(int decision = 0; decision < 64 && (!dispelAction || !hasteAction); ++decision)
		{
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::HERO_SPELL
					|| (action.spell != SpellID::DISPEL && action.spell != SpellID::HASTE) || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == slowedStackID)
				{
					if(action.spell == SpellID::DISPEL)
						dispelAction = action;
					else
						hasteAction = action;
					if(!counterParentSnapshot)
					{
						counterParentSnapshot = durationEnvironment.snapshot();
						counterParentHash = durationEnvironment.stateHash();
					}
				}
			}
			if(dispelAction && hasteAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted
				|| !effectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::SLOW))
				throw std::runtime_error("The VCMI Slow effect did not survive until an opposing Dispel decision");
		}
		if(!dispelAction || !hasteAction || !counterParentSnapshot)
			throw std::runtime_error("VCMI did not expose both Dispel and Haste for the active Slow effect");
		for(const SpellID spell : {SpellID::DISPEL, SpellID::HASTE})
		{
			const auto counts = verifyActionTargetCompleteness(durationEnvironment, false, spell);
			if(counts.accepted == 0)
				throw std::runtime_error("The focused counter-spell target oracle found no native-accepted target");
			targetAuditTotals.tried += counts.tried;
			targetAuditTotals.accepted += counts.accepted;
			targetAuditParentHashes.insert(durationEnvironment.stateHash());
			++targetAuditPasses;
		}
		if(!durationEnvironment.step(*dispelAction).accepted)
			throw std::runtime_error("VCMI rejected Dispel against its active Slow effect");
		verifyUnitObservationMatchesNative(durationEnvironment);
		if(effectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::SLOW))
			throw std::runtime_error("VCMI Dispel left the targeted Slow effect active");
		const auto dispelChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(*counterParentSnapshot);
		if(durationEnvironment.stateHash() != counterParentHash
			|| !durationEnvironment.step(*dispelAction).accepted
			|| durationEnvironment.stateHash() != dispelChildHash)
			throw std::runtime_error("Dispel snapshot replay changed the native effect-removal state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		dispelReplayVerified = true;
		durationEnvironment.restore(*counterParentSnapshot);
		if(durationEnvironment.stateHash() != counterParentHash)
			throw std::runtime_error("Restoring the opposing counter-spell parent changed its hash");
		if(!durationEnvironment.step(*hasteAction).accepted)
			throw std::runtime_error("VCMI rejected Haste against its countered Slow effect");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto hasteObservation = durationEnvironment.observation(false, false, true);
		if(effectTurnsRemaining(hasteObservation, SpellID::SLOW)
			|| !effectTurnsRemaining(hasteObservation, SpellID::HASTE))
			throw std::runtime_error("VCMI Haste did not replace the opposing Slow effect");
		const auto hasteChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(*counterParentSnapshot);
		if(!durationEnvironment.step(*hasteAction).accepted || durationEnvironment.stateHash() != hasteChildHash)
			throw std::runtime_error("Haste counter-spell snapshot replay changed the native child state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		hasteCounterReplayVerified = true;

		durationEnvironment.restore(slowChildSnapshot);
		std::vector<BattleAction> expiryPath;
		int32_t remainingRounds = *initialEffectTurns;
		for(int decision = 0; decision < 256 && remainingRounds > 0; ++decision)
		{
			const auto before = durationEnvironment.observation(false, false, true);
			const auto actions = durationEnvironment.legalActions();
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end())
				throw std::runtime_error("Timed-effect expiration fixture could not find a native DEFEND action");
			const BattleAction action = *defend;
			if(!durationEnvironment.step(action).accepted)
				throw std::runtime_error("VCMI rejected DEFEND while advancing the timed-effect fixture");
			expiryPath.push_back(action);
			const auto after = durationEnvironment.observation(false, false, true);
			if(after.round > before.round)
			{
				--remainingRounds;
				const auto observedTurns = effectTurnsRemaining(after, SpellID::SLOW);
				if(remainingRounds == 0 ? observedTurns.has_value()
					: (!observedTurns || *observedTurns != remainingRounds))
					throw std::runtime_error("VCMI timed-spell duration did not decrement at its native round boundary");
			}
		}
		if(remainingRounds != 0 || effectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::SLOW))
			throw std::runtime_error("VCMI did not expire the Slow effect at its configured round boundary");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto expiredChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(slowChildSnapshot);
		if(durationEnvironment.stateHash() != slowChildHash)
			throw std::runtime_error("Restoring the timed-effect parent changed its snapshot hash");
		for(const auto & action : expiryPath)
			if(!durationEnvironment.step(action).accepted)
				throw std::runtime_error("VCMI rejected a replayed DEFEND in the timed-effect expiration path");
		if(durationEnvironment.stateHash() != expiredChildHash
			|| effectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::SLOW))
			throw std::runtime_error("Timed-effect expiration replay did not reproduce its terminal effect state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		timedSpellExpirationVerified = true;

		durationEnvironment.restore(preSlowSnapshot);
		if(durationEnvironment.stateHash() != preSlowHash || !durationEnvironment.step(*slowAction).accepted
			|| durationEnvironment.stateHash() != slowChildHash)
			throw std::runtime_error("Could not replay the initial Slow action before testing effect refresh");
		std::optional<BattleAction> refreshAction;
		std::optional<BattleSnapshot> refreshParentSnapshot;
		uint64_t refreshParentHash = 0;
		for(int decision = 0; decision < 128 && !refreshAction; ++decision)
		{
			const auto observation = durationEnvironment.observation(false, false, true);
			if(observation.round > slowCastRound)
			{
				const auto remaining = effectTurnsRemaining(observation, SpellID::SLOW);
				if(!remaining || *remaining != 1)
					throw std::runtime_error("Slow was not active for its expected final round before recasting");
			}
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(observation.round <= slowCastRound || action.side != BattleSide::ATTACKER
					|| action.actionType != EActionType::HERO_SPELL || action.spell != SpellID::SLOW || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == slowedStackID)
				{
					refreshAction = action;
					refreshParentSnapshot = durationEnvironment.snapshot();
					refreshParentHash = durationEnvironment.stateHash();
					break;
				}
			}
			if(refreshAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance to VCMI's next-round Slow refresh decision");
		}
		if(!refreshAction || !refreshParentSnapshot)
			throw std::runtime_error("VCMI did not offer Slow refresh while the existing effect remained active");
		const auto refreshCounts = verifyActionTargetCompleteness(durationEnvironment, false, SpellID::SLOW);
		if(refreshCounts.accepted == 0)
			throw std::runtime_error("The focused Slow refresh target oracle found no native-accepted target");
		targetAuditTotals.tried += refreshCounts.tried;
		targetAuditTotals.accepted += refreshCounts.accepted;
		targetAuditParentHashes.insert(durationEnvironment.stateHash());
		++targetAuditPasses;
		if(!durationEnvironment.step(*refreshAction).accepted)
			throw std::runtime_error("VCMI rejected reapplying Slow to its active target");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto refreshedObservation = durationEnvironment.observation(false, false, true);
		const auto refreshedTurns = effectTurnsRemaining(refreshedObservation, SpellID::SLOW);
		const auto refreshedUnit = std::find_if(refreshedObservation.units.begin(), refreshedObservation.units.end(),
			[slowedStackID](const auto & unit) { return unit.id == slowedStackID; });
		const size_t slowBonusCount = refreshedUnit == refreshedObservation.units.end() ? 0
			: std::count_if(refreshedUnit->activeSpellEffects.begin(), refreshedUnit->activeSpellEffects.end(), [](const auto & effect)
				{ return effect.stats[0] == static_cast<int32_t>(SpellID::SLOW); });
		if(!refreshedTurns || *refreshedTurns != 2 || slowBonusCount != 1)
			throw std::runtime_error("Reapplying Slow did not refresh one existing native effect to two rounds");
		const auto refreshChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(*refreshParentSnapshot);
		if(durationEnvironment.stateHash() != refreshParentHash || !durationEnvironment.step(*refreshAction).accepted
			|| durationEnvironment.stateHash() != refreshChildHash)
			throw std::runtime_error("Slow refresh snapshot replay changed the native child state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		refreshVerified = true;

		durationEnvironment.restore(preSlowSnapshot);
		std::optional<BattleAction> openingHasteAction;
		std::optional<BattleSnapshot> openingHasteParent;
		uint64_t openingHasteParentHash = 0;
		for(int decision = 0; decision < 64 && !openingHasteAction; ++decision)
		{
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.side != BattleSide::DEFENDER || action.actionType != EActionType::HERO_SPELL
					|| action.spell != SpellID::HASTE || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == slowedStackID)
				{
					openingHasteAction = action;
					openingHasteParent = durationEnvironment.snapshot();
					openingHasteParentHash = durationEnvironment.stateHash();
					break;
				}
			}
			if(openingHasteAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not stage native Haste before testing the reverse counter order");
		}
		if(!openingHasteAction || !openingHasteParent)
			throw std::runtime_error("VCMI did not expose Haste against the reverse-counter target");
		if(durationEnvironment.stateHash() != openingHasteParentHash
			|| !durationEnvironment.step(*openingHasteAction).accepted)
			throw std::runtime_error("VCMI rejected Haste in the reverse-counter fixture");
		verifyUnitObservationMatchesNative(durationEnvironment);
		if(!effectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::HASTE))
			throw std::runtime_error("The reverse-counter fixture did not apply Haste to the intended target");
		std::optional<BattleAction> reverseSlowAction;
		std::optional<BattleSnapshot> reverseSlowParent;
		uint64_t reverseSlowParentHash = 0;
		for(int decision = 0; decision < 128 && !reverseSlowAction; ++decision)
		{
			const auto observation = durationEnvironment.observation(false, false, true);
			if(!effectTurnsRemaining(observation, SpellID::HASTE))
				throw std::runtime_error("Haste expired before the opposing Slow counter decision");
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.side != BattleSide::ATTACKER || action.actionType != EActionType::HERO_SPELL
					|| action.spell != SpellID::SLOW || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == slowedStackID)
				{
					reverseSlowAction = action;
					reverseSlowParent = durationEnvironment.snapshot();
					reverseSlowParentHash = durationEnvironment.stateHash();
					break;
				}
			}
			if(reverseSlowAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not advance to VCMI's opposing Slow counter decision");
		}
		if(!reverseSlowAction || !reverseSlowParent)
			throw std::runtime_error("VCMI did not expose Slow against the active Haste effect");
		const auto reverseSlowCounts = verifyActionTargetCompleteness(durationEnvironment, false, SpellID::SLOW);
		if(reverseSlowCounts.accepted == 0)
			throw std::runtime_error("The focused Slow-against-Haste oracle found no native-accepted target");
		targetAuditTotals.tried += reverseSlowCounts.tried;
		targetAuditTotals.accepted += reverseSlowCounts.accepted;
		targetAuditParentHashes.insert(durationEnvironment.stateHash());
		++targetAuditPasses;
		if(!durationEnvironment.step(*reverseSlowAction).accepted)
			throw std::runtime_error("VCMI rejected Slow against an active Haste effect");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto reverseCounterObservation = durationEnvironment.observation(false, false, true);
		if(effectTurnsRemaining(reverseCounterObservation, SpellID::HASTE)
			|| !effectTurnsRemaining(reverseCounterObservation, SpellID::SLOW))
			throw std::runtime_error("Slow did not counter Haste while retaining its own effect");
		const auto reverseCounterChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(*reverseSlowParent);
		if(durationEnvironment.stateHash() != reverseSlowParentHash || !durationEnvironment.step(*reverseSlowAction).accepted
			|| durationEnvironment.stateHash() != reverseCounterChildHash)
			throw std::runtime_error("Slow-against-Haste snapshot replay changed the native child state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		reverseHasteCounterVerified = true;

		durationEnvironment.restore(preSlowSnapshot);
		std::optional<uint32_t> attackerTargetID;
		durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
		if(durationBattle)
			for(const auto & stack : durationBattle->stacks)
				if(stack->alive() && stack->unitSide() == BattleSide::ATTACKER)
				{
					attackerTargetID = stack->unitId();
					break;
				}
		if(!attackerTargetID)
			throw std::runtime_error("Fortune/Misfortune fixture has no living attacker target");
		const auto attackerEffectTurnsRemaining = [targetID = *attackerTargetID](
			const BattleGymObservation & observation, SpellID spell) -> std::optional<int32_t>
		{
			const auto unit = std::find_if(observation.units.begin(), observation.units.end(), [targetID](const auto & value)
			{
				return value.id == targetID;
			});
			if(unit == observation.units.end())
				return std::nullopt;
			const auto effect = std::find_if(unit->activeSpellEffects.begin(), unit->activeSpellEffects.end(), [spell](const auto & value)
			{
				return value.stats[0] == static_cast<int32_t>(spell);
			});
			return effect == unit->activeSpellEffects.end()
				? std::nullopt : std::optional<int32_t>(effect->stats[6]);
		};
		std::optional<BattleAction> fortuneAction;
		std::optional<BattleSnapshot> fortuneParent;
		uint64_t fortuneParentHash = 0;
		for(int decision = 0; decision < 64 && !fortuneAction; ++decision)
		{
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.side != BattleSide::ATTACKER || action.actionType != EActionType::HERO_SPELL
					|| action.spell != SpellID::FORTUNE || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == *attackerTargetID)
				{
					fortuneAction = action;
					fortuneParent = durationEnvironment.snapshot();
					fortuneParentHash = durationEnvironment.stateHash();
					break;
				}
			}
			if(fortuneAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not stage native Fortune before Misfortune");
		}
		if(!fortuneAction || !fortuneParent)
			throw std::runtime_error("VCMI did not expose Fortune for its native friendly target");
		if(durationEnvironment.stateHash() != fortuneParentHash || !durationEnvironment.step(*fortuneAction).accepted)
			throw std::runtime_error("VCMI rejected Fortune in the Fortune/Misfortune fixture");
		verifyUnitObservationMatchesNative(durationEnvironment);
		if(!attackerEffectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::FORTUNE))
			throw std::runtime_error("Fortune was not observed on its native target");
		std::optional<BattleAction> misfortuneAction;
		std::optional<BattleSnapshot> misfortuneParent;
		uint64_t misfortuneParentHash = 0;
		for(int decision = 0; decision < 64 && !misfortuneAction; ++decision)
		{
			const auto actions = durationEnvironment.legalActions();
			durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.side != BattleSide::DEFENDER || action.actionType != EActionType::HERO_SPELL
					|| action.spell != SpellID::MISFORTUNE || action.target.empty())
					continue;
				const auto * target = durationBattle
					? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == *attackerTargetID)
				{
					misfortuneAction = action;
					misfortuneParent = durationEnvironment.snapshot();
					misfortuneParentHash = durationEnvironment.stateHash();
					break;
				}
			}
			if(misfortuneAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !durationEnvironment.step(*defend).accepted
				|| !attackerEffectTurnsRemaining(durationEnvironment.observation(false, false, true), SpellID::FORTUNE))
				throw std::runtime_error("Fortune expired before the Misfortune counter decision");
		}
		if(!misfortuneAction || !misfortuneParent)
			throw std::runtime_error("VCMI did not expose Misfortune against the active Fortune effect");
		const auto misfortuneCounts = verifyActionTargetCompleteness(durationEnvironment, false, SpellID::MISFORTUNE);
		if(misfortuneCounts.accepted == 0)
			throw std::runtime_error("The focused Misfortune target oracle found no native-accepted target");
		targetAuditTotals.tried += misfortuneCounts.tried;
		targetAuditTotals.accepted += misfortuneCounts.accepted;
		targetAuditParentHashes.insert(durationEnvironment.stateHash());
		++targetAuditPasses;
		if(!durationEnvironment.step(*misfortuneAction).accepted)
			throw std::runtime_error("VCMI rejected Misfortune against an active Fortune effect");
		verifyUnitObservationMatchesNative(durationEnvironment);
		const auto fortuneCounterObservation = durationEnvironment.observation(false, false, true);
		if(attackerEffectTurnsRemaining(fortuneCounterObservation, SpellID::FORTUNE)
			|| !attackerEffectTurnsRemaining(fortuneCounterObservation, SpellID::MISFORTUNE))
			throw std::runtime_error("Misfortune did not counter Fortune while retaining its own effect");
		const auto fortuneCounterChildHash = durationEnvironment.stateHash();
		durationEnvironment.restore(*misfortuneParent);
		if(durationEnvironment.stateHash() != misfortuneParentHash || !durationEnvironment.step(*misfortuneAction).accepted
			|| durationEnvironment.stateHash() != fortuneCounterChildHash)
			throw std::runtime_error("Misfortune snapshot replay changed the native counter-spell child state");
		verifyUnitObservationMatchesNative(durationEnvironment);
		fortuneMisfortuneCounterVerified = true;

		const auto verifyConfiguredCounterPair = [&](SpellID positiveSpell, SpellID counterSpell)
		{
			durationEnvironment.restore(preSlowSnapshot);
			std::optional<BattleAction> positiveAction;
			std::optional<BattleSnapshot> positiveParent;
			uint64_t positiveParentHash = 0;
			for(int decision = 0; decision < 64 && !positiveAction; ++decision)
			{
				const auto actions = durationEnvironment.legalActions();
				durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
				for(const auto & action : actions)
				{
					if(action.side != BattleSide::ATTACKER || action.actionType != EActionType::HERO_SPELL
						|| action.spell != positiveSpell || action.target.empty())
						continue;
					const auto * target = durationBattle
						? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
					if(target && target->unitId() == *attackerTargetID)
					{
						positiveAction = action;
						positiveParent = durationEnvironment.snapshot();
						positiveParentHash = durationEnvironment.stateHash();
						break;
					}
				}
				if(positiveAction)
					break;
				const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(defend == actions.end() || !durationEnvironment.step(*defend).accepted)
					throw std::runtime_error("Could not stage a VCMI positive/counter spell pair");
			}
			if(!positiveAction || !positiveParent)
				throw std::runtime_error("VCMI did not expose the configured positive counter spell");
			const auto positiveCounts = verifyActionTargetCompleteness(durationEnvironment, false, positiveSpell);
			if(positiveCounts.accepted == 0)
				throw std::runtime_error("Positive counter spell had no native-accepted target probe");
			targetAuditTotals.tried += positiveCounts.tried;
			targetAuditTotals.accepted += positiveCounts.accepted;
			targetAuditParentHashes.insert(durationEnvironment.stateHash());
			++targetAuditPasses;
			if(durationEnvironment.stateHash() != positiveParentHash || !durationEnvironment.step(*positiveAction).accepted)
				throw std::runtime_error("VCMI rejected the positive counter spell on its native target");
			verifyUnitObservationMatchesNative(durationEnvironment);
			if(!attackerEffectTurnsRemaining(durationEnvironment.observation(false, false, true), positiveSpell))
				throw std::runtime_error("Gym omitted the positive counter spell from its target unit");

			std::optional<BattleAction> counterAction;
			std::optional<BattleSnapshot> counterParent;
			uint64_t counterParentHash = 0;
			for(int decision = 0; decision < 64 && !counterAction; ++decision)
			{
				const auto actions = durationEnvironment.legalActions();
				durationBattle = durationEnvironment.runtime().gameState().getBattle(durationEnvironment.runtime().battleID());
				for(const auto & action : actions)
				{
					if(action.side != BattleSide::DEFENDER || action.actionType != EActionType::HERO_SPELL
						|| action.spell != counterSpell || action.target.empty())
						continue;
					const auto * target = durationBattle
						? durationBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
					if(target && target->unitId() == *attackerTargetID)
					{
						counterAction = action;
						counterParent = durationEnvironment.snapshot();
						counterParentHash = durationEnvironment.stateHash();
						break;
					}
				}
				if(counterAction)
					break;
				const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(defend == actions.end() || !durationEnvironment.step(*defend).accepted
					|| !attackerEffectTurnsRemaining(durationEnvironment.observation(false, false, true), positiveSpell))
					throw std::runtime_error("Positive effect expired before VCMI's configured counter-spell decision");
			}
			if(!counterAction || !counterParent)
				throw std::runtime_error("VCMI did not expose the configured opposing counter spell");
			const auto counterCounts = verifyActionTargetCompleteness(durationEnvironment, false, counterSpell);
			if(counterCounts.accepted == 0)
				throw std::runtime_error("Configured counter spell had no native-accepted target probe");
			targetAuditTotals.tried += counterCounts.tried;
			targetAuditTotals.accepted += counterCounts.accepted;
			targetAuditParentHashes.insert(durationEnvironment.stateHash());
			++targetAuditPasses;
			if(!durationEnvironment.step(*counterAction).accepted)
				throw std::runtime_error("VCMI rejected the configured counter spell against its positive effect");
			verifyUnitObservationMatchesNative(durationEnvironment);
			const auto counterObservation = durationEnvironment.observation(false, false, true);
			if(attackerEffectTurnsRemaining(counterObservation, positiveSpell)
				|| !attackerEffectTurnsRemaining(counterObservation, counterSpell))
				throw std::runtime_error("VCMI counter spell failed to replace the positive status effect");
			const auto counterChildHash = durationEnvironment.stateHash();
			durationEnvironment.restore(*counterParent);
			if(durationEnvironment.stateHash() != counterParentHash
				|| !durationEnvironment.step(*counterAction).accepted
				|| durationEnvironment.stateHash() != counterChildHash)
				throw std::runtime_error("Configured counter-spell snapshot replay changed its native child");
			verifyUnitObservationMatchesNative(durationEnvironment);
		};
		for(const auto [positiveSpell, counterSpell] : {
			std::pair{SpellID::BLESS, SpellID::CURSE},
			std::pair{SpellID::BLOODLUST, SpellID::WEAKNESS},
			std::pair{SpellID::MIRTH, SpellID::SORROW}})
			verifyConfiguredCounterPair(positiveSpell, counterSpell);
		blessingCounterPairsVerified = true;
	}
	{
		BattleGymScenarioConfig mindCounterScenario = defaultScenario;
		mindCounterScenario.attacker.army = {{0, 1}};
		mindCounterScenario.defender.army = {{0, 1}, {1, 1}};
		for(auto * hero : {&mindCounterScenario.attacker.hero, &mindCounterScenario.defender.hero})
		{
			hero->spellbook = true;
			hero->secondarySkills = {{static_cast<int32_t>(SecondarySkill::WISDOM), 3}};
			hero->primarySkills[2] = 100;
			hero->primarySkills[3] = 10;
			hero->fullMana = true;
		}
		mindCounterScenario.attacker.hero.spells = {static_cast<int32_t>(SpellID::HYPNOTIZE)};
		mindCounterScenario.defender.hero.spells = {static_cast<int32_t>(SpellID::BERSERK)};
		BattleGymEnvironment mindCounterEnvironment(runtimeFactory, mindCounterScenario, 0xB175);
		auto * mindBattle = mindCounterEnvironment.runtime().gameState().getBattle(mindCounterEnvironment.runtime().battleID());
		std::optional<uint32_t> hypnotizedStackID;
		std::optional<BattleAction> hypnotizeAction;
		for(int decision = 0; decision < 64 && !hypnotizeAction; ++decision)
		{
			const auto actions = mindCounterEnvironment.legalActions();
			mindBattle = mindCounterEnvironment.runtime().gameState().getBattle(mindCounterEnvironment.runtime().battleID());
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::HERO_SPELL || action.spell != SpellID::HYPNOTIZE || action.target.empty())
					continue;
				const auto * target = mindBattle
					? mindBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitSide() == BattleSide::DEFENDER)
				{
					hypnotizedStackID = target->unitId();
					hypnotizeAction = action;
					break;
				}
			}
			if(hypnotizeAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !mindCounterEnvironment.step(*defend).accepted)
				throw std::runtime_error("Could not stage the native Hypnotize/Berserk counter fixture");
		}
		if(!hypnotizedStackID || !hypnotizeAction || !mindCounterEnvironment.step(*hypnotizeAction).accepted)
			throw std::runtime_error("VCMI did not accept Hypnotize on the selected counter target");
		verifyUnitObservationMatchesNative(mindCounterEnvironment);
		const auto hasUnitSpellEffect = [](const BattleGymObservation & observation, uint32_t unitID, SpellID spell)
		{
			const auto unit = std::find_if(observation.units.begin(), observation.units.end(), [unitID](const auto & value)
			{
				return value.id == unitID;
			});
			return unit != observation.units.end()
				&& std::any_of(unit->activeSpellEffects.begin(), unit->activeSpellEffects.end(), [spell](const auto & effect)
					{ return effect.stats[0] == static_cast<int32_t>(spell); });
		};
		if(!hasUnitSpellEffect(mindCounterEnvironment.observation(false, false, true), *hypnotizedStackID, SpellID::HYPNOTIZE))
			throw std::runtime_error("Native Hypnotize effect was not observed on its target");
		std::optional<BattleAction> berserkAction;
		std::optional<BattleSnapshot> berserkParent;
		uint64_t berserkParentHash = 0;
		bool controlledUnitTurnVerified = false;
		size_t controlledUnitActionCandidates = 0;
		for(int decision = 0; decision < 128 && !berserkAction; ++decision)
		{
			const auto actions = mindCounterEnvironment.legalActions();
			mindBattle = mindCounterEnvironment.runtime().gameState().getBattle(mindCounterEnvironment.runtime().battleID());
			const auto * active = mindBattle ? mindBattle->battleActiveUnit() : nullptr;
			if(active && active->unitId() == *hypnotizedStackID
				&& mindBattle->battleGetOwner(active) != active->unitOwner())
			{
				verifyBattleContextObservation(mindCounterEnvironment);
				verifyUnitObservationMatchesNative(mindCounterEnvironment);
				if(!hasUnitSpellEffect(mindCounterEnvironment.observation(false, false, true), *hypnotizedStackID, SpellID::HYPNOTIZE))
					throw std::runtime_error("Hypnotize expired before its controlled stack received a turn");
				const BattleSide controllingSide = mindBattle->playerToSide(mindBattle->battleGetOwner(active));
				for(const auto & action : actions)
				{
					const bool controllerAction = action.actionType == EActionType::HERO_SPELL
						|| action.actionType == EActionType::RETREAT || action.actionType == EActionType::SURRENDER;
					const BattleSide expectedActionSide = controllerAction ? controllingSide : active->unitSide();
					if(action.side != expectedActionSide)
						throw std::runtime_error("Hypnotized-turn action side does not match the pinned VCMI constructor behavior");
				}
				const auto controlledParentSnapshot = mindCounterEnvironment.snapshot();
				const uint64_t controlledParentHash = mindCounterEnvironment.stateHash();
				const auto controlledParentActions = serializeBattleActions(actions);
				const auto controlledDefend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
				{
					return action.actionType == EActionType::DEFEND;
				});
				if(controlledDefend == actions.end() || !mindCounterEnvironment.stepForward(*controlledDefend).accepted)
					throw std::runtime_error("VCMI rejected Defend from the hypnotized unit's controlled turn");
				const uint64_t controlledChildHash = mindCounterEnvironment.stateHash();
				mindCounterEnvironment.restore(controlledParentSnapshot);
				if(mindCounterEnvironment.stateHash() != controlledParentHash
					|| serializeBattleActions(mindCounterEnvironment.legalActions()) != controlledParentActions
					|| !mindCounterEnvironment.stepForward(*controlledDefend).accepted
					|| mindCounterEnvironment.stateHash() != controlledChildHash)
					throw std::runtime_error("Hypnotized-turn snapshot restore/replay changed its child state");
				mindCounterEnvironment.restore(controlledParentSnapshot);
				if(mindCounterEnvironment.stateHash() != controlledParentHash
					|| serializeBattleActions(mindCounterEnvironment.legalActions()) != controlledParentActions)
					throw std::runtime_error("Hypnotized-turn snapshot did not return to its original decision root");
				std::set<EActionType> controlledActionTypes;
				controlledUnitActionCandidates = verifyLegalActionsAtCurrentState(
					mindCounterEnvironment, controlledActionTypes);
				if(controlledUnitActionCandidates == 0)
					throw std::runtime_error("Hypnotized active stack has no legal Gym action candidates");
				controlledUnitTurnVerified = true;
			}
			for(const auto & action : actions)
			{
				if(action.actionType != EActionType::HERO_SPELL || action.spell != SpellID::BERSERK || action.target.empty())
					continue;
				const auto * target = mindBattle
					? mindBattle->battleGetStackByPos(action.target.front().hexValue, true) : nullptr;
				if(target && target->unitId() == *hypnotizedStackID)
				{
					berserkAction = action;
					berserkParent = mindCounterEnvironment.snapshot();
					berserkParentHash = mindCounterEnvironment.stateHash();
					break;
				}
			}
			if(berserkAction)
				break;
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !mindCounterEnvironment.step(*defend).accepted
				|| !hasUnitSpellEffect(mindCounterEnvironment.observation(false, false, true), *hypnotizedStackID, SpellID::HYPNOTIZE))
				throw std::runtime_error("Hypnotize expired before VCMI's Berserk counter decision");
		}
		if(!berserkAction || !berserkParent)
			throw std::runtime_error("VCMI did not expose Berserk against the active Hypnotize effect");
		if(!controlledUnitTurnVerified)
			throw std::runtime_error("Hypnotize counter fixture did not audit the controlled stack's own turn");
		const auto berserkCounts = verifyActionTargetCompleteness(mindCounterEnvironment, false, SpellID::BERSERK);
		if(berserkCounts.accepted == 0)
			throw std::runtime_error("The focused Berserk target oracle found no native-accepted target");
		targetAuditTotals.tried += berserkCounts.tried;
		targetAuditTotals.accepted += berserkCounts.accepted;
		targetAuditParentHashes.insert(mindCounterEnvironment.stateHash());
		++targetAuditPasses;
		if(!mindCounterEnvironment.step(*berserkAction).accepted)
			throw std::runtime_error("VCMI rejected Berserk against an active Hypnotize effect");
		verifyUnitObservationMatchesNative(mindCounterEnvironment);
		const auto berserkObservation = mindCounterEnvironment.observation(false, false, true);
		if(hasUnitSpellEffect(berserkObservation, *hypnotizedStackID, SpellID::HYPNOTIZE)
			|| !hasUnitSpellEffect(berserkObservation, *hypnotizedStackID, SpellID::BERSERK))
			throw std::runtime_error("Berserk did not counter Hypnotize while installing its own status");
		const auto berserkChildHash = mindCounterEnvironment.stateHash();
		mindCounterEnvironment.restore(*berserkParent);
		if(mindCounterEnvironment.stateHash() != berserkParentHash
			|| !mindCounterEnvironment.step(*berserkAction).accepted
			|| mindCounterEnvironment.stateHash() != berserkChildHash)
			throw std::runtime_error("Berserk/Hypnotize counter snapshot replay changed the child state");
		verifyUnitObservationMatchesNative(mindCounterEnvironment);
		berserkHypnotizeCounterVerified = true;
		std::cout << "mind_controlled_active_turn=legal_candidates_applied_and_undone:"
			<< controlledUnitActionCandidates
			<< " controller_actions=controller_side unit_actions=original_unit_side"
			<< " snapshot_forward_replay=identical native_acceptance=verified\n";
	}
	std::set<EActionType> siegeActionTypes;
	std::map<EActionType, size_t> siegeActionCounts;
	bool alternateTownFactionVerified = false;
	{
		BattleGymScenarioConfig siegeScenario = defaultScenario;
		siegeScenario.siege = {.enabled = true, .castle = true};
		siegeScenario.defender.army.clear();
		siegeScenario.defender.army.push_back({static_cast<int32_t>(CreatureID::CATAPULT), 100});
		for(int32_t slot = 0; slot < GameConstants::ARMY_SIZE - 1; ++slot)
			siegeScenario.defender.army.push_back({slot, 100});
		siegeScenario.defender.hero.manuallyControlledCreatures = {static_cast<int32_t>(CreatureID::CATAPULT)};
		BattleGymEnvironment::RuntimeFactory siegeRuntimeFactory = [&library](const BattleGymScenarioConfig & config, uint64_t seed)
		{
			return createBattleGymRuntime(library, config, seed, {.finishTacticsPhase = true});
		};
		BattleGymEnvironment siegeEnvironment(siegeRuntimeFactory, siegeScenario, 0x175);
		verifyBattleContextObservation(siegeEnvironment);
		verifyUnitObservationMatchesNative(siegeEnvironment);
		const auto siegeObservation = siegeEnvironment.observation();
		if(siegeObservation.wallsHealth <= 0 || siegeObservation.citadelHealth <= 0
			|| siegeObservation.upperTowerHealth <= 0 || siegeObservation.lowerTowerHealth <= 0)
			throw std::runtime_error("The VCMI siege fixture did not initialize its Castle fortifications");
		auto * siegeBattle = siegeEnvironment.runtime().gameState().getBattle(siegeEnvironment.runtime().battleID());
		const auto * siegeTown = siegeBattle ? siegeBattle->battleGetDefendedTown() : nullptr;
		if(!siegeTown)
			throw std::runtime_error("The VCMI siege observation fixture lost its defended town");
		if(std::none_of(siegeBattle->stacks.begin(), siegeBattle->stacks.end(), [](const auto & stack)
			{ return stack->initialPosition.isTower(); }))
			throw std::runtime_error("The VCMI siege observation fixture has no tower stack initial-position sentinel");
		const auto towerDamage = siegeTown->getTowerDamageRange();
		const auto keepDamage = siegeTown->getKeepDamageRange();
		if(siegeObservation.siegeTowerDamageRanges != std::array<int64_t, 4>{
			towerDamage.min, towerDamage.max, keepDamage.min, keepDamage.max})
			throw std::runtime_error("Gym observation omitted native town arrow-tower damage ranges");
		std::optional<BuildingID> optionalTownBuilding;
		for(const auto & [buildingID, building] : siegeTown->getTown()->buildings)
			if(!siegeTown->hasBuilt(buildingID) && buildingID != BuildingID::FORT
				&& buildingID != BuildingID::CITADEL && buildingID != BuildingID::CASTLE)
			{
				optionalTownBuilding = buildingID;
				break;
			}
		if(!optionalTownBuilding)
			throw std::runtime_error("Castle town catalog has no extra building for setup coverage");
		BattleGymScenarioConfig configuredTownBuildingScenario = siegeScenario;
		configuredTownBuildingScenario.siege.buildingIds = {optionalTownBuilding->getNum()};
		BattleGymEnvironment configuredTownBuildingEnvironment(siegeRuntimeFactory,
			configuredTownBuildingScenario, 0x175);
		verifyBattleContextObservation(configuredTownBuildingEnvironment);
		const auto configuredTownObservation = configuredTownBuildingEnvironment.observation();
		auto * configuredTownBattle = configuredTownBuildingEnvironment.runtime().gameState().getBattle(
			configuredTownBuildingEnvironment.runtime().battleID());
		const auto * configuredTown = configuredTownBattle ? configuredTownBattle->battleGetDefendedTown() : nullptr;
		if(!configuredTown || !configuredTown->hasBuilt(*optionalTownBuilding)
			|| std::find(configuredTownObservation.townBuildings.begin(), configuredTownObservation.townBuildings.end(),
				optionalTownBuilding->getNum()) == configuredTownObservation.townBuildings.end()
			|| configuredTownBuildingEnvironment.scenarioConfig().compatibilityFingerprint()
			== siegeScenario.compatibilityFingerprint())
			throw std::runtime_error("Native town building setup did not reach VCMI state and observation");
		const auto configuredTownHash = configuredTownBuildingEnvironment.stateHash();
		auto configuredTownClone = configuredTownBuildingEnvironment.clone();
		if(configuredTownClone->stateHash() != configuredTownHash
			|| configuredTownClone->scenarioConfig().siege.buildingIds
				!= configuredTownBuildingScenario.siege.buildingIds)
			throw std::runtime_error("Cross-runtime town building clone lost configured native buildings");
		const auto castleWithoutExtraBuildingHash = siegeEnvironment.stateHash();
		bool rejectedDifferentTownBuildings = false;
		try
		{
			siegeEnvironment.restore(configuredTownBuildingEnvironment.snapshot());
		}
		catch(const std::invalid_argument &)
		{
			rejectedDifferentTownBuildings = true;
		}
		if(!rejectedDifferentTownBuildings || siegeEnvironment.stateHash() != castleWithoutExtraBuildingHash)
			throw std::runtime_error("Snapshot compatibility omitted native town building setup");
		std::cout << "siege_town_buildings=custom_native_id_setup_observation_clone_and_restore_guard_verified\n";
		bool auditedCatapultTargets = false;
		const auto siegeHash = siegeEnvironment.stateHash();
		auto siegeClone = siegeEnvironment.clone();
		if(siegeClone->stateHash() != siegeHash || !siegeClone->scenarioConfig().siege.castle
			|| siegeClone->observation().siegeTowerDamageRanges != siegeObservation.siegeTowerDamageRanges)
			throw std::runtime_error("Cross-runtime Castle clone lost town configuration or tower damage observation");
		for(int decision = 0; decision < 32; ++decision)
		{
			(void)verifyLegalActionsAtCurrentState(siegeEnvironment, siegeActionTypes, nullptr, &siegeActionCounts);
			const auto actions = siegeEnvironment.legalActions();
			if(!auditedCatapultTargets && std::any_of(actions.begin(), actions.end(), [](const BattleAction & action)
				{ return action.actionType == EActionType::CATAPULT; }))
			{
				const auto counts = verifyActionTargetCompleteness(siegeEnvironment, false);
				targetAuditTotals.tried += counts.tried;
				targetAuditTotals.accepted += counts.accepted;
				targetAuditParentHashes.insert(siegeEnvironment.stateHash());
				++targetAuditPasses;
				auditedCatapultTargets = true;
			}
			const auto defend = std::find_if(actions.begin(), actions.end(), [](const BattleAction & action)
			{
				return action.actionType == EActionType::DEFEND;
			});
			if(defend == actions.end() || !siegeEnvironment.step(*defend).accepted)
				throw std::runtime_error("VCMI rejected DEFEND while advancing the siege action fixture");
		}
		if(!siegeActionTypes.contains(EActionType::CATAPULT) || siegeActionCounts[EActionType::CATAPULT] == 0)
			throw std::runtime_error("Gym did not expose VCMI CATAPULT actions at any siege decision point");
		if(!auditedCatapultTargets)
			throw std::runtime_error("Siege fixture did not reach a Catapult target-completeness audit state");
		constexpr int searchRollouts = 32;
		constexpr int searchMaxDepth = 16;
		const auto siegeSearchMetrics = benchmarkSearchTraversal(siegeEnvironment, searchRollouts,
			searchMaxDepth, 0xA177);
		printSearchTraversalMetrics("castle_siege", searchRollouts, searchMaxDepth, siegeSearchMetrics);

		const auto alternateFaction = std::find_if(library.townh->objects.begin(), library.townh->objects.end(), [](const auto & faction)
		{
			return faction && faction->town && faction->getId().getNum() != FactionID::CASTLE.getNum();
		});
		if(alternateFaction == library.townh->objects.end())
			throw std::runtime_error("VCMI's loaded catalog contains no alternate town faction for siege coverage");
		BattleGymScenarioConfig alternateTownScenario = siegeScenario;
		alternateTownScenario.siege.townFactionId = (*alternateFaction)->getId().getNum();
		BattleGymEnvironment alternateTownEnvironment(siegeRuntimeFactory, alternateTownScenario, 0x175);
		verifyBattleContextObservation(alternateTownEnvironment);
		const auto alternateTownObservation = alternateTownEnvironment.observation();
		auto * alternateBattle = alternateTownEnvironment.runtime().gameState().getBattle(
			alternateTownEnvironment.runtime().battleID());
		const auto * alternateTown = alternateBattle ? alternateBattle->battleGetDefendedTown() : nullptr;
		if(!alternateTown || !alternateTown->getFaction()
			|| alternateTown->getFaction()->getId() != (*alternateFaction)->getId()
			|| alternateTownObservation.townFactionId != (*alternateFaction)->getId().getNum())
			throw std::runtime_error("Scenario town faction did not reach VCMI battle setup and observation");
		const auto alternateTowerDamage = alternateTown->getTowerDamageRange();
		const auto alternateKeepDamage = alternateTown->getKeepDamageRange();
		if(alternateTownObservation.siegeTowerDamageRanges != std::array<int64_t, 4>{
			alternateTowerDamage.min, alternateTowerDamage.max, alternateKeepDamage.min, alternateKeepDamage.max})
			throw std::runtime_error("Alternate town observation did not use VCMI's native tower damage calculation");
		const auto alternateParentHash = alternateTownEnvironment.stateHash();
		auto alternateClone = alternateTownEnvironment.clone();
		if(alternateClone->stateHash() != alternateParentHash
			|| alternateClone->scenarioConfig().siege.townFactionId != alternateTownScenario.siege.townFactionId)
			throw std::runtime_error("Cross-runtime clone lost its configured siege town faction");
		BattleGymScenarioConfig mismatchedTownScenario = alternateTownScenario;
		mismatchedTownScenario.siege.townFactionId = FactionID::CASTLE.getNum();
		BattleGymEnvironment mismatchedTownEnvironment(siegeRuntimeFactory, mismatchedTownScenario, 0x175);
		const auto mismatchedTownHash = mismatchedTownEnvironment.stateHash();
		bool townSnapshotRejected = false;
		try
		{
			mismatchedTownEnvironment.restore(alternateTownEnvironment.snapshot());
		}
		catch(const std::invalid_argument &)
		{
			townSnapshotRejected = true;
		}
		if(!townSnapshotRejected || mismatchedTownEnvironment.stateHash() != mismatchedTownHash)
			throw std::runtime_error("A siege snapshot from another town faction changed the target runtime");
		const auto alternateActions = alternateTownEnvironment.legalActions();
		const auto alternateDefend = std::find_if(alternateActions.begin(), alternateActions.end(), [](const BattleAction & action)
		{
			return action.actionType == EActionType::DEFEND;
		});
		if(alternateDefend == alternateActions.end() || !alternateTownEnvironment.step(*alternateDefend).accepted
			|| !alternateTownEnvironment.undo() || alternateTownEnvironment.stateHash() != alternateParentHash)
			throw std::runtime_error("Alternate town siege failed native step/undo state restoration");
		alternateTownFactionVerified = true;
	}
	const std::set<EActionType> selectableActionTypes = {
		EActionType::END_TACTIC_PHASE,
		EActionType::RETREAT,
		EActionType::SURRENDER,
		EActionType::HERO_SPELL,
		EActionType::WALK,
		EActionType::WAIT,
		EActionType::DEFEND,
		EActionType::WALK_AND_ATTACK,
		EActionType::SHOOT,
		EActionType::CATAPULT,
		EActionType::MONSTER_SPELL,
		EActionType::STACK_HEAL,
		EActionType::WALK_AND_CAST
	};
	std::set<EActionType> observedSelectableActionTypes = tacticsActionTypes;
	observedSelectableActionTypes.insert(ordinaryActionTypes.begin(), ordinaryActionTypes.end());
	observedSelectableActionTypes.insert(scenarioMatrixActionTypes.begin(), scenarioMatrixActionTypes.end());
	observedSelectableActionTypes.insert(specialActionTypes.begin(), specialActionTypes.end());
	observedSelectableActionTypes.insert(siegeActionTypes.begin(), siegeActionTypes.end());
	if(observedSelectableActionTypes != selectableActionTypes)
	{
		std::cerr << "selectable-action-coverage observed=";
		for(const auto type : observedSelectableActionTypes)
			std::cerr << static_cast<int>(type) << ',';
		std::cerr << " expected=";
		for(const auto type : selectableActionTypes)
			std::cerr << static_cast<int>(type) << ',';
		std::cerr << '\n';
		throw std::runtime_error("Pinned VCMI player action types are not all represented by a verified Gym candidate fixture");
	}
	const std::set<EActionType> automaticActionTypes = {EActionType::NO_ACTION, EActionType::BAD_MORALE};

	const auto resetStart = std::chrono::steady_clock::now();
	BattleGymEnvironment environment(runtimeFactory, 0x175);
	const auto resetElapsed = std::chrono::steady_clock::now() - resetStart;
	verifyBattleContextObservation(environment);
	verifyHeroSpellObservationMatchesNativeCatalog(environment);
	auto * gameState = &environment.runtime().gameState();
	auto & gameHandler = environment.runtime().gameHandler();
	const auto battleID = environment.runtime().battleID();
	auto * battle = gameState->getBattle(battleID);
	if (!battle)
		throw std::runtime_error("VCMI did not retain the started battle");
	const size_t spellRangeReferenceChecks = verifySpellRangeMatchesPinnedReference(*battle, library);
	BattleGymSession & gym = environment.session();
	const auto hashBeforeObservation = gym.stateHash();
	const auto initialObservation = gym.observation();
	if(!initialObservation.battleEffectiveBonuses.empty()
		|| std::any_of(initialObservation.armyEffectiveBonuses.begin(), initialObservation.armyEffectiveBonuses.end(),
			[](const auto & bonuses) { return !bonuses.empty(); })
		|| std::any_of(initialObservation.heroEffectiveBonuses.begin(), initialObservation.heroEffectiveBonuses.end(),
			[](const auto & bonuses) { return !bonuses.empty(); })
		|| std::any_of(initialObservation.units.begin(), initialObservation.units.end(), [](const auto & unit)
			{ return !unit.effectiveBonuses.empty() || !unit.activeSpellEffects.empty(); }))
		throw std::runtime_error("Default BattleGymSession observation retained optional bonus details");
	if(gym.stateHash() != hashBeforeObservation)
		throw std::runtime_error("BattleGym observation mutated native VCMI battle state");
	const auto losslessObservation = gym.observation(true, false, true);
	if(gym.stateHash() != hashBeforeObservation)
		throw std::runtime_error("Lossless bonus observation mutated native VCMI battle state");
	verifyEffectiveBonusPayload(losslessObservation.battleEffectiveBonusSerialized, *battle,
		losslessObservation.battleEffectiveBonuses);
	for(size_t side = 0; side < losslessObservation.armyEffectiveBonuses.size(); ++side)
	{
		const auto * army = battle->getSideArmy(static_cast<BattleSide>(side));
		if(army)
			verifyEffectiveBonusPayload(losslessObservation.armyEffectiveBonusSerialized[side], *army,
				losslessObservation.armyEffectiveBonuses[side]);
		else if(!losslessObservation.armyEffectiveBonuses[side].empty())
			throw std::runtime_error("Observation contains army bonuses for a missing native army");
	}
	for(size_t side = 0; side < losslessObservation.heroEffectiveBonuses.size(); ++side)
		if(losslessObservation.heroIds[side] >= 0)
			verifyEffectiveBonusPayload(losslessObservation.heroEffectiveBonusSerialized[side],
				*battle->getSideHero(static_cast<BattleSide>(side)), losslessObservation.heroEffectiveBonuses[side]);
	for(const auto & unit : losslessObservation.units)
	{
		const auto found = std::find_if(battle->stacks.begin(), battle->stacks.end(), [&](const auto & stack)
		{
			return stack->unitId() == unit.id;
		});
		if(found == battle->stacks.end())
			throw std::runtime_error("Effective bonus payload audit could not find its native stack");
		verifyEffectiveBonusPayload(unit.effectiveBonusSerialized, **found, unit.effectiveBonuses);
	}
	verifyBonusSourceGraphRoundTrip(losslessObservation.battleSourceBonusGraphSerialized, *battle);
	for(size_t side = 0; side < losslessObservation.armySourceBonusGraphSerialized.size(); ++side)
		if(const auto * army = battle->getSideArmy(static_cast<BattleSide>(side)))
			verifyBonusSourceGraphRoundTrip(losslessObservation.armySourceBonusGraphSerialized[side], *army);
	for(size_t side = 0; side < losslessObservation.heroSourceBonusGraphSerialized.size(); ++side)
		if(const auto * hero = battle->getSideHero(static_cast<BattleSide>(side)))
			verifyBonusSourceGraphRoundTrip(losslessObservation.heroSourceBonusGraphSerialized[side], *hero);
	for(const auto & unit : losslessObservation.units)
	{
		const auto found = std::find_if(battle->stacks.begin(), battle->stacks.end(), [&](const auto & stack)
		{
			return stack->unitId() == unit.id;
		});
		if(found == battle->stacks.end())
			throw std::runtime_error("Bonus source graph audit could not find an observed battle stack");
		verifyBonusSourceGraphRoundTrip(unit.sourceBonusGraphSerialized, **found);
	}
	const auto bonusGraphSnapshot = gym.snapshot();
	gym.restore(bonusGraphSnapshot);
	battle = gameState->getBattle(battleID);
	const auto restoredBonusObservation = gym.observation(true, false, true);
	const bool bonusGraphSnapshotVerified = battle && gym.stateHash() == hashBeforeObservation
		&& sameBonusSourceGraphs(losslessObservation, restoredBonusObservation);
	if(!bonusGraphSnapshotVerified)
		throw std::runtime_error("Battle snapshot restore changed the raw bonus source graph");
	const auto initialActions = gym.legalActions();
	const auto initialActionBytes = serializeBattleActions(initialActions);
	if(initialObservation.units.size() != battle->stacks.size() || initialActions.empty())
		throw std::runtime_error("BattleGymSession returned an incomplete initial state or action list");
	verifyUnitObservationMatchesNative(environment);
	const auto * initialActive = battle->battleActiveUnit();
	const auto defendAction = std::find_if(initialActions.begin(), initialActions.end(), [initialActive](const BattleAction & action)
	{
		return action.actionType == EActionType::DEFEND && action.stackNumber == initialActive->unitId();
	});
	if(defendAction == initialActions.end())
		throw std::runtime_error("BattleGymSession omitted the active unit's native DEFEND action");
	const auto initialHash = gym.stateHash();
	const BattleAction cachedDefendAction = *defendAction;
	const auto invalidRetreatHash = gym.stateHash();
	const BattleAction wrongSideRetreat = BattleAction::makeRetreat(battle->otherSide(cachedDefendAction.side));
	if(gym.step(wrongSideRetreat).accepted || gym.stateHash() != invalidRetreatHash)
		throw std::runtime_error("BattleGymSession accepted a RETREAT action outside the active side's legal candidates");
	bool cloneRangedReplay = false;

	// clone() creates an independent official VCMI runtime then restores the
	// source snapshot into it, preserving native actions and random streams.
	auto cloneEnvironment = environment.clone();
	auto & cloneGym = cloneEnvironment->session();
	auto & cloneRuntime = cloneEnvironment->runtime();
	auto & cloneGameHandler = cloneRuntime.gameHandler();
	const auto cloneBattleID = cloneRuntime.battleID();
	if(cloneBattleID != battleID)
		throw std::runtime_error("Deterministic fixture allocated a different battle ID in its clone");
	cloneEnvironment->restore(environment.snapshot(true));
	const auto cloneInitialActions = cloneGym.legalActions();
	if(cloneGym.stateHash() != initialHash || serializeBattleActions(cloneInitialActions) != initialActionBytes)
		throw std::runtime_error("Restoring a snapshot into an independent VCMI game state changed its state or actions");
	bool forwardStepParityVerified = false;
	{
		auto forwardEnvironment = environment.clone();
		const auto root = environment.snapshot();
		const auto reversible = environment.step(cachedDefendAction);
		const auto forward = forwardEnvironment->stepForward(cachedDefendAction);
		if(!reversible.accepted || !forward.accepted || reversible.terminated != forward.terminated
			|| reversible.truncated != forward.truncated || reversible.reward != forward.reward
			|| reversible.winner != forward.winner || reversible.currentPlayer != forward.currentPlayer
			|| environment.stateHash() != forwardEnvironment->stateHash())
			throw std::runtime_error("Forward-only VCMI step diverged from the rollback-recording step");
		if(forwardEnvironment->undo())
			throw std::runtime_error("Forward-only step unexpectedly retained an implicit undo frame");
		auto invalidAction = cachedDefendAction;
		invalidAction.stackNumber += 100000;
		const auto forwardChildHash = forwardEnvironment->stateHash();
		if(forwardEnvironment->stepForward(invalidAction).accepted
			|| forwardEnvironment->stateHash() != forwardChildHash)
			throw std::runtime_error("Forward-only step mutated state for an action outside the candidate list");
		if(!environment.undo() || environment.stateHash() != initialHash)
			throw std::runtime_error("Rollback-recording parity branch failed to undo to its parent");
		forwardEnvironment->restore(root);
		if(forwardEnvironment->stateHash() != initialHash)
			throw std::runtime_error("Caller-owned snapshot failed to restore a forward-only parity branch");
		forwardStepParityVerified = true;
	}
	BattleGymScenarioConfig incompatibleScenario = defaultScenario;
	incompatibleScenario.attacker.army[0].creatureId = 72;
	BattleGymEnvironment incompatibleEnvironment(runtimeFactory, incompatibleScenario, 0x175);
	const auto incompatibleParentHash = incompatibleEnvironment.stateHash();
	bool incompatibleSnapshotRejected = false;
	try
	{
		incompatibleEnvironment.restore(environment.snapshot());
	}
	catch(const std::invalid_argument &)
	{
		incompatibleSnapshotRejected = true;
	}
	if(!incompatibleSnapshotRejected || incompatibleEnvironment.stateHash() != incompatibleParentHash)
		throw std::runtime_error("Restoring a snapshot into a different scenario was not rejected atomically");
	const auto malformedSnapshotParentHash = gym.stateHash();
	for(const bool appendTrailingByte : {false, true})
	{
		auto malformedSnapshot = gym.snapshot();
		if(appendTrailingByte)
			malformedSnapshot.randomizerData.push_back(std::byte{0x7f});
		else if(!malformedSnapshot.randomizerData.empty())
			malformedSnapshot.randomizerData.pop_back();
		else
			throw std::runtime_error("Handler RNG snapshot unexpectedly has an empty payload");
		bool malformedSnapshotRejected = false;
		try
		{
			gym.restore(malformedSnapshot);
		}
		catch(const std::exception &)
		{
			malformedSnapshotRejected = true;
		}
		if(!malformedSnapshotRejected || gym.stateHash() != malformedSnapshotParentHash)
			throw std::runtime_error("Malformed handler RNG snapshot was not rejected before changing the battle");
	}
	const auto sourceDefendResult = gym.step(cachedDefendAction);
	const auto cloneDefendResult = cloneGym.step(cachedDefendAction);
	if(!sourceDefendResult.accepted || !cloneDefendResult.accepted
		|| sourceDefendResult.terminated || sourceDefendResult.truncated || sourceDefendResult.reward != 0.0
		|| cloneDefendResult.reward != sourceDefendResult.reward)
		throw std::runtime_error("Independent VCMI battle clones rejected the same native action");
	if(gym.stateHash() != cloneGym.stateHash())
		throw std::runtime_error("Independent VCMI battle clones produced different native transition states");
	if(!gym.undo() || !cloneGym.undo() || gym.stateHash() != initialHash || cloneGym.stateHash() != initialHash)
		throw std::runtime_error("Independent VCMI battle clones failed to undo to the shared parent state");
	for(size_t actionIndex = 0; actionIndex < initialActions.size(); ++actionIndex)
	{
		if(!gym.step(actionIndex).accepted)
			throw std::runtime_error("BattleGymSession exposed a rejected native action at index " + std::to_string(actionIndex));
		if(!gym.undo() || gym.stateHash() != initialHash
			|| serializeBattleActions(gym.legalActionsView()) != initialActionBytes)
			throw std::runtime_error("BattleGymSession action/undo failed to reproduce its parent state");
	}
	gym.reset();
	if(gym.stateHash() != initialHash)
		throw std::runtime_error("BattleGymSession reset did not reproduce its episode start");
	constexpr int gymSamples = 500;
	const auto legalActionsStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymSamples; ++i)
		if(environment.legalActions().size() != initialActions.size())
			throw std::runtime_error("BattleGymSession legal actions changed without a state transition");
	const auto legalActionsElapsed = std::chrono::steady_clock::now() - legalActionsStart;
	const auto observationStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymSamples; ++i)
		(void)environment.observation();
	const auto observationElapsed = std::chrono::steady_clock::now() - observationStart;
	const uint64_t stateHashForTiming = environment.stateHash();
	const auto stateHashStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymSamples; ++i)
		if(environment.stateHash() != stateHashForTiming)
			throw std::runtime_error("Repeated state hashing changed or misidentified the live battle state");
	const auto stateHashElapsed = std::chrono::steady_clock::now() - stateHashStart;
	BattleSnapshot snapshotForTiming;
	const auto sessionSnapshotStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymSamples; ++i)
		snapshotForTiming = environment.snapshot();
	const auto sessionSnapshotElapsed = std::chrono::steady_clock::now() - sessionSnapshotStart;
	const uint64_t snapshotFingerprintForTiming = snapshotForTiming.fingerprint();
	const auto fingerprintStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymSamples; ++i)
		if(snapshotForTiming.fingerprint() != snapshotFingerprintForTiming)
			throw std::runtime_error("Repeated snapshot fingerprint changed for an immutable snapshot");
	const auto fingerprintElapsed = std::chrono::steady_clock::now() - fingerprintStart;
	if(environment.stateHash() != stateHashForTiming)
		throw std::runtime_error("Snapshot/hash profiling mutated the live battle state");
	const auto fullObservation = environment.observation(false, false, true);
	verifyCachedBonusObservationMatchesNative(environment);
	const auto leanObservation = environment.observation(false, false, false);
	if(fullObservation.units.size() != leanObservation.units.size()
		|| fullObservation.currentSide != leanObservation.currentSide
		|| fullObservation.currentPlayer != leanObservation.currentPlayer
		|| fullObservation.activeStackId != leanObservation.activeStackId
		|| fullObservation.wallStates != leanObservation.wallStates
		|| fullObservation.playerResources != leanObservation.playerResources
		|| !leanObservation.battleEffectiveBonuses.empty()
		|| std::any_of(leanObservation.armyEffectiveBonuses.begin(), leanObservation.armyEffectiveBonuses.end(),
			[](const auto & bonuses) { return !bonuses.empty(); })
		|| std::any_of(leanObservation.heroEffectiveBonuses.begin(), leanObservation.heroEffectiveBonuses.end(),
			[](const auto & bonuses) { return !bonuses.empty(); }))
		throw std::runtime_error("Lean observation changed battle state features or retained omitted bonus details");
	for(size_t unitIndex = 0; unitIndex < fullObservation.units.size(); ++unitIndex)
	{
		const auto & fullUnit = fullObservation.units[unitIndex];
		const auto & leanUnit = leanObservation.units[unitIndex];
		if(fullUnit.id != leanUnit.id || fullUnit.creatureId != leanUnit.creatureId
			|| fullUnit.position != leanUnit.position || fullUnit.count != leanUnit.count
			|| fullUnit.firstHP != leanUnit.firstHP || fullUnit.totalHealth != leanUnit.totalHealth
			|| fullUnit.speed != leanUnit.speed || fullUnit.attack != leanUnit.attack
			|| fullUnit.defense != leanUnit.defense || fullUnit.capabilities != leanUnit.capabilities
			|| fullUnit.runtimeFlags != leanUnit.runtimeFlags
			|| fullUnit.combatStats != leanUnit.combatStats || fullUnit.runtimeCounters != leanUnit.runtimeCounters
			|| fullUnit.activeSpells != leanUnit.activeSpells
			|| fullUnit.activeSpellEffectStats != leanUnit.activeSpellEffectStats
			|| !leanUnit.activeSpellEffects.empty()
			|| !leanUnit.effectiveBonuses.empty())
			throw std::runtime_error("Lean observation changed native unit features or retained omitted bonus details");
	}
	std::chrono::steady_clock::duration leanObservationElapsed{};
	for(int i = 0; i < gymSamples; ++i)
	{
		const auto start = std::chrono::steady_clock::now();
		(void)environment.observation(false, false, false);
		leanObservationElapsed += std::chrono::steady_clock::now() - start;
	}
	constexpr int losslessObservationSamples = 100;
	std::chrono::steady_clock::duration losslessObservationElapsed{};
	BattleGymObservation losslessObservationForTiming;
	for(int i = 0; i < losslessObservationSamples; ++i)
	{
		const auto start = std::chrono::steady_clock::now();
		losslessObservationForTiming = environment.observation(true, false, true);
		losslessObservationElapsed += std::chrono::steady_clock::now() - start;
	}
	size_t losslessObservationPayloadBytes = losslessObservationForTiming.battleEffectiveBonusSerialized.size()
		+ losslessObservationForTiming.battleSourceBonusGraphSerialized.size();
	for(size_t side = 0; side < 2; ++side)
		losslessObservationPayloadBytes += losslessObservationForTiming.armyEffectiveBonusSerialized[side].size()
			+ losslessObservationForTiming.armySourceBonusGraphSerialized[side].size()
			+ losslessObservationForTiming.heroEffectiveBonusSerialized[side].size()
			+ losslessObservationForTiming.heroSourceBonusGraphSerialized[side].size();
	for(const auto & unit : losslessObservationForTiming.units)
		losslessObservationPayloadBytes += unit.effectiveBonusSerialized.size() + unit.sourceBonusGraphSerialized.size();
	constexpr int sharedLosslessObservationSamples = 100;
	std::chrono::steady_clock::duration sharedLosslessObservationElapsed{};
	BattleGymObservation sharedLosslessObservationForTiming;
	for(int i = 0; i < sharedLosslessObservationSamples; ++i)
	{
		const auto start = std::chrono::steady_clock::now();
		sharedLosslessObservationForTiming = environment.observation(true, false, true, true);
		sharedLosslessObservationElapsed += std::chrono::steady_clock::now() - start;
	}
	size_t sharedLosslessObservationPayloadBytes =
		sharedLosslessObservationForTiming.battleEffectiveBonusSerialized.size()
		+ sharedLosslessObservationForTiming.bonusSourceGraphBundleSerialized.size();
	for(size_t side = 0; side < 2; ++side)
		sharedLosslessObservationPayloadBytes += sharedLosslessObservationForTiming.armyEffectiveBonusSerialized[side].size()
			+ sharedLosslessObservationForTiming.heroEffectiveBonusSerialized[side].size();
	for(const auto & unit : sharedLosslessObservationForTiming.units)
		sharedLosslessObservationPayloadBytes += unit.effectiveBonusSerialized.size();
	const auto * bonusGraphBattle = gameState->getBattle(battleID);
	if(!bonusGraphBattle)
		throw std::runtime_error("Bonus graph bundle benchmark lost its native battle");
	std::vector<const CBonusSystemNode *> bonusGraphRoots{bonusGraphBattle};
	for(const auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		bonusGraphRoots.push_back(bonusGraphBattle->getSideArmy(side));
		bonusGraphRoots.push_back(bonusGraphBattle->getSideHero(side));
	}
	for(const auto & stack : bonusGraphBattle->stacks)
		bonusGraphRoots.push_back(stack.get());
	size_t standaloneBonusGraphBytes = losslessObservationForTiming.battleSourceBonusGraphSerialized.size();
	for(size_t side = 0; side < 2; ++side)
		standaloneBonusGraphBytes += losslessObservationForTiming.armySourceBonusGraphSerialized[side].size()
			+ losslessObservationForTiming.heroSourceBonusGraphSerialized[side].size();
	for(const auto & unit : losslessObservationForTiming.units)
		standaloneBonusGraphBytes += unit.sourceBonusGraphSerialized.size();
	constexpr int bonusGraphBundleSamples = 100;
	std::chrono::steady_clock::duration standaloneBonusGraphElapsed{};
	std::chrono::steady_clock::duration bundledBonusGraphElapsed{};
	std::vector<uint8_t> bundledBonusGraphPayload;
	for(int sample = 0; sample < bonusGraphBundleSamples; ++sample)
	{
		auto start = std::chrono::steady_clock::now();
		for(const auto * root : bonusGraphRoots)
			if(root)
				(void)serializeBonusSourceGraphObservation(*root);
		standaloneBonusGraphElapsed += std::chrono::steady_clock::now() - start;
		start = std::chrono::steady_clock::now();
		bundledBonusGraphPayload = serializeBonusSourceGraphBundleObservation(bonusGraphRoots);
		bundledBonusGraphElapsed += std::chrono::steady_clock::now() - start;
	}
	verifyBonusSourceGraphBundleRoundTrip(bundledBonusGraphPayload, bonusGraphRoots);
	const auto sharedBonusObservation = environment.observation(false, false, true, true);
	const auto losslessSharedBonusObservation = environment.observation(true, false, true, true);
	if(sharedBonusObservation.bonusSourceGraphBundleSerialized != bundledBonusGraphPayload
		|| sharedBonusObservation.bonusSourceGraphRoots != losslessSharedBonusObservation.bonusSourceGraphRoots
		|| sharedBonusObservation.bonusSourceGraphBundleSerialized
			!= losslessSharedBonusObservation.bonusSourceGraphBundleSerialized
		|| !losslessSharedBonusObservation.battleSourceBonusGraphSerialized.empty()
		|| std::any_of(losslessSharedBonusObservation.armySourceBonusGraphSerialized.begin(),
			losslessSharedBonusObservation.armySourceBonusGraphSerialized.end(),
			[](const auto & payload) { return !payload.empty(); })
		|| std::any_of(losslessSharedBonusObservation.heroSourceBonusGraphSerialized.begin(),
			losslessSharedBonusObservation.heroSourceBonusGraphSerialized.end(),
			[](const auto & payload) { return !payload.empty(); })
		|| std::any_of(losslessSharedBonusObservation.units.begin(), losslessSharedBonusObservation.units.end(),
			[](const auto & unit) { return !unit.sourceBonusGraphSerialized.empty(); }))
		throw std::runtime_error("Public shared bonus observation did not select the deduplicated graph payload");
	constexpr int gymBranchSamples = 500;
	const auto branchStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymBranchSamples; ++i)
	{
		if(!environment.step(static_cast<size_t>(i) % initialActions.size()).accepted || !environment.undo())
			throw std::runtime_error("BattleGymSession step/undo benchmark encountered an invalid branch");
	}
	const auto branchElapsed = std::chrono::steady_clock::now() - branchStart;
	if(environment.stateHash() != initialHash)
		throw std::runtime_error("BattleGymSession step/undo benchmark changed its parent state");
	if(serializeBattleActions(environment.session().legalActionsView()) != initialActionBytes)
		throw std::runtime_error("BattleGymSession step/undo failed to restore its cached parent action list");
	std::chrono::steady_clock::duration cachedIndexStepElapsed{};
	for(int i = 0; i < gymBranchSamples; ++i)
	{
		if(environment.legalActions().size() != initialActions.size())
			throw std::runtime_error("BattleGymSession cached-index benchmark lost its parent legal actions");
		const auto stepStart = std::chrono::steady_clock::now();
		const auto result = environment.step(static_cast<size_t>(i) % initialActions.size());
		cachedIndexStepElapsed += std::chrono::steady_clock::now() - stepStart;
		if(!result.accepted || !environment.undo())
			throw std::runtime_error("BattleGymSession cached-index benchmark encountered an invalid branch");
	}
	if(environment.stateHash() != initialHash)
		throw std::runtime_error("BattleGymSession cached-index benchmark changed its parent state");
	if(serializeBattleActions(environment.session().legalActionsView()) != initialActionBytes)
		throw std::runtime_error("BattleGymSession indexed undo failed to restore its cached parent action list");
	const auto nativeBranchStart = std::chrono::steady_clock::now();
	for(int i = 0; i < gymBranchSamples; ++i)
	{
		const auto & action = initialActions[static_cast<size_t>(i) % initialActions.size()];
		if(!environment.step(action).accepted || !environment.undo())
			throw std::runtime_error("BattleGymSession native-action branch benchmark encountered an invalid branch");
	}
	const auto nativeBranchElapsed = std::chrono::steady_clock::now() - nativeBranchStart;
	if(environment.stateHash() != initialHash)
		throw std::runtime_error("BattleGymSession native-action benchmark changed its parent state");
	if(serializeBattleActions(environment.session().legalActionsView()) != initialActionBytes)
		throw std::runtime_error("BattleGymSession native-action undo failed to restore its cached parent action list");
	BattleGymScenarioConfig movementScenario = defaultScenario;
	movementScenario.attacker.hero.included = false;
	movementScenario.defender.hero.included = false;
	movementScenario.attacker.hero.tacticsSkill = 0;
	movementScenario.defender.hero.tacticsSkill = 0;
	BattleGymEnvironment movementProbe(runtimeFactory, movementScenario, 0x5175);
	auto * movementBattle = movementProbe.runtime().gameState().getBattle(movementProbe.runtime().battleID());
	if(!movementBattle || movementBattle->battleGetTacticDist() > 0)
		throw std::runtime_error("Bounded reachability timing fixture requires a normal-phase battle");
	const auto movementPerspective = movementBattle->battleGetMySide();
	BattleHexArray movementStopperHexes;
	for(const auto & obstacle : movementBattle->battleGetAllObstacles(movementPerspective))
	{
		if(!movementBattle->battleIsObstacleVisibleForSide(*obstacle, movementPerspective))
			continue;
		for(const auto & hex : obstacle->getStoppingTile())
		{
			if(hex == BattleHex::GATE_BRIDGE && obstacle->obstacleType == CObstacleInstance::MOAT
				&& (movementBattle->battleGetGateState() == EGateState::OPENED
					|| movementBattle->battleGetGateState() == EGateState::DESTROYED))
				continue;
			movementStopperHexes.insert(hex);
		}
	}
	constexpr int movementReachabilitySamplesPerStack = 250;
	int movementReachabilityStacks = 0;
	int movementReachabilitySamples = 0;
	std::chrono::steady_clock::duration fullMovementReachabilityElapsed{};
	std::chrono::steady_clock::duration boundedMovementReachabilityElapsed{};
	std::chrono::steady_clock::duration movementParametersElapsed{};
	std::chrono::steady_clock::duration movementReachabilityCoreElapsed{};
	std::chrono::steady_clock::duration movementHexEnumerationElapsed{};
	std::chrono::steady_clock::duration movementAccessibilityElapsed{};
	for(const auto & movementStack : movementBattle->stacks)
	{
		if(!movementStack->alive() || !movementStack->getPosition().isValid()
			|| movementStack->hasBonusOfType(BonusType::FLYING))
			continue;
		++movementReachabilityStacks;
		for(int sample = 0; sample < movementReachabilitySamplesPerStack; ++sample)
		{
			BattleHexArray full;
			BattleHexArray bounded;
			if(sample % 2 == 0)
			{
				auto start = std::chrono::steady_clock::now();
				full = movementBattle->battleGetAvailableHexes(movementStack.get(), false);
				fullMovementReachabilityElapsed += std::chrono::steady_clock::now() - start;
				start = std::chrono::steady_clock::now();
				bounded = movementBattle->battleGetAvailableHexesForMovement(movementStack.get());
				boundedMovementReachabilityElapsed += std::chrono::steady_clock::now() - start;
			}
			else
			{
				auto start = std::chrono::steady_clock::now();
				bounded = movementBattle->battleGetAvailableHexesForMovement(movementStack.get());
				boundedMovementReachabilityElapsed += std::chrono::steady_clock::now() - start;
				start = std::chrono::steady_clock::now();
				full = movementBattle->battleGetAvailableHexes(movementStack.get(), false);
				fullMovementReachabilityElapsed += std::chrono::steady_clock::now() - start;
			}
			const auto accessibilityStart = std::chrono::steady_clock::now();
			const auto accessibility = movementBattle->getAccessibility(movementStack.get());
			movementAccessibilityElapsed += std::chrono::steady_clock::now() - accessibilityStart;
			(void)accessibility;
			auto start = std::chrono::steady_clock::now();
			ReachabilityInfo::Parameters movementParams(movementStack.get(), movementStack->getPosition());
			const auto perspective = movementBattle->battleGetMySide();
			if(perspective != BattleSide::ALL_KNOWING && perspective != movementStack->unitSide())
				movementParams.perspective = perspective;
			movementParametersElapsed += std::chrono::steady_clock::now() - start;
			start = std::chrono::steady_clock::now();
			const auto reachability = movementBattle->getReachability(movementParams, movementStack->getMovementRange(0));
			movementReachabilityCoreElapsed += std::chrono::steady_clock::now() - start;
			start = std::chrono::steady_clock::now();
			const auto componentResult = movementBattle->battleGetAvailableHexes(reachability, movementStack.get(), false);
			movementHexEnumerationElapsed += std::chrono::steady_clock::now() - start;
			if(full.size() != bounded.size() || !std::equal(full.begin(), full.end(), bounded.begin()))
				throw std::runtime_error("Repeated bounded movement result differs from official VCMI reachability");
			if(componentResult.size() != bounded.size()
				|| !std::equal(componentResult.begin(), componentResult.end(), bounded.begin()))
				throw std::runtime_error("Split native movement reachability differs from available-hex wrapper");
			++movementReachabilitySamples;
		}
	}
	if(movementReachabilityStacks == 0)
		throw std::runtime_error("Bounded reachability timing fixture has no grounded units");
	// Separate warm same-state reads from observations made after each search
	// action. This shows how much of the lean observation cost is bonus-cache
	// miss work caused by state changes, without changing the battle state.
	constexpr int repeatedObservationSamples = 2000;
	const auto repeatedObservationProfileStart = battleGymObservationProfile;
	const auto repeatedObservationStart = std::chrono::steady_clock::now();
	for(int sample = 0; sample < repeatedObservationSamples; ++sample)
		(void)environment.observation(false, false, false);
	const auto repeatedObservationElapsed = std::chrono::steady_clock::now() - repeatedObservationStart;
	const auto repeatedObservationProfile = battleGymObservationProfile - repeatedObservationProfileStart;
	constexpr int searchRollouts = 32;
	constexpr int searchMaxDepth = 16;
	const auto baseSearchMetrics = benchmarkSearchTraversal(environment, searchRollouts, searchMaxDepth, 0xA175);
	const auto fullObservationProfileStart = battleGymObservationProfile;
	const auto fullForwardTransitionProfileStart = battleGymForwardTransitionProfile;
	const auto fullPackApplyProfileStart = battleGymPackApplyProfile;
	const auto uncachedRootForwardSearchMetrics = benchmarkForwardSearchTraversal(environment, searchRollouts,
		searchMaxDepth, 0xA175, false, true);
	const auto forwardSearchMetrics = benchmarkForwardSearchTraversal(environment, searchRollouts,
		searchMaxDepth, 0xA175, true, true);
	if(uncachedRootForwardSearchMetrics.nodes != forwardSearchMetrics.nodes
		|| uncachedRootForwardSearchMetrics.candidates != forwardSearchMetrics.candidates
		|| serializeBattleActions(uncachedRootForwardSearchMetrics.actionTrace)
			!= serializeBattleActions(forwardSearchMetrics.actionTrace))
		throw std::runtime_error("Cached root action snapshots changed the native rollout action trace");
	const auto fullObservationProfile = battleGymObservationProfile - fullObservationProfileStart;
	const auto fullForwardTransitionProfile = battleGymForwardTransitionProfile - fullForwardTransitionProfileStart;
	const auto fullPackApplyProfile = battleGymPackApplyProfile - fullPackApplyProfileStart;
	const auto leanObservationProfileStart = battleGymObservationProfile;
	const auto leanForwardTransitionProfileStart = battleGymForwardTransitionProfile;
	const auto leanPackApplyProfileStart = battleGymPackApplyProfile;
	const auto uncachedRootLeanForwardSearchMetrics = benchmarkForwardSearchTraversal(environment, searchRollouts,
		searchMaxDepth, 0xA175, false, false);
	const auto legalActionProfileStart = battleGymLegalActionProfile;
	const auto leanForwardSearchMetrics = benchmarkForwardSearchTraversal(environment, searchRollouts,
		searchMaxDepth, 0xA175, true, false);
	const auto leanForwardLegalActionProfile = battleGymLegalActionProfile - legalActionProfileStart;
	if(uncachedRootLeanForwardSearchMetrics.nodes != leanForwardSearchMetrics.nodes
		|| uncachedRootLeanForwardSearchMetrics.candidates != leanForwardSearchMetrics.candidates
		|| serializeBattleActions(uncachedRootLeanForwardSearchMetrics.actionTrace)
			!= serializeBattleActions(leanForwardSearchMetrics.actionTrace))
		throw std::runtime_error("Cached lean root snapshots changed the native rollout action trace");
	const auto leanObservationProfile = battleGymObservationProfile - leanObservationProfileStart;
	const auto leanForwardTransitionProfile = battleGymForwardTransitionProfile - leanForwardTransitionProfileStart;
	const auto leanPackApplyProfile = battleGymPackApplyProfile - leanPackApplyProfileStart;
	battle = gameState->getBattle(battleID); // snapshot restore replaces BattleInfo and its stack pointers
	const auto movementGeometryMetrics = benchmarkMovementGeometry(environment, 1000);
	const auto battleFinishedMetrics = benchmarkBattleFinished(environment, 1000);
	const auto turnOrderMetrics = benchmarkTurnOrder(environment, 1000);
	const auto turnOrderGetterMetrics = benchmarkTurnOrderGetters(environment, 1000);

	std::cout << "upstream=" << "6901839ae9760dfcd1d5ff2c4aa4ef6968fee752"
		<< " battle=" << battleID.getNum()
		<< " stacks=" << battle->stacks.size()
		<< " round=" << battle->battleGetRound()
		<< " content_load_ms=" << std::chrono::duration<double, std::milli>(contentLoadElapsed).count()
		<< " reset_ms=" << std::chrono::duration<double, std::milli>(resetElapsed).count()
		<< " tactics_actions=" << tacticsGymActions
		<< " tactics_step_undo=all_accepted_and_identical"
		<< " spell_obstacle_snapshot_flags=hash_restore_clone_verified"
		<< " environment_reset=identical"
		<< " bonus_source_snapshot=" << (bonusGraphSnapshotVerified ? "identical" : "missing")
		<< " vector_lanes=independent_and_undo_verified"
		<< " hero_artifact_snapshot=" << (heroArtifactSnapshotVerified ? "inventory_charge_restore_replay_identical" : "missing")
		<< " native_charged_artifact_spell=" << (nativeChargedArtifactSpellVerified ? "undo_replay_identical" : "no_native_catalog_fixture")
		<< " action_coverage_states=" << verifiedActionStates
		<< " scenario_matrix_scenarios=" << scenarioMatrixScenarios
		<< " scenario_matrix_states=" << scenarioMatrixStates
		<< " scenario_matrix_action_types=" << scenarioMatrixActionTypes.size()
		<< " ordinary_action_types=" << ordinaryActionTypes.size()
		<< " selectable_action_types=" << observedSelectableActionTypes.size()
		<< " automatic_action_types=" << automaticActionTypes.size()
		<< " special_return_strike=verified"
		<< " siege_action_types=" << siegeActionTypes.size()
		<< " siege_catapult_candidates=" << siegeActionCounts[EActionType::CATAPULT]
		<< " gym_actions=" << initialActions.size()
		<< " tactics_target_probes=" << tacticsTargetAudit.tried
		<< " tactics_native_accepted=" << tacticsTargetAudit.accepted
		<< " random_genie_target_probes=" << randomGenieTargetAudit.randomGenieProbes
		<< " random_genie_native_accepted=" << randomGenieTargetAudit.randomGenieAccepted
		<< " random_genie_snapshot_undo=identical"
		<< " gym_step_undo=all_accepted_and_identical"
		<< " cross_runtime_clone=identical"
		<< " cross_runtime_actions=identical"
		<< " incompatible_snapshot=preflight_rejected"
		<< " malformed_snapshot_rng=preflight_rejected"
		<< " dense_snapshot_pointer_guard=preflight_rejected"
		<< " forward_step_parity=" << (forwardStepParityVerified ? "identical" : "missing")
		<< " legal_action_cache_copy_us=" << std::chrono::duration<double, std::micro>(legalActionsElapsed).count() / gymSamples
		<< " observation_us=" << std::chrono::duration<double, std::micro>(observationElapsed).count() / gymSamples
		<< " state_hash_us=" << std::chrono::duration<double, std::micro>(stateHashElapsed).count() / gymSamples
		<< " session_snapshot_us=" << std::chrono::duration<double, std::micro>(sessionSnapshotElapsed).count() / gymSamples
		<< " snapshot_serialized_sections_bytes=" << snapshotForTiming.serializedSectionBytes()
		<< " snapshot_fingerprint_us=" << std::chrono::duration<double, std::micro>(fingerprintElapsed).count() / gymSamples
		<< " observation_lean_us=" << std::chrono::duration<double, std::micro>(leanObservationElapsed).count() / gymSamples
		<< " observation_lossless_us="
			<< std::chrono::duration<double, std::micro>(losslessObservationElapsed).count() / losslessObservationSamples
		<< " lossless_observation_payload_bytes=" << losslessObservationPayloadBytes
		<< " lossless_observation_samples=" << losslessObservationSamples
		<< " observation_shared_lossless_us=" << std::chrono::duration<double, std::micro>(
			sharedLosslessObservationElapsed).count() / sharedLosslessObservationSamples
		<< " shared_lossless_payload_bytes=" << sharedLosslessObservationPayloadBytes
		<< " shared_lossless_observation_samples=" << sharedLosslessObservationSamples
		<< " source_graph_standalone_us="
			<< std::chrono::duration<double, std::micro>(standaloneBonusGraphElapsed).count() / bonusGraphBundleSamples
		<< " source_graph_bundle_us="
			<< std::chrono::duration<double, std::micro>(bundledBonusGraphElapsed).count() / bonusGraphBundleSamples
		<< " source_graph_standalone_bytes=" << standaloneBonusGraphBytes
		<< " source_graph_bundle_bytes=" << bundledBonusGraphPayload.size()
		<< " source_graph_bundle_samples=" << bonusGraphBundleSamples
		<< " gym_step_undo_us=" << std::chrono::duration<double, std::micro>(branchElapsed).count() / gymBranchSamples
		<< " gym_indexed_step_cached_us=" << std::chrono::duration<double, std::micro>(cachedIndexStepElapsed).count() / gymBranchSamples
		<< " gym_native_step_undo_us=" << std::chrono::duration<double, std::micro>(nativeBranchElapsed).count() / gymBranchSamples
		<< '\n';
	std::cout << "movement_reachability_full_us="
		<< std::chrono::duration<double, std::micro>(fullMovementReachabilityElapsed).count() / movementReachabilitySamples
		<< " bounded_us="
		<< std::chrono::duration<double, std::micro>(boundedMovementReachabilityElapsed).count() / movementReachabilitySamples
		<< " parameters_us="
		<< std::chrono::duration<double, std::micro>(movementParametersElapsed).count() / movementReachabilitySamples
		<< " reachability_core_us="
		<< std::chrono::duration<double, std::micro>(movementReachabilityCoreElapsed).count() / movementReachabilitySamples
		<< " hex_enumeration_us="
		<< std::chrono::duration<double, std::micro>(movementHexEnumerationElapsed).count() / movementReachabilitySamples
		<< " accessibility_us="
		<< std::chrono::duration<double, std::micro>(movementAccessibilityElapsed).count() / movementReachabilitySamples
		<< " stopper_hexes=" << movementStopperHexes.size()
		<< " bounded_remainder_us="
		<< (std::chrono::duration<double, std::micro>(boundedMovementReachabilityElapsed).count()
			- std::chrono::duration<double, std::micro>(movementAccessibilityElapsed).count()) / movementReachabilitySamples
		<< " samples=" << movementReachabilitySamples << " stacks=" << movementReachabilityStacks
		<< " result=identical\n";
	printSearchTraversalMetrics("ordinary_14_stacks", searchRollouts, searchMaxDepth, baseSearchMetrics);
	printSearchTraversalMetrics("ordinary_14_stacks_forward_restore_uncached_root", searchRollouts, searchMaxDepth,
		uncachedRootForwardSearchMetrics);
	printSearchTraversalMetrics("ordinary_14_stacks_forward_restore_cached_root", searchRollouts, searchMaxDepth,
		forwardSearchMetrics);
	printSearchTraversalMetrics("ordinary_14_stacks_forward_lean_uncached_root", searchRollouts, searchMaxDepth,
		uncachedRootLeanForwardSearchMetrics);
	printSearchTraversalMetrics("ordinary_14_stacks_forward_lean_cached_root", searchRollouts, searchMaxDepth,
		leanForwardSearchMetrics);
	printLegalActionProfile("ordinary_14_stacks_forward_lean_cached_root", leanForwardLegalActionProfile);
	printObservationProfile("steady_state_lean", repeatedObservationProfile);
	std::cout << "steady_state_observation_samples=" << repeatedObservationSamples
		<< " steady_state_observation_us="
			<< std::chrono::duration<double, std::micro>(repeatedObservationElapsed).count() / repeatedObservationSamples
		<< '\n';
	printObservationProfile("forward_full", fullObservationProfile);
	printObservationProfile("forward_lean", leanObservationProfile);
	printForwardTransitionProfile("forward_full", fullForwardTransitionProfile);
	printForwardTransitionProfile("forward_lean", leanForwardTransitionProfile);
	printPackApplyProfile("forward_full", fullPackApplyProfile, fullForwardTransitionProfile.calls);
	printPackApplyProfile("forward_lean", leanPackApplyProfile, leanForwardTransitionProfile.calls);
	std::cout << "movement_geometry_profile=official_same_state samples=" << movementGeometryMetrics.samples
		<< " path_distance=" << movementGeometryMetrics.pathDistance
		<< " accessibility_us=" << std::chrono::duration<double, std::micro>(
			movementGeometryMetrics.accessibilityElapsed).count() / movementGeometryMetrics.samples
		<< " path_us=" << std::chrono::duration<double, std::micro>(movementGeometryMetrics.pathElapsed).count()
			/ movementGeometryMetrics.samples
		<< " battle_state=unchanged\n";
	std::cout << "battle_finished_profile=same_state samples=" << battleFinishedMetrics.samples
		<< " warm_us=" << std::chrono::duration<double, std::micro>(battleFinishedMetrics.cachedElapsed).count()
			/ battleFinishedMetrics.samples
		<< " after_bonus_tree_invalidation_us=" << std::chrono::duration<double, std::micro>(
			battleFinishedMetrics.invalidatedElapsed).count() / battleFinishedMetrics.samples
		<< " battle_state=unchanged\n";
	std::cout << "turn_order_profile=same_state samples=" << turnOrderMetrics.samples
		<< " warm_us=" << std::chrono::duration<double, std::micro>(turnOrderMetrics.cachedElapsed).count()
			/ turnOrderMetrics.samples
		<< " after_bonus_tree_invalidation_us=" << std::chrono::duration<double, std::micro>(
			turnOrderMetrics.invalidatedElapsed).count() / turnOrderMetrics.samples
		<< " next_unit_stable=true battle_state=unchanged\n";
	std::cout << "turn_order_getters_profile=same_state samples=" << turnOrderGetterMetrics.samples
		<< " stacks_per_sample=" << battle->stacks.size()
		<< " invalidated_batch_us_will_move_future="
			<< std::chrono::duration<double, std::micro>(turnOrderGetterMetrics.elapsed[0]).count() / turnOrderGetterMetrics.samples
		<< " invalidated_batch_us_will_move_now="
			<< std::chrono::duration<double, std::micro>(turnOrderGetterMetrics.elapsed[1]).count() / turnOrderGetterMetrics.samples
		<< " invalidated_batch_us_can_move_turn1="
			<< std::chrono::duration<double, std::micro>(turnOrderGetterMetrics.elapsed[2]).count() / turnOrderGetterMetrics.samples
		<< " invalidated_batch_us_queue_phase="
			<< std::chrono::duration<double, std::micro>(turnOrderGetterMetrics.elapsed[3]).count() / turnOrderGetterMetrics.samples
		<< " invalidated_batch_us_initiative="
			<< std::chrono::duration<double, std::micro>(turnOrderGetterMetrics.elapsed[4]).count() / turnOrderGetterMetrics.samples
		<< " checksums=" << turnOrderGetterMetrics.checksums[0] << "," << turnOrderGetterMetrics.checksums[1]
			<< "," << turnOrderGetterMetrics.checksums[2] << "," << turnOrderGetterMetrics.checksums[3]
			<< "," << turnOrderGetterMetrics.checksums[4]
		<< " battle_state=unchanged\n";
	std::cout << "special_action_types=";
	for(const auto type : specialActionTypes)
		std::cout << static_cast<int>(type) << ',';
	std::cout << " walk_and_cast_candidates=" << specialActionCounts[EActionType::WALK_AND_CAST] << '\n';
	std::cout << "scenario_matrix_target_audit_states=" << scenarioMatrixTargetAuditStates
		<< " movement_reachability_parity_states=" << movementReachabilityParityStates
		<< " action_target_oracle_states=" << targetAuditParentHashes.size()
		<< " target_audit_passes=" << targetAuditPasses
		<< " probes=" << targetAuditTotals.tried
		<< " native_accepted=" << targetAuditTotals.accepted
		<< " omitted=0 replay=identical\n";
	std::cout << "battle_finished_reference_checks=" << battleFinishedReferenceChecks << " result=identical\n";
	std::cout << "alternate_siege_town_faction=" << (alternateTownFactionVerified ? "native_setup_observation_clone_undo_verified" : "missing") << '\n';
	std::cout << "spell_effect_lifecycle=dispel_replay_"
		<< (dispelReplayVerified ? "identical" : "missing")
		<< " haste_counter_replay_"
		<< (hasteCounterReplayVerified ? "identical" : "missing")
		<< " refresh_replay_"
		<< (refreshVerified ? "identical" : "missing")
		<< " reverse_haste_counter_replay_"
		<< (reverseHasteCounterVerified ? "identical" : "missing")
		<< " fortune_misfortune_counter_replay_"
		<< (fortuneMisfortuneCounterVerified ? "identical" : "missing")
		<< " blessing_curse_bloodlust_weakness_mirth_sorrow_replay_"
		<< (blessingCounterPairsVerified ? "identical" : "missing")
		<< " berserk_hypnotize_counter_replay_"
		<< (berserkHypnotizeCounterVerified ? "identical" : "missing")
		<< " timed_expiration_replay_"
		<< (timedSpellExpirationVerified ? "identical" : "missing")
		<< " compact_spell_expiry_state_"
		<< (compactSpellExpiryStateVerified ? "distinguishes_equal_action_states" : "missing") << '\n';
	std::cout << "catalog_hero_spells=" << catalogHeroSpellCount
		<< " spells_with_targets=" << catalogHeroSpellsWithTargets
		<< " native_legal_hero_spell_actions=" << catalogHeroSpellActionCount
		<< " legal_actions_us=" << catalogLegalActionsUs
		<< " target_steps=accepted_and_undo_identical\n";
	std::cout << "spell_range_reference_checks=" << spellRangeReferenceChecks
		<< " algorithm=official_1_7_5_all_combat_spell_levels_and_battlefield_centers"
		<< " result=identical\n";

	const auto simulationStart = std::chrono::steady_clock::now();
	int completedSteps = 0;
	for (; completedSteps < requestedSteps; ++completedSteps)
	{
		battle = gameState->getBattle(battleID);
		if (!battle)
			break;

		auto [player, action] = selectDefendAction(*battle);

		if (!gameHandler.battles->makePlayerBattleAction(battleID, player, action))
			throw std::runtime_error("VCMI rejected the deterministic spike action");

	}
	const auto elapsed = std::chrono::steady_clock::now() - simulationStart;
	const double seconds = std::chrono::duration<double>(elapsed).count();
	std::cout << "steps=" << completedSteps
		<< " seconds=" << seconds
		<< " steps_per_second=" << (seconds > 0 ? completedSteps / seconds : 0)
		<< '\n';

	battle = gameState->getBattle(battleID);
	if (!battle)
		throw std::runtime_error("Benchmark battle ended before snapshot measurements");
	// The timed loop above advances VCMI directly, outside BattleGymSession.
	// Reinstall that resulting state through the session so its cached action
	// list and undo history cannot outlive the externally mutated decision.
	gym.restore(gym.snapshot());
	cloneGym.restore(gym.snapshot());
	// Restore replaces BattleInfo and its stack objects; reacquire the pointer
	// before selecting the ranged replay branch below.
	battle = gameState->getBattle(battleID);
	if(!battle)
		throw std::runtime_error("Battle disappeared while synchronizing the Gym snapshot before ranged replay");
	if(cloneGym.stateHash() != gym.stateHash()
		|| serializeBattleActions(cloneGym.legalActions()) != serializeBattleActions(gym.legalActions()))
		throw std::runtime_error("Could not synchronize independent battle clone at the ranged replay point");
	PlayerColor rangedPlayer;
	BattleAction rangedAction;
	for (int attempts = 0; attempts < 100 && !selectRangedAttack(*battle, rangedPlayer, rangedAction); ++attempts)
	{
		auto [player, action] = selectDefendAction(*battle);
		if (!gameHandler.battles->makePlayerBattleAction(battleID, player, action)
			|| !cloneGameHandler.battles->makePlayerBattleAction(cloneBattleID, player, action))
			throw std::runtime_error("VCMI rejected a setup action while locating a ranged turn");
		battle = gameState->getBattle(battleID);
		if (!battle)
			throw std::runtime_error("Battle ended while locating a ranged turn");
		if(gym.stateHash() != cloneGym.stateHash())
			throw std::runtime_error("Independent VCMI clones diverged while advancing to a ranged decision");
	}
	if (!selectRangedAttack(*battle, rangedPlayer, rangedAction))
		throw std::runtime_error("The official fixture did not produce a legal ranged attack for snapshot replay");
	gym.restore(gym.snapshot());
	cloneGym.restore(cloneGym.snapshot());
	battle = gameState->getBattle(battleID);
	if(!battle || !selectRangedAttack(*battle, rangedPlayer, rangedAction))
		throw std::runtime_error("Synchronizing Gym caches changed the native ranged decision");
	const auto rangedCandidates = gym.legalActions();
	const auto gymRangedAction = std::find_if(rangedCandidates.begin(), rangedCandidates.end(), [&](const BattleAction & candidate)
	{
		return candidate.actionType == EActionType::SHOOT && candidate.stackNumber == rangedAction.stackNumber
			&& candidate.target.size() == rangedAction.target.size()
			&& candidate.target.front().hexValue == rangedAction.target.front().hexValue;
	});
	if(gymRangedAction == rangedCandidates.end())
		throw std::runtime_error("Native ranged attack did not have a matching Gym target-hex candidate");
	rangedAction = *gymRangedAction;
	if(serializeBattleActions(rangedCandidates) != serializeBattleActions(cloneGym.legalActions()))
		throw std::runtime_error("Synchronized clone action lists differ before the ranged replay branch");
	cloneRangedReplay = true;
	const auto cloneRangedParentHash = gym.stateHash();
	const auto gymRangedResult = gym.step(rangedAction);
	const auto cloneRangedResult = cloneGym.step(rangedAction);
	if(!gymRangedResult.accepted || !cloneRangedResult.accepted)
		throw std::runtime_error("A restored battle clone rejected the same ranged action (source="
			+ std::to_string(gymRangedResult.accepted) + ", clone=" + std::to_string(cloneRangedResult.accepted)
			+ ", action=" + rangedAction.toString() + ")");
	if(gym.stateHash() != cloneGym.stateHash())
		throw std::runtime_error("Independent battle clones produced different RNG-dependent ranged transitions");
	if(!gym.undo() || !cloneGym.undo() || gym.stateHash() != cloneRangedParentHash || cloneGym.stateHash() != cloneRangedParentHash)
		throw std::runtime_error("Independent battle clones failed to undo their ranged transitions");
	battle = gameState->getBattle(battleID); // undo replaces BattleInfo and its stack pointers
	if(!battle)
		throw std::runtime_error("Battle disappeared after the cross-runtime ranged undo");
	const auto * snapshotActive = battle->battleActiveUnit();
	if(!snapshotActive)
		throw std::runtime_error("Snapshot fixture has no active unit for its terminal action branches");
	const BattleSide snapshotActionSide = snapshotActive->unitSide();
	const PlayerColor snapshotActionPlayer = battle->sideToPlayer(snapshotActionSide);
	auto * surrenderPlayerState = gameState->getPlayerState(snapshotActionPlayer);
	const int surrenderCost = battle->battleGetSurrenderCost(snapshotActionPlayer);
	if (surrenderCost >= 0)
		surrenderPlayerState->resources[EGameResID::GOLD] = std::max(surrenderPlayerState->resources[EGameResID::GOLD], surrenderCost + 1);
	const int goldBeforeSurrender = surrenderPlayerState->resources[EGameResID::GOLD];
	const QueryID queryIDBeforeBoundaryAudit = gameHandler.QID;
	auto unsupportedQuery = std::make_shared<CGenericQuery>(&gameHandler, snapshotActionPlayer,
		[](std::optional<int32_t>) {});
	gameHandler.queries->addQuery(unsupportedQuery);
	bool unsupportedQueryRejected = false;
	try
	{
		(void)BattleSnapshot::capture(*battle, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	}
	catch(const std::runtime_error &)
	{
		unsupportedQueryRejected = true;
	}
	gameHandler.queries->removeQueryWithoutCallbacks(unsupportedQuery);
	gameHandler.QID = queryIDBeforeBoundaryAudit;
	if(!unsupportedQueryRejected)
		throw std::runtime_error("Battle snapshot accepted an unrelated live query");
	const BattleSnapshot parent = BattleSnapshot::capture(*battle, gameHandler, *gameHandler.randomizer,
		defaultScenarioFingerprint);
	const BattleSnapshot gymParent = gym.snapshot();
	const size_t spellObstacleCount = std::count_if(battle->obstacles.begin(), battle->obstacles.end(), [](const auto & obstacle)
	{
		return obstacle->obstacleType == CObstacleInstance::SPELL_CREATED || obstacle->obstacleType == CObstacleInstance::MOAT;
	});
	constexpr int snapshotSamples = 500;
	const auto snapshotCaptureStart = std::chrono::steady_clock::now();
	for (int i = 0; i < snapshotSamples; ++i)
		(void)BattleSnapshot::capture(*gameState->getBattle(battleID), gameHandler, *gameHandler.randomizer,
			defaultScenarioFingerprint);
	const auto snapshotCaptureElapsed = std::chrono::steady_clock::now() - snapshotCaptureStart;
	const auto snapshotRestoreStart = std::chrono::steady_clock::now();
	const auto snapshotRestoreProfileStart = battleGymSnapshotRestoreProfile;
	for (int i = 0; i < snapshotSamples; ++i)
		parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	const auto snapshotRestoreElapsed = std::chrono::steady_clock::now() - snapshotRestoreStart;
	const auto snapshotRestoreProfile = battleGymSnapshotRestoreProfile - snapshotRestoreProfileStart;
	const auto captureElapsed = snapshotCaptureElapsed / snapshotSamples;
	const auto restoreElapsed = snapshotRestoreElapsed / snapshotSamples;
	battle = gameState->getBattle(battleID);
	if (!gameHandler.battles->makePlayerBattleAction(battleID, rangedPlayer, rangedAction))
		throw std::runtime_error("VCMI rejected the snapshot ranged attack action");
	const BattleSnapshot firstBranch = BattleSnapshot::capture(*gameState->getBattle(battleID), gameHandler,
		*gameHandler.randomizer, defaultScenarioFingerprint);
	const size_t battlePayloadCommonBytes = std::min(parent.battleData.size(), firstBranch.battleData.size());
	size_t battlePayloadChangedSlots = std::max(parent.battleData.size(), firstBranch.battleData.size())
		- battlePayloadCommonBytes;
	for(size_t index = 0; index < battlePayloadCommonBytes; ++index)
		if(parent.battleData[index] != firstBranch.battleData[index])
			++battlePayloadChangedSlots;

	parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	if (BattleSnapshot::capture(*gameState->getBattle(battleID), gameHandler, *gameHandler.randomizer,
		defaultScenarioFingerprint).fingerprint() != parent.fingerprint())
		throw std::runtime_error("Restoring a battle snapshot did not reproduce its source state");

	if (!gameHandler.battles->makePlayerBattleAction(battleID, rangedPlayer, rangedAction))
		throw std::runtime_error("VCMI rejected the repeated snapshot ranged attack action");
	const BattleSnapshot repeatedBranch = BattleSnapshot::capture(*gameState->getBattle(battleID), gameHandler,
		*gameHandler.randomizer, defaultScenarioFingerprint);
	if (firstBranch.fingerprint() != repeatedBranch.fingerprint())
		throw std::runtime_error("Snapshot restore changed the repeated branch result");
	parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	if (hasBattleResult(gameHandler, battleID))
		throw std::runtime_error("Restoring the parent retained a terminal battle result");
	gym.restore(gymParent); // the raw snapshot restore above does not invalidate the session's cached actions

	battle = gameState->getBattle(battleID);
	const auto currentActions = gym.legalActions();
	const auto legalRetreat = std::find_if(currentActions.begin(), currentActions.end(), [](const BattleAction & action)
	{
		return action.actionType == EActionType::RETREAT;
	});
	const BattleSide retreatSide = legalRetreat == currentActions.end()
		? snapshotActionSide : legalRetreat->side;
	std::optional<uint64_t> gymRetreatTerminalHash;
	if(legalRetreat != currentActions.end())
	{
		const auto retreatResult = gym.step(*legalRetreat);
		if(!retreatResult.accepted || !retreatResult.terminated || retreatResult.truncated || retreatResult.reward != -1.0
			|| retreatResult.resultType != static_cast<int8_t>(EBattleResult::ESCAPE)
			|| retreatResult.casualties.size() != 2)
			throw std::runtime_error("Gym terminal retreat result mismatch (accepted="
				+ std::to_string(retreatResult.accepted) + ", terminated=" + std::to_string(retreatResult.terminated)
				+ ", truncated=" + std::to_string(retreatResult.truncated) + ", reward="
				+ std::to_string(retreatResult.reward) + ", winner=" + std::to_string(retreatResult.winner)
				+ ", retreat_side=" + std::to_string(static_cast<int>(retreatSide)) + ")");
		if(gym.observation().winner != retreatResult.winner || !gym.legalActions().empty())
			throw std::runtime_error("Gym did not expose terminal observation/action semantics after retreat");
		gymRetreatTerminalHash = gym.stateHash();
		const auto terminalSnapshot = gym.snapshot();
		const auto terminalHash = gym.stateHash();
		if(!gym.undo() || gym.stateHash() != gymParent.fingerprint())
			throw std::runtime_error("Gym terminal retreat reward branch failed to undo");
		gym.restore(terminalSnapshot);
		if(gym.stateHash() != terminalHash)
			throw std::runtime_error("Gym terminal battle snapshot restore changed its result");
		gym.restore(gymParent);
		if(gym.stateHash() != gymParent.fingerprint())
			throw std::runtime_error("Gym terminal snapshot did not restore its parent decision point");
		parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
		battle = gameState->getBattle(battleID);
	}
	if(surrenderCost >= 0)
	{
		const auto legalSurrender = std::find_if(currentActions.begin(), currentActions.end(), [&](const BattleAction & action)
		{
			return action.actionType == EActionType::SURRENDER && action.side == retreatSide;
		});
		if(legalSurrender == currentActions.end())
			throw std::runtime_error("Gym did not expose VCMI's affordable surrender action");
		const auto surrenderTransition = gym.step(*legalSurrender);
		if(!surrenderTransition.accepted || !surrenderTransition.terminated
			|| surrenderTransition.resultType != static_cast<int8_t>(EBattleResult::SURRENDER))
			throw std::runtime_error("Gym terminal surrender result omitted VCMI's SURRENDER result type");
		if(!gym.undo() || gym.stateHash() != gymParent.fingerprint())
			throw std::runtime_error("Gym surrender outcome did not roll back to the decision parent");
		parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
		battle = gameState->getBattle(battleID);
	}
	if (!gameHandler.battles->makePlayerBattleAction(battleID, battle->sideToPlayer(retreatSide), BattleAction::makeRetreat(retreatSide)))
	{
		const auto * active = battle->battleActiveUnit();
		throw std::runtime_error("VCMI rejected the terminal snapshot branch action (gym candidate="
			+ std::to_string(legalRetreat != currentActions.end()) + ", side=" + std::to_string(static_cast<int>(retreatSide))
			+ ", active_side=" + std::to_string(active ? static_cast<int>(active->unitSide()) : -1)
			+ ", attacker_flee=" + std::to_string(battle->battleCanFlee(battle->sideToPlayer(BattleSide::ATTACKER)))
			+ ", defender_flee=" + std::to_string(battle->battleCanFlee(battle->sideToPlayer(BattleSide::DEFENDER)))
			+ ", attacker_casts=" + std::to_string(battle->getCastSpells(BattleSide::ATTACKER)) + ")");
	}
	if(gymRetreatTerminalHash && gym.stateHash() != *gymRetreatTerminalHash)
		throw std::runtime_error("Equivalent terminal retreat branches produced different Gym state hashes");
	const auto terminalBranch = serializeBattleResult(gameHandler, battleID);
	parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	if (hasBattleResult(gameHandler, battleID))
		throw std::runtime_error("Restoring the parent retained the previous terminal result");

	battle = gameState->getBattle(battleID);
	if (!battle || !gameHandler.battles->makePlayerBattleAction(battleID, battle->sideToPlayer(retreatSide), BattleAction::makeRetreat(retreatSide)))
		throw std::runtime_error("VCMI rejected the repeated terminal snapshot branch action");
	if (terminalBranch != serializeBattleResult(gameHandler, battleID))
		throw std::runtime_error("Snapshot restore changed the repeated terminal result");
	parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	if (surrenderCost >= 0)
	{
		battle = gameState->getBattle(battleID);
		const auto surrenderPlayer = battle->sideToPlayer(retreatSide);
		if (!gameHandler.battles->makePlayerBattleAction(battleID, surrenderPlayer, BattleAction::makeSurrender(retreatSide)))
			throw std::runtime_error("VCMI rejected the surrender snapshot branch action");
		const auto surrenderResult = serializeBattleResult(gameHandler, battleID);
		if (surrenderPlayerState->resources[EGameResID::GOLD] != goldBeforeSurrender - surrenderCost)
			throw std::runtime_error("Native surrender did not deduct its VCMI-calculated cost");
		parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
		if (surrenderPlayerState->resources[EGameResID::GOLD] != goldBeforeSurrender)
			throw std::runtime_error("Snapshot restore did not return surrender gold");
		battle = gameState->getBattle(battleID);
		if (!gameHandler.battles->makePlayerBattleAction(battleID, surrenderPlayer, BattleAction::makeSurrender(retreatSide)))
			throw std::runtime_error("VCMI rejected the repeated surrender snapshot branch action");
		if (surrenderResult != serializeBattleResult(gameHandler, battleID))
			throw std::runtime_error("Snapshot restore changed the repeated surrender result");
		parent.restore(*gameState, gameHandler, *gameHandler.randomizer, defaultScenarioFingerprint);
	}
	std::cout << "snapshot_capture_us=" << std::chrono::duration<double, std::micro>(captureElapsed).count()
		<< " snapshot_restore_us=" << std::chrono::duration<double, std::micro>(restoreElapsed).count()
		<< " snapshot_restore_profile_us={total:"
		<< static_cast<double>(snapshotRestoreProfile.totalNanoseconds) / snapshotRestoreProfile.calls / 1000.0
		<< ",battle_decode:"
		<< static_cast<double>(snapshotRestoreProfile.battleDecodeNanoseconds) / snapshotRestoreProfile.calls / 1000.0
		<< ",dense_pointer_count:" << static_cast<double>(snapshotRestoreProfile.densePointerCount)
			/ snapshotRestoreProfile.calls
		<< ",dense_pointer_capacity:" << static_cast<double>(snapshotRestoreProfile.densePointerCapacity)
			/ snapshotRestoreProfile.calls
		<< ",rng_preflight:" << static_cast<double>(snapshotRestoreProfile.randomizerPreflightNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",runtime_rebuild:" << static_cast<double>(snapshotRestoreProfile.runtimeRebuildNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",handler_cleanup:" << static_cast<double>(snapshotRestoreProfile.handlerCleanupNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_replacement:" << static_cast<double>(snapshotRestoreProfile.battleReplacementNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_stack_destruction:" << static_cast<double>(snapshotRestoreProfile.battleStackDestructionNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_root_node_destruction:" << static_cast<double>(snapshotRestoreProfile.battleRootNodeDestructionNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_root_parent_detach:" << static_cast<double>(snapshotRestoreProfile.battleRootNodeParentDetachNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_root_child_detach:" << static_cast<double>(snapshotRestoreProfile.battleRootNodeChildDetachNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_root_bonus_propagation_removal:" << static_cast<double>(snapshotRestoreProfile.battleRootBonusPropagationRemovalNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",battle_local_init:" << static_cast<double>(snapshotRestoreProfile.battleLocalInitNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",local_init_army_links:" << static_cast<double>(snapshotRestoreProfile.localInitArmyLinksNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",local_init_stack_links:" << static_cast<double>(snapshotRestoreProfile.localInitStackLinksNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",local_init_bonus_export:" << static_cast<double>(snapshotRestoreProfile.localInitBattleBonusExportNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",raw_bonus_rebuild:" << static_cast<double>(snapshotRestoreProfile.rawBonusRebuildNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",stack_runtime_restore:" << static_cast<double>(snapshotRestoreProfile.stackRuntimeRestoreNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",rng_commit:" << static_cast<double>(snapshotRestoreProfile.randomizerCommitNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0
		<< ",other:"
		<< static_cast<double>(snapshotRestoreProfile.totalNanoseconds
			- snapshotRestoreProfile.battleDecodeNanoseconds
			- snapshotRestoreProfile.randomizerPreflightNanoseconds
			- snapshotRestoreProfile.runtimeRebuildNanoseconds
			- snapshotRestoreProfile.randomizerCommitNanoseconds)
			/ snapshotRestoreProfile.calls / 1000.0 << "}"
		<< " snapshot_samples=" << snapshotSamples
		<< " snapshot_spell_obstacles=" << spellObstacleCount
		<< " battle_payload_bytes=" << parent.battleData.size()
		<< " branch_battle_payload_bytes=" << firstBranch.battleData.size()
		<< " branch_battle_payload_changed_slots=" << battlePayloadChangedSlots
		<< " ranged_replay=identical"
		<< " clone_ranged_replay=" << (cloneRangedReplay ? "identical" : "unavailable")
		<< " terminal_replay=identical"
		<< " surrender_replay=" << (surrenderCost >= 0 ? "identical" : "unavailable")
		<< '\n';
	return 0;
}
catch (const std::exception & error)
{
	std::cerr << "headless battle spike failed: " << error.what() << '\n';
	return 1;
}
