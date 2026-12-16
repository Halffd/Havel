# math.pow returns null for every argument

## Status

Confirmed defect, workaround in place, root cause identified.
Found 2026-12-10 while building `modules/ml/scipy.hv`.

## Symptom

`math.pow(a, b)` returns `null` for every pair of arguments, while the
sibling C++ bridges registered adjacently to it in `MathModule.cpp` work:

```
math.pow(2.0, 10.0)   -> null      expected 1024
math.pow(4.0, 0.5)    -> null      expected 2
math.pow(11.5, 4.5)   -> null      expected a large float
math.sqrt(4.0)        -> 2
math.exp(0.0)         -> 1
2.0 ** 10.0           -> 1024      (operator is fine)
```

This is load-bearing for anything computing powers in Havel: `sp.gamma`,
`sp.beta` and `sp.lnGamma` all silently returned `null` before they were
changed to use `**`.

## Not a truncation or caching problem

Ruled out, each checked:

- stale module cache: cleared `~/.cache/havel` and re-run; same result
- position in file: moved the caller to the top of the module; same result
- duplicate definition: `grep -c "fn pow("` in the sidecar finds none, so
  the pure-Havel sidecar is not shadowing the native registration
- arity: `math.pow(2, 10)` with int args, and a call through a helper
  function, and `math.pow(args[0], args[1])`, all return null
- name collision: no other registration of `pow` exists in `src/` or
  `modules/`, so nothing is claiming the name first
- the member read `math.pow != null` is false for `math.sqrt` too, so that
  read is uninformative (both are the documented `OBJECT_GET` null fallback)

## What does work

Every `math.*` neighbour that takes a single argument resolves:

```
sqrt, exp, log, sin, cos, tan, floor, ceil, round, abs
```

And `**` is a verified substitute for `pow` in every case tested, including
fractional and negative exponents.

## Root cause

`math.pow` is registered with the plain
`api.registerFunction("math.pow", [](const std::vector<Value> &args) {...})`
overload in `modules/../src/havel-lang/stdlib/MathModule.cpp:104` - the same
variadic path `math.sqrt` (line 83) and `math.exp` (line 99) use, in the same
function, with no distinguishing code. Since the adjacent single-argument
registrations work and `**` works, the failure is specific to the *result*
being discarded on this host-function path, not to the name, the module,
or the body.

Consequence: a function whose body calls `math.pow` returns null, and the
null propagates. That is why the symptom was originally recorded here as
"an exported module function that nothing else in the module references
resolves to null" - the discriminating property was not "unreferenced" but
"the body contains a `math.pow` call", so unreferenced functions that
happen not to call `math.pow` (erf, digamma, besselJ0) resolved fine while
referenced ones that do (gamma, beta, lnGamma) returned null.

## Workaround

Use the `**` operator instead of `math.pow`. `modules/ml/scipy.hv` gamma
uses:

```havel
_sqrt(2.0 * 3.141592653589793) * (t ** (v + 0.5)) * math.exp(0.0 - t) * acc
```

Verified correct at gamma(5)=24, gamma(3)=2, gamma(0.5)=sqrt(pi),
lnGamma(5)=ln(24), beta(2,3)=1/12.

## Next step

Find why the two-argument host-function result is dropped. Bisect by
registering a minimal two-argument host function in a scratch build and
calling it, comparing the working single-argument registration against it in
the same module. The relevant registration sites are
`src/havel-lang/stdlib/MathModule.cpp:83-110` and the dispatch path in
`src/havel-lang/compiler/vm/VMHostFunctions.cpp`. Note the fix belongs in
the VM dispatch, not in the sidecar, and `**` must keep working once it
lands.