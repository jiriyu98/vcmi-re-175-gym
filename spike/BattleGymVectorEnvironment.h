#pragma once

#include "BattleGymEnvironment.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

/// Batched native C++ interface for independent battle environments.
/// A missing action pauses that lane for this call. Each lane retains its own
/// VCMI runtime, randomizer, snapshot stack, and state-local action mapping.
class BattleGymVectorEnvironment final
{
public:
	struct StepResult
	{
		std::vector<BattleGymObservation> observations;
		std::vector<BattleGymStepResult> transitions;
		std::vector<std::vector<BattleAction>> legalActions;
		std::vector<std::vector<int32_t>> legalActionTypes;
		std::vector<uint64_t> stateHashes;
	};

	struct Inspection
	{
		std::vector<std::vector<BattleAction>> legalActions;
		std::vector<uint64_t> stateHashes;
	};

	struct ActionTypeInspection
	{
		std::vector<std::vector<int32_t>> legalActionTypes;
		std::vector<uint64_t> stateHashes;
	};

	BattleGymVectorEnvironment(BattleGymEnvironment::RuntimeFactory runtimeFactory,
		BattleGymScenarioConfig scenarioConfig, const std::vector<uint64_t> & seeds)
		: runtimeFactory(std::move(runtimeFactory))
	{
		environments.reserve(seeds.size());
		for(const auto seed : seeds)
			environments.push_back(std::make_unique<BattleGymEnvironment>(this->runtimeFactory, scenarioConfig, seed));
	}

	BattleGymVectorEnvironment(BattleGymEnvironment::RuntimeFactory runtimeFactory,
		const std::vector<BattleGymScenarioConfig> & scenarioConfigs, const std::vector<uint64_t> & seeds)
		: runtimeFactory(std::move(runtimeFactory))
	{
		if(scenarioConfigs.size() != seeds.size())
			throw std::invalid_argument("Vector scenario config count does not match seed count");
		environments.reserve(seeds.size());
		for(size_t lane = 0; lane < seeds.size(); ++lane)
			environments.push_back(std::make_unique<BattleGymEnvironment>(this->runtimeFactory, scenarioConfigs[lane], seeds[lane]));
	}

	BattleGymVectorEnvironment(BattleGymEnvironment::RuntimeFactory runtimeFactory, const std::vector<uint64_t> & seeds)
		: BattleGymVectorEnvironment(std::move(runtimeFactory), BattleGymScenarioConfig::defaultFixture(), seeds)
	{
	}

	~BattleGymVectorEnvironment()
	{
		{
			std::lock_guard<std::mutex> lock(workerMutex);
			stopWorkers = true;
			++workerGeneration;
		}
		workAvailable.notify_all();
		for(auto & worker : workers)
			if(worker.joinable())
				worker.join();
	}

	BattleGymVectorEnvironment(const BattleGymVectorEnvironment &) = delete;
	BattleGymVectorEnvironment & operator=(const BattleGymVectorEnvironment &) = delete;

	size_t size() const { return environments.size(); }

	std::vector<BattleGymObservation> reset(const std::vector<uint64_t> & seeds)
	{
		checkLaneCount(seeds.size(), "reset seeds");
		std::vector<std::unique_ptr<BattleGymEnvironment>> nextEnvironments;
		nextEnvironments.reserve(size());
		std::vector<BattleGymObservation> result;
		result.reserve(size());
		for(size_t i = 0; i < size(); ++i)
		{
			auto next = std::make_unique<BattleGymEnvironment>(runtimeFactory, environments[i]->scenarioConfig(), seeds[i]);
			result.push_back(next->observation());
			nextEnvironments.push_back(std::move(next));
		}
		environments = std::move(nextEnvironments);
		return result;
	}

	std::vector<BattleGymObservation> reset(const std::vector<BattleGymScenarioConfig> & configs,
		const std::vector<uint64_t> & seeds)
	{
		checkLaneCount(configs.size(), "scenario configs");
		checkLaneCount(seeds.size(), "reset seeds");
		std::vector<std::unique_ptr<BattleGymEnvironment>> nextEnvironments;
		nextEnvironments.reserve(size());
		std::vector<BattleGymObservation> result;
		result.reserve(size());
		for(size_t i = 0; i < size(); ++i)
		{
			auto next = std::make_unique<BattleGymEnvironment>(runtimeFactory, configs[i], seeds[i]);
			result.push_back(next->observation());
			nextEnvironments.push_back(std::move(next));
		}
		environments = std::move(nextEnvironments);
		return result;
	}

