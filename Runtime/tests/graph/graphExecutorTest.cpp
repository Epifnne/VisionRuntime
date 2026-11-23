#include "graph/graphBuilder.hpp"
#include "graph/graphExecutor.hpp"
#include "runtime/runtimeFactory.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <latch>
#include <set>
#include <stdexcept>

namespace {
namespace vr = visionRuntime;
namespace graph = vr::graph;
using Context = graph::GraphExecutionContext;
using Executor = graph::GraphExecutor<int>;
using Handle = vr::executor::TaskHandle<int>;
using Result = vr::core::Result<int>;
using Code = vr::core::StatusCode;
using namespace std::chrono_literals;

vr::pipeline::PipelinePacket packet(int id = 1) {
	vr::pipeline::PipelinePacket result({});
	result.setPayload(id);
	return result;
}

template<typename Function>
graph::GraphDefinition<int> singleNode(Function function) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<int>("output");
	builder.compute(output, std::move(function));
	return std::move(builder).build(output.output()).value();
}

struct Gate {
	std::mutex mutex;
	std::condition_variable changed;
	std::set<int> started;
	bool open = false;
	int active = 0;
	int peak = 0;

	void enter(int id) {
		std::unique_lock lock(mutex);
		started.insert(id);
		peak = std::max(peak, ++active);
		changed.notify_all();
		if (!changed.wait_for(lock, 5s, [&] { return open; })) {
			--active;
			throw std::runtime_error("test gate timed out");
		}
		--active;
	}
	bool await(std::size_t count) {
		std::unique_lock lock(mutex);
		return changed.wait_for(lock, 5s, [&] { return started.size() >= count; });
	}
	void release() {
		std::lock_guard lock(mutex);
		open = true;
		changed.notify_all();
	}
};

struct Release {
	std::shared_ptr<Gate> gate;
	~Release() { gate->release(); }
};

TEST(GraphExecutorTest, ExecutesDiamondWithOneWorkerAndTypedValues) {
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("input");
	auto left = builder.addNode<int, int>("left");
	auto right = builder.addNode<std::string, int>("right");
	auto output = builder.addNode<int, int, std::string>("output");
	builder.bind(left, input.output()).bind(right, input.output());
	builder.bind(output, left.output(), right.output());
	builder.compute(input, [](const Context& context) {
		return Result::success(*context.packet.payload<int>());
	});
	builder.compute(left, [](const Context&, const int& value) { return Result::success(value * 2); });
	builder.compute(right, [](const Context&, const int& value) {
		return vr::core::Result<std::string>::success(std::to_string(value));
	});
	builder.compute(output, [](const Context&, const int& leftValue, const std::string& rightValue) {
		return Result::success(leftValue + std::stoi(rightValue));
	});
	auto definition = std::move(builder).build(output.output());
	ASSERT_TRUE(definition);
	auto executor = vr::runtime::RuntimeFactory::createGraphExecutor(std::move(*definition));
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet(7));
	ASSERT_TRUE(handle);
	ASSERT_EQ(handle->future().wait_for(5s), std::future_status::ready);
	EXPECT_EQ(handle->future().get().value(), 21);
	executor.value()->wait();
}

TEST(GraphExecutorTest, RejectsInvalidOptionsAndTopologyOnlyDefinitions) {
	auto definition = singleNode([](const Context&) { return Result::success(1); });
	EXPECT_FALSE(Executor::create(definition, {.workerCount = 0}));
	EXPECT_FALSE(Executor::create(definition, {.maxInFlight = 0}));
	graph::GraphExecutorOptions options;
	options.taskTimeout = 0ms;
	EXPECT_FALSE(Executor::create(definition, options));
	graph::GraphBuilder builder;
	auto root = builder.addNode<int>("root");
	auto topology = std::move(builder).build(root.output());
	ASSERT_TRUE(topology);
	EXPECT_FALSE(topology->executable());
	EXPECT_FALSE(Executor::create(*topology));
}

TEST(GraphExecutorTest, RunsIndependentBranchesConcurrentlyWithFixedBudget) {
	auto gate = std::make_shared<Gate>();
	graph::GraphBuilder builder;
	auto left = builder.addNode<int>("left");
	auto right = builder.addNode<int>("right");
	auto output = builder.addNode<int, int, int>("join");
	builder.compute(left, [gate](const Context&) { gate->enter(1); return Result::success(1); });
	builder.compute(right, [gate](const Context&) { gate->enter(2); return Result::success(2); });
	builder.bind(output, left.output(), right.output());
	builder.compute(output, [](const Context&, const int& a, const int& b) { return Result::success(a + b); });
	auto definition = std::move(builder).build(output.output());
	ASSERT_TRUE(definition);
	auto executor = Executor::create(*definition, {.workerCount = 2, .maxInFlight = 1});
	ASSERT_TRUE(executor);
	Release release{gate};
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	EXPECT_TRUE(gate->await(2));
	gate->release();
	ASSERT_EQ(handle->future().wait_for(5s), std::future_status::ready);
	EXPECT_EQ(handle->future().get().value(), 3);
	EXPECT_EQ(gate->peak, 2);
}

