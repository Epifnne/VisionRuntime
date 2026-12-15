#pragma once

#include "executor/executorOptions.hpp"
#include "executor/executorTask.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "graph/graphDefinition.hpp"
#include "logs/logger.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

namespace visionRuntime::graph {

struct GraphNodeTiming {
	std::size_t index = 0;
	NodeState state = NodeState::Pending;
	double waitMilliseconds = 0;
	double executionMilliseconds = 0;
	core::Status status;
};

struct GraphExecutorOptions {
	std::size_t workerCount = 1;
	std::size_t maxInFlight = 16;
	executor::QueueFullPolicy queueFullPolicy = executor::QueueFullPolicy::Drop;
	std::optional<std::chrono::milliseconds> taskTimeout;
	// Published on the delivery thread in node declaration order, never on a worker.
	std::function<void(executor::TaskId, std::span<const GraphNodeTiming>)> observer;
};

template<typename ResultType>
class GraphExecutor final : public executor::IPipelineExecutor<ResultType> {
public:
	static_assert(std::is_copy_constructible_v<ResultType>,
		"graph task shared futures require a copyable final output");
	[[nodiscard]] static core::Result<std::unique_ptr<GraphExecutor>> create(
		GraphDefinition<ResultType> definition, GraphExecutorOptions options = {}) {
		if (!definition.executable()) {
			return failure<std::unique_ptr<GraphExecutor>>(core::StatusCode::InvalidArgument,
				"graph execution requires a computation for every node");
		}
		if (options.workerCount == 0 || options.maxInFlight == 0 ||
			(options.taskTimeout &&
				(options.taskTimeout->count() <= 0 || options.taskTimeout->count() > 86400000))) {
			return failure<std::unique_ptr<GraphExecutor>>(core::StatusCode::InvalidArgument,
				"graph execution requires positive capacities and a valid task timeout");
		}
		try {
			return core::Result<std::unique_ptr<GraphExecutor>>::success(
				std::unique_ptr<GraphExecutor>(
					new GraphExecutor(std::move(definition), std::move(options))));
		} catch (const std::exception& error) {
			return failure<std::unique_ptr<GraphExecutor>>(core::StatusCode::Internal,
				std::string("graph executor construction failed: ") + error.what());
		}
	}

	~GraphExecutor() override {
		requestStop(executor::StopMode::Immediate);
		wait();
	}
	GraphExecutor(const GraphExecutor&) = delete;
	GraphExecutor& operator=(const GraphExecutor&) = delete;

	[[nodiscard]] core::Result<executor::TaskHandle<ResultType>> submitScoped(
		pipeline::PipelinePacket packet,
		std::shared_ptr<executor::ExecutionScope> scope,
		executor::CompletionCallback<ResultType> callback = {}) override {
		if (scope && scope->cancelRequested()) {
			return failure<executor::TaskHandle<ResultType>>(core::StatusCode::Cancelled,
				"execution scope was cancelled");
		}
		const auto deadline = executor::taskDeadline(packet.identity(), options_.taskTimeout);
		std::unique_lock lock(mutex_);
		if (!accepting_) {
			return failure<executor::TaskHandle<ResultType>>(core::StatusCode::InvalidState,
				"graph executor has stopped accepting tasks");
		}
		const auto space = [&] { return inFlight_ < options_.maxInFlight; };
		if (!space() && options_.queueFullPolicy == executor::QueueFullPolicy::Block) {
			if (isInternalThread()) {
				return failure<executor::TaskHandle<ResultType>>(core::StatusCode::InvalidState,
					"graph worker or callback cannot block on its own executor capacity");
			}
			if (!executor::waitForEntry(spaceReady_, lock, deadline,
					[&] { return !accepting_ || space(); })) {
				return failure<executor::TaskHandle<ResultType>>(core::StatusCode::DeadlineExceeded,
					"graph deadline expired while waiting for capacity");
			}
			if (!accepting_) {
				return failure<executor::TaskHandle<ResultType>>(core::StatusCode::InvalidState,
					"graph executor has stopped accepting tasks");
			}
			if (scope && scope->cancelRequested()) {
				return failure<executor::TaskHandle<ResultType>>(core::StatusCode::Cancelled,
					"execution scope was cancelled");
			}
		}
		if (executor::deadlineExceeded(deadline)) {
			return failure<executor::TaskHandle<ResultType>>(core::StatusCode::DeadlineExceeded,
				"graph deadline expired before submission");
		}
		if (!space()) {
			return failure<executor::TaskHandle<ResultType>>(core::StatusCode::QueueFull,
				"graph maxInFlight reached its capacity");
		}
		try {
			auto lease = scope ? scope->acquire() : executor::ExecutionScope::Lease{};
			auto run = std::make_shared<Run>(Task(nextId_, std::move(packet),
				std::move(callback), deadline, std::move(lease)), definition_.nodes().size());
			for (std::size_t i = 0; i < run->nodes.size(); ++i) {
				run->nodes[i].remainingConsumers = definition_.nodes()[i].successors.size();
			}
			auto handle = run->task.handle();
			runs_.push_back(run);
			++nextId_;
			++inFlight_;
			advance(*run);
			workReady_.notify_all();
			return core::Result<executor::TaskHandle<ResultType>>::success(std::move(handle));
		} catch (const std::exception& error) {
			return failure<executor::TaskHandle<ResultType>>(core::StatusCode::ResourceExhausted,
				std::string("graph admission failed: ") + error.what());
		}
	}

