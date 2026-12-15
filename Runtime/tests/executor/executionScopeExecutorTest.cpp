#include "executor/executionScope.hpp"
#include "executor/serialPipelineExecutor.hpp"
#include "executor/taskParallelPipelineExecutor.hpp"
#include "graph/graphBuilder.hpp"
#include "graph/graphExecutor.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace {

namespace vr = visionRuntime;
using namespace std::chrono_literals;

vr::pipeline::PipelinePacket makePacket(int value) {
	vr::pipeline::PipelinePacket packet({});
	packet.setPayload(value);
	return packet;
}

struct Gate {
	std::mutex mutex;
	std::condition_variable changed;
	bool open = false;
	int entered = 0;

	void arriveAndWait() {
		std::unique_lock lock(mutex);
		++entered;
		changed.notify_all();
		changed.wait(lock, [this] { return open; });
	}

	bool waitForEntered(int count) {
		std::unique_lock lock(mutex);
		return changed.wait_for(lock, 5s, [this, count] { return entered >= count; });
	}

	void release() {
		std::lock_guard lock(mutex);
		open = true;
		changed.notify_all();
	}
};

struct GateGuard {
	std::shared_ptr<Gate> gate;
	~GateGuard() {
		if (gate) {
			gate->release();
		}
	}
};

class GatedValuePipeline final : public vr::pipeline::IVisionPipeline<int> {
public:
	explicit GatedValuePipeline(std::shared_ptr<Gate> gate, int blockOnValue)
		: gate_(std::move(gate)), blockOnValue_(blockOnValue) {}

	vr::core::Result<int> run(vr::pipeline::PipelinePacket packet) override {
		const int value = *packet.payload<int>();
		if (value == blockOnValue_) {
			gate_->arriveAndWait();
		}
		return vr::core::Result<int>::success(value * 10);
	}

private:
	std::shared_ptr<Gate> gate_;
	int blockOnValue_;
};

struct CustomInput {
	int base = 0;
	int multiplier = 1;
};

class CustomInputPipeline final : public vr::pipeline::IVisionPipeline<int, CustomInput> {
public:
	vr::core::Result<int> run(CustomInput input) override {
		return vr::core::Result<int>::success(input.base * input.multiplier);
	}
};

TEST(ExecutionScopeExecutorTest, SerialExecutorIsolatesScopesAndKeepsExecutorWarm) {
	auto gate = std::make_shared<Gate>();
	GateGuard releaseGuard{gate};

	vr::executor::SerialPipelineExecutor<int> executor(
		std::make_unique<GatedValuePipeline>(gate, 1),
		vr::executor::ExecutorOptions{8});

	auto scopeA = vr::executor::ExecutionScope::create();
	auto scopeB = vr::executor::ExecutionScope::create();

	auto a1 = executor.submitScoped(makePacket(1), scopeA);
	ASSERT_TRUE(a1);
	ASSERT_TRUE(gate->waitForEntered(1));

	auto a2 = executor.submitScoped(makePacket(2), scopeA);
	auto b1 = executor.submitScoped(makePacket(3), scopeB);
	ASSERT_TRUE(a2);
	ASSERT_TRUE(b1);
	EXPECT_EQ(scopeA->inFlight(), 2u);
	EXPECT_EQ(scopeB->inFlight(), 1u);

	scopeA->requestCancel();

	auto rejected = executor.submitScoped(makePacket(4), scopeA);
	ASSERT_FALSE(rejected);
	EXPECT_EQ(rejected.status().code(), vr::core::StatusCode::Cancelled);
	EXPECT_EQ(scopeA->inFlight(), 2u);

	gate->release();
	scopeA->waitForDrain();
	EXPECT_EQ(scopeA->inFlight(), 0u);

	auto a1Result = a1.value().future().get();
	auto a2Result = a2.value().future().get();
	EXPECT_FALSE(a1Result);
	EXPECT_EQ(a1Result.status().code(), vr::core::StatusCode::Cancelled);
	EXPECT_FALSE(a2Result);
	EXPECT_EQ(a2Result.status().code(), vr::core::StatusCode::Cancelled);

	auto b1Result = b1.value().future().get();
	ASSERT_TRUE(b1Result);
	EXPECT_EQ(b1Result.value(), 30);

	auto b2 = executor.submitScoped(makePacket(5), scopeB);
	ASSERT_TRUE(b2);
	auto b2Result = b2.value().future().get();
	ASSERT_TRUE(b2Result);
	EXPECT_EQ(b2Result.value(), 50);

	scopeB->waitForDrain();
	EXPECT_EQ(scopeB->inFlight(), 0u);
}

