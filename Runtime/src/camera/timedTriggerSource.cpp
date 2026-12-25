#include "camera/timedTriggerSource.hpp"

#include "core/status.hpp"
#include "logs/logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace visionRuntime::camera {
namespace {

[[nodiscard]] core::Status error(core::StatusCode code, std::string message) {
	return core::Status::error(code, std::move(message));
}

} // namespace

class TimedTriggerSource::Impl {
public:
	Impl(std::unique_ptr<ICameraDevice> device, TimedTriggerSourceOptions options)
		: device_(std::move(device)), options_(options) {}

	~Impl() {
		requestStop();
		wait();
	}

	[[nodiscard]] core::Result<void> start(FrameCallback callback) {
		std::scoped_lock lifecycleLock(lifecycleMutex_);
		if (started_) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidState,
				"timed trigger source has already started"));
		}
		if (!callback) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidArgument,
				"frame callback must not be empty"));
		}

		{
			std::scoped_lock stateLock(stateMutex_);
			callback_ = std::move(callback);
			activated_ = false;
			stopRequested_ = false;
			responseDeadlines_.clear();
			terminal_ = false;
			capturing_ = false;
			nativeDeadline_.reset();
		}
		try {
			worker_ = std::jthread([this](std::stop_token) { run(); });
		} catch (const std::exception& exception) {
			callback_ = {};
			return core::Result<void>::failure(error(
				core::StatusCode::ResourceExhausted,
				std::string("failed to create timed trigger scheduling thread: ") +
					exception.what()));
		} catch (...) {
			callback_ = {};
			return core::Result<void>::failure(error(
				core::StatusCode::ResourceExhausted,
				"failed to create timed trigger scheduling thread"));
		}

		auto onFrame = [this](core::Result<vision::Frame> frame) {
			onDeviceFrame(std::move(frame));
		};
		auto acquired = core::Result<void>::failure(error(
			core::StatusCode::Unsupported, "zero interval uses software triggering"));
		if (options_.triggerInterval.count() > 0) {
			nativeTiming_ = true;
			const auto rate = 1000.0 / static_cast<double>(options_.triggerInterval.count());
			acquired = options_.requireWorkpieceIsolation
				? device_->startIsolatedTimedAcquisition(rate, onFrame)
				: device_->startTimedAcquisition(rate, onFrame);
		}
		if (!acquired && !options_.requireWorkpieceIsolation &&
			acquired.status().code() == core::StatusCode::Unsupported) {
			nativeTiming_ = false;
			logs::info(acquired.status().toString() + "; using timed software triggers");
			acquired = device_->capabilities().supportsSoftwareTrigger
				? device_->startAcquisition({
					.mode = AcquisitionMode::SoftwareTrigger,
					.frameRate = std::nullopt,
				}, onFrame)
				: core::Result<void>::failure(error(core::StatusCode::Unsupported,
					"camera supports neither native timed capture nor software triggering"));
		}
		if (!acquired) {
			nativeTiming_ = false;
			{
				std::scoped_lock stateLock(stateMutex_);
				stopRequested_ = true;
			}
			stateReady_.notify_all();
			worker_.join();
			callback_ = {};
			return acquired;
		}

		if (!options_.startPaused) {
			{
				std::scoped_lock stateLock(stateMutex_);
				capturing_ = true;
				if (nativeTiming_) {
					nativeDeadline_ = std::chrono::steady_clock::now() +
						options_.responseTimeout;
				}
			}
			if (nativeTiming_) {
				auto enabled = device_->setTimedCaptureEnabled(true);
				if (!enabled) {
					requestStop();
					worker_.join();
					device_->wait();
					callback_ = {};
					started_ = true;
					return enabled;
				}
			}
		}
		started_ = true;
		running_ = true;
		{
			std::scoped_lock stateLock(stateMutex_);
			activated_ = true;
		}
		stateReady_.notify_all();
		return core::Result<void>::success();
	}

	[[nodiscard]] core::Result<void> setCapturing(bool enabled) {
		std::scoped_lock lifecycleLock(lifecycleMutex_);
		std::scoped_lock triggerLock(triggerMutex_);
		{
			std::scoped_lock lock(stateMutex_);
			if (!started_ || stopRequested_ || terminal_) {
				return core::Result<void>::failure(error(core::StatusCode::InvalidState,
					"capture windows require a started, healthy timed trigger source"));
			}
			if (capturing_ == enabled) {
				return core::Result<void>::success();
			}
			if (enabled && !responseDeadlines_.empty()) {
				return core::Result<void>::failure(error(core::StatusCode::InvalidState,
					"previous capture window still has outstanding software responses"));
			}
			capturing_ = enabled;
			++windowGeneration_;
			nativeDeadline_ = enabled && nativeTiming_
				? std::optional(std::chrono::steady_clock::now() + options_.responseTimeout)
				: std::nullopt;
		}
		if (nativeTiming_) {
			auto changed = device_->setTimedCaptureEnabled(enabled);
			if (!changed) {
				{
					std::scoped_lock lock(stateMutex_);
					capturing_ = false;
					terminal_ = true;
				}
				running_ = false;
				stateReady_.notify_all();
				device_->requestStop();
				return changed;
			}
		}
		stateReady_.notify_all();
		return core::Result<void>::success();
	}

	[[nodiscard]] bool usesCameraTiming() const noexcept { return nativeTiming_; }

	void requestStop() noexcept {
		{
			std::scoped_lock lock(stateMutex_);
			stopRequested_ = true;
		}
		running_ = false;
		stateReady_.notify_all();
		device_->requestStop();
	}

	void wait() noexcept {
		std::scoped_lock waitLock(waitMutex_);
		if (worker_.joinable()) {
			if (worker_.get_id() == std::this_thread::get_id()) {
				return;
			}
			worker_.join();
		}
		device_->wait();
		running_ = false;
	}

	[[nodiscard]] bool isRunning() const noexcept {
		return running_;
	}
	[[nodiscard]] ICameraDevice* cameraDevice() const noexcept { return device_.get(); }

	[[nodiscard]] FrameSourceInfo info() const {
		return {
			.outputSpec = device_->outputSpec(),
			.expectedFrameCount = std::nullopt,
			.isFinite = false,
		};
	}

