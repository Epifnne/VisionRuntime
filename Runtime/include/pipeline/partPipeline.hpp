#pragma once

#include "core/result.hpp"
#include "executor/executionScope.hpp"
#include "executor/executorRegistry.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "pipeline/contribution.hpp"
#include "pipeline/iVisionPipeline.hpp"
#include "pipeline/pipelinePacket.hpp"

#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace visionRuntime::executor {
template<typename ItemId, typename Observation>
class NodeGroupExecutor;
} // namespace visionRuntime::executor

namespace visionRuntime::pipeline {

struct GroupExecutionContext {
	std::shared_ptr<const PipelinePacket> packet;
	std::function<bool()> stopRequested;
};

template<typename ItemId, typename Observation>
class PartPipelineBuilder;

template<typename ItemId, typename Observation>
class PartPipelineSpec;

namespace detail {

struct PartPipelineIdentity {};

using GroupCompletionCallback = std::function<void(core::Result<std::shared_ptr<const void>>)>;

using GroupDispatchFn = std::function<core::Result<void>(
	const GroupExecutionContext&,
	std::span<const std::shared_ptr<const void>>,
	std::shared_ptr<executor::ExecutionScope>,
	GroupCompletionCallback)>;

using GroupDispatchResolver = std::function<core::Result<GroupDispatchFn>(
	const executor::ExecutorRegistry*)>;

[[nodiscard]] inline bool isBlankText(std::string_view text) noexcept {
	return text.empty() || std::all_of(text.begin(), text.end(),
		[](unsigned char value) { return std::isspace(value) != 0; });
}

} // namespace detail

template<typename T>
class GroupOutputPort {
public:
	[[nodiscard]] std::size_t groupIndex() const noexcept { return groupIndex_; }

private:
	template<typename, typename> friend class PartPipelineBuilder;
	template<typename, typename...> friend class NodeGroupHandle;

	GroupOutputPort(
		std::shared_ptr<const detail::PartPipelineIdentity> identity,
		std::size_t groupIndex)
		: identity_(std::move(identity)), groupIndex_(groupIndex) {}

	std::shared_ptr<const detail::PartPipelineIdentity> identity_;
	std::size_t groupIndex_ = 0;
};

template<typename Output, typename... Inputs>
class NodeGroupHandle {
public:
	[[nodiscard]] GroupOutputPort<Output> output() const {
		return GroupOutputPort<Output>(identity_, groupIndex_);
	}

	[[nodiscard]] std::size_t groupIndex() const noexcept { return groupIndex_; }

private:
	template<typename, typename> friend class PartPipelineBuilder;

	NodeGroupHandle(
		std::shared_ptr<const detail::PartPipelineIdentity> identity,
		std::size_t groupIndex)
		: identity_(std::move(identity)), groupIndex_(groupIndex) {}

	std::shared_ptr<const detail::PartPipelineIdentity> identity_;
	std::size_t groupIndex_ = 0;
};

template<typename ItemId>
struct NodeGroupInfo {
	std::string name;
	std::string executorKey;
	bool isContribution = false;
	std::vector<ItemId> ownedItems;
	std::vector<std::size_t> inputGroups;
	std::vector<std::size_t> controlPredecessors;
	std::vector<std::size_t> predecessors;
	std::vector<std::size_t> successors;
};

namespace detail {

template<typename ItemId, typename Observation>
struct PartPipelinePlan {
	std::vector<NodeGroupInfo<ItemId>> groups;
	std::vector<std::size_t> topologicalOrder;
	std::vector<ItemId> requiredItems;
	std::vector<GroupDispatchResolver> resolvers;
	std::vector<bool> activeGroups;
};

} // namespace detail

template<typename ItemId, typename Observation>
class PartPipelineSpec {
public:
	static_assert(std::equality_comparable<ItemId>);

	PartPipelineSpec() = default;

	[[nodiscard]] bool valid() const noexcept {
		return static_cast<bool>(plan_) && !plan_->groups.empty();
	}

	[[nodiscard]] std::span<const NodeGroupInfo<ItemId>> groups() const noexcept {
		return plan_ ? std::span<const NodeGroupInfo<ItemId>>(plan_->groups)
			: std::span<const NodeGroupInfo<ItemId>>{};
	}

	[[nodiscard]] std::span<const std::size_t> topologicalOrder() const noexcept {
		return plan_ ? std::span<const std::size_t>(plan_->topologicalOrder)
			: std::span<const std::size_t>{};
	}

