#pragma once

#include "camera/cameraTypes.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace visionRuntime::camera {

enum class FileOrder {
	Lexicographical,
	LastWriteTime
};

struct FileSourceOptions {
	std::filesystem::path directory;
	std::vector<std::string> extensions{
		".bmp", ".jpeg", ".jpg", ".png", ".tif", ".tiff"};
	FileOrder order = FileOrder::Lexicographical;
	std::chrono::milliseconds frameInterval{0};
	bool recursive = false;
	bool loop = false;
};

struct ContinuousCameraSourceOptions {
	std::optional<double> frameRate;
	std::optional<std::chrono::milliseconds> noFrameTimeout{};

	[[nodiscard]] bool isValid() const noexcept {
		return (!frameRate || (std::isfinite(*frameRate) && *frameRate > 0.0)) &&
			(!noFrameTimeout || (noFrameTimeout->count() > 0 &&
				noFrameTimeout->count() <= 86400000));
	}
};

struct HardwareTriggerSourceOptions {
	HardwareTriggerOptions trigger;
	std::optional<std::chrono::milliseconds> noFrameTimeout;

	[[nodiscard]] bool isValid() const noexcept {
		return trigger.isValid() &&
			(!noFrameTimeout || (noFrameTimeout->count() > 0 &&
				noFrameTimeout->count() <= 86400000));
	}
};

struct TimedTriggerSourceOptions {
	// Prefer native timing; otherwise schedule software triggers on a fixed grid.
	// The period is independent of frame arrival and callback completion.
	// Zero disables pacing and waits for each response before triggering again.
	std::chrono::milliseconds triggerInterval{100};
	std::chrono::milliseconds responseTimeout{1000};
	// Arm without capturing; beginCapture()/endCapture() control reusable windows.
	bool startPaused = false;
	// Require isolated native windows. Never fall back to software triggers.
	bool requireWorkpieceIsolation = false;

	[[nodiscard]] bool isValid() const noexcept {
		return triggerInterval.count() >= 0 && responseTimeout.count() > 0 &&
			(!requireWorkpieceIsolation || triggerInterval.count() > 0);
	}
};

} // namespace visionRuntime::camera
