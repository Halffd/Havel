#include "FormatModule.hpp"
#include "JsonValue.hpp"
#include <nlohmann/json.hpp>

#include <cctype>
#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef HAVEL_WITH_TOML
#include <toml++/toml.hpp>
#endif

#ifdef HAVEL_WITH_YAML
#include <yaml-cpp/yaml.h>
#endif

using havel::compiler::Value;
using havel::compiler::VMApi;

namespace havel::stdlib {
namespace {

using json = nlohmann::json;

std::string lower(std::string s) {
    for (auto &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string stripDot(std::string ext) {
    while (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
    return lower(std::move(ext));
}

// Classify a bare scalar. INI and YAML both carry scalars as untyped text, so
// both use this: a digit string must come back an int, not a string.
json scalarFromText(const std::string &s) {
    size_t start = 0, end = s.size();
    while (start < end && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    std::string t = s.substr(start, end - start);
    if (t.empty()) return json();
    if (t == "true" || t == "True" || t == "TRUE") return true;
    if (t == "false" || t == "False" || t == "FALSE") return false;
    if (t == "null" || t == "~") return json();
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        try {
            size_t pos = 0;
            long long v = std::stoll(t, &pos, 16);
            if (pos == t.size()) return v;
        } catch (...) {
        }
    }
    {
        std::istringstream is(t);
        int64_t i = 0;
        is >> i;
        if (!is.fail() && is.eof()) return i;
    }
    {
        std::istringstream is(t);
        double d = 0.0;
        is >> d;
        if (!is.fail() && is.eof()) return d;
    }
    return t;
}

std::string iniScalar(const json &v) {
    if (v.is_null()) return "";
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
    if (v.is_number_float()) {
        std::ostringstream os;
        os << v.get<double>();
        return os.str();
    }
    if (v.is_string()) return v.get<std::string>();
    return v.dump();
}

// Insert `value` at a dot-separated path inside `root`, creating the objects.
void insertIniKey(json &root, const std::string &key, const json &value) {
    json *node = &root;
    size_t start = 0;
    while (true) {
        size_t dot = key.find('.', start);
        std::string segment =
            dot == std::string::npos ? key.substr(start) : key.substr(start, dot - start);
        if (segment.empty()) {
            // Leading/trailing dot: use the key whole rather than an empty name.
            if (!node->is_object()) *node = json::object();
            (*node)[key] = value;
            return;
        }
        if (!node->is_object()) *node = json::object();
        if (dot == std::string::npos) {
            (*node)[segment] = value;
            return;
        }
        node = &(*node)[segment];
        start = dot + 1;
    }
}

void emitIniSection(std::string &out, const json &section, const std::string &prefix) {
    for (auto it = section.begin(); it != section.end(); ++it) {
        std::string key = prefix.empty() ? it.key() : prefix + "." + it.key();
        const json &v = it.value();
        if (v.is_object()) {
            emitIniSection(out, v, key);
        } else if (v.is_array()) {
            std::string joined;
            for (const auto &item : v) {
                if (!joined.empty()) joined += ",";
                joined += iniScalar(item);
            }
            out += key + " = " + joined + "\n";
        } else {
            out += key + " = " + iniScalar(v) + "\n";
        }
    }
}

std::string serializeIni(const json &document) {
    // One [section] per top-level object; bare scalars first so a file with
    // both stays parseable.
    std::string out;
    if (!document.is_object()) return out;
    for (auto it = document.begin(); it != document.end(); ++it)
        if (!it.value().is_object()) out += it.key() + " = " + iniScalar(it.value()) + "\n";
    for (auto it = document.begin(); it != document.end(); ++it) {
        if (!it.value().is_object()) continue;
        out += "\n[" + it.key() + "]\n";
        emitIniSection(out, it.value(), std::string());
    }
    return out;
}

// A comma anywhere in an INI value means an array; an empty array stays empty.
json parseIniValue(const std::string &value) {
    if (value.find(',') == std::string::npos) return scalarFromText(value);
    if (value.empty()) return json::array();
    json arr = json::array();
    size_t start = 0;
    while (start <= value.size()) {
        size_t comma = value.find(',', start);
        if (comma == std::string::npos) comma = value.size();
        arr.push_back(scalarFromText(value.substr(start, comma - start)));
        if (comma == value.size()) break;
        start = comma + 1;
    }
    return arr;
}

json parseIni(const std::string &text) {
    json root = json::object();
    std::string section;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        size_t begin = 0;
        while (begin < line.size() && (line[begin] == ' ' || line[begin] == '\t')) ++begin;
        size_t last = line.size();
        while (last > begin &&
               (line[last - 1] == ' ' || line[last - 1] == '\t' || line[last - 1] == '\r'))
            --last;
        if (begin == last || line[begin] == ';' || line[begin] == '#') continue;
        if (line[begin] == '[') {
            size_t close = line.find(']', begin);
            if (close == std::string::npos)
                throw std::runtime_error("ini: unterminated section header: " + line);
            section = line.substr(begin + 1, close - begin - 1);
            continue;
        }
        size_t eq = line.find('=', begin);
        if (eq == std::string::npos)
            throw std::runtime_error("ini: expected key = value: " + line);
        std::string key = line.substr(begin, eq - begin);
        std::string value = line.substr(eq + 1, last - eq - 1);
        json *node = &root;
        if (!section.empty()) {
            if (!root.is_object()) root = json::object();
            if (!root.contains(section) || !root[section].is_object()) root[section] = json::object();
            node = &root[section];
        }
        insertIniKey(*node, key, parseIniValue(value));
    }
    return root;
}

#ifdef HAVEL_WITH_TOML

// Push a json scalar onto a toml array. `toml::array::push_back` is templated
// on the value type, so each branch supplies its own. TOML has no null, which
// becomes "" so the item survives rather than the whole array being dropped.
void pushTomlArrayItem(toml::array &arr, const json &v) {
    if (v.is_boolean()) arr.push_back(toml::value(v.get<bool>()));
    else if (v.is_number_integer()) arr.push_back(toml::value(v.get<int64_t>()));
    else if (v.is_number_unsigned())
        arr.push_back(toml::value(static_cast<int64_t>(v.get<uint64_t>())));
    else if (v.is_number_float()) arr.push_back(toml::value(v.get<double>()));
    else if (v.is_string()) arr.push_back(toml::value(v.get<std::string>()));
    else arr.push_back(toml::value(v.dump()));
}

// A json scalar as a toml table entry's value: `insert_or_assign` is also
// templated on the value type, so the same dispatch applies at the table level.
void assignTomlValue(toml::table &table, const std::string &key, const json &v) {
    if (v.is_boolean()) table.insert_or_assign(key, toml::value(v.get<bool>()));
    else if (v.is_number_integer()) table.insert_or_assign(key, toml::value(v.get<int64_t>()));
    else if (v.is_number_unsigned())
        table.insert_or_assign(key, toml::value(static_cast<int64_t>(v.get<uint64_t>())));
    else if (v.is_number_float()) table.insert_or_assign(key, toml::value(v.get<double>()));
    else if (v.is_string()) table.insert_or_assign(key, toml::value(v.get<std::string>()));
    else table.insert_or_assign(key, toml::value(std::string{}));
}

// toml++ v3: build a TOML table from the json tree. A json array of objects
// becomes an array of tables ([[key]]), which is the TOML representation.
toml::table jsonToToml(const json &value) {
    toml::table table;
    if (!value.is_object()) return table;
    for (auto it = value.begin(); it != value.end(); ++it) {
        const json &v = it.value();
        if (v.is_array()) {
            toml::array arr;
            for (const auto &item : v) {
                if (item.is_object()) {
                    // An object inside an array is TOML's [[key]] table array.
                    arr.push_back(jsonToToml(item));
                } else if (item.is_array()) {
                    // A nested array has no TOML representation; flatten it so
                    // the scalars survive rather than the key being dropped.
                    for (const auto &inner : item) pushTomlArrayItem(arr, inner);
                } else {
                    pushTomlArrayItem(arr, item);
                }
            }
            table.insert_or_assign(it.key(), std::move(arr));
        } else if (v.is_object()) {
            table.insert_or_assign(it.key(), jsonToToml(v));
        } else {
            assignTomlValue(table, it.key(), v);
        }
    }
    return table;
}

// toml++ parses directly into a table, and emits JSON itself
// (json_formatter), which is the library's own lossless text form of that
// tree. Parse therefore goes toml text -> table -> JSON text -> json, and
// serialize goes json -> table -> TOML text. Datetimes come through as
// strings, the documented mapping for a format JSON has no native type for.
std::string tomlTableToJsonText(const toml::table &table) {
    std::ostringstream os;
    os << toml::json_formatter(table);
    return os.str();
}

std::string tomlTableToTomlText(const toml::table &table) {
    std::ostringstream os;
    os << table;
    return os.str();
}

#endif // HAVEL_WITH_TOML

#ifdef HAVEL_WITH_YAML

YAML::Node jsonToYaml(const json &value) {
    if (value.is_null()) return YAML::Node(YAML::NodeType::Null);
    if (value.is_boolean()) return YAML::Node(value.get<bool>());
    if (value.is_number_integer())
        return YAML::Node(static_cast<long long>(value.get<int64_t>()));
    if (value.is_number_unsigned())
        return YAML::Node(static_cast<unsigned long long>(value.get<uint64_t>()));
    if (value.is_number_float()) return YAML::Node(value.get<double>());
    if (value.is_string()) return YAML::Node(value.get<std::string>());
    if (value.is_array()) {
        YAML::Node node(YAML::NodeType::Sequence);
        for (const auto &item : value) node.push_back(jsonToYaml(item));
        return node;
    }
    if (value.is_object()) {
        YAML::Node node(YAML::NodeType::Map);
        for (auto it = value.begin(); it != value.end(); ++it)
            node.force_insert(it.key(), jsonToYaml(it.value()));
        return node;
    }
    return YAML::Node();
}

json yamlToJson(const YAML::Node &node) {
    if (node.IsNull()) return json();
    if (node.IsMap()) {
        json out = json::object();
        for (const auto &item : node) out[item.first.as<std::string>()] = yamlToJson(item.second);
        return out;
    }
    if (node.IsSequence()) {
        json out = json::array();
        for (const auto &item : node) out.push_back(yamlToJson(item));
        return out;
    }
    return scalarFromText(node.Scalar());
}

#endif // HAVEL_WITH_YAML

} // namespace

std::string formatExtension(const std::string &format) {
    std::string f = stripDot(format);
    if (f == "toml") return ".toml";
    if (f == "ini" || f == "cfg") return ".ini";
    if (f == "yaml" || f == "yml") return ".yaml";
    if (f == "json") return ".json";
    return "";
}

std::string formatFromPath(const std::string &path) {
    size_t slash = static_cast<size_t>(-1);
    for (size_t i = 0; i < path.size(); ++i)
        if (path[i] == '/' || path[i] == '\\') slash = i;
    size_t dot = static_cast<size_t>(-1);
    for (size_t i = slash + 1; i < path.size(); ++i)
        if (path[i] == '.') dot = i;
    if (dot == static_cast<size_t>(-1)) return "";
    std::string ext = stripDot(path.substr(dot + 1));
    if (ext == "yml" || ext == "yaml") return "yaml";
    if (ext == "cfg" || ext == "ini") return "ini";
    if (ext == "toml" || ext == "json") return ext;
    return "";
}

std::string formatDefault() {
    // Explicit override wins, so a deployment can standardize on one format
    // without editing scripts.
    const char *env = std::getenv("HAVEL_FORMAT");
    if (env && env[0]) {
        std::string f = lower(env);
        if (f == "yaml" || f == "yml") return "yaml";
        if (f == "ini" || f == "cfg") return "ini";
        if (f == "toml" || f == "json") return f;
    }
    return "toml";
}

std::string formatSerialize(const VMApi &api, const Value &value, const std::string &format) {
    const std::string f = format.empty() ? formatDefault() : stripDot(format);
    const json document = valueToJson(api, value);

    if (f == "json") return document.dump(2);
    if (f == "ini") return serializeIni(document);

#ifdef HAVEL_WITH_TOML
    if (f == "toml") return tomlTableToTomlText(jsonToToml(document));
#endif

#ifdef HAVEL_WITH_YAML
    if (f == "yaml") {
        YAML::Emitter emitter;
        emitter << jsonToYaml(document);
        return std::string(emitter.c_str()) + "\n";
    }
#endif

    throw std::runtime_error("format '" + f + "' is not compiled into this build");
}

Value formatParse(const VMApi &api, const std::string &text, const std::string &format) {
    const std::string f = format.empty() ? formatDefault() : stripDot(format);

    if (f == "json") {
        try {
            return jsonToValue(api, json::parse(text));
        } catch (const std::exception &e) {
            throw std::runtime_error(std::string("json: ") + e.what());
        }
    }
    if (f == "ini") return jsonToValue(api, parseIni(text));

#ifdef HAVEL_WITH_TOML
    if (f == "toml") {
        try {
            const json parsed = json::parse(tomlTableToJsonText(toml::parse(text)));
            return jsonToValue(api, parsed);
        } catch (const toml::parse_error &e) {
            throw std::runtime_error("toml: " + std::to_string(e.source().begin.line) + ":" +
                                     std::to_string(e.source().begin.column) + ": " +
                                     std::string(e.description()));
        }
    }
#endif

#ifdef HAVEL_WITH_YAML
    if (f == "yaml") {
        try {
            return jsonToValue(api, yamlToJson(YAML::Load(text)));
        } catch (const YAML::Exception &e) {
            throw std::runtime_error(std::string("yaml: ") + e.what());
        }
    }
#endif

    throw std::runtime_error("format '" + f + "' is not compiled into this build");
}

} // namespace havel::stdlib