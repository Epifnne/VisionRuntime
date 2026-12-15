#pragma once

#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/taskHandle.hpp"
#include "pipeline/pipelinePacket.hpp"

#include <memory>
#include <utility>

namespace visionRuntime::executor {

enum class StopMode {
	Graceful,
	Immediate
};

template<typename ResultType, typename InputType = pipeline::PipelinePacket>
class IPipelineExecutor {
public:
	virtual ~IPipelineExecutor() = default;

	[[nodiscard]] virtual core::Result<TaskHandle<ResultType>> submit(
		InputType input,
		CompletionCallback<ResultType> callback = {}) {
		return submitScoped(std::move(input), nullptr, std::move(callback));
	}
	[[nodiscard]] virtual core::Result<TaskHandle<ResultType>> submitScoped(
		InputType input,
		std::shared_ptr<ExecutionScope> scope,
		CompletionCallback<ResultType> callback = {}) = 0;
	virtual void requestStop(StopMode mode = StopMode::Graceful) noexcept = 0;
	virtual void wait() noexcept = 0;
};

} // namespace visionRuntime::executor