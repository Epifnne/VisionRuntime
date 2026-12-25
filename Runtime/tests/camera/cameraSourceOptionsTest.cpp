#include "camera/cameraSourceOptions.hpp"
#include "camera/cameraTypes.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <limits>

TEST(ContinuousCameraSourceOptionsTest, ValidatesOptionalFrameRate) {
	using visionRuntime::camera::ContinuousCameraSourceOptions;

	EXPECT_TRUE(ContinuousCameraSourceOptions{}.isValid());
	EXPECT_TRUE(ContinuousCameraSourceOptions{.frameRate = 30.0}.isValid());
	EXPECT_FALSE(ContinuousCameraSourceOptions{.frameRate = 0.0}.isValid());
	EXPECT_FALSE(ContinuousCameraSourceOptions{.frameRate = -1.0}.isValid());
	EXPECT_FALSE(ContinuousCameraSourceOptions{
		.frameRate = std::numeric_limits<double>::infinity()}.isValid());
	EXPECT_TRUE(ContinuousCameraSourceOptions{
		.noFrameTimeout = std::chrono::milliseconds(100)}.isValid());
	EXPECT_FALSE(ContinuousCameraSourceOptions{
		.noFrameTimeout = std::chrono::milliseconds(0)}.isValid());
}

TEST(CameraAcquisitionOptionsTest, ValidatesModeAndDeviceFrameRate) {
	using namespace visionRuntime::camera;

	EXPECT_TRUE(CameraAcquisitionOptions{}.isValid());
	EXPECT_TRUE((CameraAcquisitionOptions{
		.mode = AcquisitionMode::Continuous,
		.frameRate = 30.0,
	}.isValid()));
	EXPECT_FALSE((CameraAcquisitionOptions{
		.mode = AcquisitionMode::Continuous,
		.frameRate = 0.0,
	}.isValid()));
	EXPECT_FALSE((CameraAcquisitionOptions{
		.mode = AcquisitionMode::SoftwareTrigger,
		.frameRate = 30.0,
	}.isValid()));
	EXPECT_FALSE((CameraAcquisitionOptions{
		.mode = static_cast<AcquisitionMode>(-1),
	}.isValid()));
}

TEST(CameraAcquisitionOptionsTest, ValidatesHardwareTriggerLineAndEdge) {
	using namespace visionRuntime::camera;
	CameraAcquisitionOptions options{.mode = AcquisitionMode::HardwareTrigger};
	EXPECT_FALSE(options.isValid());
	options.hardwareTrigger = HardwareTriggerOptions{};
	EXPECT_TRUE(options.isValid());
	options.hardwareTrigger->line = "Line3";
	options.hardwareTrigger->activation = "FallingEdge";
	EXPECT_TRUE(options.isValid());
	options.hardwareTrigger->line = "Software";
	EXPECT_FALSE(options.isValid());
	options.hardwareTrigger->line = "Line0";
	options.hardwareTrigger->activation = "LevelHigh";
	EXPECT_FALSE(options.isValid());
	options.hardwareTrigger->activation = "RisingEdge";
	options.frameRate = 25.0;
	EXPECT_FALSE(options.isValid());
	options.frameRate.reset();
	options.mode = AcquisitionMode::Continuous;
	EXPECT_FALSE(options.isValid());
	options.mode = AcquisitionMode::SoftwareTrigger;
	EXPECT_FALSE(options.isValid());
}

TEST(TimedTriggerSourceOptionsTest, ValidatesIntervalAndResponseTimeout) {
	using namespace std::chrono_literals;
	using visionRuntime::camera::TimedTriggerSourceOptions;

	EXPECT_TRUE(TimedTriggerSourceOptions{}.isValid());
	EXPECT_TRUE((TimedTriggerSourceOptions{
		.triggerInterval = 0ms,
		.responseTimeout = 1ms,
	}.isValid()));
	EXPECT_FALSE((TimedTriggerSourceOptions{
		.triggerInterval = -1ms,
		.responseTimeout = 1ms,
	}.isValid()));
	EXPECT_FALSE((TimedTriggerSourceOptions{
		.triggerInterval = 1ms,
		.responseTimeout = 0ms,
	}.isValid()));
}

TEST(TimedTriggerSourceOptionsTest, IsolationRequiresPositiveNativePeriod) {
	using namespace std::chrono_literals;
	visionRuntime::camera::TimedTriggerSourceOptions options;
	EXPECT_FALSE(options.requireWorkpieceIsolation);
	options.requireWorkpieceIsolation = true;
	EXPECT_TRUE(options.isValid());
	options.triggerInterval = 0ms;
	EXPECT_FALSE(options.isValid());
}
