#pragma once

#include "core/result.hpp"
#include "logs/logger.hpp"

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace visionService::endpoints {

/// One application's admission epoch. Copies of handlers retain this epoch,
/// never the admission state of a subsequently loaded application.
class OperationAdmission {
public:
	enum class Kind { Work, Control, Observation };

	class Guard {
	public:
		Guard(OperationAdmission& admission, Kind kind) : kind_(kind) {
			std::lock_guard lock(admission.mutex_);
			const bool allowed = kind == Kind::Observation ? admission.observations_
				: kind == Kind::Control ? admission.controls_ : admission.work_;
			if (allowed) {
				admission_ = &admission;
				++admission.active_;
				if (kind != Kind::Observation) {
					++admission.activeWork_;
				}
				previous_ = current_;
				current_ = this;
			}
		}
		~Guard() {
			if (admission_) {
				current_ = previous_;
				std::lock_guard lock(admission_->mutex_);
				--admission_->active_;
				if (kind_ != Kind::Observation) {
					--admission_->activeWork_;
				}
				admission_->ready_.notify_all();
			}
		}
		Guard(const Guard&) = delete;
		Guard& operator=(const Guard&) = delete;
		explicit operator bool() const noexcept { return admission_ != nullptr; }

	private:
		OperationAdmission* admission_ = nullptr;
		Kind kind_;
		Guard* previous_ = nullptr;
		inline static thread_local Guard* current_ = nullptr;
		friend class OperationAdmission;
	};

	void open() {
		std::lock_guard lock(mutex_);
		work_ = controls_ = observations_ = true;
	}
	void closeWork() {
		std::lock_guard lock(mutex_);
		work_ = false;
	}
	void closeCommands() {
		std::lock_guard lock(mutex_);
		work_ = controls_ = false;
	}
	void retire() {
		std::lock_guard lock(mutex_);
		work_ = controls_ = observations_ = false;
		retired_ = true;
	}
	[[nodiscard]] bool retired() const {
		std::lock_guard lock(mutex_);
		return retired_;
	}
	[[nodiscard]] bool acceptingWork() const {
		std::lock_guard lock(mutex_);
		return work_;
	}
	void waitWork() {
		std::unique_lock lock(mutex_);
		ready_.wait(lock, [this] { return activeWork_ == 0; });
	}
	void wait() {
		std::vector<std::shared_ptr<void>> handlers;
		std::unique_lock lock(mutex_);
		ready_.wait(lock, [this] { return active_ == 0; });
		if (retired_) {
			handlers.swap(handlers_);
		}
		lock.unlock();
		// Destruction of captured product objects also belongs outside locks.
	}
	[[nodiscard]] static bool isOperationThread() noexcept {
		return Guard::current_ != nullptr;
	}

	template<typename Callback>
	[[nodiscard]] static auto protect(std::shared_ptr<OperationAdmission> admission,
		Callback callback, Kind kind = Kind::Work) {
		auto target = std::make_shared<Callback>(std::move(callback));
		{
			std::lock_guard lock(admission->mutex_);
			admission->handlers_.push_back(target);
		}
		return [admission = std::move(admission), callback = std::weak_ptr<Callback>(target),
			kind](auto&&... arguments) mutable {
			using Result = std::invoke_result_t<Callback, decltype(arguments)...>;
			Guard guard(*admission, kind);
			if (!guard) {
				auto status = visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::InvalidState,
					"application is stopping or no longer attached");
				visionRuntime::logs::report(status);
				return Result::failure(std::move(status));
			}
			const auto target = callback.lock();
			if (!target) {
				auto status = visionRuntime::core::Status::error(
					visionRuntime::core::StatusCode::InvalidState,
					"application handler is no longer attached");
				visionRuntime::logs::report(status);
				return Result::failure(std::move(status));
			}
			return (*target)(std::forward<decltype(arguments)>(arguments)...);
		};
	}

private:
	mutable std::mutex mutex_;
	std::condition_variable ready_;
	std::size_t active_ = 0;
	std::size_t activeWork_ = 0;
	bool work_ = false;
	bool controls_ = false;
	bool observations_ = false;
	bool retired_ = false;
	std::vector<std::shared_ptr<void>> handlers_;
};

} // namespace visionService::endpoints
