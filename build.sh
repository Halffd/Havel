#!/bin/bash
# build.sh - unified build, test and fleet orchestrator for havel.
#
# One entry point for every build directory in this tree and in sibling
# checkouts (/host/havel, /host/havel-2, ...). Replaces the mode-number-only
# CLI, which could not answer "what is built where, how long does it take,
# and what can I safely delete".
#
# Design rules this script obeys:
#   * Foreground only. Builds and tests run attached and report their real
#     exit status. Nothing is detached and polled (AGENTS.md execution rule).
#   * Never trust a file mtime for "which build is current". Every binary is
#     asked what commit it contains (see cmd_which).
#   * Rebuilding the havel target does not rebuild module plugins. Stale
#     plugins are detected and reported, not assumed away.
#
# Usage summary (full help: build.sh help):
#   build.sh [MODE] build|rebuild|clean|test|run
#   build.sh status            what is built where, and how stale
#   build.sh which             recommended binary (delegates to which-havel.sh)
#   build.sh fleet status|build|test|gc     across all sibling workspaces
#   build.sh jobs|pause|resume|stop         manage running builds/tests
#   build.sh limit show|set                 resource limits
#   build.sh gc [--prune --older-than 14d --yes]   reclaim disk
#   build.sh report              build/test timing averages
#   build.sh doctor              environment check
#   build.sh package [--type appimage|bundle|both]  self-contained runtime
#   build.sh nix build|run|lock|shell              pinned Nix package
set -uo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
DIM='\033[2m'
NC='\033[0m'

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
STATE_DIR="${HAVEL_BUILD_STATE:-$HOME/.cache/havel-build}"
TIMES_DB="$STATE_DIR/times.jsonl"
LIMITS_CONF="$STATE_DIR/limits.conf"
LOG_DIR="${LOG_DIR:-$STATE_DIR/logs}"
mkdir -p "$STATE_DIR" "$LOG_DIR" 2>/dev/null

# ---------------------------------------------------------------------------
# limits: defaults, overridable via `limit set`, persisted in limits.conf
# ---------------------------------------------------------------------------
DEFAULT_MAX_PARALLEL=1      # fleet/matrix concurrency (foreground scheduler)
DEFAULT_TIMEOUT=0           # 0 = no timeout
DEFAULT_CCACHE_SIZE="5G"
LIMIT_MAX_PARALLEL="$DEFAULT_MAX_PARALLEL"
LIMIT_TIMEOUT="$DEFAULT_TIMEOUT"
LIMIT_CCACHE_SIZE="$DEFAULT_CCACHE_SIZE"

load_limits() {
  [ -f "$LIMITS_CONF" ] || return 0
  local k v
  while IFS='=' read -r k v; do
    case "$k" in
      max_parallel) LIMIT_MAX_PARALLEL="$v" ;;
      timeout) LIMIT_TIMEOUT="$v" ;;
      ccache_size) LIMIT_CCACHE_SIZE="$v" ;;
    esac
  done < "$LIMITS_CONF"
}

save_limits() {
  cat > "$LIMITS_CONF" <<EOF
max_parallel=$LIMIT_MAX_PARALLEL
timeout=$LIMIT_TIMEOUT
ccache_size=$LIMIT_CCACHE_SIZE
EOF
}
load_limits

say()  { echo -e "$2$1${NC}"; }
warn() { echo -e "${YELLOW}[warn]${NC} $1"; }
err()  { echo -e "${RED}[error]${NC} $1" >&2; }
ok()   { echo -e "${GREEN}[ok]${NC} $1"; }
die()  { err "$1"; exit 1; }

# ---------------------------------------------------------------------------
# timing database: one JSON object per line, appended per run
# Machine-readable verification record: command, exit status, duration,
# commit, and the stdout log path — so a verification gate (or a reviewer)
# can check what actually ran without trusting an agent's self-report.
# Optional args: $6 commit (default: HEAD of the workspace tree),
# $7 log path (default: the run's logf when the caller has one).
# ---------------------------------------------------------------------------
record_time() { # workspace mode command seconds rc [commit] [log]
  local ws="$1" mode="$2" cmd="$3" secs="$4" rc="$5"
  local commit="${6:-$(git -C "$SCRIPT_DIR" rev-parse HEAD 2>/dev/null || true)}"
  local log="${7:-}"
  printf '{"ts":"%s","workspace":"%s","mode":"%s","command":"%s","seconds":%s,"rc":%s,"commit":"%s","log":"%s"}\n' \
    "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$ws" "$mode" "$cmd" "$secs" "$rc" \
    "$commit" "$log" \
    >> "$TIMES_DB" 2>/dev/null
}

# ---------------------------------------------------------------------------
# workspaces: this tree plus siblings that look like havel checkouts
# ---------------------------------------------------------------------------
WORKSPACES=()
FLAGS_JSON=0
FLAGS_DRYRUN=0
OPT_THREADS=""
OPT_MODE=""
OPT_YES=0
OPT_TEST_KIND="gate"
OPT_PREFIX=""

find_workspaces() {
  WORKSPACES=()
  local d
  WORKSPACES+=("$SCRIPT_DIR")
  for d in "$SCRIPT_DIR"/../havel*; do
    [ -d "$d" ] || continue
    d="$(readlink -f "$d")"
    [ "$d" = "$SCRIPT_DIR" ] && continue
    [ -f "$d/CMakeLists.txt" ] || continue
    WORKSPACES+=("$d")
  done
}

ws_name() { basename "$1"; }

# ---------------------------------------------------------------------------
# modes: identical numbering to the previous build.sh, so existing habits and
# docs keep working. Fields: TYPE,TESTS,LANG,LLVM,HEADLESS,TSAN,HVDB,DAP,HVTEST,DIR
# ---------------------------------------------------------------------------
declare -A BUILD_CONFIGS=(
  [0]="Debug,ON,ON,ON,OFF,OFF,ON,ON,ON,build-debug"
  [1]="Release,OFF,OFF,ON,OFF,OFF,ON,ON,ON,build-release"
  [2]="Debug,OFF,ON,ON,OFF,OFF,ON,ON,ON,build-debug"
  [3]="Debug,OFF,OFF,OFF,OFF,OFF,ON,ON,ON,build-debug"
  [4]="Debug,ON,ON,OFF,OFF,OFF,ON,ON,ON,build-debug"
  [5]="Release,ON,ON,ON,OFF,OFF,ON,ON,ON,build-release"
  [6]="Debug,ON,ON,OFF,OFF,OFF,ON,ON,ON,build-debug"
  [7]="Release,OFF,OFF,OFF,OFF,OFF,ON,ON,ON,build-release"
  [8]="Debug,OFF,ON,OFF,OFF,OFF,ON,ON,ON,build-debug"
  [9]="Release,ON,ON,OFF,OFF,OFF,ON,ON,ON,build-release"
  [10]="Debug,OFF,ON,ON,OFF,OFF,ON,ON,ON,build"
  [11]="Release,OFF,ON,ON,OFF,OFF,ON,ON,ON,build"
  [12]="Debug,ON,ON,OFF,ON,OFF,ON,ON,ON,build-headless"
  [13]="Release,OFF,ON,OFF,ON,OFF,ON,ON,ON,build-headless"
  [14]="Debug,OFF,ON,OFF,ON,OFF,ON,ON,ON,build-headless"
  [15]="Release,ON,ON,OFF,ON,OFF,ON,ON,ON,build-headless"
  [16]="Debug,OFF,ON,OFF,OFF,ON,ON,ON,ON,build-tsan"
  [17]="Debug,ON,ON,ON,OFF,OFF,OFF,OFF,ON,build-crane"
  [18]="Debug,ON,ON,OFF,OFF,OFF,OFF,OFF,ON,build-crane-nollvm"
  [19]="Release,ON,ON,ON,OFF,OFF,OFF,OFF,ON,build-crane-release"
  [20]="Release,ON,ON,OFF,OFF,OFF,OFF,OFF,ON,build-nollvm"
)
DEFAULT_MODE=6

