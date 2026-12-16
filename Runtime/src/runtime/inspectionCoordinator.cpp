#include "runtime/inspectionSession.hpp"
#include "common/boundedBlockingQueue.hpp"
#include "common/boundedMpscQueue.hpp"
#include "logs/logger.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>

namespace visionRuntime::runtime {
namespace {

using Clock = std::chrono::steady_clock;
using IdResult = core::Result<std::uint64_t>;
using CaptureResult = core::Result<vision::CaptureIdentity>;
std::atomic_uint64_t nextInspectionId{1};
std::atomic_uint64_t nextCaptureId{1};

core::Status error(core::StatusCode code, const char* message) {
	return core::Status::error(code, message);
}

core::Status exceptionStatus(const char* context) {
	try {
		throw;
	} catch (const std::exception& exception) {
		return core::Status::error(core::StatusCode::Internal,
			std::string(context) + ": " + exception.what());
	} catch (...) {
		return core::Status::error(core::StatusCode::Internal,
			std::string(context) + ": unknown exception");
	}
}

} // namespace

class InspectionSession::Impl {
	struct Begin {
		std::uint64_t workpieceId;
		std::vector<CaptureSlot> slots;
		Clock::time_point deadline;
		std::promise<IdResult> reply;
	};
	struct Request {
		std::uint64_t inspectionId;
		CaptureSlot slot;
		std::optional<Clock::time_point> deadline;
		std::promise<CaptureResult> reply;
	};
	struct Captured {
		std::uint32_t cameraId;
		camera::CaptureRequest request;
		core::Result<vision::Frame> frame;
	};
	struct SlotCompleted {
		vision::CaptureIdentity capture;
		pipeline::FrameIdentity frame;
		std::optional<executor::TaskId> taskId;
		core::Result<std::shared_ptr<const void>> payload;
	};
	struct JointCompleted {
		std::uint64_t inspectionId;
		std::size_t taskIndex;
		core::Result<std::shared_ptr<const void>> payload;
	};
	struct Fault {
		std::uint32_t cameraId;
		core::Status status;
	};
	using Event = std::variant<Begin, Request, Captured, SlotCompleted, JointCompleted, Fault>;
	using Events = common::BoundedMpscQueue<Event>;

	struct CaptureNotice {
		std::uint32_t sourceId;
		std::optional<vision::Frame> frame;
		std::optional<camera::SourceFault> fault;
		bool terminal = false;
	};
	struct OutcomeNotice {
		pipeline::FrameIdentity frame;
		std::optional<executor::TaskId> taskId;
		core::Status status;
	};
	struct FinalNotice {
		std::function<void()> delivery;
	};
	using Notice = std::variant<CaptureNotice, OutcomeNotice, camera::SourceFault, FinalNotice>;

	struct Route {
		std::unique_ptr<camera::EventTriggerSource> source;
		detail::RouteSubmitFn submitFn;
		camera::FrameSequenceTracker sequence;
	};

	struct PendingSlot {
		SlotRecord record;
		bool completed = false;
	};

	struct Pending {
		std::uint64_t workpieceId;
		Clock::time_point deadline;
		std::map<CaptureSlot, PendingSlot> slots;
		bool jointPhase = false;
		std::size_t pendingJointTasks = 0;
	};

public:
	Impl(std::shared_ptr<IAggregator> aggregator, InspectionSessionOptions options)
		: aggregator_(std::move(aggregator)),
		  options_(options),
		  scope_(executor::ExecutionScope::create()) {}

