#pragma once

#include "camera/iFrameSource.hpp"
#include "camera/sourceFault.hpp"
#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/executorOptions.hpp"
#include "executor/frameObservers.hpp"
#include "executor/frameOutcome.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/taskHandle.hpp"
#include "logs/logger.hpp"
#include "pipeline/pipelinePacket.hpp"
#include "runtime/iSession.hpp"
#include "vision/frame.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace visionRuntime::runtime {

enum class SourceFailurePolicy {
	Skip,
	Stop
};

template<typename ResultType>
struct StreamRoute {
	std::unique_ptr<camera::IFrameSource> source;
	std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor;
	bool ownedExecutor = true;
};

template<typename ResultType>
struct StreamSessionOptions {
	std::optional<std::size_t> frameCount;
	std::optional<std::chrono::milliseconds> duration;
	std::chrono::milliseconds frameInterval{0};
	SourceFailurePolicy sourceFailurePolicy = SourceFailurePolicy::Skip;
	executor::FaultPolicy faultPolicy = executor::FaultPolicy::ReportAndContinue;
	executor::CompletionCallback<ResultType> completionCallback;
	std::function<void(const core::Status&)> sourceFailureCallback;
	std::function<void(const core::Status&)> droppedFrameCallback;
	std::function<void(std::uint32_t, const vision::Frame&)> frameObserver;
	executor::FrameOutcomeCallback<ResultType> resultObserver;
	std::function<void(const camera::SourceFault&)> sourceFaultObserver;
};

template<typename ResultType>
class StreamSession final : public ISession {
public:
	explicit StreamSession(
		std::vector<StreamRoute<ResultType>> routes,
		StreamSessionOptions<ResultType> options = {})
		: options_(std::move(options)),
		  scope_(executor::ExecutionScope::create()) {
		sources_.reserve(routes.size());
		routeExecutors_.reserve(routes.size());
		for (auto& route : routes) {
			sources_.push_back(std::move(route.source));
			if (route.ownedExecutor && route.executor) {
				trackOwnedExecutor(route.executor);
			}
			routeExecutors_.push_back(std::move(route.executor));
		}
		initTracking();
	}

	StreamSession(
		std::unique_ptr<camera::IFrameSource> source,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		StreamSessionOptions<ResultType> options = {},
		bool ownedExecutor = true)
		: StreamSession(makeSingleRoute(std::move(source), std::move(executor), ownedExecutor),
			std::move(options)) {}

	StreamSession(
		std::vector<std::unique_ptr<camera::IFrameSource>> sources,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		StreamSessionOptions<ResultType> options = {},
		bool ownedExecutor = true)
		: StreamSession(makeSharedRoutes(std::move(sources), std::move(executor), ownedExecutor),
			std::move(options)) {}

	~StreamSession() override {
		requestStop(executor::StopMode::Immediate);
		static_cast<void>(wait());
	}

	StreamSession(const StreamSession&) = delete;
	StreamSession& operator=(const StreamSession&) = delete;
	StreamSession(StreamSession&&) = delete;
	StreamSession& operator=(StreamSession&&) = delete;

