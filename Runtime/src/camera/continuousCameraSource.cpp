#include "camera/continuousCameraSource.hpp"
#include "cameraFrameReceiver.hpp"

#include <utility>

namespace visionRuntime::camera {

core::Result<std::unique_ptr<ContinuousCameraSource>> ContinuousCameraSource::create(
	std::unique_ptr<ICameraDevice> device, ContinuousCameraSourceOptions options) {
	if (!device) {
		return core::Result<std::unique_ptr<ContinuousCameraSource>>::failure(
			core::Status::error(core::StatusCode::InvalidArgument,
				"continuous camera source requires a device"));
	}
	if (!options.isValid()) {
		return core::Result<std::unique_ptr<ContinuousCameraSource>>::failure(
			core::Status::error(core::StatusCode::InvalidArgument,
				"invalid continuous camera source options"));
	}
	auto receiver = std::make_unique<detail::CameraFrameReceiver>(
		std::move(device),
		CameraAcquisitionOptions{
			.mode = AcquisitionMode::Continuous, .frameRate = options.frameRate},
		options.noFrameTimeout, "continuous camera");
	return core::Result<std::unique_ptr<ContinuousCameraSource>>::success(
		std::unique_ptr<ContinuousCameraSource>(
			new ContinuousCameraSource(std::move(receiver))));
}

ContinuousCameraSource::ContinuousCameraSource(
	std::unique_ptr<detail::CameraFrameReceiver> receiver) noexcept
	: receiver_(std::move(receiver)) {}

ContinuousCameraSource::~ContinuousCameraSource() = default;

core::Result<void> ContinuousCameraSource::start(FrameCallback callback) {
	return receiver_->start(std::move(callback));
}

void ContinuousCameraSource::requestStop() noexcept { receiver_->requestStop(); }
void ContinuousCameraSource::wait() noexcept { receiver_->wait(); }
bool ContinuousCameraSource::isRunning() const noexcept { return receiver_->isRunning(); }
FrameSourceInfo ContinuousCameraSource::info() const { return receiver_->info(); }
ICameraDevice* ContinuousCameraSource::cameraDevice() const noexcept {
	return receiver_->cameraDevice();
}

} // namespace visionRuntime::camera
