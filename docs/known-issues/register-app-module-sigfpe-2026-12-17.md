# SIGFPE in `registerAppModule` — unresolved, not reproducible on current binary

Status: **OPEN — root cause NOT identified**. This file records evidence and
reproduction attempts; it deliberately does not claim a cause.

## Symptom

`havel run` (release build) aborts with SIGFPE (signal 8, exit 136) and a
core dump. Core dump backtrace:

```
Program terminated with signal SIGFPE, Arithmetic exception.
#0  std::_Hashtable<std::string, pair<const std::string, Value>, ...>::_M_locate_tr(...)
=> div %rbp                       ; rbp == 0 -> bucket count zero
#1  havel::modules::registerAppModule(havel::compiler::VMApi const&)
       from /host/havel/build-release/modules/havel_mod_app.so
#2  havel::(anonymous namespace)::registerStdLibSet(havel::compiler::VM&, bool)
#3  havel::HavelEngine::initializeFull(std::shared_ptr<IHostAPI>, bool)
#4  havel::HavelEngine::initializeMinimal()
#5  havel::init::ScriptOnlyStrategy::execute(...)
```

Faulting instruction is a hash-table lookup division by a **zero bucket
count**, i.e. the map was moved-from (or its buckets freed) between capture
and use. Map element type is `std::string -> havel::core::Value`, which
matches both `VM::globals` and `ObjectEntry::data`.

## Observed on (artifacts)

- Binary: build-release/havel built 2026-12-16 19:39, self-reported
  commit `3b7c7c3a0e4ea4c13a932e50791539efaa1017d7 (heads/main, dirty)`.
- Reproduced via `--minimal` (initializeMinimal -> registerPureStdLib ->
  registerStdLibSet) and via full startup.
- Reproduced with `scripts/smoke/del_object_key.hv` and with
  `/home/agent/scripts/havel/hotkeys0.3.hv`.

## Hypotheses tested and DISPROVEN

1. **`GC.cpp:1293` `finalizer_queue_.emplace_back(id, std::move(*obj))`
   leaves a moved-from live entry.** Disproven: the `std::move` sits in the
   `if (can_collect && marked_objects_.find(id) == marked_objects_.end())`
   branch, and `objects_.erase(it)` at GC.cpp:1301 runs in that same branch.
   The `else if (!is_old)` branch is mutually exclusive with it, so it cannot
   leave a moved-from entry alive.
2. **`setGlobal("app", obj)` -> `emitVariableChanged` ->
   `on_var_changed_sync_` inserts into `globals`, invalidating a retained
   iterator.** Disproven: no iterator into `globals` is held across
   `setGlobal` in `registerAppModule`. The `existingAppIt` iterator is
   captured and fully dereferenced *before* `setGlobal` (AppModule.cpp:216-224
   vs 226). `VMApi::getField`/`setField` touch `heap_.object()`, not
   `globals`.
3. **Stale opcode-numbered bytecode cache entries are served and executed.**
   Disproven for every path tested:
   - `hotkeys0.3.eb246d96.hvc` and its fresh recompile contain no byte 157.
   - `app.window.c9680f0b.hvc` (the module actually loaded) contains no
     interpreter-gap byte; it contains byte 161 = current `IMPORT`.
   - A probe `use "app/window"` run with the shared (stale) cache returns
     EXIT=0 and does not serve `app.window.88291773.hvc`.
   The staleness gates at
   `src/havel-lang/runtime/ModuleLoader.cpp:790-860` (pipeline fingerprint
   plus embedded source size/sha256) reject these entries as expected.

## Cannot be reproduced now

The binary was rebuilt at 2026-12-16 19:39, after the core dump was taken, so
the on-disk `havel_mod_app.so` build-ids no longer match the dump. Re-running
the same commands on the current build:

| Case | Command | Result |
|---|---|---|
| A | `--minimal scripts/smoke/del_object_key.hv`, clean cache | EXIT=0 |
| A' | same, shared cache | EXIT=0 |
| B | `hotkeys0.3.hv`, full, shared cache | EXIT=124 (timeout on a persistent hotkey script; 0 errors) |
| C | probe `use "app/window"`, clean and shared cache | EXIT=0 both |

The debug build (ASAN + GC suspended across `registerStdLibSet`) also
returns EXIT=0. Note `HavelEngine::initializeFull` wraps the stdlib
registration in `suspendGC()/resumeGC()` (`HavelEngine.hpp:351-392`), whereas
the `initializeMinimal` path calling `registerPureStdLib` does not — an
asymmetry worth auditing, though it is not yet tied to this crash.

## Next step for whoever reproduces it

The faulting map must be identified from a core whose build-ids match the
running artifacts. Do not reason it out from the source: capture the core
from the *same* process, then:

1. `gdb <binary> <core>` with `set solib-search-path` pointing at the exact
   `build-release/modules/` directory used by that run.
2. At frame 0, read the map pointer out of the relevant argument register and
   print `_M_buckets`, `_M_bucket_count`, `_M_element_count` to confirm the
   zero-bucket state.
3. At frame 1, `info registers` and disassemble around the return address to
   find which of the ~17 `setField`/`makeFunctionRef`/`makeString` calls in
   `registerAppModule` reached it, via the line-number info in a
   debug-symbols `.so`.
4. Only then propose a fix.