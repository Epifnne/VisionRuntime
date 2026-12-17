#include "service/visionService.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {

using namespace visionRuntime;
using visionService::ProductApplication;
using visionService::VisionService;
using visionService::session::SessionLifecycle;
using SessionObservers = visionRuntime::runtime::SessionObservers;
using visionService::session::SessionSummary;

core::Result<void> invalid(std::string message) {
	return core::Result<void>::failure(core::Status::error(
		core::StatusCode::InvalidState, std::move(message)));
}

bool await(std::latch& latch) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!latch.try_wait() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return latch.try_wait();
}

class Signal {
public:
	void set() {
		if (!set_.exchange(true)) {
			latch_.count_down();
		}
	}
	void wait() { latch_.wait(); }
	bool ready() const { return latch_.try_wait(); }
	bool awaitReady() { return await(latch_); }
private:
	std::atomic_bool set_{false};
	std::latch latch_{1};
};

struct DoneState { bool done = false; };

struct Probe {
	Signal workerEntered, callbackEntered, stopped, waitEntered;
	Signal workerGate, callbackGate, workerDone, callbackDone;
	Signal commandEntered, commandGate, notificationEntered, notificationGate;
	Signal coreStarted, coreStopped, coreGate, coreWaited;
	Signal deviceEntered, deviceGate, deviceDone;
	std::atomic_size_t starts{0};
	std::atomic_bool sessionDestroyed{false}, workDestroyed{false};
	std::atomic_bool workerPublished{false}, callbackPublished{false};
	std::atomic_bool failWait{false}, throwWait{false}, failStop{false};
	std::function<void()> fromWorker;
	bool startInFactory = false;
	bool startInBinding = false;
	bool failBinding = false;
	bool failRegistration = false;
	bool publishOnFinish = true;

	Probe() { coreGate.set(); }
	void releaseAll() {
		workerGate.set();
		callbackGate.set();
		commandGate.set();
		notificationGate.set();
		coreGate.set();
		deviceGate.set();
	}
};

class ReleaseProbe {
public:
	explicit ReleaseProbe(std::shared_ptr<Probe> probe) : probe_(std::move(probe)) {}
	~ReleaseProbe() { probe_->releaseAll(); }
private:
	std::shared_ptr<Probe> probe_;
};

class FakeDevice final : public camera::ICameraDevice {
public:
	explicit FakeDevice(std::shared_ptr<Probe> probe) : probe_(std::move(probe)) {}
	core::Result<void> startAcquisition(camera::CameraAcquisitionOptions,
		camera::FrameCallback) override { return core::Result<void>::success(); }
	void requestStop() noexcept override {}
	void wait() noexcept override {}
	bool isAcquiring() const noexcept override { return false; }
	core::Result<void> softwareTrigger() override {
		probe_->deviceEntered.set();
		probe_->deviceGate.wait();
		probe_->deviceDone.set();
		return core::Result<void>::success();
	}
	const camera::CameraDeviceInfo& deviceInfo() const noexcept override { return info_; }
	const camera::CameraCapabilities& capabilities() const noexcept override { return capabilities_; }
	vision::FrameSpec outputSpec() const override { return {}; }
private:
	std::shared_ptr<Probe> probe_;
	camera::CameraDeviceInfo info_;
	camera::CameraCapabilities capabilities_;
};

class Work final : public visionService::IProductWorkLifecycle {
public:
	explicit Work(std::shared_ptr<Probe> probe) : probe_(std::move(probe)) {}
	~Work() override { probe_->workDestroyed = true; }

	core::Result<void> start() {
		std::lock_guard lock(startMutex_);
		if (stopping_ || probe_->starts != 0) {
			return invalid("acquisition is stopped or already started");
		}
		++probe_->starts;
		worker_ = std::thread([this] {
			current_ = this;
			if (probe_->fromWorker) {
				probe_->fromWorker();
			}
			probe_->workerEntered.set();
			probe_->stopped.wait();
			probe_->workerGate.wait();
			if (probe_->publishOnFinish) {
				probe_->workerPublished = static_cast<bool>(state->set({true}));
			}
			probe_->workerDone.set();
			current_ = nullptr;
		});
		// A separate fake camera delivery thread: worker completion alone is
		// insufficient to certify that the device callback has finished.
		callback_ = std::thread([this] {
			current_ = this;
			probe_->callbackEntered.set();
			probe_->stopped.wait();
			probe_->callbackGate.wait();
			if (probe_->publishOnFinish) {
				probe_->callbackPublished = static_cast<bool>(state->set({true}));
			}
			probe_->callbackDone.set();
			current_ = nullptr;
		});
		return core::Result<void>::success();
	}

