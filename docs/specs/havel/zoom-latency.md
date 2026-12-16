# Zoom latency: design constraint

Institutional knowledge from the zoom-IPC saga (2026-09). Written down so a
future session doesn't spend weeks re-deriving it.

## Constraint

**Zoom (scroll-to-zoom) must stay in-process and as close to a single direct
syscall as possible.** For the felt latency budget — zoom must feel instant
while scrolling — any IPC hop is perceptible. The answer is not "find a faster
IPC mechanism"; it is "remove hops until you're at one syscall."

## What was tried and rejected, in order

| # | Mechanism | Result | Why it failed the budget |
|---|-----------|--------|--------------------------|
| 1 | `shell.run()`/`send()` per tick | rejected | process-spawn overhead per tick, perceptible on scroll |
| 2 | socat bridging to the magnifier socket | rejected | extra hop on top of the spawn tax, fragile plumbing |
| 3 | Custom FFI socket module (raw `socket`/`connect`/`write`/`read` via libc — no intermediate process at all) | rejected | even a single direct-syscall **round-trip** per tick is perceptible: synchronous `read()` waits up to 20 ms (`SO_RCVTIMEO`) whenever the magnifier is slow/stale, then pays teardown + inline reconnect |
| 4 | Persistent libc socket + fire-and-forget write (current, KEEP) | works | one `write()` per tick, no `read()`, connection cached, lazy reconnect on `EPIPE` |

The step-3 result is the important negative result: it rules out the whole
family "make IPC faster" — a raw socket via FFI is already the fastest IPC
that exists short of shared memory, and it was still perceptible *when paying
for the reply*. The fix wasn't a faster transport; it was dropping the reply
(zoom level is computed locally, the magnifier's response is never used on
the hot path).

## Where this lives in code

`~/scripts/havel/hotkeys0.3.hv` — see the `DESIGN CONSTRAINT` comment block
above the cipc section:

- `cipc_send(method, params)` — fire-and-forget, ONE `write()`, used by every
  zoom/lens/mode call site (all of which discard the reply).
- `cipc(method, params)` — full round-trip with the 20 ms bounded `read()`,
  kept ONLY for calls that actually need data back from the magnifier.

## Rules for anyone touching the zoom path

1. No new IPC hops. No intermediate processes, no helper daemons, no
   request/response on the scroll path.
2. If zoom feels slow again, profile the `cipc_send()` call sites first —
   before inventing a new transport.
3. A synchronous `read()` on a hot path is a latency bug even when the
   timeout is "only 20 ms": timeouts fire every call when the peer is slow,
   and each one also serializes teardown + reconnect.
4. Negative results are durable: when a mechanism is tried and rejected for
   latency, write it here (or in the script's constraint block) so it stays
   rejected.
