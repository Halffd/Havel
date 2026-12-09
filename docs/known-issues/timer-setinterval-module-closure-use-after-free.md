# `timer.setInterval` frees the closure when it is passed from a module function

## Status

Confirmed defect, not fixed. Found 2026-12-09 while building the UI pointer
event loop in `modules/ui/ui.hv`.

## Symptom

```havel
use "ui" as ui
// inside modules/ui/ui.hv:
fn startPointerLoop(element, handlers, intervalMs) {
  timer.setInterval(intervalMs, fn() { pointerPoll(element, handlers) })
}
```

`timer.setInterval` returns a valid handle (`timer: true`), then the first tick
aborts:

```
ERROR: AddressSanitizer: heap-use-after-free
  #19 ... VM::callFunctionSync (VM.cpp:532)
  #20 ... VM::callFunction (VMObject.cpp:600)
  #21 ... ExecutionEngine::onTimerFire (ExecutionEngine.cpp:882)
```

The same shape runs fine when the callback is written inline in the script
(`scripts/tests/integration/test_thread_safe_timers.hv` passes), so the defect
is specific to a closure that was created inside a *module* function and handed
to the timer.

## Mechanism

The closure value reaching `timer.setInterval` is a chunk-relative function
object. When it is created inside an imported module's frame the VM keeps it
alive via that frame's locals; the timer stores the callback id, not a rooted
reference, so once the owning module frame is gone the closure object is
collected and the first `onTimerFire` dereferences freed heap.

`_G` mirroring and `CALL_METHOD` re-entrancy make this hard to see, because the
inline case keeps the closure rooted in `__main__`'s frame for the process
lifetime.

## Workaround

Keep the timer registration in the script's own top-level frame, or use the
`interval N { ... }` statement form, which roots its block in
`__main__`. Neither is usable from inside `fn`, which is why the UI
`startPointerLoop` helper cannot work today.

## Repro

```
HAVEL_BUILD_DIR=build-debug ./build-debug/havel /tmp/key2.hv
```
where `/tmp/key2.hv` calls `ui.startPointerLoop(w, handlers, 30)`.

## Relevant source

- `src/havel-lang/runtime/execution/ExecutionEngine.cpp:882` - `onTimerFire`
- `src/havel-lang/compiler/vm/VM.cpp:532` - `callFunctionSync`
- `src/havel-lang/compiler/vm/VMObject.cpp:600` - `callFunction`
- `src/havel-lang/stdlib/TimerModule.cpp` - `timer.setInterval` registration

## Next step

Root the callback id the timer holds, or copy the closure object into the VM's
globals before returning the handle, so a callback registered from a module
frame survives that frame's exit.