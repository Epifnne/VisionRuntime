#include "camera/timedTriggerSource.hpp"

#include "core/tensorBuffer.hpp"
#include "memory/cpuAllocator.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

class FakeTriggerCameraDevice final : public visionRuntime::camera::ICameraDevice {
public:
	explicit FakeTriggerCameraDevice(bool supportsSoftwareTrigger = true,
		bool supportsIsolation = false) {
		capabilities_.supportsWorkpieceIsolation = supportsIsolation;
		capabilities_.supportsSoftwareTrigger = supportsSoftwareTrigger;
	}

	visionRuntime::core::Result<void> startAcquisition(
		visionRuntime::camera::CameraAcquisitionOptions options,
		visionRuntime::camera::FrameCallback callback) override {
		std::scoped_lock lock(mutex_);
		++startCount;
		lastOptions = options;
		if (failNextStart) {
			failNextStart = false;
			return visionRuntime::core::Result<void>::failure(
				visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::Unavailable,
					"fake start failure"));
		}
		callback_ = std::move(callback);
		acquiring = true;
		return visionRuntime::core::Result<void>::success();
	}

	visionRuntime::core::Result<void> startTimedAcquisition(
		double frameRate, visionRuntime::camera::FrameCallback callback) override {
		std::scoped_lock lock(mutex_);
		++nativeProbeCount;
		nativeFrameRate = frameRate;
		if (nativeStartCode != visionRuntime::core::StatusCode::Ok) {
			return visionRuntime::core::Result<void>::failure(
				visionRuntime::core::Status::error(nativeStartCode, "fake native start"));
		}
		callback_ = std::move(callback);
		acquiring = true;
		return visionRuntime::core::Result<void>::success();
	}

	visionRuntime::core::Result<void> setTimedCaptureEnabled(bool enabled) override {
		std::scoped_lock lock(mutex_);
		nativeWindows.push_back(enabled);
		if (failNativeControl) {
			return visionRuntime::core::Result<void>::failure(
				visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::BackendError, "fake native control"));
		}
		return visionRuntime::core::Result<void>::success();
	}

	void requestStop() noexcept override {
		std::scoped_lock lock(mutex_);
		++stopCount;
		acquiring = false;
		ready_.notify_all();
	}

	void wait() noexcept override {
		std::scoped_lock lock(mutex_);
		++waitCount;
		acquiring = false;
		callback_ = {};
	}

	[[nodiscard]] bool isAcquiring() const noexcept override {
		std::scoped_lock lock(mutex_);
		return acquiring;
	}

	visionRuntime::core::Result<void> softwareTrigger() override {
		std::scoped_lock lock(mutex_);
		++triggerCount;
		triggerTimes_.push_back(std::chrono::steady_clock::now());
		ready_.notify_all();
		if (failTrigger) {
			return visionRuntime::core::Result<void>::failure(
				visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::BackendError,
					"fake trigger failure"));
		}
		return visionRuntime::core::Result<void>::success();
	}

	[[nodiscard]] const visionRuntime::camera::CameraDeviceInfo& deviceInfo()
		const noexcept override {
		return deviceInfo_;
	}

	[[nodiscard]] const visionRuntime::camera::CameraCapabilities& capabilities()
		const noexcept override {
		return capabilities_;
	}

	[[nodiscard]] visionRuntime::vision::FrameSpec outputSpec() const override {
		return {{visionRuntime::vision::PixelFormat::Gray8}, 1, 1,
			visionRuntime::core::Device::cpu()};
	}

	bool waitForTriggers(std::size_t count, std::chrono::milliseconds timeout) {
		std::unique_lock lock(mutex_);
		return ready_.wait_for(lock, timeout,
			[&] { return triggerCount >= count; });
	}

	std::vector<std::chrono::steady_clock::time_point> triggerTimes() const {
		std::scoped_lock lock(mutex_);
		return triggerTimes_;
	}

	void emitFrame() {
		visionRuntime::camera::FrameCallback callback;
		{
			std::scoped_lock lock(mutex_);
			callback = callback_;
		}
		auto buffer = visionRuntime::memory::CpuAllocator{}.allocate(1);
		auto frame = visionRuntime::vision::Frame::create(
			std::move(buffer).value(), 1, 1,
			visionRuntime::vision::PixelFormat::Gray8);
		callback(std::move(frame));
	}

	void emitError(visionRuntime::core::StatusCode code) {
		visionRuntime::camera::FrameCallback callback;
		{
			std::scoped_lock lock(mutex_);
			callback = callback_;
		}
		callback(visionRuntime::core::Result<visionRuntime::vision::Frame>::failure(
			visionRuntime::core::Status::error(code, "fake device error")));
	}

	visionRuntime::camera::CameraAcquisitionOptions lastOptions;
	std::size_t startCount = 0;
	std::size_t stopCount = 0;
	std::size_t waitCount = 0;
	std::size_t triggerCount = 0;
	bool failNextStart = false;
	bool failTrigger = false;
	bool acquiring = false;
	std::size_t nativeProbeCount = 0;
	double nativeFrameRate = 0;
	visionRuntime::core::StatusCode nativeStartCode =
		visionRuntime::core::StatusCode::Unsupported;
	bool failNativeControl = false;
	std::vector<bool> nativeWindows;

