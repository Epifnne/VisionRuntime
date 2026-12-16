#include "executor/nodeGroupExecutor.hpp"
#include "executor/serialPipelineExecutor.hpp"
#include "memory/cpuAllocator.hpp"
#include "pipeline/partPipeline.hpp"
#include "runtime/aggregator.hpp"
#include "runtime/inspectionSession.hpp"
#include "runtime/visionRuntime.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace visionRuntime;
using namespace std::chrono_literals;

class TestCamera final : public camera::ICameraDevice {
public:
	explicit TestCamera(bool automatic = true) : automatic_(automatic) {
		capabilities_.supportsSoftwareTrigger = true;
	}

	core::Result<void> startAcquisition(
		camera::CameraAcquisitionOptions options, camera::FrameCallback callback) override {
		std::lock_guard lock(mutex_);
		if (failStart) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::Unavailable, "test camera failed to start"));
		}
		mode = options.mode;
		callback_ = std::move(callback);
		running_ = true;
		return core::Result<void>::success();
	}
	void requestStop() noexcept override {
		std::lock_guard lock(mutex_);
		running_ = false;
		ready_.notify_all();
	}
	void wait() noexcept override {
		{
			std::unique_lock lock(mutex_);
			ready_.wait(lock, [this] { return callbacks_ == 0; });
			callback_ = {};
		}
		if (waitHook) { waitHook(); }
	}
	bool isAcquiring() const noexcept override {
		std::lock_guard lock(mutex_);
		return running_;
	}
	core::Result<void> softwareTrigger() override {
		{
			std::lock_guard lock(mutex_);
			if (!running_) {
				return core::Result<void>::failure(core::Status::error(
					core::StatusCode::InvalidState, "test camera is stopped"));
			}
			++triggers_;
			ready_.notify_all();
		}
		if (automatic_) {
			emit();
			if (duplicateResponse) {
				emit();
			}
		}
		return core::Result<void>::success();
	}
	void emit(std::optional<std::uint64_t> explicitSequence = {}) {
		camera::FrameCallback callback;
		std::uint64_t sequence;
		{
			std::lock_guard lock(mutex_);
			if (!callback_) {
				return;
			}
			callback = callback_;
			sequence = explicitSequence.value_or(triggers_);
			++callbacks_;
		}
		auto buffer = memory::CpuAllocator{}.allocate(4);
		ASSERT_TRUE(buffer);
		callback(vision::Frame::create(std::move(buffer).value(), 1, 1,
			vision::PixelFormat::Gray8, 1, {.sequenceNumber = sequence}, 2));
		{
			std::lock_guard lock(mutex_);
			--callbacks_;
			ready_.notify_all();
		}
	}
	void emitStatus(core::Status status) {
		camera::FrameCallback callback;
		{
			std::lock_guard lock(mutex_);
			if (!callback_) {
				return;
			}
			callback = callback_;
			++callbacks_;
		}
		callback(core::Result<vision::Frame>::failure(std::move(status)));
		{
			std::lock_guard lock(mutex_);
			--callbacks_;
			ready_.notify_all();
		}
	}
	bool awaitTriggers(std::size_t count) {
		std::unique_lock lock(mutex_);
		return ready_.wait_for(lock, 1s, [&] { return triggers_ >= count; });
	}
	std::size_t triggerCount() const {
		std::lock_guard lock(mutex_);
		return triggers_;
	}
	const camera::CameraDeviceInfo& deviceInfo() const noexcept override { return info_; }
	const camera::CameraCapabilities& capabilities() const noexcept override { return capabilities_; }
	vision::FrameSpec outputSpec() const override {
		return {{vision::PixelFormat::Gray8}, 1, 1, core::Device::cpu()};
	}
	bool failStart = false;
	bool duplicateResponse = false;
	std::function<void()> waitHook;
	camera::AcquisitionMode mode = camera::AcquisitionMode::Continuous;

private:
	bool automatic_;
	mutable std::mutex mutex_;
	std::condition_variable ready_;
	camera::FrameCallback callback_;
	std::size_t triggers_ = 0;
	std::size_t callbacks_ = 0;
	bool running_ = false;
	camera::CameraDeviceInfo info_;
	camera::CameraCapabilities capabilities_;
};

camera::CaptureRequest makeRequest(std::uint64_t captureId, std::chrono::milliseconds timeout = 1s) {
	return {{11, 22, captureId, 3}, std::chrono::steady_clock::now() + timeout};
}

struct Captures {
	std::mutex mutex;
	std::condition_variable ready;
	std::vector<vision::CaptureIdentity> identities;
	std::vector<core::StatusCode> codes;
	bool waitFor(std::size_t count) {
		std::unique_lock lock(mutex);
		return ready.wait_for(lock, 2s, [&] { return codes.size() >= count; });
	}
	camera::CaptureCallback callback() {
		return [this](const auto& req, core::Result<vision::Frame> frame) {
			std::lock_guard lock(mutex);
			identities.push_back(req.identity);
			codes.push_back(frame.status().code());
			if (frame) {
				EXPECT_EQ(frame->metadata().capture, req.identity);
				EXPECT_EQ(frame->byteOffset(), 2U);
				pipeline::PipelinePacket packet(std::move(frame).value(), {}, 3);
				packet.completeImagePreparation();
				EXPECT_EQ(packet.identity().metadata.capture, req.identity);
			}
			ready.notify_all();
		};
	}
};

struct SimpleResults {
	std::mutex mutex;
	std::condition_variable ready;
	std::vector<runtime::SimpleInspectionResult> values;
	void observe(const runtime::SimpleInspectionResult& result) {
		std::lock_guard lock(mutex);
		values.push_back(result);
		ready.notify_all();
	}
	bool waitFor(std::size_t count) {
		std::unique_lock lock(mutex);
		return ready.wait_for(lock, 2s, [&] { return values.size() >= count; });
	}
};

template<typename T, typename Input = pipeline::PipelinePacket>
class ConstantPipeline final : public pipeline::IVisionPipeline<T, Input> {
public:
	explicit ConstantPipeline(T value, std::chrono::milliseconds delay = {})
		: value_(std::move(value)), delay_(delay) {}
	core::Result<T> run(Input input) override {
		if constexpr (std::is_same_v<Input, pipeline::PipelinePacket>) {
			EXPECT_TRUE(input.identity().metadata.capture);
		}
		if (delay_.count() > 0) {
			std::this_thread::sleep_for(delay_);
		}
		return core::Result<T>::success(value_);
	}
private:
	T value_;
	std::chrono::milliseconds delay_;
};

