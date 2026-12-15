#!/usr/bin/env bash
# Native UI backend integration test.
#
# The native backend needs a real X11 server or Wayland compositor. Running one
# inside a gtest process is not viable on a shared host: /tmp/.X11-unix is
# process-global, other sessions' Xvfb runs churn it, and Xvfb's display-number
# probe fails under that contention before it publishes. So the servers are
# owned here, by the tools that are designed to pick a private display.
#
# Usage: scripts/ci/native-ui-backend-test.sh [path-to-havel]

set -uo pipefail

HAVEL="${1:-/host/havel/build-native/havel}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [[ ! -x "$HAVEL" ]]; then
  echo "FAIL: havel binary not found or not executable: $HAVEL" >&2
  exit 1
fi

failures=0
# The negative control is expected to fail its own run; do not let it count.
negative_control=0

run_fixture() {
  local name="$1" script="$2" transport="$3"
  echo "--- ${name} (expect transport: ${transport}) ---"
  # Pin the transport in the fixture itself. An assertion that accepts either
  # x11 or wayland passes on the wrong one without knowing, which is how a
  # Wayland run once silently verified X11.
  local pinned
  pinned="$(mktemp "${TMPDIR:-/tmp}/havel-native-ui-XXXXXX.hv")"
  sed "s|^// NATIVE_EXPECT_TRANSPORT placeholder - substituted by the CI runner\.|assert(ui.transport() == \"${transport}\", \"native transport is ${transport}, got \" + ui.transport())|" \
    "$script" >"$pinned"

  local out rc
  out="$(timeout 180 xvfb-run -a -s '-screen 0 640x480x24 -nolisten tcp' \
    "$HAVEL" --ui native run "$pinned" 2>&1)"
  rc=$?
  rm -f "$pinned"
  if [[ $rc -eq 0 ]]; then
    echo "PASS ${name}"
  else
    echo "FAIL ${name} (exit ${rc})"
    echo "$out" | tail -25
    failures=$((failures + 1))
  fi
}

echo "=== native UI backend: X11 transport ==="
# The X11 socket is unavailable under CI sandboxes that clear DISPLAY; xvfb-run
# supplies one here, so this is a genuine end-to-end run, not a stub.
run_fixture "native_components" "${ROOT}/scripts/tests/ui/native_components.hv" "x11"
run_fixture "native_backend" "${ROOT}/scripts/tests/ui/native_backend.hv" "x11"
run_fixture "native_events" "${ROOT}/scripts/tests/ui/native_events.hv" "x11"

# X11 first: it proves the backend, the display plumbing, and the transport
# assertion all work before the Wayland transport is exercised.
echo "=== negative control: pinned to wayland, must be REFUSED on X11 ==="
# If this passes, the assertion is decorative and every transport claim is void.
before=$failures
run_fixture "native_backend_told_wayland_on_x11" \
  "${ROOT}/scripts/tests/ui/native_backend.hv" "wayland"
if [[ $((failures - before)) -eq 0 ]]; then
  echo "FAIL negative control: wayland was accepted on an X11 display"
  failures=$((failures + 1))
else
  echo "PASS negative control (transport assertion rejects the wrong transport)"
  failures=$before
fi

# ---------------------------------------------------------------------------
# Wayland transport. The compositor owns a private XDG_RUNTIME_DIR, so no user
# session is touched. Every run is checked for Wayland protocol errors: a
# fixture that exits 0 while the compositor logged "invalid object N" or
# "error in client communication" is a FAIL, because that is exactly how a
# broken teardown passed silently before.
# ---------------------------------------------------------------------------
run_wayland_fixture() {
  local name="$1" script="$2" runtime_dir="$3" wayland_name="$4" wmlog="$5"
  local pinned fixlog rc errors_before errors_after new_errors

  pinned="$(mktemp "${TMPDIR:-/tmp}/havel-native-wl-XXXXXX.hv")"
  sed 's|^// NATIVE_EXPECT_TRANSPORT placeholder - substituted by the CI runner\.|assert(ui.transport() == "wayland", "native transport is wayland, got " + ui.transport())|' \
    "$script" >"$pinned"

  fixlog="$(mktemp "${TMPDIR:-/tmp}/havel-native-wl-XXXXXX.fixture.log")"
  errors_before=$(grep -cE 'error in client communication|invalid object|invalid interface' "$wmlog" 2>/dev/null || true)
  XDG_RUNTIME_DIR="$runtime_dir" WAYLAND_DISPLAY="$wayland_name" DISPLAY= \
    ASAN_OPTIONS=detect_leaks=0 WAYLAND_DEBUG=1 \
    timeout 180 "$HAVEL" --ui native run "$pinned" >"$fixlog" 2>&1
  rc=$?
  errors_after=$(grep -cE 'error in client communication|invalid object|invalid interface' "$wmlog" 2>/dev/null || true)
  new_errors=$((errors_after - errors_before))

  echo "--- ${name} (expect transport: wayland) ---"
  if [[ $rc -eq 0 && $new_errors -eq 0 ]]; then
    echo "PASS ${name}"
  else
    echo "FAIL ${name} (exit ${rc}, new protocol errors ${new_errors})"
    tail -25 "$fixlog"
    failures=$((failures + 1))
  fi
  rm -f "$pinned" "$fixlog"
}