	/// Construct all reset lanes concurrently, then replace the vector atomically.
	/// A zero worker count uses the hardware concurrency reported by the runtime.
	std::vector<BattleGymObservation> resetParallel(const std::vector<uint64_t> & seeds, size_t workerCount = 0,
		bool includeLosslessBonusData = false, bool includePersistentScriptState = false,
		bool includeBonusDetails = false, bool includeSharedBonusSourceGraph = false,
		bool includeDeterministicRngState = false)
	{
		checkLaneCount(seeds.size(), "parallel reset seeds");
		std::vector<std::unique_ptr<BattleGymEnvironment>> nextEnvironments(size());
		std::vector<BattleGymObservation> result(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			nextEnvironments[lane] = std::make_unique<BattleGymEnvironment>(runtimeFactory,
				environments[lane]->scenarioConfig(), seeds[lane]);
			result[lane] = nextEnvironments[lane]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
		});
		environments = std::move(nextEnvironments);
		return result;
	}

	std::vector<BattleGymObservation> resetParallel(const std::vector<BattleGymScenarioConfig> & configs,
		const std::vector<uint64_t> & seeds, size_t workerCount = 0,
		bool includeLosslessBonusData = false, bool includePersistentScriptState = false,
		bool includeBonusDetails = false, bool includeSharedBonusSourceGraph = false,
		bool includeDeterministicRngState = false)
	{
		checkLaneCount(configs.size(), "parallel reset scenario configs");
		checkLaneCount(seeds.size(), "parallel reset seeds");
		std::vector<std::unique_ptr<BattleGymEnvironment>> nextEnvironments(size());
		std::vector<BattleGymObservation> result(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			nextEnvironments[lane] = std::make_unique<BattleGymEnvironment>(runtimeFactory, configs[lane], seeds[lane]);
			result[lane] = nextEnvironments[lane]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
		});
		environments = std::move(nextEnvironments);
		return result;
	}

	std::vector<BattleGymObservation> observations() const
	{
		std::vector<BattleGymObservation> result;
		result.reserve(size());
		for(const auto & environment : environments)
			result.push_back(environment->observation());
		return result;
	}

	BattleGymObservation reset(size_t lane, uint64_t seed) { return at(lane).reset(seed); }
	BattleGymObservation reset(size_t lane, const BattleGymScenarioConfig & config, uint64_t seed)
	{
		return at(lane).reset(config, seed);
	}

	std::vector<std::vector<BattleAction>> legalActions() const
	{
		std::vector<std::vector<BattleAction>> result;
		result.reserve(size());
		for(const auto & environment : environments)
			result.push_back(environment->legalActions());
		return result;
	}

	/// Gather state-local policy data on the native worker pool. Each lane owns
	/// a separate VCMI runtime, so legal-action generation and snapshot hashing
	/// can run independently without crossing the Python boundary per lane.
	Inspection inspectParallel(size_t workerCount = 0)
	{
		Inspection result;
		result.legalActions.resize(size());
		result.stateHashes.resize(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			result.legalActions[lane] = environments[lane]->legalActions();
			result.stateHashes[lane] = environments[lane]->stateHash();
		});
		return result;
	}

	ActionTypeInspection inspectActionTypesParallel(size_t workerCount = 0)
	{
		ActionTypeInspection result;
		result.legalActionTypes.resize(size());
		result.stateHashes.resize(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			const auto & actions = environments[lane]->session().legalActionsView();
			auto & actionTypes = result.legalActionTypes[lane];
			actionTypes.reserve(actions.size());
			for(const auto & action : actions)
				actionTypes.push_back(static_cast<int32_t>(action.actionType));
			result.stateHashes[lane] = environments[lane]->stateHash();
		});
		return result;
	}

	/// Apply an indexed action to each lane with a value. A disengaged lane is
	/// left unchanged, which supports terminal lanes and variable search batches.
	StepResult step(const std::vector<std::optional<size_t>> & actionIndices)
	{
		checkLaneCount(actionIndices.size(), "action indices");
		std::vector<std::optional<BattleAction>> nativeActions(size());
		for(size_t i = 0; i < size(); ++i)
		{
			if(!actionIndices[i])
				continue;
			const auto & laneActions = environments[i]->session().legalActionsView();
			if(*actionIndices[i] >= laneActions.size())
				throw std::out_of_range("Batch action index is outside that lane's legal_actions()");
			nativeActions[i] = laneActions[*actionIndices[i]];
		}
		return stepActions(nativeActions);
	}

	/// Apply cached native actions without re-enumerating each lane's action list.
	StepResult stepActions(const std::vector<std::optional<BattleAction>> & actions,
		bool includeLosslessBonusData = false, bool includePersistentScriptState = false,
		bool includeBonusDetails = false, bool includeSharedBonusSourceGraph = false,
		bool includeLegalActionObjects = true, bool includeDeterministicRngState = false)
	{
		checkLaneCount(actions.size(), "actions");
		for(size_t i = 0; i < size(); ++i)
			if(actions[i] && currentStatus(*environments[i]).terminated)
				throw std::logic_error("Cannot step a finished battle lane");
		StepResult result;
		result.observations.reserve(size());
		result.transitions.reserve(size());
		if(includeLegalActionObjects)
			result.legalActions.resize(size());
		else
			result.legalActionTypes.resize(size());
		result.stateHashes.reserve(size());
		for(size_t i = 0; i < size(); ++i)
		{
			if(actions[i])
				result.transitions.push_back(environments[i]->step(*actions[i]));
			else
				result.transitions.push_back(currentStatus(*environments[i]));
			result.observations.push_back(environments[i]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState));
			appendLegalActionResult(i, result, includeLegalActionObjects);
			result.stateHashes.push_back(environments[i]->stateHash());
		}
		return result;
	}

	/// Apply independent cached actions on worker threads. A disengaged action
	/// pauses its lane. All lane/count and terminal checks complete before any
	/// worker advances a battle.
	StepResult stepActionsParallel(const std::vector<std::optional<BattleAction>> & actions, size_t workerCount = 0,
		bool includeLosslessBonusData = false, bool includePersistentScriptState = false,
		bool includeBonusDetails = false, bool includeSharedBonusSourceGraph = false,
		bool includeLegalActionObjects = true, bool includeDeterministicRngState = false)
	{
		checkLaneCount(actions.size(), "parallel actions");
		for(size_t i = 0; i < size(); ++i)
			if(actions[i] && currentStatus(*environments[i]).terminated)
				throw std::logic_error("Cannot step a finished battle lane");

		StepResult result;
		result.observations.resize(size());
		result.transitions.resize(size());
		if(includeLegalActionObjects)
			result.legalActions.resize(size());
		else
			result.legalActionTypes.resize(size());
		result.stateHashes.resize(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			if(actions[lane])
				result.transitions[lane] = environments[lane]->step(*actions[lane]);
			else
				result.transitions[lane] = currentStatus(*environments[lane]);
			result.observations[lane] = environments[lane]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
			appendLegalActionResult(lane, result, includeLegalActionObjects);
			result.stateHashes[lane] = environments[lane]->stateHash();
		});
		return result;
	}

	StepResult stepParallel(const std::vector<std::optional<size_t>> & actionIndices, size_t workerCount = 0,
		bool includeLosslessBonusData = false, bool includePersistentScriptState = false,
		bool includeBonusDetails = false, bool includeSharedBonusSourceGraph = false,
		bool includeLegalActionObjects = true, bool includeDeterministicRngState = false)
	{
		checkLaneCount(actionIndices.size(), "parallel action indices");
		for(size_t lane = 0; lane < size(); ++lane)
		{
			if(!actionIndices[lane])
				continue;
			if(currentStatus(*environments[lane]).terminated)
				throw std::logic_error("Cannot step a finished battle lane");
			const auto & laneActions = environments[lane]->session().legalActionsView();
			if(*actionIndices[lane] >= laneActions.size())
				throw std::out_of_range("Parallel action index is outside that lane's legal_actions()");
		}

		StepResult result;
		result.observations.resize(size());
		result.transitions.resize(size());
		if(includeLegalActionObjects)
			result.legalActions.resize(size());
		else
			result.legalActionTypes.resize(size());
		result.stateHashes.resize(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			if(actionIndices[lane])
				result.transitions[lane] = environments[lane]->step(*actionIndices[lane]);
			else
				result.transitions[lane] = currentStatus(*environments[lane]);
			result.observations[lane] = environments[lane]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
			appendLegalActionResult(lane, result, includeLegalActionObjects);
			result.stateHashes[lane] = environments[lane]->stateHash();
		});
		return result;
	}

	/// Advance indexed lane actions without recording per-edge undo frames.
	/// Validate every lane/index first so a bad index cannot partially advance
	/// the batch; callers own snapshots for rollout rollback.
	StepResult stepForwardParallel(const std::vector<std::optional<size_t>> & actionIndices,
		size_t workerCount = 0, bool includeLosslessBonusData = false,
		bool includePersistentScriptState = false, bool includeBonusDetails = false,
		bool includeSharedBonusSourceGraph = false, bool includeLegalActionObjects = true,
		bool includeDeterministicRngState = false)
	{
		checkLaneCount(actionIndices.size(), "forward action indices");
		for(size_t lane = 0; lane < size(); ++lane)
		{
			if(!actionIndices[lane])
				continue;
			if(currentStatus(*environments[lane]).terminated)
				throw std::logic_error("Cannot forward-step a finished battle lane");
			if(*actionIndices[lane] >= environments[lane]->session().legalActionsView().size())
				throw std::out_of_range("Forward action index is outside that lane's legal_actions()");
		}

		StepResult result;
		result.observations.resize(size());
		result.transitions.resize(size());
		if(includeLegalActionObjects)
			result.legalActions.resize(size());
		else
			result.legalActionTypes.resize(size());
		result.stateHashes.resize(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			if(actionIndices[lane])
				result.transitions[lane] = environments[lane]->stepForward(*actionIndices[lane]);
			else
				result.transitions[lane] = currentStatus(*environments[lane]);
			result.observations[lane] = environments[lane]->observation(includeLosslessBonusData,
				includePersistentScriptState, includeBonusDetails, includeSharedBonusSourceGraph,
				includeDeterministicRngState);
			appendLegalActionResult(lane, result, includeLegalActionObjects);
			result.stateHashes[lane] = environments[lane]->stateHash();
		});
		return result;
	}

	/// Advance forward-only search lanes and return only transition results.
	/// This avoids rebuilding observations, legal-action lists, and hashes at
	/// every edge; callers can inspect state selectively and own root snapshots.
	std::vector<BattleGymStepResult> stepForwardTransitionsParallel(
		const std::vector<std::optional<size_t>> & actionIndices, size_t workerCount = 0)
	{
		checkLaneCount(actionIndices.size(), "forward transition action indices");
		for(size_t lane = 0; lane < size(); ++lane)
		{
			if(!actionIndices[lane])
				continue;
			if(currentStatus(*environments[lane]).terminated)
				throw std::logic_error("Cannot forward-step a finished battle lane");
			if(*actionIndices[lane] >= environments[lane]->session().legalActionsView().size())
				throw std::out_of_range("Forward transition action index is outside that lane's legal_actions()");
		}

		std::vector<BattleGymStepResult> result(size());
		parallelFor(size(), workerCount, [&](size_t lane)
		{
			if(actionIndices[lane])
				result[lane] = environments[lane]->stepForward(*actionIndices[lane]);
			else
				result[lane] = currentStatus(*environments[lane]);
		});
		return result;
	}

	BattleSnapshot snapshot(size_t lane, bool preserveLegalActions = false) const
	{
		return at(lane).snapshot(preserveLegalActions);
	}
	void restore(size_t lane, const BattleSnapshot & snapshot) { at(lane).restore(snapshot); }
	bool undo(size_t lane) { return at(lane).undo(); }
	uint64_t stateHash(size_t lane) const { return at(lane).stateHash(); }
	std::unique_ptr<BattleGymEnvironment> clone(size_t lane) const { return at(lane).clone(); }
	BattleGymEnvironment & environment(size_t lane) { return at(lane); }
	const BattleGymEnvironment & environment(size_t lane) const { return at(lane); }