	core::Result<void> addSessionObservers(SessionObservers observers) {
		std::lock_guard lock(ingressMutex_);
		if (started_ || stopRequested()) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidState, "observers must be attached before start"));
		}
		observers_.push_back(std::move(observers));
		return core::Result<void>::success();
	}

	InspectionSummary inspectionSummary() const {
		std::lock_guard lock(snapshotMutex_);
		return snapshot_;
	}

	SessionSummary currentSummary() const {
		std::lock_guard lock(snapshotMutex_);
		return snapshot_.frames;
	}

	bool stopRequested() const { return stopLevel_.load() != 0; }
	bool isRunning() const { return running_.load() && !stopRequested(); }
	std::size_t sourceCount() const noexcept { return routes_.size(); }

	std::uint32_t cameraId(std::size_t index) const {
		if (index >= routes_.size()) {
			throw std::out_of_range("event source index is out of range");
		}
		auto entry = routes_.begin();
		std::advance(entry, index);
		return entry->first;
	}

	camera::ICameraDevice* cameraDevice(std::size_t index) const noexcept {
		return index < routes_.size() ? routes_.at(cameraId(index)).source->cameraDevice() : nullptr;
	}

	core::Result<void> addCameraRoute(
		std::uint32_t camera,
		std::unique_ptr<camera::EventTriggerSource> source,
		detail::RouteSubmitFn submitFn,
		std::optional<detail::OwnedExecutorHandle> ownedHandle) {
		std::lock_guard lock(ingressMutex_);
		if (started_ || stopRequested()) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidState, "routes must be configured before start"));
		}
		if (!source || !submitFn) {
			return core::Result<void>::failure(error(
				core::StatusCode::InvalidArgument, "camera route requires a source and executor"));
		}
		if (routes_.contains(camera)) {
			return core::Result<void>::failure(error(
				core::StatusCode::AlreadyExists, "duplicate camera route"));
		}
		if (ownedHandle) {
			const auto exists = std::any_of(
				ownedExecutors_.begin(), ownedExecutors_.end(),
				[&](const auto& existing) {
					return existing.rawAddress == ownedHandle->rawAddress;
				});
			if (!exists) {
				ownedExecutors_.push_back(std::move(*ownedHandle));
			}
		}
		routes_.emplace(camera, Route{std::move(source), std::move(submitFn), {}});
		return core::Result<void>::success();
	}

	core::Result<void> start() {
		std::unique_lock lifecycle(lifecycleMutex_);
		{
			std::lock_guard lock(ingressMutex_);
			if (started_ || stopRequested()) {
				return core::Result<void>::failure(error(
					core::StatusCode::InvalidState, "inspection session is single-use"));
			}
			if (!aggregator_ || !options_.maxInspectionsInFlight || routes_.empty()) {
				return core::Result<void>::failure(error(
					core::StatusCode::InvalidArgument,
					"session requires aggregator, capacity and camera routes"));
			}
			started_ = true;
		}

		core::Status failure;
		try {
			const auto n = options_.maxInspectionsInFlight;
			commandCapacity_ = std::max(std::size_t{16}, n);
			slotCapacity_ = options_.maxCaptureSlotsPerInspection
				? options_.maxCaptureSlotsPerInspection
				: routes_.size();
			maxJointTasks_ = aggregator_->maxJointTasksPerInspection();

			const auto limit = std::numeric_limits<std::size_t>::max();
			if (slotCapacity_ > limit - maxJointTasks_ ||
				slotCapacity_ > (limit - 1) / 2 ||
				commandCapacity_ > limit - routes_.size()) {
				throw std::length_error("inspection capacity overflows event budget");
			}
			const auto perInspectionEvents = slotCapacity_ + maxJointTasks_;
			const auto perInspectionOutbox = 2 * slotCapacity_ + 1;
			if (perInspectionEvents > 0 &&
				n > (limit - commandCapacity_ - routes_.size()) / perInspectionEvents) {
				throw std::length_error("inspection capacity overflows event budget");
			}
			if (n > (limit - routes_.size()) / perInspectionOutbox) {
				throw std::length_error("inspection capacity overflows outbox budget");
			}

			captureCapacity_ = n * slotCapacity_;
			jointCapacity_ = n * maxJointTasks_;
			const auto eventCapacity =
				commandCapacity_ + captureCapacity_ + jointCapacity_ + routes_.size();
			outboxCapacity_ = n + 2 * captureCapacity_ + routes_.size();

			summary_.eventCapacity = eventCapacity;
			summary_.outboxCapacity = outboxCapacity_;
			{
				std::lock_guard lock(ingressMutex_);
				events_ = std::make_unique<Events>(eventCapacity);
				deliveries_ = std::make_unique<common::BoundedBlockingQueue<Notice>>(n);
			}
			summary_.frames.receivedPerSource.resize(routes_.size());
			summary_.frames.droppedPerSource.resize(routes_.size());
			summary_.frames.missingPerSource.resize(routes_.size());
			publish();

			delivery_ = std::thread([this] { runDelivery(); });
			coordinator_ = std::thread([this] { run(); });
			for (auto& [camera, route] : routes_) {
				auto started = route.source->start(
					[this, camera](const camera::CaptureRequest& request, auto frame) {
						postReserved(Captured{camera, request, std::move(frame)});
					},
					[this, camera](const core::Status& status) {
						postReserved(Fault{camera, status});
					});
				if (!started) {
					failure = started.status();
					break;
				}
			}
			if (failure) {
				running_ = !stopRequested();
			}
		} catch (...) {
			failure = exceptionStatus("cannot start inspection session");
		}

		if (!failure) {
			requestStop(executor::StopMode::Immediate);
			lifecycle.unlock();
			static_cast<void>(wait());
			return core::Result<void>::failure(failure);
		}
		return core::Result<void>::success();
	}

	IdResult begin(
		std::uint64_t workpieceId,
		std::vector<CaptureSlot> slots,
		std::chrono::milliseconds timeout) {
		if (!isRunning()) {
			return IdResult::failure(error(
				core::StatusCode::InvalidState, "inspection session is not running"));
		}
		if (!workpieceId || slots.empty() || timeout.count() <= 0 ||
			timeout > std::chrono::hours(24)) {
			return IdResult::failure(error(
				core::StatusCode::InvalidArgument,
				"inspection requires a workpiece, slots and timeout in (0, 24h]"));
		}
		if (slots.size() > slotCapacity_) {
			return IdResult::failure(error(
				core::StatusCode::InvalidArgument,
				"inspection exceeds configured slot capacity"));
		}
		return ask(Begin{workpieceId, std::move(slots), Clock::now() + timeout, {}});
	}

	CaptureResult request(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		std::optional<Clock::time_point> deadline) {
		return ask(Request{inspectionId, slot, deadline, {}});
	}

	void requestStop(executor::StopMode mode = executor::StopMode::Graceful) noexcept {
		const int desired = mode == executor::StopMode::Immediate ? 2 : 1;
		auto level = stopLevel_.load();
		while (level < desired && !stopLevel_.compare_exchange_weak(level, desired)) {}
		stopLevel_.notify_all();
		std::lock_guard lock(ingressMutex_);
		if (events_) {
			events_->wake();
		}
	}

	SessionSummary wait() noexcept {
		if (activeCoordinator_ == this || activeDelivery_ == this) {
			logs::error("inspection session wait requires an external control thread");
			return currentSummary();
		}
		auto level = stopLevel_.load();
		while (!level) {
			stopLevel_.wait(0);
			level = stopLevel_.load();
		}
		std::lock_guard lifecycle(lifecycleMutex_);
		if (joined_) {
			return currentSummary();
		}
		{
			std::lock_guard lock(ingressMutex_);
			running_ = false;
		}
		for (auto& [id, route] : routes_) {
			route.source->requestStop();
		}
		for (auto& [id, route] : routes_) {
			route.source->wait();
		}
		const auto stopMode = stopLevel_.load() == 2
			? executor::StopMode::Immediate
			: executor::StopMode::Graceful;
		if (stopMode == executor::StopMode::Immediate) {
			scope_->requestCancel();
		}
		for (auto& owned : ownedExecutors_) {
			owned.stopFn(stopMode);
		}
		// Drain all in-flight tasks across both borrowed and owned executors
		// while the coordinator is still running to consume their completions.
		scope_->waitForDrain();
		for (auto& owned : ownedExecutors_) {
			owned.waitFn();
		}
		producersStopped_ = true;
		if (events_) {
			events_->wake();
		}
		if (coordinator_.joinable()) {
			coordinator_.join();
		} else if (deliveries_) {
			deliveries_->close();
		}
		if (delivery_.joinable()) {
			delivery_.join();
		}
		running_ = false;
		joined_ = true;
		return currentSummary();
	}

