#pragma once

#include "camera/eventTriggerSource.hpp"
#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/taskHandle.hpp"
#include "logs/logger.hpp"
#include "pipeline/frameIdentity.hpp"
#include "pipeline/pipelinePacket.hpp"
#include "runtime/aggregator.hpp"
#include "runtime/iSession.hpp"
#include "vision/captureIdentity.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace visionRuntime::runtime {

// Credits include final results until their delivery callback returns. Slow
// delivery can reject new inspections even after inspectionsInFlight reaches zero.
struct InspectionSessionOptions {
	std::size_t maxInspectionsInFlight = 128;
	// Zero uses sourceCount().
	std::size_t maxCaptureSlotsPerInspection = 0;
};

struct InspectionSummary {
	SessionSummary frames;
	std::size_t inspectionsStarted = 0;
	std::size_t inspectionsInFlight = 0;
	std::size_t inspectionsCompleted = 0;
	std::size_t ok = 0;
	std::size_t ng = 0;
	std::size_t fault = 0;
	std::size_t eventCapacity = 0;
	std::size_t eventHighWaterMark = 0;
	std::size_t outboxCapacity = 0;
	std::size_t outboxHighWaterMark = 0;
	std::optional<executor::StopMode> stopMode;
};

template<typename ResultType>
using TypedResultObserver = std::function<void(
	const pipeline::FrameIdentity&, const core::Result<ResultType>&)>;

namespace detail {

using SlotCompletionCallback = std::function<void(
	executor::TaskId, core::Result<std::shared_ptr<const void>>)>;

using RouteSubmitFn = std::function<core::Result<void>(
	pipeline::PipelinePacket,
	std::shared_ptr<executor::ExecutionScope>,
	SlotCompletionCallback)>;

struct OwnedExecutorHandle {
	const void* rawAddress = nullptr;
	std::function<void(executor::StopMode)> stopFn;
	std::function<void()> waitFn;
};

} // namespace detail

// Event-driven inspection session with a dedicated single-threaded coordinator
// and dedicated delivery thread. Supports arbitrary per-camera executor types
// (owned or borrowed from VisionRuntime) and pluggable IAggregator policies.
class InspectionSession final : public ISession {
public:
	explicit InspectionSession(
		std::shared_ptr<IAggregator> aggregator,
		InspectionSessionOptions options = {});
	~InspectionSession() override;

	InspectionSession(const InspectionSession&) = delete;
	InspectionSession& operator=(const InspectionSession&) = delete;
	InspectionSession(InspectionSession&&) = delete;
	InspectionSession& operator=(InspectionSession&&) = delete;

	template<typename ResultType>
	[[nodiscard]] core::Result<void> addCameraRoute(
		std::uint32_t cameraId,
		std::unique_ptr<camera::EventTriggerSource> source,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		bool ownedExecutor = true,
		TypedResultObserver<ResultType> typedObserver = {}) {
		if (!source || !executor) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"camera route requires a non-null source and executor"));
		}

		detail::RouteSubmitFn submitFn =
			[executor, typedObserver = std::move(typedObserver)](
				pipeline::PipelinePacket packet,
				std::shared_ptr<executor::ExecutionScope> scope,
				detail::SlotCompletionCallback completion) -> core::Result<void> {
			const auto identity = packet.identity();
			auto submitted = executor->submitScoped(
				std::move(packet),
				std::move(scope),
				[typedObserver, identity, completion = std::move(completion)](
					executor::TaskId taskId, const core::Result<ResultType>& result) {
					if (typedObserver) {
						try {
							typedObserver(identity, result);
						} catch (...) {
							logs::error("typed result observer threw an exception");
						}
					}
					if (!result) {
						completion(taskId,
							core::Result<std::shared_ptr<const void>>::failure(result.status()));
						return;
					}
					completion(taskId,
						core::Result<std::shared_ptr<const void>>::success(
							std::make_shared<const ResultType>(result.value())));
				});
			if (!submitted) {
				return core::Result<void>::failure(submitted.status());
			}
			return core::Result<void>::success();
		};

		std::optional<detail::OwnedExecutorHandle> ownedHandle;
		if (ownedExecutor) {
			ownedHandle = detail::OwnedExecutorHandle{
				.rawAddress = executor.get(),
				.stopFn = [executor](executor::StopMode mode) noexcept {
					executor->requestStop(mode);
				},
				.waitFn = [executor]() noexcept {
					executor->wait();
				}
			};
		}

		return addCameraRouteErased(
			cameraId, std::move(source), std::move(submitFn), std::move(ownedHandle));
	}

	[[nodiscard]] core::Result<void> start() override;
	void requestStop(
		executor::StopMode mode = executor::StopMode::Graceful) noexcept override;
	SessionSummary wait() override;
	[[nodiscard]] SessionSummary currentSummary() const override;
	[[nodiscard]] InspectionSummary inspectionSummary() const;
	[[nodiscard]] bool stopRequested() const override;
	[[nodiscard]] bool isRunning() const override;

	[[nodiscard]] std::size_t sourceCount() const noexcept override;
	[[nodiscard]] camera::IFrameSource* source(std::size_t index) const noexcept override {
		(void)index;
		return nullptr;
	}
	[[nodiscard]] std::uint32_t cameraId(std::size_t sourceIndex) const;
	[[nodiscard]] camera::ICameraDevice* cameraDevice(
		std::size_t sourceIndex) const noexcept override;
	[[nodiscard]] bool allowsDirectTrigger(std::size_t index) const noexcept override {
		(void)index;
		return false;
	}
	[[nodiscard]] core::Result<void> addSessionObservers(
		SessionObservers observers) override;

	[[nodiscard]] core::Result<std::uint64_t> beginInspection(
		std::uint64_t workpieceId,
		std::vector<CaptureSlot> requiredSlots,
		std::chrono::milliseconds timeout);

	// The optional deadline bounds capture queueing/response, not inference.
	[[nodiscard]] core::Result<vision::CaptureIdentity> requestCapture(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		std::optional<std::chrono::steady_clock::time_point> deadline = {});

private:
	core::Result<void> addCameraRouteErased(
		std::uint32_t cameraId,
		std::unique_ptr<camera::EventTriggerSource> source,
		detail::RouteSubmitFn submitFn,
		std::optional<detail::OwnedExecutorHandle> ownedHandle);

	class Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace visionRuntime::runtime