resolve_mode() {
  local m="${1:-$DEFAULT_MODE}"
  [ -n "${BUILD_CONFIGS[$m]:-}" ] || die "unknown mode '$m' (valid: $(echo "${!BUILD_CONFIGS[@]}" | tr ' ' '\n' | sort -n | tr '\n' ' '))"
  echo "$m"
}

mode_dir() {
  local m="$1" fields dir
  fields="${BUILD_CONFIGS[$m]}"
  dir="$(cut -d, -f10 <<<"$fields")"
  echo "$1/$2"
}

# ---------------------------------------------------------------------------
# build / test core (single workspace) - mostly the previous logic, which
# encodes several hard-won compiler-resolution fixes. Kept verbatim where the
# comments explain a real failure mode.
# ---------------------------------------------------------------------------
# Build/test parallelism is a fixed default, not derived from the machine's
# core count: an auto-detected count made the build's memory and CPU
# footprint depend on the box it ran on, and the boxes this repo is built on
# vary from 1 to 16 cores. Override with --threads N or THREADS=N.
DEFAULT_THREADS=2
resolve_threads() {
  if [ -n "$OPT_THREADS" ]; then echo "$OPT_THREADS"; return; fi
  if [ -n "${THREADS:-}" ]; then echo "$THREADS"; return; fi
  echo "$DEFAULT_THREADS"
}

llvm_tool() {
  local base="$1" tool="$2" p
  for p in "$base/bin/$tool" "/usr/bin/$tool"; do
    [ -x "$p" ] && { echo "$p"; return 0; }
  done
  command -v "$tool" 2>/dev/null
}

ws_build() { # workspace mode threads
  local ws="$1" m="$2" threads="$3"
  local fields type tests lang llvm headless tsan hvdb dap hvtest bdir
  IFS=',' read -r type tests lang llvm headless tsan hvdb dap hvtest bdir <<<"${BUILD_CONFIGS[$m]}"
  local dir="$ws/$bdir"
  mkdir -p "$dir"

  local c_compiler="clang" cxx_compiler="clang++" llvm_base_dir=""
  if [ "$llvm" = "ON" ]; then
    llvm_base_dir="$(llvm-config --prefix 2>/dev/null || echo /usr)"
    c_compiler="$(llvm_tool "$llvm_base_dir" clang)"
    cxx_compiler="$(llvm_tool "$llvm_base_dir" clang++)"
    [ -z "$c_compiler" ] && { err "clang not found for LLVM build"; return 1; }
  fi

  # Cranelift builds are identified by their build-dir prefix; no dedicated
  # config field, so all crane modes inherit the flag uniformly. Without
  # this the crane modes configure a binary with NO JIT backend, and every
  # JIT gate run against them fails with "JIT never tiered".
  local enable_cranelift="OFF"
  case "$bdir" in build-crane*) enable_cranelift="ON" ;; esac

  local -a cmake_cmd=(cmake -B "$dir"
    -DCMAKE_BUILD_TYPE="$type"
    -DCMAKE_C_COMPILER="$c_compiler"
    -DCMAKE_CXX_COMPILER="$cxx_compiler"
    -DUSE_CLANG=ON
    -DENABLE_CRANELIFT="$enable_cranelift"
    -DENABLE_LLVM="$llvm")
  if [ "$llvm" = "ON" ]; then
    cmake_cmd+=(-DLLVM_DIR="$llvm_base_dir/lib/cmake/llvm"
      -DCMAKE_AR="$(llvm_tool "$llvm_base_dir" llvm-ar)"
      -DCMAKE_RANLIB="$(llvm_tool "$llvm_base_dir" llvm-ranlib)")
    local lld; lld="$(llvm_tool "$llvm_base_dir" ld.lld)"
    [ -n "$lld" ] && cmake_cmd+=(-DCMAKE_LINKER="$lld")
  fi
  cmake_cmd+=(
    -DENABLE_TESTS="$tests" -DENABLE_HAVEL_LANG="$lang"
    -DENABLE_HVDB="$hvdb" -DENABLE_HAVEL_DAP="$dap" -DENABLE_HVTEST="$hvtest"
    -DENABLE_HEADLESS="$headless" -DENABLE_TSAN="$tsan")
  if [ "$lang" = "ON" ]; then cmake_cmd+=(-DENABLE_MODULE_PLUGINS=ON); fi
  if [ "$headless" = "ON" ]; then cmake_cmd+=(-DENABLE_QT=OFF -DENABLE_QT_UI_BACKEND=OFF); fi
  [ ${#SAN_FLAGS[@]} -gt 0 ] && cmake_cmd+=("${SAN_FLAGS[@]}")

  # Seed the generated build-identity header from this checkout. The generator
  # still prefers live git/.git at BUILD time, so a cached -D cannot pin a
  # moving checkout; this only keeps a build.sh configure from leaving the
  # stamp with no commit at all when git is available.
  local build_commit=""
  build_commit="$(git -C "$ws" rev-parse HEAD 2>/dev/null || true)"
  if [ -n "$build_commit" ]; then
    cmake_cmd+=(-DHAVEL_BUILD_COMMIT="$build_commit")
    local build_branch
    build_branch="$(git -C "$ws" rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
    [ -n "$build_branch" ] && cmake_cmd+=(-DHAVEL_BUILD_BRANCH="$build_branch")
  fi

  # Lock per workspace+dir. Plain `build` and `queue build` both end up here,
  # so two agents pointing at the same directory queue behind each other in
  # the foreground instead of interleaving two cmake runs into one dir.
  local lock; lock="$(lock_name "$(ws_name "$ws")" "$bdir" build)"
  acquire_lock_blocking "$lock" 8
  BUILD_LOCK_NAME="$lock"
  trap 'release_lock 8' RETURN
  say "configure: $(ws_name "$ws") mode $m -> $bdir" "$BLUE"
  [ "$FLAGS_DRYRUN" = 1 ] && { say "  (dry-run) ${cmake_cmd[*]}" "$DIM"; release_lock 8; trap - RETURN; return 0; }

  if ! "${cmake_cmd[@]}" >"$LOG_DIR/configure-$(ws_name "$ws")-$bdir.log" 2>&1; then
    err "configure failed: $(ws_name "$ws") mode $m (log: $LOG_DIR/configure-$(ws_name "$ws")-$bdir.log)"
    return 1
  fi

  say "build: ${threads} threads" "$BLUE"
  local t0 t1 rc
  t0=$(date +%s)
  cmake --build "$dir" -j"$threads" >"$LOG_DIR/build-$(ws_name "$ws")-$bdir.log" 2>&1
  rc=$?
  t1=$(date +%s)
  release_lock 8
  trap - RETURN
  if [ $rc -ne 0 ]; then
    err "build failed rc=$rc (log: $LOG_DIR/build-$(ws_name "$ws")-$bdir.log)"
    tail -30 "$LOG_DIR/build-$(ws_name "$ws")-$bdir.log" >&2
  else
    ok "build ok in $((t1 - t0))s"
  fi
  return $rc
}

ws_install() { # workspace mode threads prefix
  local ws="$1" m="$2" threads="$3" prefix="$4"
  local fields bdir
  IFS=',' read -r _ _ _ _ _ _ _ _ _ bdir <<<"${BUILD_CONFIGS[$m]}"
  local dir="$ws/$bdir"
  # `cmake --install` installs what was built; it does not build. Fail with the
  # build command rather than half-installing a tree that was never compiled.
  [ -f "$dir/CMakeCache.txt" ] || {
    err "not configured: $dir - build first (build.sh --mode $m build)"; return 1; }
  [ -x "$dir/havel" ] || {
    err "no havel binary in $dir - build first (build.sh --mode $m build)"; return 1; }

  # A prefix under /usr, /usr/local or / rewrites whatever the distro put
  # there. The default is a staging directory so the command is safe to try,
  # and a system prefix is accepted only when it is asked for explicitly.
  case "$prefix" in
    /|/usr|/usr/local|/usr/bin|/opt)
      warn "installing into a system prefix ($prefix) - this overwrites files owned by the system package manager"
      [ "$OPT_YES" = 1 ] || { err "refusing without --yes"; return 1; } ;;
  esac

  local lock; lock="$(lock_name "$(ws_name "$ws")" "$bdir" install)"
  acquire_lock_blocking "$lock" 9
  BUILD_LOCK_NAME="$lock"
  trap 'release_lock 9' RETURN
  say "install: $(ws_name "$ws") mode $m -> $prefix" "$BLUE"
  if [ "$FLAGS_DRYRUN" = 1 ]; then
    say "  (dry-run) cmake --install $dir --prefix $prefix" "$DIM"
    release_lock 9; trap - RETURN; return 0
  fi

  mkdir -p "$prefix"
  local logf="$LOG_DIR/install-$(ws_name "$ws")-$bdir.log"
  local t0 t1 rc
  t0=$(date +%s)
  cmake --install "$dir" --prefix "$prefix" >"$logf" 2>&1
  rc=$?
  t1=$(date +%s)
  release_lock 9
  trap - RETURN
  if [ $rc -ne 0 ]; then
    err "install failed rc=$rc (log: $logf)"
    tail -30 "$logf" >&2
    return $rc
  fi

  # Report provenance from the installed binary itself, not from the build
  # tree: an install step is exactly where a stale artifact can be copied
  # forward, and the reader needs to know which one landed.
  local installed_bin="$prefix/bin/havel" commit
  if [ -x "$installed_bin" ]; then
    commit="$(binary_commit "$installed_bin")"
    ok "installed $installed_bin (commit ${commit:-unknown}) to $prefix in $((t1 - t0))s"
  else
    ok "installed to $prefix in $((t1 - t0))s (no bin/havel - check the log: $logf)"
  fi
  return 0
}

