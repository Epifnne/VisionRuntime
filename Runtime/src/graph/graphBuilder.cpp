#include "graph/graphBuilder.hpp"
#include "logs/logger.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <queue>
#include <unordered_set>

namespace visionRuntime::graph {

GraphBuilder& GraphBuilder::setComputation(
	const std::shared_ptr<const detail::GraphIdentity>& identity, std::size_t index,
	bool terminalInputs, detail::NodeComputation computation) {
	if (!ensureOpen() || !owns(identity, index)) return *this;
	if (computations_[index]) {
		recordError("node computation has already been bound: " + nodes_[index].name);
		return *this;
	}
	if (terminalInputs && conditions_[index]) {
		recordError("finalizer cannot have a success-input condition");
		return *this;
	}
	computations_[index] = std::move(computation);
	terminalInputs_[index] = terminalInputs;
	return *this;
}

bool GraphBuilder::ensureOpen() {
	if (sealed_) {
		if (status_.isOk()) {
			status_ = core::Status::error(core::StatusCode::InvalidState,
				"graph builder has already been consumed");
		}
		return false;
	}
	return true;
}

bool GraphBuilder::owns(
	const std::shared_ptr<const detail::GraphIdentity>& identity, std::size_t index) {
	if (identity != identity_ || index >= nodes_.size()) {
		recordError("graph handles must belong to this builder");
		return false;
	}
	return true;
}

void GraphBuilder::recordError(std::string message) {
	if (status_.isOk()) {
		status_ = core::Status::error(core::StatusCode::InvalidArgument, std::move(message));
	}
}

core::Result<std::shared_ptr<const detail::GraphPlan>> GraphBuilder::buildPlan(
	const std::shared_ptr<const detail::GraphIdentity>& identity, std::size_t output) {
	using Result = core::Result<std::shared_ptr<const detail::GraphPlan>>;
	const auto failure = [&]() {
		logs::report(status_);
		return Result::failure(status_);
	};
	if (!ensureOpen()) {
		return failure();
	}
	sealed_ = true;
	if (!owns(identity, output) || !status_.isOk()) {
		return failure();
	}

	std::unordered_set<std::string> names;
	for (std::size_t i = 0; i < nodes_.size(); ++i) {
		auto& node = nodes_[i];
		if (node.name.empty() || std::all_of(node.name.begin(), node.name.end(),
			[](unsigned char value) { return std::isspace(value) != 0; })) {
			recordError("graph node name must not be empty");
			return failure();
		}
		if (!names.insert(node.name).second) {
			recordError("duplicate graph node name: " + node.name);
			return failure();
		}
		if (!bound_[i]) {
			recordError("unbound graph inputs: " + node.name);
			return failure();
		}
		node.predecessors = node.inputNodes;
		node.predecessors.insert(node.predecessors.end(),
			node.controlPredecessors.begin(), node.controlPredecessors.end());
		std::sort(node.predecessors.begin(), node.predecessors.end());
		node.predecessors.erase(std::unique(node.predecessors.begin(), node.predecessors.end()),
			node.predecessors.end());
		for (const auto predecessor : node.predecessors) {
			nodes_[predecessor].successors.push_back(i);
		}
	}

	std::vector<std::size_t> remaining;
	remaining.reserve(nodes_.size());
	std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
	for (std::size_t i = 0; i < nodes_.size(); ++i) {
		remaining.push_back(nodes_[i].predecessors.size());
		if (remaining.back() == 0) {
			ready.push(i);
		}
	}
	std::vector<std::size_t> order;
	order.reserve(nodes_.size());
	while (!ready.empty()) {
		const auto index = ready.top();
		ready.pop();
		order.push_back(index);
		for (const auto successor : nodes_[index].successors) {
			if (--remaining[successor] == 0) {
				ready.push(successor);
			}
		}
	}
	if (order.size() != nodes_.size()) {
		recordError("graph contains a dependency cycle");
		return failure();
	}

	std::vector<bool> reachable(nodes_.size(), false);
	std::vector<std::size_t> pending{output};
	reachable[output] = true;
	while (!pending.empty()) {
		const auto index = pending.back();
		pending.pop_back();
		for (const auto predecessor : nodes_[index].predecessors) {
			if (!reachable[predecessor]) {
				reachable[predecessor] = true;
				pending.push_back(predecessor);
			}
		}
	}
	if (std::find(reachable.begin(), reachable.end(), false) != reachable.end()) {
		recordError("every graph node must contribute to the selected output");
		return failure();
	}

	auto plan = std::make_shared<detail::GraphPlan>();
	plan->nodes = std::move(nodes_);
	plan->topologicalOrder = std::move(order);
	plan->computations = std::move(computations_);
	plan->terminalInputs = std::move(terminalInputs_);
	plan->conditions = std::move(conditions_);
	plan->outputNode = output;
	return Result::success(std::move(plan));
}

} // namespace visionRuntime::graph
