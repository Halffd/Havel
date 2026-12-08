# The Scheduler: architecture, invariants, and handoff

This is the map of what IS, not what should be, plus the history a new
session needs to avoid re-deriving three months of debugging. Every
change to goroutine scheduling must be checked against the invariants
here. The three hardest pump/scheduler bugs in the project's history
were all violations of the invariants in this document:

| Commit | Bug | Invariant violated |
|---|---|---|
| `dbe9f3a99` | Pump skipped the tick that would deliver `ASYNC_HOST_COMPLETE`; goroutines parked on host calls slept forever ("all goroutines stop but hotkeys still trigger") | `hasPendingWork()` must cover every state a resume can arrive for |
| `79ef216c` | Fast-path CALL epilogue checked the tick budget before parking; a `makePending(token)` was orphaned as a live stack value ("Length operator" spam, `unknown type`/`null` values) | park-before-budget order in every CALL epilogue |
| `c5ccbf0f` | Queued `TIMER_FIRE` events ran their bodies after `intervalStop()` returned ("says interval stopped, but interval didn't stop") | queued events must be checked against the cancellation state of their timer |

All three were the same *class*: hand-maintained knowledge about wait
kinds, incomplete. The single-source rules below (`awaiting_event()`,
`finishCallEpilogue()`, the `timer_id` guard) exist because of them.

## 1. States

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

The folded design is internally consistent but **enum-completeness
critical**: adding a new `AwaitableType` requires touching
`awaiting_event()` (compiler-enforced), plus an audit of
`hasPendingWork`, `wakeSleepingGoroutines`, `suspendedAwaitingResume`,
and every TIMER_FIRE consumer. A new enum value that compiles cleanly
but is missed in one of those silently starves goroutines.

**Design rule:** any code that asks "what is this goroutine waiting
for?" must derive the answer from `wait_handle.type` via
`WaitHandle::awaiting_event()` (event-driven resume) or
`wait_handle.deadline` (deadline resume).

## 2. Ownership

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

## 3. Wakeup sources

| Source | Wakes | Enforced by |
|---|---|---|
| `wakeSleepingGoroutines` | `Suspended` + `SleepWait` + deadline due (CAS) | deadline in `wait_handle` |
| `wakeHotkey` | `Suspended` + `HotkeyWait` | alias match; `Done` is never resurrected |
| `resumeExternalWithValue` | `Suspended` + `EXTERNAL` + token | token in `wait_handle.target_id`; unmatched completions are **stashed** (`stashAbandonedExternal`) and delivered by `sweepAbandonedExternals` on every pump pass |
| channel/thread/coroutine resumes | `Suspended` + respective type | `findGoroutineByWaitTarget` |
| `notifyWakeup` (eventfd) | jolts the execute-loop poll | — |

**Completeness rule:** `hasPendingWork()` and the tick driver must
consider every state a resume can arrive for. The tick driver
(`HavelEngine::tickGoroutines`) also checks `eventQueue->size() > 0`
directly — the `TIMER_FIRE`/`ASYNC_HOST_COMPLETE` events are drained
by `tickScheduler`'s `event_queue_->processAll()` at the tick START,
and skipping the tick skips that drain (`dbe9f3a99`).

## 4. Pumps — the mode-by-mode map (this is where gaps hide)

There is no single pump. Which loops run depends on the launch mode,
and they are NOT equivalent:

| Mode | Pump loop | Per-tick work |
|---|---|---|
| SCRIPT (hotkey-only, no REPL) | launcher: `tickGoroutines()` + sleep(10ms) | `tickScheduler`: `processAll`, `drainDeferred`, `wakeSleepingGoroutines`, `sweepAbandonedExternals`, `drainConditionalHotkeyPending`, **one goroutine** |
| SCRIPT_AND_REPL minimal | `repl.setPumpCallback(engine.tickGoroutines)`, 50ms select | same tickScheduler path |
| SCRIPT_AND_REPL full | pump = `io->PumpOnce()` + `tickScheduler()` when `hasPendingWork()` | same + IO pump |
| REPL minimal + script | same as minimal | same |
| execute() phase (main script running) | `processGoroutines()` full loop | `processAll` + wake + `executePendingTimerCallbacks` + `drainPendingVarChanges` + all goroutines per pass |

