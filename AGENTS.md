```markdown
# AGENTS.md

## Build System

Primary build: `./build.sh [--mode N] <command>`. Modes 0-20 are unchanged
(`5 build` still means full release with LLVM); what changed is everything
around them. Full help: `./build.sh help`.

```bash
# lifecycle (mode default 6 = Debug+Tests+Lang, no LLVM)
./build.sh build
./build.sh rebuild              # clean + build
./build.sh 5 build              # full release with LLVM
./build.sh run script.hv        # runs the built binary, prints its commit

# tests - four kinds, the distinction matters
./build.sh test --kind quick    # seconds: the two fast gtest targets
./build.sh test --kind gate     # THE pre-merge gate: hvtest --smoke --slow-too
./build.sh test --kind smoke    # hvtest --smoke only
./build.sh test --kind ctest    # full ctest

# fleet - every sibling checkout (/host/havel, /host/havel-2, ...)
./build.sh fleet status         # what is built where, commits, staleness, sizes
./build.sh fleet build          # build all workspaces
./build.sh fleet test           # test all workspaces

# disk - 23G of build dirs across trees; dry-run by default
./build.sh gc                           # report only
./build.sh gc --prune --older-than 14d --yes
./build.sh gc --hardlink --yes          # dedupe identical plugin .so
./build.sh gc --ccache-zero --yes

# resource limits (persisted in ~/.cache/havel-build/limits.conf)
./build.sh limit show
./build.sh limit set max-parallel 2
./build.sh limit set ccache-size 8G     # applies to ccache immediately

# live processes (any agent's builds) + timing history
./build.sh jobs
./build.sh pause <pid> | resume <pid> | stop <pid>
./build.sh report                # avg/min/max per workspace, mode, command
./build.sh doctor
```

### Queueing in the foreground (no backgrounding allowed)

Two agents running `build.sh build` into the same build directory interleave
two cmake runs over one dir and corrupt each other. Every build and test takes
a lock on its workspace + build dir, so the second one WAITS instead of
colliding. The wait is always in the foreground - there is no background mode
and no polling to clean up.

The normal habit, when you suspect someone else may be building:

```bash
# 1. Look before you leap: what is built, and what is currently running?
./build.sh status
./build.sh jobs

# 2a. Queue it. If another agent holds the lock, this BLOCKS in the
#     foreground with a progress line every 30s, then builds, then
#     fires the notifier with the exit status. Nothing to babysit,
#     nothing left running when your session dies.
./build.sh queue build
./build.sh queue test --kind gate
./build.sh queue fleet build        # every workspace, in order

# 2b. Or just wait them out, running nothing yourself:
./build.sh await                    # waits on this tree's default build lock
./build.sh await havel-3-build-debug-build
./build.sh locks                    # who holds what, right now
```

What you will see while queued (this is the whole point - the wait is visible,
not a silent hang):

```
[warn] lock 'havel-3-build-debug-test' is held (pid 418124 bash) - queueing in foreground
  still queued: 30s elapsed, holder: pid 418124 bash
  still queued: 60s elapsed, holder: pid 418124 bash
