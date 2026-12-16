# Timer callbacks free a module's globals map on re-entry

## Status

Confirmed defect, not fixed. Found and narrowed on 2026-12-09 while building
the UI pointer event loop in `modules/ui/ui.hv`.

## Symptom

Any *module* function invoked from a timer callback aborts:

```
ERROR: AddressSanitizer: heap-use-after-free
SUMMARY: ... VM.cpp:5892:15 in
  havel::compiler::VM::deepWrapModuleFunctions(Value, shared_ptr<BytecodeChunk>,
  shared_ptr<unordered_map<string, Value>>, const string&, ...)
```

Minimal repro: a `fn` in `modules/ml/...` called from a
`timer.setInterval(ms, fn() { ... })` callback. The same code inline in a
script's top level runs fine.

## Mechanism

The ASAN report names the exact site. `deepWrapModuleFunctions` wraps a module
function in a host-function trampoline that captures `moduleGlobals` — a
`shared_ptr` to that module's globals map. The use-after-free is that captured
pointer, which means the map is gone by the time the timer callback runs.

Two things make it specific to module functions:

- the wrapper is only built for module-scope functions (script top-level
  functions never go through `deepWrapModuleFunctions`), and
- the timer callback path re-enters the VM from a different frame context than
  the one that built the wrapper, so the map's owner no longer holds it.

The closure itself is correctly pinned: both `ConcurrencyBridge::intervalStart`
(`src/havel-lang/compiler/runtime/ConcurrencyBridge.cpp:427`) and the VM's
`interval.start` registration
(`src/havel-lang/compiler/vm/VMHostFunctions.cpp:2700`) call
`registerCallback(closure)` and close open upvalues. So this is not a
collection problem — it is the globals map, not the function object.

## What it is NOT

Ruled out during narrowing, each tested in isolation:

- `timer.setInterval` losing an unpinned closure (pinning is present in both
  registration paths; a named-fn callback survives too)
- nested `go fn()` inside a callback (works)
- FFI calls from a callback (works)
- a closure created inside a module function and handed outward (works)
- `ui.pump()` racing the timer (works)

The single trigger is calling back *into* a module function from the callback.

## Workaround

Keep the poll on the caller's frame. `modules/ui/ui.hv` now exposes
`pointerPoll(element, handlers)` for the main frame and no longer starts a
timer itself:

```havel
ui.startPointerEvents(w)     // before show()
while running {
  ui.pointerPoll(w, handlers)  // no-op unless the sequence moved
  ui.pump(60)
  sleep(30)
}
```

`pointerPoll` compares the element's `__eventSeq`, so calling it more often
than events arrive cannot duplicate a delivery.

## Relevant source

- `src/havel-lang/compiler/vm/VM.cpp:5892` - the freed `moduleGlobals` read
  in `deepWrapModuleFunctions`
- `src/havel-lang/compiler/runtime/ConcurrencyBridge.cpp:387` -
  `intervalStart` (closure pinning is correct here)
- `src/havel-lang/compiler/vm/VMHostFunctions.cpp:2676` - the VM's
  `interval.start` (also pins correctly)
- `src/havel-lang/runtime/execution/ExecutionEngine.cpp:882` - `onTimerFire`,
  which calls the callback

## Next step

Root the captured `moduleGlobals` in the wrapper, or rebuild the wrapper per
invocation so a callback that lands after the module's frame is gone does not
read a freed map. Reproduce first with
`/tmp/filt.hv` (register-after-show) against the current build.