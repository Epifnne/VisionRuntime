#pragma once

#include "camera/cameraSourceOptions.hpp"
#include "camera/iCameraDevice.hpp"
#include "camera/iFrameSource.hpp"

#include <memory>

namespace visionRuntime::camera {

// Positive periods prefer native camera windows, with software timing on
// Unsupported preparation unless workpiece isolation is required. Zero
// periods are software-only and incompatible with required isolation.
class TimedTriggerSource final : public IFrameSource {
public:
	[[nodiscard]] bool failureIsTerminal(
		const core::Status&) const noexcept override { return true; }
	[[nodiscard]] static core::Result<std::unique_ptr<TimedTriggerSource>> create(
		std::unique_ptr<ICameraDevice> device,
		TimedTriggerSourceOptions options = {});

	~TimedTriggerSource() override;

	TimedTriggerSource(const TimedTriggerSource&) = delete;
	TimedTriggerSource& operator=(const TimedTriggerSource&) = delete;
	TimedTriggerSource(TimedTriggerSource&&) = delete;
	TimedTriggerSource& operator=(TimedTriggerSource&&) = delete;

	core::Result<void> start(FrameCallback callback) override;
	// Idempotent window controls. End prevents new triggers; software responses
	// already in flight still arrive and must drain before the next begin.
	// Call these blocking controls outside frame callbacks.
	core::Result<void> beginCapture();
	core::Result<void> endCapture();
	[[nodiscard]] bool usesCameraTiming() const noexcept;
	void requestStop() noexcept override;
	void wait() noexcept override;
	[[nodiscard]] bool isRunning() const noexcept override;
	[[nodiscard]] FrameSourceInfo info() const override;
	[[nodiscard]] ICameraDevice* cameraDevice() const noexcept override;

private:
	class Impl;

	explicit TimedTriggerSource(std::unique_ptr<Impl> impl) noexcept;

	std::unique_ptr<Impl> impl_;
};

} // namespace visionRuntime::camera
