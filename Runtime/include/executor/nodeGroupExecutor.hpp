#pragma once

#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/executorOptions.hpp"
#include "executor/executorRegistry.hpp"
#include "executor/executorTask.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/taskDeadline.hpp"
#include "logs/logger.hpp"
#include "pipeline/contribution.hpp"
#include "pipeline/partPipeline.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace visionRuntime::executor {

struct NodeGroupExecutorOptions {
	std::size_t maxInFlight = 16;
	QueueFullPolicy queueFullPolicy = QueueFullPolicy::Drop;
	std::optional<std::chrono::milliseconds> taskTimeout{};
	bool preserveSubmissionOrder = true;
	std::optional<std::vector<std::string>> activeGroupNames{};
};

template<typename ItemId, typename Observation>
class NodeGroupExecutor final
	: public IPipelineExecutor<pipeline::PartFrameResult<ItemId, Observation>> {
public:
	using FrameResult = pipeline::PartFrameResult<ItemId, Observation>;
	using Contribution = pipeline::DetectionContribution<ItemId, Observation>;
	using Contributions = std::vector<Contribution>;
	using Spec = pipeline::PartPipelineSpec<ItemId, Observation>;

	[[nodiscard]] static core::Result<std::unique_ptr<NodeGroupExecutor>> create(
		Spec spec,
		const ExecutorRegistry* registry = nullptr,
		NodeGroupExecutorOptions options = {}) {
		using CreateResult = core::Result<std::unique_ptr<NodeGroupExecutor>>;
		if (options.maxInFlight == 0 ||
			(options.taskTimeout &&
				(options.taskTimeout->count() <= 0 ||
				 options.taskTimeout->count() > 86400000))) {
			return failure<std::unique_ptr<NodeGroupExecutor>>(
				core::StatusCode::InvalidArgument,
				"node group executor requires positive maxInFlight and a valid task timeout");
		}
		if (!spec.valid()) {
			return failure<std::unique_ptr<NodeGroupExecutor>>(
				core::StatusCode::InvalidArgument,
				"node group executor requires a valid PartPipelineSpec");
		}
		if (options.activeGroupNames) {
			auto filtered = spec.withActiveGroups(*options.activeGroupNames);
			if (!filtered) {
				return CreateResult::failure(filtered.status());
			}
			spec = std::move(filtered).value();
		}

		const auto& plan = *spec.plan_;
		std::vector<pipeline::detail::GroupDispatchFn> dispatchFns(plan.groups.size());
		std::vector<std::size_t> activeGroupIndices;
		activeGroupIndices.reserve(plan.groups.size());
		for (const auto index : plan.topologicalOrder) {
			if (!plan.activeGroups[index]) {
				continue;
			}
			auto resolved = plan.resolvers[index](registry);
			if (!resolved) {
				return CreateResult::failure(resolved.status());
			}
			dispatchFns[index] = std::move(resolved).value();
			activeGroupIndices.push_back(index);
		}
		if (activeGroupIndices.empty()) {
			return failure<std::unique_ptr<NodeGroupExecutor>>(
				core::StatusCode::InvalidArgument,
				"part pipeline spec must have at least one active group");
		}

		return CreateResult::success(std::unique_ptr<NodeGroupExecutor>(
			new NodeGroupExecutor(
				std::move(spec),
				std::move(dispatchFns),
				std::move(activeGroupIndices),
				std::move(options))));
	}

	~NodeGroupExecutor() override {
		requestStop(StopMode::Immediate);
		wait();
	}

	NodeGroupExecutor(const NodeGroupExecutor&) = delete;
	NodeGroupExecutor& operator=(const NodeGroupExecutor&) = delete;
	NodeGroupExecutor(NodeGroupExecutor&&) = delete;
	NodeGroupExecutor& operator=(NodeGroupExecutor&&) = delete;

	[[nodiscard]] core::Result<TaskHandle<FrameResult>> submitScoped(
		pipeline::PipelinePacket input,
		std::shared_ptr<ExecutionScope> scope,
		CompletionCallback<FrameResult> callback = {}) override {
		if (scope && scope->cancelRequested()) {
			return failure<TaskHandle<FrameResult>>(
				core::StatusCode::Cancelled, "execution scope was cancelled");
		}
		const auto deadline = taskDeadlineForInput(input, options_.taskTimeout);
		std::size_t slotIndex = 0;
		TaskHandle<FrameResult> handle;
		{
			std::unique_lock lock(executorMutex_);
			if (!accepting_) {
				return failure<TaskHandle<FrameResult>>(
					core::StatusCode::InvalidState,
					"executor has stopped accepting tasks");
			}
			const auto hasSpace = [this] { return inFlight_ < slots_.size(); };
			if (options_.queueFullPolicy == QueueFullPolicy::Block && !hasSpace()) {
				if (deliveryThread_.get_id() == std::this_thread::get_id()) {
					return failure<TaskHandle<FrameResult>>(
						core::StatusCode::InvalidState,
						"completion callback cannot block on its own executor capacity");
				}
				if (!waitForEntry(spaceReady_, lock, deadline,
						[&] { return !accepting_ || hasSpace(); })) {
					return failure<TaskHandle<FrameResult>>(
						core::StatusCode::DeadlineExceeded,
						"task deadline expired while waiting for executor capacity");
				}
				if (!accepting_) {
					return failure<TaskHandle<FrameResult>>(
						core::StatusCode::InvalidState,
						"executor has stopped accepting tasks");
				}
				if (scope && scope->cancelRequested()) {
					return failure<TaskHandle<FrameResult>>(
						core::StatusCode::Cancelled, "execution scope was cancelled");
				}
			}
			if (deadlineExceeded(deadline)) {
				return failure<TaskHandle<FrameResult>>(
					core::StatusCode::DeadlineExceeded,
					"task deadline expired before submission");
			}
			if (!hasSpace()) {
				return failure<TaskHandle<FrameResult>>(
					core::StatusCode::QueueFull,
					"executor maxInFlight reached its capacity");
			}

			slotIndex = free_.front();
			free_.pop_front();
			auto lease = scope ? scope->acquire() : ExecutionScope::Lease{};
			Task task(nextTaskId_, GroupTaskInput{input.executionId()},
				std::move(callback), deadline, std::move(lease));
			task.markRunning();
			handle = task.handle();
			slots_[slotIndex].task.emplace(std::move(task));
			if (preserveSubmissionOrder_) {
				deliveryOrder_.push_back(slotIndex);
			}
			++nextTaskId_;
			++inFlight_;
		}

		auto packet = std::make_shared<const pipeline::PipelinePacket>(std::move(input));
		if (activeGroupIndices_.size() == 1) {
			launchSingleGroup(slotIndex, std::move(packet), std::move(scope), deadline);
		} else {
			launchDag(slotIndex, std::move(packet), std::move(scope), deadline);
		}
		return core::Result<TaskHandle<FrameResult>>::success(std::move(handle));
	}

	void requestStop(StopMode mode = StopMode::Graceful) noexcept override {
		{
			std::lock_guard lock(executorMutex_);
			accepting_ = false;
			if (mode == StopMode::Immediate) {
				immediateStop_.store(true, std::memory_order_release);
				for (auto& slot : slots_) {
					if (slot.task) {
						slot.task->requestCancellation();
					}
				}
				if (delivering_) {
					delivering_->requestCancellation();
				}
			}
		}
		completionReady_.notify_all();
		spaceReady_.notify_all();
	}

	void wait() noexcept override {
		requestStop(StopMode::Graceful);
		std::lock_guard lock(joinMutex_);
		if (finished_) {
			return;
		}
		if (deliveryThread_.joinable() &&
			deliveryThread_.get_id() != std::this_thread::get_id()) {
			deliveryThread_.join();
		}
		finished_ = true;
	}

private:
	struct GroupTaskInput {
		std::uint64_t executionIdValue = 0;
		[[nodiscard]] std::uint64_t executionId() const noexcept { return executionIdValue; }
	};
	using Task = ExecutorTask<FrameResult, GroupTaskInput>;
	using Clock = std::chrono::steady_clock;

	struct Slot {
		std::optional<Task> task;
		std::optional<core::Result<FrameResult>> result;
	};

	struct FrameRun : public std::enable_shared_from_this<FrameRun> {
		std::size_t slotIndex = 0;
		std::shared_ptr<ExecutionScope> scope;
		TaskDeadline deadline;

		std::mutex runMutex;
		std::shared_ptr<const pipeline::PipelinePacket> packet;
		std::vector<std::shared_ptr<const void>> outputs;
		std::vector<pipeline::GroupExecutionRecord> records;
		std::vector<std::size_t> remainingPredecessors;
		std::vector<Clock::time_point> readyTimes;
		std::vector<Clock::time_point> startTimes;
		std::vector<core::Status> upstreamFailure;
		std::size_t pendingGroups = 0;
		bool finalized = false;
	};

	NodeGroupExecutor(
		Spec spec,
		std::vector<pipeline::detail::GroupDispatchFn> dispatchFns,
		std::vector<std::size_t> activeGroupIndices,
		NodeGroupExecutorOptions options)
		: spec_(std::move(spec)),
		  dispatchFns_(std::move(dispatchFns)),
		  activeGroupIndices_(std::move(activeGroupIndices)),
		  options_(std::move(options)),
		  slots_(options_.maxInFlight),
		  preserveSubmissionOrder_(options_.preserveSubmissionOrder) {
		for (std::size_t i = 0; i < slots_.size(); ++i) {
			free_.push_back(i);
		}
		deliveryThread_ = std::thread([this] { runDelivery(); });
	}

	template<typename T>
	[[nodiscard]] static core::Result<T> failure(core::StatusCode code, std::string message) {
		return core::Result<T>::failure(core::Status::error(code, std::move(message)));
	}

	[[nodiscard]] static double elapsedMs(Clock::time_point start, Clock::time_point end) noexcept {
		return std::chrono::duration<double, std::milli>(end - start).count();
	}

	[[nodiscard]] bool isCancelled(const std::shared_ptr<ExecutionScope>& scope) const noexcept {
		return immediateStop_.load(std::memory_order_acquire) ||
			(scope && scope->cancelRequested());
	}

	[[nodiscard]] bool validateContributions(
		const pipeline::NodeGroupInfo<ItemId>& group,
		const Contributions& contributions) const noexcept {
		if (contributions.size() != group.ownedItems.size()) {
			return false;
		}
		for (const auto& expected : group.ownedItems) {
			const auto count = std::count_if(contributions.begin(), contributions.end(),
				[&](const Contribution& contribution) {
					return contribution.itemId == expected;
				});
			if (count != 1) {
				return false;
			}
		}
		return true;
	}

	void launchSingleGroup(
		std::size_t slotIndex,
		std::shared_ptr<const pipeline::PipelinePacket> packet,
		std::shared_ptr<ExecutionScope> scope,
		TaskDeadline deadline) noexcept {
		const std::size_t groupIndex = activeGroupIndices_[0];
		const auto& group = spec_.plan_->groups[groupIndex];
		const auto startTime = Clock::now();

		auto completeSingle = [this, slotIndex, groupIndex, startTime](
			core::Result<std::shared_ptr<const void>> outputResult) noexcept {
			const auto finishTime = Clock::now();
			const auto& groupInfo = spec_.plan_->groups[groupIndex];
			FrameResult frameResult;
			pipeline::GroupExecutionRecord record;
			record.groupName = groupInfo.name;
			record.executorKey = groupInfo.executorKey;
			record.waitMilliseconds = 0.0;
			record.executionMilliseconds = elapsedMs(startTime, finishTime);

			if (outputResult && groupInfo.isContribution) {
				const auto& contributions =
					*static_cast<const Contributions*>(outputResult.value().get());
				if (!validateContributions(groupInfo, contributions)) {
					outputResult = core::Result<std::shared_ptr<const void>>::failure(
						core::Status::error(core::StatusCode::InvalidArgument,
							"contribution group '" + groupInfo.name +
							"' returned contributions that do not match its declared owned items"));
				} else {
					frameResult.contributions = contributions;
				}
			}

			if (outputResult) {
				record.state = pipeline::GroupState::Succeeded;
				record.status = core::Status::ok();
			} else if (outputResult.status().code() == core::StatusCode::Cancelled) {
				record.state = pipeline::GroupState::Cancelled;
				record.status = outputResult.status();
			} else {
				record.state = pipeline::GroupState::Failed;
				record.status = outputResult.status();
			}
			frameResult.groups.push_back(std::move(record));
			finishFrameRun(slotIndex, core::Result<FrameResult>::success(std::move(frameResult)));
		};

		if (isCancelled(scope)) {
			packet.reset();
			completeSingle(core::Result<std::shared_ptr<const void>>::failure(
				core::Status::error(core::StatusCode::Cancelled, "task was cancelled")));
			return;
		}
		if (deadlineExceeded(deadline)) {
			packet.reset();
			completeSingle(core::Result<std::shared_ptr<const void>>::failure(
				core::Status::error(core::StatusCode::DeadlineExceeded,
					"task deadline expired before group dispatch")));
			return;
		}

		pipeline::GroupExecutionContext context{
			std::move(packet),
			[this, scope]() noexcept { return isCancelled(scope); }
		};

		core::Result<void> dispatched = core::Result<void>::success();
		try {
			dispatched = dispatchFns_[groupIndex](
				context, {}, scope, completeSingle);
		} catch (const std::exception& error) {
			dispatched = core::Result<void>::failure(core::Status::error(
				core::StatusCode::Internal,
				std::string("group dispatch threw an exception: ") + error.what()));
		} catch (...) {
			dispatched = core::Result<void>::failure(core::Status::error(
				core::StatusCode::Internal,
				"group dispatch threw an unknown exception"));
		}
		context.packet.reset();
		if (!dispatched) {
			completeSingle(core::Result<std::shared_ptr<const void>>::failure(
				dispatched.status()));
		}
	}

	void launchDag(
		std::size_t slotIndex,
		std::shared_ptr<const pipeline::PipelinePacket> packet,
		std::shared_ptr<ExecutionScope> scope,
		TaskDeadline deadline) noexcept {
		const auto& groups = spec_.plan_->groups;
		const auto totalGroups = groups.size();
		const auto now = Clock::now();

		auto run = std::make_shared<FrameRun>();
		run->slotIndex = slotIndex;
		run->scope = std::move(scope);
		run->deadline = deadline;
		run->packet = std::move(packet);
		run->outputs.resize(totalGroups);
		run->records.resize(totalGroups);
		run->remainingPredecessors.resize(totalGroups, 0);
		run->readyTimes.resize(totalGroups, now);
		run->startTimes.resize(totalGroups, now);
		run->upstreamFailure.resize(totalGroups);
		run->pendingGroups = activeGroupIndices_.size();

		std::vector<std::size_t> roots;
		for (const auto index : activeGroupIndices_) {
			run->records[index].groupName = groups[index].name;
			run->records[index].executorKey = groups[index].executorKey;
			run->records[index].state = pipeline::GroupState::Pending;
			run->remainingPredecessors[index] = groups[index].predecessors.size();
			if (run->remainingPredecessors[index] == 0) {
				run->records[index].state = pipeline::GroupState::Ready;
				run->readyTimes[index] = now;
				roots.push_back(index);
			}
		}

		dispatchBatch(std::move(run), roots);
	}

	void dispatchBatch(
		std::shared_ptr<FrameRun> run,
		std::span<const std::size_t> readyGroups) noexcept {
		const auto& groups = spec_.plan_->groups;
		for (const auto groupIndex : readyGroups) {
			if (isCancelled(run->scope)) {
				onGroupComplete(run, groupIndex,
					core::Result<std::shared_ptr<const void>>::failure(
						core::Status::error(core::StatusCode::Cancelled, "task was cancelled")));
				continue;
			}
			if (deadlineExceeded(run->deadline)) {
				onGroupComplete(run, groupIndex,
					core::Result<std::shared_ptr<const void>>::failure(
						core::Status::error(core::StatusCode::DeadlineExceeded,
							"task deadline expired before group dispatch")));
				continue;
			}

			std::vector<std::shared_ptr<const void>> inputValues;
			std::shared_ptr<const pipeline::PipelinePacket> packet;
			{
				std::lock_guard lock(run->runMutex);
				const auto startTime = Clock::now();
				run->startTimes[groupIndex] = startTime;
				run->records[groupIndex].state = pipeline::GroupState::Running;
				run->records[groupIndex].waitMilliseconds =
					elapsedMs(run->readyTimes[groupIndex], startTime);
				inputValues.reserve(groups[groupIndex].inputGroups.size());
				for (const auto inputGroup : groups[groupIndex].inputGroups) {
					inputValues.push_back(run->outputs[inputGroup]);
				}
				packet = run->packet;
			}

			pipeline::GroupExecutionContext context{
				std::move(packet),
				[this, scope = run->scope]() noexcept { return isCancelled(scope); }
			};

			core::Result<void> dispatched = core::Result<void>::success();
			try {
				dispatched = dispatchFns_[groupIndex](
					context,
					inputValues,
					run->scope,
					[this, run, groupIndex](core::Result<std::shared_ptr<const void>> result) noexcept {
						onGroupComplete(run, groupIndex, std::move(result));
					});
			} catch (const std::exception& error) {
				dispatched = core::Result<void>::failure(core::Status::error(
					core::StatusCode::Internal,
					std::string("group dispatch threw an exception: ") + error.what()));
			} catch (...) {
				dispatched = core::Result<void>::failure(core::Status::error(
					core::StatusCode::Internal,
					"group dispatch threw an unknown exception"));
			}
			context.packet.reset();
			inputValues.clear();
			if (!dispatched) {
				onGroupComplete(run, groupIndex,
					core::Result<std::shared_ptr<const void>>::failure(dispatched.status()));
			}
		}
	}

	void onGroupComplete(
		const std::shared_ptr<FrameRun>& run,
		std::size_t groupIndex,
		core::Result<std::shared_ptr<const void>> result) noexcept {
		const auto finishTime = Clock::now();
		const auto& groups = spec_.plan_->groups;

		std::vector<std::size_t> nextToDispatch;
		std::shared_ptr<const pipeline::PipelinePacket> packetToRelease;
		std::optional<FrameResult> completedFrame;

		{
			std::lock_guard lock(run->runMutex);
			const auto& groupInfo = groups[groupIndex];
			auto& record = run->records[groupIndex];
			if (record.state == pipeline::GroupState::Running) {
				record.executionMilliseconds = elapsedMs(run->startTimes[groupIndex], finishTime);
			}

			if (result && groupInfo.isContribution) {
				const auto& contributions =
					*static_cast<const Contributions*>(result.value().get());
				if (!validateContributions(groupInfo, contributions)) {
					result = core::Result<std::shared_ptr<const void>>::failure(
						core::Status::error(core::StatusCode::InvalidArgument,
							"contribution group '" + groupInfo.name +
							"' returned contributions that do not match its declared owned items"));
				}
			}

			if (result) {
				record.state = pipeline::GroupState::Succeeded;
				record.status = core::Status::ok();
				run->outputs[groupIndex] = std::move(result).value();
			} else if (result.status().code() == core::StatusCode::Cancelled) {
				record.state = pipeline::GroupState::Cancelled;
				record.status = result.status();
			} else {
				record.state = pipeline::GroupState::Failed;
				record.status = result.status();
			}

			--run->pendingGroups;

			std::vector<std::size_t> completedStack{groupIndex};
			while (!completedStack.empty()) {
				const auto current = completedStack.back();
				completedStack.pop_back();
				const bool currentSucceeded =
					run->records[current].state == pipeline::GroupState::Succeeded;
				for (const auto successor : groups[current].successors) {
					if (!spec_.plan_->activeGroups[successor]) {
						continue;
					}
					if (!currentSucceeded && run->upstreamFailure[successor].isOk()) {
						run->upstreamFailure[successor] = run->records[current].status;
					}
					if (--run->remainingPredecessors[successor] == 0) {
						if (!run->upstreamFailure[successor].isOk()) {
							run->records[successor].state =
								run->upstreamFailure[successor].code() == core::StatusCode::Cancelled
									? pipeline::GroupState::Cancelled
									: pipeline::GroupState::Skipped;
							run->records[successor].status = run->upstreamFailure[successor];
							--run->pendingGroups;
							completedStack.push_back(successor);
						} else {
							run->records[successor].state = pipeline::GroupState::Ready;
							run->readyTimes[successor] = finishTime;
							nextToDispatch.push_back(successor);
						}
					}
				}
			}

			if (run->pendingGroups == 0 && !run->finalized) {
				run->finalized = true;
				packetToRelease = std::move(run->packet);

				FrameResult frameResult;
				frameResult.groups.reserve(activeGroupIndices_.size());
				for (const auto index : activeGroupIndices_) {
					frameResult.groups.push_back(std::move(run->records[index]));
					if (groups[index].isContribution &&
						frameResult.groups.back().state == pipeline::GroupState::Succeeded &&
						run->outputs[index]) {
						const auto& contributions =
							*static_cast<const Contributions*>(run->outputs[index].get());
						frameResult.contributions.insert(
							frameResult.contributions.end(),
							contributions.begin(),
							contributions.end());
					}
				}
				run->outputs.clear();
				completedFrame.emplace(std::move(frameResult));
			}
		}

		// Release the shared PipelinePacket outside runMutex and before frame delivery.
		packetToRelease.reset();

		if (completedFrame) {
			finishFrameRun(run->slotIndex,
				core::Result<FrameResult>::success(std::move(*completedFrame)));
		} else if (!nextToDispatch.empty()) {
			dispatchBatch(run, nextToDispatch);
		}
	}

	void finishFrameRun(std::size_t slotIndex, core::Result<FrameResult> result) noexcept {
		{
			std::lock_guard lock(executorMutex_);
			slots_[slotIndex].result.emplace(std::move(result));
			if (!preserveSubmissionOrder_) {
				deliveryOrder_.push_back(slotIndex);
			}
		}
		completionReady_.notify_one();
	}

	void runDelivery() noexcept {
		for (;;) {
			std::unique_lock lock(executorMutex_);
			completionReady_.wait(lock, [this] {
				return (!accepting_ && inFlight_ == 0) ||
					(!deliveryOrder_.empty() && slots_[deliveryOrder_.front()].result.has_value());
			});
			if (!accepting_ && inFlight_ == 0) {
				return;
			}
			const auto next = deliveryOrder_.front();
			deliveryOrder_.pop_front();
			auto task = std::move(*slots_[next].task);
			auto result = std::move(*slots_[next].result);
			slots_[next].task.reset();
			slots_[next].result.reset();
			delivering_ = &task;
			lock.unlock();

			if (task.cancellationRequested()) {
				result = core::Result<FrameResult>::failure(core::Status::error(
					core::StatusCode::Cancelled, "task was cancelled"));
			}
			task.complete(std::move(result));

			lock.lock();
			delivering_ = nullptr;
			--inFlight_;
			free_.push_back(next);
			lock.unlock();
			spaceReady_.notify_all();
		}
	}

	Spec spec_;
	std::vector<pipeline::detail::GroupDispatchFn> dispatchFns_;
	std::vector<std::size_t> activeGroupIndices_;
	const NodeGroupExecutorOptions options_;

	std::vector<Slot> slots_;
	std::deque<std::size_t> free_;
	std::deque<std::size_t> deliveryOrder_;
	const bool preserveSubmissionOrder_;

	std::mutex executorMutex_;
	std::condition_variable completionReady_;
	std::condition_variable spaceReady_;
	TaskId nextTaskId_ = 1;
	std::size_t inFlight_ = 0;
	Task* delivering_ = nullptr;
	bool accepting_ = true;
	std::atomic_bool immediateStop_{false};

	std::thread deliveryThread_;
	std::mutex joinMutex_;
	bool finished_ = false;
};

} // namespace visionRuntime::executor
