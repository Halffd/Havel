# process.kill() could kill havel itself

## Status

Fixed. The host function and its aliases refuse the PID values that
target havel, and the C++ routes refuse havel's own PID.

## Symptom

A hotkey handler that signalled the "focused window" PID killed the whole
host:

```
process.sendSignal(window.pid(), process.SIGKILL)
```

The script died with exit status 137 and no diagnostic. Nothing in the
output said the host had signalled itself.

Two PID values reached `kill(2)` and both target havel:

- **0** — `kill(0, sig)` signals the caller's ENTIRE PROCESS GROUP, havel
  included. `window.pid()` returns 0 when no window is focused, so this
  fired the moment nothing was focused.
- **-1** — signals every process havel is permitted to signal.

And `getpid()`: a stale PID recycled to havel's own reaches the same
path. SIGKILL is not catchable, so the host disappeared with no cleanup,
no exit handlers and no diagnostic — the "pure virtual method called" /
"terminate called without an active exception" noise seen after a script
error was the host being torn down mid-flight, not the original bug.

## Mechanism

The host function forwarded the PID straight to `kill(2)`:

```cpp
return Value::makeBool(kill(pid, signum) == 0);
```

`pid <= 0` was not checked, and the PID was never compared against
`getpid()`.

The PID reaches `kill(2)` through four routes, so the guard lives in
each of them:

- `SystemBridge::handleProcessKill` — the `process.kill` host function.
- `SysModule`'s `__proc.kill` — the `process.sendSignal` alias.
- `SysModule`'s `__proc.killObj` — a process object carrying a PID.
- `Launcher::kill` and `ProcessManager::sendSignal` — the C++ routes.

## Fix

- PID <= 0 is refused by name, with the reason in the message
  ("0 and negative PIDs target process groups, including havel"). A
  caller error deserves a named error, not a silent false.
- `getpid()` is refused: `process.kill()` returns false, and the
  `__proc.*` routes return false or throw.

## Reproducer

```
// scripts/smoke/test_issue_process_kill_self.hv
process.kill(sys.pid(), process.SIGKILL)   // refused; the host survives
process.kill(0, process.SIGKILL)            // refused by name
```

## Relevant source

- `src/host/module/bridges/SystemBridge.cpp` — `handleProcessKill`.
- `src/havel-lang/stdlib/SysModule.cpp` — `__proc.kill`, `__proc.killObj`.
- `src/core/process/Launcher.cpp` — `Launcher::kill`.
- `src/core/process/ProcessManager.cpp` — `ProcessManager::sendSignal`.
- `scripts/smoke/test_issue_process_kill_self.hv` — the regression test.

## Related

- `docs/known-issues/unknown-member-silently-null.md` — the same class
  of defect: a call that silently did nothing (there, resolving to null;
  here, signalling the wrong target).
