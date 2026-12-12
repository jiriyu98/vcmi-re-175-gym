#include "StdInc.h"

#include "BattleGymRuntime.h"
#include "BattleGymVectorEnvironment.h"

#include <iostream>
#include <stdexcept>

int main()
try
{
	std::cout << std::unitbuf;
	GameLibrary & library = initializeBattleGymContent();
	const BattleGymScenarioConfig scenario = BattleGymScenarioConfig::defaultFixture();
	constexpr uint64_t seed = 0x175;
	const auto runtimeFactory = makeBattleGymRuntimeFactory(library);
	BattleGymEnvironment timerEnvironment(runtimeFactory, BattleGymScenarioConfig::defaultFixture(), seed + 17);
	auto & timerHandler = *timerEnvironment.runtime().gameHandler().turnTimerHandler;
	auto * timerBattle = timerEnvironment.runtime().gameState().getBattle(timerEnvironment.runtime().battleID());
	if(!timerBattle)
		throw std::runtime_error("Timer rollback fixture lost its native battle");
	const PlayerColor timerPlayer = timerBattle->getSidePlayer(BattleSide::ATTACKER);
	auto timerRuntimeState = timerHandler.saveBattleGymSnapshotState();
	timerRuntimeState.timers[timerPlayer].battleTimer = 4321;
	timerRuntimeState.lastUpdate[timerPlayer] = 789;
	timerRuntimeState.endTurnAllowed[timerPlayer] = false;
	timerHandler.restoreBattleGymSnapshotState(std::move(timerRuntimeState));
	auto * timerPlayerState = timerEnvironment.runtime().gameState().getPlayerState(timerPlayer);
	timerPlayerState->turnTimer.battleTimer = 3456;
	timerPlayerState->turnTimer.unitTimer = 2345;
	const auto timerParent = timerEnvironment.snapshot();
	const uint64_t timerParentHash = timerEnvironment.stateHash();
	const auto timerAction = timerEnvironment.legalActions().front();
	const auto timerChild = timerEnvironment.step(timerAction);
	if(!timerChild.accepted)
		throw std::runtime_error("Timer rollback fixture rejected its native action");
	const uint64_t timerChildHash = timerEnvironment.stateHash();
	timerRuntimeState = timerHandler.saveBattleGymSnapshotState();
	timerRuntimeState.timers[timerPlayer].battleTimer = 1;
	timerRuntimeState.lastUpdate[timerPlayer] = 2;
	timerRuntimeState.endTurnAllowed[timerPlayer] = true;
	timerHandler.restoreBattleGymSnapshotState(std::move(timerRuntimeState));
	timerPlayerState->turnTimer.battleTimer = 3;
	timerPlayerState->turnTimer.unitTimer = 4;
	timerEnvironment.restore(timerParent);
	const auto restoredTimerState = timerHandler.saveBattleGymSnapshotState();
	if(timerEnvironment.stateHash() != timerParentHash
		|| restoredTimerState.timers.at(timerPlayer).battleTimer != 4321
		|| restoredTimerState.lastUpdate.at(timerPlayer) != 789
		|| restoredTimerState.endTurnAllowed.at(timerPlayer)
		|| timerPlayerState->turnTimer.battleTimer != 3456
		|| timerPlayerState->turnTimer.unitTimer != 2345)
		throw std::runtime_error("Gym snapshot did not restore complete VCMI battle timer state");
	const auto timerReplay = timerEnvironment.step(timerAction);
	if(!timerReplay.accepted || timerEnvironment.stateHash() != timerChildHash)
		throw std::runtime_error("Gym timer snapshot replay changed its native child state");
	BattleGymVectorEnvironment environments(runtimeFactory, scenario, {seed, seed + 1});
	const auto observations = environments.observations();
	const auto inspection = environments.inspectParallel(2);
	const auto & parentActions = inspection.legalActions.at(0);
	if(observations.size() != 2 || observations[0].units.empty() || parentActions.empty()
		|| inspection.legalActions.at(1).empty())
		throw std::runtime_error("C++ Gym consumer received an empty battle or legal-action list");
	const uint64_t parentHash = inspection.stateHashes.at(0);
	const auto parentSnapshot = environments.snapshot(0, true);
	auto clone = environments.clone(0);
	if(clone->stateHash() != parentHash || clone->legalActions().size() != parentActions.size())
		throw std::runtime_error("C++ Gym clone changed the reset battle state or actions");
	const auto transitions = environments.stepForwardTransitionsParallel({0, 0}, 2);
	if(!transitions[0].accepted || !transitions[1].accepted)
		throw std::runtime_error("C++ vector Gym rejected a legal batch action");
	const uint64_t childHash = environments.stateHash(0);
	const uint64_t otherLaneHash = environments.stateHash(1);
	environments.restore(0, parentSnapshot);
	const uint64_t restoredHash = environments.stateHash(0);
	const auto replay = environments.stepForwardTransitionsParallel({0, std::nullopt}, 2);
	if(restoredHash != parentHash || !replay[0].accepted
		|| environments.stateHash(0) != childHash || environments.stateHash(1) != otherLaneHash)
		throw std::runtime_error("C++ Gym snapshot restore/replay mismatch: parent=" + std::to_string(parentHash)
			+ " restored=" + std::to_string(restoredHash) + " child=" + std::to_string(childHash)
			+ " replay=" + std::to_string(environments.stateHash(0)) + " lane1="
			+ std::to_string(otherLaneHash) + " lane1_after=" + std::to_string(environments.stateHash(1))
			+ " accepted=" + std::to_string(replay[0].accepted));
	std::cout << "cpp_api_smoke=timer_state_snapshot_replay,vector_inspect_parallel_clone_snapshot_restore_batch_forward_replay"
		<< " seed=" << seed << " lanes=" << observations.size() << " units=" << observations[0].units.size()
		<< " actions=" << parentActions.size() << " replay=identical\n";
	return 0;
}
catch(const std::exception & error)
{
	std::cerr << "C++ Gym API smoke failed: " << error.what() << '\n';
	return 1;
}