	[[nodiscard]] std::span<const ItemId> requiredItems() const noexcept {
		return plan_ ? std::span<const ItemId>(plan_->requiredItems)
			: std::span<const ItemId>{};
	}

	[[nodiscard]] std::size_t activeGroupCount() const noexcept {
		if (!plan_) {
			return 0;
		}
		return static_cast<std::size_t>(
			std::count(plan_->activeGroups.begin(), plan_->activeGroups.end(), true));
	}

	[[nodiscard]] bool isGroupActive(std::size_t index) const noexcept {
		return plan_ && index < plan_->activeGroups.size() && plan_->activeGroups[index];
	}

	[[nodiscard]] core::Result<PartPipelineSpec> withActiveGroups(
		std::span<const std::string> activeGroupNames) const {
		using Result = core::Result<PartPipelineSpec>;
		if (!valid()) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidState, "part pipeline spec is empty"));
		}
		if (activeGroupNames.empty()) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"active group list must not be empty"));
		}

		std::vector<bool> active(plan_->groups.size(), false);
		for (const auto& name : activeGroupNames) {
			const auto it = std::find_if(plan_->groups.begin(), plan_->groups.end(),
				[&](const auto& group) { return group.name == name; });
			if (it == plan_->groups.end()) {
				return Result::failure(core::Status::error(
					core::StatusCode::InvalidArgument,
					"unknown active group name: " + name));
			}
			const auto index = static_cast<std::size_t>(it - plan_->groups.begin());
			if (active[index]) {
				return Result::failure(core::Status::error(
					core::StatusCode::InvalidArgument,
					"duplicate active group name: " + name));
			}
			active[index] = true;
		}

		for (std::size_t i = 0; i < plan_->groups.size(); ++i) {
			if (!active[i]) {
				continue;
			}
			for (const auto predecessor : plan_->groups[i].predecessors) {
				if (!active[predecessor]) {
					return Result::failure(core::Status::error(
						core::StatusCode::InvalidArgument,
						"active group '" + plan_->groups[i].name +
						"' depends on inactive group '" + plan_->groups[predecessor].name + "'"));
				}
			}
		}

		auto filtered = std::make_shared<detail::PartPipelinePlan<ItemId, Observation>>(*plan_);
		filtered->activeGroups = std::move(active);
		return Result::success(PartPipelineSpec(std::move(filtered)));
	}

	[[nodiscard]] core::Result<PartPipelineSpec> withActiveGroups(
		const std::vector<std::string>& activeGroupNames) const {
		return withActiveGroups(std::span<const std::string>(activeGroupNames));
	}

private:
	template<typename, typename> friend class PartPipelineBuilder;
	template<typename, typename> friend class executor::NodeGroupExecutor;

	explicit PartPipelineSpec(
		std::shared_ptr<const detail::PartPipelinePlan<ItemId, Observation>> plan)
		: plan_(std::move(plan)) {}

	std::shared_ptr<const detail::PartPipelinePlan<ItemId, Observation>> plan_;
};

template<typename ItemId, typename Observation>
class PartPipelineBuilder {
public:
	static_assert(std::equality_comparable<ItemId>);
	using Contribution = DetectionContribution<ItemId, Observation>;
	using Contributions = std::vector<Contribution>;

	PartPipelineBuilder() = default;
	PartPipelineBuilder(const PartPipelineBuilder&) = delete;
	PartPipelineBuilder& operator=(const PartPipelineBuilder&) = delete;

	template<typename Output, typename... Inputs>
		requires (std::is_object_v<Output> && (std::is_object_v<Inputs> && ...))
	[[nodiscard]] NodeGroupHandle<Output, Inputs...> addGroup(
		std::string name,
		std::string executorKey) {
		const auto index = groups_.size();
		if (ensureOpen()) {
			NodeGroupInfo<ItemId> info;
			info.name = std::move(name);
			info.executorKey = std::move(executorKey);
			info.isContribution = false;
			info.inputGroups.resize(sizeof...(Inputs), kUnboundInput);
			groups_.push_back(std::move(info));
			bound_.push_back(sizeof...(Inputs) == 0);
			resolvers_.emplace_back();
		}
		return NodeGroupHandle<Output, Inputs...>(identity_, index);
	}

