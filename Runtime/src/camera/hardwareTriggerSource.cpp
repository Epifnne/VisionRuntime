#include "camera/hardwareTriggerSource.hpp"
#include "cameraFrameReceiver.hpp"

#include <utility>

namespace visionRuntime::camera {

core::Result<std::unique_ptr<HardwareTriggerSource>> HardwareTriggerSource::create(
	std::unique_ptr<ICameraDevice> device, HardwareTriggerSourceOptions options) {
	if (!device) {
		return core::Result<std::unique_ptr<HardwareTriggerSource>>::failure(
			core::Status::error(core::StatusCode::InvalidArgument,
				"hardware trigger source requires a device"));
	}
	if (!options.isValid()) {
		return core::Result<std::unique_ptr<HardwareTriggerSource>>::failure(
			core::Status::error(core::StatusCode::InvalidArgument,
				"invalid hardware trigger source options"));
	}
	if (!device->capabilities().supportsHardwareTrigger) {
		return core::Result<std::unique_ptr<HardwareTriggerSource>>::failure(
			core::Status::error(core::StatusCode::Unsupported,
				"camera device does not support hardware trigger"));
	}
	auto receiver = std::make_unique<detail::CameraFrameReceiver>(
		std::move(device),
		CameraAcquisitionOptions{
			.mode = AcquisitionMode::HardwareTrigger, .hardwareTrigger = options.trigger},
		options.noFrameTimeout, "hardware trigger");
	return core::Result<std::unique_ptr<HardwareTriggerSource>>::success(
		std::unique_ptr<HardwareTriggerSource>(
			new HardwareTriggerSource(std::move(receiver))));
}

HardwareTriggerSource::HardwareTriggerSource(
	std::unique_ptr<detail::CameraFrameReceiver> receiver) noexcept
	: receiver_(std::move(receiver)) {}

HardwareTriggerSource::~HardwareTriggerSource() = default;

core::Result<void> HardwareTriggerSource::start(FrameCallback callback) {
	return receiver_->start(std::move(callback));
}

void HardwareTriggerSource::requestStop() noexcept { receiver_->requestStop(); }
void HardwareTriggerSource::wait() noexcept { receiver_->wait(); }
bool HardwareTriggerSource::isRunning() const noexcept { return receiver_->isRunning(); }
FrameSourceInfo HardwareTriggerSource::info() const { return receiver_->info(); }
ICameraDevice* HardwareTriggerSource::cameraDevice() const noexcept {
	return receiver_->cameraDevice();
}

} // namespace visionRuntime::camera
