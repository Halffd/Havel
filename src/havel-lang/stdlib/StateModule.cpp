#include "StateModule.hpp"
#include "FormatModule.hpp"
#include "JsonValue.hpp"
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <filesystem>
#include <map>
#include <memory>

using json = nlohmann::json;
using havel::compiler::Value;
using havel::compiler::VMApi;

namespace {

// One persisted document per path. `cached` is the last read/write copy, so
// repeated state calls do not re-read the file and do not rewrite it when
// nothing changed.
struct StateStore {
    json cached = json::object();
    bool loaded = false;
    // File, and the format it is written in. The format comes from the path's
    // extension, an explicit state.use(name, format), or the module default
    // (TOML) - in that precedence order.
    std::string path;
    std::string format;
};

// A registered store keyed by the name scripts pass to state.use():
// `state.use("wm")` -> the handle keyed "wm".
struct StateRegistry {
    std::mutex mutex;
    // Store handles keyed by the name scripts pass to state.use(); the empty
    // name is the default store. Cache avoids re-reading the file per call.
    std::map<std::string, std::shared_ptr<StateStore>> stores;
};

// The directory a named store file lives in. Resolved on every call, not
// cached at registration, so a script that sets HAVEL_STATE_PATH (hvtest
// redirects it into a fixture dir this way) is honoured.
std::string stateDirectory() {
    // HAVEL_STATE_PATH wins when set and is treated as the state ROOT: the
    // named stores are its children. A not-yet-created root is used as given
    // rather than folded to its parent, so a fixture dir that saveFile creates
    // still holds every store. A path that is an EXISTING REGULAR FILE keeps
    // its legacy meaning (that file IS the default store), so its parent is
    // the root for named stores.
    const char *env = std::getenv("HAVEL_STATE_PATH");
    if (env && env[0]) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(env, ec))
            return std::filesystem::path(env).parent_path().string();
        return env;
    }
    const char *xdg = std::getenv("XDG_STATE_HOME");
    if (xdg && xdg[0]) {
        std::string s(xdg);
        while (!s.empty() && s.back() == '/') s.pop_back();
        if (!s.empty()) return (std::filesystem::path(s) / "havel").string();
    }
    const char *home = std::getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    return (std::filesystem::path(home) / ".local/state/havel").string();
}

// A store name resolves to a file and a format.
//   path-like  (has a separator, or a known format extension): used as given
//   otherwise: a file in the state directory, extension from the default
// The format is the extension's format when the extension names one, else the
// module default (TOML). An explicit format argument overrides the extension.
void resolveStore(const std::string &name, const std::string &explicitFormat,
                  std::string &path, std::string &format) {
    std::filesystem::path p(name);
    std::string fromPath = havel::stdlib::formatFromPath(name);
    bool isPath = name.find('/') != std::string::npos ||
                  name.find('\\') != std::string::npos;

    if (isPath) {
        // A real path is used verbatim. Its extension picks the format when it
        // names one; an explicit argument still wins.
        path = name;
        format = !explicitFormat.empty()  ? explicitFormat
                : !fromPath.empty()        ? fromPath
                                          : havel::stdlib::formatDefault();
        return;
    }

    // A bare store name always lives in the state directory, so a fixture root
    // (or a different XDG_STATE_HOME) moves every store at once. The format
    // comes from the explicit argument, else the extension already on the name
    // (so state.use("wm.yaml") is the state dir's wm.yaml), else the default.
    format = !explicitFormat.empty()
                 ? explicitFormat
                 : (!fromPath.empty() ? fromPath : havel::stdlib::formatDefault());
    std::string stem = !fromPath.empty() ? name.substr(0, name.size() - fromPath.size() - 1)
                                         : name;
    std::string ext = havel::stdlib::formatExtension(format);
    path = (std::filesystem::path(stateDirectory()) / (stem + ext)).string();
}

std::string dirForState(const std::string &name, const std::string &explicitFormat) {
    std::string path, format;
    resolveStore(name, explicitFormat, path, format);
    return path;
}

std::string defaultStatePath() {
    // The default store lives in the same directory the named stores use, so a
    // user who sets HAVEL_STATE_PATH moves every store at once.
    return (std::filesystem::path(stateDirectory()) /
            ("state" + havel::stdlib::formatExtension(havel::stdlib::formatDefault())))
        .string();
}

