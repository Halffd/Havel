# Pending host-call result escapes goroutine context (intermittent)

Status: OPEN, characterized but root mechanism unproven. Diagnostics added
2026-12-16 to make the next capture decisive.

## Symptom

`[VM] Pending host-call result outside goroutine context; check
runBlockingHostCall preconditions` fires intermittently (bursts of ~10-25
over a few minutes) under the hotkeys0.3.hv workload (mode-transition
flapping + intervals + conditional hotkeys). The Pending marker is
neutralized to null, so the affected host call's result is lost (not a
crash). Seen in user logs since 2026-11-22 and reproduced twice on
2026-12-16 (24 and 11 occurrences per 300s), with four other equally-long
runs showing zero.

## Captured context (2026-12-16, diagnostic build)

```
fn=_mmx_openDisplay, fiber=0x0, frames=4 (and 7), gid=0, sched=<non-null>
```

`_mmx_openDisplay` (modules/app/mouse.hv:65) contains NO async host calls:
`ffi.call` (FFIModule.cpp) is synchronous and `sys.registerExitCleanup`
does not use runBlocking. So the Pending marker on the stack at that
epilogue was NOT produced by the frame's own body. Leading hypothesis:
a stale Pending from a previous async call surviving on a resumed
fiber's stack (resume/dispatch race), surfacing at an unrelated CALL
epilogue with no goroutine context.

Unproven alternatives: a Pending created in a nested dispatch whose
current_executing_fiber_ / sched->current() were cleared by an inner
pump before the outer epilogue.

## What is NOT the cause

- The GC root gap fixed in 5cf15d604 (wait_handle.resume_value /
  abandoned_external_results_ tracing): that was a real, mutation-verified
  defect of the same subsystem but a different failure (freed result
  object vs lost goroutine context). It does not explain a Pending
  marker reaching an epilogue with fiber=0x0.
- ffi.call / _mmx_openDisplay being async: it is not.

## Reproduction environment

Xvfb :99 + openbox, win_churn windows ("Genshin Impact", "kitty", "mpv"),
focus cycled via xdotool windowactivate every 0.3s, Enter toggles every
~16s, optional xdotool mousemove/click during "Genshin" focus. Run:

```
DISPLAY=:99 HAVEL_TRACE_PENDING=1 /host/havel/build-release/havel \
  --io x11 /home/agent/scripts/havel/hotkeys0.3.hv
```

HAVEL_TRACE_PENDING=1 logs `pending-create token=N fiber=... gid=... fn=...`
for every async host-call creation, and the error branch now prints the
token, frame function and goroutine id. The next failing run will allow
token-correlating creation vs. neutralization and settle which of the two
hypotheses holds. Four 300s trace runs produced zero errors; the failing
runs were not traced, so the correlation is still missing.

## Next step

1. Re-run the workload with HAVEL_TRACE_PENDING=1 until an error fires;
   compare the token's pending-create context with the epilogue context.
2. If the token was never created in the same run (stale across resume),
   audit deliverResumeValue / the resume paths for a Pending left on a
   fiber stack after a mismatched resume.
3. If created and neutralized within one opcode, find the nested pump
   that clears current_executing_fiber_ mid-CALL.