template<typename T>
class FailingPipeline final : public pipeline::IVisionPipeline<T> {
public:
	explicit FailingPipeline(core::Status status) : status_(std::move(status)) {}
	core::Result<T> run(pipeline::PipelinePacket) override {
		return core::Result<T>::failure(status_);
	}
private:
	core::Status status_;
};

struct Gate {
	std::mutex mutex;
	std::condition_variable ready;
	bool entered = false;
	bool released = false;
	bool awaitEntry() {
		std::unique_lock lock(mutex);
		return ready.wait_for(lock, 1s, [this] { return entered; });
	}
	void release() {
		std::lock_guard lock(mutex);
		released = true;
		ready.notify_all();
	}
};

struct ReleaseGate {
	Gate& gate;
	~ReleaseGate() { gate.release(); }
};

class GatedViewPipeline final : public pipeline::IVisionPipeline<runtime::ViewDecision> {
public:
	explicit GatedViewPipeline(Gate& gate) : gate_(gate) {}
	core::Result<runtime::ViewDecision> run(pipeline::PipelinePacket) override {
		std::unique_lock lock(gate_.mutex);
		gate_.entered = true;
		gate_.ready.notify_all();
		gate_.ready.wait(lock, [this] { return gate_.released; });
		return core::Result<runtime::ViewDecision>::success(runtime::ViewDecision::Ok);
	}
private:
	Gate& gate_;
};

core::Result<void> addSimpleRoute(
	runtime::InspectionSession& session,
	std::uint32_t cameraId,
	runtime::ViewDecision decision = runtime::ViewDecision::Ok,
	std::chrono::milliseconds delay = {},
	executor::ExecutorOptions options = {}) {
	auto source = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	if (!source) {
		return core::Result<void>::failure(source.status());
	}
	options.queueFullPolicy = executor::QueueFullPolicy::Drop;
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<ConstantPipeline<runtime::ViewDecision>>(decision, delay),
		options);
	if (!exec) {
		return core::Result<void>::failure(exec.status());
	}
	return session.addCameraRoute<runtime::ViewDecision>(
		cameraId, std::move(source).value(), std::move(exec).value(), true);
}

std::shared_ptr<runtime::SimpleViewAggregator> makeSimpleAggregator(SimpleResults& results) {
	return std::make_shared<runtime::SimpleViewAggregator>(
		[&results](const auto& result) { results.observe(result); });
}

// ============================================================================
// EventTriggerSource tests
// ============================================================================

TEST(EventTriggerSourceTest, ValidatesConstructionAndDoesNotTriggerUntilRequested) {
	EXPECT_FALSE(camera::EventTriggerSource::create(nullptr));
	EXPECT_FALSE(camera::EventTriggerSource::create(std::make_unique<TestCamera>(),
		{.queueCapacity = 0}));
	auto device = std::make_unique<TestCamera>();
	auto* raw = device.get();
	auto made = camera::EventTriggerSource::create(std::move(device));
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	EXPECT_FALSE(source->request(makeRequest(1)));
	EXPECT_FALSE(source->start({}));
	Captures captures;
	ASSERT_TRUE(source->start(captures.callback()));
	EXPECT_EQ(raw->mode, camera::AcquisitionMode::SoftwareTrigger);
	EXPECT_EQ(raw->triggerCount(), 0U);
	ASSERT_TRUE(source->request(makeRequest(1)));
	ASSERT_TRUE(captures.waitFor(1));
	source->requestStop();
	source->wait();
	EXPECT_EQ(captures.codes, std::vector{core::StatusCode::Ok});
	EXPECT_FALSE(source->start(captures.callback()));
}

TEST(EventTriggerSourceTest, BoundedQueueCancelsEveryAcceptedRequestExactlyOnce) {
	auto device = std::make_unique<TestCamera>(false);
	auto* raw = device.get();
	auto made = camera::EventTriggerSource::create(std::move(device), {.queueCapacity = 1});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	Captures captures;
	ASSERT_TRUE(source->start(captures.callback()));
	ASSERT_TRUE(source->request(makeRequest(1)));
	ASSERT_TRUE(raw->awaitTriggers(1));
	ASSERT_TRUE(source->request(makeRequest(2)));
	auto overflow = source->request(makeRequest(3));
	ASSERT_FALSE(overflow);
	EXPECT_EQ(overflow.status().code(), core::StatusCode::QueueFull);
	source->requestStop();
	source->wait();
	ASSERT_EQ(captures.codes.size(), 2U);
	EXPECT_EQ(captures.codes[0], core::StatusCode::Cancelled);
	EXPECT_EQ(captures.codes[1], core::StatusCode::Cancelled);
	EXPECT_EQ(raw->triggerCount(), 1U);
}

TEST(EventTriggerSourceTest, TimeoutLatchesFaultAndLateFrameCannotSatisfyAnotherCapture) {
	auto device = std::make_unique<TestCamera>(false);
	auto* raw = device.get();
	auto made = camera::EventTriggerSource::create(std::move(device),
		{.responseTimeout = 30ms});
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	Captures captures;
	ASSERT_TRUE(source->start(captures.callback()));
	ASSERT_TRUE(source->request(makeRequest(1)));
	ASSERT_TRUE(raw->awaitTriggers(1));
	ASSERT_TRUE(source->request(makeRequest(2)));
	ASSERT_TRUE(captures.waitFor(2));
	raw->emit();
	EXPECT_FALSE(source->request(makeRequest(3)));
	source->requestStop();
	source->wait();
	ASSERT_EQ(captures.codes.size(), 2U);
	EXPECT_EQ(captures.codes[0], core::StatusCode::DeadlineExceeded);
	EXPECT_EQ(captures.codes[1], core::StatusCode::DeadlineExceeded);
	EXPECT_EQ(raw->triggerCount(), 1U);
}

TEST(EventTriggerSourceTest, DuplicateDeviceResponseFaultsInsteadOfBeingReused) {
	auto device = std::make_unique<TestCamera>();
	device->duplicateResponse = true;
	auto made = camera::EventTriggerSource::create(std::move(device));
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	Captures captures;
	ASSERT_TRUE(source->start(captures.callback()));
	ASSERT_TRUE(source->request(makeRequest(1)));
	ASSERT_TRUE(captures.waitFor(1));
	EXPECT_FALSE(source->request(makeRequest(2)));
	source->requestStop();
	source->wait();
	ASSERT_EQ(captures.codes.size(), 1U);
	EXPECT_EQ(captures.codes[0], core::StatusCode::DataLoss);
}

