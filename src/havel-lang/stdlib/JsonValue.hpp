#pragma once

#include "../compiler/vm/VMApi.hpp"
#include <nlohmann/json.hpp>

namespace havel::stdlib {

inline nlohmann::json valueToJson(const compiler::VMApi &api,
                                  const compiler::Value &value) {
    using nlohmann::json;
    if (value.isNull()) return nullptr;
    if (value.isBool()) return value.asBool();
    if (value.isInt()) return value.asInt();
    if (value.isDouble()) return value.asDouble();
    if (value.isStringId() || value.isStringValId())
        return api.resolveString(value);
    if (value.isObjectId()) {
        json object = json::object();
        for (const auto &key : api.getObjectKeys(value))
            object[key] = valueToJson(api, api.getField(value, key));
        return object;
    }
    if (value.isArrayId()) {
        json array = json::array();
        const uint32_t length = api.length(value);
        for (uint32_t i = 0; i < length; ++i)
            array.push_back(valueToJson(api, api.getAt(value, i)));
        return array;
    }
    return nullptr;
}

inline compiler::Value jsonToValue(const compiler::VMApi &api,
                                   const nlohmann::json &value) {
    using compiler::Value;
    if (value.is_null()) return Value::makeNull();
    if (value.is_boolean()) return Value::makeBool(value.get<bool>());
    if (value.is_number_integer()) return Value::makeInt(value.get<int64_t>());
    if (value.is_number_unsigned())
        return Value::makeInt(static_cast<int64_t>(value.get<uint64_t>()));
    if (value.is_number_float()) return Value::makeDouble(value.get<double>());
    if (value.is_string()) return api.makeString(value.get<std::string>());
    if (value.is_object()) {
        auto object = api.makeObject();
        for (auto it = value.begin(); it != value.end(); ++it)
            api.setField(object, it.key(), jsonToValue(api, it.value()));
        return object;
    }
    if (value.is_array()) {
        auto array = api.makeArray();
        for (const auto &item : value)
            api.push(array, jsonToValue(api, item));
        return array;
    }
    return Value::makeNull();
}

} // namespace havel::stdlib