TEST(ExecutionScopeExecutorTest, TaskParallelExecutorIsolatesScopesAndKeepsExecutorWarm) {
	auto gate = std::make_shared<Gate>();
	GateGuard releaseGuard{gate};

	vr::executor::PipelineFactory<int> factory = [gate]() {
		return vr::core::Result<std::unique_ptr<vr::pipeline::IVisionPipeline<int>>>::success(
			std::make_unique<GatedValuePipeline>(gate, 1));
	};

	auto built = vr::executor::TaskParallelPipelineExecutor<int>::create(
		factory,
		vr::executor::ExecutorOptions{8},
		vr::executor::TaskParallelOptions{2, 8, false});
	ASSERT_TRUE(built);
	auto& executor = *built.value();

	auto scopeA = vr::executor::ExecutionScope::create();
	auto scopeB = vr::executor::ExecutionScope::create();

	auto a1 = executor.submitScoped(makePacket(1), scopeA);
	ASSERT_TRUE(a1);
	ASSERT_TRUE(gate->waitForEntered(1));

	auto b1 = executor.submitScoped(makePacket(3), scopeB);
	ASSERT_TRUE(b1);
	auto b1Result = b1.value().future().get();
	ASSERT_TRUE(b1Result);
	EXPECT_EQ(b1Result.value(), 30);

	scopeA->requestCancel();
	auto rejected = executor.submitScoped(makePacket(4), scopeA);
	ASSERT_FALSE(rejected);
	EXPECT_EQ(rejected.status().code(), vr::core::StatusCode::Cancelled);

	gate->release();
	scopeA->waitForDrain();
	EXPECT_EQ(scopeA->inFlight(), 0u);

	auto a1Result = a1.value().future().get();
	EXPECT_FALSE(a1Result);
	EXPECT_EQ(a1Result.status().code(), vr::core::StatusCode::Cancelled);

	auto b2 = executor.submitScoped(makePacket(6), scopeB);
	ASSERT_TRUE(b2);
	auto b2Result = b2.value().future().get();
	ASSERT_TRUE(b2Result);
	EXPECT_EQ(b2Result.value(), 60);

	scopeB->waitForDrain();
	EXPECT_EQ(scopeB->inFlight(), 0u);
}

TEST(ExecutionScopeExecutorTest, WaitForDrainWaitsUntilCompletionCallbackReturns) {
	auto callbackGate = std::make_shared<Gate>();
	GateGuard releaseGuard{callbackGate};
	std::atomic_bool callbackFinished{false};
	std::atomic_bool drainReturned{false};

	vr::executor::PipelineFactory<int> factory = []() {
		return vr::core::Result<std::unique_ptr<vr::pipeline::IVisionPipeline<int>>>::success(
			std::make_unique<GatedValuePipeline>(nullptr, -1));
	};

	auto built = vr::executor::TaskParallelPipelineExecutor<int>::create(
		factory,
		vr::executor::ExecutorOptions{4},
		vr::executor::TaskParallelOptions{1, 4, true});
	ASSERT_TRUE(built);
	auto& executor = *built.value();

	auto scope = vr::executor::ExecutionScope::create();
	auto submitted = executor.submitScoped(
		makePacket(7),
		scope,
		[&](vr::executor::TaskId, const vr::core::Result<int>& result) {
			EXPECT_TRUE(result);
			callbackGate->arriveAndWait();
			callbackFinished.store(true, std::memory_order_release);
		});
	ASSERT_TRUE(submitted);
	ASSERT_TRUE(callbackGate->waitForEntered(1));

	std::thread drainThread([&] {
		scope->waitForDrain();
		EXPECT_TRUE(callbackFinished.load(std::memory_order_acquire));
		drainReturned.store(true, std::memory_order_release);
	});

	std::this_thread::sleep_for(30ms);
	EXPECT_FALSE(drainReturned.load(std::memory_order_acquire));
	EXPECT_EQ(scope->inFlight(), 1u);

	callbackGate->release();
	drainThread.join();

	EXPECT_TRUE(drainReturned.load(std::memory_order_acquire));
	EXPECT_TRUE(callbackFinished.load(std::memory_order_acquire));
	EXPECT_EQ(scope->inFlight(), 0u);
}