TEST(GraphExecutorTest, BoundsMultipleImagesAndRestoresSubmissionOrder) {
	auto gate = std::make_shared<Gate>();
	std::vector<int> delivered;
	auto definition = singleNode([gate](const Context& context) {
		const auto id = *context.packet.payload<int>();
		if (id == 1) gate->enter(id);
		return Result::success(id);
	});
	auto executor = Executor::create(definition, {.workerCount = 2, .maxInFlight = 2});
	ASSERT_TRUE(executor);
	Release release{gate};
	auto first = executor.value()->submit(packet(1), [&](auto, const Result& result) {
		delivered.push_back(result.value());
	});
	ASSERT_TRUE(first);
	ASSERT_TRUE(gate->await(1));
	auto second = executor.value()->submit(packet(2), [&](auto, const Result& result) {
		delivered.push_back(result.value());
	});
	ASSERT_TRUE(second);
	auto rejected = executor.value()->submit(packet(3));
	ASSERT_FALSE(rejected);
	EXPECT_EQ(rejected.status().code(), Code::QueueFull);
	EXPECT_EQ(second->future().wait_for(20ms), std::future_status::timeout);
	gate->release();
	executor.value()->wait();
	EXPECT_EQ(delivered, (std::vector<int>{1, 2}));
	EXPECT_FALSE(executor.value()->submit(packet()));
}

TEST(GraphExecutorTest, FinalizerSeesFailedAndSkippedInputsWithoutThrowingAwayIndependentBranch) {
	graph::GraphBuilder builder;
	auto fail = builder.addNode<int>("B");
	auto skip = builder.addNode<int, int>("dependent");
	auto independent = builder.addNode<int>("C");
	auto output = builder.addNode<int, int, int, int>("merge");
	builder.compute(fail, [](const Context&) -> Result { throw std::runtime_error("B failed"); });
	builder.bind(skip, fail.output());
	builder.compute(skip, [](const Context&, const int&) { ADD_FAILURE(); return Result::success(0); });
	builder.compute(independent, [](const Context&) { return Result::success(9); });
	builder.bind(output, fail.output(), skip.output(), independent.output());
	builder.finalize(output, [](const Context&, graph::NodeOutcome<int> b,
		graph::NodeOutcome<int> dependent, graph::NodeOutcome<int> c) {
		EXPECT_EQ(b.state(), graph::NodeState::Failed);
		EXPECT_EQ(b.status().code(), Code::Internal);
		EXPECT_EQ(b.value(), nullptr);
		EXPECT_EQ(dependent.state(), graph::NodeState::Skipped);
		EXPECT_EQ(c.state(), graph::NodeState::Succeeded);
		return Result::success(*c.value());
	});
	auto definition = std::move(builder).build(output.output());
	ASSERT_TRUE(definition);
	auto executor = Executor::create(*definition, {.workerCount = 3});
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	ASSERT_EQ(handle->future().wait_for(5s), std::future_status::ready);
	EXPECT_EQ(handle->future().get().value(), 9);
}

TEST(GraphExecutorTest, ExplicitConditionSkipsAndFinalizerStillRuns) {
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("input");
	auto conditional = builder.addNode<int, int>("optional");
	auto output = builder.addNode<int, int>("finish");
	builder.compute(input, [](const Context&) { return Result::success(0); });
	builder.bind(conditional, input.output());
	builder.when(conditional, [](const Context&, const int& value) { return value > 0; });
	builder.compute(conditional, [](const Context&, const int&) { ADD_FAILURE(); return Result::success(1); });
	builder.bind(output, conditional.output());
	builder.finalize(output, [](const Context&, graph::NodeOutcome<int> optional) {
		EXPECT_EQ(optional.state(), graph::NodeState::Skipped);
		return Result::success(8);
	});
	auto definition = std::move(builder).build(output.output());
	ASSERT_TRUE(definition);
	auto executor = Executor::create(*definition);
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	ASSERT_EQ(handle->future().wait_for(5s), std::future_status::ready);
	EXPECT_EQ(handle->future().get().value(), 8);
}

