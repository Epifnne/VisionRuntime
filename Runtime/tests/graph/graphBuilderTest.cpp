#include "graph/graphBuilder.hpp"

#include <gtest/gtest.h>

#include <concepts>
#include <string>
#include <type_traits>

namespace {

namespace graph = visionRuntime::graph;
using visionRuntime::core::StatusCode;

template<typename Port>
concept BindsInteger = requires(graph::GraphBuilder& builder,
	const graph::GraphNode<int, int>& node, const Port& input) {
	builder.bind(node, input);
};

static_assert(BindsInteger<graph::OutputPort<int>>);
static_assert(!BindsInteger<graph::OutputPort<std::string>>);
static_assert(!std::is_default_constructible_v<graph::OutputPort<int>>);
static_assert(!std::is_copy_constructible_v<graph::GraphBuilder>);
static_assert(std::same_as<graph::GraphDefinition<int>::OutputType, int>);
static_assert(std::same_as<
	decltype(std::declval<const graph::GraphDefinition<int>&>().nodes())::element_type,
	const graph::GraphNodeInfo>);

TEST(GraphBuilderTest, BuildsImmutableTypedDiamond) {
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("input");
	auto left = builder.addNode<int, int>("left");
	auto right = builder.addNode<std::string, int>("right");
	auto output = builder.addNode<bool, int, std::string>("output");
	builder.bind(left, input.output()).bind(right, input.output());
	builder.bind(output, left.output(), right.output());

	auto result = std::move(builder).build(output.output());
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_EQ(result->nodes().size(), 4);
	EXPECT_EQ(result->outputNode(), output.nodeIndex());
	EXPECT_EQ(result->nodes()[input.nodeIndex()].successors,
		(std::vector<std::size_t>{left.nodeIndex(), right.nodeIndex()}));
	EXPECT_EQ(result->nodes()[output.nodeIndex()].inputNodes,
		(std::vector<std::size_t>{left.nodeIndex(), right.nodeIndex()}));
	EXPECT_EQ(result->topologicalOrder().size(), 4);
	auto copy = result.value();
	EXPECT_EQ(copy.nodes().data(), result->nodes().data());
}

TEST(GraphBuilderTest, PreservesInputMultiplicityButDeduplicatesSchedulingEdges) {
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("input");
	auto output = builder.addNode<int, int, int>("output");
	builder.bind(output, input.output(), input.output());
	builder.after(input, output).after(input, output);
	auto result = std::move(builder).build(output.output());
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_EQ(result->nodes()[1].inputNodes, (std::vector<std::size_t>{0, 0}));
	EXPECT_EQ(result->nodes()[1].predecessors, (std::vector<std::size_t>{0}));
	EXPECT_EQ(result->nodes()[0].successors, (std::vector<std::size_t>{1}));
}

TEST(GraphBuilderTest, ControlDependencyContributesToOutput) {
	graph::GraphBuilder builder;
	auto prerequisite = builder.addNode<int>("prerequisite");
	auto output = builder.addNode<bool>("output");
	builder.after(prerequisite, output);
	auto result = std::move(builder).build(output.output());
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_TRUE(result->nodes()[1].inputNodes.empty());
	EXPECT_EQ(result->nodes()[1].controlPredecessors, (std::vector<std::size_t>{0}));
	EXPECT_EQ(result->nodes()[1].predecessors, (std::vector<std::size_t>{0}));
}

TEST(GraphBuilderTest, OrdersForwardReferencesByDependencyNotDeclaration) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<bool, int>("output");
	auto input = builder.addNode<int>("input");
	auto middle = builder.addNode<int, int>("middle");
	builder.bind(output, middle.output()).bind(middle, input.output());
	auto result = std::move(builder).build(output.output());
	ASSERT_TRUE(result) << result.status().toString();
	const auto order = result->topologicalOrder();
	EXPECT_EQ((std::vector<std::size_t>(order.begin(), order.end())),
		(std::vector<std::size_t>{input.nodeIndex(), middle.nodeIndex(), output.nodeIndex()}));
}

TEST(GraphBuilderTest, RejectsUnboundInputs) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<int, int>("output");
	auto result = std::move(builder).build(output.output());
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), StatusCode::InvalidArgument);
	EXPECT_NE(result.status().message().find("unbound"), std::string::npos);
}

TEST(GraphBuilderTest, RejectsRebinding) {
	graph::GraphBuilder builder;
	auto input = builder.addNode<int>("input");
	auto output = builder.addNode<int, int>("output");
	builder.bind(output, input.output()).bind(output, input.output());
	auto result = std::move(builder).build(output.output());
	ASSERT_FALSE(result);
	EXPECT_NE(result.status().message().find("already been bound"), std::string::npos);
}

