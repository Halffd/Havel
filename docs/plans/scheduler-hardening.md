---
plan name: scheduler-hardening
plan description: Scheduler completeness and budget hardening
plan status: done (phases 1-6: 193a92b09, 0411497d, 84000572, 8127f5252, 5795c69be; gate 405-0-0 rc=0 782s; probes green twice)
related: execution-path-map.md, specs/conditional-hotkeys.md
---

## Idea

The 2026-11-24 read-only scheduler architecture audit
(`/tmp/opencode/notes/2026-11-24-scheduler-architecture-audit.md`,
`/tmp/opencode/notes/2026-11-22-narrow-investigation.md`) found the
design sound in ownership, cancellation, and error isolation — but
fragile in three places:

1. **Enum-completeness criticality.** The folded `Suspended` state with
   per-kind discriminators (`suspension_reason` × `wait_handle.type`)
   means every probe of wait-state must be enum-complete. Both
   historical lost-resume bugs (`dbe9f3a99`: `hasPendingWork` counted
   `SleepWait` but not `EXTERNAL`; `79ef216c`: park/budget order) and
   `c5ccbf0f` (queued `TIMER_FIRE` ignoring `timer_id`) were incomplete
   enum checks. One new wait kind silently starves goroutines again.

2. **Unbounded timer-callback bodies.** `executePendingTimerCallbacks`
   and `callFunctionSync` bodies run with no instruction budget armed —
   the only **VIOLATED** invariant in the audit. An infinite loop in an
   interval body hangs the pump.

3. **Scattered wait-kind knowledge.** 5 wakeup sources, 44 state-write
   sites across 3 threads; the park/budget ordering exists in two
   hand-copied epilogues that drifted once already (`79ef216c`).

Goal: eliminate the enum-completeness class, close the budget gap,
make epilogue drift structurally impossible, and document the actual
state machine so future sessions stop re-diagnosing it. Each phase is
independently shippable: fail-first probe before the change, full fast
smoke suite after. No behavior change except defect fixes.

Evidence base:
- `docs/known-issues/` — none of the three defects had a durable
  entry; this plan is the durable record.
- Commits: `dbe9f3a99` (pump-starved resumes), `79ef216c`
  (park-before-budget), `c5ccbf0f` (queued `TIMER_FIRE` after cancel).
- Probes: `/tmp/probe_budget_park.hv`, `/tmp/probe_stop_order2.hv`,
  `/tmp/probe_stop3.hv`, `/tmp/probe_user_shape.hv`.

## Implementation

1. **`awaitingEvent(Goroutine)` predicate** on `Scheduler`, derived
   solely from `wait_handle.type` (single source of truth for
   "this goroutine's resume arrives as an event"). Replace the three
   hand-maintained discriminator checks: `hasPendingWork`
   (Scheduler.hpp:705), `wakeSleepingGoroutines` skip-conditions
   (Scheduler.cpp:1094), `suspendedAwaitingResume` (Scheduler.cpp:477).
   Fail-first probe per swap (starved-park shape); fast smoke suite
   after each.

2. **Per-callback instruction budget** in
   `executePendingTimerCallbacks` (VMCb.cpp:757), mirroring
   `tickScheduler`'s `beginFastTick(8 * 8192)`. Fail-first probe: an
   interval body with an infinite loop must be stopped by the budget
   (existing `Timer callback exception` path) while sibling intervals
   keep firing and the pump stays responsive.

3. **Shared CALL-epilogue helper** in `VMDispatch.cpp` owning the
   park-before-budget order for both the inline fast path (:1157) and
   the `op_default` path (:3517) — the two copies drifted once
   (`79ef216c`); the helper makes drift structurally impossible.
   Behavior-neutral; park probes stay green.

4. **`docs/contributing/scheduler.md`** documenting the ACTUAL machine:
   5 states, the two discriminators, all 44 state-write sites grouped
   by owner thread (VM / scheduler-any / IO), the 5 wakeup sources with
   their target predicates, and the two design deviations from a
   proposed discrete-state model (folded `Suspended`; in-flight
   callback body completes after stop by design — body owns its
   thread).

5. **`scripts/tests/scheduler/`** regression probes named after the
   defects they pin: `park_resume_under_load.hv`,
   `queued_fire_after_cancel.hv`, `budget_exhaustion_at_park.hv`,
   `dual_goroutine_interleave.hv`. Manual-run per the smoke-safety
   rule (`scripts/tests/` is not auto-collected).

6. **Final verification**: full gate
   (`ctest -R '^hvtest-smoke$'`, ~74 min), every scheduler probe green
   twice consecutively, coordination broadcast mapping each audit
   finding to its closing commit.

## Notes

- Phase 1+2 are independent; phase 3 is behavior-neutral; phase 4+5
  are documentation/test-only. No phase touches hotkey dispatch
  semantics or the evdev input path.
- The audit's remaining `unresolved` (Nov-13 incident-log attribution)
  stays open and out of scope: it needs the user's binary, not code.
- Non-goal: any discrete-state refactor. The audit found no evidence
  requiring one; the folded state is internally consistent once the
  checks are enum-derived.

## Post-completion policy correction (2026-12-07)

Phase 6's "full gate" was initially treated as an unbounded wait for
load average < 5. That was wrong twice over:

1. **Load average is not CPU utilization.** It counts tasks in
   uninterruptible sleep (typically I/O wait) and decays slowly; a
   threshold of 5 is not evidence that the machine can run the suite.
2. **A validation recommendation must not become a stop condition.**
   The 35-minute smoke run (385 passed / 1 failed) under host
   contention was already the best available full-suite evidence; the
   single failure was a foreign untracked test needing an unimplemented
   filesystem feature — not a scheduler regression.

Corrected policy: make ONE additional bounded full-suite attempt if
resources permit; otherwise record the limitation and finish the
wrap-up on the available evidence. Never block phase completion solely
on load average. Never modify other agents' worktrees or terminate
their sessions to manufacture a quieter host. The suite starving under
contention is evidence of environmental contention, not evidence that
the scheduler hardening is incorrect.
