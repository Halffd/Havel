#!/usr/bin/env bash
# Qt leak guard for the embeddable core.
#
# libhavel_core.a, libhavel_runtime.a and libhavel_compiler.a are embedded by
# Qt-free hosts (havel-wm, the cranelift AOT shim, the AOT runtime). Those
# archives must not need Qt to link: a single Qt symbol reference in them
# forces every embedder to link the whole Qt stack, and a single Qt header in
# their include closure couples the core build to Qt being installed.
#
# The bridge layer already reaches Qt exclusively through explicit
# registration slots (src/host/module/BridgeSelection.hpp), so this guard has
# three parts:
#
#   1. Source gate: no core-facing bridge TU may include a Qt header, include
#      qt.hpp, or branch on HAVE_QT_EXTENSION.
#   2. Symbol gate: libhavel_lang_core.a, libhavel_runtime.a and
#      libhavel_compiler.a must contain zero undefined Qt symbols.
#   3. Symbol gate with a known-leaks ledger for libhavel_core.a: the service
#      layer has not been extracted yet, so the exact set of Qt-touching
#      objects is pinned here. The ledger is drift-checked in both directions:
#      a NEW Qt reference fails, and a listed object that no longer references
#      Qt also fails (so the ledger cannot rot into a blanket allowlist).
#      Each entry shrinks as the extraction lands; the file should end with an
#      empty ledger and no part 3.
#   4. Link gate: no core archive may reference a symbol that only havel_gui
#      provides. Part 3 cannot see this: the pixel automation service leak was
#      not Qt-mangled, so a core TU could name havel_gui's class and stay
#      invisible to the Qt-symbol regex. This part is the one the whole guard
#      exists for -- if any core archive needs havel_gui, the embeddable core
#      is not actually stand-alone.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
# Absolutize: the per-object scan extracts archives inside a temp dir, so a
# relative build path would not resolve there.
BUILD_DIR="$(cd "${1:-${REPO_DIR}/build-debug}" 2>/dev/null && pwd)" \
    || { echo "FAIL: build dir '${1:-${REPO_DIR}/build-debug}' not found"; exit 1; }

BRIDGE_DIR="${REPO_DIR}/src/host/module/bridges"

# Qt symbols as they appear in demangled nm output. Matches Qt class
# constructors/methods (QString::, QWidget::), Qt meta-object machinery
# (QObject, QMetaObject, moc_), and namespace-qualified Qt enums.
QT_SYM_RE='(^|[^A-Za-z0-9_])(Q[A-Z][A-Za-z0-9_]*::|QObject|QMetaObject|QVariant|QString|QByteArray|moc_[A-Za-z0-9_]+|Qt::|UIManager::ensureQtToolkit|notifyQtExitLoop)'

# havel_core objects still known to reference Qt (service layer, not yet
# extracted). Keep sorted; see part 3 above.
# No known leaks left: every Qt implementation that used to sit in havel_core
# (clipboard, pixel automation, UI backends, services) has been extracted into
# havel_gui. The ledger is empty, so part 3 asserts the archive is Qt-free.
CORE_KNOWN_QT_LEAKS=""

fail=0

echo "== part 1: core-facing bridge sources must be Qt-free =="

# qt/QtBridge.cpp is the optional Qt half of the bridges; it is compiled into
# havel_gui, never into havel_core, so it is the one allowed exception.
offenders="$(grep -rlE '#include[[:space:]]*[<"](qt\.hpp|Q[A-Z][A-Za-z0-9_]*)' \
    --include='*.cpp' --include='*.hpp' \
    "${BRIDGE_DIR}" 2>/dev/null | grep -v '/bridges/qt/' || true)"

if [ -n "${offenders}" ]; then
    echo "FAIL: Qt header included from a core-facing bridge TU:"
    echo "${offenders}" | sed 's/^/  /'
    fail=1
else
    echo "ok: no Qt headers outside bridges/qt/"
fi

# HAVE_QT_EXTENSION inside a core-facing TU compiles one flavour and leaves the
# core's behaviour dependent on which GUI backend the *host* was built with.
guarded="$(grep -rl 'HAVE_QT_EXTENSION' --include='*.cpp' --include='*.hpp' \
    "${BRIDGE_DIR}" 2>/dev/null | grep -v '/bridges/qt/' || true)"

if [ -n "${guarded}" ]; then
    echo "FAIL: HAVE_QT_EXTENSION conditional in a core-facing bridge TU:"
    echo "${guarded}" | sed 's/^/  /'
    echo "  Use an explicit registration slot (BridgeSelection.hpp) instead."
    fail=1
else
    echo "ok: no HAVE_QT_EXTENSION conditionals outside bridges/qt/"
fi

archive_undefined_qt_symbols() {
    # Undefined (referenced, not provided) Qt symbols in a static archive.
    nm -C --undefined-only "$1" 2>/dev/null | sed 's/^ *U //' | sort -u \
        | grep -E "${QT_SYM_RE}" || true
}

# All undefined symbols of an archive, mangled, one per line. Weak undefined
# symbols (nm type 'w'/'v') are excluded: they are the explicit optional-hook
# pattern (e.g. EventListener.cpp guards the Qt event-loop exit with
# `__attribute__((weak))` + `if (&fn)`), which resolves to null and does NOT
# force the provider archive onto the link line. Only a strong 'U' reference is
# a hard dependency.
archive_undefined() {
    nm --undefined-only "$1" 2>/dev/null \
        | awk '$1 == "U" { $1=""; sub(/^ +/, ""); print }' | sort -u
}

