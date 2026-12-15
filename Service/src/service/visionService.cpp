#include "service/visionService.hpp"

#include "endpoints/endpointTypes.hpp"
#include "manifest/manifestExporter.hpp"
#include "profile/profileLoader.hpp"
#include "session/sessionAssembler.hpp"
#include "exports/exportContract.hpp"

#include <chrono>
#include <exception>
#include <utility>
#include <nlohmann/json.hpp>

namespace visionService {

namespace {

core::Result<void> failure(core::StatusCode code, std::string message) {
	return core::Result<void>::failure(
		core::Status::error(code, std::move(message)));
}

template<typename Callback>
core::Result<void> lifecycleCall(const char* operation, Callback callback) {
	try {
		auto result = callback();
		if (!result) {
			visionRuntime::logs::report(result.status().withContext(operation));
		}
		return result;
	} catch (const std::exception& exception) {
		auto result = failure(core::StatusCode::Internal,
			std::string(operation) + " threw: " + exception.what());
		visionRuntime::logs::report(result.status());
		return result;
	} catch (...) {
		auto result = failure(core::StatusCode::Internal,
			std::string(operation) + " threw a non-standard exception");
		visionRuntime::logs::report(result.status());
		return result;
	}
}

[[nodiscard]] std::string sessionStatePayload(
	session::SessionLifecycle state,
	std::string lastError) {
	nlohmann::json payload{{"state", session::sessionLifecycleName(state)}};
	if (!lastError.empty()) {
		payload["error"] = std::move(lastError);
	}
	return payload.dump();
}

} // namespace

VisionService::VisionService(ProductRuntimeFactory runtimeFactory)
	: dispatcher_(),
	  registry_(dispatcher_),
	  cameraService_(registry_),
	  metrics_(registry_, sessionController_),
	  runtimeFactory_(std::move(runtimeFactory)) {
	sessionController_.completionCallback =
		[this](const session::SessionCounters&) {
			{
				std::lock_guard lock(metricsThreadMutex_);
				metricsThread_ = {};
			}
			metricsPublishSummary();
		};
}

VisionService::~VisionService() {
	auto allowed = checkTeardownThread();
	if (allowed) {
		std::lock_guard lock(lifecycleMutex_);
		allowed = lifecycleCall("service destruction", [this] { return shutdownImpl(); });
	}
	if (!allowed) {
		visionRuntime::logs::report(allowed.status());
		// Releasing a still active application's members would be a use-after-free.
		std::terminate();
	}
}

VisionService::VisionService(ProductApplicationFactory applicationFactory)
	: VisionService(ProductRuntimeFactory{}) {
	applicationFactory_ = std::move(applicationFactory);
}

core::Result<void> VisionService::loadProfile(
	const std::filesystem::path& path) {
	auto allowed = checkTeardownThread();
	if (!allowed) {
		return allowed;
	}
	std::lock_guard lock(lifecycleMutex_);
	auto loaded = lifecycleCall("profile load", [this, &path] {
		return loadProfileImpl(path);
	});
	if (!loaded) {
		auto rolledBack = lifecycleCall("profile rollback", [this] { return shutdownImpl(); });
		if (!rolledBack) {
			return rolledBack;
		}
	}
	return loaded;
}

core::Result<void> VisionService::checkTeardownThread() const {
	if (dispatcher_.isDispatcherThread()) {
		return failure(core::StatusCode::InvalidState,
			"load/recover must run outside endpoint subscription callbacks");
	}
	const auto work = productWork_.load();
	if (endpoints::OperationAdmission::isOperationThread() ||
		(work && work->isWorkThread())) {
		return failure(core::StatusCode::InvalidState,
			"load/recover/shutdown must run outside admitted handlers and product work callbacks");
	}
	return core::Result<void>::success();
}

core::Result<void> VisionService::recover(
	const std::shared_ptr<endpoints::OperationAdmission>& admission) {
	auto allowed = checkTeardownThread();
	if (!allowed) {
		return allowed;
	}
	std::lock_guard lock(lifecycleMutex_);
	if (admission_.load() != admission || admission->retired()) {
		return failure(core::StatusCode::InvalidState,
			"recovery belongs to a retired application");
	}
	if (sessionController_.state() != session::SessionLifecycle::Idle) {
		return failure(core::StatusCode::InvalidState,
			"stop the session and wait for idle before recovering");
	}
	const auto path = profilePath_;
	auto loaded = lifecycleCall("profile recovery", [this, &path] {
		return loadProfileImpl(path);
	});
	if (!loaded) {
		auto rolledBack = lifecycleCall("recovery rollback", [this] { return shutdownImpl(); });
		if (!rolledBack) {
			return rolledBack;
		}
	}
	return loaded;
}

core::Result<void> VisionService::loadProfileImpl(const std::filesystem::path& path) {
	auto stopped = shutdownImpl();
	if (!stopped) {
		return stopped;
	}
	auto profile = profile::ProfileLoader::load(path);
	if (!profile) {
		return failure(profile.status().code(),
			std::string(profile.status().message()));
	}
	if (!runtimeFactory_ && !applicationFactory_ && !profile->runtimeProduct.empty()) {
		auto status = core::Status::error(core::StatusCode::Unsupported,
			"profile requires product Shell runtime: " + profile->runtimeProduct);
		visionRuntime::logs::report(status);
		return core::Result<void>::failure(std::move(status));
	}
	profile_ = std::move(profile).value();
	profilePath_ = std::filesystem::absolute(path);
	metrics_.reset();
	streamBindings_.reset();
	timedPipeline_ = nullptr;
	auto admission = std::make_shared<endpoints::OperationAdmission>();
	admission_.store(admission);
	registry_.setOperationAdmission(admission);

	auto registered = registerCoreEndpoints();
	if (!registered) {
		return registered;
	}

	auto observeOutcome = [this, observe = metrics_.resultObserver()](auto outcome, const auto& identity,
			auto taskId, const auto& result) {
			observe(outcome, identity, taskId, result);
			if (resultObserver) {
				resultObserver(outcome, identity, taskId, result);
			}
		};
	auto sourceFaultObserver = [this](const auto& fault) { metrics_.observeSourceFault(fault); };
	auto assembled = [&]() -> core::Result<session::AssembledSession> {
		if (!runtimeFactory_ && !applicationFactory_) {
			return session::SessionAssembler::assemble(profile_, registry_,
				metrics_.timingObserver(), metrics_.batchObserver(),
				observeOutcome, sourceFaultObserver);
		}
		auto runtime = [&]() -> core::Result<std::unique_ptr<session::IInspectionSession>> {
			try {
				if (applicationFactory_) {
					auto application = applicationFactory_(profile_);
					if (!application) {
						return core::Result<std::unique_ptr<session::IInspectionSession>>::failure(
							application.status());
					}
					// Adopt before binding can fail: rollback must retain both
					// session and work through cancellation, joining and drain.
					pendingSession_ = std::move(application->session);
					productWork_.store(std::move(application->workLifecycle));
					productExports_ = std::make_unique<exports::BusinessExports>(
						std::move(application->exports));
					expectedProductManifest_ = std::move(application->expectedManifest);
					auto exported = productExports_->registerWith(registry_, true);
					if (!exported) {
						return core::Result<std::unique_ptr<session::IInspectionSession>>::failure(
							exported.status());
					}
					return core::Result<std::unique_ptr<session::IInspectionSession>>::success(
						std::move(pendingSession_));
				}
				return runtimeFactory_(profile_, registry_);
			} catch (const std::exception& exception) {
				auto status = core::Status::error(core::StatusCode::Internal,
					std::string("product runtime factory threw: ") + exception.what());
				visionRuntime::logs::report(status);
				return core::Result<std::unique_ptr<session::IInspectionSession>>::failure(
					std::move(status));
			}
		}();
		if (!runtime) {
			visionRuntime::logs::report(runtime.status());
			return core::Result<session::AssembledSession>::failure(runtime.status());
		}
		pendingSession_ = std::move(runtime).value();
		session::SessionObservers observers;
		observers.base.sourceFault = sourceFaultObserver;
		if (applicationFactory_) {
			observers.base.outcome = [this](auto kind, const auto& identity, auto taskId,
				const auto& status) {
				metrics_.observeOutcome(kind, identity, taskId, status);
			};
		} else {
			observers.result = observeOutcome;
		}
		return session::SessionAssembler::bindRuntimeRetained(pendingSession_,
			profile_, registry_, std::move(observers));
	}();
	if (!assembled) {
		return failure(assembled.status().code(),
			std::string(assembled.status().message()));
	}
	streamBindings_ = assembled->streamBindings;

	auto configured = sessionController_.configure(
		std::move(assembled->session), assembled->sourceCount);
	if (!configured) {
		return configured;
	}
	timedPipeline_ = assembled->timedPipeline;

	for (std::size_t index = 0; index < profile_.sources.size(); ++index) {
		auto cameraEndpoints = cameraService_.registerCameraEndpoints(
			index, profile_.sources[index].id, assembled->cameraDevices[index],
			assembled->directTriggers.empty() || assembled->directTriggers[index]);
		if (!cameraEndpoints) {
			return cameraEndpoints;
		}
	}

	auto exposed = applyEndpointExposure();
	if (!exposed) {
		return exposed;
	}
	if (!expectedProductManifest_.empty()) {
		auto compatible = exports::validateExportContract(
			expectedProductManifest_, exportManifest());
		if (!compatible) {
			return compatible;
		}
	}

	profileLoaded_ = true;
	admission->open();
	metrics_.publishSessionState();
	metrics_.publishSummary();
	return core::Result<void>::success();
}

endpoints::EndpointRegistry& VisionService::endpoints() noexcept {
	return registry_;
}

session::SessionController& VisionService::sessionController() noexcept {
	return sessionController_;
}

serviceCamera::CameraService& VisionService::cameraService() noexcept {
	return cameraService_;
}

const profile::ProductProfile& VisionService::profile() const noexcept {
	return profile_;
}

std::string VisionService::exportManifest() const {
	auto document = nlohmann::json::parse(manifest::exportManifest(registry_));
	if (!expectedProductManifest_.empty()) {
		document["runtimeProduct"] = profile_.runtimeProduct;
	}
	return document.dump(2);
}

void VisionService::shutdown() noexcept {
	auto allowed = checkTeardownThread();
	if (allowed) {
		std::lock_guard lock(lifecycleMutex_);
		allowed = lifecycleCall("service shutdown", [this] { return shutdownImpl(); });
	}
	if (!allowed) {
		visionRuntime::logs::report(allowed.status());
	}
}

core::Result<void> VisionService::requestProductStop(
	visionRuntime::executor::StopMode mode) {
	const auto work = productWork_.load();
	{
		std::lock_guard lock(sessionAdmissionMutex_);
		const auto admission = admission_.load();
		if (admission && work) {
			admission->closeWork();
		}
		sessionController_.requestStop(mode);
	}
	if (!work) {
		return core::Result<void>::success();
	}
	return lifecycleCall("product requestStop", [&work] { return work->requestStop(); });
}

core::Result<void> VisionService::shutdownImpl() {
	const auto admission = admission_.load();
	if (admission) {
		admission->closeCommands();
	}
	if (pendingSession_) {
		pendingSession_->requestStop(visionRuntime::executor::StopMode::Immediate);
	}
	auto cancelled = requestProductStop(visionRuntime::executor::StopMode::Immediate);
	{
		std::lock_guard lock(metricsThreadMutex_);
		metricsThread_.request_stop();
	}
	// Cancellation precedes every join, including handlers blocked on product
	// cancellation. No registry/binding mutex is held while calling user code.
	if (admission) {
		admission->waitWork();
	}
	const auto work = productWork_.load();
	auto waited = work ? lifecycleCall("product wait", [&work] { return work->wait(); })
		: core::Result<void>::success();
	sessionController_.waitForIdle();
	auto pendingWaited = pendingSession_
		? lifecycleCall("unconfigured session wait", [this] {
			pendingSession_->wait();
			return core::Result<void>::success();
		}) : core::Result<void>::success();
	{
		std::lock_guard lock(metricsThreadMutex_);
		metricsThread_ = {};
	}
	if (!cancelled || !waited || !pendingWaited) {
		// Keep the closed generation intact; a control caller may retry. Never
		// turn a failed quiescence certificate into successful resource release.
		return !cancelled ? cancelled : !waited ? waited : pendingWaited;
	}
	if (admission) {
		admission->retire();
		admission->wait();
	}
	if (productExports_) {
		productExports_->disconnect();
	}
	dispatcher_.drain();
	registry_.clear();
	sessionController_.releaseSession();
	pendingSession_.reset();
	productExports_.reset();
	productWork_.store(nullptr);
	admission_.store(nullptr);
	expectedProductManifest_.clear();
	profileLoaded_ = false;
	timedPipeline_ = nullptr;
	streamBindings_.reset();
	return core::Result<void>::success();
}

void VisionService::metricsPublishSummary() noexcept {
	metrics_.publishSummary();
	metrics_.publishSessionState();
}

core::Result<void> VisionService::registerCoreEndpoints() {
	auto registered = registry_.registerCommand({
		.name = "session.start",
		.description = "start the detection session",
		.accessLevel = endpoints::AccessLevel::Operator,
		.invoke = [this, admission = admission_.load()] {
			auto started = [&] {
				std::lock_guard lock(sessionAdmissionMutex_);
				if (!admission->acceptingWork()) {
					return failure(core::StatusCode::InvalidState,
						"application no longer accepts session starts");
				}
				return sessionController_.start();
			}();
			metrics_.publishSessionState();
			if (started &&
				sessionController_.state() == session::SessionLifecycle::Running) {
				// Live publish starts only after start() succeeded so no sample
				// is missed between the last tick and the final publish. The
				// stop request is interrupted before the control thread finishes,
				// so the final summary/performance are never overwritten by a
				// racing live tick.
				std::lock_guard lock(metricsThreadMutex_);
				if (sessionController_.state() != session::SessionLifecycle::Running) {
					return started;
				}
				metricsThread_ = std::jthread([this](std::stop_token stop) {
					while (!stop.stop_requested()) {
						metrics_.publishLive(timedPipeline_);
						for (int slice = 0; slice < 50 && !stop.stop_requested();
							 ++slice) {
							std::this_thread::sleep_for(
								std::chrono::milliseconds(10));
						}
					}
				});
			}
			return started;
		},
	});
	if (!registered) {
		return registered;
	}

	registered = registry_.registerControlCommand({
		.name = "session.recover",
		.description = "reload the profile and recreate camera/model resources; does not start detection",
		.accessLevel = endpoints::AccessLevel::Engineer,
		.invoke = [this, admission = admission_.load()] {
			if (admission->retired()) {
				return failure(core::StatusCode::InvalidState,
					"recovery belongs to a retired application");
			}
			return recover(admission);
		},
	}, false);
	if (!registered) {
		return registered;
	}

	registered = registry_.registerControlCommand({
		.name = "session.stop",
		.description = "request a graceful stop of the running session",
		.accessLevel = endpoints::AccessLevel::Operator,
		.invoke = [this] {
			{
				std::lock_guard lock(metricsThreadMutex_);
				metricsThread_.request_stop();
			}
			auto cancelled = requestProductStop();
			metrics_.publishSessionState();
			return cancelled;
		},
	});
	if (!registered) {
		return registered;
	}

	registered = registry_.registerState({
		.name = "session.state",
		.description = "session lifecycle state",
		.accessLevel = endpoints::AccessLevel::Operator,
		.current = [this] {
			return endpoints::StateSnapshot{
				.version = 0,
				.payload = sessionStatePayload(
					sessionController_.state(), sessionController_.lastError()),
			};
		},
	});
	if (!registered) {
		return registered;
	}

	registered = registry_.registerState({
		.name = "session.summary",
		.description = "session counters and per-source statistics",
		.accessLevel = endpoints::AccessLevel::Operator,
		.current = [this] {
			return endpoints::StateSnapshot{
				.version = 0,
				.payload = metrics_.summaryPayloadForController(),
			};
		},
	});
	if (!registered) {
		return registered;
	}

	registered = registry_.registerState({
		.name = "metrics.performance",
		.description = "last batch performance counters",
		.accessLevel = endpoints::AccessLevel::Operator,
		.current = [this] {
			return endpoints::StateSnapshot{
				.version = 0,
				.payload = metrics_.performancePayload(),
			};
		},
	});
	if (!registered) {
		return registered;
	}

	registered = registry_.registerState({
		.name = "inspection.result",
		.description = "latest correlated inspection outcome; subscribe for immutable outcome snapshots",
		.accessLevel = endpoints::AccessLevel::Operator,
		.current = [this] {
			return endpoints::StateSnapshot{0, metrics_.resultPayload()};
		},
	});
	if (!registered) {
		return registered;
	}
	return registry_.registerState({
		.name = "source.fault",
		.description = "latest acquisition fault or frame-sequence gap",
		.accessLevel = endpoints::AccessLevel::Operator,
		.current = [this] {
			return endpoints::StateSnapshot{0, metrics_.sourceFaultPayload()};
		},
	});
}

core::Result<void> VisionService::applyEndpointExposure() {
	for (const auto& exposure : profile_.endpoints) {
		if (!registry_.contains(exposure.name)) {
			return failure(core::StatusCode::InvalidArgument,
				"profile exposes an endpoint that is not registered: " +
					exposure.name);
		}
		endpoints::AccessLevel level = endpoints::AccessLevel::Operator;
		if (exposure.access == "engineer") {
			level = endpoints::AccessLevel::Engineer;
		} else if (exposure.access == "administrator") {
			level = endpoints::AccessLevel::Administrator;
		} else if (exposure.access != "operator") {
			return failure(core::StatusCode::InvalidArgument,
				"unknown endpoint access level: " + exposure.access);
		}
		auto applied = registry_.setAccessLevel(exposure.name, level);
		if (!applied) {
			return applied;
		}
	}
	return core::Result<void>::success();
}

} // namespace visionService