	core::Result<void> requestStop() override {
		std::lock_guard lock(startMutex_);
		stopping_ = true;
		probe_->stopped.set();
		return probe_->failStop ? invalid("fake cancellation failure")
			: core::Result<void>::success();
	}
	core::Result<void> wait() override {
		probe_->waitEntered.set();
		if (probe_->throwWait) {
			throw std::runtime_error("fake join failure");
		}
		if (probe_->failWait) {
			return invalid("fake join failure");
		}
		std::lock_guard lock(waitMutex_);
		if (worker_.joinable()) { worker_.join(); }
		if (callback_.joinable()) { callback_.join(); }
		return core::Result<void>::success();
	}
	bool isWorkThread() const noexcept override { return current_ == this; }
	std::shared_ptr<visionService::exports::ExportedState<DoneState>> state;

private:
	std::shared_ptr<Probe> probe_;
	std::mutex startMutex_, waitMutex_;
	bool stopping_ = false;
	std::thread worker_, callback_;
	inline static thread_local const Work* current_ = nullptr;
};

class FakeSession final : public visionService::session::IInspectionSession {
public:
	FakeSession(std::shared_ptr<Probe> probe, std::shared_ptr<Work> work)
		: probe_(std::move(probe)), work_(std::move(work)), device_(probe_) {}
	~FakeSession() override {
		if (probe_->starts != 0) {
			EXPECT_TRUE(probe_->workerDone.ready());
			EXPECT_TRUE(probe_->callbackDone.ready());
		}
		probe_->sessionDestroyed = true;
	}
	core::Result<void> start() override {
		running_ = true;
		probe_->coreStarted.set();
		return core::Result<void>::success();
	}
	void requestStop(executor::StopMode) noexcept override {
		probe_->coreStopped.set();
	}
	SessionSummary wait() override {
		probe_->coreGate.wait();
		running_ = false;
		probe_->coreWaited.set();
		return {};
	}
	SessionSummary currentSummary() const override { return {}; }
	bool stopRequested() const override { return probe_->coreStopped.ready(); }
	bool isRunning() const override { return running_; }
	std::size_t sourceCount() const noexcept override { return 1; }
	camera::IFrameSource* source(std::size_t) const noexcept override { return nullptr; }
	bool hasSource(std::size_t index) const noexcept override { return index == 0; }
	camera::ICameraDevice* cameraDevice(std::size_t index) const noexcept override {
		return index == 0 ? &device_ : nullptr;
	}
	bool allowsDirectTrigger(std::size_t) const noexcept override { return true; }
	core::Result<void> addSessionObservers(SessionObservers observers) override {
		observers_ = std::move(observers);
		if (probe_->startInBinding) {
			auto started = work_->start();
			if (!started) { return started; }
		}
		return probe_->failBinding ? invalid("fake observer binding failure")
			: core::Result<void>::success();
	}
private:
	std::shared_ptr<Probe> probe_;
	std::shared_ptr<Work> work_;
	std::atomic_bool running_{false};
	SessionObservers observers_;
	mutable FakeDevice device_;
};

class Profile {
public:
	Profile() : root_(std::filesystem::temp_directory_path() /
		("product-lifecycle-" + std::to_string(
			std::chrono::steady_clock::now().time_since_epoch().count()))) {
		std::filesystem::create_directories(root_);
		std::ofstream(path()) << nlohmann::json{
			{"schemaVersion", {{"major", 1}, {"minor", 0}}},
			{"id", "product-lifecycle"}, {"runtimeProduct", "product-lifecycle"},
			{"sources", {{{"id", "fake"}, {"type", "directory"},
				{"directory", "."}, {"extensions", {".ppm"}}}}},
			{"pipeline", {{"mean", {0.449}}, {"standardDeviation", {0.226}}}}
		}.dump();
	}
	~Profile() {
		std::error_code error;
		std::filesystem::remove_all(root_, error);
	}
	std::filesystem::path path() const { return root_ / "profile.json"; }
private:
	std::filesystem::path root_;
};