TEST(EventTriggerSourceTest, ExpiredQueuedCaptureIsNotTriggeredAndDoesNotFaultHealthyCamera) {
	auto device = std::make_unique<TestCamera>(false);
	auto* raw = device.get();
	auto made = camera::EventTriggerSource::create(std::move(device));
	ASSERT_TRUE(made);
	auto source = std::move(made).value();
	Captures captures;
	ASSERT_TRUE(source->start(captures.callback()));
	ASSERT_TRUE(source->request(makeRequest(1)));
	ASSERT_TRUE(raw->awaitTriggers(1));
	ASSERT_TRUE(source->request(makeRequest(2, 20ms)));
	std::this_thread::sleep_for(40ms);
	raw->emit();
	ASSERT_TRUE(captures.waitFor(2));
	ASSERT_TRUE(source->request(makeRequest(3)));
	ASSERT_TRUE(raw->awaitTriggers(2));
	raw->emit();
	ASSERT_TRUE(captures.waitFor(3));
	source->requestStop();
	source->wait();
	EXPECT_EQ(captures.codes, (std::vector{core::StatusCode::Ok,
		core::StatusCode::DeadlineExceeded, core::StatusCode::Ok}));
	EXPECT_EQ(raw->triggerCount(), 2U);
}

// ============================================================================
// InspectionSession + SimpleViewAggregator concurrency & contract tests
// ============================================================================

TEST(InspectionSessionTest, RoutesDifferentResultTypesAndWaitsForAllViewsBeforeNg) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ASSERT_TRUE(addSimpleRoute(session, 0, runtime::ViewDecision::Ok));

	auto source = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	ASSERT_TRUE(source);
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<ConstantPipeline<runtime::ViewDecision>>(runtime::ViewDecision::Ng));
	ASSERT_TRUE(exec);
	std::atomic_size_t typedResults = 0;
	ASSERT_TRUE(session.addCameraRoute<runtime::ViewDecision>(
		1, std::move(source).value(), std::move(exec).value(), true,
		[&](const auto& identity, const auto& result) {
			EXPECT_EQ(identity.sourceId, 1U);
			EXPECT_EQ(identity.metadata.capture->workpieceId, 17U);
			ASSERT_TRUE(result);
			EXPECT_EQ(result.value(), runtime::ViewDecision::Ng);
			++typedResults;
		}));

	EXPECT_FALSE(session.allowsDirectTrigger(0));
	ASSERT_TRUE(session.start());
	auto inspection = session.beginInspection(17, {{0, 0}, {1, 0}}, 1s);
	ASSERT_TRUE(inspection);
	auto first = session.requestCapture(inspection.value(), {1, 0});
	ASSERT_TRUE(first);
	const auto limit = std::chrono::steady_clock::now() + 1s;
	while (typedResults == 0 && std::chrono::steady_clock::now() < limit) {
		std::this_thread::yield();
	}
	ASSERT_EQ(typedResults, 1U);
	{
		std::lock_guard lock(results.mutex);
		EXPECT_TRUE(results.values.empty());
	}
	ASSERT_TRUE(session.requestCapture(inspection.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(1));
	session.requestStop();
	session.wait();

	ASSERT_EQ(results.values.size(), 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Ng);
	EXPECT_EQ(results.values[0].inspectionId, inspection.value());
	ASSERT_EQ(results.values[0].views.size(), 2U);
	EXPECT_EQ(results.values[0].views[1].capture, first.value());
	EXPECT_EQ(results.values[0].views[1].frame->metadata.capture, first.value());
}