	void requestStop(executor::StopMode mode = executor::StopMode::Graceful) noexcept override {
		{
			std::lock_guard lock(mutex_);
			accepting_ = false;
			if (mode == executor::StopMode::Immediate) {
				for (const auto& run : runs_) run->task.requestCancellation();
				if (delivering_) delivering_->task.requestCancellation();
			}
		}
		workReady_.notify_all();
		completionReady_.notify_all();
		spaceReady_.notify_all();
	}

	void wait() noexcept override {
		requestStop();
		// Workers and callbacks may request stop, but only an external thread may join.
		if (isInternalThread()) {
			logs::error("graph executor wait must be called from an external control thread");
			return;
		}
		std::lock_guard joinLock(joinMutex_);
		for (auto& worker : workers_) if (worker.joinable()) worker.join();
		if (deliveryThread_.joinable()) deliveryThread_.join();
	}

private:
	using Task = executor::ExecutorTask<ResultType>;
	using Clock = std::chrono::steady_clock;
	struct NodeRun {
		detail::NodeValue output;
		Clock::time_point readyAt;
		double waitMilliseconds = 0;
		double executionMilliseconds = 0;
		std::size_t remainingConsumers = 0;
	};
	struct Run {
		Run(Task input, std::size_t size) : task(std::move(input)), nodes(size) {}
		Task task;
		std::vector<NodeRun> nodes;
		std::size_t finished = 0;
	};
	struct Work {
		std::shared_ptr<Run> run;
		std::size_t index;
	};

	GraphExecutor(GraphDefinition<ResultType> definition, GraphExecutorOptions options)
		: definition_(std::move(definition)), options_(std::move(options)) {
		try {
			workers_.reserve(options_.workerCount);
			for (std::size_t i = 0; i < options_.workerCount; ++i) {
				workers_.emplace_back([this] { runWorker(); });
			}
			deliveryThread_ = std::thread([this] { runDelivery(); });
		} catch (...) {
			requestStop(executor::StopMode::Immediate);
			for (auto& worker : workers_) if (worker.joinable()) worker.join();
			throw;
		}
	}

	template<typename T>
	static core::Result<T> failure(core::StatusCode code, std::string message) {
		auto status = core::Status::error(code, std::move(message));
		logs::report(status);
		return core::Result<T>::failure(std::move(status));
	}

	bool isInternalThread() const noexcept {
		return activeExecutor_ == this;
	}

	static bool terminal(NodeState state) noexcept {
		return state == NodeState::Succeeded || state == NodeState::Failed ||
			state == NodeState::Skipped || state == NodeState::Cancelled;
	}

