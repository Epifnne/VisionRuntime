#pragma once

#include "core/result.hpp"
#include "runtime/iSession.hpp"
#include "runtime/streamSession.hpp"
#include "vision/anomalyResult.hpp"

#include <utility>

namespace visionService::session {

using SessionResult = visionRuntime::vision::AnomalyResult;
using SessionSummary = visionRuntime::runtime::SessionSummary;
using IInspectionSession = visionRuntime::runtime::ISession;

/// Runtime session observers plus an optional typed anomaly result hook that is
/// only valid for StreamSession<SessionResult>.
struct SessionObservers {
	visionRuntime::runtime::SessionObservers base;
	visionRuntime::executor::FrameOutcomeCallback<SessionResult> result;
};

[[nodiscard]] inline visionRuntime::core::Result<void> attachObservers(
	IInspectionSession& session, SessionObservers observers) {
	if (observers.result) {
		auto* anomalySession =
			dynamic_cast<visionRuntime::runtime::StreamSession<SessionResult>*>(&session);
		if (anomalySession == nullptr) {
			return visionRuntime::core::Result<void>::failure(
				visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::Unsupported,
					"typed anomaly observers require an anomaly stream session"));
		}
		visionRuntime::executor::FrameObservers<SessionResult> typed;
		typed.result = std::move(observers.result);
		auto attached = anomalySession->addObservers(std::move(typed));
		if (!attached) {
			return attached;
		}
	}
	return session.addSessionObservers(std::move(observers.base));
}

} // namespace visionService::session
