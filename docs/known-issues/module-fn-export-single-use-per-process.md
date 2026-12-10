# Module function exports are invalidated after a call that used them

## Status

Confirmed defect, root cause narrowed to `deepWrapModuleFunctions`.
Found 2026-12-10 while verifying `modules/ml/scipy.hv`.

## Symptom

A module function that internally calls other module functions resolves and
runs correctly the FIRST time it is called, and returns `null` on every
call after that, in the same process.

```havel
use "ml/scipy" as sp
fn f(p) { (p[0] - 1.0) * (p[0] - 1.0) + (p[1] + 2.0) * (p[1] + 2.0) }

print(sp.minimize(f, [0.0, 0.0], 0.05, 1.0e-12).x[0])   // 0.999973  correct
print(sp.minimize(f, [0.0, 0.0], 0.05, 1.0e-12).x[0])   // null      broken
```

Once it goes null the process is poisoned: a subsequent call to a *different*
module function that used `_gradient` fails with
`TypeError: Attempted to call non-callable value of type null`, and calling
`sp._gradient(f, [0.0, 0.0], 1.0e-4)` directly also returns null.

The failure is cumulative across calls in one process, not per-call. The
same script passes when the minimise is the only heavy work, and fails when
other `sp.*` calls ran before it. That is why
`scripts/tests/unit/ml_scipy_numeric.hv` passes when run alone (50 passed)
but fails its two `minimize mv` assertions when run inside
`hvtest --unit` (323 passed, 1 failed).

## What does not matter

- the body being long: `_gradient` is 10 lines and fails when called directly
- argument values: the same arguments succeed first, fail second
- the caller: a user-defined `fn f(p)` and a literal `fn(x)` both do it
- module caching: `~/.cache/havel` cleared, same result
- frame depth as the primary trigger: the same failure occurs on the first
  suite call, so "the VM ran out of frames" is not the discriminating cause

## Root cause (narrowed, not fixed)

The wrapper built by `deepWrapModuleFunctions`
(`src/havel-lang/compiler/vm/VM.cpp:5885`) installs an ambient copy of the
module sidecar's globals, runs the function, then merges back and pops:

```cpp
// Sync the module sidecar with writes made through the
// installed ambient, then restore the caller's map.
for (auto &kv : globals) {
  (*moduleGlobals)[kv.first] = std::move(kv.second);
}
popGlobals();
```

Each merge `std::move`s values out of `globals` into `*moduleGlobals`. A
`Value` that is a host-function-id or closure-id moved out of the map is
left in a moved-from state, and the next lookup of that name in the wrapper's
own map - which is what the nested call `_gradient(f, x, step)` resolves
against - finds the moved-from entry rather than the original. The comment
directly above already records an earlier bug in this exact loop
("the old `*moduleGlobals = std::move(globals)` replaced the map with the
stale entry snapshot, dropped those keys"), so the loop is a known-fragile
spot.

The observable consequence is that the FIRST `minimize` call runs to
completion and returns a correct answer, and every subsequent call resolves
`_gradient` to a null host function, which then fails the
"Attempted to call non-callable value of type null" check at the call site.

## Consequence for users

Any module function that calls another module function is single-use per
process. This affects `minimize` (and therefore gradient descent in
`modules/ml/scipy.hv`), and plausibly every module that composes its own
functions.

## Next step

Replace the `std::move` merge with a copy, or re-read the entry from
`*moduleGlobals` on each wrapper entry instead of trusting the moved-out
`globals` map. The merge is necessary (the ambient copy is what closures see),
so the fix is to not consume the source map. Verify with a two-call module
function script before and after, and check that
`deepWrapModuleFunctions`'s other caller - the `visited` recursion guard
seen in the lambda's capture list - is not relying on the move.