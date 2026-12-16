# Exit cleanup order freed the X connection before its users

**Status:** FIXED (2026-12-09, havel-3 `a8a6051c1b` + the LIFO commit).

## Symptom

The REPL died with SIGSEGV on exit, in `_XReply`:

```
#0  _XReply (libX11.so.6 + 0x52cdb)
#1  XSync (libX11.so.6 + 0x536c1)
#2  havel::X11IOBackend::Cleanup (havel + 0x791ffe)
#3  havel::IO::cleanup (havel + 0x75a3a6)
#4  havel::runExitCleanups (havel + 0x7f178d)
#5  havel::exit (havel + 0x7f191d)
#6  havel::EventListener::PumpOnce (havel + 0x741811)
```

Reported on 2026-11-22 (user's own run) and reproduced as coredump
3006494 on 2026-11-27.

## Root cause

`runExitCleanups()` ran the registered cleanups in **registration order**
(FIFO). The exit path registers the owner of the X connection before its
users:

| Registration | Cleanup | Role |
|---|---|---|
| 1st | `DisplayManager::Close()` | **owns** the X connection - calls `XCloseDisplay` |
| 2nd | `IO::cleanup()` | **uses** it - `X11IOBackend::Cleanup` -> `XSync` |

FIFO therefore freed the connection while `IO::cleanup()` still held a
`Display*` and still intended to issue X requests. The `XSync` ran against
freed memory.

The crash needed the path where `havel::exit()` runs the cleanup list
directly, without `Havel::cleanup()` having run first:

```
EventListener::PumpOnce (event-pump thread)
  -> havel::exit(ExitReason::VmExit, code)
  -> runExitCleanups()
```

`Havel::cleanup()` (the stack instance's destructor) has the right order
already - `io->cleanup()` then `DisplayManager::Close()`. That path was
never the problem. The `havel::exit()` path was: the event-pump thread
runs the cleanup list while the Havel instance is still alive, so the
list's own order is what decides the outcome.

## The earlier guard was a workaround, not a fix

The first attempt (commit `db1e55f1c`, 2026-08-19) added
`DisplayManager::IsInitialized()` to `X11IOBackend::Cleanup()` so the
backend would skip X traffic once the display was gone. That made the
crash rarer, but:

- `IsInitialized()` is a plain read of a static pointer with no
  synchronisation - a check-then-use race (fixed separately by
  `d8e23dd2e2`, the display mutex).
- It made the backend's cleanup do **no work at all** on the normal path:
  the connection was already gone, so the ungrabs were skipped. The
  process was left with X grabs on the server until the server noticed
  the client disconnect.

The ordering fix removes the need for that guard: the users run first,
while the connection is still alive, and the ungrabs actually happen.

## Fix

`runExitCleanups()` runs the cleanups in **reverse registration order**
(LIFO):

- The users of a resource unwind first, while the resource is alive.
- The owner frees it last.

LIFO is also the natural ownership order: a subsystem registers its
cleanup when it acquires the resource it needs and releases it when it goes
away.

The list is now moved out before the loop runs, so the teardown is
idempotent. Both paths exist in the tree - `havel::exit()` runs the
cleanups, and `main()` runs them again after `launcher.run()` returns -
and the second run must not repeat a teardown that already released
resources.

## Tests

- `tests/exit_cleanup_order_ut.cpp` (ctest `exit_cleanup_order_test`)
  states the ordering rule directly, so it is checked on every machine and
  needs no X server. Mutation-checked: reverting the loop to FIFO fails
  `LaterCleanupRunsBeforeEarlierOne`.
- `tests/io_x11_exit_cleanup_race_ut.cpp` (ctest
  `io_x11_exit_cleanup_race_test`) drives the close/use race against a
  real X connection.

## Related: the race test used to skip in the gate

The ctest sandbox sets `HAVEL_HEADLESS=1` and clears `DISPLAY` for every
test, so the race test skipped itself in every gate run - 3 of its 4
tests never executed, and the defect could come back unnoticed while the
gate stayed green.

The test now starts its own private X server (Xvfb) when it finds no
usable `DISPLAY`, and opts out of `HAVEL_HEADLESS` for itself. The server
is a child process that dies with the test; it never touches the user's
session. In the gate the test now takes 0.24s instead of 0.05s - it runs
rather than skipping.

Note: the "no X server reachable" check that prompted this used
`xdpyinfo`, which is **not installed** on this machine. `xdpyinfo` failing
was reported as "no X server", which was false - `:0` and `:77` were both
reachable. Probe X with `XOpenDisplay` directly, not with `xdpyinfo`.