private:
	mutable std::mutex mutex_;
	std::condition_variable ready_;
	std::vector<std::chrono::steady_clock::time_point> triggerTimes_;
	visionRuntime::camera::FrameCallback callback_;
	visionRuntime::camera::CameraDeviceInfo deviceInfo_;
	visionRuntime::camera::CameraCapabilities capabilities_;
};

} // namespace

TEST(TimedTriggerSourceTest, ValidatesDeviceOptionsAndCapability) {
	using namespace visionRuntime;

	auto missing = camera::TimedTriggerSource::create(nullptr);
	ASSERT_FALSE(missing);
	EXPECT_EQ(missing.status().code(), core::StatusCode::InvalidArgument);

	auto invalid = camera::TimedTriggerSource::create(
		std::make_unique<FakeTriggerCameraDevice>(),
		{.triggerInterval = -1ms, .responseTimeout = 10ms});
	ASSERT_FALSE(invalid);
	EXPECT_EQ(invalid.status().code(), core::StatusCode::InvalidArgument);

	auto unsupported = camera::TimedTriggerSource::create(
		std::make_unique<FakeTriggerCameraDevice>(false));
	ASSERT_TRUE(unsupported);
	auto started = (*unsupported)->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(started);
	EXPECT_EQ(started.status().code(), core::StatusCode::Unsupported);
}

TEST(TimedTriggerSourceTest, PrefersNativeTimingAndSupportsReusableIdleWindows) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>(false);
	auto* camera = device.get();
	camera->nativeStartCode = core::StatusCode::Ok;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 200ms, .responseTimeout = 50ms, .startPaused = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	EXPECT_FALSE(source->beginCapture());
	std::size_t frames = 0;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		EXPECT_TRUE(frame);
		if (frame) { ++frames; }
	}));
	EXPECT_TRUE(source->usesCameraTiming());
	EXPECT_EQ(camera->nativeProbeCount, 1U);
	EXPECT_DOUBLE_EQ(camera->nativeFrameRate, 5.0);
	EXPECT_EQ(camera->startCount, 0U);
	EXPECT_TRUE(camera->nativeWindows.empty());
	camera->emitFrame();
	EXPECT_EQ(frames, 0U);
	std::this_thread::sleep_for(80ms);
	EXPECT_TRUE(source->isRunning());
	ASSERT_TRUE(source->beginCapture());
	ASSERT_TRUE(source->beginCapture());
	camera->emitFrame();
	// A native period may be longer than responseTimeout.
	std::this_thread::sleep_for(100ms);
	ASSERT_TRUE(source->endCapture());
	ASSERT_TRUE(source->endCapture());
	camera->emitFrame();
	std::this_thread::sleep_for(80ms);
	ASSERT_TRUE(source->beginCapture());
	camera->emitFrame();
	ASSERT_TRUE(source->endCapture());
	source->requestStop();
	source->wait();
	EXPECT_EQ(frames, 2U);
	EXPECT_EQ(camera->triggerCount, 0U);
	EXPECT_EQ(camera->nativeWindows, (std::vector<bool>{true, false, true, false}));
	EXPECT_FALSE(source->beginCapture());
}

