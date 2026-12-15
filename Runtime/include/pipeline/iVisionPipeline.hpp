#pragma once

#include "core/result.hpp"
#include "pipeline/pipelinePacket.hpp"

namespace visionRuntime::pipeline {

template<typename ResultType, typename InputType = PipelinePacket>
class IVisionPipeline {
public:
	virtual ~IVisionPipeline() = default;

	[[nodiscard]] virtual core::Result<ResultType> run(
		InputType input) = 0;
	virtual void finishBatch() noexcept {}
};

} // namespace visionRuntime::pipeline