#pragma once

#include "core/completionDispatcher.hpp"
#include "core/result.hpp"
#include "executor/executorOptions.hpp"
#include "executor/executorTask.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "pipeline/iVisionPipeline.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace visionRuntime::executor {

template<typename ResultType, typename InputType = pipeline::PipelinePacket>
class SerialPipelineExecutor final : public IPipelineExecutor<ResultType, InputType> {
public:
	explicit SerialPipelineExecutor(
		std::unique_ptr<pipeline::IVisionPipeline<ResultType, InputType>> pipeline,
		ExecutorOptions options = {})
		: pipeline_(std::move(pipeline)),
		  queueCapacity_(options.queueCapacity),
		  queueFullPolicy_(options.queueFullPolicy),
		  taskTimeout_(options.taskTimeout),
		  completionDispatcher_(options.queueCapacity) {
		runnerThread_ = std::thread([this] { runTasks(); });
	}

	SerialPipelineExecutor(
		std::unique_ptr<pipeline::IVisionPipeline<ResultType, InputType>> pipeline,
		std::size_t queueCapacity)
		: SerialPipelineExecutor(
			std::move(pipeline), ExecutorOptions{queueCapacity}) {}

	~SerialPipelineExecutor() override {
		requestStop(StopMode::Immediate);
		wait();
	}

	SerialPipelineExecutor(const SerialPipelineExecutor&) = delete;
	SerialPipelineExecutor& operator=(const SerialPipelineExecutor&) = delete;
	SerialPipelineExecutor(SerialPipelineExecutor&&) = delete;
	SerialPipelineExecutor& operator=(SerialPipelineExecutor&&) = delete;

	[[nodiscard]] core::Result<TaskHandle<ResultType>> submitScoped(
		InputType input,
		std::shared_ptr<ExecutionScope> scope,
		CompletionCallback<ResultType> callback = {}) override {
		std::unique_lock lock(queueMutex_);
		if (!pipeline_) {
			return submitFailure(core::StatusCode::InvalidState,
				"executor requires a pipeline");
		}
		if (queueCapacity_ == 0) {
			return submitFailure(core::StatusCode::InvalidArgument,
				"executor queue capacity must be greater than zero");
		}
		if (taskTimeout_ &&
			(taskTimeout_->count() <= 0 || taskTimeout_->count() > 86400000)) {
			return submitFailure(core::StatusCode::InvalidArgument,
				"task timeout must be in [1, 86400000] milliseconds");
		}
		if (scope && scope->cancelRequested()) {
			return submitFailure(core::StatusCode::Cancelled,
				"execution scope was cancelled");
		}
		const auto deadline = taskDeadlineForInput(input, taskTimeout_);
		if (!accepting_) {
			return submitFailure(core::StatusCode::InvalidState,
				"executor has stopped accepting tasks");
		}
		if (queueFullPolicy_ == QueueFullPolicy::Block) {
			if (!waitForEntry(queueSpaceAvailable_, lock, deadline, [this] {
				return !accepting_ || taskQueue_.size() < queueCapacity_;
			})) {
				return submitFailure(core::StatusCode::DeadlineExceeded,
					"task deadline expired while waiting for queue space");
			}
			if (!accepting_) {
				return submitFailure(core::StatusCode::InvalidState,
					"executor has stopped accepting tasks");
			}
			if (scope && scope->cancelRequested()) {
				return submitFailure(core::StatusCode::Cancelled,
					"execution scope was cancelled");
			}
		}
		if (deadlineExceeded(deadline)) {
			return submitFailure(core::StatusCode::DeadlineExceeded,
				"task deadline expired before submission");
		}
		if (taskQueue_.size() >= queueCapacity_) {
			return submitFailure(core::StatusCode::QueueFull,
				"executor queue reached its capacity");
		}

		const auto taskId = nextTaskId_.fetch_add(1);
		auto lease = scope ? scope->acquire() : ExecutionScope::Lease{};
		Task task(taskId, std::move(input), std::move(callback), deadline, std::move(lease));
		auto handle = task.handle();
		taskQueue_.push_back(std::move(task));
		queueReady_.notify_one();
		return core::Result<TaskHandle<ResultType>>::success(
			std::move(handle));
	}

