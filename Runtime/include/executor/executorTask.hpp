#pragma once

#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/taskDeadline.hpp"
#include "executor/taskHandle.hpp"
#include "logs/logger.hpp"
#include "pipeline/pipelinePacket.hpp"

#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace visionRuntime::executor {

template<typename ResultType, typename InputType = pipeline::PipelinePacket>
class ExecutorTask {
public:
	ExecutorTask(
		TaskId id,
		InputType input,
		CompletionCallback<ResultType> callback = {},
		TaskDeadline deadline = {},
		ExecutionScope::Lease scopeLease = {})
		: id_(id),
		  executionId_(extractExecutionId(input)),
		  input_(std::move(input)),
		  callback_(std::move(callback)),
		  deadline_(deadline),
		  scopeLease_(std::move(scopeLease)),
		  state_(std::make_shared<detail::TaskSharedState<ResultType>>()) {}

	ExecutorTask(const ExecutorTask&) = delete;
	ExecutorTask& operator=(const ExecutorTask&) = delete;
	ExecutorTask(ExecutorTask&&) noexcept = default;
	ExecutorTask& operator=(ExecutorTask&&) noexcept = default;

	[[nodiscard]] TaskId id() const noexcept { return id_; }
	[[nodiscard]] std::uint64_t executionId() const noexcept { return executionId_; }
	[[nodiscard]] bool expired() const noexcept {
		return deadlineExceeded(deadline_);
	}
	[[nodiscard]] InputType& input() noexcept { return input_; }
	[[nodiscard]] const InputType& input() const noexcept { return input_; }
	[[nodiscard]] InputType& packet() noexcept
		requires std::is_same_v<InputType, pipeline::PipelinePacket> {
		return input_;
	}
	[[nodiscard]] const InputType& packet() const noexcept
		requires std::is_same_v<InputType, pipeline::PipelinePacket> {
		return input_;
	}
	[[nodiscard]] TaskHandle<ResultType> handle() const {
		return TaskHandle<ResultType>(id_, state_);
	}
	[[nodiscard]] bool cancellationRequested() const noexcept {
		return state_->cancelRequested.load() || scopeLease_.cancelRequested();
	}

	void markRunning() noexcept {
		state_->state.store(TaskState::Running);
	}

	void requestCancellation() noexcept {
		state_->cancelRequested.store(true);
	}

	void complete(core::Result<ResultType> result) noexcept {
		if (result && expired()) {
			result = core::Result<ResultType>::failure(core::Status::error(
				core::StatusCode::DeadlineExceeded,
				"task exceeded its capture-to-delivery deadline"));
		}
		if (result) {
			state_->state.store(TaskState::Completed);
		} else if (result.status().code() == core::StatusCode::Cancelled) {
			state_->state.store(TaskState::Cancelled);
		} else {
			state_->state.store(TaskState::Failed);
		}
		state_->promise.set_value(std::move(result));
		if (callback_) {
			try {
				callback_(id_, state_->future.get());
			} catch (...) {
				logs::error("task completion callback threw an exception");
			}
		}
		scopeLease_.reset();
	}

private:
	[[nodiscard]] static std::uint64_t extractExecutionId(const InputType& input) noexcept {
		if constexpr (requires { input.executionId(); }) {
			return input.executionId();
		} else {
			return 0;
		}
	}

	TaskId id_;
	std::uint64_t executionId_;
	InputType input_;
	CompletionCallback<ResultType> callback_;
	TaskDeadline deadline_;
	ExecutionScope::Lease scopeLease_;
	std::shared_ptr<detail::TaskSharedState<ResultType>> state_;
};

} // namespace visionRuntime::executor