TEST(TimedTriggerSourceTest, RequiredIsolationRejectsUnadvertisedNativeWindows) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* camera = device.get();
	camera->nativeStartCode = core::StatusCode::Ok;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.requireWorkpieceIsolation = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	auto result = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::Unsupported);
	EXPECT_EQ(camera->nativeProbeCount, 0U);
	EXPECT_EQ(camera->startCount, 0U);
	EXPECT_FALSE(source->isRunning());
}

TEST(TimedTriggerSourceTest, RequiredIsolationNeverFallsBackAndAllowsRetry) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>(true, true);
	auto* camera = device.get();
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 100ms, .startPaused = true, .requireWorkpieceIsolation = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	auto result = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::Unsupported);
	EXPECT_EQ(camera->nativeProbeCount, 1U);
	EXPECT_EQ(camera->startCount, 0U);
	EXPECT_EQ(camera->stopCount, 0U);
	EXPECT_FALSE(source->usesCameraTiming());

	camera->nativeStartCode = core::StatusCode::Ok;
	std::size_t frames = 0;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		if (frame) { ++frames; }
	}));
	EXPECT_TRUE(source->usesCameraTiming());
	EXPECT_DOUBLE_EQ(camera->nativeFrameRate, 10.0);
	EXPECT_TRUE(camera->nativeWindows.empty());
	for (int window = 0; window < 2; ++window) {
		ASSERT_TRUE(source->beginCapture());
		camera->emitFrame();
		ASSERT_TRUE(source->endCapture());
	}
	source->requestStop();
	source->wait();
	EXPECT_EQ(frames, 2U);
	EXPECT_EQ(camera->nativeWindows, (std::vector<bool>{true, false, true, false}));
	EXPECT_EQ(camera->startCount, 0U);
}

TEST(TimedTriggerSourceTest, SoftwareWindowsStopTriggersAndDrainBeforeRestart) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* camera = device.get();
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 40ms, .responseTimeout = 500ms, .startPaused = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame> frame) {
		EXPECT_TRUE(frame);
	}));
	EXPECT_FALSE(source->usesCameraTiming());
	EXPECT_FALSE(camera->waitForTriggers(1, 80ms));
	ASSERT_TRUE(source->beginCapture());
	ASSERT_TRUE(camera->waitForTriggers(2, 300ms));
	ASSERT_TRUE(source->endCapture());
	const auto count = camera->triggerTimes().size();
	EXPECT_FALSE(camera->waitForTriggers(count + 1, 80ms));
	EXPECT_FALSE(source->beginCapture());
	for (std::size_t index = 0; index < count; ++index) {
		camera->emitFrame();
	}
	std::this_thread::sleep_for(550ms);
	ASSERT_TRUE(source->beginCapture());
	ASSERT_TRUE(camera->waitForTriggers(count + 1, 300ms));
	ASSERT_TRUE(source->endCapture());
	const auto total = camera->triggerTimes().size();
	for (auto index = count; index < total; ++index) {
		camera->emitFrame();
	}
	source->requestStop();
	source->wait();
}

TEST(TimedTriggerSourceTest, DoesNotHideNativeDeviceFailuresByFallingBack) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* camera = device.get();
	camera->nativeStartCode = core::StatusCode::Unavailable;
	auto made = camera::TimedTriggerSource::create(std::move(device));
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	auto started = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(started);
	EXPECT_EQ(started.status().code(), core::StatusCode::Unavailable);
	EXPECT_EQ(camera->startCount, 0U);
	EXPECT_EQ(camera->triggerCount, 0U);
}