TEST(InspectionSessionTest, RejectsInvalidDuplicateAndUnplannedRequests) {
	SimpleResults results;
	runtime::InspectionSession session(
		makeSimpleAggregator(results), {.maxInspectionsInFlight = 1});
	ASSERT_TRUE(addSimpleRoute(session, 0));
	EXPECT_FALSE(session.beginInspection(1, {{0, 0}}, 1s));
	ASSERT_TRUE(session.start());
	EXPECT_FALSE(session.beginInspection(0, {{0, 0}}, 1s));
	EXPECT_FALSE(session.beginInspection(1, {{0, 0}, {0, 0}}, 1s));
	EXPECT_FALSE(session.beginInspection(1, {{2, 0}}, 1s));
	EXPECT_FALSE(session.beginInspection(1, {{0, 0}}, 0ms));
	auto inspection = session.beginInspection(1, {{0, 0}}, 1s);
	ASSERT_TRUE(inspection);
	EXPECT_FALSE(session.beginInspection(2, {{0, 0}}, 1s));
	EXPECT_FALSE(session.requestCapture(inspection.value(), {2, 0}));
	ASSERT_TRUE(session.requestCapture(inspection.value(), {0, 0}));
	EXPECT_FALSE(session.requestCapture(inspection.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(1));
	EXPECT_FALSE(session.requestCapture(inspection.value(), {0, 0}));
	session.requestStop();
	session.wait();
	ASSERT_EQ(results.values.size(), 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Ok);
}

TEST(InspectionSessionTest, MissingSlotTimesOutEvenWithoutAnotherIncomingEvent) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ASSERT_TRUE(addSimpleRoute(session, 0, runtime::ViewDecision::Ng));
	ASSERT_TRUE(addSimpleRoute(session, 1, runtime::ViewDecision::Ok));
	ASSERT_TRUE(session.start());
	auto inspection = session.beginInspection(1, {{0, 0}, {1, 0}}, 60ms);
	ASSERT_TRUE(inspection);
	ASSERT_TRUE(session.requestCapture(inspection.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(1));
	session.requestStop();
	session.wait();
	ASSERT_EQ(results.values.size(), 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Fault);
	EXPECT_EQ(results.values[0].views[1].status.code(), core::StatusCode::DeadlineExceeded);
	EXPECT_FALSE(results.values[0].views[1].capture);
	EXPECT_FALSE(session.requestCapture(inspection.value(), {1, 0}));
}

TEST(InspectionSessionTest, SlowPipelineCannotTurnAnExpiredInspectionIntoOk) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ASSERT_TRUE(addSimpleRoute(session, 0, runtime::ViewDecision::Ok, 120ms));
	ASSERT_TRUE(session.start());
	auto first = session.beginInspection(1, {{0, 0}}, 50ms);
	ASSERT_TRUE(first);
	ASSERT_TRUE(session.requestCapture(first.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(1));
	auto next = session.beginInspection(2, {{0, 0}}, 1s);
	ASSERT_TRUE(next);
	ASSERT_TRUE(session.requestCapture(next.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(2));
	session.requestStop();
	session.wait();
	ASSERT_EQ(results.values.size(), 2U);
	EXPECT_EQ(results.values[0].workpieceId, 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Fault);
	EXPECT_EQ(results.values[1].workpieceId, 2U);
	EXPECT_EQ(results.values[1].decision, runtime::InspectionDecision::Ok);
}

TEST(InspectionSessionTest, OverlappingWorkpiecesAndOutOfOrderSlotsRemainIsolated) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ASSERT_TRUE(addSimpleRoute(session, 0, runtime::ViewDecision::Ok));
	ASSERT_TRUE(addSimpleRoute(session, 1, runtime::ViewDecision::Ng));
	ASSERT_TRUE(session.start());
	auto a = session.beginInspection(101, {{0, 0}, {1, 0}}, 1s);
	auto b = session.beginInspection(102, {{0, 0}, {1, 0}}, 1s);
	ASSERT_TRUE(a);
	ASSERT_TRUE(b);
	ASSERT_TRUE(session.requestCapture(a.value(), {1, 0}));
	ASSERT_TRUE(session.requestCapture(b.value(), {0, 0}));
	ASSERT_TRUE(session.requestCapture(b.value(), {1, 0}));
	ASSERT_TRUE(results.waitFor(1));
	ASSERT_TRUE(session.requestCapture(a.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(2));
	session.requestStop();
	session.wait();
	ASSERT_EQ(results.values.size(), 2U);
	EXPECT_EQ(results.values[0].workpieceId, 102U);
	EXPECT_EQ(results.values[1].workpieceId, 101U);
	for (const auto& result : results.values) {
		EXPECT_EQ(result.decision, runtime::InspectionDecision::Ng);
		for (const auto& view : result.views) {
			ASSERT_TRUE(view.capture);
			EXPECT_EQ(view.capture->workpieceId, result.workpieceId);
			EXPECT_EQ(view.capture->inspectionId, result.inspectionId);
		}
	}
}

TEST(InspectionSessionTest, StopFaultsUntriggeredSlotsAndCannotRestart) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ASSERT_TRUE(addSimpleRoute(session, 0));
	ASSERT_TRUE(session.start());
	ASSERT_TRUE(session.beginInspection(1, {{0, 0}}, 1s));
	session.requestStop();
	const auto deadline = std::chrono::steady_clock::now() + 1s;
	while (!session.inspectionSummary().stopMode &&
		std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
	}
	EXPECT_FALSE(session.cameraDevice(0)->isAcquiring());
	session.wait();
	ASSERT_EQ(results.values.size(), 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Fault);
	EXPECT_EQ(results.values[0].views[0].status.code(), core::StatusCode::Cancelled);
	EXPECT_FALSE(session.start());
	EXPECT_FALSE(addSimpleRoute(session, 2));
}

TEST(InspectionSessionTest, StopDuringPipelineExecutionCannotPublishOk) {
	SimpleResults results;
	Gate gate;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ReleaseGate release{gate};
	auto source = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	ASSERT_TRUE(source);
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<GatedViewPipeline>(gate));
	ASSERT_TRUE(exec);
	ASSERT_TRUE(session.addCameraRoute<runtime::ViewDecision>(
		0, std::move(source).value(), std::move(exec).value(), true));
	ASSERT_TRUE(session.start());
	auto inspection = session.beginInspection(1, {{0, 0}}, 2s);
	ASSERT_TRUE(inspection);
	ASSERT_TRUE(session.requestCapture(inspection.value(), {0, 0}));
	ASSERT_TRUE(gate.awaitEntry());
	session.requestStop();
	gate.release();
	session.wait();
	ASSERT_EQ(results.values.size(), 1U);
	EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Fault);
	EXPECT_EQ(results.values[0].views[0].status.code(), core::StatusCode::Cancelled);
}

TEST(InspectionSessionTest, BusyPipelineRejectsWithoutBlockingAcquisitionThread) {
	SimpleResults results;
	Gate gate;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	ReleaseGate release{gate};
	auto source = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	ASSERT_TRUE(source);
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<GatedViewPipeline>(gate),
		{.queueCapacity = 1, .queueFullPolicy = executor::QueueFullPolicy::Drop});
	ASSERT_TRUE(exec);
	ASSERT_TRUE(session.addCameraRoute<runtime::ViewDecision>(
		0, std::move(source).value(), std::move(exec).value(), true));
	ASSERT_TRUE(session.start());
	auto first = session.beginInspection(1, {{0, 0}}, 2s);
	auto second = session.beginInspection(2, {{0, 0}}, 2s);
	auto third = session.beginInspection(3, {{0, 0}}, 2s);
	ASSERT_TRUE(first);
	ASSERT_TRUE(second);
	ASSERT_TRUE(third);
	ASSERT_TRUE(session.requestCapture(first.value(), {0, 0}));
	ASSERT_TRUE(gate.awaitEntry());
	ASSERT_TRUE(session.requestCapture(second.value(), {0, 0}));
	ASSERT_TRUE(session.requestCapture(third.value(), {0, 0}));
	ASSERT_TRUE(results.waitFor(1));
	{
		std::lock_guard lock(results.mutex);
		ASSERT_EQ(results.values[0].workpieceId, 3U);
		EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Fault);
		EXPECT_EQ(results.values[0].views[0].status.code(), core::StatusCode::QueueFull);
	}
	gate.release();
	ASSERT_TRUE(results.waitFor(3));
	session.requestStop();
	session.wait();
	EXPECT_EQ(results.values[1].decision, runtime::InspectionDecision::Ok);
	EXPECT_EQ(results.values[2].decision, runtime::InspectionDecision::Ok);
}

