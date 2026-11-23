#pragma once

#include "camera/cameraTypes.hpp"
#include "vision/frame.hpp"

#include <MvCameraControl.h>

namespace visionRuntime::camera::detail {

[[nodiscard]] core::Result<vision::Frame> rotateMvsFrame(
	void* handle, const MV_FRAME_OUT& source, ImageRotation rotation,
	vision::FrameMetadata metadata);

} // namespace visionRuntime::camera::detail
