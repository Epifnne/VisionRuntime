#pragma once

#include "camera/iCameraDevice.hpp"
#include "camera/iFrameSource.hpp"
#include "camera/sourceFault.hpp"
#include "core/result.hpp"
#include "core/status.hpp"
#include "executor/frameOutcome.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/taskHandle.hpp"
#include "pipeline/frameIdentity.hpp"
#include "vision/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace visionRuntime::runtime {

struct SessionSummary {
	std::size_t received = 0;
	std::size_t submitted = 0;
	std::size_t completed = 0;
	std::size_t failed = 0;
	std::size_t dropped = 0;
	std::size_t sourceFailures = 0;
	std::vector<std::size_t> receivedPerSource;
	std::vector<std::size_t> droppedPerSource;
	std::uint64_t missingFrames = 0;
	std::vector<std::uint64_t> missingPerSource;
	std::size_t rejected = 0;
	std::size_t expired = 0;
	std::string lastError{};
};

struct SessionObservers {
	std::function<void(std::uint32_t, const vision::Frame&)> frame{};
	std::function<void(const camera::SourceFault&)> sourceFault{};
	std::function<void(
		executor::FrameOutcome,
		const pipeline::FrameIdentity&,
		std::optional<executor::TaskId>,
		const core::Status&)> outcome{};
};

class ISession {
public:
	virtual ~ISession() = default;

	[[nodiscard]] virtual core::Result<void> start() = 0;
	virtual void requestStop(
		executor::StopMode mode = executor::StopMode::Graceful) noexcept = 0;
	virtual SessionSummary wait() = 0;
	[[nodiscard]] virtual SessionSummary currentSummary() const = 0;
	[[nodiscard]] virtual bool stopRequested() const = 0;
	[[nodiscard]] virtual bool isRunning() const = 0;
	[[nodiscard]] virtual std::size_t sourceCount() const noexcept = 0;
	[[nodiscard]] virtual camera::IFrameSource* source(std::size_t index) const noexcept = 0;
	[[nodiscard]] virtual bool hasSource(std::size_t index) const noexcept {
		return index < sourceCount();
	}
	[[nodiscard]] virtual camera::ICameraDevice* cameraDevice(
		std::size_t index) const noexcept {
		auto* frameSource = source(index);
		return frameSource != nullptr ? frameSource->cameraDevice() : nullptr;
	}
	[[nodiscard]] virtual bool allowsDirectTrigger(std::size_t index) const noexcept = 0;
	[[nodiscard]] virtual core::Result<void> addSessionObservers(
		SessionObservers observers) = 0;
};

} // namespace visionRuntime::runtime