TEST(InspectionSessionTest, SaturatedDeliveryAllowsSynchronousObserverRequestsAndStopUpgrade) {
	SimpleResults results;
	Gate observerGate;
	std::latch reentered(1);
	std::uint64_t reentrantInspection = 0;
	runtime::InspectionSession* active = nullptr;
	auto aggregator = std::make_shared<runtime::SimpleViewAggregator>(
		[&](const auto& result) {
			if (result.workpieceId == 1) {
				{
					std::unique_lock lock(observerGate.mutex);
					observerGate.entered = true;
					observerGate.ready.notify_all();
					observerGate.ready.wait(lock, [&] { return observerGate.released; });
				}
				auto opened = active->beginInspection(99, {{0, 0}, {1, 0}}, 1s);
				EXPECT_FALSE(opened);
				if (!opened) {
					EXPECT_EQ(opened.status().code(), core::StatusCode::QueueFull);
				}
				EXPECT_FALSE(active->requestCapture(result.inspectionId, {0, 0}));
				EXPECT_TRUE(active->requestCapture(reentrantInspection, {0, 0}));
				EXPECT_TRUE(active->requestCapture(reentrantInspection, {1, 0}));
				reentered.count_down();
			}
			results.observe(result);
		});
	runtime::InspectionSession session(aggregator, {.maxInspectionsInFlight = 5});
	ReleaseGate release{observerGate};
	active = &session;
	ASSERT_TRUE(addSimpleRoute(session, 0));
	ASSERT_TRUE(addSimpleRoute(session, 1));
	ASSERT_TRUE(session.start());

	std::vector<std::uint64_t> ids;
	for (std::uint64_t workpiece = 1; workpiece <= 5; ++workpiece) {
		auto opened = session.beginInspection(workpiece, {{0, 0}, {1, 0}}, 2s);
		ASSERT_TRUE(opened);
		ids.push_back(opened.value());
	}
	reentrantInspection = ids.back();
	ASSERT_TRUE(session.requestCapture(ids[0], {0, 0}));
	ASSERT_TRUE(session.requestCapture(ids[0], {1, 0}));
	ASSERT_TRUE(observerGate.awaitEntry());

	std::barrier start(3);
	std::jthread a([&] {
		start.arrive_and_wait();
		for (std::size_t index = 1; index + 1 < ids.size(); ++index) {
			EXPECT_TRUE(session.requestCapture(ids[index], {0, 0}));
		}
	});
	std::jthread b([&] {
		start.arrive_and_wait();
		for (std::size_t index = 1; index + 1 < ids.size(); ++index) {
			EXPECT_TRUE(session.requestCapture(ids[index], {1, 0}));
		}
	});
	start.arrive_and_wait();
	a.join();
	b.join();

	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (session.inspectionSummary().inspectionsCompleted != ids.size() - 1 &&
		std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
	}
	EXPECT_EQ(session.inspectionSummary().inspectionsCompleted, ids.size() - 1);
	observerGate.release();
	reentered.wait();
	ASSERT_TRUE(results.waitFor(ids.size()));

	std::barrier stop(3);
	std::jthread graceful([&] { stop.arrive_and_wait(); session.requestStop(); });
	std::jthread immediate([&] {
		stop.arrive_and_wait();
		session.requestStop(executor::StopMode::Immediate);
	});
	stop.arrive_and_wait();
	graceful.join();
	immediate.join();
	session.wait();

	std::vector<std::uint64_t> delivered;
	for (const auto& result : results.values) { delivered.push_back(result.inspectionId); }
	std::sort(delivered.begin(), delivered.end());
	EXPECT_EQ(delivered, ids);
	const auto summary = session.inspectionSummary();
	EXPECT_EQ(summary.inspectionsStarted, summary.inspectionsCompleted);
	EXPECT_EQ(summary.inspectionsCompleted, summary.ok + summary.ng + summary.fault);
	EXPECT_EQ(summary.frames.received, 10U);
	EXPECT_LE(summary.eventHighWaterMark, summary.eventCapacity);
	EXPECT_LE(summary.outboxHighWaterMark, summary.outboxCapacity);
	EXPECT_GT(summary.outboxHighWaterMark, 5U);
}

TEST(InspectionSessionTest, SessionObserversDeliverFramesOutcomesAndFaultsOnDeliveryThread) {
	SimpleResults results;
	runtime::InspectionSession session(makeSimpleAggregator(results));
	auto device = std::make_unique<TestCamera>(false);
	auto* raw = device.get();
	auto source = camera::EventTriggerSource::create(std::move(device));
	ASSERT_TRUE(source);
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<ConstantPipeline<runtime::ViewDecision>>(runtime::ViewDecision::Ok));
	ASSERT_TRUE(exec);
	ASSERT_TRUE(session.addCameraRoute<runtime::ViewDecision>(
		7, std::move(source).value(), std::move(exec).value(), true));

	std::atomic_size_t frames = 0;
	std::atomic_size_t outcomes = 0;
	std::atomic_size_t missing = 0;
	ASSERT_TRUE(session.addSessionObservers({
		.frame = [&](std::uint32_t sourceId, const vision::Frame&) {
			EXPECT_EQ(sourceId, 0U);
			++frames;
		},
		.sourceFault = [&](const camera::SourceFault& fault) {
			EXPECT_FALSE(fault.terminal);
			missing += fault.missingFrames;
		},
		.outcome = [&](auto kind, const auto& identity, auto task, const core::Status& status) {
			EXPECT_EQ(kind, executor::FrameOutcome::Completed);
			EXPECT_TRUE(task);
			EXPECT_TRUE(status.isOk());
			EXPECT_EQ(identity.metadata.capture->viewId, 7U);
			++outcomes;
		}
	}));
	EXPECT_EQ(session.cameraId(0), 7U);
	EXPECT_NE(session.cameraDevice(0), nullptr);
	ASSERT_TRUE(session.start());
	EXPECT_FALSE(session.addSessionObservers({}));

	for (std::size_t i = 0; i < 2; ++i) {
		auto id = session.beginInspection(i + 1, {{7, 0}}, 1s);
		ASSERT_TRUE(id);
		ASSERT_TRUE(session.requestCapture(id.value(), {7, 0}));
		ASSERT_TRUE(raw->awaitTriggers(i + 1));
		raw->emit(i == 0 ? 100 : 103);
		ASSERT_TRUE(results.waitFor(i + 1));
	}

	session.requestStop();
	const auto frameSummary = session.wait();
	EXPECT_EQ(frames.load(), 2U);
	EXPECT_EQ(outcomes.load(), 2U);
	EXPECT_EQ(missing.load(), 2U);
	EXPECT_EQ(frameSummary.missingFrames, 2U);
	EXPECT_EQ(frameSummary.completed, 2U);
}

// ============================================================================
// HierarchicalPartAggregator + NodeGroupExecutor end-to-end test
// ============================================================================

