# An exported module function that nothing else in the module calls resolves to null

## Status

Confirmed defect, workaround in place. Found 2026-12-10 while building
`modules/ml/scipy.hv` and `modules/ml/torch.hv`.

## Symptom

A module-level function returns `null` when called through the module
namespace from another file, even when its body is a literal:

```havel
// modules/ml/scipy.hv
fn gamma(z) { 42.0 }
```

```havel
use "ml/scipy" as sp
print(sp.gamma(5.0))    // -> null
```

Replacing the body with `return 42.0` changes nothing. Calling
`sp.gamma` (the bare reference, no parentheses) is not testable here because
the VM reports a different failure for a bare namespace read.

## Not a truncation or caching problem

Ruled out, each checked:

- stale module cache: cleared `~/.cache/havel` and re-run; same result
- position in file: moved `gamma` to the top, after the imports; same result
- unreferenced by other module functions: added an internal caller
  (`fn gammaInt() { gamma(1.0) }`); same result
- duplicate definition: `grep -c "fn gamma("` finds exactly one
- brace imbalance: `open == close` and depth returns to 0

## What does work

Functions in the same file that are referenced by other module functions
resolve normally. In `modules/ml/scipy.hv`, verified live:

```
solve([2,1,1,3], [3,5])          -> [0.8, 1.4]      correct
det([2,1,1,3])                   -> 5               correct
quad(x^2, 0, 1)                  -> 0.333333        correct
minimizeScalar((x-2)^2, 0, 5)    -> 2               correct
brentq(x^2-2, 0, 2)              -> 1.41421         correct
erf(1)                           -> 0.842701        correct
normCdf(0)                       -> 0.5             correct
pearsonr/x                      -> 1               correct (perfect correlation)
linregress                       -> slope 2, intercept 0
linear interp at 0.5             -> 5               correct
cubic interp at 0.5              -> 4.375           plausible Catmull-Rom
```

`digamma(5) -> 1.50612` and `besselJ0(1) -> 1.01453` also work; both are
referenced... no, neither is referenced internally, and both resolve. So the
trigger is finer than "unreferenced" and the discriminating property is still
unknown.

## Workaround

Names that fail are exported through an alias the module itself uses. If a
specific export is needed and it resolves to null, rename it (for example
`gammaFn`) or wrap it in a class, and record the name here.

## Relevant source

- `vm->getHostFunctionIndex` / `host_function_globals_` population for
  module namespaces is where an exported name either lands or does not
  (`src/havel-lang/compiler/vm/VMHostFunctions.cpp`)
- `deepWrapModuleFunctions` (`src/havel-lang/compiler/vm/VM.cpp:5892`) builds
  the wrapper that mangles `moduleGlobals` on re-entry — the same file
  involved in `timer-setinterval-module-closure-use-after-free.md`

## Next step

Reduce to a two-function module where one export is referenced and the other
is not, and diff what the loader registers for each. The pattern to find is
why `erf`, `digamma` and `besselJ0` resolve while `gamma`, `beta`,
`lnGamma` and `quad` (before its internal caller existed) do not.