	[[nodiscard]] core::Result<void> addObservers(
		executor::FrameObservers<ResultType> observers) {
		std::lock_guard lock(stateMutex_);
		if (started_) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidState,
				"observers must be attached before the session starts"));
		}
		observers_.push_back(std::move(observers));
		return core::Result<void>::success();
	}

	[[nodiscard]] core::Result<void> addSessionObservers(
		SessionObservers observers) override {
		std::lock_guard lock(stateMutex_);
		if (started_) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidState,
				"observers must be attached before the session starts"));
		}
		sessionObservers_.push_back(std::move(observers));
		return core::Result<void>::success();
	}

	[[nodiscard]] core::Result<void> start() override {
		if (sources_.empty()) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires at least one source"));
		}
		for (std::size_t index = 0; index < sources_.size(); ++index) {
			if (!sources_[index]) {
				return core::Result<void>::failure(core::Status::error(
					core::StatusCode::InvalidArgument,
					"stream session contains a null source"));
			}
			if (!routeExecutors_[index]) {
				return core::Result<void>::failure(core::Status::error(
					core::StatusCode::InvalidState,
					"stream session requires a pipeline executor for each route"));
			}
		}
		if (options_.frameCount && *options_.frameCount == 0) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"frame count must be greater than zero"));
		}
		if (options_.duration && options_.duration->count() <= 0) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"execution duration must be greater than zero"));
		}
		if (options_.frameInterval.count() < 0) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"frame interval must not be negative"));
		}

		{
			std::lock_guard lock(stateMutex_);
			if (started_) {
				return core::Result<void>::failure(core::Status::error(
					core::StatusCode::InvalidState,
					"stream session has already started"));
			}
			started_ = true;
		}

		if (options_.duration) {
			timerThread_ = std::thread([this, duration = *options_.duration] {
				std::unique_lock lock(timerMutex_);
				if (!timerReady_.wait_for(lock, duration,
					[this] { return timerCancelled_; })) {
					lock.unlock();
					requestStop(executor::StopMode::Graceful);
				}
			});
		}

		for (std::size_t index = 0; index < sources_.size(); ++index) {
			if (stopRequested()) {
				break;
			}
			auto started = sources_[index]->start(
				[this, index](core::Result<vision::Frame> frame) {
					onFrame(index, std::move(frame));
				});
			if (!started) {
				requestStop(executor::StopMode::Immediate);
				rollbackStartedSources(index);
				scope_->waitForDrain();
				for (auto& owned : ownedExecutors_) {
					owned->requestStop(executor::StopMode::Immediate);
					owned->wait();
				}
				cancelTimer();
				joinTimer();
				{
					std::lock_guard lock(stateMutex_);
					finished_ = true;
				}
				return started;
			}
		}
		return core::Result<void>::success();
	}

	SessionSummary wait() override {
		{
			std::lock_guard lock(waitMutex_);
			bool finished;
			{
				std::lock_guard stateLock(stateMutex_);
				finished = finished_;
			}
			if (!finished) {
				for (auto& source : sources_) {
					if (source) {
						source->wait();
					}
				}
				requestStop(executor::StopMode::Graceful);
				scope_->waitForDrain();
				for (auto& owned : ownedExecutors_) {
					owned->requestStop(executor::StopMode::Graceful);
				}
				for (auto& owned : ownedExecutors_) {
					owned->wait();
				}
				joinTimer();
				std::lock_guard stateLock(stateMutex_);
				finished_ = true;
			}
		}
		std::lock_guard lock(stateMutex_);
		return summary_;
	}

	void requestStop(
		executor::StopMode mode = executor::StopMode::Graceful) noexcept override {
		{
			std::lock_guard lock(stateMutex_);
			if (finished_) {
				return;
			}
			stopRequested_ = true;
		}
		cancelTimer();
		for (auto& source : sources_) {
			if (source) {
				source->requestStop();
			}
		}
		if (mode == executor::StopMode::Immediate) {
			scope_->requestCancel();
			for (auto& owned : ownedExecutors_) {
				owned->requestStop(executor::StopMode::Immediate);
			}
		}
	}

	[[nodiscard]] SessionSummary currentSummary() const override {
		std::lock_guard lock(stateMutex_);
		return summary_;
	}

	[[nodiscard]] bool stopRequested() const override {
		std::lock_guard lock(stateMutex_);
		return stopRequested_;
	}

	[[nodiscard]] bool isRunning() const override {
		{
			std::lock_guard lock(stateMutex_);
			if (!started_ || finished_ || stopRequested_) {
				return false;
			}
		}
		// A finite source that has drained ends the acquisition naturally.
		return std::any_of(sources_.begin(), sources_.end(),
			[](const auto& source) { return source && source->isRunning(); });
	}

	[[nodiscard]] std::size_t sourceCount() const noexcept override {
		return sources_.size();
	}

	[[nodiscard]] camera::IFrameSource* source(std::size_t index) const noexcept override {
		return index < sources_.size() ? sources_[index].get() : nullptr;
	}

	[[nodiscard]] bool allowsDirectTrigger(std::size_t index) const noexcept override {
		return index < sources_.size();
	}

	[[nodiscard]] const std::vector<std::unique_ptr<camera::IFrameSource>>&
	sources() const noexcept {
		return sources_;
	}