TEST(InspectionSessionTest, HierarchicalPartAggregatorWithMultiExecutorNodeGroupDag) {
	enum class PartId { Head, Body };
	enum class ItemId { Surface, Edge, Dim };

	struct RoiBox { int score = 0; };
	struct Observation { double score = 0.0; };
	struct ItemValue { double maxScore = 0.0; };
	struct PartValue { bool ok = true; double worstScore = 0.0; };
	struct WorkpieceValue { bool ok = true; double worstScore = 0.0; };

	using Aggregator = runtime::HierarchicalPartAggregator<
		PartId, ItemId, Observation, ItemValue, PartValue, WorkpieceValue>;
	using Contribution = pipeline::DetectionContribution<ItemId, Observation>;
	using Contributions = std::vector<Contribution>;

	runtime::VisionRuntime runtime;

	// Register 3 shared executors in VisionRuntime: ROI detector (GPU-like),
	// Surface classifier, and Edge/Dim OpenCV analyzer.
	using SharedPacket = std::shared_ptr<const pipeline::PipelinePacket>;
	class RoiPipeline final : public pipeline::IVisionPipeline<RoiBox, SharedPacket> {
	public:
		core::Result<RoiBox> run(SharedPacket packet) override {
			const auto frameIdx = packet && packet->identity().metadata.capture
				? static_cast<int>(packet->identity().metadata.capture->frameIndex)
				: 0;
			return core::Result<RoiBox>::success(RoiBox{10 + frameIdx * 5});
		}
	};

	class SurfacePipeline final : public pipeline::IVisionPipeline<Contributions, RoiBox> {
	public:
		core::Result<Contributions> run(RoiBox roi) override {
			return core::Result<Contributions>::success(Contributions{
				{ItemId::Surface, core::Result<Observation>::success({static_cast<double>(roi.score)})}
			});
		}
	};

	class EdgeDimPipeline final : public pipeline::IVisionPipeline<Contributions, RoiBox> {
	public:
		core::Result<Contributions> run(RoiBox roi) override {
			return core::Result<Contributions>::success(Contributions{
				{ItemId::Edge, core::Result<Observation>::success({static_cast<double>(roi.score) + 1.0})},
				{ItemId::Dim, core::Result<Observation>::success({static_cast<double>(roi.score) + 2.0})}
			});
		}
	};

	auto roiExec = runtime::VisionRuntime::createSerialExecutor<RoiBox, SharedPacket>(
		std::make_unique<RoiPipeline>());
	auto surfaceExec = runtime::VisionRuntime::createSerialExecutor<Contributions, RoiBox>(
		std::make_unique<SurfacePipeline>());
	auto edgeDimExec = runtime::VisionRuntime::createSerialExecutor<Contributions, RoiBox>(
		std::make_unique<EdgeDimPipeline>());
	ASSERT_TRUE(roiExec && surfaceExec && edgeDimExec);
	ASSERT_TRUE(runtime.registerExecutor("roi", std::move(roiExec).value()));
	ASSERT_TRUE(runtime.registerExecutor("surface", std::move(surfaceExec).value()));
	ASSERT_TRUE(runtime.registerExecutor("edge-dim", std::move(edgeDimExec).value()));

	// Build a NodeGroup DAG: roi -> {surface, edge-dim}
	auto makePartSpec = []() {
		pipeline::PartPipelineBuilder<ItemId, Observation> builder;
		auto roi = builder.addGroup<RoiBox>("roi", "roi");
		auto surface = builder.addContributionGroup<RoiBox>(
			"surface", "surface", {ItemId::Surface});
		auto edgeDim = builder.addContributionGroup<RoiBox>(
			"edge-dim", "edge-dim", {ItemId::Edge, ItemId::Dim});
		builder.bind(surface, roi.output());
		builder.bind(edgeDim, roi.output());
		builder.dispatchToRegistry(roi);
		builder.dispatchToRegistry<RoiBox>(surface,
			[](const pipeline::GroupExecutionContext&, const RoiBox& box) {
				return core::Result<RoiBox>::success(box);
			});
		builder.dispatchToRegistry<RoiBox>(edgeDim,
			[](const pipeline::GroupExecutionContext&, const RoiBox& box) {
				return core::Result<RoiBox>::success(box);
			});
		return std::move(builder).build({ItemId::Surface, ItemId::Edge, ItemId::Dim});
	};

	auto specHead = makePartSpec();
	auto specBody = makePartSpec();
	ASSERT_TRUE(specHead) << specHead.status().toString();
	ASSERT_TRUE(specBody) << specBody.status().toString();

	auto headExecutor = runtime.createNodeGroupExecutor(std::move(specHead).value());
	auto bodyExecutor = runtime.createNodeGroupExecutor(std::move(specBody).value());
	ASSERT_TRUE(headExecutor) << headExecutor.status().toString();
	ASSERT_TRUE(bodyExecutor) << bodyExecutor.status().toString();

	std::mutex resultMutex;
	std::condition_variable resultReady;
	std::vector<Aggregator::WorkpieceResult> results;

	auto aggregator = Aggregator::create(
		{
			{PartId::Head, {{0, 0}, {0, 1}}, {ItemId::Surface, ItemId::Edge, ItemId::Dim}},
			{PartId::Body, {{1, 0}}, {ItemId::Surface, ItemId::Edge, ItemId::Dim}},
		},
		{
			.item = [](ItemId, std::span<const Aggregator::ObservationResult> obs) {
				double maxVal = 0.0;
				for (const auto& entry : obs) {
					maxVal = std::max(maxVal, entry.value.value().score);
				}
				return core::Result<ItemValue>::success({maxVal});
			},
			.part = [](PartId, std::span<const Aggregator::ItemResult> items) {
				double worst = 0.0;
				for (const auto& item : items) {
					worst = std::max(worst, item.value.value().maxScore);
				}
				return core::Result<PartValue>::success({worst < 20.0, worst});
			},
			.workpiece = [](std::span<const Aggregator::PartResult> parts) {
				bool ok = true;
				double worst = 0.0;
				for (const auto& part : parts) {
					ok = ok && part.value.value().ok;
					worst = std::max(worst, part.value.value().worstScore);
				}
				return core::Result<WorkpieceValue>::success({ok, worst});
			},
			.decision = [](const WorkpieceValue& value) {
				return value.ok ? runtime::InspectionDecision::Ok : runtime::InspectionDecision::Ng;
			}
		},
		[&](const Aggregator::WorkpieceResult& res) {
			std::lock_guard lock(resultMutex);
			results.push_back(res);
			resultReady.notify_all();
		});
	ASSERT_TRUE(aggregator) << aggregator.status().toString();

	auto session = runtime::VisionRuntime::createInspectionSession(
		aggregator.value(),
		{.maxInspectionsInFlight = 8, .maxCaptureSlotsPerInspection = 3});
	ASSERT_TRUE(session);

	auto cam0 = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	auto cam1 = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	ASSERT_TRUE(cam0 && cam1);
	ASSERT_TRUE(session.value()->addCameraRoute(
		0, std::move(cam0).value(), std::move(headExecutor).value(), true));
	ASSERT_TRUE(session.value()->addCameraRoute(
		1, std::move(cam1).value(), std::move(bodyExecutor).value(), true));
	ASSERT_TRUE(session.value()->start());

	auto inspectionId = session.value()->beginInspection(
		42, aggregator.value()->requiredSlots(), 2s);
	ASSERT_TRUE(inspectionId);
	ASSERT_TRUE(session.value()->requestCapture(inspectionId.value(), {0, 0}));
	ASSERT_TRUE(session.value()->requestCapture(inspectionId.value(), {0, 1}));
	ASSERT_TRUE(session.value()->requestCapture(inspectionId.value(), {1, 0}));

	{
		std::unique_lock lock(resultMutex);
		ASSERT_TRUE(resultReady.wait_for(lock, 2s, [&] { return results.size() == 1U; }));
	}
	session.value()->requestStop();
	session.value()->wait();

	ASSERT_EQ(results.size(), 1U);
	const auto& wp = results[0];
	EXPECT_EQ(wp.inspection.workpieceId, 42U);
	EXPECT_EQ(wp.decision, runtime::InspectionDecision::Ok);
	ASSERT_TRUE(wp.value);
	// Frame 1 on cam 0 produces roi=15, Dim=17.0 (worst across all slots)
	EXPECT_DOUBLE_EQ(wp.value->worstScore, 17.0);
	EXPECT_EQ(wp.slotGroups.size(), 3U);
	for (const auto& sg : wp.slotGroups) {
		EXPECT_EQ(sg.groups.size(), 3U);
	}
	runtime.shutdown(executor::StopMode::Graceful);
}