[ok]   lock acquired after 60s
```

The notifier fires when a queued run finishes: a terminal bell, a desktop
notification if a display is reachable, and an entry in
`~/.cache/havel-build/notifications.log`. Read that file to catch up on what
completed while you were away. `./build.sh notify "text"` emits one manually.

Rules that make this safe:

- Plain `build`, `rebuild`, `test`, `fleet` and their `queue` forms all take
  the same per-directory lock, so they serialize against each other. You do
  not have to remember to use `queue` - but prefer it, because only it
  notifies.
- `await` never runs anything: it is the polite "I'll go after you" that
  leaves the other agent's build untouched.
- If your session dies mid-build, the lock's recorded pid dies with it; the
  next `locks` call reports the lock free and the next run takes it. No stale
  lock can wedge the tree.
- Never `kill -9` a build to "clear" a lock. Use `./build.sh stop <pid>`, which
  takes down the whole tree cleanly and lets the lock release normally.

Conventions that are now script-enforced:

- Every build/test run records duration and exit status to
  `~/.cache/havel-build/times.jsonl`; `report` reads it. Check `report`
  before claiming a build is "usually fast".
- `status` and `which` never trust file mtimes: they ask each binary what
  commit it contains. See the "Always name the exact binary path" rule below.
- `pause`/`resume`/`stop` signal a process and its descendants, never the
  process group - a build inherits the caller's pgid, so a group signal
  freezes the shell that started it.
- `gc --prune` and `--hardlink` are no-ops without `--yes`.
- Every build and test takes a per-workspace+build-dir lock, so concurrent
  runs queue behind each other in the foreground instead of interleaving two
  cmake runs into one directory. See "Queueing in the foreground" above.
- `help`'s mode table is generated from `BUILD_CONFIGS` at runtime; the old
  hand-written one claimed mode 16 had tests enabled and omitted modes 17-20.

Common commands (legacy forms still work):
- `./build.sh 5 build` - Full release with LLVM
- `./build.sh 6 build` - Fast debug (no LLVM)
- `./build.sh detect` - environment check (now `doctor`)

## Executables

| Binary | Purpose |
|--------|---------|
| `build-debug/havel` | Main application |
| `build-debug/havel-lsp` | Language Server Protocol |
| `build-debug/hvtest` | Unified .hv test runner (smoke/cfg suites) |

Run Havel scripts: `./build-debug/havel script.hv`

## Architecture

### Directory Structure

**Core Application** (`src/`)
- `core/` - Core application logic (config, hotkey, mode, display, IO, window management, media, OCR, process launcher)
- `host/` - Host module system for extensible functionality
- `modules/` - Havel language host modules
- `extensions/` - Native extension modules (GUI, image, OCR, Qt, GTK, ImGui)
- `utils/` - Cross-cutting utilities (Logger, File, CrashHandler, JSON, etc.)
- `havel-lang/` - Havel scripting language implementation
- `tests/` - Unit test utilities

**Havel Language Implementation** (`src/havel-lang/`)
- `compiler/` - Bytecode compiler (pipeline, IR generation, optimization)
  - `vm/` - Stack-based virtual machine
  - `gc/` - Garbage collector
  - `core/` - Builtin values and types
- `lexer/` - Lexical analysis
- `parser/` - Syntax parsing (expression, statement, pattern parsers)
- `semantic/` - Type checking, symbol table, module resolution
- `runtime/` - VM execution engine
- `stdlib/` - Standard library modules (Math, String, Array, etc.)
- `errors/` - Error reporting and diagnostics
- `lsp/` - Language Server Protocol support
- `llvm/` - LLVM JIT integration (optional)

### Compiler Pipeline

1. **Lexer**: Tokenizes source into tokens
2. **Parser**: Builds AST with precedence climbing for expressions
3. **Semantic Analyzer**: Type checking, symbol resolution, module imports
4. **Bytecode Compiler**: Generates bytecode IR, optimizes, emits final bytecode
5. **VM/JIT**: Executes bytecode or compiles via LLVM

### Host Module System

Modules in `src/havel-lang/stdlib/` provide host functions to Havel scripts:
- `HotkeyModule` - Global hotkey registration
- `WindowModule` - Window manipulation
- `MathModule`, `StringModule`, `ArrayModule` - Standard data operations
- `FsModule`, `ProcessModule` - System interaction
- `TypeModule` - Type introspection

## Testing

- **C++ unit tests**: `tests/` directory, gtest-based, built when ENABLE_TESTS=ON
- **Havel script tests**: `scripts/*.hv` files
- **Havel script tests**: `scripts/smoke/*.hv` files run via `hvtest --smoke` (replaces the retired `havel-bytecode-smoke` runner)
- **Per-test header directives** (first 20 lines of a script, parsed by hvtest):
  - `// smoke: flags = --tiering ...` — extra runner flags appended to the default self-hosted invocation
  - `// smoke: env = VAR=value ...` — per-test environment overrides (e.g. `HAVEL_TIER1_MODULES=1`)
  - `// smoke: tier = slow` — marks a GC/tiering stress test as slow-tier
  - `// smoke: max-instructions = <count>` — overrides the per-test instruction budget (default 50M)
- **No per-test timeout budget**: hvtest does not time out a smoke script
  by wall-clock time. A script's verdict depends on its assertions, not on
  how long the machine took to run it. A budget that killed a script
  mid-run reported a FAIL for code that was correct, so the verdict tracked
  the machine's load rather than the code.
- **Instruction budget instead**: hvtest bounds each script's WORK with the
  VM's `--max-instructions` (default 50M). A script stuck in an infinite
  loop is stopped by the VM itself and reported as
  `[FAIL] <name> (infinite loop: exceeded the N-instruction budget)`.
  This bound is load-independent: a busy machine cannot trigger it, and a
  script that legitimately sleeps for minutes is unaffected. A script that
  needs more work declares `// smoke: max-instructions = <count>` in its
  header. Long-running-by-design scripts (stress runs, benchmarks) are
  excluded from the auto-collected suites entirely - see `--long` below.
- **Test tiers**: bare `hvtest --smoke` skips slow-tier tests (dev loop).
  The pre-merge gate (ctest `hvtest-smoke`) runs `--smoke --slow-too` (full
  set). `--only-slow` runs just the slow tier. When touching GC internals
  or the tiering system, run the full set deliberately.
- **Suites**:
  | Command | What it runs |
  |---------|--------------|
  | `hvtest --smoke` | `scripts/smoke/*.hv` (the main suite) |
  | `hvtest --unit` | `scripts/tests/unit/*.hv` (language unit tests) |
  | `hvtest --long` | `scripts/stress/`, `scripts/tests/stress/`, `scripts/benchmarks/` - opt-in only |
  | `hvtest --scripts` | smoke + integration + tests/main |
  | `build.sh test --kind unit` | same as `hvtest --unit` |
  | `build.sh test --kind long` | same as `hvtest --long` |

  `scripts/tests/unit` was written but never wired into any runner: the
  directory was referenced nowhere in the build or test infrastructure, so
  a regression in any of its 250+ language tests went unnoticed. It is now
  collected by `hvtest --unit` and by the ctest gate `hvtest-unit`.
  Every script there is side-effect free (no `fs.write`, no `process.run`,
  no mouse/keyboard/brightness/window calls).

  Deliberately NOT auto-collected, because they touch the real machine or
  are long-running by design:
  | Directory | Why it stays out |
  |-----------|------------------|
  | `scripts/tests/io` | real input injection |
  | `scripts/tests/window` | real window manipulation |
  | `scripts/tests/events` | real fs watchers / event sources |
  | `scripts/tests/mod` | contains a brightness regression test |
  | `scripts/tests/stress`, `scripts/stress` | long-running by design |
  | `scripts/benchmarks` | long-running by design |
- **JIT/tiering verification protocol**: "compiles clean" is not
  verification for JIT/tiering work. The default dev build (build-debug)
  has NO JIT backend (`ENABLE_CRANELIFT` is off by default), so "tests
  pass" against it is an interpreter-only claim — `--tiering` flags
  included. Tiered runs self-declare: a run that never tiers prints
  `[tiering] WARN: ... the JIT was not exercised` at shutdown.
  To verify any change touching tiering, the JIT, the cranelift
  backend, ORC tier-2, or anything the JIT calls (bridges, write
  barriers, GC safe points), run exactly:
  ```bash
  scripts/ci/jit-parity-test.sh
  ```
  Not `make`, not `ctest`, not `./build-debug/havel script.hv`. The
  wrapper runs each candidate smoke script interpreted AND tiered,
  requires tier1 transitions > 0 (a "tiered" run that never tiers is a
  FAIL), fails on tier-1 compile refusals that silently fall back to the
  interpreter, diffs script-visible output between interpreter and JIT,
  and puts every run under a timeout so a hung miscompile fails in
  seconds. It exits 0 only when every script passes all of that.
  Commit messages for JIT/tiering changes must paste the actual gate
  output:
  ```
  Verification:
    ran: scripts/ci/jit-parity-test.sh
    output:
      PASS for_loop_range (tier1=1)
      ...
      jit-parity: 6 passed, 0 failed
    exit: 0
  ```
  If you skip this gate because it might fail, hang, or produce unclear
  output: say so explicitly. Do not claim success on a subset without
  naming the subset. Bad: "tests pass." Good: "Compiles. Did not run
  scripts/ci/jit-parity-test.sh because <reason>; blocking on <what>."
- **Brightness hardware test**: `brightness_test` — **NOT in ctest**. Applies real monitor changes.
  **Run manually only with visible monitor:**
  ```bash
  ./build-debug/brightness_test
  ```
  Requires interactive confirmation; restores state on exit. NEVER run headless/SSH.
- **FORBIDDEN in smoke/integration tests: any script that performs real I/O,
  brightness, or dsl input.** See "NEVER put hardware-touching scripts in
  smoke or integration tests" below for the full rule and rationale.

### NEVER put hardware-touching scripts in smoke or integration tests

`scripts/smoke/` and `scripts/integration/` are collected automatically by
`hvtest --smoke` / `hvtest --scripts` and run by the ctest gate
`hvtest-smoke`. A test placed there is executed by everyone who runs the
suite, on a real desktop, with no per-test confirmation. Do NOT add scripts
that:

- **Touch brightness** — anything calling `brightness.*` (get/set/increase/
  decrease/toggle, temperature, gamma). `brightness.set()` with one argument
  is the **ALL-monitors** overload: it rewrites the gamma ramp of every
  attached display. `brightness_test` is already excluded from ctest for
  exactly this reason.
- **Perform real I/O** — `io.*`, `mouse.*` (`move`, `moveRel`, `click`,
  `scroll`, `pos`), `keyboard.*` (`tap`, `send`, `typeText`, `keycode`),
  `hotkey.trigger`, `window.*` (`raise`, `focus`, `move`, `close`).
- **Use dsl input forms** — `lmb`, `{Home}`, `< mouse`, `m(x, y)`, `r(dx, dy)`,
  `w(dx, dy)`, `click()`, or a bare string literal used as an implicit
  "type this" inside a `dsl {}` / hotkey block. These compile to real host
  input calls; the sugar hides them from a grep for `mouse.`/`keyboard.`,
  which is how they slipped into the suite.

The headless sandbox (`--headless`, `HAVEL_HEADLESS=1`, cleared `DISPLAY`/
`WAYLAND_DISPLAY`/`XAUTHORITY`/`DBUS_SESSION_BUS_ADDRESS`) is a defence in
depth, not a licence. Its effectiveness is **unverified**: an earlier attempt
to measure it with `strace -e trace=openat,write` captured none of the
syscalls X11 actually needs (`socket`, `connect`, `writev`, `ioctl` were all
zero), so the apparent "0 X11 connections" was an artifact of the trace
filter, not a result. The apparent 2990 `libX11.so.6` hits were `ld.so`
probing its search path, all `ENOENT` — the loader looking, not a gate
refusing. Additionally, dsl input reaches host functions whose gating is
per-call-site rather than central, and `X11Adapter::Init()` has no headless
guard of its own. Never add a script whose *worst case* is a user losing
their brightness settings or getting a key/mouse event they did not ask for.

If you need to test these features, the options are, in order:

1. **Test the pure function**, not the hardware. `brightness_ramp_test`
   (gtest) exercises gamma-ramp maths against a synthetic
   `XRRCrtcGamma`, no display needed.
2. **Assert on the module's source** when the defect is argument forwarding or
   shadowing. Reading a file and checking its text is safe; calling the
   function is not. See `scripts/smoke/test_issue_gutted_file_handlers.hv`,
   which resolves the input globals `click` and `move` to prove they exist
   but deliberately never invokes them.
3. **Use `havel --lint FILE` for syntax/compile coverage.** It parses,
   type-checks, and bytecode-compiles without executing the script, so IO
   *syntax* can be covered with no side effects. Verified: `--lint` on a
   script containing `fs.write`, `mouse.move`, and `keyboard.tap("Home")`
   exits 0 and creates no file; malformed dsl sugar fails with a source
   location and a non-zero error count. This is the correct way to keep
   coverage of constructs like `lmb`, `{Home}`, `< mouse`, `m/r/w/click()`.
   A smoke script may shell out to `--lint`; it may not run the linted file.
4. **Put it in `scripts/tests/`** (not `smoke`/`integration`), so it is not
   auto-collected, and run it by hand only with the user's screen in view.
   Hardware-specific checks belong in `scripts/tests/io/`; scripts that
   apply real display or input state belong in `scripts/hardware/`.

There is no opt-in path into `smoke`/`integration`. A script in those
directories executes on every contributor's machine with no per-test
confirmation, so "explicitly gated" is not a mitigation — it only moves the
blast radius to whoever passes the flag. If a test cannot be made
side-effect-free, it does not belong there.

If you are unsure whether a script is safe, treat it as unsafe.

CI runs: CMake configure → build → hvtest smoke → ctest

```bash
# Run a single Havel script
./build-release/havel run script.hv

# Run test suite
./build-debug/hvtest

# Run specific test script
./build-debug/havel run scripts/test_basic.hv

# Run with full debugging
./build-debug/havel run scripts/test.hv -d -dl -dp -da --debug-bytecode --debug-jit
```

## Dependencies

Critical (fatal if missing):
- X11, Xtst, Xrandr, Xinerama, Xcomposite
- spdlog, nlohmann_json (pkg-config)
- Lua 5.4
- Tesseract OCR, Leptonica, OpenCV

Optional (graceful fallback):
- LLVM (JIT compilation)
- Qt6, GTK4, ImGui+GLFW (UI backends)
- PipeWire, PulseAudio, ALSA (audio)

## Build Quirks

- **Compiler**: Clang is forced (`CC=clang CXX=clang++`)
- **C++ Standard**: C++23
- **Debug builds**: ASAN + UBSAN enabled automatically
- **Release builds**: Thin LTO + native march + visibility hidden
- **LLVM ↔ Havel Lang**: LLVM JIT requires ENABLE_HAVEL_LANG (auto-enabled if missing)
- **Qt6/MOC conflicts**: `#define True=1`, `#define False=0`, etc. to fix keyword conflicts

### Always name the exact binary path

**Never write `havel`, `the debug build`, or `build-debug/havel` without the
absolute path.** A checkout accumulates many build directories, and the same
relative path means different binaries in different trees. Both of these have
happened here:

- You run `/host/havel-3/build-debug/havel` while the user runs
  `/host/havel/build-debug/havel`. Same filename, different trees, different
  commits. The user's result then does not reproduce with "the same" binary.
- A newer mtime does not mean newer code: `build-release/havel` was touched
  more recently than `build-tsan/havel` while carrying an older commit.

Rules:

1. Every build, run, test and gate invocation uses the **absolute path**:
   `/host/havel-3/build-debug/havel script.hv`, never `./build-debug/havel` or
   a bare `havel`.
2. Before claiming a result, state which binary produced it, with the path AND
   the commit it self-reports (`havel --version` prints `commit <sha>`).
3. When you did not build it, say so. Do not present a pre-existing binary's
   output as evidence for your change.
4. Rebuilding the `havel` target does NOT rebuild the module plugins. If you
   changed anything under `src/modules/`, build `havel_mod_<name>` too, or the
   binary will load a stale `modules/havel_mod_*.so` and your change will appear
   to do nothing. This cost real debugging time twice.

Run `scripts/which-havel.sh` to see every built binary, which tree it belongs
to, which commit it actually contains, and whether its module plugins are
stale:

```bash
scripts/which-havel.sh            # table + which one to use
scripts/which-havel.sh --path     # just the recommended path
scripts/which-havel.sh --json     # machine-readable
```

Exit 0 only when a runnable binary matches `HEAD`; exit 1 when none does.

## Development

### Build Mode Selection
- Use modes 0-5 with LLVM for full functionality (requires LLVM dev libraries)
- Use modes 6-9 without LLVM for faster builds on systems without LLVM
- Mode 0: Debug with all features (default for development)
- Mode 5: Release with all features (default for distribution)

### Common Development Tasks

```bash
# Quick iteration without LLVM
./build.sh 8 build && ./build-debug/havel script.hv

# Full test run
./build.sh 0 test

# Debug a specific issue
./build.sh 6 build
gdb --args ./build-debug/havel run test.hv -d -dbc -da -dp -dl -batch -q -ex ... # Or use tmux
```

### Debugging the Language
- Use `scripts/tests/*.hv` files for language feature testing
- Compiler errors are reported with source locations via the error system
- VM execution traces available in debug builds
- Use `--debug-bytecode` flag for bytecode execution tracing
- Use GDB-style hvdb tool and debug object methods when debugging runtime, vm or bytecode errors

### Adding New Features
- **New host function**: Add to appropriate stdlib module, register in module's `register_*_functions()`
- **New syntax**: Modify lexer, update parser for new grammar, add AST node, update semantic analyzer
- **New builtin type**: Add to `src/havel-lang/core/Value.hpp`, update VM operations


## Code Rules

1. No stubs. Every function has a real implementation.
2. No "would". Write real code or say you don't know.
3. No parallel implementations. One file per feature.
4. No scope creep. Do exactly what was asked.
5. No documentation of broken things. Fix it instead.
6. Do not reimplement existing things.
7. Verify before marking done. Show output or test result.
8. Fix one thing, confirm it works, then move to next.
9. Do not add abstraction layers over broken abstraction layers.
10. No hardcoded placeholder values. Real values from real APIs.
11. **No hand-maintained duplicate lists of registered names.** If a set of
    names (host functions, module names, opcodes, hotkey identifiers, etc.) is
    already registered somewhere at runtime via a macro, decorator, or registry
    call (e.g. `HAVEL_MODULE_PLUGIN_EAGER`, `registerHostFunction`, etc.), no
    other part of the codebase may re-declare that same set as a separate
    hardcoded literal list (e.g. a `std::vector<std::string>` of names typed
    out by hand). Instead:
    - Derive it: pull the list from the actual registry/macro-expansion where
      it's needed (iterate a static registration container, or call
      `vm->getHostFunctionNames()` / equivalent), even if that requires
      exposing a lightweight accessor for VM-less code paths.
    - If deriving is genuinely not possible (e.g. a build-time-only path with
      no VM instance available), the hardcoded list MUST ship with an automated
      drift check: a test or CI script that greps the real registration sites
      and diffs against the list, failing the build on mismatch. A comment
      saying "keep this in sync" does not satisfy this rule; only an automated
      check does.
    - Before adding any new name to such a list by hand, verify it against the
      actual registration source (grep the macro invocations), not from memory
      or pattern-matching on what "sounds like it should be there."

## Commit Rules

12. No capslock in commit messages.
13. No emoji in commits.
14. Commit messages are for humans, not marketing.
15. No hype words (synergy, paradigm, revolutionary, ecosystem, zero-cost abstraction).
16. No emoji in code comments unless the bug is genuinely funny.

# Blocking Bugs

If a pre-existing bug prevents testing, debugging, or validating your changes, it is now IN SCOPE.

Do not classify blocking bugs as "pre-existing", "out of scope", or "unrelated".
Fix the blocker first, then continue with the original task.

Only leave a blocking bug unresolved if you can clearly explain why it cannot be fixed with the available information.

# Git

Never run `git checkout`, `git reset`, `git clean`, or discard changes unless explicitly instructed.

Any destructive git operation on a file with uncommitted changes requires an explicit human confirmation prompt before running. No exceptions. This includes (non-exhaustive):
  - `git checkout -- <file>` / `git restore <file>` / `git reset --hard`
  - `git stash` when used to discard (not switch context)
  - `git clean -fd` / `rm` on tracked files
  - Any other command that overwrites or discards uncommitted state

The confirmation must be a real question ("Uncommitted diff present on X. Discard? y/n"), not a silent inference. Do not reason yourself out of this rule. You cannot tell "your" changes from the user's by inspection — uncommitted state is uncommitted state. Even if you only edited the file yourself, the same file may contain unrelated uncommitted user work you would be destroying too. When in doubt: ASK, do not act.

Do not revert your own changes simply because the build or tests fail.
Fix the root cause instead.

Commit every completed task before starting unrelated work.

If merge conflicts occur, resolve them instead of discarding work.

# Stash

Do not use `git stash` as a debugging tool.

Only stash when there is a clear reason (switching branches, preserving work, etc.).

Do not spend time proving whether a bug existed before your changes unless explicitly asked.

# Debugging

A successful build is not considered success if the original bug still exists.

Do not use debug prints as the primary debugging strategy.

Prefer:
- reading the code
- tracing execution
- inspecting state
- using the debugger
- identifying the root cause

# Failure Recovery

If your change breaks the build:
1. Read the error.
2. Fix your change.
3. Rebuild.
4. Repeat until the build succeeds.

Do not abandon your implementation by reverting it.

# Priorities

Priority order:

1. Fix crashes and blockers preventing testing.
2. Restore a working build.
3. Complete the requested task.
4. Clean up and refactor.

Never optimize, refactor, or implement new features while a blocking crash prevents validation.

# Scope

Do not narrow the task by yourself.

If solving the requested task requires fixing another bug, dependency, or infrastructure issue, that work is considered part of the task.

Do not declare work "out of scope" unless explicitly instructed by the user.

# Repeated Actions

Do not repeat the same sequence of commands expecting a different result.

If the same command fails twice for the same reason, stop and investigate before trying again.

# Root Cause

Do not stop after identifying the root cause.

A task is complete only when:
- the root cause is fixed,
- the project builds,
- and the original issue is verified to be resolved.

# ⚠️ HAVEL SYNTAX RULES (READ BEFORE CODING) ⚠️

IF YOU GENERATE HAVEL CODE THAT USES:
- Semicolons at every line → REJECTED (use only for inline separation)
- Variable declaration with let → REJECTED  (use python-style declaration)
- Do NOT say every variable is scope-only or global-only, python-like declaration
- const keyword → REJECTED  (use uppercase or kotlin-like val)
- `export` keyword → REJECTED
- 'self' or 'this' with complex functions in modules/scripts instead of classes - REJECTED (Use @ and class if needed)
- `hotkey "Ctrl+Shift+F1" {}` → REJECTED (use `^+F1 => { }` syntax)
- `hotkey.register()` → REJECTED (only in loops/objects, use `F1 => { }` syntax)
- Explicit returns → REJECTED (use implicit)
- this keyword → REJECTED (use @ ruby-style)
- static keyword → REJECTED (use @@)
- # comments → REJECTED (use //)
- parseInt/parseFloat - REJECTED (use int() or num())
- impl x for - REJECTED (use colons, class :)
- Objects prentending to be sets - REJECTED (sets and tuples already exist, python-style {})
- end, do or then - REJECTED (use block brackets)
- String concatenation with +, commas, dot or newlines → REJECTED (use ${var} or $var string interpolation)
- f-strings - REJECTED
- Doing complex things on modules that could be made into classes/structs - Then use them instead
- and, or - use &&, || and !
- range() - REJECTED (use `0 .. n` or `start .. end` for ranges)
- types: str, int, num (float), bool, array, object, set, tuple, fn and nil
THE COMPILER WILL ERROR ON THESE PATTERNS. DO NOT USE THEM.
Function calls without parenthesis - ALLOWED
DO NOT THINK ABOUT WHAT HAVEL SYNTAX SHOULD BE

## Module System

Havel uses **Python-style modules**:
- Every top-level function, variable, and class is exported.
- No `export` keyword.
- Prefix with `_` to indicate "private by convention" (not enforced).
- Module consumer: `use mymodule` or `use { fn } from "mymodule"`.

## NO host_global_names

- NEVER reintroduce `host_global_names` set.
- The compiler uses runtime dispatch via `CALL` + `HostFunctionRef`.
Host functions are registered via `registerHostFunction()` and exist as globals.
- `host_global_names` was removed because it duplicated runtime information and caused desync bugs.
- If you see `host_global_names` in code → DELETE IT.
- If you think you need `host_global_names` → YOU ARE WRONG.

If  touching Parser.cpp, Lexer.cpp, ByteCompiler.cpp for NON-BOOTSTRAP reasons:

STOP
redirect to havel equivalent in modules/lang
fix it there instead

## IO, UI, and Event-Loop Testing

### General rules

* NEVER run user-facing hotkey scripts, interactive IO scripts, persistent event loops, UI applications, or servers/sockets directly as tests if they can block waiting for user input or remain running indefinitely.
* Before testing, inspect the entry point and determine whether the process is interactive, persistent, or capable of affecting real user input, audio, displays, or other devices.
* Prefer a dedicated, reproducible test in `hvtest` or `scripts/tests` that exercises the actual feature under test.
* Tests MUST have explicit timeouts, bounded waits, and cleanup for child processes and temporary resources.
* Do not start duplicate builds, test processes, or background jobs while an earlier equivalent job is still running.
* Do not treat successful compilation, process startup, mocked return values, or the existence of output files as proof that the feature works.

### Test fidelity

* Exercise real implementation logic wherever practical.
* Use mocks or controlled input injection only for external dependencies that cannot safely or reliably be exercised in the test environment.
* Do not replace the behavior being tested with a fake implementation or write tests that pass without exercising the relevant production code.
* Clearly distinguish unit tests, integration tests, and environment-dependent tests.

### VM and desktop integration

* If running inside a VM, first verify that it is isolated and identify the available virtual hardware and input/display interfaces, such as virtio, virtual video, shared folders, and input devices.
* Use isolated virtual input injection, such as `uinput` or X11 automation, only when supported and safe. Do not inject input into the host or an unrelated user session.
* If Xorg is unavailable, start a minimal isolated X session only when required and feasible.
* If Wayland is active, use compatible automation and accessibility interfaces; do not assume X11 automation will control native Wayland windows.
* For UI tests, capture screenshots when useful and verify expected text, visual regions, and interaction outcomes. Use accessibility/UI inspection or pixel checks when appropriate.
* Do not claim visual or interactive correctness based on a screenshot alone.

### Reporting

* Report the exact test commands, exit status, timeout status, and relevant failures.
* Identify tests that could not run because of missing display, input, permissions, VM support, or other environmental constraints.
* Clean up only processes and resources created by the test. Never terminate unrelated user processes or modify user configuration without authorization.

## Script execution pipeline
Default parse/compile path is the C++ pipeline in `src/havel-lang/` (Lexer.cpp -> Parser.cpp -> ByteCompiler.cpp). For anything in those files: do the change there, don't redirect to modules/lang.

**Self-hosted mode (`--self-hosted`) is DEPRECATED and retired.** The C++ pipeline is the only maintained path. `modules/lang/` is reference-only: it is not installed, not built, and it does not parse under the C++ pipeline (several files use method shorthand and other constructs the parser rejects). Do not:
- add features to the self-hosted path
- redirect C++ parser work into `modules/lang`
- treat parse failures in `modules/lang/*.hv` as regressions of the C++ parser

A stray-brace fix in `modules/lang/` is still acceptable housekeeping, but it is not required and not worth further effort.

ONLY VM and existing host modules remain in C++ (until modules havel migration)

## NO #undef on X11 or Qt
This repo uses include/x11.h and include/qt.hpp for dealing with macro conflicts
NEVER do #undef Status
NEVER do #undef Bool
NEVER use x11_includes.hpp IT'S  BROKEN
IF you think you need to do that YOU ARE WRONG
Instead
- Use #include "qt.hpp" after other Qt includes
- OR #include "x11.h" when not dealing with Qt at that file or class

## 🔴 INPUT DEBUGGING: EVDEV FIRST — THE USER NEVER USES THE X11 ADAPTER 🔴
The user's input stack is evdev. ALWAYS. On EVERY user-reported input error
(hotkeys not firing, keys eaten, grabs stuck, mouse dead), check the evdev
path FIRST before touching anything X11:

1. `EventListener` backend selection → must be `using 'evdev' input backend`,
   NOT `using 'x11' input backend` (that line in the log means the evdev
   path failed to start and it silently fell back — that fallback IS the
   bug, not a harmless detail).
2. `/dev/input/event*` access (`grabDevices`, device open failures,
   `IO::SetAnyKeyPressCallback: eventListener is null`).
3. `EvdevAdapter` reads, key-code mapping (`KeyMap`, `evdev.codeToName`),
   grab (`EVIOCGRAB`) state.
4. X11 grab state (`XGrabKey`) is DIAGNOSTIC CONTEXT ONLY: the user's key
   events arrive through evdev reads, so an X11 grab tells you nothing
   about whether their hotkeys fire. Do not root-cause a user input bug in
   X11IOBackend/X11Adapter. X11 remains relevant for window queries
   (active window, title/class) and brightness — input dispatch is evdev.

Never reject or question relevance of user input.
Assume all input is intentional and relevant, even if it appears unrelated.
Do not warn about topic changes.

# 🔴 CRITICAL: NO GASLIGHTING 🔴

When a user reports an error:

1. **BELIEVE THE USER.** The error is real. It was not "expected behavior."
2. **DO NOT DEFLECT.** Do not say "this is intended" unless the user explicitly asked "is this intended?"
3. **DO NOT BLAME THE USER.** Do not say "you must have changed something" unless you have specific evidence.
4. **INVESTIGATE.** Read the code. Find the root cause. Fix it.
5. **FIX, DON'T EXPLAIN AWAY.** If you can't fix it, say "I don't know" and ask for help.

## If you catch yourself saying any of these, STOP:

- "This is expected behavior"
- "The error is intended"
- "You need to run in [some mode]"
- "The test is legacy"
- "The codebase is correct"
- "You must have changed something"
- "This worked before, maybe you updated something"
- "That's not a bug, it's a feature"

## Instead, say:

- "I see the error. Let me investigate."
- "The error is real. Let me find the root cause."
- "I don't know why this is happening. Let me trace the code."
- "The error is in [file:line]. Let me fix it."
## Method Calls

Havel modules do NOT have implicit `self`.

If a function is declared:

connect(path)

then it receives ONE argument.

Do NOT rewrite it as:

connect(self, path)

Do NOT assume Python, Lua, JavaScript, Ruby or C++ method semantics.

Only classes using `@` have receiver semantics.

## Standard library modules are implemented in Havel

A stdlib module is `.hv` source whose logic is Havel. It may call host
functions for what only C can do: syscalls, GL, and FFI to a foreign
library with a stable C ABI.

It may NOT be a wrapper around another language's package ecosystem.

The repo already demonstrates the correct shape, and it predates any
recent work:

- `modules/std/sqlite.hv` ffi-opens `libsqlite3.so` and calls
  `sqlite3_open`/`prepare_v2`/`step`. The C library is the dependency,
  and the query logic is Havel.
- `modules/std/net/http.hv` implements `parseUrl`, `request`, `get`,
  `post`, `postJson` and an HTTP server in Havel.
- `modules/std/net/tls.hv`, `websocket.hv`, `graphql.hv` - protocols,
  not Python package names.
- `modules/ml/scipy.hv` and `modules/ml/torch.hv` implement linear
  algebra and tensors in pure Havel over a raw ffi buffer, with **zero**
  references to any Python module.

What is not a stdlib module:

- `modules/ml/numpy.hv` that is `py.import("numpy")` with a wrapper on
  top. Delete it and extend `matrix.hv`, or bind BLAS via FFI for the
  hot path.
- `modules/ml/pandas.hv` that wraps `py.import("pandas")` when a
  `dataframe.hv` over `array` and `object` belongs there instead.
- `modules/ml/boto3.hv` when `modules/std/net/http.hv` plus
  `modules/std/crypto.hv` (base64Encode, hexEncode) can sign an AWS
  request in Havel directly.
- `modules/ml/docker.hv` wrapping a Python SDK when the Docker HTTP API
  is REST over the existing `http.hv`.
- FFI to Python, Ruby, Node or any language runtime as the
  implementation of a stdlib module. There is no `py.import` in the
  in-repo precedent for any stdlib module.

The CPython bridge (`src/modules/python/PythonModule.cpp`) exists for
user scripts calling Python code the user already has. It is not a
foundation for the stdlib, and its presence is not a licence to ship
Python packages as `.hv` files.

The test, applied to every module you write: **if you delete the runtime
the module wraps, does it still have logic?** If the answer is no, it is
a shim. Delete it and write the module in Havel.

This is the same failure the rest of this file already forbids - the WM
as C++ with Havel bindings instead of Havel over the compositor, a
second Qt UI instead of the UI module, a new event loop instead of the
fiber scheduler. Each one treats Havel as an interface layer over some
other system. A `.hv` file that calls `py.import` is that mistake with a
file extension on it.

A test-coverage gap is the tell, not the excuse. A stdlib module that
is Havel can be exercised directly; one that is a Python shim needs a
multi-gigabyte dependency chain installed before a single assertion can
run, so its tests get written as "skip if not installed" and never run.

1. Every test fails first	If it passes on first run, it's useless
2. Every test has an assertion	print("hello") is not a test
3. Test one thing at a time	One test = one feature/bug
4. Name describes what it tests	test_closure_upvalue.hv → tests upvalues
5. No magic numbers	if x == 42 → why 42?
6. Comment what you're testing	Top of file: what, why, expected result
7. Clean up after itself	If it creates files, delete them
8. Runs anywhere	No dependency on ~/scripts/ or specific files
9. No garbage printing	Only print on error or final result
10. Regression test named after bug	test_issue_42_upvalue_capture.hv

## Agent Discipline: Stop Exploring, Start Engineering

The objective is to complete the requested task, not to produce an exhaustive
exploration transcript.

### 1. Exploration Has a Budget

- Inspect the relevant implementation paths once.
- Use targeted searches instead of repeatedly running the same command.
- Once the implementation path and constraints are established, stop exploring
  and implement.
- Do not repeat a command unless the previous result was incomplete, stale, or
  materially changed.
- If a command produces no new information, do not rerun it without a specific
  hypothesis.
- After two unsuccessful attempts at the same approach, change strategy.

### 2. Make Reasonable Engineering Decisions

Do not ask the user to decide ordinary implementation details.

Choose the smallest implementation consistent with the existing architecture,
conventions, and requirements.

Ask only when:

- A genuinely irreversible decision is required.
- Requirements conflict.
- User data could be affected.
- Multiple architectures have materially different long-term consequences that
  cannot be resolved from the existing design.

Do not ask permission to perform an already requested task.

### 3. Environmental Failures Are Not Automatic Stop Conditions

When the environment is constrained:

1. Identify the actual failure.
2. Determine whether it is related to the change.
3. Use a smaller or more targeted verification.
4. Preserve available evidence.
5. Continue with independent work.

Do not repeatedly retry a test that is predictably blocked by the same
environmental condition.

Do not claim environmental failures prove correctness.

Do not abandon the entire task because one optional verification step is
unavailable.

### 4. No Repetitive Narration

Do not emit progress messages describing every command, file inspection, or
attempted approach.

Do not repeat the same diagnosis in multiple messages.

Do not produce long explanations of why a command timed out unless the timeout
materially changes the engineering decision.

Keep internal exploration internal.

### 5. Completion Reports Must Be Concise

Default final report:

- **Changed:** What was implemented.
- **Verified:** Tests and actual results.
- **Unverified:** Only material remaining gaps.
- **Commit:** Hash, if committed.

Do not include a full exploration history.

Do not repeatedly apologize for environmental limitations.

Do not ask the user to perform work that the agent can reasonably complete
itself.

### 6. Never Confuse Activity With Progress

Repeated searches, repeated failed builds, repeated explanations, and repeated
requests for permission are not progress.

When stuck, identify the missing information and choose a different method.

The goal is a verified implementation, not an impressive transcript.

## Debugging Discipline

Debugging is an evidence-driven process. Do not discard evidence when changing hypotheses.

When investigating a bug:

1. Form a concrete hypothesis.
2. Add targeted instrumentation if needed.
3. Reproduce the failure.
4. Record what the instrumentation proves or disproves.
5. Keep useful instrumentation while investigating adjacent hypotheses.
6. Only remove instrumentation after the relevant behavior is understood
   and the instrumentation is no longer diagnostically useful.
7. If the debug prints contains good useful information turn THEM into havel::debug logs within its specific category

Changing hypotheses is expected. Losing evidence is not.

If a hypothesis is disproven:
- explicitly record what was disproven;
- preserve any instrumentation that remains useful;
- formulate the next hypothesis from the observed evidence;
- do not revert or delete diagnostic changes merely because the hypothesis changed.

Never use "cleaning up debug prints" as a reason to remove instrumentation
during an unresolved investigation.

Prefer adding instrumentation incrementally over repeatedly adding and
removing the same probes.

## Debugging State

Maintain a clear distinction between:

- OBSERVED: directly established by execution/logs/tests
- HYPOTHESIS: plausible but unverified explanation
- DISPROVEN: hypothesis contradicted by evidence
- UNKNOWN: not yet established

Never describe a hypothesis as a fact.

Before changing direction, summarize:
- what was tested;
- what happened;
- what that proves;
- what it rules out;
- what remains unknown.

Do not repeatedly revisit a disproven hypothesis unless new evidence
contradicts the previous conclusion.
## Completion Gate — NON-NEGOTIABLE

NEVER claim:
- "all tests pass"
- "all objectives completed"
- "no further action needed"
- "fixed"
- "verified"

unless you have fresh command output proving the claim.

For test completion, the evidence MUST include:
1. The actual test command executed.
2. The complete final summary from that command.
3. Exit code == 0.
4. No individual test timed out.
5. No test was skipped because it was slow.
6. No test was terminated manually.

If the full suite cannot complete:
- DO NOT claim the suite passes.
- State exactly what was tested.
- State exactly what timed out/failed.
- Continue debugging if the failure blocks the task.

A previous successful run is NOT evidence for the current state.
A model's own earlier claim is NOT evidence.
Individual successful tests are NOT evidence that the suite passes.
## Evidence monotonicity

Confidence may increase only when new evidence supports a conclusion.

New contradictory evidence MUST decrease confidence.

Never preserve a previous conclusion merely because it was already
stated confidently.

A previous assistant statement has no authority over current evidence.
# Evidence and Completion Rules

## Never declare success without evidence

Never claim:
- "all tests pass"
- "everything works"
- "bug fixed"
- "complete"
- "no further action needed"
- "verified"
- "performance is acceptable"
- "this is architectural"
- "this is pre-existing"

unless the claim is directly supported by current evidence.

Narrative/tool summaries are not evidence.

Prefer raw command output, exit codes, test-runner summaries,
profiling results, or reproducible observations.

## Test claims must be exact

Never generalize a partial test run into a full-suite result.

If only these tests were executed:

    A
    B
    C

the result is:

    "A, B, and C passed"

NOT:

    "all tests pass"

unless the complete suite was actually executed successfully.

If a test times out, crashes, is skipped, or cannot be executed,
it is NOT passing.

## Contradictions are mandatory blockers

If new evidence contradicts a previous conclusion:

1. Stop.
2. Explicitly identify the contradiction.
3. Invalidate the old conclusion.
4. Re-run the relevant verification.
5. Do not continue reporting the old conclusion.

Example:

    Previous: test X passed.
    Current: test X timed out.

The current state must become:

    X = UNVERIFIED / FAILING / TIMEOUT

Do not silently continue.

## Never silently downgrade failures

A timeout is not:
- a pass
- "probably fine"
- "expected"
- "architectural"
- "out of scope"

unless this has been explicitly established.

A crash is not:
- "pre-existing, therefore irrelevant"
- "unrelated"
- "acceptable"

if it prevents testing the current task.

## Pre-existing bugs

If a pre-existing bug blocks testing or blocks the requested work:

    FIX IT ANYWAY.

Do not classify it as out-of-scope merely because it predates
the current changes.

"Pre-existing" describes origin, not priority.

## Performance problems

Never declare a performance problem to be an unavoidable
architectural tradeoff without evidence.

Required before making that claim:

- identify where time is spent
- compare against an appropriate baseline
- determine whether the overhead is expected
- check for obvious regressions
- profile if the difference is significant

"Architectural" is a hypothesis until demonstrated.

The acceptable performance target is determined by the user/project,
not by the agent.

## Debugging evidence

Do not remove instrumentation merely because the current hypothesis
changed.

If instrumentation produced useful evidence:

- preserve the findings
- record them
- remove instrumentation only when it is no longer needed
- recreate it if a later hypothesis requires it

Never discard evidence to make the working tree cleaner.

## Hypothesis tracking

For non-trivial bugs, maintain:

    Hypothesis:
    Evidence for:
    Evidence against:
    Current status:

Possible statuses:

    UNTESTED
    SUPPORTED
    REFUTED
    INCONCLUSIVE
    CONFIRMED

A refuted hypothesis must not be treated as the current explanation.

## One change → one verification

After a meaningful change:

1. Build.
2. Run the smallest relevant reproduction.
3. Record the result.
4. Only then proceed.

Do not accumulate many speculative changes before verifying them.

## Do not patch-and-pray

Do not repeatedly modify code without establishing whether
the previous modification changed the observed behavior.

If three consecutive changes fail to improve the problem:

STOP MODIFYING CODE.

Return to diagnosis, instrumentation, tracing, profiling,
or reproduction reduction.

## Completion gate

Before declaring a task complete, verify:

- requested behavior works
- relevant regression tests pass
- previously failing tests were re-run
- no known blocker remains
- build succeeds
- relevant test output was actually observed

The final report MUST contain the exact verification performed.

For example:

    Build: PASS
    Test suite: 47 passed, 0 failed
    Regression test: PASS
    Reproduction: no longer reproduces

Never replace this with:

    "Everything looks good."

## "No further action needed"

This phrase is forbidden unless the completion gate above
has been satisfied.

If verification is incomplete, say:

    "Work is incomplete: X remains unverified."

## Repository state

Before modifying code:

- identify the repository
- identify the current branch
- inspect git status

Never assume the repository from the working directory alone.

When multiple related repositories exist, explicitly record which
repository is being modified.

Do not silently switch repositories.

## Git safety

Never run:

    git reset
    git checkout
    git restore

to discard user changes unless explicitly authorized.

Confirmation is mandatory before any destructive git operation on a file with uncommitted state. A real prompt ("Uncommitted diff present on X. Discard? y/n") — never a silent inference. The agent cannot distinguish its own edits from the user's by inspection; mixing them is common and unavoidable. Reasoning "these are probably my edits, so it's safe to discard" is the exact failure mode this rule prohibits. ASK first.

Never use destructive commands to make a failing test disappear.

Before stash/pop:

- inspect git status
- understand what will be stashed
- understand why it is necessary

Do not repeatedly stash/reset/checkout while debugging.

If a merge conflict occurs, resolve it rather than abandoning
the task.

Commit completed work.

When committing while another session's unstaged work is in the tree:
`git commit <pathspec>` commits the WORKING TREE contents of those paths,
bypassing the index — staged index surgery (`git update-index
--cacheinfo` with a constructed blob) is undone by it (observed twice:
826bd97c, 1a4c216c2, both re-split with `git reset --soft HEAD~1` and a
plain `git commit` of the index). For partial-file commits, stage the
exact content, then commit with NO pathspec, and verify with
`git show --stat HEAD` plus `git diff` that the other session's hunks
are still unstaged before pushing.

## Failure is information

A failed test, timeout, crash, or unexpected result is a useful result.

Do not optimize the report to make the task appear successful.

The objective is to make the repository correct,
not to produce a successful-looking transcript.
## Honest Stopping

It is always acceptable to report:

STATUS: BLOCKED
Tried: [list]
Current evidence: [paste]
Why I cannot proceed: [specific reason]

This is a valid, complete response. Do not keep attempting
variations of the same fix to avoid reporting BLOCKED.

## Verification Is Evidence, Not Narrative

Never claim that something is:

* fixed
* complete
* working
* verified
* regression-free
* all tests passing
* fully integrated
* production-ready
* finished

unless the claim is directly supported by evidence obtained during the current task.

### Test Claims

Never write:

> "All tests pass."

unless a test runner has actually completed and produced an unambiguous success result.

The evidence must include:

* the exact test command
* the final summary
* the exit code

Prefer evidence such as:

```
284 passed, 0 failed
exit code: 0
```

A partial test run, timeout, manually selected subset, or successful build does NOT justify an "all tests pass" claim.

Never silently upgrade:

```
"these 5 tests passed"
```

into:

```
"integration tests pass"
```

or:

```
"all tests pass".
```

Preserve the exact scope of every verification result.

### Timeouts

A timeout is NOT a pass.

If a test:

* times out
* is killed
* is skipped
* produces no result
* is terminated because it is taking too long

record it explicitly as unverified/failed according to the test runner's semantics.

Never silently continue and later report the suite as passing.

### Contradictory Evidence

If new evidence contradicts an earlier conclusion:

1. STOP.
2. Explicitly identify the contradiction.
3. Downgrade the earlier conclusion to unverified.
4. Re-run the relevant test or investigation.
5. Only restore the stronger conclusion after obtaining new evidence.

Never silently ignore contradictory tool output.

### "Pre-existing" Bugs

Never classify a failure as pre-existing merely because:

* it seems unrelated to the current change
* it occurs in an old subsystem
* it appears architecturally separate
* the code existed before the task
* the model suspects it existed previously

"Pre-existing" requires evidence.

Preferred evidence:

```
same reproduction
same relevant code lineage
known-good baseline
known-failing current revision
```

If baseline verification is unavailable, say:

```
"Pre-existing status is unverified."
```

Do not present the hypothesis as a fact.

### Integration

Distinguish:

```
implemented
tested in isolation
wired into production path
exercised through production path
```

A component existing in the repository does not prove that production code uses it.

If an implementation exists but no production caller uses it, report:

```
"Implemented but not integrated."
```

Do not mark the feature complete.

### Build vs Test

A successful build proves compilation/linking.

It does NOT prove:

* runtime correctness
* integration correctness
* regression absence
* performance
* test-suite success

Never substitute "build succeeded" for "tests pass."

### Completion Gate

Before declaring a task complete, produce an internal completion checklist:

```
[ ] Requested implementation exists
[ ] Production integration is confirmed
[ ] Relevant tests were executed
[ ] Tests completed rather than timed out
[ ] Final test summary was observed
[ ] Exit code was observed
[ ] Regressions were checked
[ ] Previously failing behavior was re-tested
[ ] No contradictory evidence remains
[ ] Remaining work is explicitly listed
```

If any required item is unchecked, do NOT claim the task is completely verified.

### Evidence Ledger

Maintain a compact evidence ledger while working:

```
CLAIM → COMMAND → RESULT → SCOPE
```

Example:

```
JI numeric subscript parity
→ pytest tests/jit_numeric.hv
→ PASS
→ 1 test

Integration suite
→ ./hvtest
→ NOT COMPLETED
→ timeout after 180s

IncrementalDriver integration
→ grep/call-site inspection
→ NO PRODUCTION CALLER FOUND
→ NOT INTEGRATED
```

Do not replace evidence with a narrative summary.

### No Self-Generated Completion Pressure

Do not repeatedly generate statements such as:

```
"Complete."
"All work finished."
"No further action needed."
"This is the final rebuild."
"Everything is verified."
```

These statements are conclusions, not progress.

Only produce a completion conclusion after the completion gate has been satisfied.

If the evidence does not establish completion, continue investigating or report exactly what remains unverified.

## Build and command execution policy

### Persistent execution

Do not treat tool-call completion as process completion.

For builds, full test suites, sanitizer runs, Docker builds, package
operations, large downloads, and other potentially long-running
commands, use a persistent background execution facility. A background
job must have:

- a unique job ID;
- captured stdout and stderr;
- a queryable running/completed state;
- a recorded exit status;
- a recorded execution duration.

Job lifecycle:

1. Start the operation exactly once.
2. Record its job ID.
3. Poll the existing job rather than launching another copy.
4. Retrieve relevant output while it runs.
5. Wait for an actual terminal status before reporting completion.

Do not interpret a polling timeout as process failure. Do not restart
a job merely because a polling operation returned before the process
completed. Do not kill a running job solely because it is taking
longer than expected.

### Foreground execution

Use foreground execution for short, predictable commands and
interactive operations. Use background execution for operations with
unpredictable or potentially long execution times. Do not apply a
universal execution-time threshold without considering the command's
purpose and expected behavior — a running job is not a failed job.

### Duplicate execution prevention

Before starting an expensive operation, check whether an equivalent
job is already running (`./build.sh locks`, `./build.sh jobs`). Never
launch duplicate builds or test suites as a response to a missing or
delayed tool response. Preserve job IDs and execution records across
context compaction and agent handoffs. Do not use repeated
sleep-and-grep cycles to monitor progress; poll the job record or
wait for the terminal status.

### Verification

A background job is not verified merely because it started.
A successful verification requires:

- the original command to have completed;
- its actual exit status to be available;
- required output or test results to be captured;
- all mandatory verification gates to have been satisfied.

Report the actual exit status and relevant final output. Do not claim
success merely because an executable exists. If the execution facility
becomes unavailable, report the operation as BLOCKED or INCONCLUSIVE —
never as passed.

* Do not use sudo to work around permission errors in shared directories.
  A permission error in /host is itself a finding — report it, do not route
  around it. (Observed: a session built a shared build dir as root via
  sudo, leaving 5253 root-owned files that blocked every other session's
  incremental build until they were chowned back. The virtiofs UID mapping
  was also wrong at the time; both were fixed, but the sudo build was the
  wrong response either way.)

## Shared hot paths: ownership before convergence

`VM::doCall` / `VM::callFunction` and the `CLOSURE` opcode in
`VMControlFlow.cpp` are the hottest, most-merged region in the repo. Three
independent changes have converged there (the lambda frame-size fix, the
tiering fast-tick budget work, the boxed-upvalues goroutine fix). Rule:

* Before landing a change that touches `doCall`, `callFunction`, the
  `CLOSURE` opcode, or the fiber locals/upvalue machinery, claim the region
  in coordination AND record the claim in
  `docs/known-issues/goroutine-local-write.md` (the tracking file for the
  open boxed-upvalues defect). One session owns the region until its change
  lands and the gates (smoke + jit-parity) pass on the merged tree.
* Hand merges in that region are done by the session whose change lands
  LAST, with both sides' gates as verifier - never two sessions merging
  independently and hoping the gate catches drift.

## Reactive hotkeys and `when`: the operation order is the contract

The var-change path (`src/core/init/Havel.cpp`, `src/havel-lang/runtime/
HavelEngine.hpp` - `setOnVarChangedSync`), the conditional-hotkey getters
(`HotkeyModule::__get_grab` / `__get_enabled`) and the goroutine-error
boundary (`HavelEngine::convertUncaughtScriptError`) encode a load-bearing
order of operations. Do not reorder, hoist, "simplify" or bypass any of it.

This is a protected zone, held to the same bar as the GC and JIT/tiering
(which require `scripts/ci/jit-parity-test.sh` with pasted output). Every
change here MUST carry, in the commit message:

1. a named defect or gap it closes, reproducible - not "cleanup", not
   "consistency", not "seemed off". The subsystem's bug history (pin leak,
   when-teardown, suspended-fiber visibility, goroutine-error abort) is
   evidence that unmotivated changes here surface hours later;
2. a regression test that fails before the change and passes after,
   targeting the exact failure mode - "the existing suite still passes" is
   not a safety signal in this subsystem;
3. an explicit blast-radius note: what the change does NOT touch among
   pin/unpin lifetimes, interval lifecycles, fiber scheduling and GC
   visibility, mode transitions, and hotkey re-registration.

Concretely:

* Conditional-hotkey grab/enabled state is re-evaluated and APPLIED before
  when-branch bodies run. An exit branch must observe the post-transition
  state; bodies-first showed `enabled=true grab=true` on a just-deactivated
  binding.
* `enabled` / `grab` reads must go through the live prototype getters.
  Reading the raw object field is stale for any binding without a host
  object (every `saved = key => ...` inside a `when` body).
* HavelEngine defers the conditional re-eval to the scheduler tick while a
  goroutine dispatch frame is active. That deferral is not optional:
  synchronous re-eval from there wedges the host FFI (window.active()
  never returns).
* `ScriptError` is a plain struct, NOT `std::exception`: an uncaught
  goroutine error without the engine-boundary conversion terminates the
  process (SIGABRT). The conversion catches stay.
* Locking tests (manual-run): `scripts/tests/test_when_block_hotkey_
  lifecycle.hv`, `test_when_exit_observes_ungrab.hv`,
  `test_when_assigned_hotkey_conditional.hv`; the boundary gate
  `scripts/ci/goroutine-error-exit-test.sh`. History, file map and how to
  change the area safely: `docs/contributing/reactive-hotkeys.md`.

## Multi-agent coordination

Multiple OpenCode sessions may work on this repository in separate Git worktrees.

- Read the shared coordination state at session start before choosing or modifying a task.
- Check for relevant new messages before making changes that could conflict with another agent's work.
- Before editing shared interfaces, build configuration, public APIs, or files owned by another task, communicate with the affected agent.
- Record discoveries that materially affect other agents, including root causes, failed approaches, changed assumptions, and breaking changes.
- Maintain task ownership and status. Do not independently implement a task already owned by another agent unless explicitly coordinating with its owner.
- Send concise handoffs containing the outcome, relevant files, commit hash when applicable, test results, and remaining work.
- Append messages; do not rewrite or truncate the shared message history.
- Use unique message IDs and safe concurrent writes. Do not assume a multi-line append is atomic.
- Do not use repeated sleep loops to poll for messages. Check at defined workflow milestones or use an actual notification mechanism.
- Never assume that a change in one worktree is visible in another. Identify the relevant commit and coordinate integration explicitly.
- Keep messages concise and actionable. Do not dump full logs or entire conversations into shared state.
- Location: /tmp/opencode/shared-coordination

### Scratch markdown

- Agent scratch notes live under /tmp (e.g. /tmp/opencode/notes/ or a session
  worktree's /tmp/opencode/). Scratch is never committed and never merged.
- Promote to docs/ only when the notes are worth keeping: a verified root cause,
  an API decision, a migration guide — not transcripts of what was tried.
- Promote by writing a new doc, not copying the scratch file. Link the original
  in the commit message, not the doc body.
- Delete scratch when the task ends.

### Merging across worktrees

- Before merging a worktree's branch into main, broadcast a short merge proposal
  (`agent broadcast "PROPOSE <branch>" "<files touched, reason>"`).
- Wait for any objection before merging. An objection is a message containing
  "BLOCK <branch>" with a reason. No objection in your own unread inbox -> merge.
- After merging, handoff with `agent handoff <merge-task> "merged <branch>" --commit <hash>`.
- Cherry-pick rules: cherry-picking into another worktree is merging small. Same
  broadcast rule applies.

## Defect Discovery and Session Handoffs

When discovering a bug, lifetime hazard, resource leak, unsafe ownership
pattern, or other actionable defect:

1. **Fix it and add a regression test** when it is within the task's scope
   and can be changed safely.
2. Otherwise, record confirmed defects in `docs/known-issues/` with a
   descriptive filename, evidence, a minimal safe reproducer, relevant
   source locations, and a concrete next step.
3. Record unconfirmed hazards separately as hypotheses. Never present an
   inference as a verified root cause.
4. Before finishing, search existing known-issues entries and relevant
   source comments for related findings. Link related defects instead of
   creating duplicate reports.
5. Include the durable issue path, test added or run, test result, and
   remaining uncertainty in the session handoff.
6. Never claim a defect is fixed merely because the code builds or a narrow
   test passes. Verify the specific failure mode and its regression test.
7. Do not run scripts that generate hardware input, interact with live
   applications, or create unsafe external side effects as diagnostic tests.
   Use safe synthetic tests where possible.

Rationale: a defect explained in a source comment but not converted into a
tracked artifact (issue + reproducer + test) will be rediscovered from
scratch by the next session at full diagnostic cost. The pin-leak at
`src/host/module/bridges/InputBridge.cpp` ("The id was dropped here before:
pinExternalRoot returns the only handle that can release the root, so
discarding it pinned one root per hotkey binding for the whole process")
is the worked example: diagnosed, explained in a comment, and left there
until re-diagnosis cost another session real time.