	void finishNode(Run& run, std::size_t index) {
		++run.finished;
		for (const auto predecessor : definition_.nodes()[index].predecessors) {
			auto& producer = run.nodes[predecessor];
			--producer.remainingConsumers;
			if (producer.remainingConsumers == 0 && terminal(producer.output.state) &&
				predecessor != definition_.outputNode()) {
				producer.output.value.reset();
			}
		}
		if (run.nodes[index].remainingConsumers == 0 && index != definition_.outputNode()) {
			run.nodes[index].output.value.reset();
		}
	}

	void advance(Run& run) {
		const auto cancelled = run.task.cancellationRequested();
		const auto expired = run.task.expired();
		for (const auto index : definition_.topologicalOrder()) {
			auto& output = run.nodes[index].output;
			if (output.state != NodeState::Pending && output.state != NodeState::Ready) continue;
			if (cancelled || expired) {
				output.state = cancelled ? NodeState::Cancelled : NodeState::Failed;
				output.status = core::Status::error(cancelled ? core::StatusCode::Cancelled :
					core::StatusCode::DeadlineExceeded, "graph stopped before node execution");
				finishNode(run, index);
				continue;
			}
			const auto& info = definition_.nodes()[index];
			if (!std::all_of(info.predecessors.begin(), info.predecessors.end(),
				[&](auto predecessor) { return terminal(run.nodes[predecessor].output.state); })) continue;
			const auto failed = std::find_if(info.predecessors.begin(), info.predecessors.end(),
				[&](auto predecessor) {
					return run.nodes[predecessor].output.state != NodeState::Succeeded;
				});
			if (failed != info.predecessors.end() && !definition_.plan_->terminalInputs[index]) {
				output.state = NodeState::Skipped;
				output.status = run.nodes[*failed].output.status.withContext(info.name);
				finishNode(run, index);
			} else if (output.state == NodeState::Pending) {
				output.state = NodeState::Ready;
				run.nodes[index].readyAt = Clock::now();
			}
		}
	}

	std::optional<Work> takeWork() {
		if (runs_.empty()) return {};
		for (std::size_t offset = 0; offset < runs_.size(); ++offset) {
			const auto position = (nextRun_ + offset) % runs_.size();
			auto& run = *runs_[position];
			advance(run);
			for (const auto index : definition_.topologicalOrder()) {
				auto& node = run.nodes[index];
				if (node.output.state != NodeState::Ready) continue;
				node.output.state = NodeState::Running;
				node.waitMilliseconds =
					std::chrono::duration<double, std::milli>(Clock::now() - node.readyAt).count();
				run.task.markRunning();
				nextRun_ = (position + 1) % runs_.size();
				return Work{runs_[position], index};
			}
		}
		return {};
	}

	detail::NodeValue execute(const Work& work) noexcept {
		try {
			std::vector<detail::NodeValue> inputs;
			for (const auto input : definition_.nodes()[work.index].inputNodes) {
				inputs.push_back(work.run->nodes[input].output);
			}
			GraphExecutionContext context{work.run->task.packet(), [&] {
				return work.run->task.cancellationRequested() || work.run->task.expired();
			}};
			const auto& condition = definition_.plan_->conditions[work.index];
			if (condition && !condition(context, inputs)) {
				return {NodeState::Skipped, {}, core::Status::error(
					core::StatusCode::Unavailable, "graph node condition not selected")};
			}
			auto result = definition_.plan_->computations[work.index](context, inputs);
			if (!result) {
				logs::report(result.status());
				return {NodeState::Failed, {}, result.status()};
			}
			return {NodeState::Succeeded, std::move(result).value(), {}};
		} catch (const std::exception& error) {
			auto status = core::Status::error(core::StatusCode::Internal,
				definition_.nodes()[work.index].name + ": " + error.what());
			logs::report(status);
			return {NodeState::Failed, {}, std::move(status)};
		} catch (...) {
			auto status = core::Status::error(core::StatusCode::Internal,
				definition_.nodes()[work.index].name + ": unknown node exception");
			logs::report(status);
			return {NodeState::Failed, {}, std::move(status)};
		}
	}