private:
	void run() noexcept {
		try {
			std::unique_lock lock(stateMutex_);
			stateReady_.wait(lock, [this] { return activated_ || stopRequested_; });
			// Failed preparation leaves the device unstarted and available for retry.
			if (!activated_) {
				return;
			}
			auto nextTrigger = std::chrono::steady_clock::now();
			auto generation = windowGeneration_;
			while (!stopRequested_ && !terminal_) {
				const auto now = std::chrono::steady_clock::now();
				if (nativeTiming_) {
					if (!nativeDeadline_) {
						stateReady_.wait(lock);
					} else if (now < *nativeDeadline_) {
						const auto deadline = *nativeDeadline_;
						stateReady_.wait_until(lock, deadline);
					} else {
						terminal_ = true;
						lock.unlock();
						deliverError(error(core::StatusCode::DeadlineExceeded,
							"camera did not deliver a native timed frame before timeout"));
						lock.lock();
					}
					continue;
				}
				if (!responseDeadlines_.empty() && now >= responseDeadlines_.front()) {
					terminal_ = true;
					lock.unlock();
					deliverError(error(core::StatusCode::DeadlineExceeded,
						"camera did not respond to software trigger before timeout"));
					lock.lock();
					break;
				}
				if (!capturing_) {
					if (responseDeadlines_.empty()) {
						stateReady_.wait(lock);
					} else {
						const auto deadline = responseDeadlines_.front();
						stateReady_.wait_until(lock, deadline);
					}
					continue;
				}
				if (generation != windowGeneration_) {
					generation = windowGeneration_;
					nextTrigger = now;
				}
				if (now < nextTrigger ||
					(options_.triggerInterval.count() == 0 && !responseDeadlines_.empty())) {
					auto deadline = nextTrigger;
					if (!responseDeadlines_.empty()) {
						deadline = options_.triggerInterval.count() == 0
							? responseDeadlines_.front()
							: std::min(deadline, responseDeadlines_.front());
					}
					stateReady_.wait_until(lock, deadline);
					continue;
				}
				lock.unlock();
				core::Result<void> triggered = core::Result<void>::success();
				{
					std::scoped_lock triggerLock(triggerMutex_);
					lock.lock();
					if (capturing_ && !stopRequested_ && !terminal_ &&
						generation == windowGeneration_) {
						responseDeadlines_.push_back(
							std::chrono::steady_clock::now() + options_.responseTimeout);
						lock.unlock();
						triggered = device_->softwareTrigger();
					} else {
						lock.unlock();
					}
				}
				lock.lock();
				if (!triggered && !stopRequested_ && !terminal_) {
					terminal_ = true;
					lock.unlock();
					deliverError(triggered.status().withContext("software trigger failed"));
					lock.lock();
					break;
				}
				if (options_.triggerInterval.count() > 0) {
					nextTrigger += options_.triggerInterval;
					const auto completedAt = std::chrono::steady_clock::now();
					if (nextTrigger <= completedAt) {
						// Keep the original time grid without bursting after a blocked SDK call.
						nextTrigger += options_.triggerInterval *
							((completedAt - nextTrigger) / options_.triggerInterval + 1);
					}
				}
			}
		} catch (const std::exception& exception) {
			failWorker(error(core::StatusCode::Internal,
				std::string("trigger worker failed: ") + exception.what()));
		} catch (...) {
			failWorker(error(core::StatusCode::Internal,
				"trigger worker failed with an unknown exception"));
		}
		running_ = false;
		device_->requestStop();
	}

	void onDeviceFrame(core::Result<vision::Frame> frame) noexcept {
		{
			std::scoped_lock lock(stateMutex_);
			if (stopRequested_ || terminal_ ||
				(frame && (nativeTiming_ ? !capturing_ : responseDeadlines_.empty()))) {
				return;
			}
			if (frame) {
				const auto deadline = nativeTiming_
					? *nativeDeadline_ : responseDeadlines_.front();
				if (std::chrono::steady_clock::now() >= deadline) {
					frame = core::Result<vision::Frame>::failure(error(
						core::StatusCode::DeadlineExceeded,
						"camera did not deliver a timed frame before timeout"));
					terminal_ = true;
				} else if (nativeTiming_) {
					nativeDeadline_ = std::chrono::steady_clock::now() +
						options_.triggerInterval + options_.responseTimeout;
				} else {
					responseDeadlines_.pop_front();
				}
			} else {
				terminal_ = true;
			}
		}
		stateReady_.notify_all();

		try {
			std::scoped_lock callbackLock(callbackMutex_);
			callback_(std::move(frame));
		} catch (...) {
			logs::error("trigger frame callback threw an exception");
		}

	}

	void failWorker(core::Status status) noexcept {
		{
			std::scoped_lock lock(stateMutex_);
			if (stopRequested_ || terminal_) {
				return;
			}
			terminal_ = true;
		}
		deliverError(std::move(status));
	}

	void deliverError(core::Status status) noexcept {
		try {
			std::scoped_lock callbackLock(callbackMutex_);
			callback_(core::Result<vision::Frame>::failure(std::move(status)));
		} catch (...) {
			logs::error("trigger error callback threw an exception");
		}
	}

	std::unique_ptr<ICameraDevice> device_;
	TimedTriggerSourceOptions options_;
	FrameCallback callback_;
	std::mutex lifecycleMutex_;
	std::mutex waitMutex_;
	std::mutex callbackMutex_;
	std::mutex triggerMutex_;
	std::jthread worker_;
	std::atomic_bool running_ = false;
	bool started_ = false;
	std::mutex stateMutex_;
	std::condition_variable stateReady_;
	bool activated_ = false;
	bool stopRequested_ = false;
	bool terminal_ = false;
	bool capturing_ = false;
	std::atomic_bool nativeTiming_ = false;
	std::size_t windowGeneration_ = 0;
	std::optional<std::chrono::steady_clock::time_point> nativeDeadline_;
	std::deque<std::chrono::steady_clock::time_point> responseDeadlines_;
};

