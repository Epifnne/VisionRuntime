#pragma once

#include "camera/cameraSourceOptions.hpp"
#include "camera/cameraTypes.hpp"

#include <variant>

namespace visionRuntime::camera {

struct FileFrameSourceConfig {
	FileSourceOptions source;
};

struct ContinuousCameraSourceConfig {
	CameraDeviceOptions device;
	ContinuousCameraSourceOptions source;
};

struct TimedCameraSourceConfig {
	CameraDeviceOptions device;
	TimedTriggerSourceOptions source;
};

struct HardwareCameraSourceConfig {
	CameraDeviceOptions device;
	HardwareTriggerSourceOptions source;
};

using FrameSourceConfig = std::variant<
	FileFrameSourceConfig,
	ContinuousCameraSourceConfig,
	TimedCameraSourceConfig,
	HardwareCameraSourceConfig>;

} // namespace visionRuntime::camera
