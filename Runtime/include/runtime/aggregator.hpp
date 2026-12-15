#pragma once

#include "core/result.hpp"
#include "core/status.hpp"
#include "executor/executionScope.hpp"
#include "logs/logger.hpp"
#include "pipeline/contribution.hpp"
#include "pipeline/frameIdentity.hpp"
#include "vision/captureIdentity.hpp"

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace visionRuntime::runtime {

struct CaptureSlot {
	std::uint32_t cameraId = 0;
	std::uint32_t frameIndex = 0;
	auto operator<=>(const CaptureSlot&) const = default;
};

enum class InspectionDecision {
	Ok,
	Ng,
	Fault
};

enum class ViewDecision {
	Ok,
	Ng
};

struct SlotRecord {
	CaptureSlot slot;
	std::optional<vision::CaptureIdentity> capture;
	std::optional<pipeline::FrameIdentity> frame;
	core::Status status;
};

struct InspectionContext {
	std::uint64_t workpieceId = 0;
	std::uint64_t inspectionId = 0;
	core::Status status;
	std::vector<SlotRecord> slotRecords;
};

struct JointComputeTask {
	std::function<core::Result<void>(
		std::shared_ptr<executor::ExecutionScope>,
		std::function<void(core::Result<std::shared_ptr<const void>>)>)> dispatch;
};

struct ReadyAction {
	enum class Kind {
		FinalizeNow,
		DispatchJointCompute
	};

	Kind kind = Kind::FinalizeNow;
	std::vector<JointComputeTask> tasks;

	[[nodiscard]] static ReadyAction finalizeNow() noexcept {
		return {};
	}

	[[nodiscard]] static ReadyAction dispatchJointCompute(
		std::vector<JointComputeTask> tasks) {
		return {Kind::DispatchJointCompute, std::move(tasks)};
	}
};

class IAggregator {
public:
	virtual ~IAggregator() = default;

	[[nodiscard]] virtual std::size_t maxJointTasksPerInspection() const noexcept {
		return 0;
	}

	virtual void onInspectionStarted(
		std::uint64_t inspectionId, std::uint64_t workpieceId) {
		(void)inspectionId;
		(void)workpieceId;
	}

	virtual void onSlotCompleted(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		std::shared_ptr<const void> payload) = 0;

	virtual void onSlotFailed(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		const core::Status& status) {
		(void)inspectionId;
		(void)slot;
		(void)status;
	}

	[[nodiscard]] virtual ReadyAction onAllSlotsReady(
		std::uint64_t inspectionId,
		const InspectionContext& context) {
		(void)inspectionId;
		(void)context;
		return {};
	}

	virtual void onJointTaskCompleted(
		std::uint64_t inspectionId,
		std::size_t taskIndex,
		core::Result<std::shared_ptr<const void>> result) {
		(void)inspectionId;
		(void)taskIndex;
		(void)result;
	}

	// Runs on the single-threaded coordinator and must remain short and non-blocking.
	// The returned callback runs on the dedicated delivery thread.
	[[nodiscard]] virtual std::pair<InspectionDecision, std::function<void()>>
	finalize(const InspectionContext& context) = 0;
};

struct ViewInspectionResult {
	std::uint32_t cameraId = 0;
	std::uint32_t frameIndex = 0;
	std::optional<vision::CaptureIdentity> capture;
	std::optional<pipeline::FrameIdentity> frame;
	std::optional<ViewDecision> decision;
	core::Status status;
};

struct SimpleInspectionResult {
	std::uint64_t workpieceId = 0;
	std::uint64_t inspectionId = 0;
	InspectionDecision decision = InspectionDecision::Fault;
	std::vector<ViewInspectionResult> views;
};

class SimpleViewAggregator final : public IAggregator {
public:
	using ResultObserver = std::function<void(const SimpleInspectionResult&)>;

	[[nodiscard]] static core::Result<std::shared_ptr<SimpleViewAggregator>> create(
		ResultObserver observer) {
		if (!observer) {
			return core::Result<std::shared_ptr<SimpleViewAggregator>>::failure(
				core::Status::error(core::StatusCode::InvalidArgument,
					"simple view aggregator requires a result observer"));
		}
		return core::Result<std::shared_ptr<SimpleViewAggregator>>::success(
			std::make_shared<SimpleViewAggregator>(std::move(observer)));
	}

	explicit SimpleViewAggregator(ResultObserver observer)
		: observer_(std::move(observer)) {}

	void onSlotCompleted(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		std::shared_ptr<const void> payload) override {
		if (!payload) {
			return;
		}
		accepted_[inspectionId][slot] =
			std::static_pointer_cast<const ViewDecision>(std::move(payload));
	}

	[[nodiscard]] std::pair<InspectionDecision, std::function<void()>>
	finalize(const InspectionContext& context) override {
		auto extracted = accepted_.extract(context.inspectionId);
		auto result = std::make_shared<SimpleInspectionResult>();
		result->workpieceId = context.workpieceId;
		result->inspectionId = context.inspectionId;
		result->decision = InspectionDecision::Ok;
		result->views.reserve(context.slotRecords.size());

		for (const auto& slotRecord : context.slotRecords) {
			ViewInspectionResult view{
				.cameraId = slotRecord.slot.cameraId,
				.frameIndex = slotRecord.slot.frameIndex,
				.capture = slotRecord.capture,
				.frame = slotRecord.frame,
				.status = slotRecord.status
			};
			if (!view.status) {
				result->decision = InspectionDecision::Fault;
			} else if (extracted.empty()) {
				view.status = core::Status::error(
					core::StatusCode::DataLoss, "view decision payload is missing");
				result->decision = InspectionDecision::Fault;
			} else {
				const auto found = extracted.mapped().find(slotRecord.slot);
				if (found == extracted.mapped().end() || !found->second) {
					view.status = core::Status::error(
						core::StatusCode::DataLoss, "view decision payload is missing");
					result->decision = InspectionDecision::Fault;
				} else {
					const auto value = *found->second;
					if (value != ViewDecision::Ok && value != ViewDecision::Ng) {
						view.status = core::Status::error(
							core::StatusCode::InvalidArgument,
							"view decision payload has an invalid enum value");
						result->decision = InspectionDecision::Fault;
					} else {
						view.decision = value;
						if (value == ViewDecision::Ng &&
							result->decision != InspectionDecision::Fault) {
							result->decision = InspectionDecision::Ng;
						}
					}
				}
			}
			result->views.push_back(std::move(view));
		}

		if (!context.status) {
			result->decision = InspectionDecision::Fault;
		}

		const auto decision = result->decision;
		std::function<void()> delivery;
		if (observer_) {
			delivery = [observer = observer_, result = std::move(result)] {
				observer(*result);
			};
		}
		return {decision, std::move(delivery)};
	}

private:
	ResultObserver observer_;
	std::map<std::uint64_t, std::map<CaptureSlot, std::shared_ptr<const ViewDecision>>> accepted_;
};

template<typename PartId, typename ItemId, typename Observation,
	typename ItemValue, typename PartValue, typename WorkpieceValue>
class HierarchicalPartAggregator final : public IAggregator {
public:
	static_assert(std::equality_comparable<PartId> && std::equality_comparable<ItemId>);

	using FrameResult = pipeline::PartFrameResult<ItemId, Observation>;
	using SlotPayloadMap = std::map<CaptureSlot, std::shared_ptr<const FrameResult>>;

	struct Definition {
		PartId partId;
		std::vector<CaptureSlot> requiredSlots;
		std::vector<ItemId> requiredItems;
	};

	struct ObservationResult {
		PartId partId;
		std::uint64_t workpieceId;
		std::uint64_t inspectionId;
		CaptureSlot slot;
		std::optional<vision::CaptureIdentity> capture;
		std::optional<pipeline::FrameIdentity> frame;
		core::Result<Observation> value;
	};

	struct ItemResult {
		ItemId itemId;
		std::vector<ObservationResult> observations;
		core::Result<ItemValue> value;
	};

	struct PartResult {
		PartId partId;
		std::vector<ItemResult> items;
		core::Result<PartValue> value;
	};

	struct SlotGroupSummary {
		CaptureSlot slot;
		std::vector<pipeline::GroupExecutionRecord> groups;
	};

	struct WorkpieceResult {
		InspectionContext inspection;
		InspectionDecision decision = InspectionDecision::Fault;
		std::vector<SlotGroupSummary> slotGroups;
		std::vector<PartResult> parts;
		core::Result<WorkpieceValue> value;
	};

	struct Reducers {
		std::function<core::Result<ItemValue>(ItemId, std::span<const ObservationResult>)> item;
		std::function<core::Result<PartValue>(PartId, std::span<const ItemResult>)> part;
		std::function<core::Result<WorkpieceValue>(std::span<const PartResult>)> workpiece;
		std::function<InspectionDecision(const WorkpieceValue&)> decision;
	};

	struct JointHooks {
		std::size_t maxJointTasksPerInspection = 0;
		std::function<ReadyAction(
			std::uint64_t,
			const InspectionContext&,
			const SlotPayloadMap&)> onAllSlotsReady{};
		std::function<void(
			std::uint64_t,
			std::size_t,
			core::Result<std::shared_ptr<const void>>)> onJointCompleted{};
	};

	using ResultObserver = std::function<void(const WorkpieceResult&)>;

	[[nodiscard]] static core::Result<std::shared_ptr<HierarchicalPartAggregator>> create(
		std::vector<Definition> definitions,
		Reducers reducers,
		ResultObserver observer,
		JointHooks jointHooks = {}) {
		using Result = core::Result<std::shared_ptr<HierarchicalPartAggregator>>;
		if (definitions.empty() || !reducers.item || !reducers.part ||
			!reducers.workpiece || !reducers.decision || !observer) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"hierarchical part aggregator requires definitions, all reducers, and an observer"));
		}

		std::set<CaptureSlot> uniqueSlots;
		std::vector<CaptureSlot> allSlots;
		for (std::size_t index = 0; index < definitions.size(); ++index) {
			const auto& definition = definitions[index];
			if (definition.requiredSlots.empty() || definition.requiredItems.empty() ||
				std::any_of(definitions.begin(), definitions.begin() + static_cast<std::ptrdiff_t>(index),
					[&](const auto& other) { return other.partId == definition.partId; })) {
				return Result::failure(core::Status::error(
					core::StatusCode::InvalidArgument,
					"part ids must be unique with non-empty required slots and items"));
			}
			for (auto itemIt = definition.requiredItems.begin();
				itemIt != definition.requiredItems.end(); ++itemIt) {
				if (std::find(definition.requiredItems.begin(), itemIt, *itemIt) != itemIt) {
					return Result::failure(core::Status::error(
						core::StatusCode::InvalidArgument,
						"required detection items must be unique within a part"));
				}
			}
			for (const auto slot : definition.requiredSlots) {
				if (!uniqueSlots.insert(slot).second) {
					return Result::failure(core::Status::error(
						core::StatusCode::InvalidArgument,
						"required capture slots must be unique across parts"));
				}
				allSlots.push_back(slot);
			}
		}

		return Result::success(std::shared_ptr<HierarchicalPartAggregator>(
			new HierarchicalPartAggregator(
				std::move(definitions),
				std::move(allSlots),
				std::move(reducers),
				std::move(observer),
				std::move(jointHooks))));
	}

	[[nodiscard]] const std::vector<CaptureSlot>& requiredSlots() const noexcept {
		return requiredSlots_;
	}

	[[nodiscard]] std::size_t maxJointTasksPerInspection() const noexcept override {
		return jointHooks_.maxJointTasksPerInspection;
	}

	void onSlotCompleted(
		std::uint64_t inspectionId,
		CaptureSlot slot,
		std::shared_ptr<const void> payload) override {
		if (!payload) {
			return;
		}
		accepted_[inspectionId][slot] =
			std::static_pointer_cast<const FrameResult>(std::move(payload));
	}

	[[nodiscard]] ReadyAction onAllSlotsReady(
		std::uint64_t inspectionId,
		const InspectionContext& context) override {
		if (!jointHooks_.onAllSlotsReady) {
			return {};
		}
		const auto it = accepted_.find(inspectionId);
		if (it == accepted_.end()) {
			static const SlotPayloadMap kEmpty;
			return jointHooks_.onAllSlotsReady(inspectionId, context, kEmpty);
		}
		return jointHooks_.onAllSlotsReady(inspectionId, context, it->second);
	}

	void onJointTaskCompleted(
		std::uint64_t inspectionId,
		std::size_t taskIndex,
		core::Result<std::shared_ptr<const void>> result) override {
		if (jointHooks_.onJointCompleted) {
			jointHooks_.onJointCompleted(inspectionId, taskIndex, std::move(result));
		}
	}

	[[nodiscard]] std::pair<InspectionDecision, std::function<void()>>
	finalize(const InspectionContext& context) override {
		auto extracted = accepted_.extract(context.inspectionId);

		std::vector<SlotGroupSummary> slotGroups;
		if (!extracted.empty()) {
			slotGroups.reserve(extracted.mapped().size());
			for (const auto& [slot, frameResult] : extracted.mapped()) {
				if (frameResult) {
					slotGroups.push_back({slot, frameResult->groups});
				}
			}
		}

		std::vector<PartResult> parts;
		parts.reserve(definitions_.size());
		core::Status workpieceStatus;

		for (const auto& definition : definitions_) {
			std::vector<ItemResult> items;
			items.reserve(definition.requiredItems.size());
			core::Status partStatus;

			for (const auto& itemId : definition.requiredItems) {
				std::vector<ObservationResult> observations;
				observations.reserve(definition.requiredSlots.size());
				core::Status itemStatus;

				for (const auto slot : definition.requiredSlots) {
					const auto slotIt = std::find_if(context.slotRecords.begin(), context.slotRecords.end(),
						[&](const SlotRecord& record) { return record.slot == slot; });

					auto value = resolveObservation(
						definition,
						itemId,
						slot,
						slotIt != context.slotRecords.end() ? &(*slotIt) : nullptr,
						extracted.empty() ? nullptr : &extracted.mapped());

					if (!value && itemStatus) {
						itemStatus = value.status();
					}
					observations.push_back({
						definition.partId,
						context.workpieceId,
						context.inspectionId,
						slot,
						slotIt != context.slotRecords.end() ? slotIt->capture : std::nullopt,
						slotIt != context.slotRecords.end() ? slotIt->frame : std::nullopt,
						std::move(value)
					});
				}

				auto itemValue = itemStatus
					? invokeReducer([&] { return reducers_.item(itemId, observations); })
					: core::Result<ItemValue>::failure(itemStatus);
				if (!itemValue && partStatus) {
					partStatus = itemValue.status();
				}
				items.push_back({itemId, std::move(observations), std::move(itemValue)});
			}

			auto partValue = partStatus
				? invokeReducer([&] { return reducers_.part(definition.partId, items); })
				: core::Result<PartValue>::failure(partStatus);
			if (!partValue && workpieceStatus) {
				workpieceStatus = partValue.status();
			}
			parts.push_back({definition.partId, std::move(items), std::move(partValue)});
		}

		auto workpieceValue = !context.status
			? core::Result<WorkpieceValue>::failure(context.status)
			: (workpieceStatus
				? invokeReducer([&] { return reducers_.workpiece(parts); })
				: core::Result<WorkpieceValue>::failure(workpieceStatus));

		auto decision = InspectionDecision::Fault;
		if (workpieceValue) {
			auto mapped = invokeReducer([&]() -> core::Result<InspectionDecision> {
				const auto candidate = reducers_.decision(workpieceValue.value());
				if (candidate != InspectionDecision::Ok &&
					candidate != InspectionDecision::Ng &&
					candidate != InspectionDecision::Fault) {
					return core::Result<InspectionDecision>::failure(core::Status::error(
						core::StatusCode::InvalidArgument,
						"workpiece reducer returned an invalid decision"));
				}
				return core::Result<InspectionDecision>::success(candidate);
			});
			if (mapped) {
				decision = mapped.value();
			} else {
				workpieceValue = core::Result<WorkpieceValue>::failure(mapped.status());
			}
		}

		auto result = std::make_shared<WorkpieceResult>(WorkpieceResult{
			context,
			decision,
			std::move(slotGroups),
			std::move(parts),
			std::move(workpieceValue)
		});
		return {
			decision,
			[observer = observer_, result = std::move(result)] { observer(*result); }
		};
	}