TEST(ExecutionScopeExecutorTest, SupportsCustomNonPacketInputTypes) {
	vr::executor::ExecutorOptions options{};
	options.queueCapacity = 8;
	options.taskTimeout = 5000ms;

	vr::executor::SerialPipelineExecutor<int, CustomInput> serialExecutor(
		std::make_unique<CustomInputPipeline>(), options);
	auto serialScope = vr::executor::ExecutionScope::create();
	auto serialHandle = serialExecutor.submitScoped(CustomInput{6, 7}, serialScope);
	ASSERT_TRUE(serialHandle);
	auto serialResult = serialHandle.value().future().get();
	ASSERT_TRUE(serialResult);
	EXPECT_EQ(serialResult.value(), 42);
	serialScope->waitForDrain();
	EXPECT_EQ(serialScope->inFlight(), 0u);

	vr::executor::PipelineFactory<int, CustomInput> factory = []() {
		return vr::core::Result<std::unique_ptr<vr::pipeline::IVisionPipeline<int, CustomInput>>>::success(
			std::make_unique<CustomInputPipeline>());
	};
	auto built = vr::executor::TaskParallelPipelineExecutor<int, CustomInput>::create(
		factory, options, vr::executor::TaskParallelOptions{2, 8, true});
	ASSERT_TRUE(built);
	auto& parallelExecutor = *built.value();

	auto parallelScope = vr::executor::ExecutionScope::create();
	auto h1 = parallelExecutor.submit(CustomInput{3, 9});
	auto h2 = parallelExecutor.submitScoped(CustomInput{8, 4}, parallelScope);
	ASSERT_TRUE(h1);
	ASSERT_TRUE(h2);
	EXPECT_EQ(h1.value().future().get().value(), 27);
	EXPECT_EQ(h2.value().future().get().value(), 32);
	parallelScope->waitForDrain();
	EXPECT_EQ(parallelScope->inFlight(), 0u);
}

TEST(ExecutionScopeExecutorTest, GraphExecutorHonorsScopeCancellationWhileOtherScopeSucceeds) {
	auto gate = std::make_shared<Gate>();
	GateGuard releaseGuard{gate};
	std::atomic_bool observedStopRequested{false};
	std::atomic_int secondNodeRunsForCancelled{0};

	vr::graph::GraphBuilder builder;
	auto first = builder.addNode<int>("first");
	auto second = builder.addNode<int, int>("second");
	builder.bind(second, first.output());
	builder.compute(first, [gate, &observedStopRequested](const vr::graph::GraphExecutionContext& context) {
		const int value = *context.packet.payload<int>();
		if (value == 1) {
			gate->arriveAndWait();
			if (context.stopRequested()) {
				observedStopRequested.store(true, std::memory_order_release);
			}
		}
		return vr::core::Result<int>::success(value);
	});
	builder.compute(second, [&secondNodeRunsForCancelled](const vr::graph::GraphExecutionContext&, const int& value) {
		if (value == 1) {
			secondNodeRunsForCancelled.fetch_add(1, std::memory_order_relaxed);
		}
		return vr::core::Result<int>::success(value * 100);
	});

	auto definition = std::move(builder).build(second.output());
	ASSERT_TRUE(definition);

	vr::graph::GraphExecutorOptions options{};
	options.workerCount = 2;
	options.maxInFlight = 8;
	auto built = vr::graph::GraphExecutor<int>::create(std::move(definition).value(), options);
	ASSERT_TRUE(built);
	auto& executor = *built.value();

	auto scopeA = vr::executor::ExecutionScope::create();
	auto scopeB = vr::executor::ExecutionScope::create();

	auto a1 = executor.submitScoped(makePacket(1), scopeA);
	ASSERT_TRUE(a1);
	ASSERT_TRUE(gate->waitForEntered(1));

	auto b1 = executor.submitScoped(makePacket(2), scopeB);
	ASSERT_TRUE(b1);

	scopeA->requestCancel();
	auto rejected = executor.submitScoped(makePacket(3), scopeA);
	ASSERT_FALSE(rejected);
	EXPECT_EQ(rejected.status().code(), vr::core::StatusCode::Cancelled);

	gate->release();
	scopeA->waitForDrain();
	EXPECT_EQ(scopeA->inFlight(), 0u);

	auto a1Result = a1.value().future().get();
	EXPECT_FALSE(a1Result);
	EXPECT_EQ(a1Result.status().code(), vr::core::StatusCode::Cancelled);
	EXPECT_TRUE(observedStopRequested.load(std::memory_order_acquire));
	EXPECT_EQ(secondNodeRunsForCancelled.load(std::memory_order_relaxed), 0);

	auto b1Result = b1.value().future().get();
	ASSERT_TRUE(b1Result);
	EXPECT_EQ(b1Result.value(), 200);

	auto b2 = executor.submitScoped(makePacket(4), scopeB);
	ASSERT_TRUE(b2);
	auto b2Result = b2.value().future().get();
	ASSERT_TRUE(b2Result);
	EXPECT_EQ(b2Result.value(), 400);

	scopeB->waitForDrain();
	EXPECT_EQ(scopeB->inFlight(), 0u);
}

} // namespace