run_wayland_synthetic_input() {
  local gtest="${WM_GTEST:-/tmp/hvl-cev/native_backend_test}"
  if [[ ! -x "$gtest" ]]; then
    echo "SKIP wayland synthetic input: ${gtest} not built"
    return 0
  fi
  echo "--- wayland synthetic input (gtest) ---"
  XDG_RUNTIME_DIR="$WL_RUNTIME_DIR" WAYLAND_DISPLAY="$WL_NAME" DISPLAY= \
    HAVEL_TEST_WAYLAND_SOCKET="$WL_NAME" \
    ASAN_OPTIONS=detect_leaks=0 \
    timeout 300 "$gtest" --gtest_color=no --gtest_filter='WaylandClientTest.*' \
    >/tmp/hvl-wl-gtest.log 2>&1
  rc=$?
  tail -20 /tmp/hvl-wl-gtest.log
  if [[ $rc -eq 0 ]]; then
    echo "PASS wayland synthetic input"
  else
    echo "FAIL wayland synthetic input (exit ${rc})"
    failures=$((failures + 1))
  fi
}

start_wayland_compositor() {
  local runtime_dir wmlog wm_pid
  runtime_dir="$(mktemp -d /tmp/havel-native-wl-XXXXXX)"
  wmlog="$(mktemp "${TMPDIR:-/tmp}/havel-native-wl-XXXXXX.log")"

  # WLR_RENDERER must stay unset: pixman is not a wlroots renderer, and setting
  # it makes wlr_renderer_autocreate fail with "Failed to find any DRM render
  # node" so the compositor never publishes a socket.
  XDG_RUNTIME_DIR="$runtime_dir" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
    "${WAYLAND_COMPOSITOR:-${ROOT}/havel-wm/build/bin/havel-wm}" \
    --renderer auto --no-loading-screen >"$wmlog" 2>&1 &
  wm_pid=$!

  local name="" candidate
  for _ in $(seq 1 200); do
    if ! kill -0 "$wm_pid" 2>/dev/null; then
      echo "FAIL: compositor exited during startup"; tail -20 "$wmlog"; break
    fi
    candidate="$(ls "$runtime_dir" 2>/dev/null | grep -oE '^wayland-[0-9]+$' | head -1)"
    if [ -n "$candidate" ]; then name="$candidate"; break; fi
    sleep 0.25
  done

  WL_RUNTIME_DIR="$runtime_dir"
  WL_NAME="$name"
  WL_LOG="$wmlog"
  WL_PID="$wm_pid"
}

stop_wayland_compositor() {
  [ -n "${WL_PID:-}" ] && kill "$WL_PID" 2>/dev/null
  [ -n "${WL_PID:-}" ] && wait "$WL_PID" 2>/dev/null
  rm -rf "${WL_RUNTIME_DIR:-}" "${WL_LOG:-}"
}

WAYLAND_COMPOSITOR="${WAYLAND_COMPOSITOR_DIR:-${ROOT}/havel-wm/build/bin/havel-wm}"
if [[ -x "$WAYLAND_COMPOSITOR" ]]; then
  echo "=== native UI backend: Wayland transport ==="
  start_wayland_compositor
  if [[ -z "$WL_NAME" ]]; then
    echo "FAIL: compositor published no wayland socket within 50s"
    tail -30 "$WL_LOG"
    failures=$((failures + 1))
  else
    echo "compositor ready on $WL_NAME"
    run_wayland_fixture "native_backend" "${ROOT}/scripts/tests/ui/native_backend.hv" \
      "$WL_RUNTIME_DIR" "$WL_NAME" "$WL_LOG"
    run_wayland_fixture "native_components" "${ROOT}/scripts/tests/ui/native_components.hv" \
      "$WL_RUNTIME_DIR" "$WL_NAME" "$WL_LOG"
    run_wayland_fixture "native_events" "${ROOT}/scripts/tests/ui/native_events.hv" \
      "$WL_RUNTIME_DIR" "$WL_NAME" "$WL_LOG"
    if grep -qE '\[XDG\] New toplevel' "$WL_LOG"; then
      echo "compositor created a real xdg toplevel: OK"
    else
      echo "FAIL: compositor saw no xdg toplevel (the client created no window)"
      failures=$((failures + 1))
    fi
    run_wayland_synthetic_input
  fi
  stop_wayland_compositor
else
  echo "SKIP Wayland transport: compositor not found at ${WAYLAND_COMPOSITOR}"
  failures=$((failures + 1))
fi

if [[ $failures -ne 0 ]]; then
  echo "native-ui-backend-test: ${failures} FAILED"
  exit 1
fi
echo "native-ui-backend-test: all fixtures PASSED"
exit 0