private:
	static std::vector<StreamRoute<ResultType>> makeSingleRoute(
		std::unique_ptr<camera::IFrameSource> source,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		bool ownedExecutor) {
		std::vector<StreamRoute<ResultType>> routes;
		routes.push_back({std::move(source), std::move(executor), ownedExecutor});
		return routes;
	}

	static std::vector<StreamRoute<ResultType>> makeSharedRoutes(
		std::vector<std::unique_ptr<camera::IFrameSource>> sources,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		bool ownedExecutor) {
		std::vector<StreamRoute<ResultType>> routes;
		routes.reserve(sources.size());
		for (auto& source : sources) {
			routes.push_back({std::move(source), executor, ownedExecutor});
		}
		return routes;
	}

	void trackOwnedExecutor(
		const std::shared_ptr<executor::IPipelineExecutor<ResultType>>& executor) {
		if (std::find(ownedExecutors_.begin(), ownedExecutors_.end(), executor) ==
			ownedExecutors_.end()) {
			ownedExecutors_.push_back(executor);
		}
	}

	void initTracking() {
		summary_.receivedPerSource.assign(sources_.size(), 0);
		summary_.droppedPerSource.assign(sources_.size(), 0);
		summary_.missingPerSource.assign(sources_.size(), 0);
		sequences_.resize(sources_.size());
	}

	void rollbackStartedSources(std::size_t count) noexcept {
		for (std::size_t index = 0; index < count; ++index) {
			sources_[index]->requestStop();
			sources_[index]->wait();
		}
	}

	void onFrame(std::size_t sourceIndex, core::Result<vision::Frame> frame) noexcept {
		bool reachedFrameCount = false;
		{
			std::lock_guard lock(stateMutex_);
			++summary_.received;
			++summary_.receivedPerSource[sourceIndex];
			reachedFrameCount = options_.frameCount &&
				summary_.received >= *options_.frameCount;
		}

		bool stopForFailure = false;
		const auto sourceId = static_cast<std::uint32_t>(sourceIndex);
		if (!frame) {
			bool stopping;
			{
				std::lock_guard lock(stateMutex_);
				++summary_.sourceFailures;
				summary_.lastError = frame.status().toString();
				stopping = stopRequested_;
			}
			if (!stopping) {
				logs::report(frame.status());
			}
			invokeStatusCallback(options_.sourceFailureCallback, frame.status());
			const bool terminal = sources_[sourceIndex]->failureIsTerminal(frame.status());
			publishSourceFault({
				.sourceId = sourceId,
				.status = frame.status(),
				.terminal = terminal});
			stopForFailure = !stopping && (terminal ||
				options_.sourceFailurePolicy == SourceFailurePolicy::Stop ||
				options_.faultPolicy == executor::FaultPolicy::StopSession);
		} else {
			const auto sequence = frame->metadata().sequenceNumber;
			const auto previous = sequences_[sourceIndex].previous();
			const auto missing = sequences_[sourceIndex].observe(sequence);
			if (missing > 0) {
				auto status = core::Status::error(core::StatusCode::DataLoss,
					"acquisition frame sequence contains a gap");
				{
					std::lock_guard lock(stateMutex_);
					summary_.missingFrames += missing;
					summary_.missingPerSource[sourceIndex] += missing;
					summary_.lastError = status.toString();
				}
				logs::report(status);
				publishSourceFault({
					.sourceId = sourceId,
					.status = std::move(status),
					.missingFrames = missing,
					.previousSequence = previous,
					.currentSequence = sequence});
				if (options_.faultPolicy == executor::FaultPolicy::StopSession) {
					requestStop(executor::StopMode::Immediate);
				}
			}

			publishFrame(sourceId, frame.value());

			pipeline::PipelinePacket packet(std::move(frame).value(), {}, sourceId);
			const auto identity = packet.identity();
			auto submitted = routeExecutors_[sourceIndex]->submitScoped(
				std::move(packet),
				scope_,
				[this, identity](executor::TaskId id, const core::Result<ResultType>& result) {
					{
						std::lock_guard lock(stateMutex_);
						++summary_.completed;
						if (!result) {
							++summary_.failed;
							if (result.status().code() != core::StatusCode::Cancelled) {
								summary_.lastError = result.status().toString();
							}
							if (result.status().code() == core::StatusCode::DeadlineExceeded) {
								++summary_.expired;
							}
						}
					}
					invokeCompletionCallback(id, result);
					publishResult(executor::FrameOutcome::Completed, identity, id, result);
					if (!result && result.status().code() != core::StatusCode::Cancelled) {
						logs::report(result.status());
						if (options_.faultPolicy == executor::FaultPolicy::StopSession) {
							requestStop(executor::StopMode::Immediate);
						}
					}
				});

			if (submitted) {
				std::lock_guard lock(stateMutex_);
				++summary_.submitted;
			} else if (submitted.status().code() == core::StatusCode::QueueFull) {
				{
					std::lock_guard lock(stateMutex_);
					++summary_.dropped;
					++summary_.droppedPerSource[sourceIndex];
				}
				invokeStatusCallback(options_.droppedFrameCallback, submitted.status());
				publishResult(executor::FrameOutcome::Dropped, identity, std::nullopt,
					core::Result<ResultType>::failure(submitted.status()));
			} else {
				{
					std::lock_guard lock(stateMutex_);
					++summary_.rejected;
					if (!stopRequested_) {
						summary_.lastError = submitted.status().toString();
					}
					const bool expired =
						submitted.status().code() == core::StatusCode::DeadlineExceeded;
					if (expired) {
						++summary_.expired;
					}
					stopForFailure = !stopRequested_ &&
						(!expired || options_.faultPolicy == executor::FaultPolicy::StopSession);
				}
				publishResult(executor::FrameOutcome::Rejected, identity, std::nullopt,
					core::Result<ResultType>::failure(submitted.status()));
				logs::report(submitted.status());
				if (stopForFailure) {
					invokeStatusCallback(options_.sourceFailureCallback, submitted.status());
				}
			}
		}

		if (options_.frameInterval.count() > 0 &&
			!reachedFrameCount && !stopForFailure) {
			std::this_thread::sleep_for(options_.frameInterval);
		}
		if (reachedFrameCount || stopForFailure) {
			requestStop(stopForFailure
				? executor::StopMode::Immediate
				: executor::StopMode::Graceful);
		}
	}

	void publishFrame(std::uint32_t sourceId, const vision::Frame& frame) noexcept {
		if (options_.frameObserver) {
			try {
				options_.frameObserver(sourceId, frame);
			} catch (...) {
				logs::error("frame observer threw an exception");
			}
		}
		for (const auto& observer : observers_) {
			if (observer.frame) {
				try {
					observer.frame(sourceId, frame);
				} catch (...) {
					logs::error("attached frame observer threw an exception");
				}
			}
		}
		for (const auto& observer : sessionObservers_) {
			if (observer.frame) {
				try {
					observer.frame(sourceId, frame);
				} catch (...) {
					logs::error("attached session frame observer threw an exception");
				}
			}
		}
	}

	void publishResult(
		executor::FrameOutcome outcome,
		const pipeline::FrameIdentity& identity,
		std::optional<executor::TaskId> taskId,
		const core::Result<ResultType>& result) noexcept {
		if (options_.resultObserver) {
			try {
				options_.resultObserver(outcome, identity, taskId, result);
			} catch (...) {
				logs::error("result observer threw an exception");
			}
		}
		for (const auto& observer : observers_) {
			if (observer.result) {
				try {
					observer.result(outcome, identity, taskId, result);
				} catch (...) {
					logs::error("attached result observer threw an exception");
				}
			}
		}
		for (const auto& observer : sessionObservers_) {
			if (observer.outcome) {
				try {
					observer.outcome(outcome, identity, taskId, result.status());
				} catch (...) {
					logs::error("attached session outcome observer threw an exception");
				}
			}
		}
	}

	void publishSourceFault(const camera::SourceFault& fault) noexcept {
		if (options_.sourceFaultObserver) {
			try {
				options_.sourceFaultObserver(fault);
			} catch (...) {
				logs::error("source fault observer threw an exception");
			}
		}
		for (const auto& observer : observers_) {
			if (observer.sourceFault) {
				try {
					observer.sourceFault(fault);
				} catch (...) {
					logs::error("attached source fault observer threw an exception");
				}
			}
		}
		for (const auto& observer : sessionObservers_) {
			if (observer.sourceFault) {
				try {
					observer.sourceFault(fault);
				} catch (...) {
					logs::error("attached session source fault observer threw an exception");
				}
			}
		}
	}

	static void invokeStatusCallback(
		const std::function<void(const core::Status&)>& callback,
		const core::Status& status) noexcept {
		if (!callback) {
			return;
		}
		try {
			callback(status);
		} catch (...) {
			logs::error("source status callback threw an exception");
		}
	}

	void invokeCompletionCallback(
		executor::TaskId id,
		const core::Result<ResultType>& result) noexcept {
		if (!options_.completionCallback) {
			return;
		}
		try {
			options_.completionCallback(id, result);
		} catch (...) {
			logs::error("frame completion callback threw an exception");
		}
	}

	void cancelTimer() noexcept {
		{
			std::lock_guard lock(timerMutex_);
			timerCancelled_ = true;
		}
		timerReady_.notify_all();
	}

	void joinTimer() noexcept {
		std::lock_guard lock(timerJoinMutex_);
		if (timerThread_.joinable() &&
			timerThread_.get_id() != std::this_thread::get_id()) {
			timerThread_.join();
		}
	}

	std::vector<std::unique_ptr<camera::IFrameSource>> sources_;
	std::vector<std::shared_ptr<executor::IPipelineExecutor<ResultType>>> routeExecutors_;
	std::vector<std::shared_ptr<executor::IPipelineExecutor<ResultType>>> ownedExecutors_;
	StreamSessionOptions<ResultType> options_;
	std::shared_ptr<executor::ExecutionScope> scope_;

	mutable std::mutex stateMutex_;
	std::vector<executor::FrameObservers<ResultType>> observers_;
	std::vector<SessionObservers> sessionObservers_;
	SessionSummary summary_;
	std::vector<camera::FrameSequenceTracker> sequences_;
	bool started_ = false;
	bool stopRequested_ = false;
	bool finished_ = false;
	std::mutex waitMutex_;

	std::thread timerThread_;
	std::mutex timerMutex_;
	std::condition_variable timerReady_;
	bool timerCancelled_ = false;
	std::mutex timerJoinMutex_;
};

} // namespace visionRuntime::runtime
