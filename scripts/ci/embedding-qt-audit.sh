#!/usr/bin/env bash
# Architectural invariant: libhavel_lang (runtime + compiler) and
# libhavel_core must contain ZERO Qt or native-audio dependencies, and the
# minimal embedding executable must not pull those libraries at runtime.
# Optional backends are loaded explicitly by the executable or resolved at
# runtime instead of forcing every embedding host to link them.
# Usage: embedding-qt-audit.sh [builddir]
set -u
DIR="${1:-build-nollvm}"
fail=0

# 1. The archives must be free of Qt-mangled symbols (string types count:
#    QString/QByteArray in a signature means a Qt header leaked in).
for a in "$DIR"/libhavel_runtime.a "$DIR"/libhavel_compiler.a \
         "$DIR"/libhavel_lang_core.a "$DIR"/libhavel_core.a; do
  [ -f "$a" ] || continue
  hits=$(nm -C -A "$a" 2>/dev/null | grep -cE 'Q(Clipboard|Widget|MainWindow|String|ByteArray|Application|Object|Pixmap|Window|Label|Dialog|Event|Point|Size|Rect|Json|File|Settings|Timer|Layout|Icon)[A-Za-z]*::|N2Qt|UIManager::ensureQtToolkit|notifyQtExitLoop')
  if [ "$hits" -ne 0 ]; then
    echo "AUDIT FAIL: $a carries $hits Qt-mangled symbol(s):"
    nm -C -A "$a" 2>/dev/null | grep -E 'Q(Clipboard|Widget|MainWindow|String|ByteArray|Application|Object|Pixmap|Window|Label|Dialog|Event|Point|Size|Rect|Json|File|Settings|Timer|Layout|Icon)[A-Za-z]*::|N2Qt|UIManager::ensureQtToolkit|notifyQtExitLoop' | head -8
    fail=1
  else
    echo "OK: $(basename "$a") Qt-free"
  fi
done

# 1b. Audio backends are runtime-selected too. Native PipeWire/PulseAudio
# symbols must not become mandatory dependencies of an embedding host.
for a in "$DIR"/libhavel_runtime.a "$DIR"/libhavel_compiler.a \
         "$DIR"/libhavel_lang_core.a "$DIR"/libhavel_core.a; do
  [ -f "$a" ] || continue
  hits=$(nm -A "$a" 2>/dev/null | grep -cE ' U (pw_context|pw_core_disconnect|pw_thread_loop|pa_context|pa_stream|pa_threaded_mainloop)')
  if [ "$hits" -ne 0 ]; then
    echo "AUDIT FAIL: $a carries $hits PipeWire/PulseAudio symbol(s):"
    nm -A "$a" 2>/dev/null | grep -E ' U (pw_context|pw_core_disconnect|pw_thread_loop|pa_context|pa_stream|pa_threaded_mainloop)' | head -8
    fail=1
  else
    echo "OK: $(basename "$a") PipeWire/PulseAudio-free"
  fi
done

# 2. The minimal embedding executable must not link any Qt library.
EMB="$DIR/embedding_minimal"
if [ -x "$EMB" ]; then
  qtlibs=$(ldd "$EMB" 2>/dev/null | grep -i "libQt" || true)
  if [ -n "$qtlibs" ]; then
    echo "AUDIT FAIL: embedding_minimal links Qt:"
    echo "$qtlibs"
    fail=1
  else
    echo "OK: embedding_minimal links no Qt"
  fi
  audiolibs=$(ldd "$EMB" 2>/dev/null | grep -Ei "libpipewire|libpulse" || true)
  if [ -n "$audiolibs" ]; then
    echo "AUDIT FAIL: embedding_minimal links native audio:"
    echo "$audiolibs"
    fail=1
  else
    echo "OK: embedding_minimal links no PipeWire/PulseAudio"
  fi
else
  echo "AUDIT FAIL: $EMB not found (build the embedding_minimal target)"
  fail=1
fi

if [ "$fail" -eq 0 ]; then
  echo "embedding-qt-audit: OK"
fi
exit $fail