core::Result<std::unique_ptr<TimedTriggerSource>> TimedTriggerSource::create(
	std::unique_ptr<ICameraDevice> device, TimedTriggerSourceOptions options) {
	if (!device) {
		return core::Result<std::unique_ptr<TimedTriggerSource>>::failure(error(
			core::StatusCode::InvalidArgument,
			"timed trigger source requires a device"));
	}
	if (!options.isValid()) {
		return core::Result<std::unique_ptr<TimedTriggerSource>>::failure(error(
			core::StatusCode::InvalidArgument,
			"invalid timed trigger source options"));
	}
	auto impl = std::make_unique<Impl>(std::move(device), options);
	return core::Result<std::unique_ptr<TimedTriggerSource>>::success(
		std::unique_ptr<TimedTriggerSource>(
			new TimedTriggerSource(std::move(impl))));
}

TimedTriggerSource::TimedTriggerSource(std::unique_ptr<Impl> impl) noexcept
	: impl_(std::move(impl)) {}

TimedTriggerSource::~TimedTriggerSource() = default;

core::Result<void> TimedTriggerSource::start(FrameCallback callback) {
	return impl_->start(std::move(callback));
}

core::Result<void> TimedTriggerSource::beginCapture() {
	return impl_->setCapturing(true);
}

core::Result<void> TimedTriggerSource::endCapture() {
	return impl_->setCapturing(false);
}

bool TimedTriggerSource::usesCameraTiming() const noexcept {
	return impl_->usesCameraTiming();
}

void TimedTriggerSource::requestStop() noexcept {
	impl_->requestStop();
}

void TimedTriggerSource::wait() noexcept {
	impl_->wait();
}

bool TimedTriggerSource::isRunning() const noexcept {
	return impl_->isRunning();
}

FrameSourceInfo TimedTriggerSource::info() const {
	return impl_->info();
}

ICameraDevice* TimedTriggerSource::cameraDevice() const noexcept {
	return impl_->cameraDevice();
}

} // namespace visionRuntime::camera
