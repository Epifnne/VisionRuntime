#pragma once

#include "endpoints/endpointRegistry.hpp"
#include "logs/logger.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace visionService::exports {

namespace core = visionRuntime::core;

namespace detail {

template<typename T>
core::Result<T> failure(core::StatusCode code, std::string message) {
	auto status = core::Status::error(code, std::move(message));
	visionRuntime::logs::report(status);
	return core::Result<T>::failure(std::move(status));
}

struct Binding {
	std::mutex mutex;
	endpoints::EndpointRegistry* registry = nullptr;
};

template<typename T>
constexpr endpoints::ParameterType fieldType() {
	if constexpr (std::is_same_v<T, bool>) {
		return endpoints::ParameterType::Flag;
	} else if constexpr (std::is_integral_v<T>) {
		return endpoints::ParameterType::Integer;
	} else if constexpr (std::is_floating_point_v<T>) {
		return endpoints::ParameterType::Decimal;
	} else {
		static_assert(std::is_same_v<T, std::string>,
			"export fields must be numbers, bool or std::string");
		return endpoints::ParameterType::Text;
	}
}

template<typename T>
struct OptionalValue {
	using Type = T;
	static constexpr bool nullable = false;
};

template<typename T>
struct OptionalValue<std::optional<T>> {
	using Type = T;
	static constexpr bool nullable = true;
};

template<typename T, typename Reader>
nlohmann::json readOptional(const T& value, const Reader& read) {
	if constexpr (OptionalValue<T>::nullable) {
		return value ? read(*value) : nlohmann::json(nullptr);
	} else {
		return read(value);
	}
}

} // namespace detail

template<typename T>
class StateSchema {
public:
	template<typename Member>
	StateSchema& field(std::string name, Member T::* member,
		std::string description = {}, std::string unit = {}) {
		using Value = typename detail::OptionalValue<Member>::Type;
		fields_.push_back({.name = std::move(name), .type = detail::fieldType<Value>(),
			.description = std::move(description), .unit = std::move(unit),
			.nullable = detail::OptionalValue<Member>::nullable});
		readers_.push_back([member](const T& value) {
			return detail::readOptional(value.*member,
				[](const auto& scalar) { return nlohmann::json(scalar); });
		});
		return *this;
	}

	template<typename Member>
	StateSchema& object(std::string name, Member T::* member,
		StateSchema<typename detail::OptionalValue<Member>::Type> schema,
		std::string description = {}) {
		fields_.push_back({.name = std::move(name), .description = std::move(description),
			.kind = endpoints::StateValueKind::Object,
			.nullable = detail::OptionalValue<Member>::nullable,
			.properties = schema.fields()});
		readers_.push_back([member, schema = std::move(schema)](const T& value) {
			return detail::readOptional(value.*member,
				[&](const auto& object) { return schema.read(object); });
		});
		return *this;
	}

	template<typename Element>
	StateSchema& array(std::string name, std::vector<Element> T::* member,
		std::string description = {}, std::string unit = {}) {
		using Value = typename detail::OptionalValue<Element>::Type;
		endpoints::StateField item{.type = detail::fieldType<Value>(),
			.unit = std::move(unit), .nullable = detail::OptionalValue<Element>::nullable};
		fields_.push_back({.name = std::move(name), .description = std::move(description),
			.kind = endpoints::StateValueKind::Array, .items = {std::move(item)}});
		readers_.push_back([member](const T& value) {
			auto array = nlohmann::json::array();
			for (const auto& element : value.*member) {
				array.push_back(detail::readOptional(element,
					[](const auto& scalar) { return nlohmann::json(scalar); }));
			}
			return array;
		});
		return *this;
	}