// ============================================================================
// 2-phase cross-frame joint compute hook test
// ============================================================================

TEST(InspectionSessionTest, TwoPhaseCrossFrameJointComputeDispatchesToJointExecutor) {
	struct JointInput {
		int cam0Value = 0;
		int cam1Value = 0;
	};
	struct JointOutput {
		int combined = 0;
	};

	class JointPipeline final : public pipeline::IVisionPipeline<JointOutput, JointInput> {
	public:
		core::Result<JointOutput> run(JointInput input) override {
			return core::Result<JointOutput>::success({input.cam0Value * 10 + input.cam1Value});
		}
	};

	auto jointExecutor = runtime::VisionRuntime::createSerialExecutor<JointOutput, JointInput>(
		std::make_unique<JointPipeline>());
	ASSERT_TRUE(jointExecutor);

	struct JointFinal {
		runtime::InspectionDecision decision = runtime::InspectionDecision::Fault;
		int combined = 0;
	};

	class TwoPhaseAggregator final : public runtime::IAggregator {
	public:
		TwoPhaseAggregator(
			std::shared_ptr<executor::IPipelineExecutor<JointOutput, JointInput>> jointExec,
			std::function<void(JointFinal)> observer)
			: jointExec_(std::move(jointExec)), observer_(std::move(observer)) {}

		std::size_t maxJointTasksPerInspection() const noexcept override { return 1; }

		void onSlotCompleted(
			std::uint64_t inspectionId,
			runtime::CaptureSlot slot,
			std::shared_ptr<const void> payload) override {
			slots_[inspectionId][slot] = *std::static_pointer_cast<const int>(payload);
		}

		runtime::ReadyAction onAllSlotsReady(
			std::uint64_t inspectionId,
			const runtime::InspectionContext&) override {
			const auto& slotValues = slots_[inspectionId];
			JointInput input{slotValues.at({0, 0}), slotValues.at({1, 0})};
			runtime::JointComputeTask task{
				.dispatch = [exec = jointExec_, input](
					std::shared_ptr<executor::ExecutionScope> scope,
					std::function<void(core::Result<std::shared_ptr<const void>>)> done)
					-> core::Result<void> {
					auto submitted = exec->submitScoped(
						input,
						std::move(scope),
						[done = std::move(done)](
							executor::TaskId, const core::Result<JointOutput>& res) {
							if (!res) {
								done(core::Result<std::shared_ptr<const void>>::failure(res.status()));
								return;
							}
							done(core::Result<std::shared_ptr<const void>>::success(
								std::make_shared<const JointOutput>(res.value())));
						});
					if (!submitted) {
						return core::Result<void>::failure(submitted.status());
					}
					return core::Result<void>::success();
				}
			};
			return runtime::ReadyAction::dispatchJointCompute({std::move(task)});
		}

		void onJointTaskCompleted(
			std::uint64_t inspectionId,
			std::size_t,
			core::Result<std::shared_ptr<const void>> result) override {
			if (result && result.value()) {
				jointValues_[inspectionId] =
					std::static_pointer_cast<const JointOutput>(result.value())->combined;
			}
		}

		std::pair<runtime::InspectionDecision, std::function<void()>>
		finalize(const runtime::InspectionContext& context) override {
			slots_.erase(context.inspectionId);
			auto it = jointValues_.find(context.inspectionId);
			if (it == jointValues_.end()) {
				return {runtime::InspectionDecision::Fault,
					[obs = observer_] { obs({runtime::InspectionDecision::Fault, 0}); }};
			}
			const int combined = it->second;
			jointValues_.erase(it);
			const auto decision = combined == 37
				? runtime::InspectionDecision::Ok
				: runtime::InspectionDecision::Ng;
			return {decision, [obs = observer_, decision, combined] {
				obs({decision, combined});
			}};
		}

	private:
		std::shared_ptr<executor::IPipelineExecutor<JointOutput, JointInput>> jointExec_;
		std::function<void(JointFinal)> observer_;
		std::map<std::uint64_t, std::map<runtime::CaptureSlot, int>> slots_;
		std::map<std::uint64_t, int> jointValues_;
	};

	std::mutex mutex;
	std::condition_variable ready;
	std::vector<JointFinal> delivered;

	auto aggregator = std::make_shared<TwoPhaseAggregator>(
		jointExecutor.value(),
		[&](JointFinal value) {
			std::lock_guard lock(mutex);
			delivered.push_back(value);
			ready.notify_all();
		});

	runtime::InspectionSession session(aggregator, {.maxInspectionsInFlight = 4});
	auto cam0 = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	auto cam1 = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
	auto exec0 = runtime::VisionRuntime::createSerialExecutor<int>(
		std::make_unique<ConstantPipeline<int>>(3));
	auto exec1 = runtime::VisionRuntime::createSerialExecutor<int>(
		std::make_unique<ConstantPipeline<int>>(7));
	ASSERT_TRUE(cam0 && cam1 && exec0 && exec1);
	ASSERT_TRUE(session.addCameraRoute<int>(0, std::move(cam0).value(), std::move(exec0).value(), true));
	ASSERT_TRUE(session.addCameraRoute<int>(1, std::move(cam1).value(), std::move(exec1).value(), true));
	ASSERT_TRUE(session.start());

	auto id = session.beginInspection(55, {{0, 0}, {1, 0}}, 2s);
	ASSERT_TRUE(id);
	ASSERT_TRUE(session.requestCapture(id.value(), {0, 0}));
	ASSERT_TRUE(session.requestCapture(id.value(), {1, 0}));

	{
		std::unique_lock lock(mutex);
		ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return delivered.size() == 1U; }));
	}
	session.requestStop();
	session.wait();

	ASSERT_EQ(delivered.size(), 1U);
	EXPECT_EQ(delivered[0].decision, runtime::InspectionDecision::Ok);
	EXPECT_EQ(delivered[0].combined, 37);
	jointExecutor.value()->requestStop();
	jointExecutor.value()->wait();
}