	template<typename... Inputs>
		requires (std::is_object_v<Inputs> && ...)
	[[nodiscard]] NodeGroupHandle<Contributions, Inputs...> addContributionGroup(
		std::string name,
		std::string executorKey,
		std::vector<ItemId> ownedItems) {
		const auto index = groups_.size();
		if (ensureOpen()) {
			NodeGroupInfo<ItemId> info;
			info.name = std::move(name);
			info.executorKey = std::move(executorKey);
			info.isContribution = true;
			info.ownedItems = std::move(ownedItems);
			info.inputGroups.resize(sizeof...(Inputs), kUnboundInput);
			groups_.push_back(std::move(info));
			bound_.push_back(sizeof...(Inputs) == 0);
			resolvers_.emplace_back();
		}
		return NodeGroupHandle<Contributions, Inputs...>(identity_, index);
	}

	template<typename Output, typename... Inputs>
	PartPipelineBuilder& bind(
		const NodeGroupHandle<Output, Inputs...>& group,
		const GroupOutputPort<std::type_identity_t<Inputs>>&... inputs) {
		if (!ensureOpen() || !owns(group.identity_, group.groupIndex_)) {
			return *this;
		}
		if (!(owns(inputs.identity_, inputs.groupIndex_) && ...)) {
			return *this;
		}
		if (bound_[group.groupIndex_]) {
			recordError("group inputs have already been bound: " + groups_[group.groupIndex_].name);
			return *this;
		}
		groups_[group.groupIndex_].inputGroups = {inputs.groupIndex_...};
		bound_[group.groupIndex_] = true;
		return *this;
	}

	template<typename BeforeOutput, typename... BeforeInputs,
		typename AfterOutput, typename... AfterInputs>
	PartPipelineBuilder& after(
		const NodeGroupHandle<BeforeOutput, BeforeInputs...>& predecessor,
		const NodeGroupHandle<AfterOutput, AfterInputs...>& successor) {
		if (ensureOpen() &&
			owns(predecessor.identity_, predecessor.groupIndex_) &&
			owns(successor.identity_, successor.groupIndex_)) {
			groups_[successor.groupIndex_].controlPredecessors.push_back(predecessor.groupIndex_);
		}
		return *this;
	}

	template<typename Output, typename... Inputs, typename Input, typename InputBuilder>
		requires std::is_copy_constructible_v<InputBuilder> &&
			std::is_invocable_r_v<core::Result<Input>, const InputBuilder&,
				const GroupExecutionContext&, const Inputs&...>
	PartPipelineBuilder& dispatchToExecutor(
		const NodeGroupHandle<Output, Inputs...>& group,
		std::shared_ptr<executor::IPipelineExecutor<Output, Input>> targetExecutor,
		InputBuilder inputBuilder) {
		if (!ensureOpen() || !owns(group.identity_, group.groupIndex_)) {
			return *this;
		}
		if (!targetExecutor) {
			recordError("target executor must not be null for group: " +
				groups_[group.groupIndex_].name);
			return *this;
		}
		auto dispatchFn = makeDispatchFn<Output, Input, Inputs...>(
			std::move(targetExecutor), std::move(inputBuilder));
		return setResolver(group.groupIndex_,
			[dispatchFn = std::move(dispatchFn)](
				const executor::ExecutorRegistry*) -> core::Result<detail::GroupDispatchFn> {
				return core::Result<detail::GroupDispatchFn>::success(dispatchFn);
			});
	}

	template<typename Output>
	PartPipelineBuilder& dispatchToExecutor(
		const NodeGroupHandle<Output>& group,
		std::shared_ptr<executor::IPipelineExecutor<
			Output, std::shared_ptr<const PipelinePacket>>> targetExecutor) {
		return dispatchToExecutor(
			group,
			std::move(targetExecutor),
			[](const GroupExecutionContext& context) {
				return core::Result<std::shared_ptr<const PipelinePacket>>::success(context.packet);
			});
	}

	template<typename Input, typename Output, typename... Inputs, typename InputBuilder>
		requires std::is_copy_constructible_v<InputBuilder> &&
			std::is_invocable_r_v<core::Result<Input>, const InputBuilder&,
				const GroupExecutionContext&, const Inputs&...>
	PartPipelineBuilder& dispatchToRegistry(
		const NodeGroupHandle<Output, Inputs...>& group,
		InputBuilder inputBuilder) {
		if (!ensureOpen() || !owns(group.identity_, group.groupIndex_)) {
			return *this;
		}
		const auto groupName = groups_[group.groupIndex_].name;
		const auto executorKey = groups_[group.groupIndex_].executorKey;
		return setResolver(group.groupIndex_,
			[groupName, executorKey, inputBuilder = std::move(inputBuilder)](
				const executor::ExecutorRegistry* registry) -> core::Result<detail::GroupDispatchFn> {
				if (!registry) {
					return core::Result<detail::GroupDispatchFn>::failure(
						core::Status::error(core::StatusCode::InvalidArgument,
							"executor registry is required to resolve group: " + groupName));
				}
				auto found = registry->template find<Output, Input>(executorKey);
				if (!found) {
					return core::Result<detail::GroupDispatchFn>::failure(found.status());
				}
				return core::Result<detail::GroupDispatchFn>::success(
					makeDispatchFn<Output, Input, Inputs...>(
						std::move(found).value(), inputBuilder));
			});
	}

