#pragma once

#include "camera/iCameraDevice.hpp"
#include "camera/iFrameSource.hpp"
#include "logs/logger.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace visionRuntime::camera::detail {

class CameraFrameReceiver {
public:
	CameraFrameReceiver(std::unique_ptr<ICameraDevice> device,
		CameraAcquisitionOptions acquisition,
		std::optional<std::chrono::milliseconds> noFrameTimeout,
		std::string_view name)
		: device_(std::move(device)), acquisition_(std::move(acquisition)),
		  noFrameTimeout_(noFrameTimeout), name_(name) {}

	~CameraFrameReceiver() {
		requestStop();
		wait();
	}

	[[nodiscard]] core::Result<void> start(FrameCallback callback) {
		std::scoped_lock lock(mutex_);
		if (started_) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidState, " source has already started"));
		}
		if (!callback) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument, "frame callback must not be empty"));
		}
		callback_ = std::move(callback);
		stopping_ = false;
		terminal_ = false;
		{
			std::lock_guard watchLock(watchMutex_);
			lastFrame_ = std::chrono::steady_clock::now();
		}
		auto started = device_->startAcquisition(acquisition_,
			[this](core::Result<vision::Frame> frame) {
				{
					std::lock_guard watchLock(watchMutex_);
					lastFrame_ = std::chrono::steady_clock::now();
				}
				watchReady_.notify_all();
				std::lock_guard deliveryLock(deliveryMutex_);
				if (terminal_ || stopping_) {
					return;
				}
				if (!frame) {
					terminal_ = true;
					watchReady_.notify_all();
				}
				deliver(std::move(frame));
			});
		if (!started) {
			return started;
		}
		started_ = true;
		if (noFrameTimeout_) {
			try {
				watchThread_ = std::thread([this] { watchFrames(); });
			} catch (const std::exception& exception) {
				requestStop();
				device_->wait();
				auto status = core::Status::error(core::StatusCode::ResourceExhausted,
					std::string("failed to start camera watchdog: ") + exception.what());
				logs::report(status);
				return core::Result<void>::failure(std::move(status));
			}
		}
		return core::Result<void>::success();
	}

	void requestStop() noexcept {
		stopping_ = true;
		watchReady_.notify_all();
		device_->requestStop();
	}

	void wait() noexcept {
		device_->wait();
		stopping_ = true;
		watchReady_.notify_all();
		std::lock_guard joinLock(joinMutex_);
		if (watchThread_.joinable() && watchThread_.get_id() != std::this_thread::get_id()) {
			watchThread_.join();
		}
	}

	[[nodiscard]] bool isRunning() const noexcept { return device_->isAcquiring(); }
	[[nodiscard]] ICameraDevice* cameraDevice() const noexcept { return device_.get(); }

	[[nodiscard]] FrameSourceInfo info() const {
		return {
			.outputSpec = device_->outputSpec(),
			.expectedFrameCount = std::nullopt,
			.isFinite = false,
		};
	}

private:
	[[nodiscard]] core::Status error(core::StatusCode code, const char* message) const {
		return core::Status::error(code, std::string(name_) + message);
	}

	void deliver(core::Result<vision::Frame> frame) noexcept {
		try {
			callback_(std::move(frame));
		} catch (...) {
			logs::error(std::string(name_) + " callback threw an exception");
		}
	}

	void watchFrames() noexcept {
		std::unique_lock lock(watchMutex_);
		while (!stopping_ && !terminal_) {
			const auto observed = lastFrame_;
			if (watchReady_.wait_until(lock, observed + *noFrameTimeout_,
				[this, observed] { return stopping_ || terminal_ || lastFrame_ != observed; })) {
				continue;
			}
			terminal_ = true;
			lock.unlock();
			device_->requestStop();
			std::lock_guard deliveryLock(deliveryMutex_);
			deliver(core::Result<vision::Frame>::failure(error(
				core::StatusCode::DeadlineExceeded,
				" delivered no frame before its silence timeout")));
			return;
		}
	}

	std::unique_ptr<ICameraDevice> device_;
	CameraAcquisitionOptions acquisition_;
	std::optional<std::chrono::milliseconds> noFrameTimeout_;
	std::string_view name_;
	std::mutex mutex_;
	bool started_ = false;
	FrameCallback callback_;
	std::atomic_bool stopping_{false};
	std::atomic_bool terminal_{false};
	std::mutex deliveryMutex_;
	std::mutex watchMutex_;
	std::condition_variable watchReady_;
	std::chrono::steady_clock::time_point lastFrame_;
	std::thread watchThread_;
	std::mutex joinMutex_;
};

} // namespace visionRuntime::camera::detail
