# Module class-constructor method calls trip the module-wrapper depth guard

**Status:** OPEN — symptom CONFIRMED; root cause UNKNOWN.

## Symptom

When a Havel **module** exports classes, and a method of one class constructs
another class with `OtherClass.new(...)`, the second method call fails with:

```
Bytecode error: Module wrapper execution depth exceeded (max 50).
Possible infinite recursion in module function calls.
```

The first method call succeeds. The second call repeats a fixed mutual
recursion until the depth guard fires.

## Conditions needed

1. classes are declared inside a module loaded with `load(...)`;
2. one exported class method calls `OtherClass.new(...)`;
3. the same method is called a second time on an instance returned by a module
   function.

Scripts in the main file work (`class A { fn make(x) { B.new(x) } }`), and a
module method that stores plain values works, so the failure is specific to
the module boundary plus class construction.

## Minimal reproducer

`/tmp/opencode/ui-audit/modules/nonewfn_marked.hv`:

```havel
class Signal {
  value
  fn @(v) {
    print("marker-signal-init")
    @value = v
  }
  fn get() { @value }
}
class Box {
  items
  fn @() { @items = [] }
  fn addSig(v) {
    print("marker-enter-addSig")
    s = Signal.new(v)
    print("marker-after-signal-new")
    @items.push(s)
    print("marker-after-push")
    i = #@items
    i
  }
}
```

`/tmp/opencode/ui-audit/modules/nonewfn_marked1.hv`:

```havel
m = load("/tmp/opencode/ui-audit/modules/nonewfn_marked.hv")
b = m.Box.new()
print("i0=" + str(b.addSig(1)))
print("i1=" + str(b.addSig(2)))
```

Observed on `/mnt/nfs-repos/havel-2/build-debug/havel`:

```
i0=1
[ERROR] Bytecode error: Module wrapper execution depth exceeded (max 50). ...
```

## Instrumented evidence

`HAVEL_TRACE_WRAPPER=1` showed the fixed mutual recursion:

```
[mw-enter] $module_fn_...nonewfn_marked.hv_Box.addSig funcIdx=3 before=0
[class.new] proto=868 name=Signal ...
[class.new] proto=872 name=Box ...
[mw-enter] $module_fn_...nonewfn_marked.hv_Box.init funcIdx=2 before=1
[mw-enter] $module_fn_...nonewfn_marked.hv_Box.addSig funcIdx=3 before=1
...
```

On the second `addSig`, `class.new` selects a `Signal` init callable that has
degraded to `initClosure=452`; executing it reaches `Box.init`, not
`Signal.init`. `class.method` registration did not show overload candidate
pollution (`existingCandidates=0`), and a Havel-level check after the first
call still reported `m.Signal.init` unchanged, so the mutation is not a simple
class-object field overwrite visible from module globals.

## Tried and did not fix

- Recording the UI module’s module-owned `UIState` as a plain object instead
  of a class instance did not resolve it.
- Replacing `VM::call(initMethodVal, ctor_args)` with
  `VM::callFunction(...)` in `class.new` did not resolve it.
- `HAVEL_TRACE_WRAPPER` instrumentation confirmed the recursion but did not
  identify the writer that degrades `Signal.init` to the closure.

## Relevant code

- `src/havel-lang/compiler/vm/VMHostFunctions.cpp` — `class.new`, `class.method`.
- `src/havel-lang/compiler/vm/VM.cpp` — `deepWrapModuleFunctions`,
  `$module_fn_` wrapper depth guard, `doCall` FunctionObj closure memoization.
- `modules/ui/ui.hv` — currently stores `UIState` class instance at module
  scope; pure `ui.init("qt")` runtime verification is blocked by this defect
  in this environment.

## Next step

Trace `GCHeap::ObjectEntry::set` for key `init` while running the minimal
reproducer to identify whether a class prototype is replaced by a copy whose
method fields were re-wrapped, or whether the FunctionObj closure memo reuses
a closure bound to the wrong `BytecodeChunk`.