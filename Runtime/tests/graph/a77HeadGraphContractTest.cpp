#include "graph/graphBuilder.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string_view>

namespace {

namespace graph = visionRuntime::graph;

// Topology markers only: no A77 algorithms or result-equivalence claims.
struct GrayImage {};
struct Geometry {};
struct Terminals {};
struct Features {};
struct Candidates {};
struct Evidence {};
struct Decision {};

auto buildHeadTopology() {
	graph::GraphBuilder builder;
	auto gray = builder.addNode<GrayImage>("head.gray_input");
	auto localization = builder.addNode<Geometry, GrayImage>("head.localization");
	auto terminals = builder.addNode<Terminals, Geometry>("head.terminals");
	auto rim = builder.addNode<Evidence, Terminals>("head.B.rim_paths");
	auto attachment = builder.addNode<Evidence, Terminals, Evidence>("head.B.attachment_graph");
	auto features = builder.addNode<Features, GrayImage, Terminals>("head.C.features");
	auto sidewall = builder.addNode<Evidence, Features>("head.C.sidewall_filament");
	auto terminalRaw = builder.addNode<Candidates, Features, Terminals>("head.C.terminal_raw");
	auto terminalCommit = builder.addNode<Evidence, Candidates, Evidence>("head.C.terminal_commit");
	auto junctionRaw = builder.addNode<Candidates, GrayImage, Terminals>("head.C.junction_raw");
	auto junctionCommit = builder.addNode<Evidence, Candidates, Evidence>("head.C.junction_commit");
	auto merge = builder.addNode<Evidence, Evidence, Evidence>("head.branch_merge");
	auto decision = builder.addNode<Decision, Evidence>("head.decision");

	builder.bind(localization, gray.output()).bind(terminals, localization.output());
	builder.bind(rim, terminals.output());
	builder.bind(attachment, terminals.output(), rim.output());
	builder.bind(features, gray.output(), terminals.output());
	builder.bind(sidewall, features.output());
	builder.bind(terminalRaw, features.output(), terminals.output());
	builder.bind(terminalCommit, terminalRaw.output(), sidewall.output());
	builder.bind(junctionRaw, gray.output(), terminals.output());
	builder.bind(junctionCommit, junctionRaw.output(), terminalCommit.output());
	builder.bind(merge, attachment.output(), junctionCommit.output());
	builder.bind(decision, merge.output());
	return std::move(builder).build(decision.output());
}

bool hasPath(const graph::GraphDefinition<Decision>& definition,
	std::string_view from, std::string_view to) {
	const auto nodes = definition.nodes();
	const auto start = std::find_if(nodes.begin(), nodes.end(),
		[&](const auto& node) { return node.name == from; });
	const auto end = std::find_if(nodes.begin(), nodes.end(),
		[&](const auto& node) { return node.name == to; });
	if (start == nodes.end() || end == nodes.end()) {
		ADD_FAILURE() << "missing topology node: " << from << " or " << to;
		return false;
	}
	const auto target = static_cast<std::size_t>(end - nodes.begin());
	std::vector<std::size_t> pending{static_cast<std::size_t>(start - nodes.begin())};
	std::vector<bool> visited(nodes.size(), false);
	while (!pending.empty()) {
		const auto index = pending.back();
		pending.pop_back();
		if (index == target) {
			return true;
		}
		if (!visited[index]) {
			visited[index] = true;
			pending.insert(pending.end(),
				nodes[index].successors.begin(), nodes[index].successors.end());
		}
	}
	return false;
}

TEST(A77HeadGraphContractTest, PreservesSharedPrefixAndIndependentBranches) {
	auto result = buildHeadTopology();
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_EQ(result->nodes().size(), 13);
	EXPECT_EQ(result->nodes()[result->outputNode()].name, "head.decision");
	EXPECT_TRUE(hasPath(*result, "head.gray_input", "head.terminals"));
	EXPECT_TRUE(hasPath(*result, "head.terminals", "head.B.rim_paths"));
	EXPECT_TRUE(hasPath(*result, "head.terminals", "head.C.features"));
	EXPECT_TRUE(hasPath(*result, "head.B.rim_paths", "head.B.attachment_graph"));
	EXPECT_FALSE(hasPath(*result, "head.B.attachment_graph", "head.C.features"));
	EXPECT_FALSE(hasPath(*result, "head.C.features", "head.B.rim_paths"));
}

TEST(A77HeadGraphContractTest, AllowsRawSpeculationButOrdersCanonicalCommits) {
	auto result = buildHeadTopology();
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_TRUE(hasPath(*result, "head.C.features", "head.C.terminal_raw"));
	EXPECT_FALSE(hasPath(*result, "head.C.sidewall_filament", "head.C.terminal_raw"));
	EXPECT_FALSE(hasPath(*result, "head.C.features", "head.C.junction_raw"));
	EXPECT_TRUE(hasPath(*result, "head.C.sidewall_filament", "head.C.terminal_commit"));
	EXPECT_TRUE(hasPath(*result, "head.C.terminal_commit", "head.C.junction_commit"));
	EXPECT_TRUE(hasPath(*result, "head.C.terminal_raw", "head.C.terminal_commit"));
	EXPECT_TRUE(hasPath(*result, "head.C.junction_raw", "head.C.junction_commit"));
}

TEST(A77HeadGraphContractTest, JoinsBothBranchesBeforeDecision) {
	auto result = buildHeadTopology();
	ASSERT_TRUE(result) << result.status().toString();
	EXPECT_TRUE(hasPath(*result, "head.B.attachment_graph", "head.branch_merge"));
	EXPECT_TRUE(hasPath(*result, "head.C.junction_commit", "head.branch_merge"));
	EXPECT_TRUE(hasPath(*result, "head.branch_merge", "head.decision"));
	for (const auto& node : result->nodes()) {
		EXPECT_TRUE(hasPath(*result, node.name, "head.decision"));
	}
}

} // namespace