std::string formatOrDefault(const std::string &format) {
    return format.empty() ? havel::stdlib::formatDefault() : format;
}

bool loadFile(const VMApi &api, const std::string &path, const std::string &format, json &doc) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        doc = json::object();
        return true;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        doc = json::object();
        return true;
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    try {
        // FormatModule returns a Havel value; the store keeps its copy as json
        // so reads and the dotted-key walk do not reconvert per access.
        doc = havel::stdlib::valueToJson(
            api, havel::stdlib::formatParse(api, text, formatOrDefault(format)));
    } catch (...) {
        // Corrupt or truncated content must not break the caller: start clean
        // and let the next write replace the file wholesale.
        doc = json::object();
    }
    return true;
}

// Write via tmp + atomic rename so a crash mid-write cannot leave a torn
// file, and concurrent readers keep seeing the old inode.
bool saveFile(const VMApi &api, const std::string &path, const std::string &format,
              const json &data) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::string text;
    try {
        text = havel::stdlib::formatSerialize(api, havel::stdlib::jsonToValue(api, data),
                                              formatOrDefault(format));
    } catch (const std::exception &) {
        return false;
    }
    std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        if (!f.is_open()) return false;
        f << text << std::flush;
        if (!f.good()) return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

// Resolve the JSON node a dotted key names, creating the path.
// "wm.tiling.gap" walks/creates wm -> tiling -> gap. Each segment is an
// object: a key colliding with an existing scalar is overwritten rather than
// silently ignored, because the caller asked for that exact path.
json &resolveKey(json &root, const std::string &key) {
    if (key.empty()) return root;
    json *node = &root;
    size_t start = 0;
    std::string segment;
    for (;;) {
        size_t dot = key.find('.', start);
        segment = dot == std::string::npos ? key.substr(start)
                                           : key.substr(start, dot - start);
        if (!node->is_object()) *node = json::object();
        if (segment.empty()) {
            // "a..b" / leading dot: the whole key is one literal name, never
            // an empty segment.
            return (*node)[key];
        }
        if (dot == std::string::npos) return (*node)[segment];
        node = &(*node)[segment];
        start = dot + 1;
    }
}

// Load once, lazily: a read-heavy script pays one file read, not one per call.
json &document(const VMApi &api, StateStore &store) {
    if (!store.loaded) {
        loadFile(api, store.path, store.format, store.cached);
        store.loaded = true;
    }
    return store.cached;
}

std::shared_ptr<StateStore> storeFor(StateRegistry &registry, const std::string &name,
                                     const std::string &format) {
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.stores.find(name);
    if (it != registry.stores.end()) return it->second;
    auto store = std::make_shared<StateStore>();
    resolveStore(name, format, store->path, store->format);
    return registry.stores.emplace(name, store).first->second;
}

// Walk a dotted key without creating anything. Returns the leaf node, or
// nullptr when any segment is missing or is not an object. remove() walks the
// mutable form to drop a leaf in place, so both cv-qualifications walk
// natively rather than through one another.
template <typename Node>
Node *findKeyNode(Node &root, const std::string &key) {
    if (key.empty()) return &root;
    Node *node = &root;
    size_t start = 0;
    for (;;) {
        size_t dot = key.find('.', start);
        std::string segment = dot == std::string::npos
                                  ? key.substr(start)
                                  : key.substr(start, dot - start);
        if (segment.empty() || !node->is_object()) return nullptr;
        auto it = node->find(segment);
        if (it == node->end()) return nullptr;
        node = &(*it);
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return node;
}

const json *findKey(const json &root, const std::string &key) {
    return findKeyNode(root, key);
}

json *findKey(json &root, const std::string &key) { return findKeyNode(root, key); }

} // namespace

