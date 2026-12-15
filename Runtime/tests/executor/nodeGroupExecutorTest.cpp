#include "core/tensorBuffer.hpp"
#include "executor/executionScope.hpp"
#include "executor/executorRegistry.hpp"
#include "executor/nodeGroupExecutor.hpp"
#include "executor/serialPipelineExecutor.hpp"
#include "executor/taskParallelPipelineExecutor.hpp"
#include "pipeline/partPipeline.hpp"
#include "vision/frame.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace vr = visionRuntime;
using namespace std::chrono_literals;

using SharedPacket = std::shared_ptr<const vr::pipeline::PipelinePacket>;

enum class TestItem {
	Rim,
	Surface,
	Extra
};

using TestContribution = vr::pipeline::DetectionContribution<TestItem, int>;
using TestContributions = std::vector<TestContribution>;

struct Loc {
	int frameValue = 0;
	int centerX = 0;
};

struct BranchInput {
	Loc loc;
	int factor = 1;
};

vr::pipeline::PipelinePacket makePacket(int value) {
	vr::pipeline::PipelinePacket packet(vr::vision::Frame{});
	packet.setPayload(value);
	return packet;
}

vr::pipeline::PipelinePacket makeTrackedPacket(
	int value,
	std::shared_ptr<std::atomic_bool> released) {
	auto* raw = new std::byte[16]{};
	auto bufferResult = vr::core::TensorBuffer::takeOwnership(
		raw,
		16,
		[released = std::move(released)](void* ptr) {
			delete[] static_cast<std::byte*>(ptr);
			released->store(true, std::memory_order_release);
		});
	EXPECT_TRUE(bufferResult);
	auto frameResult = vr::vision::Frame::create(
		std::move(bufferResult).value(),
		4,
		4,
		vr::vision::PixelFormat::Gray8);
	EXPECT_TRUE(frameResult);
	vr::pipeline::PipelinePacket packet(std::move(frameResult).value());
	packet.setPayload(value);
	return packet;
}

template<typename ResultType, typename InputType, typename Fn>
class LambdaPipeline final : public vr::pipeline::IVisionPipeline<ResultType, InputType> {
public:
	explicit LambdaPipeline(Fn fn) : fn_(std::move(fn)) {}

	vr::core::Result<ResultType> run(InputType input) override {
		return fn_(std::move(input));
	}

private:
	Fn fn_;
};

template<typename ResultType, typename InputType, typename Fn>
std::unique_ptr<vr::pipeline::IVisionPipeline<ResultType, InputType>> makeLambdaPipeline(Fn fn) {
	return std::make_unique<LambdaPipeline<ResultType, InputType, Fn>>(std::move(fn));
}

struct Rendezvous {
	explicit Rendezvous(int expected) : expected_(expected) {}

	bool arrive() {
		std::unique_lock lock(mutex_);
		++arrived_;
		changed_.notify_all();
		return changed_.wait_for(lock, 5s, [this] { return arrived_ >= expected_; });
	}

private:
	int expected_;
	int arrived_ = 0;
	std::mutex mutex_;
	std::condition_variable changed_;
};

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

