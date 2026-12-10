#pragma once

#include "camera/cameraSourceOptions.hpp"
#include "camera/iCameraDevice.hpp"
#include "camera/iFrameSource.hpp"

#include <memory>

namespace visionRuntime::camera {

namespace detail { class CameraFrameReceiver; }

class ContinuousCameraSource final : public IFrameSource {
public:
	[[nodiscard]] bool failureIsTerminal(
		const core::Status&) const noexcept override { return true; }
	[[nodiscard]] static core::Result<std::unique_ptr<ContinuousCameraSource>> create(
		std::unique_ptr<ICameraDevice> device,
		ContinuousCameraSourceOptions options = {});

	~ContinuousCameraSource() override;

	ContinuousCameraSource(const ContinuousCameraSource&) = delete;
	ContinuousCameraSource& operator=(const ContinuousCameraSource&) = delete;
	ContinuousCameraSource(ContinuousCameraSource&&) = delete;
	ContinuousCameraSource& operator=(ContinuousCameraSource&&) = delete;

	core::Result<void> start(FrameCallback callback) override;
	void requestStop() noexcept override;
	void wait() noexcept override;
	[[nodiscard]] bool isRunning() const noexcept override;
	[[nodiscard]] FrameSourceInfo info() const override;
	[[nodiscard]] ICameraDevice* cameraDevice() const noexcept override;

private:
	explicit ContinuousCameraSource(
		std::unique_ptr<detail::CameraFrameReceiver> receiver) noexcept;

	std::unique_ptr<detail::CameraFrameReceiver> receiver_;
};

} // namespace visionRuntime::camera
