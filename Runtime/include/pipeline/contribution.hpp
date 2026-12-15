#pragma once

#include "core/result.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace visionRuntime::pipeline {

template<typename ItemId, typename Observation>
struct DetectionContribution {
	ItemId itemId;
	core::Result<Observation> value;
};

enum class GroupState {
	Pending,
	Ready,
	Running,
	Succeeded,
	Failed,
	Skipped,
	Cancelled
};

struct GroupExecutionRecord {
	std::string groupName;
	std::string executorKey;
	GroupState state = GroupState::Pending;
	double waitMilliseconds = 0;
	double executionMilliseconds = 0;
	core::Status status;
};

template<typename ItemId, typename Observation>
struct PartFrameResult {
	std::vector<DetectionContribution<ItemId, Observation>> contributions;
	std::vector<GroupExecutionRecord> groups;

	[[nodiscard]] bool allGroupsSucceeded() const noexcept {
		return std::all_of(groups.begin(), groups.end(),
			[](const GroupExecutionRecord& record) {
				return record.state == GroupState::Succeeded;
			});
	}
};

} // namespace visionRuntime::pipeline