TEST(NodeGroupExecutorTest, MultiExecutorDiamondDagRunsBranchesConcurrently) {
	auto rendezvous = std::make_shared<Rendezvous>(2);
	std::atomic_bool bothConcurrent{true};

	auto locExec = std::make_shared<vr::executor::SerialPipelineExecutor<Loc, SharedPacket>>(
		makeLambdaPipeline<Loc, SharedPacket>([](SharedPacket packet) {
			const int value = *packet->payload<int>();
			return vr::core::Result<Loc>::success(Loc{value, value * 10});
		}),
		vr::executor::ExecutorOptions{8});

	auto rimExecResult = vr::executor::TaskParallelPipelineExecutor<TestContributions, BranchInput>::create(
		[rendezvous, &bothConcurrent]() {
			return vr::core::Result<std::unique_ptr<
				vr::pipeline::IVisionPipeline<TestContributions, BranchInput>>>::success(
				makeLambdaPipeline<TestContributions, BranchInput>(
					[rendezvous, &bothConcurrent](BranchInput input) {
						if (!rendezvous->arrive()) {
							bothConcurrent.store(false, std::memory_order_release);
						}
						return vr::core::Result<TestContributions>::success(TestContributions{
							{TestItem::Rim, vr::core::Result<int>::success(input.loc.centerX + input.factor)}
						});
					}));
		},
		vr::executor::ExecutorOptions{8},
		vr::executor::TaskParallelOptions{2, 8, false});
	ASSERT_TRUE(rimExecResult);
	std::shared_ptr<vr::executor::IPipelineExecutor<TestContributions, BranchInput>> rimExec =
		std::move(rimExecResult).value();

	auto surfaceExecResult = vr::executor::TaskParallelPipelineExecutor<TestContributions, BranchInput>::create(
		[rendezvous, &bothConcurrent]() {
			return vr::core::Result<std::unique_ptr<
				vr::pipeline::IVisionPipeline<TestContributions, BranchInput>>>::success(
				makeLambdaPipeline<TestContributions, BranchInput>(
					[rendezvous, &bothConcurrent](BranchInput input) {
						if (!rendezvous->arrive()) {
							bothConcurrent.store(false, std::memory_order_release);
						}
						return vr::core::Result<TestContributions>::success(TestContributions{
							{TestItem::Surface, vr::core::Result<int>::success(input.loc.frameValue * input.factor)}
						});
					}));
		},
		vr::executor::ExecutorOptions{8},
		vr::executor::TaskParallelOptions{2, 8, false});
	ASSERT_TRUE(surfaceExecResult);
	std::shared_ptr<vr::executor::IPipelineExecutor<TestContributions, BranchInput>> surfaceExec =
		std::move(surfaceExecResult).value();

	vr::executor::ExecutorRegistry registry;
	ASSERT_TRUE(registry.registerExecutor("exec.loc",
		std::static_pointer_cast<vr::executor::IPipelineExecutor<Loc, SharedPacket>>(locExec)));
	ASSERT_TRUE(registry.registerExecutor("exec.rim", rimExec));
	ASSERT_TRUE(registry.registerExecutor("exec.surface", surfaceExec));

	vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
	auto loc = builder.addGroup<Loc>("localization", "exec.loc");
	auto rim = builder.addContributionGroup<Loc>("rim_branch", "exec.rim", {TestItem::Rim});
	auto surface = builder.addContributionGroup<Loc>("ai_surface", "exec.surface", {TestItem::Surface});

	builder.bind(rim, loc.output());
	builder.bind(surface, loc.output());
	builder.dispatchToRegistry(loc);
	builder.dispatchToRegistry<BranchInput>(rim,
		[](const vr::pipeline::GroupExecutionContext&, const Loc& l) {
			return vr::core::Result<BranchInput>::success(BranchInput{l, 3});
		});
	builder.dispatchToRegistry<BranchInput>(surface,
		[](const vr::pipeline::GroupExecutionContext&, const Loc& l) {
			return vr::core::Result<BranchInput>::success(BranchInput{l, 5});
		});

	auto spec = std::move(builder).build({TestItem::Rim, TestItem::Surface});
	ASSERT_TRUE(spec) << spec.status().toString();

	auto executorResult = vr::executor::NodeGroupExecutor<TestItem, int>::create(
		std::move(spec).value(), &registry);
	ASSERT_TRUE(executorResult) << executorResult.status().toString();
	auto executor = std::move(executorResult).value();

	auto handle = executor->submit(makePacket(7));
	ASSERT_TRUE(handle);
	const auto result = handle.value().future().get();
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_TRUE(bothConcurrent.load(std::memory_order_acquire));
	EXPECT_TRUE(result.value().allGroupsSucceeded());
	ASSERT_EQ(result.value().groups.size(), 3u);
	ASSERT_EQ(result.value().contributions.size(), 2u);

	int rimValue = 0;
	int surfaceValue = 0;
	for (const auto& contrib : result.value().contributions) {
		ASSERT_TRUE(contrib.value);
		if (contrib.itemId == TestItem::Rim) {
			rimValue = contrib.value.value();
		} else if (contrib.itemId == TestItem::Surface) {
			surfaceValue = contrib.value.value();
		}
	}
	EXPECT_EQ(rimValue, 73);
	EXPECT_EQ(surfaceValue, 35);

	executor->wait();
	registry.stopAll();
	registry.waitAll();
}