core::Result<ProductApplication> application(const std::shared_ptr<Probe>& probe) {
	ProductApplication app;
	auto work = std::make_shared<Work>(probe);
	auto schema = visionService::exports::StateSchema<DoneState>{};
	schema.field("done", &DoneState::done);
	auto state = app.exports.state<DoneState>({.name = "business.done"}, schema, {});
	if (!state) { return core::Result<ProductApplication>::failure(state.status()); }
	work->state = std::move(state).value();
	app.exports.command({.name = "business.capture",
		.invoke = [work] { return work->start(); }});
	app.exports.command({.name = "business.delayedCapture", .invoke = [work, probe] {
		probe->commandEntered.set();
		probe->commandGate.wait();
		return work->start();
	}});
	if (probe->failRegistration) {
		auto duplicate = app.exports.state<DoneState>(
			{.name = "business.done"}, schema, {});
		if (!duplicate) {
			return core::Result<ProductApplication>::failure(duplicate.status());
		}
	}
	app.session = std::make_unique<FakeSession>(probe, work);
	app.workLifecycle = work;
	if (probe->startInFactory) {
		auto started = work->start();
		if (!started) { return core::Result<ProductApplication>::failure(started.status()); }
	}
	return core::Result<ProductApplication>::success(std::move(app));
}

class AsyncCall {
public:
	AsyncCall(std::shared_ptr<Probe> probe, std::function<core::Result<void>()> call)
		: probe_(std::move(probe)), thread_([this, call = std::move(call)] {
			code = call().status().code();
			done.set();
		}) {}
	~AsyncCall() {
		probe_->releaseAll();
		thread_.join();
	}
	Signal done;
	core::StatusCode code = core::StatusCode::Ok;
private:
	std::shared_ptr<Probe> probe_;
	std::thread thread_;
};

enum class Teardown { Shutdown, Reload, Recover };
class ProductLifecycleTeardownTest : public testing::TestWithParam<Teardown> {};

TEST_P(ProductLifecycleTeardownTest, IdleAcquisitionAndCallbacksFinishBeforeDisconnectAndDrain) {
	Profile profile;
	auto old = std::make_shared<Probe>();
	auto fresh = std::make_shared<Probe>();
	std::size_t factories = 0;
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) {
			if (factories++ != 0) {
				EXPECT_TRUE(old->sessionDestroyed);
				EXPECT_TRUE(old->workDestroyed);
				return application(fresh);
			}
			return application(old);
		}});
	ReleaseProbe release(old);
	ASSERT_TRUE(service.loadProfile(profile.path()));
	auto subscribed = service.endpoints().subscribeState("business.done",
		[old](const auto&) {
			EXPECT_FALSE(old->sessionDestroyed);
			EXPECT_FALSE(old->workDestroyed);
			old->notificationEntered.set();
			old->notificationGate.wait();
			EXPECT_FALSE(old->sessionDestroyed);
		});
	ASSERT_TRUE(subscribed);
	ASSERT_TRUE(service.endpoints().invokeCommand("business.capture"));
	ASSERT_TRUE(old->workerEntered.awaitReady());
	ASSERT_TRUE(old->callbackEntered.awaitReady());
	EXPECT_EQ(service.sessionController().state(), SessionLifecycle::Idle);
	EXPECT_FALSE(old->coreStarted.ready());

	AsyncCall teardown(old, [&] {
		switch (GetParam()) {
		case Teardown::Reload: return service.loadProfile(profile.path());
		case Teardown::Recover: return service.endpoints().invokeCommand("session.recover");
		case Teardown::Shutdown: service.shutdown(); return core::Result<void>::success();
		}
		return invalid("unexpected teardown kind");
	});
	ASSERT_TRUE(old->waitEntered.awaitReady());
	EXPECT_TRUE(old->stopped.ready());
	EXPECT_FALSE(teardown.done.ready());
	EXPECT_TRUE(service.endpoints().contains("business.capture"));
	EXPECT_FALSE(old->sessionDestroyed);
	old->workerGate.set();
	ASSERT_TRUE(old->workerDone.awaitReady());
	EXPECT_TRUE(old->workerPublished);
	EXPECT_FALSE(old->callbackDone.ready());
	EXPECT_FALSE(teardown.done.ready());
	EXPECT_TRUE(service.endpoints().contains("business.done"));
	old->callbackGate.set();
	ASSERT_TRUE(old->callbackDone.awaitReady());
	ASSERT_TRUE(old->notificationEntered.awaitReady());
	EXPECT_TRUE(old->callbackPublished);
	EXPECT_FALSE(teardown.done.ready());
	EXPECT_FALSE(old->sessionDestroyed);
	EXPECT_FALSE(old->workDestroyed);
	EXPECT_TRUE(service.endpoints().contains("business.capture"));
	old->notificationGate.set();
	ASSERT_TRUE(teardown.done.awaitReady());
	EXPECT_EQ(teardown.code, core::StatusCode::Ok);
	EXPECT_TRUE(old->sessionDestroyed);
	EXPECT_TRUE(old->workDestroyed);
	EXPECT_EQ(factories, GetParam() == Teardown::Shutdown ? 1U : 2U);
	service.shutdown();
	service.shutdown();
	EXPECT_TRUE(service.endpoints().endpointNames().empty());
}