ws_test() { # workspace mode kind
  local ws="$1" m="$2" kind="$3"
  local fields bdir
  IFS=',' read -r _ _ _ _ _ _ _ _ _ bdir <<<"${BUILD_CONFIGS[$m]}"
  local dir="$ws/$bdir"
  [ -x "$dir/hvtest" ] || [ -x "$dir/ctest" ] || {
    err "no test runner in $dir (build mode $m first)"; return 1; }
  local lock; lock="$(lock_name "$(ws_name "$ws")" "$bdir" test)"
  acquire_lock_blocking "$lock" 8
  local t0 t1 rc logf="$LOG_DIR/test-$(ws_name "$ws")-$bdir-$kind.log"
  t0=$(date +%s)
  case "$kind" in
    gate)   "$dir/hvtest" --smoke --slow-too >"$logf" 2>&1 ;;
    smoke)  "$dir/hvtest" --smoke >"$logf" 2>&1 ;;
    unit)   "$dir/hvtest" --unit >"$logf" 2>&1 ;;
    long)   "$dir/hvtest" --long >"$logf" 2>&1 ;;
    ctest)  ctest --test-dir "$dir" --output-on-failure -j"$(resolve_threads)" >"$logf" 2>&1 ;;
    quick)
      local n
      n=$(ctest --test-dir "$dir" -N 2>/dev/null | grep -c '^  Test ')
      [ "${n:-0}" -eq 0 ] && { err "no ctest entries"; return 1; }
      ctest --test-dir "$dir" -j"$(resolve_threads)" -R "config_store_test|window_manager_detector_test" --output-on-failure >"$logf" 2>&1
      ;;
    *) die "unknown test kind '$kind' (gate|smoke|unit|long|ctest|quick)" ;;
  esac
  rc=$?
  t1=$(date +%s)
  release_lock 8
  local col=$GREEN; [ $rc -ne 0 ] && col=$RED
  say "tests rc=$rc in $((t1 - t0))s (log: $logf)" "$col"
  return $rc
}

# ---------------------------------------------------------------------------
# status: one table across all workspaces and build dirs
# ---------------------------------------------------------------------------
dir_size_h() { du -sh "$1" 2>/dev/null | cut -f1; }

binary_commit() {
  timeout 30 "$1" --version 2>/dev/null | grep -a -m1 '^commit' | awk '{print $2}'
}

