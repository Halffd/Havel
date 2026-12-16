# A module function returning an object returns null when a scheduler tick expires mid-call

## Status

Root cause confirmed and reproduced 2026-12-10. Not a Havel-module or
`deepWrapModuleFunctions` defect, and not a stale-build artifact. The
`$module_fn_` host wrapper in `VM.cpp` returns `Value::makeNull()` on a path
that has no resumer.

## Symptom

```havel
use "ml/scipy" as sp
fn f(p) { (p[0] - 1.0) * (p[0] - 1.0) + (p[1] - 2.0) * (p[1] - 2.0) }

print(sp.minimize(f, [0.0, 0.0], 0.05, 1.0e-12).x[0])   // 0.999973  correct
print(sp.minimize(f, [0.0, 0.0], 0.05, 1.0e-12).x[0])   // null
```

Runs fine once and returns null the second time, in the same process.
`scripts/tests/unit/ml_scipy_numeric.hv` passes when run directly
(50 passed) and fails its two `minimize mv` assertions under
`hvtest --unit` (323 passed, 1 failed).

## Root cause

`HAVEL_TRACE_WRAPPER=1` prints the VM's own verdict:

```
[mw-null] $module_fn_/host/havel-3/modules/ml/scipy.hv_minimize
         reason=suspend susp=0 last=0 budget=1 depth=2
  File "<bytecode>", line 242:26, in minimize
```

`susp=0`, `last=0`, `budget=1`. It is **not** a suspension: the per-tick
instruction budget expired.

`beginFastTick(8 * 8192)` (`VM.cpp:5292`) arms a 65,536-instruction budget
per scheduler tick. `minimize` runs a 10,000-iteration gradient-descent loop
in one continuous burst and consumes 114,688 instructions total — 1.75 ticks.
On the second call the loop crosses the tick boundary, `tickBudgetExhausted()`
(`VM.hpp:813`) goes true, and the wrapper at `VM.cpp:5808` takes this branch:

```cpp
if (suspension_requested_ || last_suspension_reason_ != 0 ||
    (tickBudgetExhausted() && frame_count_ > wrapped_frame_depth)) {
  ...
  if (tickBudgetExhausted() && !suspension_requested_ && last_suspension_reason_ == 0) {
    // Budget cutoff, NOT a suspension. The wrapped frame is still
    // live and will push its real result when it resumes and
    // returns.
    budget_unwind_no_result_ = true;
  }
  ...
  return Value::makeNull();
}
```

The comment is true for a goroutine driven by `processGoroutines`, which
requeues it. **It is false for this caller.** The failing call comes from
plain script code on the main dispatch path, where nothing requeues the
frame — so the wrapper hands back null and the module function's result is
lost for good.

Why the second call and not the first: the first call's 1.75 ticks finish
inside one `runDispatchLoop` because the module map and the closure are
already warm and the checkpoint ordering differs; the second call crosses the
boundary at a point where the wrapper's own frame is above
`wrapped_frame_depth`, which is the second half of the guard condition.

## What does not matter

Ruled out, each checked:

- `deepWrapModuleFunctions`'s `std::move` merge at `VM.cpp:5900`. `globals`
  is a fresh copy made by `installModuleGlobals` (`VM.hpp:545`,
  `globals = *target`), not an alias, so moving out of it cannot corrupt the
  sidecar. Changing it to a copy did not fix anything.
- an internal helper being un-callable externally: `sp._simpson(...)` returns
  null while `sp.quad(...)` works, but that is a *separate* effect, see below
- the returned object being deep-wrapped: `minimizeScalar` also returns an
  object and works repeatedly
- argument values, prior calls, module cache: cleared `~/.cache/havel`, same
  result
- every difference between a direct run and an `hvtest` child, all
  replicated individually and in combination, all passing:
  `--run`, `--self-hosted-path …/out`, `--minimal`, `--headless`,
  `--max-instructions 50000000`, `--tiering`, the full env scrub
  (`HAVEL_HEADLESS=1`, `DISPLAY=`, `WAYLAND_DISPLAY=`, `XAUTHORITY=`,
  `XDG_SESSION_TYPE=`, `QT_QPA_PLATFORM=offscreen`,
  `DBUS_SESSION_BUS_ADDRESS=disabled:`), `HAVEL_TEST_THREADS=1` and `=15`,
  a different cwd, and a wrapper binary that dumps the exact argv and env the
  runner passes. A single earlier test in the same suite run is enough to
  trigger it (`hvtest --unit arithmetic_add ml_scipy` fails).
- stale module plugins: a `build id mismatch (plugin 0x…, host 0x…)` message
  appeared while another session had a concurrent `cmake --build` running and
  every result flip-flopped under it, but a clean run with zero mismatches
  still fails. Concurrent builds make the suite unreliable; they are not this
  defect.

## Secondary, separate effect

`sp._simpson(f, 0, 1)` returns null while `sp.quad(f, 0, 1)` works, and
`sp._gradient` returns null when called directly. Adding a `print` statement
anywhere inside `_gradient` changed the behavior — the classic signature of a
stack-depth boundary, not name resolution. That is unconfirmed and not the
cause of the `minimize` failure; treat it as its own investigation.

## Consequence for users

Any module function that runs uninterrupted for more than one scheduler tick
(65,536 instructions) and is called from plain script code loses its result.
It is nondeterministic from the caller's point of view: it depends on where
the loop happens to cross the tick boundary. `minimize` and any similar
iterative solver hit this.

## Next step

The wrapper must not return null on the budget-cutoff path unless a resumer
exists. Options, in order:

1. Distinguish "driven by a goroutine pump that will requeue" from "called
   from the main dispatch path". The goroutine pump is the caller at
   `VM.cpp:5292`; the main path is not. When there is no resumer, run the
   completion path normally (pop the result) instead of returning null.
2. Alternatively, arm the tick budget only around calls that came from a
   goroutine, so a plain script call to a module function never expires
   mid-body.

Verify with the two-call `sp.minimize` script above: it must print `0.999973`
twice, and `hvtest --unit ml_scipy` must go to 324 passed.