INSTANTIATE_TEST_SUITE_P(ControlPaths, ProductLifecycleTeardownTest,
	testing::Values(Teardown::Shutdown, Teardown::Reload, Teardown::Recover));

TEST(ProductLifecycleTest, StopDoesNotJoinAndAnAdmittedCaptureCannotStartAfterCancellation) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) { return application(probe); }});
	ReleaseProbe release(probe);
	ASSERT_TRUE(service.loadProfile(profile.path()));
	AsyncCall admitted(probe, [&] {
		return service.endpoints().invokeCommand("business.delayedCapture");
	});
	ASSERT_TRUE(probe->commandEntered.awaitReady());
	ASSERT_TRUE(service.endpoints().invokeCommand("session.stop"));
	ASSERT_TRUE(service.endpoints().invokeCommand("session.stop"));
	EXPECT_TRUE(probe->stopped.ready());
	EXPECT_FALSE(probe->waitEntered.ready());
	EXPECT_EQ(probe->starts, 0U);
	EXPECT_FALSE(service.endpoints().invokeCommand("business.capture"));
	EXPECT_FALSE(service.endpoints().invokeCommand("session.start"));
	AsyncCall teardown(probe, [&] { service.shutdown(); return core::Result<void>::success(); });
	EXPECT_FALSE(teardown.done.ready());
	probe->commandGate.set();
	ASSERT_TRUE(admitted.done.awaitReady());
	EXPECT_EQ(admitted.code, core::StatusCode::InvalidState);
	ASSERT_TRUE(teardown.done.awaitReady());
	EXPECT_EQ(probe->starts, 0U);
	EXPECT_TRUE(probe->sessionDestroyed);
}

TEST(ProductLifecycleTest, RunningCoreAndProductAreBothCancelledBeforeJoining) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) { return application(probe); }});
	ReleaseProbe release(probe);
	ASSERT_TRUE(service.loadProfile(profile.path()));
	ASSERT_TRUE(service.endpoints().invokeCommand("session.start"));
	ASSERT_TRUE(probe->coreStarted.awaitReady());
	ASSERT_TRUE(service.endpoints().invokeCommand("business.capture"));
	ASSERT_TRUE(probe->workerEntered.awaitReady());
	ASSERT_TRUE(service.endpoints().invokeCommand("session.stop"));
	EXPECT_TRUE(probe->stopped.ready());
	ASSERT_TRUE(probe->coreStopped.awaitReady());
	EXPECT_FALSE(probe->waitEntered.ready());
	EXPECT_FALSE(probe->workerDone.ready());
	AsyncCall teardown(probe, [&] { service.shutdown(); return core::Result<void>::success(); });
	ASSERT_TRUE(probe->waitEntered.awaitReady());
	EXPECT_FALSE(probe->sessionDestroyed);
	probe->releaseAll();
	ASSERT_TRUE(teardown.done.awaitReady());
	EXPECT_TRUE(probe->coreWaited.ready());
	EXPECT_TRUE(probe->workerPublished);
	EXPECT_TRUE(probe->callbackPublished);
	EXPECT_TRUE(probe->sessionDestroyed);
	service.shutdown();
}