# All defined symbols of an archive (global and weak), mangled, one per line.
archive_defined() {
    nm --defined-only "$1" 2>/dev/null | awk '{ $1=""; $2=""; sub(/^ ++/, ""); print }' \
        | grep -v '^$' | sort -u
}

# Symbols archive A needs that only archive B can provide. Returns 2 when either
# side produced no symbols, so the caller can fail instead of passing vacuously.
leaks_between() {
    local needing="$1" provider="$2" tmp_need tmp_prov
    tmp_need="$(mktemp)"
    tmp_prov="$(mktemp)"
    archive_undefined "${needing}" > "${tmp_need}"
    archive_defined "${provider}" > "${tmp_prov}"
    if [ ! -s "${tmp_need}" ] || [ ! -s "${tmp_prov}" ]; then
        rm -f "${tmp_need}" "${tmp_prov}"
        return 2
    fi
    comm -12 "${tmp_need}" "${tmp_prov}"
    rm -f "${tmp_need}" "${tmp_prov}"
}

objects_with_qt() {
    # Names of archive members that reference at least one Qt symbol, one per
    # line, sorted.
    local archive="$1" tmp obj
    local -a found=()
    tmp="$(mktemp -d)"
    if ! ( cd "${tmp}" && ar x "${archive}" ) 2>/dev/null; then
        rm -rf "${tmp}"
        return 1
    fi
    for obj in "${tmp}"/*.o; do
        [ -e "${obj}" ] || continue
        if nm -C --undefined-only "${obj}" 2>/dev/null | grep -qE "${QT_SYM_RE}"; then
            found+=("$(basename "${obj}")")
        fi
    done
    rm -rf "${tmp}"
    printf '%s\n' "${found[@]+"${found[@]}"}" | sed '/^$/d' | sort
}

check_archive_zero() {
    local label="$1" archive="${BUILD_DIR}/$2" syms
    [ -f "${archive}" ] || { echo "FAIL: ${label}: ${archive} not built"; fail=1; return; }
    syms="$(archive_undefined_qt_symbols "${archive}")"
    if [ -n "${syms}" ]; then
        echo "FAIL: ${label} references Qt (${archive}):"
        echo "${syms}" | head -20 | sed 's/^/  /'
        echo "  (move the implementation into the optional GUI target)"
        fail=1
    else
        echo "ok: ${label} has no undefined Qt symbols"
    fi
}

echo "== part 2: language archives must be Qt-free =="
if [ -f "${BUILD_DIR}/libhavel_lang_core.a" ]; then
    check_archive_zero "libhavel_lang_core.a" "libhavel_lang_core.a"
    check_archive_zero "libhavel_runtime.a" "libhavel_runtime.a"
    check_archive_zero "libhavel_compiler.a" "libhavel_compiler.a"
else
    echo "SKIP: ${BUILD_DIR}/libhavel_lang_core.a not built"
fi

echo "== part 3: havel_core.a known-leaks ledger =="
if [ ! -f "${BUILD_DIR}/libhavel_core.a" ]; then
    echo "SKIP: ${BUILD_DIR}/libhavel_core.a not built"
elif [ -z "${CORE_KNOWN_QT_LEAKS}" ]; then
    check_archive_zero "libhavel_core.a" "libhavel_core.a"
else
    actual="$(objects_with_qt "${BUILD_DIR}/libhavel_core.a")"
    if [ "${actual}" = "${CORE_KNOWN_QT_LEAKS}" ]; then
        echo "ok: havel_core.a Qt references match the pinned ledger exactly:"
        echo "${actual}" | sed 's/^/  /'
    else
        echo "FAIL: havel_core.a Qt references drifted from the pinned ledger."
        echo "  newly referencing Qt (extract them, or extend the ledger deliberately):"
        comm -13 <(printf '%s\n' "${CORE_KNOWN_QT_LEAKS}") \
                 <(printf '%s\n' "${actual}") | sed 's/^/    + /'
        echo "  listed but no longer referencing Qt (remove from the ledger):"
        comm -23 <(printf '%s\n' "${CORE_KNOWN_QT_LEAKS}") \
                 <(printf '%s\n' "${actual}") | sed 's/^/    - /'
        fail=1
    fi
fi

echo "== part 4: core archives must not need havel_gui =="
GUI_ARCHIVE="${BUILD_DIR}/libhavel_gui.a"
CORE_ARCHIVES="libhavel_core.a libhavel_lang_core.a libhavel_runtime.a libhavel_compiler.a"

if [ ! -f "${GUI_ARCHIVE}" ]; then
    echo "SKIP: ${GUI_ARCHIVE} not built (no Qt UI backend in this configuration)"
else
    checked=0
    for arch in ${CORE_ARCHIVES}; do
        full="${BUILD_DIR}/${arch}"
        [ -f "${full}" ] || continue
        leaks="$(leaks_between "${full}" "${GUI_ARCHIVE}")"
        rc=$?
        checked=$((checked + 1))
        if [ "${rc}" -ne 0 ]; then
            echo "FAIL: could not compare ${arch} against havel_gui (nm produced no symbols)"
            fail=1
        elif [ -n "${leaks}" ]; then
            echo "FAIL: ${arch} references symbols only havel_gui provides:"
            printf '%s\n' "${leaks}" | head -20 | sed 's/^/  /'
            echo "  (route it through a Qt-free registration slot, or move it into havel_gui)"
            fail=1
        fi
    done
    if [ "${fail}" -eq 0 ]; then
        echo "ok: ${checked} core archives resolve without havel_gui"
    fi
fi

if [ "${fail}" -ne 0 ]; then
    echo ""
    echo "Qt leak guard: FAILED"
    exit 1
fi

echo ""
echo "Qt leak guard: passed"
