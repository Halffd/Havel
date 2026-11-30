# Module wrapper depth after retaining a class instance

**Status:** OPEN - symptom CONFIRMED on the current tree; root cause UNKNOWN.

## Symptom

Calling a module function twice fails with:

```
Bytecode error: Module wrapper execution depth exceeded (max 50).
Possible infinite recursion in module function calls.
```

The failure needs all three of these conditions:

1. the function is exported from a loaded module;
2. it constructs an instance of a class declared in that module;
3. it stores that instance in an array or object reachable from the module
   or from an object created by the module.

Plain values and plain data objects in the same positions do not trigger it.

## Reproducer

`/tmp/opencode/ui-probes/arrsigmod.hv`:

```havel
class Signal {
  value
  fn @(v) { @value = v }
  fn get() { @value }
}
class Box {
  items
  fn @() { @items = [] }
  fn addSig(v) {
    i = #@items
    s = Signal.new(v)
    @items.push(s)
    i
  }
}
fn newBox() { Box.new() }
```

`/tmp/opencode/ui-probes/arrsig1.hv`:

```havel
m = load("/tmp/opencode/ui-probes/arrsigmod.hv")
b = m.newBox()
print("i0=" + str(b.addSig(1)))
print("i1=" + str(b.addSig(2)))
```

Observed with `/mnt/nfs-repos/havel-2/build-ui-tests/havel`
(`havel 0.3.4`, `commit 28a45dd930cd (havel-2, dirty)`):

```
i0=0
[ERROR] Bytecode error: Module wrapper execution depth exceeded (max 50).
```

The same shape with `@items.push({"value": v})` prints `i0=0`, `i1=1`.
A module function that returns a class instance without storing it in a
module-owned container also works across repeated calls.

## Relevant code

- `src/havel-lang/compiler/vm/VM.cpp:5548-5555` - `$module_fn_` depth guard.
- `src/havel-lang/compiler/vm/VM.cpp:5833-5840` - closure wrapper depth guard.
- `src/havel-lang/compiler/vm/VM.cpp:5944-6022` - `deepWrapModuleFunctions`
  copies objects and arrays and re-wraps function-valued fields.

## Hypothesis

`deepWrapModuleFunctions` registers a new wrapper for a retained instance's
method fields on every return; the next call sees an accumulated wrapper chain
and hits the depth guard. This is not yet proven. Trace wrapper entry/exit with
a minimal module before changing the VM.

## Current workaround in the UI layer

`modules/ui/components.hv` stores plain records in `Context.states` and returns
a `Signal` that reads/writes those records by integer index. No class instance
is retained inside a module-owned array or object field.
