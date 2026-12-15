#pragma once

#include "core/result.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "logs/logger.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace visionRuntime::executor {

class ExecutorRegistry final {
public:
	ExecutorRegistry() = default;
	ExecutorRegistry(const ExecutorRegistry&) = delete;
	ExecutorRegistry& operator=(const ExecutorRegistry&) = delete;
	ExecutorRegistry(ExecutorRegistry&&) = delete;
	ExecutorRegistry& operator=(ExecutorRegistry&&) = delete;

	template<typename Output, typename Input = pipeline::PipelinePacket>
	core::Result<void> registerExecutor(
		std::string key,
		std::shared_ptr<IPipelineExecutor<Output, Input>> executor) {
		if (isBlank(key)) {
			return failure<void>(core::StatusCode::InvalidArgument,
				"executor registry key must not be empty");
		}
		if (!executor) {
			return failure<void>(core::StatusCode::InvalidArgument,
				"executor must not be null: " + key);
		}

		const void* rawAddress = executor.get();
		Entry entry{
			executor,
			std::type_index(typeid(IPipelineExecutor<Output, Input>)),
			rawAddress,
			[executor](StopMode mode) noexcept { executor->requestStop(mode); },
			[executor]() noexcept { executor->wait(); }
		};

		std::lock_guard lock(mutex_);
		auto [it, inserted] = entries_.emplace(std::move(key), std::move(entry));
		if (!inserted) {
			return failure<void>(core::StatusCode::AlreadyExists,
				"executor key is already registered: " + it->first);
		}
		return core::Result<void>::success();
	}

	template<typename Output, typename Input = pipeline::PipelinePacket>
	[[nodiscard]] core::Result<std::shared_ptr<IPipelineExecutor<Output, Input>>> find(
		std::string_view key) const {
		using TargetExecutor = IPipelineExecutor<Output, Input>;
		std::lock_guard lock(mutex_);
		const auto it = entries_.find(key);
		if (it == entries_.end()) {
			return failure<std::shared_ptr<TargetExecutor>>(
				core::StatusCode::NotFound,
				"executor key not found in registry: " + std::string(key));
		}
		const auto expectedType = std::type_index(typeid(TargetExecutor));
		if (it->second.type != expectedType) {
			return failure<std::shared_ptr<TargetExecutor>>(
				core::StatusCode::InvalidArgument,
				"executor type mismatch for key: " + std::string(key));
		}
		return core::Result<std::shared_ptr<TargetExecutor>>::success(
			std::static_pointer_cast<TargetExecutor>(it->second.executor));
	}

	[[nodiscard]] bool contains(std::string_view key) const {
		std::lock_guard lock(mutex_);
		return entries_.find(key) != entries_.end();
	}

	core::Result<void> unregister(std::string_view key) {
		std::lock_guard lock(mutex_);
		const auto it = entries_.find(key);
		if (it == entries_.end()) {
			return failure<void>(core::StatusCode::NotFound,
				"executor key not found in registry: " + std::string(key));
		}
		entries_.erase(it);
		return core::Result<void>::success();
	}

	void stopAll(StopMode mode = StopMode::Graceful) noexcept {
		std::vector<std::function<void(StopMode)>> stopFns;
		{
			std::lock_guard lock(mutex_);
			std::unordered_set<const void*> seen;
			stopFns.reserve(entries_.size());
			for (const auto& [key, entry] : entries_) {
				if (seen.insert(entry.rawAddress).second) {
					stopFns.push_back(entry.stopFn);
				}
			}
		}
		for (auto& fn : stopFns) {
			try {
				fn(mode);
			} catch (...) {
				logs::error("executor requestStop threw an exception");
			}
		}
	}

	void waitAll() noexcept {
		std::vector<std::function<void()>> waitFns;
		{
			std::lock_guard lock(mutex_);
			std::unordered_set<const void*> seen;
			waitFns.reserve(entries_.size());
			for (const auto& [key, entry] : entries_) {
				if (seen.insert(entry.rawAddress).second) {
					waitFns.push_back(entry.waitFn);
				}
			}
		}
		for (auto& fn : waitFns) {
			try {
				fn();
			} catch (...) {
				logs::error("executor wait threw an exception");
			}
		}
	}

private:
	struct Entry {
		std::shared_ptr<void> executor;
		std::type_index type;
		const void* rawAddress = nullptr;
		std::function<void(StopMode)> stopFn;
		std::function<void()> waitFn;
	};

	[[nodiscard]] static bool isBlank(std::string_view text) noexcept {
		return text.empty() || std::all_of(text.begin(), text.end(),
			[](unsigned char ch) { return std::isspace(ch) != 0; });
	}

	template<typename T>
	[[nodiscard]] static core::Result<T> failure(core::StatusCode code, std::string message) {
		return core::Result<T>::failure(core::Status::error(code, std::move(message)));
	}

	mutable std::mutex mutex_;
	std::map<std::string, Entry, std::less<>> entries_;
};

} // namespace visionRuntime::executor