namespace havel::stdlib {

void registerStateModule(const VMApi &api) {
    auto registry = std::make_shared<StateRegistry>();

    // --- default store -------------------------------------------------
    // state.save(key, value) / state.load(key, default?) on the default store.
    // state.use("name") returns a handle bound to a NAMED store; its methods
    // take the store name from the receiver, so a script that keeps several
    // persisted documents app/WM config apart never mixes them.
    api.registerFunction("state.save", [api, registry](const std::vector<Value> &args) {
        if (args.size() < 2)
            throw std::runtime_error("state.save(key, value) requires 2 arguments");
        std::string key = api.resolveString(args[0]);
        auto store = storeFor(*registry, "", "");
        json &doc = document(api, *store);
        resolveKey(doc, key) = valueToJson(api, args[1]);
        saveFile(api, store->path, store->format, doc);
        return Value::makeNull();
    });

    api.registerFunction("state.load", [api, registry](const std::vector<Value> &args) {
        if (args.size() < 1)
            throw std::runtime_error("state.load(key) requires at least 1 argument");
        std::string key = api.resolveString(args[0]);
        auto store = storeFor(*registry, "", "");
        const json *node = findKey(document(api, *store), key);
        if (!node) {
            if (args.size() >= 2) return args[1];
            return Value::makeNull();
        }
        return jsonToValue(api, *node);
    });

    api.registerFunction("state.has", [api, registry](const std::vector<Value> &args) {
        if (args.size() < 1)
            throw std::runtime_error("state.has(key) requires 1 argument");
        auto store = storeFor(*registry, "", "");
        return Value::makeBool(findKey(document(api, *store), api.resolveString(args[0])) !=
                               nullptr);
    });

    api.registerFunction("state.remove", [api, registry](const std::vector<Value> &args) {
        if (args.size() < 1)
            throw std::runtime_error("state.remove(key) requires 1 argument");
        std::string key = api.resolveString(args[0]);
        auto store = storeFor(*registry, "", "");
        json &doc = document(api, *store);
        json *parent = &doc;
        std::string leaf = key;
        size_t dot = key.rfind('.');
        if (dot != std::string::npos && dot + 1 < key.size()) {
            json *n = findKey(doc, key.substr(0, dot));
            if (!n || !n->is_object()) return Value::makeBool(false);
            parent = n;
            leaf = key.substr(dot + 1);
        }
        if (!parent->is_object() || !parent->contains(leaf))
            return Value::makeBool(false);
        parent->erase(leaf);
        saveFile(api, store->path, store->format, doc);
        return Value::makeBool(true);
    });

    api.registerFunction("state.keys", [api, registry](const std::vector<Value> &args) {
        auto store = storeFor(*registry, "", "");
        json &doc = document(api, *store);
        const json *node = args.empty() ? &doc : findKey(doc, api.resolveString(args[0]));
        if (!node) node = &doc;
        auto arr = api.makeArray();
        if (node->is_object())
            for (auto it = node->begin(); it != node->end(); ++it)
                api.push(arr, api.makeString(it.key()));
        return arr;
    });

    api.registerFunction("state.clear", [api, registry](const std::vector<Value> &) {
        auto store = storeFor(*registry, "", "");
        store->cached = json::object();
        store->loaded = true;
        saveFile(api, store->path, store->format, store->cached);
        return Value::makeNull();
    });

    // --- named stores --------------------------------------------------
    // state.use(name?, format?) -> handle object bound to a named store. Empty
    // name gives the default store; a name containing '/' or ending in a known
    // format extension is a file path. The format is a second option:
    //   state.use("wm")            -> <state-dir>/wm.toml   (default format)
    //   state.use("wm", "json")    -> <state-dir>/wm.json, content is JSON
    //   state.use("wm.json")       -> exactly wm.json, content is JSON
    //   state.use("wm.ini")        -> exactly wm.ini,  content is INI
    api.registerFunction("state.use", [api, registry](const std::vector<Value> &args) {
        std::string name;
        std::string format;
        if (!args.empty() && !args[0].isNull()) name = api.resolveString(args[0]);
        if (args.size() >= 2 && !args[1].isNull()) format = api.resolveString(args[1]);
        auto store = storeFor(*registry, name, format);
        auto handle = api.makeObject();
        // Mark the handle as a class-prototype object: CALL_METHOD prepends
        // the receiver for __class objects, which is what lets
        // `handle.save(key, value)` reach state._saveTo with the handle as
        // args[0]. Without the marker the field is dispatched module-style
        // with NO receiver, so every method saw args[0] as its key. Same
        // convention HotkeyModule's rebuilt hotkey objects use.
        api.setField(handle, "__class", api.makeString("StateStore"));
        // The store name and format are carried ON the handle so every method
        // reads the same registry by name: one implementation per method, not
        // one per handle, and the bound store cannot go stale.
        api.setField(handle, "__store", api.makeString(name));
        api.setField(handle, "__format", api.makeString(format));
        api.setField(handle, "save", api.makeFunctionRef("state._saveTo"));
        api.setField(handle, "load", api.makeFunctionRef("state._loadFrom"));
        api.setField(handle, "has", api.makeFunctionRef("state._hasIn"));
        api.setField(handle, "remove", api.makeFunctionRef("state._removeFrom"));
        api.setField(handle, "keys", api.makeFunctionRef("state._keysIn"));
        api.setField(handle, "clear", api.makeFunctionRef("state._clearIn"));
        api.setField(handle, "merge", api.makeFunctionRef("state._mergeIn"));
        api.setField(handle, "format", api.makeString(store->format));
        api.setField(handle, "path", api.makeString(store->path));
        return handle;
    });

    // Handle methods. The receiver (args[0]) is the handle object, so its
    // __store field names the store; the remaining args are the public ones.
    auto storeNameOf = [api](const std::vector<Value> &args) -> std::string {
        if (args.empty() || !args[0].isObjectId()) return "";
        Value nameVal = api.getField(args[0], "__store");
        return nameVal.isNull() ? std::string() : api.resolveString(nameVal);
    };
    auto formatOf = [api](const std::vector<Value> &args) -> std::string {
        if (args.empty() || !args[0].isObjectId()) return "";
        Value val = api.getField(args[0], "__format");
        return val.isNull() ? std::string() : api.resolveString(val);
    };

    api.registerFunction("state._saveTo",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            if (args.size() < 3)
                throw std::runtime_error("handle.save(key, value) requires 2 arguments");
            std::string key = api.resolveString(args[1]);
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            json &doc = document(api, *store);
            resolveKey(doc, key) = valueToJson(api, args[2]);
            saveFile(api, store->path, store->format, doc);
            return Value::makeNull();
        });

