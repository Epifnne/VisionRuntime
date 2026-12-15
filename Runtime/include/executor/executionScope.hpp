#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <utility>

namespace visionRuntime::executor {

class ExecutionScope final : public std::enable_shared_from_this<ExecutionScope> {
	struct PrivateTag {};

public:
	class Lease final {
	public:
		Lease() noexcept = default;

		Lease(const Lease&) = delete;
		Lease& operator=(const Lease&) = delete;

		Lease(Lease&& other) noexcept : scope_(std::move(other.scope_)) {}

		Lease& operator=(Lease&& other) noexcept {
			if (this != &other) {
				reset();
				scope_ = std::move(other.scope_);
			}
			return *this;
		}

		~Lease() {
			reset();
		}

		[[nodiscard]] explicit operator bool() const noexcept {
			return static_cast<bool>(scope_);
		}

		[[nodiscard]] bool cancelRequested() const noexcept {
			return scope_ && scope_->cancelRequested();
		}

		void reset() noexcept {
			if (scope_) {
				auto released = std::move(scope_);
				released->release();
			}
		}

	private:
		friend class ExecutionScope;

		explicit Lease(std::shared_ptr<ExecutionScope> scope) noexcept
			: scope_(std::move(scope)) {}

		std::shared_ptr<ExecutionScope> scope_;
	};

	explicit ExecutionScope(PrivateTag) noexcept {}

	ExecutionScope(const ExecutionScope&) = delete;
	ExecutionScope& operator=(const ExecutionScope&) = delete;
	ExecutionScope(ExecutionScope&&) = delete;
	ExecutionScope& operator=(ExecutionScope&&) = delete;

	[[nodiscard]] static std::shared_ptr<ExecutionScope> create() {
		return std::make_shared<ExecutionScope>(PrivateTag{});
	}

	void requestCancel() noexcept {
		cancelled_.store(true, std::memory_order_release);
	}

	[[nodiscard]] bool cancelRequested() const noexcept {
		return cancelled_.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::size_t inFlight() const noexcept {
		return inFlight_.load(std::memory_order_acquire);
	}

	void waitForDrain() noexcept {
		std::unique_lock lock(mutex_);
		drained_.wait(lock, [this] {
			return inFlight_.load(std::memory_order_acquire) == 0;
		});
	}

	[[nodiscard]] Lease acquire() noexcept {
		inFlight_.fetch_add(1, std::memory_order_acq_rel);
		return Lease(shared_from_this());
	}

private:
	void release() noexcept {
		bool drained = false;
		{
			std::lock_guard lock(mutex_);
			drained = inFlight_.fetch_sub(1, std::memory_order_acq_rel) == 1;
		}
		if (drained) {
			drained_.notify_all();
		}
	}

	std::atomic_bool cancelled_{false};
	std::atomic<std::size_t> inFlight_{0};
	std::mutex mutex_;
	std::condition_variable drained_;
};

} // namespace visionRuntime::executor
