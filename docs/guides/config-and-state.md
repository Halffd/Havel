---
title: "Config and State"
description: "How the config module and the state module differ, and how to use them together."
---

# Config and State

Two modules persist settings. They are **not** interchangeable, and they are
designed to work together.

| | `config` | `state` |
|---|---|---|
| Backing file | `havel.cfg` (INI) | one file per store |
| Format | INI, fixed | TOML (default), INI, YAML, JSON |
| Scope | one global document | many named stores |
| Values | typed via `get`/`set` | any Havel value |
| Typical use | app/WM settings the binary also reads | per-app data, UI state, snapshots |

**Use `config`** for settings the running application itself reads
(`cfg.Debug.VerboseKeyLogging`, `cfg.Compiler.JIT`). The C++ core loads
`havel.cfg`, so values written through `config.*` are live immediately.

**Use `state`** for anything else: window geometry a script remembers between
runs, a UI app's session, a cache. Scripts pick their own file, own format, and
own directory.

```hv
use config
use state

config.set("Debug.ForceMinimal", 1)         // app settings (havel.cfg)
state.use("wm").save("last.layout", "grid") // script state (wm.toml)
```

Full API: [State Module](/stdlib/state).

---

## Formats

The state module reads and writes four formats. **TOML is the default.**

```hv
state.formats()      // ["toml", "ini", "yaml", "json"] - what this build has
```

`config` keeps its INI file, but it can now **export to and import from every
format**, so an INI config can be edited as TOML by hand and read back.

---

## The bridge

`config` snapshots itself into a state store, and restores from it. The state
module owns the file, the format and the persistence; config owns the values.

```hv
// The whole live config, as TOML in the state directory.
config.toState("havel-wm")            // -> <state>/havel-wm.toml

// A hand-edited snapshot comes back into the live config.
config.toFile("~/havel.toml")         // any format, any path
config.fromFile("~/havel.toml")       // replace the live config
```

A snapshot written by `config.toState` is readable through `state.*` with the
same values, and a value written by `state.save` into that store comes back
through `config.fromState` — one file, one format, one set of values.

```hv
snap = state.use("havel-wm")
config.set("Debug.VerboseKeyLogging", 1)
config.toState("havel-wm")

snap.load("Debug.VerboseKeyLogging")  // 1 - the same value

snap.save("Debug.VerboseKeyLogging", 0)
config.fromState("havel-wm")
config.get("Debug.VerboseKeyLogging")  // 0
```

---

## API summary

### Config

| Function | Description |
|----------|-------------|
| `config.get(key, default?)` | Read a value, `Section.Key` form |
| `config.set(key, value)` | Write a value (live, saved on `save`) |
| `config.save()` / `config.saveReport()` | Persist `havel.cfg` |
| `config.toText(format?)` | The whole config serialized (TOML default) |
| `config.toFile(path, format?)` | Write the whole config to any format |
| `config.fromFile(path, format?)` | Replace the live config from a file |
| `config.toState(store?, format?)` | Snapshot into a state store |
| `config.fromState(store)` | Restore a snapshot into the live config |

`config` also keeps its existing reporting API: `diff`, `status`, `validate`,
`dedupe`, `backups`, `restore`.

### State

| Function | Description |
|----------|-------------|
| `state.use(name?, format?)` | Handle for a named store |
| `state.save(key, value)` / `load(key, default?)` | Default store |
| `state.path(name?, format?)` | The file a store resolves to |
| `state.exists(name?, format?)` | Store file exists |
| `state.formats()` | Formats this build supports |
| `state.flush()` | Persist every cached store |

---

## Choosing a store's format

```hv
state.use("wm")                 // <state>/wm.toml    (TOML default)
state.use("wm", "json")         // <state>/wm.json, JSON content
state.use("wm.ini")             // <state>/wm.ini,    INI content
state.use("conf/wm.yaml")       // exactly that path, YAML content
```

`HAVEL_FORMAT=json` changes the default for a session.
`HAVEL_STATE_PATH=<dir>` moves the state directory.

---

## Caveats

- **`config` is INI on disk.** Converting to TOML/YAML/JSON is an export, not a
  move: `havel.cfg` is still INI until `config.save()` rewrites it, and it only
  ever writes INI. Keep the exports as snapshots.
- **`HAVE_LIBFFI`/TOML/YAML are optional deps.** `toml++` and `yaml-cpp` are
  found at configure time; without them `state.formats()` omits those two and a
  request for them raises, naming the format.
- **A style `null` in TOML/INI becomes `""`.** Those formats have no null.
  JSON and YAML preserve it.
- **INI and YAML scalars are untyped text.** A digit string reads back as an
  int, in both formats, on the way in.