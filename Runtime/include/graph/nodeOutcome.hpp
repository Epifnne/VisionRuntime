#pragma once

#include "core/result.hpp"
#include "pipeline/pipelinePacket.hpp"

#include <functional>
#include <memory>

namespace visionRuntime::graph {

enum class NodeState { Pending, Ready, Running, Succeeded, Failed, Skipped, Cancelled };

struct GraphExecutionContext {
	const pipeline::PipelinePacket& packet;
	// Valid only during the node invocation, as is packet.
	std::function<bool()> stopRequested;
};

namespace detail {
struct NodeValue {
	NodeState state = NodeState::Pending;
	std::shared_ptr<const void> value;
	core::Status status;
};
}

template<typename T>
class NodeOutcome {
public:
	explicit NodeOutcome(const detail::NodeValue& value) : value_(value) {}
	[[nodiscard]] NodeState state() const noexcept { return value_.state; }
	[[nodiscard]] const core::Status& status() const noexcept { return value_.status; }
	[[nodiscard]] const T* value() const noexcept {
		return static_cast<const T*>(value_.value.get());
	}

private:
	const detail::NodeValue& value_;
};

} // namespace visionRuntime::graph