TEST(TimedTriggerSourceTest, NativeControlFailureIsTerminalWithoutSoftwareFallback) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* camera = device.get();
	camera->nativeStartCode = core::StatusCode::Ok;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 100ms, .responseTimeout = 100ms, .startPaused = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	ASSERT_TRUE(source->beginCapture());
	camera->failNativeControl = true;
	auto ended = source->endCapture();
	ASSERT_FALSE(ended);
	EXPECT_EQ(ended.status().code(), core::StatusCode::BackendError);
	source->wait();
	EXPECT_FALSE(source->isRunning());
	EXPECT_FALSE(source->beginCapture());
	EXPECT_EQ(camera->startCount, 0U);
	EXPECT_EQ(camera->triggerCount, 0U);
}

TEST(TimedTriggerSourceTest, NativeTimingStillReportsMissingFrames) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	device->nativeStartCode = core::StatusCode::Ok;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 100ms, .responseTimeout = 30ms});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	std::size_t errors = 0;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		EXPECT_FALSE(frame);
		EXPECT_EQ(frame.status().code(), core::StatusCode::DeadlineExceeded);
		++errors;
	}));
	source->wait();
	EXPECT_EQ(errors, 1U);
	EXPECT_FALSE(source->isRunning());
}

TEST(TimedTriggerSourceTest, ZeroIntervalNeverAttemptsNativeTiming) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* camera = device.get();
	camera->nativeStartCode = core::StatusCode::Ok;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 0ms, .responseTimeout = 1s, .startPaused = true});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame> frame) {
		EXPECT_TRUE(frame);
	}));
	EXPECT_FALSE(source->usesCameraTiming());
	EXPECT_EQ(camera->nativeProbeCount, 0U);
	ASSERT_TRUE(source->beginCapture());
	ASSERT_TRUE(camera->waitForTriggers(1, 300ms));
	EXPECT_FALSE(camera->waitForTriggers(2, 60ms));
	camera->emitFrame();
	ASSERT_TRUE(camera->waitForTriggers(2, 300ms));
	source->requestStop();
	source->wait();
}

TEST(TimedTriggerSourceTest, KeepsTriggeringWhileFrameCallbackIsBlocked) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 200ms, .responseTimeout = 500ms});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	const auto info = source->info();
	EXPECT_FALSE(info.isFinite);
	EXPECT_FALSE(info.expectedFrameCount);
	EXPECT_EQ(info.outputSpec.width, 1U);

	auto emptyCallback = source->start({});
	ASSERT_FALSE(emptyCallback);
	EXPECT_EQ(emptyCallback.status().code(), core::StatusCode::InvalidArgument);

	std::mutex callbackMutex;
	std::condition_variable callbackReady;
	bool callbackEntered = false;
	bool releaseCallback = false;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		ASSERT_TRUE(frame) << frame.status().toString();
		std::unique_lock lock(callbackMutex);
		callbackEntered = true;
		callbackReady.notify_all();
		callbackReady.wait(lock, [&] { return releaseCallback; });
	}));
	auto restarted = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(restarted);
	EXPECT_EQ(restarted.status().code(), core::StatusCode::InvalidState);
	ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));
	EXPECT_EQ(devicePointer->lastOptions.mode, camera::AcquisitionMode::SoftwareTrigger);
	EXPECT_FALSE(devicePointer->lastOptions.frameRate);

	std::jthread emission([&] { devicePointer->emitFrame(); });
	{
		std::unique_lock lock(callbackMutex);
		ASSERT_TRUE(callbackReady.wait_for(lock, 500ms,
			[&] { return callbackEntered; }));
	}
	EXPECT_TRUE(devicePointer->waitForTriggers(3, 550ms));
	{
		std::scoped_lock lock(callbackMutex);
		releaseCallback = true;
	}
	callbackReady.notify_all();
	emission.join();
	source->requestStop();
	source->requestStop();
	source->wait();
	source->wait();
	EXPECT_FALSE(source->isRunning());
}