private:
	template<typename Command>
	auto ask(Command command) -> decltype(command.reply.get_future().get()) {
		using Result = decltype(command.reply.get_future().get());
		if (activeCoordinator_ == this) {
			return Result::failure(error(core::StatusCode::InvalidState,
				"coordinator cannot wait on a synchronous session request"));
		}
		auto reply = command.reply.get_future();
		{
			std::lock_guard lock(ingressMutex_);
			if (!isRunning()) {
				return Result::failure(error(
					core::StatusCode::InvalidState, "inspection session is not running"));
			}
			if (commands_.load() >= commandCapacity_) {
				return Result::failure(error(
					core::StatusCode::QueueFull, "session command capacity exhausted"));
			}
			++commands_;
			Event event(std::move(command));
			if (events_->tryPush(std::move(event)) != Events::PushResult::Pushed) {
				--commands_;
				return Result::failure(error(
					core::StatusCode::InvalidState, "session event input closed"));
			}
		}
		return reply.get();
	}

	template<typename Value>
	void postReserved(Value value) {
		Event event(std::move(value));
		if (events_->tryPush(std::move(event)) != Events::PushResult::Pushed) {
			logs::error("reserved inspection event capacity violated");
			requestStop(executor::StopMode::Immediate);
		}
	}

	void handle(Begin& command) {
		auto opened = [&]() -> IdResult {
			if (stopRequested()) {
				return IdResult::failure(error(
					core::StatusCode::InvalidState, "session is stopping"));
			}
			if (inspectionCredits_ >= options_.maxInspectionsInFlight) {
				return IdResult::failure(error(
					core::StatusCode::QueueFull, "inspection capacity exhausted"));
			}
			if (Clock::now() >= command.deadline) {
				return IdResult::failure(error(
					core::StatusCode::DeadlineExceeded, "inspection expired in command queue"));
			}
			if (command.slots.size() > slotCapacity_) {
				return IdResult::failure(error(
					core::StatusCode::InvalidArgument,
					"inspection exceeds configured slot capacity"));
			}
			Pending pending{command.workpieceId, command.deadline, {}, false, 0};
			for (const auto slot : command.slots) {
				if (!routes_.contains(slot.cameraId) ||
					!pending.slots.emplace(
						slot, PendingSlot{SlotRecord{.slot = slot}, false}).second) {
					return IdResult::failure(error(
						core::StatusCode::InvalidArgument,
						"inspection slots must target unique configured camera routes"));
				}
			}
			const auto id = nextInspectionId.fetch_add(1);
			try {
				aggregator_->onInspectionStarted(id, command.workpieceId);
			} catch (...) {
				const auto status = exceptionStatus("aggregator onInspectionStarted threw");
				logs::report(status);
				return IdResult::failure(status);
			}
			inspections_.emplace(id, std::move(pending));
			++inspectionCredits_;
			++summary_.inspectionsStarted;
			++summary_.inspectionsInFlight;
			return IdResult::success(id);
		}();
		publish();
		command.reply.set_value(std::move(opened));
	}

	void handle(Request& command) {
		auto requested = [&]() -> CaptureResult {
			if (stopRequested()) {
				return CaptureResult::failure(error(
					core::StatusCode::InvalidState, "session is stopping"));
			}
			auto found = inspections_.find(command.inspectionId);
			if (found == inspections_.end()) {
				return CaptureResult::failure(error(
					core::StatusCode::NotFound, "unknown or finished inspection"));
			}
			auto& pending = found->second;
			const auto deadline = std::min(
				pending.deadline, command.deadline.value_or(pending.deadline));
			if (deadline <= Clock::now()) {
				return CaptureResult::failure(error(
					core::StatusCode::DeadlineExceeded, "capture deadline expired"));
			}
			auto slotIt = pending.slots.find(command.slot);
			if (slotIt == pending.slots.end()) {
				return CaptureResult::failure(error(
					core::StatusCode::InvalidArgument, "slot is not required by inspection"));
			}
			if (slotIt->second.record.capture) {
				return CaptureResult::failure(error(
					core::StatusCode::AlreadyExists, "slot capture already requested"));
			}
			if (captureCredits_ == captureCapacity_) {
				return CaptureResult::failure(error(
					core::StatusCode::QueueFull, "capture completion capacity exhausted"));
			}

			camera::CaptureRequest request{
				{pending.workpieceId, command.inspectionId, nextCaptureId.fetch_add(1),
					command.slot.cameraId, command.slot.frameIndex},
				deadline
			};
			slotIt->second.record.capture = request.identity;
			++captureCredits_;

			core::Result<void> accepted = core::Result<void>::success();
			try {
				accepted = routes_.at(command.slot.cameraId).source->request(request);
			} catch (...) {
				accepted = core::Result<void>::failure(exceptionStatus("capture request threw"));
				logs::report(accepted.status());
			}
			if (!accepted) {
				--captureCredits_;
				completeSlotAndEnqueue(
					request.identity,
					{},
					core::Result<std::shared_ptr<const void>>::failure(accepted.status()));
				return CaptureResult::failure(accepted.status());
			}
			return CaptureResult::success(request.identity);
		}();
		publish();
		command.reply.set_value(std::move(requested));
	}

	InspectionContext buildContext(
		std::uint64_t inspectionId,
		const Pending& pending,
		const core::Status& terminalStatus = core::Status::ok()) const {
		InspectionContext context;
		context.workpieceId = pending.workpieceId;
		context.inspectionId = inspectionId;
		context.status = terminalStatus;
		context.slotRecords.reserve(pending.slots.size());
		for (const auto& [slot, pendingSlot] : pending.slots) {
			SlotRecord record = pendingSlot.record;
			if (!pendingSlot.completed && !terminalStatus) {
				record.status = terminalStatus;
			}
			context.slotRecords.push_back(std::move(record));
		}
		return context;
	}

	FinalNotice finish(
		std::map<std::uint64_t, Pending>::iterator entry,
		const core::Status& terminalStatus = core::Status::ok()) {
		const auto context = buildContext(entry->first, entry->second, terminalStatus);
		auto decision = InspectionDecision::Fault;
		std::function<void()> delivery;
		try {
			auto finalized = aggregator_->finalize(context);
			decision = !terminalStatus ? InspectionDecision::Fault : finalized.first;
			delivery = std::move(finalized.second);
		} catch (...) {
			logs::report(exceptionStatus("aggregator finalize threw"));
			decision = InspectionDecision::Fault;
			delivery = {};
		}

		--summary_.inspectionsInFlight;
		++summary_.inspectionsCompleted;
		switch (decision) {
		case InspectionDecision::Ok: ++summary_.ok; break;
		case InspectionDecision::Ng: ++summary_.ng; break;
		case InspectionDecision::Fault: ++summary_.fault; break;
		}
		inspections_.erase(entry);
		return FinalNotice{std::move(delivery)};
	}

	std::optional<FinalNotice> completeSlot(
		const vision::CaptureIdentity& capture,
		std::optional<pipeline::FrameIdentity> frame,
		core::Result<std::shared_ptr<const void>> payload) {
		auto found = inspections_.find(capture.inspectionId);
		if (found == inspections_.end()) {
			logs::error("discarded late inspection result for capture " +
				std::to_string(capture.captureId));
			return {};
		}
		auto& pending = found->second;
		const CaptureSlot slot{capture.viewId, capture.frameIndex};
		auto slotIt = pending.slots.find(slot);
		if (slotIt == pending.slots.end() ||
			slotIt->second.record.capture != capture ||
			slotIt->second.completed ||
			pending.jointPhase) {
			logs::error("discarded duplicate or mismatched inspection result");
			return {};
		}

		if (stopRequested()) {
			return finish(found, stopStatus("inspection stopped before all slots completed"));
		}
		if (Clock::now() >= pending.deadline) {
			return finish(found, error(core::StatusCode::DeadlineExceeded,
				"inspection deadline expired before all slots completed"));
		}

		slotIt->second.completed = true;
		slotIt->second.record.frame = std::move(frame);
		if (payload) {
			slotIt->second.record.status = core::Status::ok();
			aggregator_->onSlotCompleted(capture.inspectionId, slot, std::move(payload).value());
		} else {
			slotIt->second.record.status = payload.status();
			aggregator_->onSlotFailed(capture.inspectionId, slot, payload.status());
		}

		const bool allReady = std::all_of(
			pending.slots.begin(), pending.slots.end(),
			[](const auto& entry) { return entry.second.completed; });
		if (!allReady) {
			return {};
		}

		const auto context = buildContext(found->first, pending);
		ReadyAction action;
		try {
			action = aggregator_->onAllSlotsReady(found->first, context);
		} catch (...) {
			logs::report(exceptionStatus("aggregator onAllSlotsReady threw"));
			return finish(found, error(core::StatusCode::Internal,
				"aggregator onAllSlotsReady threw"));
		}

		if (action.kind == ReadyAction::Kind::DispatchJointCompute && !action.tasks.empty()) {
			if (action.tasks.size() > maxJointTasks_ ||
				jointCredits_ + action.tasks.size() > jointCapacity_) {
				logs::error("joint compute task count exceeded maxJointTasksPerInspection");
				return finish(found, error(core::StatusCode::InvalidArgument,
					"joint compute task count exceeded configured budget"));
			}
			pending.jointPhase = true;
			pending.pendingJointTasks = action.tasks.size();
			const auto inspectionId = found->first;
			for (std::size_t taskIndex = 0; taskIndex < action.tasks.size(); ++taskIndex) {
				auto posted = std::make_shared<std::atomic_bool>(false);
				++jointCredits_;
				core::Result<void> dispatched = core::Result<void>::success();
				if (!action.tasks[taskIndex].dispatch) {
					dispatched = core::Result<void>::failure(error(
						core::StatusCode::InvalidArgument, "joint compute task dispatch is empty"));
				} else {
					try {
						dispatched = action.tasks[taskIndex].dispatch(
							scope_,
							[this, inspectionId, taskIndex, posted](
								core::Result<std::shared_ptr<const void>> result) {
								if (!posted->exchange(true)) {
									postReserved(JointCompleted{
										inspectionId, taskIndex, std::move(result)});
								}
							});
					} catch (...) {
						dispatched = core::Result<void>::failure(
							exceptionStatus("joint compute task dispatch threw"));
						logs::report(dispatched.status());
					}
				}
				if (!dispatched && !posted->exchange(true)) {
					--jointCredits_;
					aggregator_->onJointTaskCompleted(
						inspectionId,
						taskIndex,
						core::Result<std::shared_ptr<const void>>::failure(dispatched.status()));
					--pending.pendingJointTasks;
				}
			}
			if (pending.pendingJointTasks == 0) {
				return finish(found, error(core::StatusCode::Internal,
					"joint compute dispatch failed"));
			}
			return {};
		}

		return finish(found);
	}

	void completeSlotAndEnqueue(
		const vision::CaptureIdentity& capture,
		std::optional<pipeline::FrameIdentity> frame,
		core::Result<std::shared_ptr<const void>> payload) {
		if (auto finalNotice = completeSlot(capture, std::move(frame), std::move(payload))) {
			enqueue(std::move(*finalNotice));
		}
	}

	void handle(Captured& event) {
		const auto index = sourceIndex(event.cameraId);
		CaptureNotice notice{index};
		if (!event.frame) {
			if (event.frame.status().code() != core::StatusCode::Cancelled &&
				!routes_.at(event.cameraId).source->faulted()) {
				++summary_.frames.sourceFailures;
				summary_.frames.lastError = event.frame.status().toString();
				notice.fault = camera::SourceFault{
					.sourceId = index, .status = event.frame.status()};
			}
			notice.terminal = true;
			enqueue(std::move(notice));
			completeSlotAndEnqueue(
				event.request.identity,
				{},
				core::Result<std::shared_ptr<const void>>::failure(event.frame.status()));
			return;
		}

		++summary_.frames.received;
		++summary_.frames.receivedPerSource[index];
		auto& sequence = routes_.at(event.cameraId).sequence;
		const auto previous = sequence.previous();
		const auto missing = sequence.observe(event.frame->metadata().sequenceNumber);
		if (missing) {
			summary_.frames.missingFrames += missing;
			summary_.frames.missingPerSource[index] += missing;
			notice.fault = camera::SourceFault{
				.sourceId = index,
				.status = error(core::StatusCode::DataLoss, "event camera frame sequence gap"),
				.missingFrames = missing,
				.previousSequence = previous,
				.currentSequence = event.frame->metadata().sequenceNumber
			};
		}

		if (!inspections_.contains(event.request.identity.inspectionId) || stopRequested()) {
			logs::error("discarded capture for a finished or stopping inspection");
			notice.terminal = true;
			enqueue(std::move(notice));
			return;
		}

		const auto& frame = event.frame.value();
		auto copy = vision::Frame::create(
			frame.buffer(), frame.width(), frame.height(),
			frame.pixelFormat(), frame.rowStride(), frame.metadata(), frame.byteOffset());
		if (!copy) {
			throw std::logic_error(copy.status().toString());
		}
		notice.frame.emplace(std::move(copy).value());
		enqueue(std::move(notice));

		pipeline::PipelinePacket packet(std::move(event.frame).value(), {}, index);
		const auto identity = packet.identity();
		auto submitted = routes_.at(event.cameraId).submitFn(
			std::move(packet),
			scope_,
			[this, capture = event.request.identity, identity](
				executor::TaskId taskId, core::Result<std::shared_ptr<const void>> payload) {
				postReserved(SlotCompleted{capture, identity, taskId, std::move(payload)});
			});
		if (!submitted) {
			SlotCompleted rejected{
				event.request.identity,
				identity,
				std::nullopt,
				core::Result<std::shared_ptr<const void>>::failure(submitted.status())
			};
			handle(rejected);
		} else {
			++summary_.frames.submitted;
		}
	}

	void handle(SlotCompleted& event) {
		const auto status = event.payload.status();
		if (event.payload) {
			++summary_.frames.completed;
		} else {
			++summary_.frames.failed;
			summary_.frames.lastError = status.toString();
			if (!event.taskId) {
				++summary_.frames.rejected;
			}
			if (status.code() == core::StatusCode::DeadlineExceeded) {
				++summary_.frames.expired;
			}
		}

		auto finalNotice = completeSlot(event.capture, event.frame, std::move(event.payload));
		enqueue(OutcomeNotice{event.frame, event.taskId, status});
		if (finalNotice) {
			enqueue(std::move(*finalNotice));
		}
	}

	void handle(JointCompleted& event) {
		if (jointCredits_ > 0) {
			--jointCredits_;
		}
		auto found = inspections_.find(event.inspectionId);
		if (found == inspections_.end()) {
			return;
		}
		auto& pending = found->second;
		try {
			aggregator_->onJointTaskCompleted(
				event.inspectionId, event.taskIndex, std::move(event.payload));
		} catch (...) {
			logs::report(exceptionStatus("aggregator onJointTaskCompleted threw"));
		}
		if (pending.pendingJointTasks > 0) {
			--pending.pendingJointTasks;
		}
		if (stopRequested()) {
			enqueue(finish(found, stopStatus("inspection stopped during joint compute")));
		} else if (Clock::now() >= pending.deadline) {
			enqueue(finish(found, error(core::StatusCode::DeadlineExceeded,
				"inspection deadline expired during joint compute")));
		} else if (pending.pendingJointTasks == 0) {
			enqueue(finish(found));
		}
	}

	core::Status stopStatus(const char* cancelledMessage) const {
		return terminalFault_ ? *terminalFault_
			: error(core::StatusCode::Cancelled, cancelledMessage);
	}

	void handle(Fault& event) {
		++summary_.frames.sourceFailures;
		summary_.frames.lastError = event.status.toString();
		if (!stopRequested() && !terminalFault_ && !event.status.isOk()) {
			terminalFault_ = event.status;
		}
		enqueue(camera::SourceFault{
			.sourceId = sourceIndex(event.cameraId),
			.status = event.status,
			.terminal = true
		});
		requestStop();
	}

	std::uint32_t sourceIndex(std::uint32_t camera) const {
		return static_cast<std::uint32_t>(
			std::distance(routes_.begin(), routes_.find(camera)));
	}

	void publish() {
		if (events_) {
			summary_.eventHighWaterMark = events_->highWaterMark();
		}
		std::lock_guard lock(snapshotMutex_);
		snapshot_ = summary_;
	}

	template<typename Value>
	void enqueue(Value value) {
		if (outbox_.size() >= outboxCapacity_) {
			throw std::logic_error("inspection outbox reservation violated");
		}
		outbox_.emplace_back(std::move(value));
		summary_.outboxHighWaterMark = std::max(summary_.outboxHighWaterMark, outbox_.size());
	}

	void flush() {
		while (!outbox_.empty() && deliveries_->tryPush(std::move(outbox_.front()))) {
			outbox_.pop_front();
		}
	}

	void process(Event& event) noexcept {
		std::visit([&](auto& value) {
			using Value = std::decay_t<decltype(value)>;
			try {
				handle(value);
			} catch (...) {
				const auto status = exceptionStatus("inspection event handler threw");
				logs::report(status);
				if constexpr (std::is_same_v<Value, Begin>) {
					value.reply.set_value(IdResult::failure(status));
				} else if constexpr (std::is_same_v<Value, Request>) {
					value.reply.set_value(CaptureResult::failure(status));
				} else if constexpr (std::is_same_v<Value, Captured>) {
					completeSlotAndEnqueue(value.request.identity, {},
						core::Result<std::shared_ptr<const void>>::failure(status));
					enqueue(CaptureNotice{.sourceId = sourceIndex(value.cameraId), .terminal = true});
				} else if constexpr (std::is_same_v<Value, SlotCompleted>) {
					completeSlotAndEnqueue(value.capture, value.frame,
						core::Result<std::shared_ptr<const void>>::failure(status));
					enqueue(CaptureNotice{.sourceId = sourceIndex(value.capture.viewId), .terminal = true});
				}
				requestStop(executor::StopMode::Immediate);
			}
			if constexpr (std::is_same_v<Value, Begin> || std::is_same_v<Value, Request>) {
				--commands_;
			}
		}, event);
	}

	void run() noexcept {
		activeCoordinator_ = this;
		std::uint64_t generation = 0;
		int appliedStop = 0;
		for (;;) {
			inspectionCredits_ -= inspectionsReleased_.exchange(0);
			captureCredits_ -= capturesReleased_.exchange(0);
			const auto stop = stopLevel_.load();
			if (stop > appliedStop) {
				if (!appliedStop) {
					for (auto& [id, route] : routes_) {
						route.source->requestStop();
					}
				}
				if (stop == 2) {
					scope_->requestCancel();
					for (auto& owned : ownedExecutors_) {
						owned.stopFn(executor::StopMode::Immediate);
					}
				}
				appliedStop = stop;
				summary_.stopMode = stop == 2
					? executor::StopMode::Immediate
					: executor::StopMode::Graceful;
			}
			auto deadline = Clock::time_point::max();
			for (auto entry = inspections_.begin(); entry != inspections_.end();) {
				auto current = entry++;
				if (stop || Clock::now() >= current->second.deadline) {
					enqueue(finish(current, stop
						? stopStatus("inspection cancelled before all slots completed")
						: error(core::StatusCode::DeadlineExceeded,
							"inspection timed out waiting for slots")));
				} else {
					deadline = std::min(deadline, current->second.deadline);
				}
			}
			publish();
			flush();
			if (producersStopped_) {
				if (auto event = events_->tryPop()) {
					process(*event);
					continue;
				}
				if (outbox_.empty()) {
					break;
				}
			}
			auto next = events_->waitUntil(deadline, generation);
			if (next.value) {
				process(*next.value);
			}
		}
		publish();
		events_->close();
		deliveries_->close();
		activeCoordinator_ = nullptr;
	}

	template<typename Callback>
	void notify(Callback callback) noexcept {
		for (const auto& observer : observers_) {
			try {
				callback(observer);
			} catch (...) {
				logs::report(exceptionStatus("inspection session observer threw"));
			}
		}
	}

	void deliver(CaptureNotice& notice) {
		if (notice.fault) {
			notify([&](const auto& observer) {
				if (observer.sourceFault) {
					observer.sourceFault(*notice.fault);
				}
			});
		}
		if (notice.frame) {
			notify([&](const auto& observer) {
				if (observer.frame) {
					observer.frame(notice.sourceId, *notice.frame);
				}
			});
		}
	}

	void deliver(OutcomeNotice& notice) {
		notify([&](const auto& observer) {
			if (observer.outcome) {
				observer.outcome(
					notice.taskId
						? executor::FrameOutcome::Completed
						: executor::FrameOutcome::Rejected,
					notice.frame,
					notice.taskId,
					notice.status);
			}
		});
	}

	void deliver(camera::SourceFault& notice) {
		notify([&](const auto& observer) {
			if (observer.sourceFault) {
				observer.sourceFault(notice);
			}
		});
	}

	void deliver(FinalNotice& notice) {
		if (notice.delivery) {
			notice.delivery();
		}
	}

	void runDelivery() noexcept {
		activeDelivery_ = this;
		while (auto notice = deliveries_->pop()) {
			events_->wake();
			std::visit([&](auto& value) {
				using Value = std::decay_t<decltype(value)>;
				try {
					deliver(value);
				} catch (...) {
					logs::report(exceptionStatus("inspection delivery threw"));
				}
				if constexpr (std::is_same_v<Value, FinalNotice>) {
					++inspectionsReleased_;
				} else if constexpr (std::is_same_v<Value, OutcomeNotice>) {
					++capturesReleased_;
				} else if constexpr (std::is_same_v<Value, CaptureNotice>) {
					if (value.terminal) {
						++capturesReleased_;
					}
				}
			}, *notice);
			events_->wake();
		}
		activeDelivery_ = nullptr;
	}

	std::shared_ptr<IAggregator> aggregator_;
	InspectionSessionOptions options_;
	std::shared_ptr<executor::ExecutionScope> scope_;
	std::mutex lifecycleMutex_;
	std::mutex ingressMutex_;
	mutable std::mutex snapshotMutex_;
	std::thread coordinator_;
	std::thread delivery_;
	std::unique_ptr<Events> events_;
	std::unique_ptr<common::BoundedBlockingQueue<Notice>> deliveries_;
	std::deque<Notice> outbox_;
	std::map<std::uint32_t, Route> routes_;
	std::vector<detail::OwnedExecutorHandle> ownedExecutors_;
	std::map<std::uint64_t, Pending> inspections_;
	std::vector<SessionObservers> observers_;
	InspectionSummary summary_;
	InspectionSummary snapshot_;
	std::size_t commandCapacity_ = 0;
	std::size_t captureCapacity_ = 0;
	std::size_t jointCapacity_ = 0;
	std::size_t slotCapacity_ = 0;
	std::size_t maxJointTasks_ = 0;
	std::size_t outboxCapacity_ = 0;
	std::size_t inspectionCredits_ = 0;
	std::size_t captureCredits_ = 0;
	std::size_t jointCredits_ = 0;
	std::atomic_size_t commands_{0};
	std::atomic_size_t inspectionsReleased_{0};
	std::atomic_size_t capturesReleased_{0};
	std::atomic_int stopLevel_{0};
	std::atomic_bool running_{false};
	std::atomic_bool producersStopped_{false};
	std::optional<core::Status> terminalFault_;
	bool started_ = false;
	bool joined_ = false;
	inline static thread_local Impl* activeCoordinator_ = nullptr;
	inline static thread_local Impl* activeDelivery_ = nullptr;
};

