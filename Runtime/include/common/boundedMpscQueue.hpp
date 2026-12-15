#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace visionRuntime::common {

// Fixed-capacity multi-producer, single-consumer queue.
template<typename T>
class BoundedMpscQueue {
public:
	using Clock = std::chrono::steady_clock;
	enum class PushResult { Pushed, Full, Closed };
	enum class WaitReason { Data, Timeout, Control, Closed };
	struct WaitResult {
		WaitReason reason;
		std::optional<T> value;
	};

	explicit BoundedMpscQueue(std::size_t capacity) : slots_(capacity) {
		if (!capacity) {
			throw std::invalid_argument("MPSC queue capacity must be positive");
		}
	}

	BoundedMpscQueue(const BoundedMpscQueue&) = delete;
	BoundedMpscQueue& operator=(const BoundedMpscQueue&) = delete;

	// A rejected push leaves value untouched.
	[[nodiscard]] PushResult tryPush(T&& value) {
		{
			std::lock_guard lock(mutex_);
			if (closed_) { return PushResult::Closed; }
			if (size_ == slots_.size()) { return PushResult::Full; }
			slots_[tail_].emplace(std::move(value));
			tail_ = (tail_ + 1) % slots_.size();
			++size_;
			if (size_ > highWaterMark_) { highWaterMark_ = size_; }
		}
		ready_.notify_one();
		return PushResult::Pushed;
	}

	[[nodiscard]] std::optional<T> tryPop() {
		std::lock_guard lock(mutex_);
		return popLocked();
	}

	// Keep generation across waits. A wake before waitUntil() is not lost.
	[[nodiscard]] WaitResult waitUntil(Clock::time_point deadline,
		std::uint64_t& generation) {
		std::unique_lock lock(mutex_);
		if (!ready_.wait_until(lock, deadline, [&] {
			return generation != generation_ || size_ || closed_;
		})) {
			return {WaitReason::Timeout, {}};
		}
		if (generation != generation_) {
			generation = generation_;
			return {WaitReason::Control, {}};
		}
		if (size_) {
			return {WaitReason::Data, popLocked()};
		}
		return {WaitReason::Closed, {}};
	}

	void wake() noexcept {
		{
			std::lock_guard lock(mutex_);
			++generation_;
		}
		ready_.notify_one();
	}

	void close() noexcept {
		{
			std::lock_guard lock(mutex_);
			closed_ = true;
		}
		ready_.notify_all();
	}

	[[nodiscard]] std::size_t highWaterMark() const noexcept {
		std::lock_guard lock(mutex_);
		return highWaterMark_;
	}

private:
	std::optional<T> popLocked() {
		if (!size_) { return {}; }
		std::optional<T> value(std::move(*slots_[head_]));
		slots_[head_].reset();
		head_ = (head_ + 1) % slots_.size();
		--size_;
		return value;
	}

	std::vector<std::optional<T>> slots_;
	mutable std::mutex mutex_;
	std::condition_variable ready_;
	std::size_t head_ = 0;
	std::size_t tail_ = 0;
	std::size_t size_ = 0;
	std::size_t highWaterMark_ = 0;
	std::uint64_t generation_ = 0;
	bool closed_ = false;
};

} // namespace visionRuntime::common
