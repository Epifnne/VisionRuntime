#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stop_token>

namespace visionRuntime::camera::detail {

// One receiver per single-use device. Window controls are serialized externally.
class MvsReceiveGate {
public:
	[[nodiscard]] std::stop_token stopToken() const noexcept {
		return stopSource_.get_token();
	}

	void requestStop() noexcept {
		// Never wait on the lifecycle lock or an in-flight SDK read.
		stopSource_.request_stop();
	}

	[[nodiscard]] std::unique_lock<std::mutex> acquire() {
		std::unique_lock lock(mutex_);
		const auto stop = stopToken();
		if (!ready_.wait(lock, stop, [this] { return enabled_.load(); }) ||
			stop.stop_requested()) {
			return {};
		}
		return lock;
	}

	template<class Callback>
	void deliver(std::unique_lock<std::mutex> read, Callback&& callback) noexcept {
		static_assert(noexcept(callback()));
		// Publish the handoff before releasing the read lock. The callback may
		// request stop and must run without either device lock.
		delivering_ = true;
		read.unlock();
		callback();
		delivering_ = false;
		delivering_.notify_one();
	}

	template<class StopAcquisition>
	[[nodiscard]] int pause(StopAcquisition stopAcquisition) {
		// Close admission before draining so a polling receiver cannot starve us.
		enabled_ = false;
		{
			std::scoped_lock drain(mutex_);
		}
		// Stop exposures promptly, then finish the previous window's callback
		// before allowing another window to open.
		const int status = stopAcquisition();
		delivering_.wait(true);
		return status;
	}

	void resume() {
		{
			std::scoped_lock lock(mutex_);
			enabled_ = true;
		}
		ready_.notify_one();
	}

private:
	std::stop_source stopSource_;
	std::mutex mutex_;
	std::condition_variable_any ready_;
	std::atomic_bool enabled_ = false;
	std::atomic_bool delivering_ = false;
};

} // namespace visionRuntime::camera::detail
