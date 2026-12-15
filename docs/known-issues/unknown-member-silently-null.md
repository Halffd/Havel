# Unknown member on a module namespace silently resolves to null

## Status

Fixed. An unknown member CALL on a module namespace now raises
`Unknown member '<name>' on module namespace '<ns>'` at the call site, in
both the interpreter and the JIT.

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

## Resolution (2026-11-28)

Language decision: **error on the call site**, the strictest option. Scope
is the enumerable set - receivers bound to a global whose name owns
registered host functions (window.*, fs.*, config.*, string.*, ...). A
plain object keeps null-valued lookup, and so does a local .hv module
namespace (its members are closures, not host-registered names).

Implementation, identical in both dispatch paths so interpreted and tiered
runs agree:

- VM::namespaceNameForObjectId (VM.hpp): classifies the receiver by
  global binding plus a host-function-name prefix ("<name>.*"). Markers
  (__module__/__lazy__) were tried first and abandoned: namespace objects
  are built in several places (host bridges such as UIBridge, lazy-module
  vivification, the .hv wrapper path) and most carry no marker.
- VMControlFlow.cpp unresolved arm: namespace receiver -> throwError
  "Unknown member 'getPid' on module namespace 'window' (no such host
  function or module member)"; plain objects keep the pipe-stage/
  null-valued path.
- JitRuntimeBridges.cpp havel_vm_call_method: same classifier, same message.

Fallout the strictness exposed (all silently-nulling before, all fixed):
fs.remove and fs.remove_all never existed - the real API is fs.delete
(files) and fs.rmdir(path, true) (recursive trees). Twelve cleanup call
sites in scripts/smoke were deleting nothing and leaking fixtures; the
known issue's "the null is the only signal, and it is a weak one" case
study just paid out within one gate run.

Regression: scripts/smoke/test_unknown_module_member_errors.hv (both
namespaces raise, plain objects and local modules stay null, known
members still resolve); mutation-verified by disabling the classifier.

## Merge with the havel-3 implementation (2026-11-29)

havel-3 had independently implemented the same feature (commit 4765949a4,
"vm: raise on an unknown member of a module namespace; refuse self-signals").
This main-side implementation was merged into havel-3 in
/home/void/repos/havel, conflicts resolved as follows:

- Kept THEIR classifier (markModuleNamespace / isModuleNamespace): a registry
  populated at publication sites, no hand-maintained name list, follows the
  LOAD_GLOBAL lookup chain. This main-side scan-based classifier
  (namespaceNameForObjectId, prefix-matching against host_function_names_)
  was REMOVED - the registry approach subsumes it.
- Kept MY error mechanics (throwError, uncatchable) and the extended message
  naming the namespace.
- Bridge side: one consolidated block calling the same classifier.
- Their fs.remove/fs.remove_all registrations coexist with this side's
  fs.delete/fs.rmdir call-site corrections - all four names now resolve.

### Defect exposed by the merge: bit namespace loses its sidecar

After the merge, `hvtest --unit` in the merged tree failed 5 bit tests
(bit_arshift, bit_clear, bit_count, bit_getfield, bit_lsb) with
`bit.count(15) == 12` instead of 4 - the field count of the namespace
object, i.e. the object-proto `count` resolving instead of the sidecar's
popcount wrapper.

Observed mechanism (instrumented build, both trees bound):

- The bit plugin (HAVEL_MODULE_PLUGIN_EAGER) registers during startup.
  Its registerBitModule calls vm.loadModule("bit/bit"), which throws
  "Module not found" at that moment (3 attempts, all throw), swallowed by
  the try/catch - so the namespace object gets only the native fields.
- Later, a direct `use { count } from "bit/bit"` succeeds in BOTH trees
  (returns 4), but its exports land in the module cache, not in the
  already-published `bit` namespace object - so bit.count stays 12.
- In the pre-merge main tree the same startup call resolves. The difference
  is which search paths the registering VM carries at plugin-registration
  time (install_paths::modulesRoot() is exe-relative; the merged build dir
  /builddir/havel-mrg resolves modules through the /builddir/modules
  symlink, which points at the other tree).

STATUS: RESOLVED (verified 2026-12-03). The defect was an artifact of a
STALE BUILD TREE, not a defect in the namespace classifier. The host binary
and the `havel_mod_bit.so` plugin each carried a different build identity, so
the plugin was rejected/replaced by a mismatched one from another tree; the
sidecar never bound, and `bit.count` fell through to the namespace object's
own `count` field (12).

The mechanism that makes this class of mismatch impossible now ships:
`e3bcc17f4` ("build: reject module plugins with mismatched build identity")
hashes the ABI-critical headers into `HAVEL_MODULE_BUILD_ID`, stamps it into
every plugin, and rejects a mismatch at load time with an actionable error.
`30991825d` / `bc9fc82f8` additionally prune plugin `.so` files whose target
is no longer configured.

Verified on the havel-3 tree (host and plugin both build id `0xd7ea8939`):

```
/host/havel-3/build-debug/havel --headless --run --minimal scripts/tests/unit/bit_count.hv
  -> exit 0        (asserts bit.count(15) == 4)

probe:
  bit.count(15)  = 4
  bit.count(255) = 8
```

The regression tests are `scripts/tests/unit/bit_*.hv` (20 files: bit_and,
bit_arshift, bit_clear, bit_count, bit_getfield, bit_lsb, bit_lshift,
bit_msb, bit_not, bit_or, bit_parity, bit_rol, bit_ror, bit_rshift,
bit_set, bit_setfield, bit_test, bit_test_false, bit_toggle, bit_xor).

Note when a namespace member resolves to the WRONG thing (a field of the
namespace object instead of a module export): check the plugin build id
against the host's before suspecting the classifier. A stale
`havel_mod_*.so` from another tree produces exactly this shape, and it looks
like a resolution-order bug because the direct `use { count } from "bit/bit"`
still works while the namespace's own member does not.