cmd_status() {
  find_workspaces
  local head_sha head_short dirty
  head_sha="$(git -C "$SCRIPT_DIR" rev-parse HEAD 2>/dev/null || echo "")"
  head_short="$(git -C "$SCRIPT_DIR" rev-parse --short=10 HEAD 2>/dev/null || echo '?')"
  if [ -n "$(git -C "$SCRIPT_DIR" status --porcelain --untracked-files=no 2>/dev/null)" ]; then dirty=dirty; else dirty=clean; fi
  say "repo:   $SCRIPT_DIR" "$CYAN"
  say "HEAD:   $head_short ($dirty)" "$CYAN"
  echo
  printf '%-14s %-28s %-19s %-11s %-9s %-6s %s\n' \
    WORKSPACE BUILD-DIR BUILT COMMIT VS-HEAD SIZE STALE-MOD
  local total_bytes=0
  for ws in "${WORKSPACES[@]}"; do
    local d
    for d in "$ws"/build-*/; do
      [ -f "$d/havel" ] || continue
      local commit rel stale_n behind="-"
      commit="$(binary_commit "$d/havel")"
      commit="${commit:-unknown}"
      if [ -n "$head_sha" ]; then
        if [ "$commit" = "$head_sha" ]; then rel=HEAD; behind=0
        elif git -C "$SCRIPT_DIR" merge-base --is-ancestor "$commit" HEAD 2>/dev/null; then
          rel=ancestor; behind=$(git -C "$SCRIPT_DIR" rev-list --count "$commit"..HEAD 2>/dev/null || echo '?')
        else rel=DIVERGED; fi
      else rel=?; fi
      stale_n=0
      local so name srcdir newest
      for so in "$d"modules/havel_mod_*.so; do
        [ -f "$so" ] || continue
        name="$(basename "$so" .so)"; name="${name#havel_mod_}"
        srcdir="$ws/src/modules/$name"
        [ -d "$srcdir" ] || continue
        newest="$(find "$srcdir" -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \) -newer "$so" -print -quit 2>/dev/null)"
        [ -n "$newest" ] && stale_n=$((stale_n + 1))
      done
      local sz; sz="$(dir_size_h "$d")"
      printf '%-14s %-28s %-19s %-11s %-9s %-6s %s\n' \
        "$(ws_name "$ws")" "$(basename "$d")" \
        "$(stat -c '%y' "$d/havel" 2>/dev/null | cut -d. -f1)" \
        "${commit:0:10}" "$rel$([ "$behind" != "-" ] && [ "$behind" != "0" ] && echo " (-$behind)")" \
        "$sz" "$stale_n"
    done
  done
  echo
  local gb; gb=$(du -sch "$SCRIPT_DIR"/../havel*/build-*/ 2>/dev/null | tail -1 | cut -f1)
  say "total across workspaces: $gb   (free: $(df -h "$SCRIPT_DIR" | tail -1 | awk '{print $4}'))" "$DIM"
  say "tip: build.sh gc --report for reclaim candidates" "$DIM"
}

cmd_which() {
  local script="$SCRIPT_DIR/scripts/which-havel.sh"
  [ -x "$script" ] || die "scripts/which-havel.sh missing"
  exec "$script" "$@"
}

# ---------------------------------------------------------------------------
# sanitizer flags (documented in README/docs; CMake reads the -D equivalents)
# ---------------------------------------------------------------------------
OPT_ASAN_LEVEL="default"
OPT_UBSAN_FULL=0
OPT_NO_ASAN=0
OPT_NO_UBSAN=0
OPT_TSAN=0
OPT_FSAN=""

apply_sanitizers() {
  local -a extra=()
  if [ "$OPT_NO_ASAN" = 1 ]; then
    extra+=(-DASAN_DETECT_LEAKS=OFF -DASAN_DETECT_ODR_VIOLATION=OFF
            -DASAN_DETECT_STACK_USE_AFTER_RETURN=OFF
            -DASAN_DETECT_INITIALIZATION_ORDER_FIASCO=OFF)
  elif [ "$OPT_ASAN_LEVEL" != "default" ]; then
    case "$OPT_ASAN_LEVEL" in
      minimal) extra+=(-DASAN_DETECT_LEAKS=ON -DASAN_DETECT_ODR_VIOLATION=ON
                       -DASAN_DETECT_STACK_USE_AFTER_RETURN=OFF
                       -DASAN_DETECT_INITIALIZATION_ORDER_FIASCO=OFF) ;;
      full|strict)
        extra+=(-DASAN_DETECT_LEAKS=ON -DASAN_DETECT_ODR_VIOLATION=ON
                -DASAN_DETECT_STACK_USE_AFTER_RETURN=ON
                -DASAN_DETECT_INITIALIZATION_ORDER_FIASCO=ON
                -DASAN_ALLOCATOR_MAY_RETURN_NULL=ON -DASAN_ABORT_ON_ERROR=ON) ;;
      none|off) extra+=(-DASAN_DETECT_LEAKS=OFF -DASAN_DETECT_ODR_VIOLATION=OFF) ;;
      *) die "unknown asan level '$OPT_ASAN_LEVEL' (none|minimal|default|full|strict)" ;;
    esac
  fi
  [ "$OPT_UBSAN_FULL" = 1 ] && extra+=(-DUBSAN_ABORT_ON_ERROR=ON)
  [ "$OPT_NO_UBSAN" = 1 ] && extra+=(-DUBSAN_ABORT_ON_ERROR=OFF)
  [ -n "$OPT_FSAN" ] && extra+=(-DENABLE_EXTRA_SANITIZERS="$OPT_FSAN")
  SAN_FLAGS=("${extra[@]}")
}
SAN_FLAGS=()

# ---------------------------------------------------------------------------
# jobs: live process discovery, so pause/resume/stop work on anything running
# (including other agents' builds), without detached-job bookkeeping.
# ---------------------------------------------------------------------------
PATTERNS='cmake|ninja|make|clang|clang[+]\\+|hvtest|ctest|havel '

cmd_jobs() {
  printf '%-8s %-8s %-9s %-6s %s\n' PID PPID ELAPSED CPU% CMD
  local pid ppid etime pcpu comm
  ps -eo pid,ppid,etime,pcpu,comm,args --sort=-pid 2>/dev/null \
   | awk -v pat="$PATTERNS" '$5 ~ pat {print}' \
   | grep -avE "grep|awk" \
   | while read -r pid ppid etime pcpu comm args; do
       printf '%-8s %-8s %-9s %-6s %s\n' "$pid" "$ppid" "$etime" "$pcpu" "$comm"
     done
}

# Collect a process and its DESCENDANTS. Deliberately not the process group:
# a build started from a shell shares that shell's pgid, so a group-wide
# signal stops the caller's own shell with it. Found the hard way - the first
# version of pause froze the terminal it was run from.
collect_tree() {
  local root="$1" kids p k
  printf '%s\n' "$root"
  kids="$(ps -o pid= --ppid "$root" 2>/dev/null | tr -d ' ')"
  for k in $kids; do collect_tree "$k"; done
}

job_signal() { # pid signal name
  local pid="$1" sig="$2"
  [ -n "$pid" ] || die "usage: build.sh $3 <pid>"
  kill -0 "$pid" 2>/dev/null || die "pid $pid is not running"
  [ "$pid" = "$$" ] && die "refusing to signal my own pid"
  local pids
  pids="$(collect_tree "$pid" | tr '\n' ' ')"
  for p in $pids; do kill "-$sig" "$p" 2>/dev/null || true; done
  case "$sig" in
    STOP) ok "paused pid $pid (+${pids// /,})" ;;
    CONT) ok "resumed pid $pid" ;;
    TERM) ok "stopping pid $pid (SIGTERM)"
          sleep 5
          for p in $pids; do kill -KILL "$p" 2>/dev/null || true; done
          ok "stopped" ;;
  esac
}