TEST(GraphBuilderTest, RejectsForeignInputOutputAndControlHandles) {
	graph::GraphBuilder foreign;
	auto foreignNode = foreign.addNode<int>("foreign");
	{
		graph::GraphBuilder builder;
		auto output = builder.addNode<int, int>("output");
		builder.bind(output, foreignNode.output());
		EXPECT_FALSE(std::move(builder).build(output.output()));
	}
	{
		graph::GraphBuilder builder;
		auto local = builder.addNode<int>("local");
		static_cast<void>(local);
		EXPECT_FALSE(std::move(builder).build(foreignNode.output()));
	}
	{
		graph::GraphBuilder builder;
		auto output = builder.addNode<int>("output");
		builder.after(foreignNode, output);
		EXPECT_FALSE(std::move(builder).build(output.output()));
	}
	{
		graph::GraphBuilder builder;
		auto input = builder.addNode<int>("input");
		builder.bind(foreign.addNode<int, int>("foreignOutput"), input.output());
		EXPECT_FALSE(std::move(builder).build(input.output()));
	}
}

TEST(GraphBuilderTest, RejectsEmptyAndDuplicateNames) {
	for (const std::string name : {"", " \t", "input"}) {
		graph::GraphBuilder builder;
		auto input = builder.addNode<int>("input");
		auto output = builder.addNode<int, int>(name);
		builder.bind(output, input.output());
		auto result = std::move(builder).build(output.output());
		ASSERT_FALSE(result) << name;
		EXPECT_EQ(result.status().code(), StatusCode::InvalidArgument);
	}
}

TEST(GraphBuilderTest, RejectsDataAndControlCycles) {
	{
		graph::GraphBuilder builder;
		auto a = builder.addNode<int, int>("a");
		auto b = builder.addNode<int, int>("b");
		builder.bind(a, b.output()).bind(b, a.output());
		auto result = std::move(builder).build(b.output());
		ASSERT_FALSE(result);
		EXPECT_NE(result.status().message().find("cycle"), std::string::npos);
	}
	{
		graph::GraphBuilder builder;
		auto a = builder.addNode<int>("a");
		auto b = builder.addNode<int, int>("b");
		builder.bind(b, a.output()).after(b, a);
		EXPECT_FALSE(std::move(builder).build(b.output()));
	}
	{
		graph::GraphBuilder builder;
		auto a = builder.addNode<int>("a");
		builder.after(a, a);
		EXPECT_FALSE(std::move(builder).build(a.output()));
	}
}

TEST(GraphBuilderTest, RejectsNodesUnrelatedToSelectedOutput) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<int>("output");
	auto unrelated = builder.addNode<int>("unrelated");
	static_cast<void>(unrelated);
	auto result = std::move(builder).build(output.output());
	ASSERT_FALSE(result);
	EXPECT_NE(result.status().message().find("contribute"), std::string::npos);
}

TEST(GraphBuilderTest, DefinitionOutlivesBuilderAndBuildIsSingleUse) {
	auto definition = [] {
		graph::GraphBuilder builder;
		auto output = builder.addNode<int>("output");
		return std::move(builder).build(output.output());
	}();
	ASSERT_TRUE(definition);
	EXPECT_EQ(definition->nodes()[0].name, "output");

	graph::GraphBuilder builder;
	auto output = builder.addNode<int>("output");
	ASSERT_TRUE(std::move(builder).build(output.output()));
	auto second = std::move(builder).build(output.output());
	ASSERT_FALSE(second);
	EXPECT_EQ(second.status().code(), StatusCode::InvalidState);
	EXPECT_EQ(definition->nodes()[0].name, "output");
}

TEST(GraphBuilderTest, RejectsMutationAfterBuildWithoutChangingDefinition) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<int>("output");
	auto definition = std::move(builder).build(output.output());
	ASSERT_TRUE(definition);
	auto late = builder.addNode<int>("late");
	auto second = std::move(builder).build(late.output());
	ASSERT_FALSE(second);
	EXPECT_EQ(second.status().code(), StatusCode::InvalidState);
	EXPECT_EQ(definition->nodes().size(), 1);
}

TEST(GraphBuilderTest, SealsBuilderAfterFailedBuild) {
	graph::GraphBuilder builder;
	auto output = builder.addNode<int, int>("output");
	ASSERT_FALSE(std::move(builder).build(output.output()));
	EXPECT_FALSE(std::move(builder).build(output.output()));
}

TEST(GraphBuilderTest, RejectsDuplicateComputationAndConditionOnFinalizer) {
	using Context = graph::GraphExecutionContext;
	const auto compute = [](const Context&) { return visionRuntime::core::Result<int>::success(1); };
	{
		graph::GraphBuilder builder;
		auto output = builder.addNode<int>("output");
		builder.compute(output, compute).compute(output, compute);
		EXPECT_FALSE(std::move(builder).build(output.output()));
	}
	{
		graph::GraphBuilder builder;
		auto output = builder.addNode<int>("output");
		builder.finalize(output, compute).when(output, [](const Context&) { return true; });
		EXPECT_FALSE(std::move(builder).build(output.output()));
	}
	{
		graph::GraphBuilder builder;
		auto output = builder.addNode<int>("output");
		builder.when(output, [](const Context&) { return true; }).finalize(output, compute);
		EXPECT_FALSE(std::move(builder).build(output.output()));
	}
}

} // namespace
