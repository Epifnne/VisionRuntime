#include "camera/cameraReceiveGate.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <utility>

namespace {

using namespace std::chrono_literals;
using visionRuntime::camera::CameraReceiveGate;

TEST(CameraReceiveGateTest, StopWakesReceiverBeforeFirstWindow) {
	CameraReceiveGate gate;
	std::promise<bool> acquired;
	auto result = acquired.get_future();
	std::jthread receiver([&] {
		acquired.set_value(gate.acquire().owns_lock());
	});
	EXPECT_EQ(result.wait_for(20ms), std::future_status::timeout);
	gate.requestStop();
	if (result.wait_for(1s) != std::future_status::ready) {
		gate.resume();
		FAIL() << "stop did not wake a paused receiver";
	}
	EXPECT_FALSE(result.get());
}

TEST(CameraReceiveGateTest, PauseDrainsActiveReadAndBlocksUntilReopen) {
	CameraReceiveGate gate;
	gate.resume();
	auto read = gate.acquire();
	ASSERT_TRUE(read.owns_lock());
	std::promise<void> enteringPause;
	auto started = enteringPause.get_future();
	auto paused = std::async(std::launch::async, [&] {
		enteringPause.set_value();
		EXPECT_EQ(gate.pause([] { return 0; }), 0);
	});
	started.wait();
	EXPECT_EQ(paused.wait_for(20ms), std::future_status::timeout);
	read.unlock();
	paused.get();

	for (int window = 0; window < 5; ++window) {
		std::promise<bool> received;
		auto next = received.get_future();
		std::jthread receiver([&] {
			received.set_value(gate.acquire().owns_lock());
		});
		EXPECT_EQ(next.wait_for(20ms), std::future_status::timeout);
		gate.resume();
		ASSERT_EQ(next.wait_for(1s), std::future_status::ready);
		EXPECT_TRUE(next.get());
		EXPECT_EQ(gate.pause([] { return 0; }), 0);
	}
}

TEST(CameraReceiveGateTest, StoppedReceiverCannotStartAnotherRead) {
	CameraReceiveGate gate;
	gate.resume();
	gate.requestStop();
	EXPECT_FALSE(gate.acquire().owns_lock());
}

TEST(CameraReceiveGateTest, StopDoesNotWaitForReadOrWindowClose) {
	CameraReceiveGate gate;
	gate.resume();
	auto read = gate.acquire();
	ASSERT_TRUE(read.owns_lock());
	std::promise<void> closing;
	auto pause = std::async(std::launch::async, [&] {
		closing.set_value();
		return gate.pause([] { return 0; });
	});
	closing.get_future().wait();
	auto stop = std::async(std::launch::async, [&] {
		gate.requestStop();
		gate.requestStop();
	});
	EXPECT_EQ(stop.wait_for(1s), std::future_status::ready);
	EXPECT_TRUE(gate.stopToken().stop_requested());
	EXPECT_EQ(pause.wait_for(0ms), std::future_status::timeout);
	read.unlock();
	stop.get();
	EXPECT_EQ(pause.get(), 0);
}

TEST(CameraReceiveGateTest, ReopenCannotOvertakeOldFrameDelivery) {
	CameraReceiveGate gate;
	gate.resume();
	std::promise<void> handingOff;
	std::promise<void> allowDelivery;
	auto allowed = allowDelivery.get_future();
	std::atomic_int window = 1;
	auto receiver = std::async(std::launch::async, [&] {
		auto read = gate.acquire();
		int observed = 0;
		gate.deliver(std::move(read), [&]() noexcept {
			handingOff.set_value();
			allowed.wait();
			observed = window.load();
		});
		return observed;
	});
	handingOff.get_future().wait();
	std::promise<void> exposuresStopped;
	auto reopen = std::async(std::launch::async, [&] {
		const int status = gate.pause([&] {
			exposuresStopped.set_value();
			return 0;
		});
		window = 2;
		gate.resume();
		return status;
	});
	EXPECT_EQ(exposuresStopped.get_future().wait_for(1s), std::future_status::ready);
	EXPECT_EQ(reopen.wait_for(20ms), std::future_status::timeout);
	allowDelivery.set_value();
	EXPECT_EQ(receiver.get(), 1);
	EXPECT_EQ(reopen.get(), 0);
	auto next = gate.acquire();
	ASSERT_TRUE(next.owns_lock());
	gate.deliver(std::move(next), [&]() noexcept { gate.requestStop(); });
	EXPECT_TRUE(gate.stopToken().stop_requested());
}

TEST(CameraReceiveGateTest, CallbackCanRequestStopDuringClose) {
	CameraReceiveGate gate;
	gate.resume();
	auto read = gate.acquire();
	ASSERT_TRUE(read.owns_lock());
	std::promise<void> stopping;
	auto command = stopping.get_future();
	auto close = std::async(std::launch::async, [&] {
		return gate.pause([&] {
			stopping.set_value();
			return 0;
		});
	});
	gate.deliver(std::move(read), [&]() noexcept {
		command.wait();
		gate.requestStop();
	});
	EXPECT_EQ(close.get(), 0);
	EXPECT_TRUE(gate.stopToken().stop_requested());
}

TEST(CameraReceiveGateTest, PreservesAdapterStatusAndSupportsVoidStop) {
	enum class DeviceStatus { Busy };
	CameraReceiveGate gate;
	gate.resume();
	EXPECT_EQ(gate.pause([] { return DeviceStatus::Busy; }), DeviceStatus::Busy);
	// The adapter decides whether a failed stop permits resuming reads.
	gate.resume();
	ASSERT_TRUE(gate.acquire().owns_lock());
	bool stopped = false;
	gate.pause([&] { stopped = true; });
	EXPECT_TRUE(stopped);
	gate.requestStop();
	gate.resume();
	EXPECT_FALSE(gate.acquire().owns_lock());
}

} // namespace
