#pragma once

#include "graph/nodeOutcome.hpp"

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace visionRuntime::graph {

class GraphBuilder;
template<typename> class GraphExecutor;

namespace detail {
struct GraphIdentity {};
}

template<typename T>
class OutputPort {
public:
	[[nodiscard]] std::size_t nodeIndex() const noexcept { return nodeIndex_; }

private:
	friend class GraphBuilder;
	template<typename, typename...> friend class GraphNode;

	OutputPort(std::shared_ptr<const detail::GraphIdentity> identity, std::size_t nodeIndex)
		: identity_(std::move(identity)), nodeIndex_(nodeIndex) {}

	std::shared_ptr<const detail::GraphIdentity> identity_;
	std::size_t nodeIndex_;
};

template<typename Output, typename... Inputs>
class GraphNode {
public:
	[[nodiscard]] OutputPort<Output> output() const {
		return OutputPort<Output>(identity_, nodeIndex_);
	}

	[[nodiscard]] std::size_t nodeIndex() const noexcept { return nodeIndex_; }

private:
	friend class GraphBuilder;

	GraphNode(std::shared_ptr<const detail::GraphIdentity> identity, std::size_t nodeIndex)
		: identity_(std::move(identity)), nodeIndex_(nodeIndex) {}

	std::shared_ptr<const detail::GraphIdentity> identity_;
	std::size_t nodeIndex_;
};

struct GraphNodeInfo {
	std::string name;
	// Input order and repeated producers are significant; scheduling edges are unique.
	std::vector<std::size_t> inputNodes;
	std::vector<std::size_t> controlPredecessors;
	std::vector<std::size_t> predecessors;
	std::vector<std::size_t> successors;
};

namespace detail {
using NodeComputation = std::function<core::Result<std::shared_ptr<const void>>(
	const GraphExecutionContext&, std::span<const NodeValue>)>;
using NodeCondition = std::function<bool(
	const GraphExecutionContext&, std::span<const NodeValue>)>;

struct GraphPlan {
	std::vector<GraphNodeInfo> nodes;
	std::vector<std::size_t> topologicalOrder;
	std::vector<NodeComputation> computations;
	std::vector<bool> terminalInputs;
	std::vector<NodeCondition> conditions;
	std::size_t outputNode = 0;
};
}

template<typename ResultType>
class GraphDefinition {
public:
	using OutputType = ResultType;

	[[nodiscard]] std::span<const GraphNodeInfo> nodes() const noexcept {
		return plan_->nodes;
	}

	[[nodiscard]] std::span<const std::size_t> topologicalOrder() const noexcept {
		return plan_->topologicalOrder;
	}

	[[nodiscard]] std::size_t outputNode() const noexcept { return plan_->outputNode; }
	[[nodiscard]] bool executable() const noexcept {
		for (const auto& computation : plan_->computations) {
			if (!computation) return false;
		}
		return true;
	}

private:
	friend class GraphBuilder;
	template<typename> friend class GraphExecutor;

	explicit GraphDefinition(std::shared_ptr<const detail::GraphPlan> plan)
		: plan_(std::move(plan)) {}

	std::shared_ptr<const detail::GraphPlan> plan_;
};

} // namespace visionRuntime::graph
