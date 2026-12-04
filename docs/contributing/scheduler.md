# The Scheduler: actual state machine and invariants

This is the map of what IS, not what should be. Every future change to
goroutine scheduling must be checked against this document; the two
hardest bugs in the pump/scheduler history (pump-starved resumes
`dbe9f3a99`, orphaned pending markers `79ef216c`, queued fires after
cancel `c5ccbf0f`) were all violations of invariants listed here.

## States

Five states (`Scheduler.hpp`, `enum class GoroutineState`):
`Created`, `Runnable`, `Running`, `Suspended`, `Done`.

There are NO distinct sleeping/waiting states. Every wait folds into
`Suspended`, discriminated by two fields:

- `suspension_reason` (`Scheduler.hpp`, `enum class SuspensionReason`):
  `None`, `ChannelWait`, `ThreadWait`, `SleepWait`, `External`,
  `HotkeyWait`, `CoroutineWait`, ...
- `wait_handle.type` (`AwaitableType`): `NONE`, `SLEEP`, `THREAD_JOIN`,
  `CHANNEL_RECV`, `CHANNEL_SEND`, `TIMER_WAIT`, `COROUTINE`,
  `EXTERNAL`.

**Design rule:** any code that asks "what is this goroutine waiting
for?" must derive the answer from `wait_handle.type` via
`WaitHandle::awaiting_event()` (event-driven resume) or
`wait_handle.deadline` (deadline resume). Hand-maintained enum lists
have drifted three times:

- `dbe9f3a99` — `hasPendingWork()` counted `SleepWait` but not
  `EXTERNAL`: a goroutine parked in `window.active()` never woke.
- `79ef216c` — the park/budget ORDER drifted between two hand-copied
  CALL epilogues (now one helper, `VM::finishCallEpilogue`).
- `c5ccbf0f` — queued `TIMER_FIRE` events ignored the payload's
  `timer_id` after `intervalStop()`.

## Ownership

| Thread | May write |
|---|---|
| VM thread (dispatch loops, `HavelEngine::processGoroutines*`, `VM::tickScheduler`) | all state transitions |
| Scheduler methods (`unpark`, `suspend`, `wakeHotkey`, `spawn`, `removeHotkeyByAlias`) | transitions, from any thread, via their internal locking |
| IO/EventListener thread | NOTHING directly — it calls `wakeHotkey`, which on a `Running` goroutine only sets `hotkey_retrigger` (the VM thread re-queues after the body finishes) |

`Running` is VM-thread-owned. `wakeHotkey` (`Scheduler.cpp:761`) never
touches a `Running` goroutine's ip/stack/fiber — the `0d576573`
regression proved that doing so bricks the queue entry.

Lock order: `priority_mutex_` before `goroutines_mutex_`
(see `cleanupDoneGoroutines()` and `removeHotkeyByAlias`).

## Wakeup sources (each with its target predicate)

| Source | Wakes | Enforced by |
|---|---|---|
| `wakeSleepingGoroutines` | `Suspended` + `SleepWait` + deadline due (CAS) | deadline in `wait_handle` |
| `wakeHotkey` | `Suspended` + `HotkeyWait` | alias match; `Done` is never resurrected |
| `resumeExternalWithValue` | `Suspended` + `EXTERNAL` + token | token in `wait_handle.target_id`; unmatched completions are **stashed** (`stashAbandonedExternal`) and delivered by `sweepAbandonedExternals` on every pump pass |
| channel/thread/coroutine resumes | `Suspended` + respective type | `findGoroutineByWaitTarget` |
| `notifyWakeup` (eventfd) | jolts the execute-loop poll | — |

**Completeness rule:** `hasPendingWork()` and the tick driver must
consider every state that a resume can arrive for. The tick driver
(`HavelEngine::tickGoroutines`) also checks `eventQueue->size() > 0`
directly — the `TIMER_FIRE`/`ASYNC_HOST_COMPLETE` events are drained
by `tickScheduler`'s `event_queue_->processAll()` at the tick START,
and skipping the tick skips that drain.

## Interval/timeout lifecycle

- `intervalStart` (`ConcurrencyBridge.cpp`) allocates a heap `Interval`
  (own thread, `Thread.cpp`), pins the callback, and the interval
  thread **pushes `TIMER_FIRE` events** — the body does NOT run on the
  interval thread. Bodies execute on the VM thread when a pump drains
  `pending_timer_callbacks_` (`VM::executePendingTimerCallbacks`) or
  the `HavelEngine` `TIMER_FIRE` handler runs inline in `processAll`.
- `intervalStop` joins the pusher, releases the pin. Already-queued
  `TIMER_FIRE` events are **dropped at execution time** by the
  `timer_id` guard in `executePendingTimerCallbacks` (`c5ccbf0f`).
- An in-flight body is NOT interrupted: the body owns its thread until
  it returns. Cancellation bounds future work; it does not kill
  running work.
- Every timer-callback body runs under a 50M-instruction budget when
  none is configured (`0411497d`); the throw is contained per-event.

## Budgets

| Path | Budget |
|---|---|
| `tickScheduler` | `beginFastTick(8 * 8192)` per tick |
| `processGoroutines` / `processGoroutinesInline` | `beginFastTick(65536)` per dispatch |
| `callFunctionSync` / `callFunction` | tick budget DISARMED (nested host re-entry is not a slice point) |
| timer-callback bodies | 50M instructions when `max_instructions_ == 0` (`0411497d`); hvtest sets its own |
| fast-path checkpoints | `checkFastPathInstructionLimit` at every 8192-instruction boundary + `endFastTick` tail accounting |

Adding a new dispatch path requires arming a budget AND auditing the
CALL epilogue order (`VM::finishCallEpilogue` — park before budget,
both matter; see the comment there).

## Error isolation

- A goroutine whose dispatch throws is marked `Done` with
  `fiber.had_error` + message; held siblings are re-queued after the
  catch (`HavelEngine.hpp:1544-1567`).
- A timer-callback throw is caught per-callback (`VMCb.cpp`); one bad
  body cannot kill siblings or the pump.
- `callFunctionSync` saves/restores the full VM state (stack, locals,
  frame arena, open upvalues) — nested calls cannot corrupt the
  caller's frame.

## Known deviations from a "textbook" discrete-state machine

1. `Suspended` folds five wait kinds. Internally consistent, but every
   probe of wait-state must go through `awaiting_event()`/`deadline` —
   hand-maintained lists have drifted three times (see above).
2. An in-flight interval/timeout body completes even after stop/cancel;
   the body owns its thread. Cancellation bounds *future* fires
   (`c5ccbf0f` drops queued ones), not running ones.