TEST(TimedTriggerSourceTest, KeepsFixedSpacingWithoutWaitingForResponses) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 120ms, .responseTimeout = 2s});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	const bool triggered = devicePointer->waitForTriggers(4, 650ms);
	source->requestStop();
	source->wait();
	ASSERT_TRUE(triggered);
	const auto times = devicePointer->triggerTimes();
	ASSERT_GE(times.size(), 4U);
	for (std::size_t index = 1; index < 4; ++index) {
		EXPECT_GE(times[index] - times[index - 1], 60ms);
		EXPECT_LT(times[index] - times[index - 1], 180ms);
	}
	EXPECT_LT(times[3] - times[0], 450ms);
}

TEST(TimedTriggerSourceTest, DelayedFramesDoNotResetTriggerSchedule) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 200ms, .responseTimeout = 2s});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame> frame) {
		EXPECT_TRUE(frame);
	}));
	ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));
	std::this_thread::sleep_for(120ms);
	devicePointer->emitFrame();
	const bool secondTriggered = devicePointer->waitForTriggers(2, 150ms);
	source->requestStop();
	source->wait();
	ASSERT_TRUE(secondTriggered);
	const auto times = devicePointer->triggerTimes();
	ASSERT_GE(times.size(), 2U);
	EXPECT_GE(times[1] - times[0], 150ms);
	EXPECT_LT(times[1] - times[0], 280ms);
}

TEST(TimedTriggerSourceTest, TimesOutOldestOutstandingResponseOnlyOnce) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 80ms, .responseTimeout = 400ms});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	std::mutex mutex;
	std::condition_variable ready;
	std::size_t frames = 0;
	std::size_t errors = 0;
	core::StatusCode code = core::StatusCode::Ok;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		std::scoped_lock lock(mutex);
		if (frame) {
			++frames;
		} else {
			++errors;
			code = frame.status().code();
		}
		ready.notify_all();
	}));
	ASSERT_TRUE(devicePointer->waitForTriggers(3, 350ms));
	devicePointer->emitFrame();
	devicePointer->emitFrame();
	{
		std::unique_lock lock(mutex);
		EXPECT_TRUE(ready.wait_for(lock, 1s, [&] { return errors != 0; }));
	}
	source->requestStop();
	source->wait();
	EXPECT_EQ(frames, 2U);
	EXPECT_EQ(errors, 1U);
	EXPECT_EQ(code, core::StatusCode::DeadlineExceeded);
	const auto times = devicePointer->triggerTimes();
	ASSERT_GE(times.size(), 3U);
	EXPECT_GE(std::chrono::steady_clock::now() - times[2], 400ms);
}

TEST(TimedTriggerSourceTest, StopInterruptsFixedIntervalWait) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 5s, .responseTimeout = 10s});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));
	const auto stoppedAt = std::chrono::steady_clock::now();
	source->requestStop();
	source->wait();
	EXPECT_LT(std::chrono::steady_clock::now() - stoppedAt, 500ms);
	EXPECT_EQ(devicePointer->triggerCount, 1U);
}

TEST(TimedTriggerSourceTest, ForwardsDeviceErrorDuringFrameInterval) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 5s, .responseTimeout = 500ms});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();

	std::mutex mutex;
	std::condition_variable ready;
	std::size_t callbackCount = 0;
	core::StatusCode errorCode = core::StatusCode::Ok;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		std::scoped_lock lock(mutex);
		++callbackCount;
		if (!frame) {
			errorCode = frame.status().code();
		}
		ready.notify_all();
	}));
	ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));
	devicePointer->emitFrame();
	{
		std::unique_lock lock(mutex);
		ASSERT_TRUE(ready.wait_for(lock, 500ms,
			[&] { return callbackCount == 1; }));
	}

	devicePointer->emitError(core::StatusCode::DataLoss);
	{
		std::unique_lock lock(mutex);
		ASSERT_TRUE(ready.wait_for(lock, 500ms,
			[&] { return callbackCount == 2; }));
	}
	source->wait();
	EXPECT_EQ(errorCode, core::StatusCode::DataLoss);
	EXPECT_EQ(devicePointer->triggerCount, 1U);
	EXPECT_FALSE(source->isRunning());
}

