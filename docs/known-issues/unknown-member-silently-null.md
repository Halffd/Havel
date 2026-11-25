# Unknown member on a module namespace silently resolves to null

## Status

Fixed. An unknown member CALL on a module namespace now raises
`Unknown member '<name>' on module namespace` at the call site, in both
the interpreter and the JIT.

Scope: member CALLS (`window.getPid()`). A bare property READ
(`window.getPid`, without parentheses) still yields null - that path is
`OBJECT_GET`, a separate opcode with its own null fallback.

## Symptom

A call to a host function that does not exist returns `null` instead of
raising an error. The mistake surfaces later, as a confusing failure in
whatever consumed the null:

```
pid = window.getPid()          # window.getPid does not exist
print(pid)                     # -> null
process.sendSignal(pid, process.SIGKILL)
                                # -> [ERROR] __proc.kill() requires a number PID
```

The reported error names the CONSUMER (`__proc.kill`), not the typo
(`window.getPid`). Nothing in the output mentions that the original call
resolved to nothing.

## Mechanism

`window`, `process`, `fs` and the other module namespaces are object
values. A member call on one goes through `CALL_METHOD`
(`src/havel-lang/compiler/vm/VMControlFlow.cpp`):

1. The receiver is an object id, so the direct-field lookup runs
   (`instanceObj->find(method_name)`).
2. The name is absent, so `found_host` stays false and `vm_func` stays
   null.
3. The prototype and module-monkey-patch lookups also miss.
4. The unresolved arm pops the args and pushes `Value::makeNull()`.

So an unknown member is indistinguishable from a member that legitimately
returns null.

## Why it matters

The null is the only signal, and it is a weak one. A typo, a renamed
host function, or a function that was never wired into the bridge all
look the same, and the resulting error points at the wrong place. This
is how `window.getPid()` (never a host function - the documented API is
`window.pid`) reached a `__proc.kill()` type error.

The same shape applies to `window.getProcess()`, which appears in older
user scripts but has never been registered.

## Reproducer

```
// scripts/smoke/test_issue_unknown_member_namespace.hv
// The child fixture asserts the FIXED behaviour: the typo now raises.
pid = window.getPid()
print(pid)              // Execution error: Unknown member 'getPid' on module namespace
```

## Fix

The strict option was taken: an unknown member of a module namespace
raises.

A module namespace is an OBJECT whose member set is closed - every
function and constant the module publishes is a field of that object.
The VM tracks which global names hold such a namespace
(`VM::module_namespace_names_`) and answers `VM::isModuleNamespace(value)`
by comparing the receiver against the value bound to those names.

The name set is populated where a namespace is published, not from a
hand-maintained list:

- `VM::buildNamespaceGlobals` - the chokepoint that materialises a
  namespace object from the dotted host-function registry (`window.active`
  -> `window.active(...)`).
- `VM::setGlobal` - while a `HostModuleScope` is active, the scope's
  owner is known, so an object published under a module scope is that
  module's namespace. The scope depth counter (not the scope name) marks
  the boundary, so no name list can drift.
- `VM::setModuleNamespace` - the explicit form, used by the modular
  bridges (`process`, `system`, `mouse`, `io`, `keyboard`, `devices`,
  `altTab`, `automation`, `extension`).

`isModuleNamespace` resolves names through `findGlobalValueByName` - the
same chain `LOAD_GLOBAL` uses (ambient map, base module layer, pushed
frames). A bare `globals` scan would miss the namespace during a module
load, where the ambient map is the module's sandbox.

Plain objects are unaffected: their member set stays open, so an unknown
property on a plain object still yields null.

## Relevant source

- `src/havel-lang/compiler/vm/VMControlFlow.cpp` - the `CALL_METHOD`
  unresolved arm that now raises for a namespace receiver.
- `src/havel-lang/compiler/JitRuntimeBridges.cpp` - `havel_vm_call_method`,
  the JIT-side dispatch; the guard mirrors the interpreter's.
- `src/havel-lang/compiler/vm/VMCb.cpp` - the direct-call thunk builder.
  It does not need the guard: an unresolved method makes the thunk
  unbuildable (`ok = false`), and the interpreter handles the call.
- `src/havel-lang/compiler/vm/VMHostFunctions.cpp` -
  `buildNamespaceGlobals`, where dotted host-function namespaces are
  materialised and marked.
- `scripts/smoke/test_issue_unknown_member_namespace.hv` - the
  regression test.

## Remaining gap

A bare property READ (`window.getPid`, without parentheses) still yields
null. That path is `OBJECT_GET` in `src/havel-lang/compiler/vm/VMCollections.cpp`,
which has its own null fallback for every object, namespace or not. The
read path is not namespace-aware today; changing it would affect every
object read in the language and is a separate decision.

## Related

- `docs/reference/host-functions.md` - the list of real window/process
  host functions.