InspectionSession::InspectionSession(
	std::shared_ptr<IAggregator> aggregator,
	InspectionSessionOptions options)
	: impl_(std::make_unique<Impl>(std::move(aggregator), options)) {}

InspectionSession::~InspectionSession() {
	requestStop();
	static_cast<void>(wait());
}

core::Result<void> InspectionSession::addCameraRouteErased(
	std::uint32_t cameraId,
	std::unique_ptr<camera::EventTriggerSource> source,
	detail::RouteSubmitFn submitFn,
	std::optional<detail::OwnedExecutorHandle> ownedHandle) {
	return impl_->addCameraRoute(
		cameraId, std::move(source), std::move(submitFn), std::move(ownedHandle));
}

core::Result<void> InspectionSession::start() {
	return impl_->start();
}

void InspectionSession::requestStop(executor::StopMode mode) noexcept {
	impl_->requestStop(mode);
}

SessionSummary InspectionSession::wait() {
	return impl_->wait();
}

SessionSummary InspectionSession::currentSummary() const {
	return impl_->currentSummary();
}

InspectionSummary InspectionSession::inspectionSummary() const {
	return impl_->inspectionSummary();
}

bool InspectionSession::stopRequested() const {
	return impl_->stopRequested();
}

bool InspectionSession::isRunning() const {
	return impl_->isRunning();
}

std::size_t InspectionSession::sourceCount() const noexcept {
	return impl_->sourceCount();
}

std::uint32_t InspectionSession::cameraId(std::size_t sourceIndex) const {
	return impl_->cameraId(sourceIndex);
}

camera::ICameraDevice* InspectionSession::cameraDevice(
	std::size_t sourceIndex) const noexcept {
	return impl_->cameraDevice(sourceIndex);
}

core::Result<void> InspectionSession::addSessionObservers(SessionObservers observers) {
	return impl_->addSessionObservers(std::move(observers));
}

core::Result<std::uint64_t> InspectionSession::beginInspection(
	std::uint64_t workpieceId,
	std::vector<CaptureSlot> requiredSlots,
	std::chrono::milliseconds timeout) {
	return impl_->begin(workpieceId, std::move(requiredSlots), timeout);
}

core::Result<vision::CaptureIdentity> InspectionSession::requestCapture(
	std::uint64_t inspectionId,
	CaptureSlot slot,
	std::optional<std::chrono::steady_clock::time_point> deadline) {
	return impl_->request(inspectionId, slot, deadline);
}

} // namespace visionRuntime::runtime