	template<typename Element>
	StateSchema& array(std::string name, std::vector<Element> T::* member,
		StateSchema<typename detail::OptionalValue<Element>::Type> schema,
		std::string description = {}) {
		endpoints::StateField item{.kind = endpoints::StateValueKind::Object,
			.nullable = detail::OptionalValue<Element>::nullable, .properties = schema.fields()};
		fields_.push_back({.name = std::move(name), .description = std::move(description),
			.kind = endpoints::StateValueKind::Array, .items = {std::move(item)}});
		readers_.push_back([member, schema = std::move(schema)](const T& value) {
			auto array = nlohmann::json::array();
			for (const auto& element : value.*member) {
				array.push_back(detail::readOptional(element,
					[&](const auto& object) { return schema.read(object); }));
			}
			return array;
		});
		return *this;
	}

	[[nodiscard]] core::Result<std::string> encode(const T& value,
		std::string_view path = "state") const {
		auto declared = endpoints::validateStateFields(fields_, path);
		if (!declared) return core::Result<std::string>::failure(declared.status());
		try {
			auto document = read(value);
			auto valid = endpoints::validateStateValue(fields_, document, path);
			if (!valid) return core::Result<std::string>::failure(valid.status());
			return core::Result<std::string>::success(document.dump());
		} catch (const nlohmann::json::exception& exception) {
			return detail::failure<std::string>(core::StatusCode::InvalidArgument,
				std::string(path) + ": exported state encoding failed: " + exception.what());
		}
	}

	[[nodiscard]] const std::vector<endpoints::StateDescriptor::Field>& fields() const {
		return fields_;
	}

private:
	template<typename> friend class StateSchema;
	[[nodiscard]] nlohmann::json read(const T& value) const {
		auto document = nlohmann::json::object();
		for (std::size_t index = 0; index < fields_.size(); ++index) {
			document[fields_[index].name] = readers_[index](value);
		}
		return document;
	}

	std::vector<endpoints::StateDescriptor::Field> fields_;
	std::vector<std::function<nlohmann::json(const T&)>> readers_;
};

class BusinessExports;

class ExportedStream {
public:
	[[nodiscard]] core::Result<void> publish(visionRuntime::vision::Frame frame) const {
		const auto active = binding_.lock();
		if (active) {
			std::lock_guard lock(active->mutex);
			if (active->registry) {
				active->registry->publishFrame(name_, sourceId_, std::move(frame));
				return core::Result<void>::success();
			}
		}
		return detail::failure<void>(core::StatusCode::InvalidState,
			"business stream is not attached: " + name_);
	}

private:
	friend class BusinessExports;
	std::string name_;
	std::uint32_t sourceId_ = 0;
	std::weak_ptr<detail::Binding> binding_;
};

template<typename T>
class ExportedState {
public:
	[[nodiscard]] core::Result<void> set(const T& value) {
		auto encoded = schema_.encode(value, name_);
		if (!encoded) {
			return core::Result<void>::failure(encoded.status());
		}
		std::lock_guard lock(mutex_);
		if (publisher_) {
			auto published = publisher_({0, encoded.value()});
			if (!published) {
				return published;
			}
		}
		payload_ = std::move(encoded).value();
		return core::Result<void>::success();
	}

	[[nodiscard]] endpoints::StateSnapshot snapshot() const {
		std::lock_guard lock(mutex_);
		return {0, payload_};
	}

private:
	friend class BusinessExports;
	ExportedState(StateSchema<T> schema, std::string payload, std::string name)
		: schema_(std::move(schema)), payload_(std::move(payload)), name_(std::move(name)) {}

	StateSchema<T> schema_;
	mutable std::mutex mutex_;
	std::string payload_;
	std::string name_;
	std::function<core::Result<void>(endpoints::StateSnapshot)> publisher_;
};

class BusinessExports {
public:
	BusinessExports() = default;
	~BusinessExports() { disconnect(); }
	BusinessExports(const BusinessExports&) = delete;
	BusinessExports& operator=(const BusinessExports&) = delete;
	BusinessExports(BusinessExports&&) = default;
	BusinessExports& operator=(BusinessExports&&) = delete;