**Completeness rule for pumps:** everything `processGoroutines` does
at tick end must also happen in `tickScheduler`, or the mode that uses
`tickScheduler` loses it. Two gaps of exactly this kind were fixed
(`1c7c5ac5a`): `tickScheduler` now calls `drainConditionalHotkeyPending()`
and the `TIMER_FIRE` handler carries the `timer_id` cancellation guard
(see §5). When adding pump work, enumerate BOTH pump families.

`pickNext` runs **one goroutine per tick** (REPL-latency decision).
Runners rotate non-runnable entries to the back; starvation under load
has been probed (`scripts/tests/scheduler/dual_goroutine_interleave.hv`)
and is not a known defect — but any new pump must preserve rotation.

## 5. Interval/timeout lifecycle — two threads, one event

- `intervalStart` (`ConcurrencyBridge.cpp`) allocates a heap `Interval`
  (own thread, `Thread.cpp`), pins the callback, and the interval
  thread **pushes `TIMER_FIRE` events** — the body does NOT run on the
  interval thread. Bodies execute on the VM thread when a pump drains
  `pending_timer_callbacks_` (`VM::executePendingTimerCallbacks`) **or**
  the `HavelEngine` `TIMER_FIRE` handler runs inline in `processAll`.
- **Two consumers exist because two pumps exist.** The
  `HavelEngine` handler is registered AFTER `vm_->setEventQueue`, so it
  *wins* the `onEvent` slot in every HavelEngine-based mode — the
  `executePendingTimerCallbacks` path never runs there. BOTH consumers
  must carry identical guards: the `timer_id` cancellation check
  (`c5ccbf0f` in `executePendingTimerCallbacks`; the same guard in the
  `HavelEngine` handler, `1c7c5ac5a`) and the 50M per-callback budget
  (`0411497d`, both consumers). Adding a guard to only one is how the
  queued-fire bug survived in REPL modes.
- `intervalStop` joins the pusher, releases the pin. Already-queued
  `TIMER_FIRE` events are **dropped at execution time** by the
  `timer_id` guard.
- An in-flight body is NOT interrupted: the body owns its thread until
  it returns. Cancellation bounds future work; it does not kill
  running work. (Probed: post-stop `body-START`s = 0; post-stop
  `body-END`s = the in-flight tail — documented semantic.)
- `payload.timer_id` is the interval id for BOTH interval producer
  shapes (`fromClosure` and `fromCallbackId`); `has_callback_id` does
  NOT discriminate interval-vs-timeout — `event.data1 == 1` (is_timeout)
  does. The heap object survives until GC sweeps it; `isRunning()` /
  `isCancelled()` are the authoritative cancellation signals.

## 6. Budgets

| Path | Budget |
|---|---|
| `tickScheduler` | `beginFastTick(8 * 8192)` per tick |
| `processGoroutines` / `processGoroutinesInline` | `beginFastTick(65536)` per dispatch |
| `callFunctionSync` / `callFunction` | tick budget DISARMED (nested host re-entry is not a slice point) |
| timer-callback bodies | 50M instructions when `max_instructions_ == 0` (`0411497d`); hvtest sets its own |
| fast-path checkpoints | `checkFastPathInstructionLimit` at every 8192-instruction boundary + `endFastTick` tail accounting |

Adding a new dispatch path requires arming a budget AND routing the
CALL epilogue through `VM::finishCallEpilogue()` — park before budget,
both matter; the helper returns `Parked`/`BudgetExhausted`/`Continue`
and each dispatch site maps that to its own control flow.

