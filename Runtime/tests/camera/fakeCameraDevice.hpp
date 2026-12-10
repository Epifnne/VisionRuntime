#pragma once

#include "camera/iCameraDevice.hpp"
#include "core/tensorBuffer.hpp"
#include "memory/cpuAllocator.hpp"

#include <atomic>
#include <cstddef>
#include <utility>

namespace visionRuntime::camera::test {

class FakeCameraDevice final : public ICameraDevice {
public:
	explicit FakeCameraDevice(bool supportsHardwareTrigger = false) {
		capabilities_.supportsHardwareTrigger = supportsHardwareTrigger;
	}

	core::Result<void> startAcquisition(CameraAcquisitionOptions options,
		FrameCallback callback) override {
		++startCount;
		lastOptions = options;
		if (failNextStart) {
			failNextStart = false;
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::Unavailable, "fake start failure"));
		}
		callback_ = std::move(callback);
		acquiring = true;
		return core::Result<void>::success();
	}

	void requestStop() noexcept override {
		++stopCount;
		acquiring = false;
	}

	void wait() noexcept override {
		++waitCount;
		acquiring = false;
		callback_ = {};
	}

	[[nodiscard]] bool isAcquiring() const noexcept override { return acquiring; }

	core::Result<void> softwareTrigger() override {
		++triggerCount;
		return core::Result<void>::failure(core::Status::error(
			core::StatusCode::Unsupported, "fake device has no trigger"));
	}

	[[nodiscard]] const CameraDeviceInfo& deviceInfo() const noexcept override {
		return deviceInfo_;
	}

	[[nodiscard]] const CameraCapabilities& capabilities() const noexcept override {
		return capabilities_;
	}

	[[nodiscard]] vision::FrameSpec outputSpec() const override {
		return {{vision::PixelFormat::Gray8}, 1, 1, core::Device::cpu()};
	}

	void emitFrame() {
		if (!callback_) {
			return;
		}
		auto buffer = memory::CpuAllocator{}.allocate(1);
		auto frame = vision::Frame::create(
			std::move(buffer).value(), 1, 1, vision::PixelFormat::Gray8);
		callback_(std::move(frame));
	}

	void emitError() {
		callback_(core::Result<vision::Frame>::failure(core::Status::error(
			core::StatusCode::Unavailable, "fake device disconnected")));
	}

	CameraAcquisitionOptions lastOptions;
	std::size_t startCount = 0;
	std::atomic_size_t stopCount{0};
	std::size_t waitCount = 0;
	std::size_t triggerCount = 0;
	bool failNextStart = false;
	std::atomic_bool acquiring{false};

private:
	FrameCallback callback_;
	CameraDeviceInfo deviceInfo_;
	CameraCapabilities capabilities_;
};

} // namespace visionRuntime::camera::test