TEST(NodeGroupExecutorTest, FaultIsolationSkipsDownstreamAndPreservesSiblingContributions) {
	auto locExec = std::make_shared<vr::executor::SerialPipelineExecutor<Loc, SharedPacket>>(
		makeLambdaPipeline<Loc, SharedPacket>([](SharedPacket packet) {
			const int value = *packet->payload<int>();
			return vr::core::Result<Loc>::success(Loc{value, value});
		}));
	auto failExec = std::make_shared<vr::executor::SerialPipelineExecutor<int, Loc>>(
		makeLambdaPipeline<int, Loc>([](Loc) {
			return vr::core::Result<int>::failure(
				vr::core::Status::error(vr::core::StatusCode::BackendError, "branch 1 failed"));
		}));
	std::atomic_bool downstreamRan{false};
	auto downstreamExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, int>>(
		makeLambdaPipeline<TestContributions, int>([&downstreamRan](int) {
			downstreamRan.store(true, std::memory_order_release);
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Rim, vr::core::Result<int>::success(1)}
			});
		}));
	auto siblingExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, Loc>>(
		makeLambdaPipeline<TestContributions, Loc>([](Loc loc) {
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Surface, vr::core::Result<int>::success(loc.frameValue * 2)}
			});
		}));

	vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
	auto loc = builder.addGroup<Loc>("loc", "exec.loc");
	auto branch1 = builder.addGroup<int, Loc>("branch1", "exec.b1");
	auto branch1Down = builder.addContributionGroup<int>("branch1_down", "exec.b1d", {TestItem::Rim});
	auto branch2 = builder.addContributionGroup<Loc>("branch2", "exec.b2", {TestItem::Surface});

	builder.bind(branch1, loc.output());
	builder.bind(branch1Down, branch1.output());
	builder.bind(branch2, loc.output());

	builder.dispatchToExecutor(loc,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<Loc, SharedPacket>>(locExec));
	builder.dispatchToExecutor(branch1,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<int, Loc>>(failExec),
		[](const vr::pipeline::GroupExecutionContext&, const Loc& l) {
			return vr::core::Result<Loc>::success(l);
		});
	builder.dispatchToExecutor(branch1Down,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<TestContributions, int>>(downstreamExec),
		[](const vr::pipeline::GroupExecutionContext&, const int& v) {
			return vr::core::Result<int>::success(v);
		});
	builder.dispatchToExecutor(branch2,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<TestContributions, Loc>>(siblingExec),
		[](const vr::pipeline::GroupExecutionContext&, const Loc& l) {
			return vr::core::Result<Loc>::success(l);
		});

	auto spec = std::move(builder).build({TestItem::Rim, TestItem::Surface});
	ASSERT_TRUE(spec);

	auto executor = vr::executor::NodeGroupExecutor<TestItem, int>::create(std::move(spec).value());
	ASSERT_TRUE(executor);

	auto handle = executor.value()->submit(makePacket(9));
	ASSERT_TRUE(handle);
	const auto result = handle.value().future().get();
	ASSERT_TRUE(result);
	EXPECT_FALSE(downstreamRan.load(std::memory_order_acquire));
	EXPECT_FALSE(result.value().allGroupsSucceeded());

	ASSERT_EQ(result.value().contributions.size(), 1u);
	EXPECT_EQ(result.value().contributions[0].itemId, TestItem::Surface);
	ASSERT_TRUE(result.value().contributions[0].value);
	EXPECT_EQ(result.value().contributions[0].value.value(), 18);

	auto findRecord = [&](std::string_view name) -> const vr::pipeline::GroupExecutionRecord* {
		for (const auto& record : result.value().groups) {
			if (record.groupName == name) {
				return &record;
			}
		}
		return nullptr;
	};
	ASSERT_NE(findRecord("loc"), nullptr);
	EXPECT_EQ(findRecord("loc")->state, vr::pipeline::GroupState::Succeeded);
	ASSERT_NE(findRecord("branch1"), nullptr);
	EXPECT_EQ(findRecord("branch1")->state, vr::pipeline::GroupState::Failed);
	EXPECT_EQ(findRecord("branch1")->status.code(), vr::core::StatusCode::BackendError);
	ASSERT_NE(findRecord("branch1_down"), nullptr);
	EXPECT_EQ(findRecord("branch1_down")->state, vr::pipeline::GroupState::Skipped);
	EXPECT_EQ(findRecord("branch1_down")->status.code(), vr::core::StatusCode::BackendError);
	ASSERT_NE(findRecord("branch2"), nullptr);
	EXPECT_EQ(findRecord("branch2")->state, vr::pipeline::GroupState::Succeeded);
}