	void requestStop(StopMode mode = StopMode::Graceful) noexcept override {
		{
			std::lock_guard lock(queueMutex_);
			accepting_ = false;
			stopRequested_ = true;
			if (mode == StopMode::Immediate) {
				if (runningTask_ != nullptr) {
					runningTask_->requestCancellation();
				}
				for (auto& task : taskQueue_) {
					task.requestCancellation();
				}
			}
		}

		queueReady_.notify_all();
		queueSpaceAvailable_.notify_all();
	}

	void wait() noexcept override {
		requestStop();
		joinRunner();
		completionDispatcher_.closeInput();
		completionDispatcher_.wait();
		if (pipeline_) {
			pipeline_->finishBatch();
		}
	}

private:
	using Task = ExecutorTask<ResultType, InputType>;

	[[nodiscard]] static core::Result<TaskHandle<ResultType>> submitFailure(
		core::StatusCode code,
		const char* message) {
		return core::Result<TaskHandle<ResultType>>::failure(
			core::Status::error(code, message));
	}

	[[nodiscard]] static core::Result<ResultType> cancelledResult(const char* message) {
		return core::Result<ResultType>::failure(
			core::Status::error(core::StatusCode::Cancelled, message));
	}

	void runTasks() noexcept {
		for (;;) {
			std::optional<Task> task;
			{
				std::unique_lock lock(queueMutex_);
				queueReady_.wait(lock, [this] {
					return stopRequested_ || !taskQueue_.empty();
				});
				if (stopRequested_ && taskQueue_.empty()) {
					break;
				}

				task.emplace(std::move(taskQueue_.front()));
				taskQueue_.pop_front();
				runningTask_ = &*task;
			}
			queueSpaceAvailable_.notify_one();

			if (task->cancellationRequested()) {
				queueCompletion(std::move(*task), cancelledResult("task was cancelled"));
			} else {
				task->markRunning();
				auto result = task->expired()
					? core::Result<ResultType>::failure(core::Status::error(
						core::StatusCode::DeadlineExceeded,
						"task deadline expired before execution"))
					: execute(std::move(task->input()));
				if (task->cancellationRequested()) {
					result = cancelledResult("task was cancelled");
				}
				queueCompletion(std::move(*task), std::move(result));
			}

		}
	}

	[[nodiscard]] core::Result<ResultType> execute(
		InputType input) noexcept {
		try {
			return pipeline_->run(std::move(input));
		} catch (const std::exception& exception) {
			return core::Result<ResultType>::failure(core::Status::error(
				core::StatusCode::Internal,
				std::string("pipeline execution threw an exception: ") + exception.what()));
		} catch (...) {
			return core::Result<ResultType>::failure(core::Status::error(
				core::StatusCode::Internal,
				"pipeline execution threw an unknown exception"));
		}
	}

	void queueCompletion(Task&& task, core::Result<ResultType> result) noexcept {
		{
			std::lock_guard lock(queueMutex_);
			if (task.cancellationRequested()) {
				result = cancelledResult("task was cancelled");
			}
			runningTask_ = nullptr;
		}
		auto sharedTask = std::make_shared<Task>(std::move(task));
		static_cast<void>(completionDispatcher_.dispatch(
			std::move(result),
			[sharedTask = std::move(sharedTask)](auto delivered) {
				sharedTask->complete(std::move(delivered));
			}));
	}

	void joinRunner() noexcept {
		std::lock_guard lock(joinMutex_);
		if (runnerThread_.joinable() &&
			runnerThread_.get_id() != std::this_thread::get_id()) {
			runnerThread_.join();
		}
	}

	std::unique_ptr<pipeline::IVisionPipeline<ResultType, InputType>> pipeline_;
	const std::size_t queueCapacity_;
	const QueueFullPolicy queueFullPolicy_;
	const std::optional<std::chrono::milliseconds> taskTimeout_;
	std::atomic<TaskId> nextTaskId_{1};
	core::CompletionDispatcher<ResultType> completionDispatcher_;

	std::mutex queueMutex_;
	std::condition_variable queueReady_;
	std::condition_variable queueSpaceAvailable_;
	std::deque<Task> taskQueue_;
	Task* runningTask_ = nullptr;
	bool accepting_ = true;
	bool stopRequested_ = false;
	std::thread runnerThread_;
	std::mutex joinMutex_;
};

} // namespace visionRuntime::executor