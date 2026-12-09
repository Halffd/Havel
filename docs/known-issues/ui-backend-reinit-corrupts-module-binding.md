# UI backend: a second `Backend.new()` passes the `UIState` object to `ffi.open`

## Status

Confirmed defect, workaround applied. Reproduced 2026-12-07 with
`/host/havel-3/build-debug/havel` (build id verified) against
`build-debug/toolkits/havel_toolkit_qt.so` and
`build-debug/shims/havel_ui_shim.so`.

## Symptom

The first UI backend initializes and works. Any later construction of a
second backend — `ui.init(null)` called twice, or `ui.isAvailable()`
followed by `ui.init(null)` — fails with:

```
[ERROR] FFICall: failed to load {_eventHandlers: {}, _parent: null, _type: null,
id: qt, initAttempted: false, pendingEvents: [], rules: [], styles: {},
backend: null, : null, _children: []}: ... cannot open shared object file
ui._backend: shim not loaded: 0
```

The object printed to `ffi.open` is `ui.hv`'s module-level `_state`
(a `UIState`, identifiable by `initAttempted`, `rules`, `styles`,
`pendingEvents`, `backend`). So `ShimState.shimPath()` returns the UIState
instance instead of a path string on the second construction.

## Reproducer

```
use "ui" as ui
print(ui.init(null))   // true
print(ui.init(null))   // false, prints the UIState to ffi.open
```

Instrumentation (added, observed, removed) showed:

- first `Backend.new("qt")`: `resolveShimSyms` runs, shim loads, `ok() == true`
- second `Backend.new("qt")`: `resolveShimSyms` never runs, `Backend.load` runs
  with `@shim.handle == null`

`ShimState.new()` + `shimPath()` in a standalone script returns the correct
path every time, and repeated `Backend.new("qt")` in a script that only
imports `ui/_backend` works. The corruption appears only when the `ui`
wrapper module and its `_state` global are in play, so the mechanism is a
module-scope binding leak between `ui.hv`'s globals and the methods of
`_backend.hv`'s `ShimState` on re-entry.

## Workaround

`ui.hv` must not construct a backend twice. `ui.init` short-circuits when
`_state.backend` is already set, and `_requireBackend` only auto-initializes
once (`_state.initAttempted`). Callers that need idempotence should test
`ui.isAvailable()` before `ui.init`, or call `ui.shutdown()` before
re-initializing.

The translator port (`modules/app/teyvat_translator.hv`) follows the
workaround: it calls `ui.init(null)` once at construction and never again.

## Relevant source

- `modules/ui/ui.hv` - `_state` (UIState) and `init` / `_requireBackend`
- `modules/ui/_backend.hv` - `ShimState.shimPath`, `ShimState.loadShim`,
  `Backend.load`

## Next step

The fix belongs in the module/scoping layer, not the wrapper: a fresh
`ShimState` created after a backend has already been vivified must still
resolve `env` to the env module. Narrow the leak to a minimum reproducer
without `ui.hv` (two modules, one global named `env` or `ffi`, a class
method reading it) before changing resolution.
## Follow-up: `use "py" as py` inside a module resolves to nothing (RESOLVED)

The ML modules in `modules/ml/` hit a second instance of the same class of
defect: `use "py" as py` at the top of a module binds nothing for that module's
own functions, so every `py.*` call throws `Length operator requires array,
string, object, or set`. `use "ffi" as ffi` and `use "net/http" as http` work
fine in the same position, so the failure is specific to the globally
published `py` namespace: the quoted module path form re-binds the name to an
empty module object instead of inheriting the plugin's global.

Resolution: use the unquoted form, `use py`, which inherits the published
namespace. The four modules in `modules/ml/` now all use `use py`.

Two further bridge facts discovered while building them and recorded here so
they are not rediscovered:

- `py.run(source)` cannot return a value. It compiles with `Py_file_input`
  and returns `Value::makeNull()` unconditionally, so `print()` output is
  NOT captured. Use `py.eval(expression)` for a value, or install a function
  with `py.run` and call it through `py.import`.
- `py.call(module, function, args...)` imports a MODULE and calls a function
  in it; it cannot call a function defined by an earlier `py.run` in the
  shared namespace. `py.import(name)` materializes that module's public
  callables as direct fields, so `h.load_marian()` is the working pattern.
