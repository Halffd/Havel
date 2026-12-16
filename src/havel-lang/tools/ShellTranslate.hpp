/*
 * ShellTranslate.hpp
 *
 * Shell-mode translation for the REPL: turns bash-shaped input into Havel
 * source. One grammar stays (Havel); only the command layer is shell-shaped:
 *
 *   ls -la | grep txt            -> process.pipe([["ls", "-la"], ["grep", "txt"]])
 *   x = $(ls)                    -> x = process.pipe([["ls"]]).stdout.trim()
 *   files = *.log                -> files = fs.glob("*.log")
 *   export FOO=bar               -> shell.env("FOO", "bar")
 *   cd /tmp                      -> shell.cd("/tmp")
 *   echo $FOO                    -> print((sys.env("FOO") || ""))
 *   if [ -f /tmp/x ] { echo yes }-> if fs.isFile("/tmp/x") { print("yes") }
 *
 * Control flow keeps Havel's braces (no then/fi/done). Unsupported bash
 * syntax is rejected with a suggestion instead of guessing.
 */
#pragma once

#include "havel-lang/common/Export.hpp"

#include <string>
#include <unordered_set>

namespace havel::repl {

// The shell module plugin (havel_mod_shell.so) does NOT compile
// ShellTranslate.cpp - it resolves these two functions from the main
// binary at dlopen time (see add_havel_module_plugin in CMakeLists.txt).
// Release builds compile with -fvisibility=hidden, which would otherwise
// make them local symbols the plugin cannot bind. Keep the explicit
// default visibility on every function the plugin resolves.
#define HAVEL_REPL_TRANSLATE_EXPORT __attribute__((visibility("default")))

// How `$name` / `${name}` resolve. Repl: names that are not session globals
// read the process environment (bash semantics). Script (`sh { ... }` in a
// .hv file): every name is a Havel variable of the enclosing scope.
enum class TranslateMode { Repl, Script };

// Result of translating shell-shaped input into Havel.
struct ShellTranslation {
  bool ok = true;
  std::string source;  // Havel source when ok
  std::string error;   // user-facing message when !ok
  // True when the last statement is a shell side-effect (cd/export, a
  // redirect, exit): the REPL must not print its return value, matching a
  // shell where those commands are silent.
  bool silent = false;
};

// Translate one shell-mode line into Havel.
// `knownGlobals` (may be nullptr): names that already exist as Havel
// variables in the session. `$name` naming a known global (or a local of the
// enclosing block, tracked internally) is emitted as that variable;
// otherwise it reads the process environment at run time.
// HAVEL_EXPORT: the shell module plugin (havel_mod_shell.so) resolves this at
// load time. The build compiles with -fvisibility=hidden, so without the
// attribute the symbol is local ('t' in the static symtab) and the plugin dies
// with "symbol lookup error: havel_mod_shell.so: undefined symbol
// havel::repl::translateShellLine(...)".
HAVEL_EXPORT ShellTranslation translateShellLine(
    const std::string& line,
    const std::unordered_set<std::string>* knownGlobals,
    TranslateMode mode = TranslateMode::Repl);

// Translate a whole accumulated shell-mode block (multi-line input).
// Control-flow lines keep Havel's grammar; statements inside their braces and
// shell-shaped statements on their own lines are translated per line.
// HAVEL_EXPORT for the same reason as translateShellLine above: the shell
// module plugin translates multi-line blocks through it.
HAVEL_EXPORT ShellTranslation translateShellBlock(
    const std::string& block,
    const std::unordered_set<std::string>* knownGlobals,
    TranslateMode mode = TranslateMode::Repl);

}  // namespace havel::repl