TEST(GraphExecutorTest, CancellationWaitsForRunningNodesAndSuppressesSuccessors) {
	auto gate = std::make_shared<Gate>();
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("running");
	auto output = builder.addNode<int, int>("successor");
	builder.compute(input, [gate](const Context&) { gate->enter(1); return Result::success(1); });
	builder.bind(output, input.output());
	builder.compute(output, [](const Context&, const int&) { ADD_FAILURE(); return Result::success(0); });
	auto definition = std::move(builder).build(output.output());
	auto executor = Executor::create(*definition, {.workerCount = 2});
	ASSERT_TRUE(executor);
	Release release{gate};
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	ASSERT_TRUE(gate->await(1));
	EXPECT_TRUE(handle->cancel());
	EXPECT_EQ(handle->future().wait_for(20ms), std::future_status::timeout);
	gate->release();
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().status().code(), Code::Cancelled);
}

TEST(GraphExecutorTest, ImmediateStopCompletesAllAcceptedTasksExactlyOnce) {
	auto gate = std::make_shared<Gate>();
	auto definition = singleNode([gate](const Context& context) {
		gate->enter(*context.packet.payload<int>());
		return Result::success(1);
	});
	auto executor = Executor::create(definition, {.workerCount = 1, .maxInFlight = 4});
	ASSERT_TRUE(executor);
	Release release{gate};
	std::atomic_int callbacks = 0;
	std::vector<Handle> handles;
	for (int i = 0; i < 4; ++i) {
		auto handle = executor.value()->submit(packet(i), [&](auto, const Result&) { ++callbacks; });
		ASSERT_TRUE(handle);
		handles.push_back(*handle);
	}
	ASSERT_TRUE(gate->await(1));
	executor.value()->requestStop(vr::executor::StopMode::Immediate);
	gate->release();
	executor.value()->wait();
	for (const auto& handle : handles) {
		EXPECT_EQ(handle.future().get().status().code(), Code::Cancelled);
	}
	EXPECT_EQ(callbacks, 4);
}

TEST(GraphExecutorTest, DeadlineIncludesRunningNodeAndDelivery) {
	auto gate = std::make_shared<Gate>();
	auto definition = singleNode([gate](const Context&) {
		gate->enter(1);
		return Result::success(1);
	});
	graph::GraphExecutorOptions options;
	options.taskTimeout = 30ms;
	auto executor = Executor::create(definition, options);
	ASSERT_TRUE(executor);
	Release release{gate};
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	ASSERT_TRUE(gate->await(1));
	std::this_thread::sleep_for(50ms);
	gate->release();
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().status().code(), Code::DeadlineExceeded);
}

TEST(GraphExecutorTest, ObserversAreOrderedAndExceptionsDoNotStopDelivery) {
	std::atomic_int calls = 0;
	auto definition = singleNode([](const Context&) { return Result::success(7); });
	graph::GraphExecutorOptions options;
	options.observer = [&](auto, auto timings) {
		EXPECT_EQ(timings.size(), 1);
		EXPECT_EQ(timings[0].index, 0);
		EXPECT_EQ(timings[0].state, graph::NodeState::Succeeded);
		++calls;
		throw std::runtime_error("observer");
	};
	auto executor = Executor::create(definition, options);
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet(), [](auto, const Result&) {
		throw std::runtime_error("callback");
	});
	ASSERT_TRUE(handle);
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().value(), 7);
	EXPECT_EQ(calls, 1);
}

TEST(GraphExecutorTest, CallbackCannotBlockOnOwnCapacity) {
	auto definition = singleNode([](const Context&) { return Result::success(1); });
	graph::GraphExecutorOptions options;
	options.maxInFlight = 1;
	options.queueFullPolicy = vr::executor::QueueFullPolicy::Block;
	auto executor = Executor::create(definition, options);
	ASSERT_TRUE(executor);
	std::atomic_bool rejected = false;
	auto handle = executor.value()->submit(packet(), [&](auto, const Result&) {
		auto submitted = executor.value()->submit(packet());
		rejected = !submitted && submitted.status().code() == Code::InvalidState;
		executor.value()->requestStop();
	});
	ASSERT_TRUE(handle);
	// Let callback perform its submission before shutting down admission.
	ASSERT_EQ(handle->future().wait_for(5s), std::future_status::ready);
	executor.value()->wait();
	EXPECT_TRUE(rejected);
}