	BusinessExports& parameter(endpoints::ParameterEndpoint endpoint) {
		parameters_.push_back(std::move(endpoint));
		return *this;
	}
	template<typename T>
	BusinessExports& parameter(endpoints::ParameterDescriptor descriptor,
		std::function<core::Result<T>()> read,
		std::function<core::Result<void>(const T&)> write = {}) {
		static_assert(std::is_same_v<T, double> || std::is_same_v<T, std::int64_t> ||
			std::is_same_v<T, bool> || std::is_same_v<T, std::string>,
			"export parameters use double, int64_t, bool or std::string");
		descriptor.type = detail::fieldType<T>();
		descriptor.writable = static_cast<bool>(write);
		endpoints::ParameterEndpoint endpoint;
		endpoint.descriptor = std::move(descriptor);
		if (read) {
			endpoint.read = [read = std::move(read)] {
				auto value = read();
				if (!value) {
					return core::Result<endpoints::ParameterValue>::failure(value.status());
				}
				return core::Result<endpoints::ParameterValue>::success(std::move(value).value());
			};
		}
		if (write) {
			endpoint.write = [write = std::move(write)](const endpoints::ParameterValue& value) {
				const auto* typed = std::get_if<T>(&value);
				if (!typed) {
					return detail::failure<void>(core::StatusCode::InvalidArgument,
						"export parameter type mismatch");
				}
				return write(*typed);
			};
		}
		return parameter(std::move(endpoint));
	}
	BusinessExports& command(endpoints::CommandEndpoint endpoint) {
		commands_.push_back(std::move(endpoint));
		return *this;
	}
	[[nodiscard]] std::shared_ptr<ExportedStream> stream(endpoints::StreamEndpoint endpoint) {
		auto stream = std::make_shared<ExportedStream>();
		stream->name_ = endpoint.name;
		stream->sourceId_ = endpoint.sourceId;
		streams_.push_back(std::move(endpoint));
		connectors_.push_back([stream](std::weak_ptr<detail::Binding> binding) {
			stream->binding_ = std::move(binding);
		});
		return stream;
	}

	template<typename T>
	[[nodiscard]] core::Result<std::shared_ptr<ExportedState<T>>> state(
		endpoints::StateDescriptor descriptor, StateSchema<T> schema, const T& initial) {
		auto payload = schema.encode(initial, descriptor.name);
		if (!payload) {
			return core::Result<std::shared_ptr<ExportedState<T>>>::failure(payload.status());
		}
		auto state = std::shared_ptr<ExportedState<T>>(
			new ExportedState<T>(std::move(schema), std::move(payload).value(), descriptor.name));
		states_.push_back({
			.name = descriptor.name,
			.description = std::move(descriptor.description),
			.accessLevel = descriptor.accessLevel,
			.current = [state] { return state->snapshot(); },
			.fields = state->schema_.fields()});
		connectors_.push_back([state, name = std::move(descriptor.name)](
			std::weak_ptr<detail::Binding> binding) {
			std::lock_guard lock(state->mutex_);
			state->publisher_ = [binding, name](endpoints::StateSnapshot snapshot) {
				const auto active = binding.lock();
				if (active) {
					std::lock_guard bindingLock(active->mutex);
					if (active->registry) {
						return active->registry->publishState(name, std::move(snapshot));
					}
				}
				return detail::failure<void>(core::StatusCode::InvalidState,
					"business export is no longer attached: " + name);
			};
		});
		return core::Result<std::shared_ptr<ExportedState<T>>>::success(std::move(state));
	}

	/// Service retains partial bindings until ordered lifecycle rollback.
	[[nodiscard]] core::Result<void> registerWith(endpoints::EndpointRegistry& registry,
		bool retainOnFailure = false);
	void disconnect() noexcept;

private:
	std::vector<endpoints::ParameterEndpoint> parameters_;
	std::vector<endpoints::CommandEndpoint> commands_;
	std::vector<endpoints::StateEndpoint> states_;
	std::vector<endpoints::StreamEndpoint> streams_;
	std::vector<std::function<void(std::weak_ptr<detail::Binding>)>> connectors_;
	std::shared_ptr<detail::Binding> binding_;
};

} // namespace visionService::exports