TEST(NodeGroupExecutorTest, ContributionMismatchMarksGroupFailed) {
	auto badExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, SharedPacket>>(
		makeLambdaPipeline<TestContributions, SharedPacket>([](SharedPacket) {
			// Returns Surface instead of declared Rim.
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Surface, vr::core::Result<int>::success(1)}
			});
		}));

	vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
	auto g = builder.addContributionGroup("rim", "exec.rim", {TestItem::Rim});
	builder.dispatchToExecutor(g,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<TestContributions, SharedPacket>>(badExec));
	auto spec = std::move(builder).build({TestItem::Rim});
	ASSERT_TRUE(spec);

	auto executor = vr::executor::NodeGroupExecutor<TestItem, int>::create(std::move(spec).value());
	ASSERT_TRUE(executor);

	auto handle = executor.value()->submit(makePacket(1));
	ASSERT_TRUE(handle);
	const auto result = handle.value().future().get();
	ASSERT_TRUE(result);
	EXPECT_FALSE(result.value().allGroupsSucceeded());
	EXPECT_TRUE(result.value().contributions.empty());
	ASSERT_EQ(result.value().groups.size(), 1u);
	EXPECT_EQ(result.value().groups[0].state, vr::pipeline::GroupState::Failed);
	EXPECT_EQ(result.value().groups[0].status.code(), vr::core::StatusCode::InvalidArgument);
}