	template<typename Input = std::shared_ptr<const PipelinePacket>, typename Output>
		requires std::is_same_v<Input, std::shared_ptr<const PipelinePacket>>
	PartPipelineBuilder& dispatchToRegistry(const NodeGroupHandle<Output>& group) {
		return dispatchToRegistry<std::shared_ptr<const PipelinePacket>>(
			group,
			[](const GroupExecutionContext& context) {
				return core::Result<std::shared_ptr<const PipelinePacket>>::success(context.packet);
			});
	}

	[[nodiscard]] core::Result<PartPipelineSpec<ItemId, Observation>> build(
		std::vector<ItemId> requiredItems) && {
		using Result = core::Result<PartPipelineSpec<ItemId, Observation>>;
		if (!ensureOpen()) {
			return Result::failure(status_);
		}
		sealed_ = true;
		if (!status_.isOk()) {
			return Result::failure(status_);
		}
		if (groups_.empty()) {
			recordError("part pipeline must contain at least one group");
			return Result::failure(status_);
		}
		if (requiredItems.empty()) {
			recordError("part pipeline required items must not be empty");
			return Result::failure(status_);
		}
		for (auto it = requiredItems.begin(); it != requiredItems.end(); ++it) {
			if (std::find(requiredItems.begin(), it, *it) != it) {
				recordError("part pipeline required items must be unique");
				return Result::failure(status_);
			}
		}

		std::unordered_set<std::string> names;
		std::vector<ItemId> claimedItems;
		for (std::size_t i = 0; i < groups_.size(); ++i) {
			auto& group = groups_[i];
			if (detail::isBlankText(group.name)) {
				recordError("node group name must not be empty");
				return Result::failure(status_);
			}
			if (!names.insert(group.name).second) {
				recordError("duplicate node group name: " + group.name);
				return Result::failure(status_);
			}
			if (detail::isBlankText(group.executorKey)) {
				recordError("node group executorKey must not be empty: " + group.name);
				return Result::failure(status_);
			}
			if (!bound_[i]) {
				recordError("unbound node group inputs: " + group.name);
				return Result::failure(status_);
			}
			if (!resolvers_[i]) {
				recordError("node group dispatch is not bound: " + group.name);
				return Result::failure(status_);
			}
			if (group.isContribution) {
				if (group.ownedItems.empty()) {
					recordError("contribution group must declare at least one owned item: " +
						group.name);
					return Result::failure(status_);
				}
				for (const auto& item : group.ownedItems) {
					if (std::find(claimedItems.begin(), claimedItems.end(), item) !=
						claimedItems.end()) {
						recordError("duplicate owned item across contribution groups: " +
							group.name);
						return Result::failure(status_);
					}
					if (std::find(requiredItems.begin(), requiredItems.end(), item) ==
						requiredItems.end()) {
						recordError("contribution group claims an item outside required items: " +
							group.name);
						return Result::failure(status_);
					}
					claimedItems.push_back(item);
				}
			}

			group.predecessors = group.inputGroups;
			group.predecessors.insert(group.predecessors.end(),
				group.controlPredecessors.begin(), group.controlPredecessors.end());
			std::sort(group.predecessors.begin(), group.predecessors.end());
			group.predecessors.erase(
				std::unique(group.predecessors.begin(), group.predecessors.end()),
				group.predecessors.end());
			for (const auto predecessor : group.predecessors) {
				groups_[predecessor].successors.push_back(i);
			}
		}

		if (claimedItems.size() != requiredItems.size()) {
			recordError("contribution groups do not cover all required items");
			return Result::failure(status_);
		}

		std::vector<std::size_t> remaining;
		remaining.reserve(groups_.size());
		std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
		for (std::size_t i = 0; i < groups_.size(); ++i) {
			remaining.push_back(groups_[i].predecessors.size());
			if (remaining.back() == 0) {
				ready.push(i);
			}
		}
		std::vector<std::size_t> order;
		order.reserve(groups_.size());
		while (!ready.empty()) {
			const auto index = ready.top();
			ready.pop();
			order.push_back(index);
			for (const auto successor : groups_[index].successors) {
				if (--remaining[successor] == 0) {
					ready.push(successor);
				}
			}
		}
		if (order.size() != groups_.size()) {
			recordError("part pipeline contains a dependency cycle");
			return Result::failure(status_);
		}

		auto plan = std::make_shared<detail::PartPipelinePlan<ItemId, Observation>>();
		plan->groups = std::move(groups_);
		plan->topologicalOrder = std::move(order);
		plan->requiredItems = std::move(requiredItems);
		plan->resolvers = std::move(resolvers_);
		plan->activeGroups.assign(plan->groups.size(), true);
		return Result::success(PartPipelineSpec<ItemId, Observation>(std::move(plan)));
	}

private:
	static constexpr std::size_t kUnboundInput = std::numeric_limits<std::size_t>::max();

