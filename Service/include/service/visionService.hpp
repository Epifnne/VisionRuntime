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

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <version>

namespace visionService {

namespace detail {

template<typename T>
class MutexAtomicSharedPtr {
public:
	MutexAtomicSharedPtr() noexcept = default;
	explicit MutexAtomicSharedPtr(std::shared_ptr<T> desired) noexcept
		: value_(std::move(desired)) {}

	MutexAtomicSharedPtr(const MutexAtomicSharedPtr&) = delete;
	MutexAtomicSharedPtr& operator=(const MutexAtomicSharedPtr&) = delete;
	MutexAtomicSharedPtr(MutexAtomicSharedPtr&&) = delete;
	MutexAtomicSharedPtr& operator=(MutexAtomicSharedPtr&&) = delete;

	[[nodiscard]] std::shared_ptr<T> load(
		std::memory_order = std::memory_order_seq_cst) const noexcept {
		std::lock_guard lock(mutex_);
		return value_;
	}

	void store(
		std::shared_ptr<T> desired,
		std::memory_order = std::memory_order_seq_cst) noexcept {
		// Release the replaced pointer outside the lock so custom deleters or
		// destructors cannot re-enter this lock or invert lock ordering.
		std::shared_ptr<T> previous;
		{
			std::lock_guard lock(mutex_);
			previous = std::move(value_);
			value_ = std::move(desired);
		}
	}

	[[nodiscard]] std::shared_ptr<T> exchange(
		std::shared_ptr<T> desired,
		std::memory_order = std::memory_order_seq_cst) noexcept {
		std::shared_ptr<T> previous;
		{
			std::lock_guard lock(mutex_);
			previous = std::move(value_);
			value_ = std::move(desired);
		}
		return previous;
	}

private:
	mutable std::mutex mutex_;
	std::shared_ptr<T> value_;
};

#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
template<typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;
#else
template<typename T>
using AtomicSharedPtr = MutexAtomicSharedPtr<T>;
#endif

} // namespace detail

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
	detail::AtomicSharedPtr<IProductWorkLifecycle> productWork_;
	detail::AtomicSharedPtr<endpoints::OperationAdmission> admission_;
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