private:
	void appendLegalActionResult(size_t lane, StepResult & result, bool includeLegalActionObjects)
	{
		const auto & actions = environments[lane]->session().legalActionsView();
		if(includeLegalActionObjects)
			result.legalActions[lane] = actions;
		else
		{
			auto & actionTypes = result.legalActionTypes[lane];
			actionTypes.reserve(actions.size());
			for(const auto & action : actions)
				actionTypes.push_back(static_cast<int32_t>(action.actionType));
		}
	}

	template<typename Function>
	void parallelFor(size_t count, size_t workerCount, Function function)
	{
		if(count == 0)
			return;
		if(workerCount == 0)
			workerCount = std::thread::hardware_concurrency();
		if(workerCount == 0)
			workerCount = 1;
		workerCount = std::min(workerCount, count);
		if(workerCount == 1)
		{
			for(size_t index = 0; index < count; ++index)
				function(index);
			return;
		}

		{
			std::lock_guard<std::mutex> lock(workerMutex);
			if(workers.size() < workerCount)
			{
				workers.reserve(workerCount);
				for(size_t worker = workers.size(); worker < workerCount; ++worker)
					workers.emplace_back([this, worker] { workerLoop(worker); });
			}
		}

		std::unique_lock<std::mutex> lock(workerMutex);
		workerFunction = std::move(function);
		workerCountForJob = workerCount;
		workerFinished = 0;
		workerErrors.assign(count, nullptr);
		nextWork.store(0, std::memory_order_relaxed);
		workCount = count;
		++workerGeneration;
		workAvailable.notify_all();
		workFinished.wait(lock, [&] { return workerFinished == workerCountForJob; });
		workerFunction = {};
		const auto errors = workerErrors;
		lock.unlock();
		for(const auto & error : errors)
			if(error)
				std::rethrow_exception(error);
	}

	void workerLoop(size_t workerIndex)
	{
		std::unique_lock<std::mutex> lock(workerMutex);
		size_t seenGeneration = 0;
		for(;;)
		{
			workAvailable.wait(lock, [&] { return stopWorkers || workerGeneration != seenGeneration; });
			if(stopWorkers)
				return;
			seenGeneration = workerGeneration;
			if(workerIndex >= workerCountForJob)
				continue;

			lock.unlock();
			for(;;)
			{
				const size_t index = nextWork.fetch_add(1, std::memory_order_relaxed);
				if(index >= workCount)
					break;
				try
				{
					workerFunction(index);
				}
				catch(...)
				{
					workerErrors[index] = std::current_exception();
				}
			}
			lock.lock();
			++workerFinished;
			if(workerFinished == workerCountForJob)
				workFinished.notify_one();
		}
	}

	static BattleGymStepResult currentStatus(const BattleGymEnvironment & environment)
	{
		return environment.status();
	}

	void checkLaneCount(size_t actual, const char * description) const
	{
		if(actual != size())
			throw std::invalid_argument(std::string("Batch ") + description + " count does not match environment count");
	}

	BattleGymEnvironment & at(size_t lane)
	{
		if(lane >= size())
			throw std::out_of_range("BattleGymVectorEnvironment lane index is out of range");
		return *environments[lane];
	}

	const BattleGymEnvironment & at(size_t lane) const
	{
		if(lane >= size())
			throw std::out_of_range("BattleGymVectorEnvironment lane index is out of range");
		return *environments[lane];
	}

	std::vector<std::unique_ptr<BattleGymEnvironment>> environments;
	BattleGymEnvironment::RuntimeFactory runtimeFactory;
	std::mutex workerMutex;
	std::condition_variable workAvailable;
	std::condition_variable workFinished;
	std::vector<std::thread> workers;
	std::function<void(size_t)> workerFunction;
	std::vector<std::exception_ptr> workerErrors;
	std::atomic<size_t> nextWork{0};
	size_t workCount = 0;
	size_t workerGeneration = 0;
	size_t workerCountForJob = 0;
	size_t workerFinished = 0;
	bool stopWorkers = false;
};