    api.registerFunction("state._loadFrom",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            if (args.size() < 2)
                throw std::runtime_error("handle.load(key) requires at least 1 argument");
            std::string key = api.resolveString(args[1]);
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            const json *node = findKey(document(api, *store), key);
            if (!node) {
                if (args.size() >= 3) return args[2];
                return Value::makeNull();
            }
            return jsonToValue(api, *node);
        });

    api.registerFunction("state._hasIn",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            if (args.size() < 2)
                throw std::runtime_error("handle.has(key) requires 1 argument");
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            return Value::makeBool(
                findKey(document(api, *store), api.resolveString(args[1])) != nullptr);
        });

    api.registerFunction("state._removeFrom",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            if (args.size() < 2)
                throw std::runtime_error("handle.remove(key) requires 1 argument");
            std::string key = api.resolveString(args[1]);
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            json &doc = document(api, *store);
            json *parent = &doc;
            std::string leaf = key;
            size_t dot = key.rfind('.');
            if (dot != std::string::npos && dot + 1 < key.size()) {
                json *n = findKey(doc, key.substr(0, dot));
                if (!n || !n->is_object()) return Value::makeBool(false);
                parent = n;
                leaf = key.substr(dot + 1);
            }
            if (!parent->is_object() || !parent->contains(leaf))
                return Value::makeBool(false);
            parent->erase(leaf);
            saveFile(api, store->path, store->format, doc);
            return Value::makeBool(true);
        });

    api.registerFunction("state._keysIn",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            json &doc = document(api, *store);
            const json *node =
                args.size() >= 2 ? findKey(doc, api.resolveString(args[1])) : &doc;
            if (!node) node = &doc;
            auto arr = api.makeArray();
            if (node->is_object())
                for (auto it = node->begin(); it != node->end(); ++it)
                    api.push(arr, api.makeString(it.key()));
            return arr;
        });

    api.registerFunction("state._clearIn",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            store->cached = json::object();
            store->loaded = true;
            saveFile(api, store->path, store->format, store->cached);
            return Value::makeNull();
        });

    // handle.merge(key, value) -> set without clobbering sibling values
    // (shallow merge of objects; non-object values are replaced).
    api.registerFunction("state._mergeIn",
        [api, registry, storeNameOf, formatOf](const std::vector<Value> &args) {
            if (args.size() < 3)
                throw std::runtime_error("handle.merge(key, value) requires 2 arguments");
            std::string key = api.resolveString(args[1]);
            auto store = storeFor(*registry, storeNameOf(args), formatOf(args));
            json &doc = document(api, *store);
            json &node = resolveKey(doc, key);
            json incoming = valueToJson(api, args[2]);
            if (node.is_object() && incoming.is_object()) {
                for (auto it = incoming.begin(); it != incoming.end(); ++it)
                    node[it.key()] = it.value();
            } else {
                node = incoming;
            }
            saveFile(api, store->path, store->format, doc);
            return Value::makeNull();
        });

    // --- inspection ----------------------------------------------------
    // state.path(name?, format?) -> the file a store resolves to. Resolved
    // fresh, not from the registry: a script that moved HAVEL_STATE_PATH
    // mid-run sees the new location, and asking for a path never creates a
    // store.
    api.registerFunction("state.path", [api](const std::vector<Value> &args) {
        std::string name;
        std::string format;
        if (!args.empty() && !args[0].isNull()) name = api.resolveString(args[0]);
        if (args.size() >= 2 && !args[1].isNull()) format = api.resolveString(args[1]);
        return api.makeString(dirForState(name, format));
    });

    // state.exists(name?, format?) -> whether the store's file exists on disk.
    // Lets a first-run script branch before it writes anything.
    api.registerFunction("state.exists", [api](const std::vector<Value> &args) {
        std::string name;
        std::string format;
        if (!args.empty() && !args[0].isNull()) name = api.resolveString(args[0]);
        if (args.size() >= 2 && !args[1].isNull()) format = api.resolveString(args[1]);
        std::error_code ec;
        return Value::makeBool(
            std::filesystem::exists(dirForState(name, format), ec));
    });

    // state.flush() -> persist every cached store without changing it. Useful
    // at the end of a long run, or before a mode that reads the file back.
    api.registerFunction("state.flush", [api, registry](const std::vector<Value> &) {
        std::lock_guard<std::mutex> lock(registry->mutex);
        for (auto &[name, store] : registry->stores)
            if (store->loaded) saveFile(api, store->path, store->format, store->cached);
        return Value::makeNull();
    });

    // state.formats() -> the formats this build can read and write. A format
    // that is not compiled in is absent, so a script can degrade instead of
    // guessing.
    api.registerFunction("state.formats", [api](const std::vector<Value> &) {
        auto arr = api.makeArray();
        api.push(arr, api.makeString("json"));
        api.push(arr, api.makeString("ini"));
#ifdef HAVEL_WITH_TOML
        api.push(arr, api.makeString("toml"));
#endif
#ifdef HAVEL_WITH_YAML
        api.push(arr, api.makeString("yaml"));
#endif
        return arr;
    });

    auto stateObj = api.makeObject();
    api.setField(stateObj, "use", api.makeFunctionRef("state.use"));
    api.setField(stateObj, "save", api.makeFunctionRef("state.save"));
    api.setField(stateObj, "load", api.makeFunctionRef("state.load"));
    api.setField(stateObj, "has", api.makeFunctionRef("state.has"));
    api.setField(stateObj, "remove", api.makeFunctionRef("state.remove"));
    api.setField(stateObj, "keys", api.makeFunctionRef("state.keys"));
    api.setField(stateObj, "clear", api.makeFunctionRef("state.clear"));
    api.setField(stateObj, "path", api.makeFunctionRef("state.path"));
    api.setField(stateObj, "exists", api.makeFunctionRef("state.exists"));
    api.setField(stateObj, "flush", api.makeFunctionRef("state.flush"));
    api.setField(stateObj, "formats", api.makeFunctionRef("state.formats"));
    api.setGlobal("state", stateObj);
}

} // namespace havel::stdlib

#ifdef HAVEL_MODULE_PLUGIN
#include "c/ModulePlugin.h"

HAVEL_MODULE_PLUGIN_IMPL(state, "1.0.0", "Persistent state storage stdlib module",
    havel::stdlib::registerStateModule(*api);
)
#endif