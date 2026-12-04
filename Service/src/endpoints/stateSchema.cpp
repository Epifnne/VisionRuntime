#include "endpoints/stateSchema.hpp"
#include "logs/logger.hpp"

#include <cmath>
#include <unordered_set>

namespace visionService::endpoints {
namespace core = visionRuntime::core;
namespace {

core::Result<void> invalid(const std::string& path, std::string message) {
	auto status = core::Status::error(core::StatusCode::InvalidArgument,
		path + ": " + std::move(message));
	visionRuntime::logs::report(status);
	return core::Result<void>::failure(std::move(status));
}

core::Result<void> validateNode(const StateField& field, const std::string& path,
	const nlohmann::json* value);

core::Result<void> validateObject(const std::vector<StateField>& fields,
	const std::string& path, const nlohmann::json* value) {
	if (fields.empty()) {
		return invalid(path, "state object requires at least one declared field");
	}
	std::unordered_set<std::string> names;
	for (const auto& field : fields) {
		const auto childPath = path + "." + field.name;
		if (field.name.empty() || !names.insert(field.name).second) {
			return invalid(childPath, "state field names must be nonempty and unique");
		}
		auto declared = validateNode(field, childPath, nullptr);
		if (!declared) return declared;
	}
	if (!value) return core::Result<void>::success();
	if (!value->is_object()) return invalid(path, "expected object");
	for (const auto& field : fields) {
		const auto childPath = path + "." + field.name;
		const auto found = value->find(field.name);
		if (found == value->end()) return invalid(childPath, "missing declared field");
		auto valid = validateNode(field, childPath, &*found);
		if (!valid) return valid;
	}
	for (const auto& [name, child] : value->items()) {
		static_cast<void>(child);
		if (!names.contains(name)) return invalid(path + "." + name, "undeclared field");
	}
	return core::Result<void>::success();
}

core::Result<void> validateNode(const StateField& field, const std::string& path,
	const nlohmann::json* value) {
	switch (field.kind) {
	case StateValueKind::Scalar:
		if (!field.properties.empty() || !field.items.empty()) {
			return invalid(path, "scalar schema cannot have properties or items");
		}
		switch (field.type) {
		case ParameterType::Text:
		case ParameterType::Integer:
		case ParameterType::Decimal:
		case ParameterType::Flag:
			break;
		default:
			return invalid(path, "unknown scalar state type");
		}
		break;
	case StateValueKind::Object: {
		if (!field.items.empty()) return invalid(path, "object schema cannot have items");
		auto declared = validateObject(field.properties, path, nullptr);
		if (!declared) return declared;
		break;
	}
	case StateValueKind::Array: {
		if (!field.properties.empty() || field.items.size() != 1 ||
			!field.items.front().name.empty()) {
			return invalid(path, "array schema requires exactly one unnamed item schema");
		}
		auto declared = validateNode(field.items.front(), path + "[]", nullptr);
		if (!declared) return declared;
		break;
	}
	default:
		return invalid(path, "unknown state schema kind");
	}
	if (!value) return core::Result<void>::success();
	if (value->is_null()) {
		return field.nullable ? core::Result<void>::success() :
			invalid(path, "null is not allowed");
	}
	if (field.kind == StateValueKind::Object) {
		return validateObject(field.properties, path, value);
	}
	if (field.kind == StateValueKind::Array) {
		if (!value->is_array()) return invalid(path, "expected array");
		for (std::size_t index = 0; index < value->size(); ++index) {
			auto valid = validateNode(field.items.front(),
				path + "[" + std::to_string(index) + "]", &(*value)[index]);
			if (!valid) return valid;
		}
		return core::Result<void>::success();
	}
	if (value->is_number_float() && !std::isfinite(value->get<double>())) {
		return invalid(path, "numeric state value must be finite");
	}
	bool valid = false;
	switch (field.type) {
	case ParameterType::Text: valid = value->is_string(); break;
	case ParameterType::Flag: valid = value->is_boolean(); break;
	case ParameterType::Integer: valid = value->is_number_integer(); break;
	case ParameterType::Decimal: valid = value->is_number(); break;
	}
	return valid ? core::Result<void>::success() :
		invalid(path, "expected " + std::string(parameterTypeName(field.type)));
}

core::Result<void> parseNode(const nlohmann::json& descriptor, StateField& field,
	const std::string& path) {
	if (!descriptor.is_object() || !descriptor.contains("valueType") ||
		!descriptor.at("valueType").is_string()) {
		return invalid(path, "state schema requires a valueType");
	}
	for (const auto* text : {"description", "unit"}) {
		if (descriptor.contains(text) && !descriptor.at(text).is_string()) {
			return invalid(path, std::string(text) + " must be text");
		}
	}
	field.description = descriptor.value("description", std::string{});
	field.unit = descriptor.value("unit", std::string{});
	if (descriptor.contains("nullable")) {
		if (!descriptor.at("nullable").is_boolean()) {
			return invalid(path, "nullable must be a boolean");
		}
		field.nullable = descriptor.at("nullable").get<bool>();
	}
	const auto type = descriptor.at("valueType").get<std::string>();
	if (type == "object") {
		field.kind = StateValueKind::Object;
		if (!descriptor.contains("properties") || descriptor.contains("items")) {
			return invalid(path, "object schema requires properties and no items");
		}
		auto properties = parseStateFields(descriptor.at("properties"), path);
		if (!properties) return core::Result<void>::failure(properties.status());
		field.properties = std::move(properties).value();
	} else if (type == "array") {
		field.kind = StateValueKind::Array;
		if (!descriptor.contains("items") || descriptor.contains("properties")) {
			return invalid(path, "array schema requires items and no properties");
		}
		field.items.emplace_back();
		auto item = parseNode(descriptor.at("items"), field.items.front(), path + "[]");
		if (!item) return item;
	} else {
		if (descriptor.contains("properties") || descriptor.contains("items")) {
			return invalid(path, "scalar schema cannot have properties or items");
		}
		if (type == "text") field.type = ParameterType::Text;
		else if (type == "flag") field.type = ParameterType::Flag;
		else if (type == "integer") field.type = ParameterType::Integer;
		else if (type == "decimal") field.type = ParameterType::Decimal;
		else return invalid(path, "unknown state valueType: " + type);
	}
	return validateNode(field, path, nullptr);
}

} // namespace

core::Result<void> validateStateFields(
	const std::vector<StateField>& fields, std::string_view path) {
	return validateObject(fields, std::string(path), nullptr);
}

core::Result<void> validateStateValue(const std::vector<StateField>& fields,
	const nlohmann::json& value, std::string_view path) {
	return validateObject(fields, std::string(path), &value);
}

core::Result<void> validateStatePayload(const std::vector<StateField>& fields,
	std::string_view payload, std::string_view path) {
	auto declared = validateStateFields(fields, path);
	if (!declared) return declared;
	try {
		return validateStateValue(fields, nlohmann::json::parse(payload), path);
	} catch (const nlohmann::json::exception& exception) {
		return invalid(std::string(path), std::string("invalid state JSON: ") + exception.what());
	}
}

std::string_view stateValueTypeName(const StateField& field) noexcept {
	if (field.kind == StateValueKind::Object) return "object";
	if (field.kind == StateValueKind::Array) return "array";
	return parameterTypeName(field.type);
}

nlohmann::json describeStateField(const StateField& field) {
	nlohmann::json descriptor{{"valueType", std::string(stateValueTypeName(field))}};
	if (field.kind == StateValueKind::Object) {
		descriptor["properties"] = nlohmann::json::object();
		for (const auto& child : field.properties) {
			descriptor["properties"][child.name] = describeStateField(child);
		}
	} else if (field.kind == StateValueKind::Array) {
		descriptor["items"] = describeStateField(field.items.at(0));
	}
	if (field.nullable) descriptor["nullable"] = true;
	if (!field.description.empty()) descriptor["description"] = field.description;
	if (!field.unit.empty()) descriptor["unit"] = field.unit;
	return descriptor;
}

core::Result<std::vector<StateField>> parseStateFields(
	const nlohmann::json& fields, std::string_view path) {
	if (!fields.is_object()) {
		auto error = invalid(std::string(path), "state fields must be an object");
		return core::Result<std::vector<StateField>>::failure(error.status());
	}
	std::vector<StateField> result;
	for (const auto& [name, descriptor] : fields.items()) {
		StateField field{.name = name};
		auto parsed = parseNode(descriptor, field, std::string(path) + "." + name);
		if (!parsed) return core::Result<std::vector<StateField>>::failure(parsed.status());
		result.push_back(std::move(field));
	}
	auto valid = validateStateFields(result, path);
	if (!valid) return core::Result<std::vector<StateField>>::failure(valid.status());
	return core::Result<std::vector<StateField>>::success(std::move(result));
}

} // namespace visionService::endpoints