TEST(TimedTriggerSourceTest, StopInterruptsResponseWait) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 0ms, .responseTimeout = 5s});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();
	ASSERT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));

	const auto stopStarted = std::chrono::steady_clock::now();
	source->requestStop();
	source->wait();
	const auto stopDuration = std::chrono::steady_clock::now() - stopStarted;
	EXPECT_LT(stopDuration, 500ms);
}

TEST(TimedTriggerSourceTest, ReportsResponseTimeoutOnceAndStops) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::TimedTriggerSource::create(
		std::move(device), {.triggerInterval = 0ms, .responseTimeout = 30ms});
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();

	std::mutex mutex;
	std::condition_variable ready;
	std::size_t callbackCount = 0;
	core::StatusCode errorCode = core::StatusCode::Ok;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		std::scoped_lock lock(mutex);
		++callbackCount;
		if (!frame) {
			errorCode = frame.status().code();
		}
		ready.notify_all();
	}));
	{
		std::unique_lock lock(mutex);
		ASSERT_TRUE(ready.wait_for(lock, 500ms,
			[&] { return callbackCount == 1; }));
	}
	source->wait();
	EXPECT_EQ(callbackCount, 1U);
	EXPECT_EQ(errorCode, core::StatusCode::DeadlineExceeded);
	EXPECT_EQ(devicePointer->triggerCount, 1U);
	EXPECT_FALSE(source->isRunning());
}

TEST(TimedTriggerSourceTest, ForwardsTriggerAndDeviceErrorsOnce) {
	using namespace visionRuntime;

	{
		auto device = std::make_unique<FakeTriggerCameraDevice>();
		device->failTrigger = true;
		auto sourceResult = camera::TimedTriggerSource::create(std::move(device));
		ASSERT_TRUE(sourceResult);
		auto source = std::move(sourceResult).value();
		std::mutex mutex;
		std::condition_variable ready;
		std::size_t count = 0;
		core::StatusCode code = core::StatusCode::Ok;
		ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
			std::scoped_lock lock(mutex);
			++count;
			code = frame.status().code();
			ready.notify_all();
		}));
		{
			std::unique_lock lock(mutex);
			ASSERT_TRUE(ready.wait_for(lock, 500ms, [&] { return count == 1; }));
		}
		source->wait();
		EXPECT_EQ(code, core::StatusCode::BackendError);
		EXPECT_EQ(count, 1U);
	}

	{
		auto device = std::make_unique<FakeTriggerCameraDevice>();
		auto* devicePointer = device.get();
		auto sourceResult = camera::TimedTriggerSource::create(std::move(device));
		ASSERT_TRUE(sourceResult);
		auto source = std::move(sourceResult).value();
		std::size_t count = 0;
		core::StatusCode code = core::StatusCode::Ok;
		ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
			++count;
			code = frame.status().code();
		}));
		ASSERT_TRUE(devicePointer->waitForTriggers(1, 500ms));
		devicePointer->emitError(core::StatusCode::DataLoss);
		source->wait();
		EXPECT_EQ(code, core::StatusCode::DataLoss);
		EXPECT_EQ(count, 1U);
	}
}

TEST(TimedTriggerSourceTest, AllowsRetryAfterDeviceStartFailure) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeTriggerCameraDevice>();
	auto* devicePointer = device.get();
	devicePointer->failNextStart = true;
	auto sourceResult = camera::TimedTriggerSource::create(std::move(device));
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();

	auto failed = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(failed);
	EXPECT_EQ(failed.status().code(), core::StatusCode::Unavailable);
	EXPECT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	EXPECT_EQ(devicePointer->startCount, 2U);
	source->requestStop();
	source->wait();
}
