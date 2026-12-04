/**
 * @file visionService.hpp
 * @brief Application service facade: profile loading, session lifecycle, camera
 * service, metrics aggregation and the endpoint registry contract.
 */

#pragma once

#include "camera/cameraService.hpp"
#include "core/result.hpp"
#include "endpoints/endpointDispatcher.hpp"
#include "endpoints/endpointRegistry.hpp"
#include "metrics/metricsAggregator.hpp"
#include "profile/productProfile.hpp"
#include "session/sessionController.hpp"
#include "session/sessionAssembler.hpp"
#include "exports/productApplication.hpp"

#include <filesystem>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace visionService {

namespace serviceCamera = visionService::camera;

using ProductRuntimeFactory = std::function<core::Result<
	std::unique_ptr<session::IInspectionSession>>(const profile::ProductProfile&,
		endpoints::EndpointRegistry&)>;

class VisionService {
public:
	explicit VisionService(ProductRuntimeFactory runtimeFactory = {});
	explicit VisionService(ProductApplicationFactory applicationFactory);
	~VisionService();

	VisionService(const VisionService&) = delete;
	VisionService& operator=(const VisionService&) = delete;
	VisionService(VisionService&&) = delete;
	VisionService& operator=(VisionService&&) = delete;

	[[nodiscard]] core::Result<void> loadProfile(
		const std::filesystem::path& path);
	visionRuntime::executor::FrameOutcomeCallback<session::SessionResult>
		resultObserver;

	[[nodiscard]] endpoints::EndpointRegistry& endpoints() noexcept;
	[[nodiscard]] session::SessionController& sessionController() noexcept;
	[[nodiscard]] serviceCamera::CameraService& cameraService() noexcept;
	[[nodiscard]] const profile::ProductProfile& profile() const noexcept;

	/// Registry manifest JSON; consumed by visionDesigner.
	[[nodiscard]] std::string exportManifest() const;

	/// Quiesces product/core work before disconnecting exports and draining.
	/// Must run on an external control thread; rejected calls are logged.
	void shutdown() noexcept;

	/// Publishes the session summary and lifecycle state snapshots.
	void metricsPublishSummary() noexcept;

private:
	[[nodiscard]] core::Result<void> loadProfileImpl(const std::filesystem::path& path);
	[[nodiscard]] core::Result<void> shutdownImpl();
	[[nodiscard]] core::Result<void> requestProductStop(
		visionRuntime::executor::StopMode mode =
			visionRuntime::executor::StopMode::Graceful);
	[[nodiscard]] core::Result<void> checkTeardownThread() const;
	[[nodiscard]] core::Result<void> recover(
		const std::shared_ptr<endpoints::OperationAdmission>& admission);
	[[nodiscard]] core::Result<void> registerCoreEndpoints();
	[[nodiscard]] core::Result<void> applyEndpointExposure();

	endpoints::EndpointDispatcher dispatcher_;
	endpoints::EndpointRegistry registry_;
	session::SessionController sessionController_;
	serviceCamera::CameraService cameraService_;
	metrics::MetricsAggregator metrics_;
	profile::ProductProfile profile_;
	ProductRuntimeFactory runtimeFactory_;
	ProductApplicationFactory applicationFactory_;
	std::unique_ptr<exports::BusinessExports> productExports_;
	std::unique_ptr<session::IInspectionSession> pendingSession_;
	std::atomic<std::shared_ptr<IProductWorkLifecycle>> productWork_;
	std::atomic<std::shared_ptr<endpoints::OperationAdmission>> admission_;
	/// Only external load/recover/shutdown paths take this lock, never handlers.
	std::mutex lifecycleMutex_;
	/// Serializes core start with closing admission and signalling core stop.
	std::mutex sessionAdmissionMutex_;
	std::string expectedProductManifest_;
	bool profileLoaded_ = false;
	std::filesystem::path profilePath_;
	std::shared_ptr<std::vector<std::pair<std::uint32_t, std::string>>>
		streamBindings_;
	/// Non-owning; owned by the executor of the current session. Null when no
	/// profile is loaded.
	visionRuntime::benchmark::TimedPipeline<session::SessionResult>*
		timedPipeline_ = nullptr;
	/// Periodically publishes live summary/performance while a run is active.
	std::jthread metricsThread_;
	/// Guards metricsThread_ (assigned by command invocations, the session
	/// completion callback and shutdown from different threads).
	std::mutex metricsThreadMutex_;
};

} // namespace visionService
