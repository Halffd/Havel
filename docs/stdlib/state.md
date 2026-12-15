---
title: "State Module"
description: "Persistent storage in TOML, INI, YAML, or JSON: named stores, nested keys, defaults, and merge for scripts, UI apps, and WM configs."
---

# State Module

```hv
use state
```

**Source**: `src/havel-lang/stdlib/StateModule.cpp` (C++ host functions)
+ `src/havel-lang/stdlib/FormatModule.cpp` (format serializer)

Persistent key-value storage. Every script, UI app, and WM config gets its
own document, so state never collides across programs.

---

## Formats

Four formats, one code path. **TOML is the default.**

| Format | Extension | Reads | Writes |
|--------|-----------|-------|--------|
| TOML (default) | `.toml` | yes | yes |
| INI | `.ini`, `.cfg` | yes | yes |
| YAML | `.yaml`, `.yml` | yes | yes |
| JSON | `.json` | yes | yes |

TOML and YAML are optional build dependencies (`toml++`, `yaml-cpp`); INI
and JSON are always available. `state.formats()` reports what this build
supports, and a store asked for a format that is not compiled in raises an
error naming the format — it never silently falls back to another file
format.

```hv
state.formats()        // ["toml", "ini", "yaml", "json"]
```

### Choosing a format

Three ways, in precedence order:

```hv
// 1. Explicit second argument to state.use()
w = state.use("wm", "json")            // <state-dir>/wm.json, JSON content

// 2. The store name's extension
w = state.use("wm.ini")                // exactly wm.ini, INI content
w = state.use("/etc/havel/wm.yaml")    // absolute path, YAML content

// 3. The module default (TOML)
w = state.use("wm")                    // <state-dir>/wm.toml
```

`HAVEL_FORMAT` (env) overrides the default for a whole session:
`HAVEL_FORMAT=json` makes `state.use("wm")` write `wm.json`.

Each handle reports what it resolved to:

```hv
w = state.use("wm", "yaml")
w.path        // "/home/you/.local/state/havel/wm.yaml"
w.format      // "yaml"
```

### Value mapping

| Havel | TOML | INI | YAML | JSON |
|-------|------|-----|------|------|
| `int` | integer | `key = 7` | `key: 7` | integer |
| `num` | float | `key = 3.5` | `key: 3.5` | number |
| `bool`, `str` | bool, string | bool, string | bool, string | bool, string |
| `null` | `""` | (empty) | `null` | `null` |
| `array` | array of values | comma list | sequence | array |
| `object` | `[table]` | `[section]` | mapping | object |

`null` is preserved by JSON and YAML; TOML and INI have no null, so a null
value round-trips as an empty string in those two formats. INI and YAML carry
scalars as untyped text, so a digit string reads back as an int — the same
classification both formats use on the way in.

---

## Where the files live

| Store name | File |
|------------|------|
| Default store (`state.save`, no `use`) | `$HAVEL_STATE_PATH/state.toml`, else `$XDG_STATE_HOME/havel/state.toml` |
| Bare name: `state.use("wm")` | `$XDG_STATE_HOME/havel/wm.toml` (default `~/.local/state/havel/`) |
| Path name: `state.use("conf/wm.json")` | exactly that path, absolute or relative |

`HAVEL_STATE_PATH` is still honoured when set, and may point at a directory or
a legacy file. `state.path(name?)` returns the resolved file, so a script
never hard-codes a directory.

---

## Core API

### Default store

| Function | Signature | Description |
|----------|-----------|-------------|
| `state.save(key, value)` | `(str, any) -> nil` | Set a key and persist the document |
| `state.load(key, default?)` | `(str, any?) -> any\|null` | Read a key; `default` when absent |
| `state.has(key)` | `(str) -> bool` | Key present (including nested segments) |
| `state.remove(key)` | `(str) -> bool` | Remove a key; true if it existed |
| `state.keys(key?)` | `(str?) -> array` | Top-level keys, or keys of a nested object |
| `state.clear()` | `() -> nil` | Empty the store and persist |

```hv
state.save("window.width", 1280)
w = state.load("window.width", 800)   // 1280
missing = state.load("nope", "back")  // "back"
state.remove("window.width")          // true
```

### Named stores

`state.use(name, format?)` returns a **handle** whose methods operate on that
store:

```hv
app = state.use("app")     // ~/.local/state/havel/app.toml
wm  = state.use("wm")      // ~/.local/state/havel/wm.toml

app.save("theme.bg", "black")
wm.save("tiling.gap", 8)

app.load("theme.bg")       // "black"
!app.has("tiling")         // true - stores are independent
```

The handle exposes the same API: `save`, `load`, `has`, `remove`, `keys`,
`clear`, `merge`, plus `path` and `format` fields.

---

## Nested keys

A dotted key addresses a JSON object path. Reading a leaf never drags the
whole tree back through the script:

```hv
state.save("theme.colors", {"bg": "black", "fg": "white"})
state.load("theme.colors.fg")       // "white"
state.load("theme.colors")          // {bg: "black", fg: "white"}
state.has("theme.colors.fg")        // true
state.keys("theme.colors")          // ["bg", "fg"]
state.remove("theme.colors.fg")     // only that leaf
```

---

## Store management

| Function | Signature | Description |
|----------|-----------|-------------|
| `state.use(name?, format?)` | `(str?, str?) -> object` | Handle for a named store |
| `state.path(name?, format?)` | `(str?, str?) -> str` | The file a store resolves to |
| `state.exists(name?, format?)` | `(str?, str?) -> bool` | Store file exists on disk |
| `state.formats()` | `() -> array` | Formats this build supports |
| `state.flush()` | `() -> nil` | Persist every cached store unchanged |

```hv
if state.exists("first-run") {
    layout = state.use("first-run").load("layout")
} else {
    state.use("first-run").save("layout", {"cols": 3})
}

// Merge keeps sibling keys: theme.bg survives, theme.fg is added.
state.save("theme", {"bg": "black"})
state.use("wm").merge("theme", {"fg": "white"})
state.load("theme")     // {bg: "black", fg: "white"}
```

---

## Write guarantees

Writes go to a temp file and are atomically renamed into place, so a crash
mid-write cannot leave a truncated document. Reads are cached after the first
load, so a script that reads the same key repeatedly pays one file read, not
one per call. A corrupt or unreadable file is treated as empty, and the next
write replaces it wholesale.

---

## Example: a WM config that survives restarts

```hv
use state

CFG = state.use("havel-wm")          // <state-dir>/havel-wm.toml

gap = CFG.load("tiling.gap", 4)
CFG.save("tiling.gap", gap)

// Persist anything before exiting normally.
CFG.save("last.layout", "master-stack")
state.flush()

print("Wrote " + CFG.path + " as " + CFG.format)
```

---

**Previous:** [Object Module →](/stdlib/object)
**Next:** [Time Module →](/stdlib/time)