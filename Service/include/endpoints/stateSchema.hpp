#pragma once

#include "core/result.hpp"
#include "endpoints/endpointTypes.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace visionService::endpoints {

enum class StateValueKind { Scalar, Object, Array };

struct StateField {
	std::string name;
	ParameterType type = ParameterType::Text;
	std::string description;
	std::string unit;
	StateValueKind kind = StateValueKind::Scalar;
	bool nullable = false;
	std::vector<StateField> properties;
	// An array owns exactly one unnamed element declaration.
	std::vector<StateField> items;
};

[[nodiscard]] visionRuntime::core::Result<void> validateStateFields(
	const std::vector<StateField>& fields, std::string_view path);
[[nodiscard]] visionRuntime::core::Result<void> validateStateValue(
	const std::vector<StateField>& fields, const nlohmann::json& value,
	std::string_view path);
[[nodiscard]] visionRuntime::core::Result<void> validateStatePayload(
	const std::vector<StateField>& fields, std::string_view payload,
	std::string_view path);

[[nodiscard]] nlohmann::json describeStateField(const StateField& field);
[[nodiscard]] std::string_view stateValueTypeName(const StateField& field) noexcept;
[[nodiscard]] visionRuntime::core::Result<std::vector<StateField>> parseStateFields(
	const nlohmann::json& fields, std::string_view path);

} // namespace visionService::endpoints
