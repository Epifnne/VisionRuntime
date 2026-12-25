/**
 * @file iCameraDevice.hpp
 * @author epifnne
 * @date 2026-08-25
 * @brief Declares vendor-neutral industrial camera controls.
 */

#pragma once

#include "camera/cameraTypes.hpp"
#include "camera/frameCallback.hpp"
#include "core/status.hpp"

#include <utility>

namespace visionRuntime::camera {

/**
 * Vendor-neutral, single-use camera acquisition device.
 *
 * The device owns transport and SDK resources, but does not decide when a
 * software trigger should be issued. startAcquisition() configures the camera
 * for the requested mode and optional device frame rate, then starts serialized
 * frame delivery. In
 * SoftwareTrigger mode no frame is requested until softwareTrigger() is called.
 * HardwareTrigger mode receives frames driven by the configured input line;
 * softwareTrigger() is not used.
 *
 * After either acquisition start method succeeds, every later acquisition
 * start returns InvalidState. requestStop() is thread-safe, non-blocking and idempotent.
 * wait() is idempotent and guarantees that no callback can begin after it
 * returns. A frame callback may request stop, but must not call wait().
 */
class ICameraDevice {
public:
	virtual ~ICameraDevice() = default;

	virtual core::Result<void> startAcquisition(
		CameraAcquisitionOptions options, FrameCallback callback) = 0;
	virtual void requestStop() noexcept = 0;
	virtual void wait() noexcept = 0;
	[[nodiscard]] virtual bool isAcquiring() const noexcept = 0;
	virtual core::Result<void> softwareTrigger() = 0;

	/**
	 * Prepare native, fixed-rate acquisition without starting exposures.
	 * Unsupported must leave acquisition unstarted and permit software fallback.
	 * Other failures must be returned, not treated as missing capabilities.
	 * A successful call has the same single-use/callback lifetime as
	 * startAcquisition(); setTimedCaptureEnabled() controls reusable windows.
	 */
	virtual core::Result<void> startTimedAcquisition(
		double frameRate, FrameCallback callback);

	/**
	 * Require workpiece isolation before preparing native timed windows.
	 * A device advertising supportsWorkpieceIsolation guarantees this for
	 * every successful native start, including startTimedAcquisition().
	 * Closing drains reads and frame delivery. Before reopening, the adapter
	 * discards stale frames so none can be delivered in the next window.
	 * This does not wait for downstream processing or retained frame leases.
	 * Never fall back to an unisolated mode when this requirement is set.
	 */
	[[nodiscard]] core::Result<void> startIsolatedTimedAcquisition(
		double frameRate, FrameCallback callback) {
		if (!capabilities().supportsWorkpieceIsolation) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::Unsupported,
				"camera does not support isolated workpiece capture windows"));
		}
		return startTimedAcquisition(frameRate, std::move(callback));
	}

	// Serialize these blocking controls outside callbacks. A callback may
	// request stop, but must not wait for a window transition.
	virtual core::Result<void> setTimedCaptureEnabled(bool enabled);

	/**
	 * Runtime exposure/gain tuning. May be called before startAcquisition() and
	 * while acquiring; the device applies the value immediately and disables the
	 * corresponding auto mode. Values must be finite, exposure must be positive
	 * and gain non-negative; out-of-range values return InvalidArgument. Devices
	 * without runtime tuning keep the default Unsupported implementation.
	 */
	virtual core::Result<void> setExposureMicroseconds(double exposureMicroseconds);
	virtual core::Result<void> setGain(double gain);

	[[nodiscard]] virtual const CameraDeviceInfo& deviceInfo() const noexcept = 0;
	[[nodiscard]] virtual const CameraCapabilities& capabilities() const noexcept = 0;
	[[nodiscard]] virtual vision::FrameSpec outputSpec() const = 0;
};

inline core::Result<void> ICameraDevice::startTimedAcquisition(double, FrameCallback) {
	return core::Result<void>::failure(core::Status::error(
		core::StatusCode::Unsupported,
		"camera device does not support native timed capture windows"));
}

inline core::Result<void> ICameraDevice::setTimedCaptureEnabled(bool) {
	return core::Result<void>::failure(core::Status::error(
		core::StatusCode::Unsupported,
		"camera device does not support native timed capture windows"));
}

inline core::Result<void> ICameraDevice::setExposureMicroseconds(double) {
	return core::Result<void>::failure(core::Status::error(
		core::StatusCode::Unsupported,
		"camera device does not support runtime exposure control"));
}

inline core::Result<void> ICameraDevice::setGain(double) {
	return core::Result<void>::failure(core::Status::error(
		core::StatusCode::Unsupported,
		"camera device does not support runtime gain control"));
}

} // namespace visionRuntime::camera