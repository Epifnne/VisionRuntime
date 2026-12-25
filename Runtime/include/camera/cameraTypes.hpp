/**
 * @file cameraTypes.hpp
 * @author epifnne
 * @date 2026-08-25
 * @brief Defines vendor-neutral industrial camera configuration and capabilities.
 */

#pragma once

#include "vision/frameSpec.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace visionRuntime::camera {

enum class CameraTransport {
	GigE,
	Usb
};

enum class AcquisitionMode {
	Continuous,
	SoftwareTrigger,
	HardwareTrigger
};

struct HardwareTriggerOptions {
	std::string line = "Line0";
	std::string activation = "RisingEdge";

	[[nodiscard]] bool isValid() const noexcept {
		return (line == "Line0" || line == "Line1" ||
			line == "Line2" || line == "Line3") &&
			(activation == "RisingEdge" || activation == "FallingEdge");
	}
};

// Clockwise output rotation, fixed for the lifetime of a camera device.
enum class ImageRotation {
	None = 0,
	Rotate90 = 90,
	Rotate180 = 180,
	Rotate270 = 270
};

struct CameraAcquisitionOptions {
	AcquisitionMode mode = AcquisitionMode::Continuous;
	std::optional<double> frameRate;
	std::optional<HardwareTriggerOptions> hardwareTrigger;

	[[nodiscard]] bool isValid() const noexcept {
		switch (mode) {
		case AcquisitionMode::Continuous:
			return !hardwareTrigger &&
				(!frameRate || (std::isfinite(*frameRate) && *frameRate > 0.0));
		case AcquisitionMode::SoftwareTrigger:
			return !frameRate && !hardwareTrigger;
		case AcquisitionMode::HardwareTrigger:
			return !frameRate && hardwareTrigger && hardwareTrigger->isValid();
		}
		return false;
	}
};

struct CameraDeviceInfo {
	std::string serialNumber;
	std::string modelName;
	std::string userDefinedName;
	CameraTransport transport = CameraTransport::GigE;
	std::optional<std::string> ipAddress;
};

struct CameraDeviceOptions {
	std::string serialNumber;
	std::string ipAddress;
	// Vendor identifier selecting the camera SDK backend.
	std::string vendor;
	vision::PixelFormat pixelFormat = vision::PixelFormat::Gray8;
	std::optional<double> exposureMicroseconds;
	std::optional<double> gain;
	std::size_t maxFramesInFlight = 3;
	std::chrono::milliseconds frameTimeout{100};
	ImageRotation rotation = ImageRotation::None;
};

struct CameraCapabilities {
	std::vector<vision::PixelFormat> pixelFormats;
	bool supportsSoftwareTrigger = false;
	bool supportsHardwareTimestamp = false;
	bool supportsSdkBufferLease = false;
	bool supportsUserBuffers = false;
	bool supportsHardwareTrigger = false;
	// Applies only to successfully prepared native timed windows.
	bool supportsWorkpieceIsolation = false;
};

} // namespace visionRuntime::camera