	template<typename Input, typename... Inputs, typename InputBuilder, std::size_t... Indices>
	static core::Result<Input> buildInput(
		const InputBuilder& inputBuilder,
		const GroupExecutionContext& context,
		std::span<const std::shared_ptr<const void>> inputs,
		std::index_sequence<Indices...>) noexcept {
		try {
			return inputBuilder(context, *static_cast<const Inputs*>(inputs[Indices].get())...);
		} catch (const std::exception& error) {
			return core::Result<Input>::failure(core::Status::error(
				core::StatusCode::Internal,
				std::string("group input builder threw an exception: ") + error.what()));
		} catch (...) {
			return core::Result<Input>::failure(core::Status::error(
				core::StatusCode::Internal,
				"group input builder threw an unknown exception"));
		}
	}

	template<typename Output, typename Input, typename... Inputs, typename InputBuilder>
	static detail::GroupDispatchFn makeDispatchFn(
		std::shared_ptr<executor::IPipelineExecutor<Output, Input>> targetExecutor,
		InputBuilder inputBuilder) {
		return [targetExecutor = std::move(targetExecutor),
			inputBuilder = std::move(inputBuilder)](
			const GroupExecutionContext& context,
			std::span<const std::shared_ptr<const void>> inputs,
			std::shared_ptr<executor::ExecutionScope> scope,
			detail::GroupCompletionCallback callback) -> core::Result<void> {
			auto builtInput = buildInput<Input, Inputs...>(
				inputBuilder, context, inputs, std::index_sequence_for<Inputs...>{});
			if (!builtInput) {
				return core::Result<void>::failure(builtInput.status());
			}
			auto submitted = targetExecutor->submitScoped(
				std::move(builtInput).value(),
				std::move(scope),
				[callback = std::move(callback)](
					executor::TaskId, const core::Result<Output>& result) {
					if (!result) {
						callback(core::Result<std::shared_ptr<const void>>::failure(
							result.status()));
						return;
					}
					callback(core::Result<std::shared_ptr<const void>>::success(
						std::make_shared<const Output>(result.value())));
				});
			if (!submitted) {
				return core::Result<void>::failure(submitted.status());
			}
			return core::Result<void>::success();
		};
	}

	PartPipelineBuilder& setResolver(std::size_t index, detail::GroupDispatchResolver resolver) {
		if (resolvers_[index]) {
			recordError("node group dispatch has already been bound: " + groups_[index].name);
			return *this;
		}
		resolvers_[index] = std::move(resolver);
		return *this;
	}

	bool ensureOpen() {
		if (sealed_) {
			if (status_.isOk()) {
				status_ = core::Status::error(core::StatusCode::InvalidState,
					"part pipeline builder has already been consumed");
			}
			return false;
		}
		return true;
	}

	bool owns(
		const std::shared_ptr<const detail::PartPipelineIdentity>& identity,
		std::size_t index) {
		if (identity != identity_ || index >= groups_.size()) {
			recordError("node group handles must belong to this builder");
			return false;
		}
		return true;
	}

	void recordError(std::string message) {
		if (status_.isOk()) {
			status_ = core::Status::error(core::StatusCode::InvalidArgument, std::move(message));
		}
	}

	std::shared_ptr<const detail::PartPipelineIdentity> identity_ =
		std::make_shared<const detail::PartPipelineIdentity>();
	std::vector<NodeGroupInfo<ItemId>> groups_;
	std::vector<bool> bound_;
	std::vector<detail::GroupDispatchResolver> resolvers_;
	core::Status status_;
	bool sealed_ = false;
};

} // namespace visionRuntime::pipeline

