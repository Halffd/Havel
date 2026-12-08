#include "JsonValue.hpp"
#include <stdexcept>

using havel::compiler::Value;
using havel::compiler::VMApi;

namespace havel::stdlib {

void registerJsonNativeModule(const VMApi &api) {
    api.registerFunction("json_native.parse", [api](const std::vector<Value> &args) {
        if (args.size() != 1 ||
            (!args[0].isStringId() && !args[0].isStringValId()))
            throw std::runtime_error("json_native.parse(source) requires one string");
        try {
            return jsonToValue(api, nlohmann::json::parse(api.resolveString(args[0])));
        } catch (const nlohmann::json::exception &) {
            return Value::makeNull();
        }
    });

    auto exports = api.makeObject();
    api.setField(exports, "parse", api.makeFunctionRef("json_native.parse"));
    api.setGlobal("json_native", exports);
}

} // namespace havel::stdlib

#ifdef HAVEL_MODULE_PLUGIN
#include "c/ModulePlugin.h"

HAVEL_MODULE_PLUGIN_IMPL(json_native, "1.0.0", "Native JSON parser",
    havel::stdlib::registerJsonNativeModule(*api);
)
#endif
