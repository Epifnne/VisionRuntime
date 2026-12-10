#include "camera/continuousCameraSource.hpp"
#include "fakeCameraDevice.hpp"

#include "core/status.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <utility>
#include <atomic>
#include <future>

using visionRuntime::camera::test::FakeCameraDevice;

TEST(ContinuousCameraSourceTest, RejectsMissingDeviceAndInvalidOptions) {
	using namespace visionRuntime;

	auto missingDevice = camera::ContinuousCameraSource::create(nullptr);
	ASSERT_FALSE(missingDevice);
	EXPECT_EQ(missingDevice.status().code(), core::StatusCode::InvalidArgument);

	auto invalidOptions = camera::ContinuousCameraSource::create(
		std::make_unique<FakeCameraDevice>(), {.frameRate = 0.0});
	ASSERT_FALSE(invalidOptions);
	EXPECT_EQ(invalidOptions.status().code(), core::StatusCode::InvalidArgument);
}

TEST(ContinuousCameraSourceTest, ForwardsContinuousAcquisitionAndLifecycle) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeCameraDevice>();
	auto* devicePointer = device.get();
	auto sourceResult = camera::ContinuousCameraSource::create(
		std::move(device), {.frameRate = 25.0});
	ASSERT_TRUE(sourceResult) << sourceResult.status().toString();
	auto source = std::move(sourceResult).value();

	const auto info = source->info();
	EXPECT_FALSE(info.isFinite);
	EXPECT_FALSE(info.expectedFrameCount);
	EXPECT_EQ(info.outputSpec.width, 1U);
	EXPECT_EQ(info.outputSpec.height, 1U);

	std::size_t frameCount = 0;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		ASSERT_TRUE(frame) << frame.status().toString();
		++frameCount;
	}));
	EXPECT_TRUE(source->isRunning());
	EXPECT_EQ(devicePointer->startCount, 1U);
	EXPECT_EQ(devicePointer->lastOptions.mode, camera::AcquisitionMode::Continuous);
	EXPECT_EQ(devicePointer->lastOptions.frameRate, 25.0);
	EXPECT_FALSE(devicePointer->lastOptions.hardwareTrigger);

	devicePointer->emitFrame();
	EXPECT_EQ(frameCount, 1U);

	auto restarted = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(restarted);
	EXPECT_EQ(restarted.status().code(), core::StatusCode::InvalidState);

	source->requestStop();
	source->requestStop();
	source->wait();
	source->wait();
	EXPECT_FALSE(source->isRunning());
	EXPECT_EQ(devicePointer->stopCount, 2U);
	EXPECT_EQ(devicePointer->waitCount, 2U);
	devicePointer->emitFrame();
	EXPECT_EQ(frameCount, 1U);
}

TEST(ContinuousCameraSourceTest, ReportsSilenceAsATerminalFault) {
	using namespace visionRuntime;
	auto source = camera::ContinuousCameraSource::create(
		std::make_unique<FakeCameraDevice>(),
		{.noFrameTimeout = std::chrono::milliseconds(20)}).value();
	std::promise<core::Status> error;
	auto future = error.get_future();
	ASSERT_TRUE(source->start([&error](core::Result<vision::Frame> frame) {
		if (!frame) {
			error.set_value(frame.status());
		}
	}));
	const auto ready = future.wait_for(std::chrono::seconds(5));
	source->requestStop();
	source->wait();
	ASSERT_EQ(ready, std::future_status::ready);
	const auto status = future.get();
	EXPECT_EQ(status.code(), core::StatusCode::DeadlineExceeded);
	EXPECT_TRUE(source->failureIsTerminal(status));
	EXPECT_FALSE(source->isRunning());
}

TEST(ContinuousCameraSourceTest, StopCancelsSilenceWatchdogWithoutAnError) {
	using namespace visionRuntime;
	auto source = camera::ContinuousCameraSource::create(
		std::make_unique<FakeCameraDevice>(),
		{.noFrameTimeout = std::chrono::seconds(1)}).value();
	std::atomic_size_t failures{0};
	ASSERT_TRUE(source->start([&failures](core::Result<vision::Frame> frame) {
		if (!frame) {
			++failures;
		}
	}));
	source->requestStop();
	source->wait();
	EXPECT_EQ(failures.load(), 0U);
}

TEST(ContinuousCameraSourceTest, AllowsRetryAfterDeviceStartFailure) {
	using namespace visionRuntime;

	auto device = std::make_unique<FakeCameraDevice>();
	auto* devicePointer = device.get();
	devicePointer->failNextStart = true;
	auto sourceResult = camera::ContinuousCameraSource::create(std::move(device));
	ASSERT_TRUE(sourceResult);
	auto source = std::move(sourceResult).value();

	auto failed = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(failed);
	EXPECT_EQ(failed.status().code(), core::StatusCode::Unavailable);
	EXPECT_TRUE(source->start([](core::Result<vision::Frame>) {}));
	EXPECT_EQ(devicePointer->startCount, 2U);
}
