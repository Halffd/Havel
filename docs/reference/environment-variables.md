---
title: "Environment Variables"
description: "Every environment variable Havel reads, with its default, purpose, and the module that consumes it."
---

# Environment Variables

Derived from `getenv`/`qgetenv` call sites in `src/` and `include/` (77
variables). Variables that appear only in docs but have no call site are listed
under [Stale entries](#stale-entries).

---

## CLI equivalents

Variables marked with a flag are also settable on the command line; the
variable is the default, the flag overrides for one run.

---

## Precedence for debug flags

`Debug.DebugIo` / `Debug.DebugHotkeys` / `Debug.DebugVarChanged` can be set from
three places. Highest wins:

1. **CLI flag** — `--debug-io`, `--debug-hotkeys`, `--debug-var-changed`
2. **Environment** — `HAVEL_DEBUG_IO`, `HAVEL_DEBUG_HOTKEYS`, `HAVEL_DEBUG_VAR_CHANGED`
3. **`havel.cfg`** — `[Debug]` section

The winner is written back into the config, so a subsystem reading the runtime
global and one reading the config value see the same thing. If no source sets a
flag, the `havel.cfg` value is left as-is — "not on the command line" does not
mean "forced off".

A boolean env variable is **off** only for `0`, `false`, `no`, `off`
(case-insensitive) or unset. Any other value, including empty (`HAVEL_DEBUG_IO=`) — is **on**.

---

## Runtime and logging

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_LOG_LEVEL` | `info` | Log level: `debug`, `info`, `warning`, `error`, `fatal` (also `--log-level`) |
| `HAVEL_LOG_FILE` | `<logdir>/havel.log` | Log file path (also `--log-file`) |
| `HAVEL_LOG_NO_COLOR` | unset | Disable colored log output (also `--log-no-color`) |
| `HAVEL_LOG_ORIGIN_FILTER` | unset | Filter structured logs by origin (also `--log-origin-filter`) |
| `HAVEL_STARTUP_TIMING` | unset | Report startup phase timings at exit |
| `HAVEL_TRACE_CALLS` | unset | Trace every host-function call |
| `HAVEL_TRACE_CLEANUP` | unset | Trace exit-cleanup ordering (see the LIFO fix in `runExitCleanups`) |
| `HAVEL_TRACE_HOTKEY_START` | unset | Trace hotkey registration at startup |

## Debug and tracing

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_DEBUG_IO` | unset | Verbose input-backend logging. Also settable in `havel.cfg` as `Debug.DebugIo`. |
| `HAVEL_DEBUG_HOTKEYS` | unset | Trace hotkey matching. Also `Debug.DebugHotkeys` in `havel.cfg`. |
| `HAVEL_TRACE_JIT` | unset | Trace JIT tier-1/tier-2 compilation |
| `HAVEL_TRACE_EQ` | unset | Trace event-queue operations |
| `HAVEL_TRACE_UV` | unset | Trace libuv loop calls |
| `HAVEL_TRACE_WRAPPER` | unset | Trace module-function wrapper entry/exit |
| `HAVEL_TRACE_RESUME` | unset | Trace coroutine resume paths |
| `HAVEL_TRACE_IC` | unset | Trace inline-cache behavior |
| `HAVEL_TRACE_GG` | unset | Trace GC guard regions |
| `HAVEL_TRACE_DENY` | unset | Trace denied security operations |
| `HAVEL_TRACE_SCHED_STALL` | unset | Trace scheduler stalls |
| `HAVEL_TRACE_CYCLE` | unset | Trace module dependency cycles |
| `HAVEL_TRACE_SLEEP` | unset | Trace sleep/await suspensions |
| `HAVEL_TIER1_DUMP` | unset | Dump tier-1 compiled code |
| `HAVEL_FW_DIAG` | unset | Firmware/driver diagnostics |

## Compiler, JIT, and tiering

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_TIERING` | `off` | Enable the tiering engine (also `--tiering`) |
| `HAVEL_TIER1_ONLY` | unset | Tier-1 only, never tier-2 |
| `HAVEL_TIER2_MAX` | unset | Upper bound on tier-2 compilations |
| `HAVEL_JIT_WARNINGS` | on | Report tier-1 compile refusals that fall back to the interpreter |
| `HAVEL_JIT_OPT_LEVEL` | `default` | Tier-2 optimization level |
| `HAVEL_JIT_TARGET_OS` | host | LLVM target OS string |
| `HAVEL_JIT_CACHE_INDEX` | unset | Path to the JIT bytecode cache index |
| `HAVEL_CRANELIFT_TRACE` | unset | Trace Cranelift backend lowering |
| `HAVEL_HVC_CLOSURE_CONSTS` | unset | Closure-constant handling for `.hvc` |

## Modules, plugins, and paths

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_MODULE_DIR` | `<binary>/../modules` | Directory scanned for `.so` module plugins |
| `HAVEL_MODULE_PATH` | unset | Extra module search paths, colon-separated |
| `HAVEL_STDLIB` | `<root>/modules/std` | Havel stdlib sources |
| `HAVEL_SCRIPTS` | cwd | Default script directory for `hvtest` |
| `HAVEL_EXTENSION_DIR` | `<binary>/../modules` | Native extension `.so` directory |
| `HAVEL_TOOLKIT_DIR` | `<binary>/../modules` | UI toolkit plugin directory |

## State and formats

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_STATE_PATH` | `$XDG_STATE_HOME/havel` | State directory (or a legacy direct path to one file) |
| `HAVEL_FORMAT` | `toml` | Default state-store format: `toml`, `ini`, `yaml`, `json` |
| `XDG_STATE_HOME` | `~/.local/state` | XDG state home, parent of the `havel` subdir |
| `XDG_CACHE_HOME` | `~/.cache` | XDG cache home, parent of the `havel` subdir |

See [Config and State](/guides/config-and-state) for how these two interact.

## Tests

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_TEST_THREADS` | core count | `hvtest` worker thread count |
| `HAVEL_TEST_ALLOW_VIRTUAL_INPUT` | unset | Permit virtual-input injection in a test run |
| `HAVEL_HEADLESS` | unset | Force headless mode: no display, no input grabs |
| `HAVEL_BIN` | auto-detected | Path to the `havel` binary under test |

## Packaging and toolchain

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_REGISTRY_DIR` | `<toolchain>/registry` | `hpkg` registry location |
| `HAVEL_TOOLCHAIN` | unset | Toolchain root for `hpkg` |
| `HAVEL_TOOLCHAIN_STORE` | unset | Toolchain package store |
| `HAVEL_CACHE_DIR` | `<toolchain>/cache` | Toolchain build cache |
| `HAVEL_BUILD_DIR` | unset | Override build directory |
| `HAVEL_BUILD_COMMIT` | unset | Commit stamp |
| `HAVEL_BUILD_BRANCH` | unset | Branch stamp |
| `HAVEL_BUILD_DIRTY` | unset | Dirty-tree stamp |

## Platform and session (read, not set)

| Variable | Purpose |
|----------|---------|
| `XDG_SESSION_TYPE` | `x11`, `wayland`, or `tty`; selects the input backend |
| `XDG_CURRENT_DESKTOP` | Desktop environment name for WM detection |
| `XDG_SESSION_DESKTOP` | Session desktop name, secondary detection signal |
| `WAYLAND_DISPLAY` | Wayland socket name |
| `SWAYSOCK` | Sway compositor socket |
| `HYPRLAND_INSTANCE_SIGNATURE` | Hyprland instance marker |
| `DISPLAY` | X display, for X11 and Xrandr |
| `WM_NAME` | Window-manager name, probed at startup |
| `DESKTOP_SESSION` | Desktop session name |
| `KDE_SESSION_VERSION` | KDE session version |
| `XKB_DEFAULT_RULES` | Keyboard rules for the evdev key map |
| `XKB_DEFAULT_MODEL` | Keyboard model |
| `XKB_DEFAULT_LAYOUT` | Keyboard layout |
| `XKB_DEFAULT_VARIANT` | Keyboard layout variant |
| `XKB_DEFAULT_OPTIONS` | Keyboard layout options |
| `XDG_RUNTIME_DIR` | Runtime directory, standard XDG |
| `HOME` | Home directory; base for all XDG defaults |
| `TMPDIR` | Temporary directory, standard |
| `PATH`, `SHELL`, `USER`, `LOGNAME`, `TEMP`, `TMP` | Standard OS variables |
| `ComSpec`, `SystemRoot`, `HOMEDRIVE`, `HOMEPATH`, `USERPROFILE` | Windows-only |

## Worker threads

| Variable | Default | Purpose |
|----------|---------|---------|
| `HAVEL_ASYNC_WORKERS` | runtime | Async worker thread count |

---

## Stale entries

These appear in `docs/` but have **no call site** in `src/` or `include/`, so
they do nothing:

| Variable |
|----------|
| `HAVEL_EXPORT` |
| `HAVEL_TRACE_SYSTEM` |
| `XDG_RUNTIME_DIR` |

`HAVEL_DEBUG_IO` and `HAVEL_MODULE_PATH` were listed here previously and are
**now implemented**, so they were moved up into the tables above.
`HAVEL_EXPORT` is a preprocessor/visibility macro, not a variable.
`HAVEL_TRACE_SYSTEM` was a suggestion in a known-issues page, never a real
variable.

---

**Previous:** [Host Functions →](/reference/host-functions)
**Next:** [hpkg →](/reference/hpkg)