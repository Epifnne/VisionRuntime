#include "camera/hardwareTriggerSource.hpp"
#include "fakeCameraDevice.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <utility>

using visionRuntime::camera::test::FakeCameraDevice;

TEST(HardwareTriggerSourceTest, ReceivesExternalFramesWithoutIssuingTriggers) {
	using namespace visionRuntime;
	using namespace std::chrono_literals;

	auto device = std::make_unique<FakeCameraDevice>(true);
	auto* raw = device.get();
	auto result = camera::HardwareTriggerSource::create(std::move(device),
		{.trigger = {.line = "Line2", .activation = "FallingEdge"}});
	ASSERT_TRUE(result) << result.status().toString();
	auto source = std::move(result).value();
	auto empty = source->start({});
	ASSERT_FALSE(empty);
	EXPECT_EQ(empty.status().code(), core::StatusCode::InvalidArgument);

	std::promise<core::Status> unexpectedError;
	auto error = unexpectedError.get_future();
	std::size_t frames = 0;
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		if (frame) {
			++frames;
		} else {
			unexpectedError.set_value(frame.status());
		}
	}));
	auto restarted = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(restarted);
	EXPECT_EQ(restarted.status().code(), core::StatusCode::InvalidState);
	EXPECT_EQ(error.wait_for(80ms), std::future_status::timeout);
	EXPECT_TRUE(source->isRunning());
	EXPECT_EQ(raw->lastOptions.mode, camera::AcquisitionMode::HardwareTrigger);
	EXPECT_FALSE(raw->lastOptions.frameRate);
	ASSERT_TRUE(raw->lastOptions.hardwareTrigger);
	EXPECT_EQ(raw->lastOptions.hardwareTrigger->line, "Line2");
	EXPECT_EQ(raw->lastOptions.hardwareTrigger->activation, "FallingEdge");
	raw->emitFrame();
	raw->emitFrame();
	EXPECT_EQ(frames, 2U);
	raw->emitError();
	ASSERT_EQ(error.wait_for(500ms), std::future_status::ready);
	EXPECT_EQ(error.get().code(), core::StatusCode::Unavailable);
	raw->emitFrame();
	EXPECT_EQ(frames, 2U);
	source->requestStop();
	source->wait();
	EXPECT_EQ(raw->triggerCount, 0U);
	EXPECT_FALSE(source->isRunning());
}

TEST(HardwareTriggerSourceTest, RejectsMissingDeviceUnsupportedHardwareAndInvalidOptions) {
	using namespace visionRuntime;
	auto missing = camera::HardwareTriggerSource::create(nullptr);
	ASSERT_FALSE(missing);
	EXPECT_EQ(missing.status().code(), core::StatusCode::InvalidArgument);
	auto unsupported = camera::HardwareTriggerSource::create(
		std::make_unique<FakeCameraDevice>());
	ASSERT_FALSE(unsupported);
	EXPECT_EQ(unsupported.status().code(), core::StatusCode::Unsupported);

	camera::HardwareTriggerSourceOptions options{.trigger = {.line = "Software"}};
	auto invalid = camera::HardwareTriggerSource::create(
		std::make_unique<FakeCameraDevice>(true), options);
	ASSERT_FALSE(invalid);
	EXPECT_EQ(invalid.status().code(), core::StatusCode::InvalidArgument);
	options.trigger.line = "Line0";
	options.noFrameTimeout = std::chrono::milliseconds(0);
	invalid = camera::HardwareTriggerSource::create(
		std::make_unique<FakeCameraDevice>(true), options);
	ASSERT_FALSE(invalid);
	EXPECT_EQ(invalid.status().code(), core::StatusCode::InvalidArgument);
}

TEST(HardwareTriggerSourceTest, ReportsStartFailureWithoutChangingMode) {
	using namespace visionRuntime;
	auto device = std::make_unique<FakeCameraDevice>(true);
	auto* raw = device.get();
	raw->failNextStart = true;
	auto result = camera::HardwareTriggerSource::create(std::move(device));
	ASSERT_TRUE(result);
	auto source = std::move(result).value();
	auto started = source->start([](core::Result<vision::Frame>) {});
	ASSERT_FALSE(started);
	EXPECT_EQ(started.status().code(), core::StatusCode::Unavailable);
	EXPECT_EQ(raw->startCount, 1U);
	EXPECT_EQ(raw->lastOptions.mode, camera::AcquisitionMode::HardwareTrigger);
	EXPECT_EQ(raw->triggerCount, 0U);
	EXPECT_FALSE(source->isRunning());
}

TEST(HardwareTriggerSourceTest, StopsOnExplicitSilenceTimeout) {
	using namespace visionRuntime;
	using namespace std::chrono_literals;
	auto device = std::make_unique<FakeCameraDevice>(true);
	auto* raw = device.get();
	auto result = camera::HardwareTriggerSource::create(std::move(device),
		{.noFrameTimeout = 20ms});
	ASSERT_TRUE(result);
	auto source = std::move(result).value();
	std::promise<core::Status> fault;
	auto future = fault.get_future();
	ASSERT_TRUE(source->start([&](core::Result<vision::Frame> frame) {
		if (!frame) {
			fault.set_value(frame.status());
		}
	}));
	const auto ready = future.wait_for(5s);
	source->requestStop();
	source->wait();
	ASSERT_EQ(ready, std::future_status::ready);
	const auto status = future.get();
	EXPECT_EQ(status.code(), core::StatusCode::DeadlineExceeded);
	EXPECT_NE(status.message().find("hardware trigger"), std::string_view::npos);
	EXPECT_TRUE(source->failureIsTerminal(status));
	EXPECT_EQ(raw->triggerCount, 0U);
	EXPECT_FALSE(source->isRunning());
}