TEST(NodeGroupExecutorTest, BuilderAndRegistryValidationRejectInvalidConfigurations) {
	auto dummyExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, SharedPacket>>(
		makeLambdaPipeline<TestContributions, SharedPacket>([](SharedPacket) {
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Rim, vr::core::Result<int>::success(1)}
			});
		}));
	auto execPtr = std::static_pointer_cast<
		vr::executor::IPipelineExecutor<TestContributions, SharedPacket>>(dummyExec);

	// 1. Cycle detection via control edge.
	{
		vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
		auto a = builder.addContributionGroup("a", "k1", {TestItem::Rim});
		auto b = builder.addContributionGroup("b", "k2", {TestItem::Surface});
		builder.after(a, b);
		builder.after(b, a);
		builder.dispatchToExecutor(a, execPtr);
		builder.dispatchToExecutor(b, execPtr);
		auto spec = std::move(builder).build({TestItem::Rim, TestItem::Surface});
		ASSERT_FALSE(spec);
		EXPECT_EQ(spec.status().code(), vr::core::StatusCode::InvalidArgument);
	}

	// 2. Duplicate ownedItems across contribution groups.
	{
		vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
		auto a = builder.addContributionGroup("a", "k1", {TestItem::Rim});
		auto b = builder.addContributionGroup("b", "k2", {TestItem::Rim});
		builder.dispatchToExecutor(a, execPtr);
		builder.dispatchToExecutor(b, execPtr);
		auto spec = std::move(builder).build({TestItem::Rim});
		ASSERT_FALSE(spec);
		EXPECT_EQ(spec.status().code(), vr::core::StatusCode::InvalidArgument);
	}

	// 3. Missing requiredItems coverage.
	{
		vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
		auto a = builder.addContributionGroup("a", "k1", {TestItem::Rim});
		builder.dispatchToExecutor(a, execPtr);
		auto spec = std::move(builder).build({TestItem::Rim, TestItem::Surface});
		ASSERT_FALSE(spec);
		EXPECT_EQ(spec.status().code(), vr::core::StatusCode::InvalidArgument);
	}

	// 4. ExecutorRegistry type mismatch, not found, duplicate key, and activeGroups dependency validation.
	{
		vr::executor::ExecutorRegistry registry;
		ASSERT_TRUE(registry.registerExecutor("exec.rim", execPtr));
		EXPECT_TRUE(registry.contains("exec.rim"));
		EXPECT_EQ(registry.registerExecutor("exec.rim", execPtr).status().code(),
			vr::core::StatusCode::AlreadyExists);

		auto wrongType = registry.find<Loc, SharedPacket>("exec.rim");
		ASSERT_FALSE(wrongType);
		EXPECT_EQ(wrongType.status().code(), vr::core::StatusCode::InvalidArgument);

		auto missing = registry.find<TestContributions, SharedPacket>("exec.missing");
		ASSERT_FALSE(missing);
		EXPECT_EQ(missing.status().code(), vr::core::StatusCode::NotFound);

		vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
		auto root = builder.addGroup<Loc>("root", "exec.rim");
		auto child = builder.addContributionGroup<Loc>("child", "exec.rim", {TestItem::Rim});
		builder.bind(child, root.output());
		builder.dispatchToRegistry(root);
		builder.dispatchToRegistry<SharedPacket>(child,
			[](const vr::pipeline::GroupExecutionContext& ctx, const Loc&) {
				return vr::core::Result<SharedPacket>::success(ctx.packet);
			});
		auto spec = std::move(builder).build({TestItem::Rim});
		ASSERT_TRUE(spec);

		// Active group depends on inactive upstream -> rejected.
		auto badFilter = spec.value().withActiveGroups({"child"});
		ASSERT_FALSE(badFilter);
		EXPECT_EQ(badFilter.status().code(), vr::core::StatusCode::InvalidArgument);

		// Registry type mismatch detected at NodeGroupExecutor::create time.
		auto badCreate = vr::executor::NodeGroupExecutor<TestItem, int>::create(
			std::move(spec).value(), &registry);
		ASSERT_FALSE(badCreate);
		EXPECT_EQ(badCreate.status().code(), vr::core::StatusCode::InvalidArgument);
	}
}