// ============================================================================
// Cross-session shared executor keep-alive via VisionRuntime
// ============================================================================

TEST(InspectionSessionTest, SharedRuntimeExecutorStaysWarmAcrossSequentialInspectionSessions) {
	runtime::VisionRuntime runtime;
	std::atomic_size_t invocations{0};

	class CountingViewPipeline final : public pipeline::IVisionPipeline<runtime::ViewDecision> {
	public:
		explicit CountingViewPipeline(std::atomic_size_t& counter) : counter_(counter) {}
		core::Result<runtime::ViewDecision> run(pipeline::PipelinePacket) override {
			++counter_;
			return core::Result<runtime::ViewDecision>::success(runtime::ViewDecision::Ok);
		}
	private:
		std::atomic_size_t& counter_;
	};

	auto sharedExec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<CountingViewPipeline>(invocations));
	ASSERT_TRUE(sharedExec);
	ASSERT_TRUE(runtime.registerExecutor("warm-gpu-view", std::move(sharedExec).value()));

	for (std::uint64_t run = 1; run <= 2; ++run) {
		SimpleResults results;
		auto session = runtime::VisionRuntime::createInspectionSession(
			makeSimpleAggregator(results));
		ASSERT_TRUE(session);

		auto borrowed = runtime.findExecutor<runtime::ViewDecision>("warm-gpu-view");
		ASSERT_TRUE(borrowed);
		auto cam = camera::EventTriggerSource::create(std::make_unique<TestCamera>());
		ASSERT_TRUE(cam);
		ASSERT_TRUE(session.value()->addCameraRoute<runtime::ViewDecision>(
			0, std::move(cam).value(), std::move(borrowed).value(), false));
		ASSERT_TRUE(session.value()->start());

		auto id = session.value()->beginInspection(run, {{0, 0}}, 2s);
		ASSERT_TRUE(id);
		ASSERT_TRUE(session.value()->requestCapture(id.value(), {0, 0}));
		ASSERT_TRUE(results.waitFor(1));
		session.value()->requestStop();
		session.value()->wait();

		ASSERT_EQ(results.values.size(), 1U);
		EXPECT_EQ(results.values[0].decision, runtime::InspectionDecision::Ok);
	}

	EXPECT_EQ(invocations.load(), 2U);
	runtime.shutdown(executor::StopMode::Graceful);
}

TEST(InspectionSessionTest, TerminalSourceFaultPropagatesRootCauseToInspectionContext) {
	class ContextCapturingAggregator final : public runtime::IAggregator {
	public:
		ContextCapturingAggregator(
			std::mutex& mutex,
			std::condition_variable& ready,
			std::optional<core::Status>& contextStatus,
			std::optional<core::Status>& slotStatus)
			: mutex_(mutex), ready_(ready),
			  contextStatus_(contextStatus), slotStatus_(slotStatus) {}

		void onSlotCompleted(std::uint64_t, runtime::CaptureSlot,
			std::shared_ptr<const void>) override {}

		std::pair<runtime::InspectionDecision, std::function<void()>>
		finalize(const runtime::InspectionContext& context) override {
			const auto status = context.status;
			const auto slot = context.slotRecords.empty()
				? core::Status::ok() : context.slotRecords[0].status;
			return {runtime::InspectionDecision::Fault, [this, status, slot] {
				{
					std::lock_guard lock(mutex_);
					contextStatus_ = status;
					slotStatus_ = slot;
				}
				ready_.notify_all();
			}};
		}

	private:
		std::mutex& mutex_;
		std::condition_variable& ready_;
		std::optional<core::Status>& contextStatus_;
		std::optional<core::Status>& slotStatus_;
	};

	std::mutex mutex;
	std::condition_variable ready;
	std::optional<core::Status> contextStatus;
	std::optional<core::Status> slotStatus;

	auto aggregator = std::make_shared<ContextCapturingAggregator>(
		mutex, ready, contextStatus, slotStatus);
	runtime::InspectionSession session(aggregator);

	class OkPipeline final : public pipeline::IVisionPipeline<runtime::ViewDecision> {
	public:
		core::Result<runtime::ViewDecision> run(pipeline::PipelinePacket) override {
			return core::Result<runtime::ViewDecision>::success(runtime::ViewDecision::Ok);
		}
	};

	auto cameraDevice = std::make_unique<TestCamera>();
	auto* rawCamera = cameraDevice.get();
	auto source = camera::EventTriggerSource::create(std::move(cameraDevice));
	ASSERT_TRUE(source);
	auto exec = runtime::VisionRuntime::createSerialExecutor<runtime::ViewDecision>(
		std::make_unique<OkPipeline>());
	ASSERT_TRUE(exec);
	ASSERT_TRUE(session.addCameraRoute<runtime::ViewDecision>(
		0, std::move(source).value(), std::move(exec).value()));
	ASSERT_TRUE(session.start());

	auto id = session.beginInspection(101, {{0, 0}}, 2s);
	ASSERT_TRUE(id);
	rawCamera->emitStatus(
		core::Status::error(core::StatusCode::Unavailable, "camera unplugged"));

	{
		std::unique_lock lock(mutex);
		ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return contextStatus.has_value(); }));
	}
	session.wait();

	ASSERT_TRUE(contextStatus.has_value());
	EXPECT_EQ(contextStatus->code(), core::StatusCode::DataLoss);
	ASSERT_TRUE(slotStatus.has_value());
	EXPECT_EQ(slotStatus->code(), core::StatusCode::DataLoss);
}

} // namespace