TEST(ProductLifecycleTest, IdleStopDoesNotJoinAndDestructionStillDrainsNotifications) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	auto observed = std::make_shared<Signal>();
	{
		VisionService service(visionService::ProductApplicationFactory{
			[&](const auto&) { return application(probe); }});
		ReleaseProbe release(probe);
		ASSERT_TRUE(service.loadProfile(profile.path()));
		auto subscribed = service.endpoints().subscribeState("business.done",
			[probe, observed](const auto&) {
				EXPECT_FALSE(probe->sessionDestroyed);
				EXPECT_FALSE(probe->workDestroyed);
				observed->set();
			});
		ASSERT_TRUE(subscribed);
		ASSERT_TRUE(service.endpoints().invokeCommand("business.capture"));
		ASSERT_TRUE(probe->workerEntered.awaitReady());
		ASSERT_TRUE(probe->callbackEntered.awaitReady());
		ASSERT_TRUE(service.endpoints().invokeCommand("session.stop"));
		EXPECT_EQ(service.sessionController().state(), SessionLifecycle::Idle);
		EXPECT_TRUE(probe->stopped.ready());
		EXPECT_FALSE(probe->waitEntered.ready());
		EXPECT_FALSE(probe->workerDone.ready());
		EXPECT_FALSE(probe->callbackDone.ready());
		probe->releaseAll();
	}
	EXPECT_TRUE(probe->workerPublished);
	EXPECT_TRUE(probe->callbackPublished);
	EXPECT_TRUE(observed->ready());
	EXPECT_TRUE(probe->sessionDestroyed);
	EXPECT_TRUE(probe->workDestroyed);
}

TEST(ProductLifecycleTest, RegistrationAndObserverBindingFailuresUseOrderedRollback) {
	for (const bool registrationFailure : {false, true}) {
		Profile profile;
		auto probe = std::make_shared<Probe>();
		probe->failRegistration = registrationFailure;
		probe->failBinding = !registrationFailure;
		probe->startInFactory = registrationFailure;
		probe->startInBinding = !registrationFailure;
		VisionService service(visionService::ProductApplicationFactory{
			[&](const auto&) { return application(probe); }});
		ReleaseProbe release(probe);
		AsyncCall load(probe, [&] { return service.loadProfile(profile.path()); });
		ASSERT_TRUE(probe->waitEntered.awaitReady());
		EXPECT_TRUE(probe->stopped.ready());
		EXPECT_FALSE(probe->sessionDestroyed);
		EXPECT_TRUE(service.endpoints().contains("business.capture"));
		EXPECT_TRUE(service.endpoints().contains("business.done"));
		probe->releaseAll();
		ASSERT_TRUE(load.done.awaitReady());
		EXPECT_EQ(load.code, registrationFailure ? core::StatusCode::AlreadyExists
			: core::StatusCode::InvalidState);
		EXPECT_TRUE(probe->workerPublished);
		EXPECT_TRUE(probe->callbackPublished);
		EXPECT_TRUE(probe->sessionDestroyed);
		EXPECT_TRUE(probe->workDestroyed);
		EXPECT_TRUE(service.endpoints().endpointNames().empty());
		service.shutdown();
	}
}

TEST(ProductLifecycleTest, FailedOrThrowingLifecycleHooksRetainObjectsForSafeRetry) {
	for (int failureKind = 0; failureKind < 3; ++failureKind) {
		Profile profile;
		auto probe = std::make_shared<Probe>();
		probe->failWait = failureKind == 0;
		probe->throwWait = failureKind == 1;
		probe->failStop = failureKind == 2;
		VisionService service(visionService::ProductApplicationFactory{
			[&](const auto&) { return application(probe); }});
		ReleaseProbe release(probe);
		ASSERT_TRUE(service.loadProfile(profile.path()));
		ASSERT_TRUE(service.endpoints().invokeCommand("business.capture"));
		probe->releaseAll();
		service.shutdown();
		EXPECT_TRUE(service.endpoints().contains("business.done"));
		EXPECT_FALSE(probe->sessionDestroyed);
		EXPECT_FALSE(probe->workDestroyed);
		EXPECT_FALSE(service.endpoints().invokeCommand("business.capture"));
		probe->failWait = probe->throwWait = probe->failStop = false;
		service.shutdown();
		EXPECT_TRUE(probe->sessionDestroyed);
		EXPECT_TRUE(probe->workDestroyed);
		EXPECT_TRUE(service.endpoints().endpointNames().empty());
	}
}

