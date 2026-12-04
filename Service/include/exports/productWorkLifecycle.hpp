#pragma once

#include "core/result.hpp"

namespace visionService {

/// Owns only product-command workers and camera callbacks, not the core session.
/// Start/admission and cancellation must share product-side synchronization:
/// even an already admitted handler must not create work after requestStop.
class IProductWorkLifecycle {
public:
	virtual ~IProductWorkLifecycle() = default;

	/// Close acquisition admission and signal cancellation. Never join here.
	/// Must be safe to repeat and to call concurrently with admitted handlers.
	virtual visionRuntime::core::Result<void> requestStop() = 0;

	/// Join all product workers and quiesce camera callbacks. Safe to repeat.
	/// Success certifies no worker/camera callback can subsequently access exports.
	virtual visionRuntime::core::Result<void> wait() = 0;

	/// Include every worker/camera callback on which wait() would depend.
	/// Service rejects blocking teardown/recovery from these threads.
	[[nodiscard]] virtual bool isWorkThread() const noexcept = 0;
};

} // namespace visionService