Known remaining gap (audit): timer bodies on the HavelEngine-handler
path are bounded, but `callFunctionSync` bodies invoked from non-pump
contexts are not. Bounded in practice by body semantics; noted so it
is a decision, not an accident.

## 7. Error isolation

- A goroutine whose dispatch throws is marked `Done` with
  `fiber.had_error` + message; held siblings are re-queued after the
  catch (`HavelEngine.hpp:1544-1567`).
- A timer-callback throw is caught per-callback (`VMCb.cpp`); one bad
  body cannot kill siblings or the pump. (Live proof: the user's
  50ms-cadence `Length operator` spam from a corrupted capture — each
  body died, the engine lived.)
- `callFunctionSync` saves/restores the full VM state (stack, locals,
  frame arena, open upvalues) — nested calls cannot corrupt the
  caller's frame.

## 8. Known deviations from a "textbook" discrete-state machine

1. `Suspended` folds five wait kinds. Internally consistent, but every
   probe of wait-state must go through `awaiting_event()`/`deadline` —
   hand-maintained lists have drifted three times (see the table at
   the top).
2. An in-flight interval/timeout body completes even after stop/cancel;
   the body owns its thread. Cancellation bounds *future* fires
   (`c5ccbf0f` drops queued ones), not running ones.
3. No pump drains `pending_timer_callbacks_` in HavelEngine modes —
   bodies run inline in `processAll` via the winning handler. Keep the
   two consumers' guards in sync (§5).

## 9. Debugging playbook — how the three bugs were found

1. **Reproduce with a shape, not the user's config.** Each bug got a
   minimal probe: parked host call in a loop
   (`scripts/tests/scheduler/park_resume_under_load.hv`), stretched
   interval body + stop (`queued_fire_after_cancel.hv`), spin body +
   budget pressure (`budget_exhaustion_at_park.hv`), two counters
   (`dual_goroutine_interleave.hv`). Quiet-box passes prove nothing —
   the park/resume stall is load-dependent; run probes under synthetic
   load (the failure class only appeared at load ~10+).
2. **Trace ONE goroutine end to end** (park site → completion → event
   → delivery → unpark), labeling each step proven/disproven. State
   alone (`Suspended/NONE/EXTERNAL`) is not a lost resume.
3. **Instrument the delivery, not the symptom.** `dumpGoroutineStates`
   (`HAVEL_TRACE_SCHED_STALL=1`), `HAVEL_TRACE_SLEEP=1`,
   `HAVEL_TRACE_CYCLE=1`; `ldd`-style guards log loudly on broken
   invariants (`Pending ... outside goroutine context`).
4. **Check both consumers of any shared resource** — a guard on one
   pump path is invisible on the other (the c5ccbf0f lesson, §5).
5. **Bounded validation over idle-box waiting.** Load average is not
   CPU utilization (counts D-state tasks, decays slowly); a full suite
   under contention is valid evidence. Never block completion on a
   load threshold; never touch other sessions to make the box quieter.

## 10. Regression probes

`scripts/tests/scheduler/` (manual-run; not auto-collected per the
smoke-safety rule — they sleep for seconds and assert wall-clock
progress, so a loaded box must not gate on them):

| Probe | Pins |
|---|---|
| `park_resume_under_load.hv` | `dbe9f3a99` — event-awaiting goroutines must progress under the pump |
| `queued_fire_after_cancel.hv` | `c5ccbf0f` — 0 `body-START`s after `stop-RETURN` (count in `/tmp/sched_probe.log`) |
| `budget_exhaustion_at_park.hv` | `79ef216c` — no orphaned Pending under budget pressure |
| `dual_goroutine_interleave.hv` | pickNext rotation — no monopolization |

Each logs to `/tmp/sched_probe.log` and exits 0/1. Run all four
sequentially and require four rc=0 — they were green twice
consecutively at plan close-out, under load 9–15.