TEST(ProductLifecycleTest, RecoveryRejectsWorkerHandlerAndSubscriptionThreadsWithoutBlocking) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	std::atomic<core::StatusCode> workerResult{core::StatusCode::Ok};
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) { return application(probe); }});
	ReleaseProbe release(probe);
	probe->fromWorker = [&] {
		workerResult = service.endpoints().invokeCommand("session.recover").status().code();
		service.shutdown();
	};
	ASSERT_TRUE(service.loadProfile(profile.path()));
	ASSERT_TRUE(service.endpoints().invokeCommand("business.capture"));
	ASSERT_TRUE(probe->workerEntered.awaitReady());
	EXPECT_EQ(workerResult, core::StatusCode::InvalidState);
	EXPECT_FALSE(probe->stopped.ready());
	auto nested = service.endpoints().registerCommand({
		.name = "business.recover", .invoke = [&] {
			return service.endpoints().invokeCommand("session.recover");
		}});
	ASSERT_TRUE(nested);
	EXPECT_EQ(service.endpoints().invokeCommand("business.recover").status().code(),
		core::StatusCode::InvalidState);
	auto observed = std::make_shared<Signal>();
	auto subscribed = service.endpoints().subscribeState("business.done", [&, observed](const auto&) {
		EXPECT_EQ(service.endpoints().invokeCommand("session.recover").status().code(),
			core::StatusCode::InvalidState);
		service.shutdown();
		observed->set();
	});
	ASSERT_TRUE(subscribed);
	ASSERT_TRUE(service.endpoints().publishState("business.done"));
	ASSERT_TRUE(observed->awaitReady());
	EXPECT_FALSE(probe->stopped.ready());
	probe->releaseAll();
	service.shutdown();
	EXPECT_TRUE(probe->sessionDestroyed);
}

TEST(ProductLifecycleTest, AdmittedDeviceOperationFinishesBeforeSessionRemoval) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) { return application(probe); }});
	ReleaseProbe release(probe);
	ASSERT_TRUE(service.loadProfile(profile.path()));
	AsyncCall trigger(probe, [&] {
		return service.endpoints().invokeCommand("camera.fake.softwareTrigger");
	});
	ASSERT_TRUE(probe->deviceEntered.awaitReady());
	AsyncCall teardown(probe, [&] {
		service.shutdown();
		return core::Result<void>::success();
	});
	ASSERT_TRUE(probe->stopped.awaitReady());
	EXPECT_FALSE(probe->waitEntered.ready());
	EXPECT_FALSE(probe->sessionDestroyed);
	EXPECT_FALSE(service.endpoints().invokeCommand("camera.fake.softwareTrigger"));
	EXPECT_FALSE(service.endpoints().writeParameter(
		"camera.fake.exposureMicroseconds", visionService::endpoints::ParameterValue{2000.0}));
	probe->deviceGate.set();
	ASSERT_TRUE(trigger.done.awaitReady());
	EXPECT_EQ(trigger.code, core::StatusCode::Ok);
	ASSERT_TRUE(teardown.done.awaitReady());
	EXPECT_TRUE(probe->deviceDone.ready());
	EXPECT_TRUE(probe->sessionDestroyed);
}

TEST(ProductLifecycleTest, CopiedOldGenerationHandlerCannotEnterRecoveredApplication) {
	using visionService::endpoints::OperationAdmission;
	auto old = std::make_shared<OperationAdmission>();
	old->open();
	std::size_t calls = 0;
	auto object = std::make_shared<int>(0);
	const std::weak_ptr<int> oldObject = object;
	auto copied = OperationAdmission::protect(old, [&, object] {
		++calls;
		return core::Result<void>::success();
	});
	object.reset();
	ASSERT_TRUE(copied());
	old->closeCommands();
	old->waitWork();
	old->retire();
	old->wait();
	EXPECT_TRUE(oldObject.expired());
	auto fresh = std::make_shared<OperationAdmission>();
	fresh->open();
	auto newHandler = OperationAdmission::protect(fresh, [&] {
		++calls;
		return core::Result<void>::success();
	});
	EXPECT_EQ(copied().status().code(), core::StatusCode::InvalidState);
	EXPECT_EQ(calls, 1U);
	EXPECT_TRUE(newHandler());
	EXPECT_EQ(calls, 2U);
}