	void runWorker() noexcept {
		activeExecutor_ = this;
		for (;;) {
			std::unique_lock lock(mutex_);
			auto work = takeWork();
			while (!work) {
				completionReady_.notify_one();
				if (!accepting_ && std::all_of(runs_.begin(), runs_.end(),
					[](const auto& run) { return run->finished == run->nodes.size(); })) {
					activeExecutor_ = nullptr;
					return;
				}
				workReady_.wait(lock);
				work = takeWork();
			}
			if (!runs_.empty() && runs_.front()->finished == runs_.front()->nodes.size()) {
				completionReady_.notify_one();
			}
			lock.unlock();
			const auto begin = Clock::now();
			auto output = execute(*work);
			const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
			lock.lock();
			auto& node = work->run->nodes[work->index];
			node.output = std::move(output);
			node.executionMilliseconds = elapsed;
			finishNode(*work->run, work->index);
			advance(*work->run);
			lock.unlock();
			workReady_.notify_all();
			completionReady_.notify_one();
		}
	}

	core::Result<ResultType> resultFor(Run& run) {
		if (run.task.cancellationRequested()) {
			return core::Result<ResultType>::failure(core::Status::error(
				core::StatusCode::Cancelled, "graph was cancelled"));
		}
		if (run.task.expired()) {
			return core::Result<ResultType>::failure(core::Status::error(
				core::StatusCode::DeadlineExceeded, "graph deadline exceeded"));
		}
		const auto& output = run.nodes[definition_.outputNode()].output;
		if (output.state != NodeState::Succeeded) {
			return core::Result<ResultType>::failure(output.status);
		}
		return core::Result<ResultType>::success(
			*static_cast<const ResultType*>(output.value.get()));
	}

	void runDelivery() noexcept {
		activeExecutor_ = this;
		for (;;) {
			std::unique_lock lock(mutex_);
			completionReady_.wait(lock, [&] {
				return (!accepting_ && inFlight_ == 0) ||
					(!runs_.empty() && runs_.front()->finished == runs_.front()->nodes.size());
			});
			if (inFlight_ == 0) {
				activeExecutor_ = nullptr;
				return;
			}
			auto run = runs_.front();
			runs_.pop_front();
			delivering_ = run;
			lock.unlock();
			try {
				if (options_.observer) {
					std::vector<GraphNodeTiming> timings;
					for (std::size_t i = 0; i < run->nodes.size(); ++i) {
						const auto& node = run->nodes[i];
						timings.push_back({i, node.output.state, node.waitMilliseconds,
							node.executionMilliseconds, node.output.status});
					}
					try { options_.observer(run->task.id(), timings); }
					catch (...) { logs::error("graph timing observer threw an exception"); }
				}
				auto result = resultFor(*run);
				run->task.packet().finishPostprocess();
				run->task.complete(std::move(result));
			} catch (const std::exception& error) {
				run->task.packet().finishPostprocess();
				run->task.complete(failure<ResultType>(core::StatusCode::Internal,
					std::string("graph result delivery failed: ") + error.what()));
			} catch (...) {
				run->task.packet().finishPostprocess();
				run->task.complete(failure<ResultType>(core::StatusCode::Internal,
					"graph result delivery failed with an unknown exception"));
			}
			lock.lock();
			delivering_.reset();
			--inFlight_;
			lock.unlock();
			spaceReady_.notify_all();
			workReady_.notify_all();
		}
	}

	GraphDefinition<ResultType> definition_;
	const GraphExecutorOptions options_;
	std::deque<std::shared_ptr<Run>> runs_;
	std::shared_ptr<Run> delivering_;
	std::mutex mutex_, joinMutex_;
	std::condition_variable workReady_, completionReady_, spaceReady_;
	std::size_t nextRun_ = 0;
	std::size_t inFlight_ = 0;
	executor::TaskId nextId_ = 1;
	bool accepting_ = true;
	std::vector<std::thread> workers_;
	std::thread deliveryThread_;
	inline static thread_local const GraphExecutor* activeExecutor_ = nullptr;
};

} // namespace visionRuntime::graph