TEST(NodeGroupExecutorTest, ExecutionScopeIsolationCancelsAndDrainsScopeAWhileScopeBCompletes) {
	auto gate = std::make_shared<Gate>();
	GateGuard guard{gate};

	auto sharedExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, SharedPacket>>(
		makeLambdaPipeline<TestContributions, SharedPacket>([gate](SharedPacket packet) {
			const int value = *packet->payload<int>();
			if (value == 1) {
				gate->arriveAndWait();
			}
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Rim, vr::core::Result<int>::success(value * 10)}
			});
		}),
		vr::executor::ExecutorOptions{8});

	vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
	auto g = builder.addContributionGroup("rim", "exec.shared", {TestItem::Rim});
	builder.dispatchToExecutor(g,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<TestContributions, SharedPacket>>(sharedExec));
	auto spec = std::move(builder).build({TestItem::Rim});
	ASSERT_TRUE(spec);

	auto executor = vr::executor::NodeGroupExecutor<TestItem, int>::create(std::move(spec).value());
	ASSERT_TRUE(executor);

	auto scopeA = vr::executor::ExecutionScope::create();
	auto scopeB = vr::executor::ExecutionScope::create();

	auto a1 = executor.value()->submitScoped(makePacket(1), scopeA);
	ASSERT_TRUE(a1);
	ASSERT_TRUE(gate->waitForEntered(1));

	auto a2 = executor.value()->submitScoped(makePacket(2), scopeA);
	auto b1 = executor.value()->submitScoped(makePacket(3), scopeB);
	ASSERT_TRUE(a2);
	ASSERT_TRUE(b1);

	scopeA->requestCancel();
	auto rejected = executor.value()->submitScoped(makePacket(4), scopeA);
	ASSERT_FALSE(rejected);
	EXPECT_EQ(rejected.status().code(), vr::core::StatusCode::Cancelled);

	gate->release();
	scopeA->waitForDrain();
	EXPECT_EQ(scopeA->inFlight(), 0u);

	const auto resA1 = a1.value().future().get();
	const auto resA2 = a2.value().future().get();
	const auto resB1 = b1.value().future().get();
	EXPECT_FALSE(resA1);
	EXPECT_EQ(resA1.status().code(), vr::core::StatusCode::Cancelled);
	EXPECT_FALSE(resA2);
	EXPECT_EQ(resA2.status().code(), vr::core::StatusCode::Cancelled);

	ASSERT_TRUE(resB1) << resB1.status().toString();
	EXPECT_TRUE(resB1.value().allGroupsSucceeded());
	ASSERT_EQ(resB1.value().contributions.size(), 1u);
	ASSERT_TRUE(resB1.value().contributions[0].value);
	EXPECT_EQ(resB1.value().contributions[0].value.value(), 30);

	scopeB->waitForDrain();
	EXPECT_EQ(scopeB->inFlight(), 0u);
}

TEST(NodeGroupExecutorTest, FrameBufferLeaseIsReleasedBeforeResultDelivery) {
	auto locExec = std::make_shared<vr::executor::SerialPipelineExecutor<Loc, SharedPacket>>(
		makeLambdaPipeline<Loc, SharedPacket>([](SharedPacket packet) {
			const int value = *packet->payload<int>();
			return vr::core::Result<Loc>::success(Loc{value, value + 1});
		}));
	auto contribExec = std::make_shared<vr::executor::SerialPipelineExecutor<TestContributions, Loc>>(
		makeLambdaPipeline<TestContributions, Loc>([](Loc loc) {
			return vr::core::Result<TestContributions>::success(TestContributions{
				{TestItem::Rim, vr::core::Result<int>::success(loc.centerX)}
			});
		}));

	vr::pipeline::PartPipelineBuilder<TestItem, int> builder;
	auto loc = builder.addGroup<Loc>("loc", "exec.loc");
	auto rim = builder.addContributionGroup<Loc>("rim", "exec.rim", {TestItem::Rim});
	builder.bind(rim, loc.output());
	builder.dispatchToExecutor(loc,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<Loc, SharedPacket>>(locExec));
	builder.dispatchToExecutor(rim,
		std::static_pointer_cast<vr::executor::IPipelineExecutor<TestContributions, Loc>>(contribExec),
		[](const vr::pipeline::GroupExecutionContext&, const Loc& l) {
			return vr::core::Result<Loc>::success(l);
		});

	auto spec = std::move(builder).build({TestItem::Rim});
	ASSERT_TRUE(spec);

	auto executor = vr::executor::NodeGroupExecutor<TestItem, int>::create(std::move(spec).value());
	ASSERT_TRUE(executor);

	auto released = std::make_shared<std::atomic_bool>(false);
	std::atomic_bool releasedAtCallback{false};

	auto handle = executor.value()->submit(
		makeTrackedPacket(41, released),
		[&](vr::executor::TaskId, const vr::core::Result<vr::pipeline::PartFrameResult<TestItem, int>>&) {
			releasedAtCallback.store(released->load(std::memory_order_acquire),
				std::memory_order_release);
		});
	ASSERT_TRUE(handle);
	const auto result = handle.value().future().get();
	ASSERT_TRUE(result);
	EXPECT_TRUE(result.value().allGroupsSucceeded());
	EXPECT_TRUE(released->load(std::memory_order_acquire));
	EXPECT_TRUE(releasedAtCallback.load(std::memory_order_acquire));
}

} // namespace