TEST(ProductLifecycleTest, ScalarProductWithoutSeparateWorkersNeedsNoLifecycleHook) {
	Profile profile;
	auto probe = std::make_shared<Probe>();
	std::int64_t threshold = 2;
	VisionService service(visionService::ProductApplicationFactory{
		[&](const auto&) -> core::Result<ProductApplication> {
			ProductApplication app;
			app.session = std::make_unique<FakeSession>(probe, nullptr);
			app.exports.parameter<std::int64_t>({.name = "business.threshold"},
				[&] { return core::Result<std::int64_t>::success(threshold); },
				[&](const auto& value) {
					threshold = value;
					return core::Result<void>::success();
				});
			auto schema = visionService::exports::StateSchema<DoneState>{};
			schema.field("done", &DoneState::done);
			auto state = app.exports.state<DoneState>(
				{.name = "business.done"}, std::move(schema), {});
			if (!state) {
				return core::Result<ProductApplication>::failure(state.status());
			}
			app.exports.command({.name = "business.apply",
				.invoke = [state = std::move(state).value()] { return state->set({true}); }});
			return core::Result<ProductApplication>::success(std::move(app));
		}});
	ASSERT_TRUE(service.loadProfile(profile.path()));
	ASSERT_TRUE(service.endpoints().writeParameter("business.threshold",
		visionService::endpoints::ParameterValue{std::int64_t{7}}));
	EXPECT_EQ(threshold, 7);
	ASSERT_TRUE(service.endpoints().invokeCommand("business.apply"));
	auto state = service.endpoints().stateSnapshot("business.done");
	ASSERT_TRUE(state);
	EXPECT_TRUE(nlohmann::json::parse(state->payload).at("done").get<bool>());
	ASSERT_TRUE(service.endpoints().invokeCommand("session.start"));
	ASSERT_TRUE(probe->coreStarted.awaitReady());
	ASSERT_TRUE(service.endpoints().invokeCommand("session.stop"));
	ASSERT_TRUE(service.endpoints().writeParameter("business.threshold",
		visionService::endpoints::ParameterValue{std::int64_t{9}}));
	ASSERT_TRUE(service.endpoints().invokeCommand("business.apply"));
	EXPECT_EQ(threshold, 9);
	service.shutdown();
	EXPECT_TRUE(probe->coreWaited.ready());
	EXPECT_TRUE(probe->sessionDestroyed);
	EXPECT_TRUE(service.endpoints().endpointNames().empty());
	service.shutdown();
}

TEST(ProductLifecycleTest, MutexAtomicSharedPtrDestroysDisplacedValueOutsideLock) {
	using visionService::detail::MutexAtomicSharedPtr;

	MutexAtomicSharedPtr<int> slot;
	EXPECT_EQ(slot.load(), nullptr);

	bool destroyed = false;
	std::shared_ptr<int> observedDuringDestroy;
	auto first = std::shared_ptr<int>(new int(1), [&](int* ptr) {
		// Re-entering load() from the displaced pointer's deleter would
		// deadlock if store() destroyed the old shared_ptr while holding mutex_.
		observedDuringDestroy = slot.load();
		destroyed = true;
		delete ptr;
	});
	auto second = std::make_shared<int>(2);

	slot.store(std::move(first));
	ASSERT_NE(slot.load(), nullptr);
	EXPECT_EQ(*slot.load(), 1);

	slot.store(second);
	EXPECT_TRUE(destroyed);
	EXPECT_EQ(observedDuringDestroy, second);
	EXPECT_EQ(slot.load(), second);

	auto exchanged = slot.exchange(nullptr);
	EXPECT_EQ(exchanged, second);
	EXPECT_EQ(slot.load(), nullptr);
}

TEST(ProductLifecycleTest, MutexAtomicSharedPtrSupportsConcurrentLoadStoreExchange) {
	using visionService::detail::MutexAtomicSharedPtr;

	MutexAtomicSharedPtr<int> slot(std::make_shared<int>(0));
	std::atomic_bool stop{false};

	std::thread reader([&] {
		while (!stop.load(std::memory_order_relaxed)) {
			auto current = slot.load();
			if (current) {
				EXPECT_GE(*current, 0);
			}
		}
	});

	for (int i = 1; i <= 500; ++i) {
		if ((i % 2) == 0) {
			slot.store(std::make_shared<int>(i));
		} else {
			auto previous = slot.exchange(std::make_shared<int>(i));
			EXPECT_NE(previous, nullptr);
		}
	}
	slot.store(nullptr);
	stop.store(true, std::memory_order_relaxed);
	reader.join();

	EXPECT_EQ(slot.load(), nullptr);
}

} // namespace