TEST(GraphExecutorTest, ConcurrentSubmittersDrainAndKeepPerImageStateIsolated) {
	auto definition = singleNode([](const Context& context) {
		return Result::success(*context.packet.payload<int>());
	});
	auto executor = Executor::create(definition, {.workerCount = 4, .maxInFlight = 200});
	ASSERT_TRUE(executor);
	std::mutex mutex;
	std::vector<std::pair<int, Handle>> handles;
	std::vector<std::thread> submitters;
	for (int t = 0; t < 4; ++t) {
		submitters.emplace_back([&, t] {
			for (int i = 0; i < 40; ++i) {
				const auto id = t * 40 + i;
				auto handle = executor.value()->submit(packet(id));
				EXPECT_TRUE(handle);
				if (handle) {
					std::lock_guard lock(mutex);
					handles.emplace_back(id, *handle);
				}
			}
		});
	}
	for (auto& thread : submitters) thread.join();
	executor.value()->wait();
	ASSERT_EQ(handles.size(), 160);
	for (const auto& [id, handle] : handles) EXPECT_EQ(handle.future().get().value(), id);
}

TEST(GraphExecutorTest, ReleasesIntermediateAfterLastConsumerBeforeGraphFinishes) {
	std::weak_ptr<int> lease;
	graph::GraphBuilder builder;
	auto source = builder.addNode<std::shared_ptr<int>>("source");
	auto consumed = builder.addNode<int, std::shared_ptr<int>>("consume");
	auto output = builder.addNode<int, int>("output");
	builder.compute(source, [&lease](const Context&) {
		auto owner = std::make_shared<int>(42);
		lease = owner;
		return vr::core::Result<std::shared_ptr<int>>::success(owner);
	});
	builder.bind(consumed, source.output()).compute(consumed,
		[](const Context&, const std::shared_ptr<int>& owner) { return Result::success(*owner); });
	builder.bind(output, consumed.output()).compute(output,
		[&lease](const Context&, const int& value) {
			EXPECT_TRUE(lease.expired());
			return Result::success(value);
		});
	auto definition = std::move(builder).build(output.output());
	auto executor = Executor::create(*definition);
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().value(), 42);
}

TEST(GraphExecutorTest, BlocksExternalAdmissionUntilCallbackReleasesInFlightSlot) {
	auto gate = std::make_shared<Gate>();
	auto definition = singleNode([](const Context&) { return Result::success(1); });
	auto executor = Executor::create(definition, {.workerCount = 1, .maxInFlight = 1,
		.queueFullPolicy = vr::executor::QueueFullPolicy::Block});
	ASSERT_TRUE(executor);
	Release release{gate};
	auto first = executor.value()->submit(packet(), [gate](auto, const Result&) { gate->enter(1); });
	ASSERT_TRUE(first);
	ASSERT_TRUE(gate->await(1));
	auto next = std::async(std::launch::async, [&] { return executor.value()->submit(packet()); });
	EXPECT_EQ(next.wait_for(20ms), std::future_status::timeout);
	gate->release();
	ASSERT_EQ(next.wait_for(5s), std::future_status::ready);
	auto second = next.get();
	ASSERT_TRUE(second);
	executor.value()->wait();
	EXPECT_EQ(second->future().get().value(), 1);
}

TEST(GraphExecutorTest, FailedControlDependencySkipsNormalNodeButAllowsFinalizer) {
	graph::GraphBuilder builder;
	auto control = builder.addNode<int>("control");
	auto normal = builder.addNode<int>("normal");
	auto output = builder.addNode<int, int>("output");
	builder.compute(control, [](const Context&) {
		return Result::failure(vr::core::Status::error(Code::DataLoss, "control failed"));
	});
	builder.after(control, normal);
	builder.compute(normal, [](const Context&) { ADD_FAILURE(); return Result::success(0); });
	builder.bind(output, normal.output()).finalize(output,
		[](const Context&, graph::NodeOutcome<int> result) {
			EXPECT_EQ(result.state(), graph::NodeState::Skipped);
			EXPECT_EQ(result.status().code(), Code::DataLoss);
			return Result::success(1);
		});
	auto definition = std::move(builder).build(output.output());
	auto executor = Executor::create(*definition);
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().value(), 1);
}

TEST(GraphExecutorTest, ReportsUnknownNodeExceptionsAndDoesNotLoseTask) {
	auto definition = singleNode([](const Context&) -> Result { throw 7; });
	auto executor = Executor::create(definition);
	ASSERT_TRUE(executor);
	auto handle = executor.value()->submit(packet());
	ASSERT_TRUE(handle);
	executor.value()->wait();
	EXPECT_EQ(handle->future().get().status().code(), Code::Internal);
}

} // namespace