private:
	HierarchicalPartAggregator(
		std::vector<Definition> definitions,
		std::vector<CaptureSlot> requiredSlots,
		Reducers reducers,
		ResultObserver observer,
		JointHooks jointHooks)
		: definitions_(std::move(definitions)),
		  requiredSlots_(std::move(requiredSlots)),
		  reducers_(std::move(reducers)),
		  observer_(std::move(observer)),
		  jointHooks_(std::move(jointHooks)) {}

	static core::Result<Observation> resolveObservation(
		const Definition& definition,
		const ItemId& itemId,
		CaptureSlot slot,
		const SlotRecord* slotRecord,
		const SlotPayloadMap* payloads) {
		if (slotRecord == nullptr) {
			return core::Result<Observation>::failure(core::Status::error(
				core::StatusCode::DataLoss, "required capture slot is missing"));
		}
		if (!slotRecord->status) {
			return core::Result<Observation>::failure(slotRecord->status);
		}
		if (payloads == nullptr) {
			return core::Result<Observation>::failure(core::Status::error(
				core::StatusCode::DataLoss, "required typed observation is missing"));
		}
		const auto found = payloads->find(slot);
		if (found == payloads->end() || !found->second) {
			return core::Result<Observation>::failure(core::Status::error(
				core::StatusCode::DataLoss, "required typed observation is missing"));
		}
		const auto& frameResult = *found->second;
		if (!frameResult.allGroupsSucceeded()) {
			for (const auto& group : frameResult.groups) {
				if (group.state != pipeline::GroupState::Succeeded) {
					if (!group.status) {
						return core::Result<Observation>::failure(group.status);
					}
					return core::Result<Observation>::failure(core::Status::error(
						core::StatusCode::Internal,
						"node group did not succeed: " + group.groupName));
				}
			}
		}
		const auto& contributions = frameResult.contributions;
		if (contributions.size() != definition.requiredItems.size()) {
			return core::Result<Observation>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"part contribution must contain every required item exactly once"));
		}
		for (const auto& required : definition.requiredItems) {
			const auto matches = std::count_if(contributions.begin(), contributions.end(),
				[&](const auto& entry) { return entry.itemId == required; });
			if (matches != 1) {
				return core::Result<Observation>::failure(core::Status::error(
					core::StatusCode::InvalidArgument,
					"part contribution contains duplicate or unplanned items"));
			}
		}
		const auto contributionIt = std::find_if(contributions.begin(), contributions.end(),
			[&](const auto& entry) { return entry.itemId == itemId; });
		if (contributionIt == contributions.end()) {
			return core::Result<Observation>::failure(core::Status::error(
				core::StatusCode::DataLoss, "required typed observation is missing"));
		}
		return contributionIt->value;
	}

	template<typename Function>
	static auto invokeReducer(Function&& function) -> decltype(function()) {
		try {
			auto result = function();
			if (!result) {
				logs::report(result.status());
			}
			return result;
		} catch (const std::exception& exception) {
			auto status = core::Status::error(core::StatusCode::Internal,
				std::string("part inspection reducer threw: ") + exception.what());
			logs::report(status);
			return decltype(function())::failure(std::move(status));
		} catch (...) {
			auto status = core::Status::error(core::StatusCode::Internal,
				"part inspection reducer threw an unknown exception");
			logs::report(status);
			return decltype(function())::failure(std::move(status));
		}
	}

	std::vector<Definition> definitions_;
	std::vector<CaptureSlot> requiredSlots_;
	Reducers reducers_;
	ResultObserver observer_;
	JointHooks jointHooks_;
	std::map<std::uint64_t, SlotPayloadMap> accepted_;
};

} // namespace visionRuntime::runtime
