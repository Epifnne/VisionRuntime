#pragma once

#include "core/result.hpp"
#include "graph/graphDefinition.hpp"

#include <limits>
#include <type_traits>

namespace visionRuntime::graph {

class GraphBuilder {
public:
	GraphBuilder() = default;
	GraphBuilder(const GraphBuilder&) = delete;
	GraphBuilder& operator=(const GraphBuilder&) = delete;

	template<typename Output, typename... Inputs>
		requires (std::is_object_v<Output> && (std::is_object_v<Inputs> && ...))
	[[nodiscard]] GraphNode<Output, Inputs...> addNode(std::string name) {
		const auto index = nodes_.size();
		if (ensureOpen()) {
			GraphNodeInfo node;
			node.name = std::move(name);
			node.inputNodes.resize(sizeof...(Inputs), kUnboundInput);
			nodes_.push_back(std::move(node));
			bound_.push_back(sizeof...(Inputs) == 0);
			computations_.emplace_back();
			terminalInputs_.push_back(false);
			conditions_.emplace_back();
		}
		return GraphNode<Output, Inputs...>(identity_, index);
	}

	template<typename Output, typename... Inputs, typename Function>
		requires std::is_copy_constructible_v<Function> &&
			std::is_invocable_r_v<core::Result<Output>, const Function&,
				const GraphExecutionContext&, const Inputs&...>
	GraphBuilder& compute(const GraphNode<Output, Inputs...>& node, Function function) {
		return setComputation(node.identity_, node.nodeIndex_, false,
			[function = std::move(function)](const GraphExecutionContext& context,
				std::span<const detail::NodeValue> inputs) {
				return invoke<Output, Inputs...>(function, context, inputs,
					std::index_sequence_for<Inputs...>{});
			});
	}

	template<typename Output, typename... Inputs, typename Function>
		requires std::is_copy_constructible_v<Function> &&
			std::is_invocable_r_v<bool, const Function&,
				const GraphExecutionContext&, const Inputs&...>
	GraphBuilder& when(const GraphNode<Output, Inputs...>& node, Function function) {
		if (!ensureOpen() || !owns(node.identity_, node.nodeIndex_)) return *this;
		if (conditions_[node.nodeIndex_] || terminalInputs_[node.nodeIndex_]) {
			recordError("node condition is duplicate or combined with a finalizer");
			return *this;
		}
		conditions_[node.nodeIndex_] =
			[function = std::move(function)](const GraphExecutionContext& context,
				std::span<const detail::NodeValue> inputs) {
				return testCondition<Inputs...>(function, context, inputs,
					std::index_sequence_for<Inputs...>{});
			};
		return *this;
	}

	template<typename Output, typename... Inputs, typename Function>
		requires std::is_copy_constructible_v<Function> &&
			std::is_invocable_r_v<core::Result<Output>, const Function&,
				const GraphExecutionContext&, NodeOutcome<Inputs>...>
	GraphBuilder& finalize(const GraphNode<Output, Inputs...>& node, Function function) {
		return setComputation(node.identity_, node.nodeIndex_, true,
			[function = std::move(function)](const GraphExecutionContext& context,
				std::span<const detail::NodeValue> inputs) {
				return invokeTerminal<Output, Inputs...>(function, context, inputs,
					std::index_sequence_for<Inputs...>{});
			});
	}

	template<typename Output, typename... Inputs>
	GraphBuilder& bind(
		const GraphNode<Output, Inputs...>& node,
		const OutputPort<std::type_identity_t<Inputs>>&... inputs) {
		if (!ensureOpen() || !owns(node.identity_, node.nodeIndex_)) {
			return *this;
		}
		if (!(owns(inputs.identity_, inputs.nodeIndex_) && ...)) {
			return *this;
		}
		if (bound_[node.nodeIndex_]) {
			recordError("node inputs have already been bound: " + nodes_[node.nodeIndex_].name);
			return *this;
		}
		nodes_[node.nodeIndex_].inputNodes = {inputs.nodeIndex_...};
		bound_[node.nodeIndex_] = true;
		return *this;
	}

	template<typename BeforeOutput, typename... BeforeInputs,
		typename AfterOutput, typename... AfterInputs>
	GraphBuilder& after(
		const GraphNode<BeforeOutput, BeforeInputs...>& predecessor,
		const GraphNode<AfterOutput, AfterInputs...>& successor) {
		if (ensureOpen() &&
			owns(predecessor.identity_, predecessor.nodeIndex_) &&
			owns(successor.identity_, successor.nodeIndex_)) {
			nodes_[successor.nodeIndex_].controlPredecessors.push_back(predecessor.nodeIndex_);
		}
		return *this;
	}

	template<typename T>
	[[nodiscard]] core::Result<GraphDefinition<T>> build(const OutputPort<T>& output) && {
		auto plan = buildPlan(output.identity_, output.nodeIndex_);
		if (!plan) {
			return core::Result<GraphDefinition<T>>::failure(plan.status());
		}
		return core::Result<GraphDefinition<T>>::success(
			GraphDefinition<T>(std::move(plan).value()));
	}

private:
	template<typename... Inputs, typename Function, std::size_t... Indices>
	static bool testCondition(const Function& function, const GraphExecutionContext& context,
		std::span<const detail::NodeValue> inputs, std::index_sequence<Indices...>) {
		return function(context, *static_cast<const Inputs*>(inputs[Indices].value.get())...);
	}

	template<typename Output>
	static core::Result<std::shared_ptr<const void>> erase(core::Result<Output> result) {
		if (!result) {
			return core::Result<std::shared_ptr<const void>>::failure(result.status());
		}
		return core::Result<std::shared_ptr<const void>>::success(
			std::make_shared<const Output>(std::move(result).value()));
	}

	template<typename Output, typename... Inputs, typename Function, std::size_t... Indices>
	static auto invoke(const Function& function, const GraphExecutionContext& context,
		std::span<const detail::NodeValue> inputs, std::index_sequence<Indices...>) {
		return erase<Output>(function(context,
			*static_cast<const Inputs*>(inputs[Indices].value.get())...));
	}

	template<typename Output, typename... Inputs, typename Function, std::size_t... Indices>
	static auto invokeTerminal(const Function& function, const GraphExecutionContext& context,
		std::span<const detail::NodeValue> inputs, std::index_sequence<Indices...>) {
		return erase<Output>(function(context, NodeOutcome<Inputs>(inputs[Indices])...));
	}

	GraphBuilder& setComputation(const std::shared_ptr<const detail::GraphIdentity>& identity,
		std::size_t index, bool terminalInputs, detail::NodeComputation computation);
	static constexpr std::size_t kUnboundInput = std::numeric_limits<std::size_t>::max();

	bool ensureOpen();
	bool owns(const std::shared_ptr<const detail::GraphIdentity>& identity, std::size_t index);
	void recordError(std::string message);
	[[nodiscard]] core::Result<std::shared_ptr<const detail::GraphPlan>> buildPlan(
		const std::shared_ptr<const detail::GraphIdentity>& identity, std::size_t output);

	std::shared_ptr<const detail::GraphIdentity> identity_ =
		std::make_shared<const detail::GraphIdentity>();
	std::vector<GraphNodeInfo> nodes_;
	std::vector<bool> bound_;
	std::vector<detail::NodeComputation> computations_;
	std::vector<bool> terminalInputs_;
	std::vector<detail::NodeCondition> conditions_;
	core::Status status_;
	bool sealed_ = false;
};

} // namespace visionRuntime::graph