cmd_limit() {
  case "${1:-show}" in
    show)
      say "limits ($LIMITS_CONF)" "$CYAN"
      echo "  max_parallel = $LIMIT_MAX_PARALLEL   (fleet/matrix concurrency)"
      echo "  timeout      = $LIMIT_TIMEOUT s       (0 = none)"
      echo "  ccache_size  = $LIMIT_CCACHE_SIZE"
      echo "  threads      = ${OPT_THREADS:-default $DEFAULT_THREADS} (per build; --threads or THREADS= to override)"
      ;;
    set)
      shift || true
      local k="${1:-}" v="${2:-}"
      case "$k" in
        max-parallel|max_parallel) LIMIT_MAX_PARALLEL="$v" ;;
        timeout) LIMIT_TIMEOUT="$v" ;;
        ccache-size|ccache_size) LIMIT_CCACHE_SIZE="$v"; command -v ccache >/dev/null && ccache -M "$v" >/dev/null && ok "ccache max_size=$v" ;;
        *) die "limit set <max-parallel|timeout|ccache-size> <value>" ;;
      esac
      save_limits; ok "saved: $(tr '\n' ' ' < "$LIMITS_CONF")"
      ;;
    *) die "usage: limit [show|set ...]" ;;
  esac
}

# ---------------------------------------------------------------------------
# fleet: run a command in every workspace, sequentially (foreground rule)
# ---------------------------------------------------------------------------
cmd_fleet() {
  local sub="${1:-status}"; shift || true
  find_workspaces
  case "$sub" in
    status) cmd_status ;;
    build|test|rebuild)
      # Call the workspace-scoped functions directly. Re-invoking build.sh
      # would be wrong twice: SCRIPT_DIR is derived from the script's own
      # location, so every child would have configured and built THIS tree's
      # build dir regardless of which workspace it claimed to target, and the
      # --dry-run/--threads flags would not have carried over.
      local m threads rc any_fail=0 t0 t1
      m=$(resolve_mode "$OPT_MODE")
      threads=$(resolve_threads)
      for ws in "${WORKSPACES[@]}"; do
        say "=== $(ws_name "$ws") (mode $m) ===" "$CYAN"
        t0=$(date +%s)
        case "$sub" in
          build)   ws_build "$ws" "$m" "$threads"; rc=$? ;;
          rebuild) rm -rf "$ws/$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}")"
                   ws_build "$ws" "$m" "$threads"; rc=$? ;;
          test)    ws_test "$ws" "$m" "$OPT_TEST_KIND"; rc=$? ;;
        esac
        t1=$(date +%s)
        record_time "$(ws_name "$ws")" "$m" "fleet:$sub" $((t1 - t0)) $rc
        [ $rc -ne 0 ] && { any_fail=1; err "$(ws_name "$ws") failed rc=$rc"; }
      done
      if [ $any_fail -eq 0 ]; then ok "fleet $sub: all workspaces ok"; else err "fleet $sub: failures above"; fi
      return $any_fail
      ;;
    gc) shift; cmd_gc "$@" ;;
    *) die "fleet <status|build|test|rebuild|gc>" ;;
  esac
}

# ---------------------------------------------------------------------------
# gc: report + optional pruning / dedupe / ccache maintenance
# ---------------------------------------------------------------------------
sha256_of() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }

cmd_gc() {
  local prune=0 older_days=14 do_ccache_zero=0 do_hardlink=0 report_only=1
  while [ $# -gt 0 ]; do
    case "$1" in
      --prune) prune=1 ;;
      --older-than) shift; older_days="${1%%d*}" ;;
      --ccache-zero) do_ccache_zero=1 ;;
      --hardlink) do_hardlink=1 ;;
      --yes) OPT_YES=1 ;;
      --report) report_only=1 ;;
      *) die "gc: unknown option $1" ;;
    esac; shift
  done
  find_workspaces

  say "disk report" "$CYAN"
  local grand=0
  for ws in "${WORKSPACES[@]}"; do
    for d in "$ws"/build-*/; do
      [ -d "$d" ] || continue
      local bytes sz age
      bytes=$(du -sb "$d" 2>/dev/null | cut -f1); grand=$((grand + ${bytes:-0}))
      sz=$(dir_size_h "$d")
      age=$(( ( $(date +%s) - $(stat -c '%Y' "$d") ) / 86400 ))
      printf '  %-12s %-24s %-8s %3dd old\n' "$(ws_name "$ws")" "$(basename "$d")" "$sz" "$age"
      if [ $prune -eq 1 ] && [ "$age" -ge "$older_days" ]; then
        if [ "$OPT_YES" = 1 ]; then
          rm -rf "$d" && ok "pruned $(basename "$d") (${age}d old)"
        else
          warn "would prune $(basename "$d") (${age}d) - rerun with --yes"
        fi
      fi
    done
  done
  printf '  %-38s %s\n' "TOTAL" "$(numfmt --to=iec "$grand" 2>/dev/null || echo "${grand}B")"

  if [ $do_hardlink -eq 1 ]; then
    say "dedupe: identical files across workspaces (hardlinks)" "$CYAN"
    local -A byhash
    local f h
    for f in "$SCRIPT_DIR"/../havel*/build-*/modules/havel_mod_*.so \
             "$SCRIPT_DIR"/../havel*/build-*/toolkits/*.so; do
      [ -f "$f" ] || continue
      h="$(sha256_of "$f")"; [ -z "$h" ] && continue
      if [ -n "${byhash[$h]:-}" ]; then
        local other="${byhash[$h]}"
        if [ "$(stat -c '%d' "$f")" = "$(stat -c '%d' "$other")" ]; then
          if [ "$OPT_YES" = 1 ]; then
            rm -f "$f" && ln "$other" "$f" && ok "hardlinked $(basename "$f")"
          else
            say "  would hardlink: $(basename "$f")  $(du -h "$f" | cut -f1)" "$DIM"
          fi
        fi
      else
        byhash[$h]="$f"
      fi
    done
    [ "$OPT_YES" = 0 ] && say "  (dry-run: add --yes to apply)" "$DIM"
  fi

  if command -v ccache >/dev/null; then
    say "ccache" "$CYAN"
    ccache -s 2>/dev/null | grep -E "Cacheable calls|Hits|Misses|Cache size" | sed 's/^/  /'
    if [ $do_ccache_zero -eq 1 ]; then
      if [ "$OPT_YES" = 1 ]; then ccache -C >/dev/null && ok "ccache cleared"
      else warn "ccache-zero needs --yes"; fi
    fi
    say "  (shared cache dir: all workspaces reuse compiled objects)" "$DIM"
  fi
}

# ---------------------------------------------------------------------------
# report: timing averages from the recorded runs
# ---------------------------------------------------------------------------
cmd_report() {
  [ -f "$TIMES_DB" ] || { warn "no timing data yet ($TIMES_DB)"; return 0; }
  say "build/test timing (from $TIMES_DB)" "$CYAN"
  printf '%-14s %-8s %-8s %5s %8s %8s %8s\n' WORKSPACE MODE COMMAND RUNS AVG-s MIN-s MAX-s
  python3 - "$TIMES_DB" <<'PY'
import json,sys,collections
rows=[json.loads(l) for l in open(sys.argv[1]) if l.strip()]
g=collections.defaultdict(list)
for r in rows: g[(r['workspace'],r['mode'],r['command'])].append(r['seconds'])
for k in sorted(g):
    v=g[k]
    print(f"{k[0]:<14} {k[1]:<8} {k[2]:<8} {len(v):5d} {sum(v)/len(v):8.1f} {min(v):8.1f} {max(v):8.1f}")
allv=[s for v in g.values() for s in v]
if allv: print(f"\noverall: {len(allv)} runs, avg {sum(allv)/len(allv):.1f}s")
PY
}

# ---------------------------------------------------------------------------
# doctor
# ---------------------------------------------------------------------------
cmd_doctor() {
  say "environment" "$CYAN"
  local t
  for t in cmake ninja make clang clang++ llvm-config ccache pkg-config git python3; do
    if command -v "$t" >/dev/null; then printf '  ok   %-12s %s\n' "$t" "$(command -v "$t")"
    else printf '  MISS %-12s\n' "$t"; fi
  done
  say "disk" "$CYAN"; df -h "$SCRIPT_DIR" | tail -1 | sed 's/^/  /'
  say "limits" "$CYAN"; cmd_limit show
  say "timing db" "$CYAN"
  [ -f "$TIMES_DB" ] && echo "  $(wc -l < "$TIMES_DB") recorded runs" || echo "  empty"
}

# ---------------------------------------------------------------------------
# queue + notifier.
#
# The rule is foreground only: nothing here backgrounds. "Queueing" therefore
# means: take a lock on the thing you want to build/test; if someone else
# (often another agent) already holds it, BLOCK here in the foreground with
# visible progress until they finish, then run. That is what stops two agents
# from building the same directory into each other, without any detached
# bookkeeping to lose track of.
#
# The notifier fires on completion of a queued run: terminal bell, an optional
# desktop notification when one is reachable, and an entry in
# ~/.cache/havel-build/notifications.log
# ---------------------------------------------------------------------------
LOCKS_DIR="$STATE_DIR/locks"
NOTIF_LOG="$STATE_DIR/notifications.log"
QUEUE_POLL=30   # seconds between "still waiting" messages while blocked

lock_name() { # workspace, build-dir, kind -> stable lock file name
  echo "$(ws_name "$1")-$2-$3"
}

# Prints holder info without taking anything: whoever holds the flock wrote
# their pid into the file.
lock_holder() {
  local f="$LOCKS_DIR/$1.lock" pid
  [ -f "$f" ] || return 0
  pid="$(tail -1 "$f" 2>/dev/null)"
  [ -n "$pid" ] || return 0
  if kill -0 "$pid" 2>/dev/null; then
    ps -o etime=,comm= -p "$pid" 2>/dev/null | tr -s ' ' | sed "s/^/pid $pid /"
    return 0
  fi
  # Holder pid is gone. Say "free" only when the flock is actually free: the
  # recorded pid can outlive the hold (a queue that finished and released).
  exec 7>>"$f"
  if flock -n 7 2>/dev/null; then
    flock -u 7; exec 7>&-
    echo "free (released by pid $pid)"
  else
    exec 7>&-
    echo "held (by a process that did not record its pid)"
  fi
}

# Blocks in the foreground until the lock is free. Prints progress so a long
# wait never looks like a hang.
# fd is a parameter so callers never share an fd: a nested acquire of the SAME
# lock through the same fd is a no-op, but a second fd to the same file is a
# second flock that would deadlock against the first.
acquire_lock_blocking() { # name fd
  local name="$1" fd="$2"
  mkdir -p "$LOCKS_DIR"
  eval "exec $fd>>\"$LOCKS_DIR/$name.lock\""
  if flock -n "$fd" 2>/dev/null; then
    printf '%s\n' "$$" >&"$fd"
    return 0
  fi
  local waited=0 holder
  holder="$(lock_holder "$name")"
  warn "lock '$name' is held ($holder) - queueing in foreground"
  while ! flock -n "$fd" 2>/dev/null; do
    sleep "$QUEUE_POLL"
    waited=$((waited + QUEUE_POLL))
    holder="$(lock_holder "$name")"
    say "  still queued: ${waited}s elapsed, holder: ${holder:-<released>}" "$DIM"
  done
  printf '%s\n' "$$" >&"$fd"
  ok "lock acquired after ${waited}s"
  return 0
}

release_lock() { # fd
  flock -u "$1" 2>/dev/null
  eval "exec $1>&-"
}

cmd_notify() {
  local msg="$*"
  printf '\a'                       # terminal bell: reaches tmux/screen too
  say "[notify] $msg" "$CYAN"
  if command -v notify-send >/dev/null 2>&1 && [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
    notify-send "havel build" "$msg" 2>/dev/null || true
  fi
  printf '%s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$msg" >> "$NOTIF_LOG" 2>/dev/null
}

cmd_locks() {
  say "locks ($LOCKS_DIR)" "$CYAN"
  local f name
  for f in "$LOCKS_DIR"/*.lock; do
    [ -f "$f" ] || continue
    name="$(basename "$f" .lock)"
    printf '  %-34s %s\n' "$name" "$(lock_holder "$name" || echo free)"
  done
}

# Foreground wait for a named lock to become free, without running anything.
cmd_await() {
  local name="${1:-}"
  if [ -z "$name" ]; then
    # No argument: wait on the lock a default-mode build would take - the same
    # name ws_build computes. lock_name takes (workspace, build-dir, kind);
    # calling it with one arg produced an EMPTY lock name and await returned
    # instantly while a real build was still running.
    local m bdir
    m=$(resolve_mode "$OPT_MODE")
    IFS=',' read -r _ _ _ _ _ _ _ _ _ bdir <<<"${BUILD_CONFIGS[$m]}"
    name="$(lock_name "$(ws_name "$SCRIPT_DIR")" "$bdir" build)"
    say "no lock named; defaulting to '$name'" "$DIM"
  fi
  mkdir -p "$LOCKS_DIR"
  local f="$LOCKS_DIR/$name.lock"
  if [ ! -f "$f" ] || ! flock -n 9 2>/dev/null <<<"" ; then :; fi
  exec 9>>"$f"
  if flock -n 9 2>/dev/null; then
    flock -u 9; exec 9>&-
    ok "lock '$name' is free - nothing to wait for"
    return 0
  fi
  local waited=0 holder
  holder="$(lock_holder "$name")"
  say "awaiting '$name' (holder: $holder) - foreground, no timeout" "$CYAN"
  while ! flock -n 9 2>/dev/null; do
    sleep "$QUEUE_POLL"
    waited=$((waited + QUEUE_POLL))
    holder="$(lock_holder "$name")"
    say "  still waiting: ${waited}s, holder: ${holder:-<released>}" "$DIM"
  done
  flock -u 9; exec 9>&-
  cmd_notify "await done: '$name' free after ${waited}s"
  return 0
}

# queue <build|rebuild|test|fleet ...>: wait for the lock, run, notify.
cmd_queue() {
  [ $# -gt 0 ] || die "usage: build.sh queue <build|rebuild|test|fleet ...> [args]"
  local kind="$1"; shift
  case "$kind" in
    build|rebuild|test|fleet) ;;
    *) die "queue: unsupported command '$kind' (build|rebuild|test|fleet)" ;;
  esac

  # The workspace functions take the per-directory lock themselves, so plain
  # `build` and `queue build` serialise against each other identically. The
  # queue's own job is the notification around them.
  local t0 t1 rc
  t0=$(date +%s)
  case "$kind" in
    build)   do_build;   rc=$? ;;
    rebuild) do_rebuild; rc=$? ;;
    test)    do_test;    rc=$? ;;
    install) do_install; rc=$? ;;
    fleet)   cmd_fleet "$@"; rc=$? ;;
  esac
  t1=$(date +%s)
  local col="ok"; [ $rc -ne 0 ] && col="FAILED"
  cmd_notify "queue $kind rc=$rc ($col) after $((t1 - t0))s"
  return $rc
}

# ---------------------------------------------------------------------------
# legacy-compatible single-workspace commands
# ---------------------------------------------------------------------------
do_build() {
  local m threads t0 t1
  m=$(resolve_mode "$OPT_MODE"); threads=$(resolve_threads)
  t0=$(date +%s)
  ws_build "$SCRIPT_DIR" "$m" "$threads"; local rc=$?
  t1=$(date +%s)
  record_time "$(ws_name "$SCRIPT_DIR")" "$m" build $((t1 - t0)) $rc "" \
    "$LOG_DIR/build-$(ws_name "$SCRIPT_DIR")-$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}").log"
  return $rc
}
do_rebuild() {
  local m; m=$(resolve_mode "$OPT_MODE")
  say "clean + build (mode $m)" "$BLUE"
  rm -rf "$SCRIPT_DIR/$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}")"
  do_build
}
do_test() {
  local m; m=$(resolve_mode "$OPT_MODE")
  local t0 t1 rc
  t0=$(date +%s)
  ws_test "$SCRIPT_DIR" "$m" "$OPT_TEST_KIND"; rc=$?
  t1=$(date +%s)
  record_time "$(ws_name "$SCRIPT_DIR")" "$m" "test:$OPT_TEST_KIND" $((t1 - t0)) $rc "" \
    "$LOG_DIR/test-$(ws_name "$SCRIPT_DIR")-$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}")-$OPT_TEST_KIND.log"
  return $rc
}
do_run() {
  local m; m=$(resolve_mode "$OPT_MODE")
  local fields bdir; IFS=',' read -r _ _ _ _ _ _ _ _ _ bdir <<<"${BUILD_CONFIGS[$m]}"
  local bin="$SCRIPT_DIR/$bdir/havel"
  [ -x "$bin" ] || die "$bin missing - build first (build.sh --mode $m build)"
  say "running $bin (commit $(binary_commit "$bin" | cut -c1-10))" "$CYAN"
  exec "$bin" "$@"
}

do_install() {
  local m prefix t0 t1 rc
  m=$(resolve_mode "$OPT_MODE")
  # Default to a staging prefix under the state dir. Installing is a copy
  # operation with real side effects, so the default never touches a system
  # path; --prefix is how a real destination is named.
  prefix="$OPT_PREFIX"
  if [ -z "$prefix" ]; then
    prefix="$STATE_DIR/install/$(ws_name "$SCRIPT_DIR")-$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}")"
  fi
  t0=$(date +%s)
  ws_install "$SCRIPT_DIR" "$m" "$(resolve_threads)" "$prefix"; rc=$?
  t1=$(date +%s)
  record_time "$(ws_name "$SCRIPT_DIR")" "$m" install $((t1 - t0)) $rc
  return $rc
}

# ---------------------------------------------------------------------------
# packaging: self-contained runtime + pinned Nix package
# ---------------------------------------------------------------------------
cmd_package() {
  local m; m=$(resolve_mode "$OPT_MODE")
  local bdir; IFS=',' read -r _ _ _ _ _ _ _ _ _ bdir <<<"${BUILD_CONFIGS[$m]}"
  local dir="$SCRIPT_DIR/$bdir"
  [ -x "$dir/havel" ] || die "$dir/havel missing - build first (build.sh --mode $m build)"
  "$SCRIPT_DIR/packaging/appimage.sh" --build-dir "$dir" "$@"
}

cmd_nix() {
  command -v nix >/dev/null 2>&1 || die "nix not found on PATH (install Nix, or run the flake from a Nix shell)"
  local sub="${1:-build}"
  [ $# -gt 0 ] && shift
  case "$sub" in
    build) exec nix build "$SCRIPT_DIR#havel" "$@" ;;
    run)   exec nix run "$SCRIPT_DIR#havel" -- "$@" ;;
    lock)  exec nix flake lock "$SCRIPT_DIR" "$@" ;;
    shell) exec nix develop "$SCRIPT_DIR" "$@" ;;
    *)     die "unknown nix command '$sub' (build|run|lock|shell)" ;;
  esac
}

# ---------------------------------------------------------------------------
# help
# ---------------------------------------------------------------------------
# The mode table is generated from BUILD_CONFIGS at runtime: hand-maintaining a
# second copy of that list is how help drifted (it claimed mode 16 had tests
# enabled, which it does not).
help_mode_table() {
  printf '%-5s %-8s %-6s %-6s %-6s %-9s %-5s %s\n' MODE TYPE TESTS LANG LLVM HEADLESS TSAN BUILD-DIR
  local m f t te la ll he ts bdir note
  for m in $(echo "${!BUILD_CONFIGS[@]}" | tr ' ' '\n' | sort -n); do
    f="${BUILD_CONFIGS[$m]}"
    IFS=',' read -r t te la ll he ts _ _ _ bdir <<<"$f"
    note=""
    [ "$ts" = "ON" ] && note="ThreadSanitizer"
    case "$bdir" in build-crane*) note="cranelift backend" ;; esac
    [ "$bdir" = "build" ] && note="generic dir"
    [ "$m" = "$DEFAULT_MODE" ] && note="${note:+$note }default"
    printf '%-5s %-8s %-6s %-6s %-6s %-9s %-5s %s\n' \
      "$m" "$t" "$te" "$la" "$ll" "$he" "$ts" "$bdir${note:+  [$note]}"
  done
  echo
}

help() {
  cat <<'EOF'
havel unified build system

Usage: build.sh [--mode N] [--threads N] [--json] [--dry-run] <command> [args]

EOF
  help_mode_table
  cat <<'EOF'

Build lifecycle
  build                configure + build (mode default 6)
  rebuild              clean + build
  clean                remove the build dir for the mode
  run [-- args]        run the built havel binary
  install [--prefix D] install the mode's build into a prefix (default:
                       ~/.cache/havel-build/install/<ws>-<dir>), then report
                       the commit of the binary that actually landed

Tests
  test [--kind gate|smoke|unit|long|ctest|quick]
       gate  = hvtest --smoke --slow-too   (the pre-merge gate)
       smoke = hvtest --smoke
       unit  = hvtest --unit   (language unit tests, scripts/tests/unit)
       long  = hvtest --long   (stress runs + benchmarks; opt-in only)
       ctest = full ctest
       quick = fast gtest subset (seconds)

Fleet (every sibling checkout: /host/havel, /host/havel-2, ...)
  fleet status         what is built where, sizes, staleness
  fleet build          build every workspace (--mode N)
  fleet test           test every workspace
  fleet gc             disk report everywhere

Queueing (foreground - nothing ever backgrounds)
  queue <build|rebuild|test|install|fleet> [args]
                       take the lock for this workspace+mode. If another
                       agent already holds it, BLOCK here with visible
                       progress until they finish, then run, then notify.
                       This is how two agents avoid building the same
                       directory into each other without detached jobs.
  await [lock]         block until a held lock is free; runs nothing after
  notify <msg>         bell + desktop notification (if reachable) + log
  locks                list locks and who holds them

Introspection
  status               single-workspace status table
  which                recommended binary (which-havel.sh)
  doctor               toolchain + disk + limits check
  report               timing averages per workspace/mode/command

Resource management
  jobs                 list running build/test processes (all agents)
  pause <pid>          SIGSTOP the process and its descendants
  resume <pid>         SIGCONT
  stop <pid>           SIGTERM, then SIGKILL after 5s
  limit show|set <max-parallel|timeout|ccache-size> <v>

Disk
  gc [--report]                       sizes + reclaim candidates
  gc --prune --older-than 14d --yes   delete build dirs idle >= N days
  gc --hardlink --yes                 dedupe identical plugin .so across trees
  gc --ccache-zero --yes              clear the shared compiler cache

Distribution
  package [--type appimage|bundle|both] [--out DIR]
                       stage the mode's build dir into a self-contained
                       runtime. Produces a portable tarball always, and an
                       AppImage when appimagetool (or mksquashfs + the
                       AppImage runtime) is available. Bundles the .so
                       closure so the artifact does not drift with build dirs.
  nix build|run|lock|shell [args]
                       use flake.nix/flake.lock. `build` produces the pinned
                       derivation, `run` executes it, `lock` re-pins nixpkgs,
                       `shell` enters the dev shell.

Options
  --mode N             build mode
  -j, --threads N      parallel jobs (default: 2)
  --kind K             test kind for `test`
  --prefix DIR         destination for `install` (system prefixes need --yes)
  --yes                apply destructive actions
  --dry-run            print commands, run nothing
  -h, --help           this help

State:  ~/.cache/havel-build/   (times.jsonl, logs/, locks/, notifications.log)
Logs:   ~/.cache/havel-build/logs/
EOF
}


# ---------------------------------------------------------------------------
# argument parsing: global flags, optional leading MODE, then a command
# ---------------------------------------------------------------------------
COMMANDS=(build rebuild clean test run install status which fleet jobs pause resume stop limit queue await notify locks gc report doctor detect info package nix help)
is_command() { local c; for c in "${COMMANDS[@]}"; do [ "$c" = "$1" ] && return 0; done; return 1; }

POSITIONAL=()
_seen_cmd=0
while [ $# -gt 0 ]; do
  case "$1" in
    --mode|-m) OPT_MODE="$2"; shift 2 ;;
    -j|--threads) OPT_THREADS="$2"; shift 2 ;;
    --kind) OPT_TEST_KIND="$2"; shift 2 ;;
    --prefix) OPT_PREFIX="$2"; shift 2 ;;
    --json) FLAGS_JSON=1; shift ;;
    --dry-run) FLAGS_DRYRUN=1; shift ;;
    --yes) OPT_YES=1; shift ;;
    --asan-level) OPT_ASAN_LEVEL="$2"; apply_sanitizers; shift 2 ;;
    --asan-full|--asanl-full) OPT_ASAN_LEVEL="full"; apply_sanitizers; shift ;;
    --ubsan-full) OPT_UBSAN_FULL=1; apply_sanitizers; shift ;;
    --no-asan) OPT_NO_ASAN=1; apply_sanitizers; shift ;;
    --no-ubsan) OPT_NO_UBSAN=1; apply_sanitizers; shift ;;
    --tsan|--enable-tsan) OPT_TSAN=1; OPT_MODE="${OPT_MODE:-16}"; shift ;;
    --fsanitize|--fsan) OPT_FSAN="$2"; apply_sanitizers; shift 2 ;;
    -h|--help|help) help; exit 0 ;;
    --*)
      # Flags after the command belong to that command (e.g. `which --path`,
      # `gc --prune`), so pass them through instead of failing the global
      # parse. Before any command they are a typo and should fail loudly.
      if [ "$_seen_cmd" = 1 ]; then POSITIONAL+=("$1"); shift
      else die "unknown option $1 (build.sh help)"; fi ;;
    *)  if [ "$_seen_cmd" = 0 ] && [[ "$1" =~ ^[0-9]+$ ]] && [ -n "${BUILD_CONFIGS[$1]:-}" ]; then
          OPT_MODE="$1"; shift
        else
          is_command "$1" && _seen_cmd=1
          POSITIONAL+=("$1"); shift
        fi ;;
  esac
done

# flags may appear before or after the command; the first positional is it.
if [ ${#POSITIONAL[@]} -eq 0 ]; then do_build; exit $?; fi
CMD="${POSITIONAL[0]}"
shift_arg() { POSITIONAL=("${POSITIONAL[@]:1}"); }
shift_arg
set -- "${POSITIONAL[@]}" 
case "$CMD" in
  build)   do_build ;;
  rebuild) do_rebuild ;;
  clean)   m=$(resolve_mode "$OPT_MODE"); rm -rf "$SCRIPT_DIR/$(cut -d, -f10 <<<"${BUILD_CONFIGS[$m]}")"; ok "removed mode $m build dir" ;;
  test)    do_test ;;
  run)     do_run "$@" ;;
  install) do_install ;;
  status)  cmd_status ;;
  which)   cmd_which "$@" ;;
  fleet)   cmd_fleet "$@" ;;
  jobs)    cmd_jobs ;;
  pause)   job_signal "$1" STOP pause ;;
  resume)  job_signal "$1" CONT resume ;;
  stop)    job_signal "$1" TERM stop ;;
  limit)   cmd_limit "$@" ;;
  queue)   cmd_queue "$@" ;;
  await)   cmd_await "$@" ;;
  notify)  cmd_notify "$@" ;;
  locks)   cmd_locks ;;
  gc)      cmd_gc "$@" ;;
  report)  cmd_report ;;
  doctor)  cmd_doctor ;;
  detect|info) cmd_doctor ;;
  package) cmd_package "$@" ;;
  nix)     cmd_nix "$@" ;;
  help)    help ;;
  *)       die "unknown command '$CMD'" ;;
esac
