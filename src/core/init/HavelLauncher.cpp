#include "HavelLauncher.hpp"
#include "Havel.hpp"
#include "ScriptSourceJoin.hpp"
// Build identity (commit/branch/dirty for --version). Generated at build time
// into the build tree by cmake/BuildIdentity.cmake.in, so an incremental
// rebuild cannot carry a stale commit stamp. Guarded with __has_include so a
// translation unit compiled without the generated header still builds.
#if defined(__has_include)
#  if __has_include("BuildIdentity.generated.hpp")
#    include "BuildIdentity.generated.hpp"
#    define HAVEL_HAVE_BUILD_IDENTITY 1
#  endif
#elif defined(HAVEL_BUILD_COMMIT)
#  define HAVEL_HAVE_BUILD_IDENTITY 1
#endif
#include "havel-lang/compiler/CompilationService.hpp"
#include "core/config/ConfigManager.hpp"
#include "core/hotkey/HotkeyManager.hpp"
#include "core/io/InputBackend.hpp"
#include "core/init/Havel.hpp"
#include "core/util/Env.hpp"
#include "havel-lang/common/Debug.hpp"
#include "havel-lang/compiler/BytecodeOrcJIT.h"
#include "havel-lang/compiler/core/BytecodeIR.hpp"
#include "havel-lang/compiler/core/ByteCompiler.hpp"
#include "havel-lang/compiler/core/ModuleGlobals.hpp"
#include "havel-lang/compiler/core/HostFunctionNames.hpp"
#include "havel-lang/compiler/core/Pipeline.hpp"
#include "havel-lang/compiler/semantic/SemanticAnalyzer.hpp"
#include "havel-lang/compiler/runtime/RuntimeSupport.hpp"
#include "havel-lang/compiler/incremental/IncrementalDriver.hpp"
#include "havel-lang/compiler/incremental/CacheLayer.hpp"
#include "lexer/Lexer.hpp"
#include "havel-lang/parser/Parser.h"
#include "havel-lang/runtime/HavelEngine.hpp"
#include "havel-lang/runtime/HostAPI.hpp"
#include "havel-lang/runtime/Modules.hpp"
#include "havel-lang/runtime/execution/ExecutionEngine.hpp"
#include "havel-lang/tools/REPL.hpp"
#include "havel-lang/utils/ErrorPrinter.hpp"
#include "modules/HostModules.hpp"
#include "utils/DebugFlags.hpp"
#include "utils/ExitHandler.hpp"
#include "utils/Logger.hpp"
#include "core/BrightnessManager.hpp"
#include <iostream>

#ifdef HAVEL_ENABLE_LLVM
// LLVM headers for AOT
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#endif

#include "host/ui/UIManager.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

#ifdef HAVE_READLINE
#include <readline/history.h>
#include <readline/readline.h>
#endif

using namespace havel;

namespace havel::init {

// Global flag to enable/disable bytecode VM
static constexpr bool USE_BYTECODE_VM = true;

// Reconcile one boolean debug flag across its three sources (CLI flag,
// environment variable, havel.cfg) and record the winner in the config, so a
// subsystem reading the runtime global and one reading the config agree.
// Defined below, near parseArgs where the environment is read.
void syncDebugFlag(const std::string &cfgKey, const char *envKey, bool fromCli);

// Read a script file and strip the shebang line if present
static std::string readScriptFile(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) {
    return ""; // Signal failure
  }

  std::stringstream buffer;
  buffer << file.rdbuf();
  std::string content = buffer.str();

  // Skip shebang line if present (#!/... or #!havel)
  if (content.size() >= 2 && content[0] == '#' && content[1] == '!') {
    size_t newline = content.find('\n');
    if (newline != std::string::npos) {
      content = content.substr(newline + 1);
    } else {
      // Entire file is just a shebang with no newline
      content.clear();
    }
  }

  return content;
}

static std::unordered_set<std::string> collectKnownGlobals(const havel::compiler::VM *vm) {
  std::unordered_set<std::string> globals;
  if (!vm) {
    return globals;
  }
  for (const auto &[name, value] : vm->getAllGlobals()) {
    (void)value;
    if (name.empty() || name[0] == '_') {
      continue;
    }
    globals.insert(name);
  }
  return globals;
}

#ifdef HAVEL_ENABLE_LLVM
static std::string normalizeTargetOS(std::string os) {
  std::transform(os.begin(), os.end(), os.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (os == "win")
    return "windows";
  if (os == "mac" || os == "darwin")
    return "macos";
  return os;
}

static std::string mapTargetTripleForOS(const std::string &requestedOS,
                                        const std::string &fallbackTriple) {
  std::string os = normalizeTargetOS(requestedOS);
  if (os.empty() || os == "native")
    return fallbackTriple;
  llvm::Triple hostTriple(fallbackTriple);
  std::string arch = hostTriple.getArchName().str();
  if (arch.empty())
    arch = "x86_64";
  if (os == "linux")
    return arch + "-pc-linux-gnu";
  if (os == "windows")
    return arch + "-pc-windows-msvc";
  if (os == "macos")
    return arch + "-apple-darwin";
  if (os == "wasm")
    return "wasm32-unknown-unknown";
  return fallbackTriple;
}

static std::string sharedLibraryExtensionForOS(const std::string &requestedOS) {
  const std::string os = normalizeTargetOS(requestedOS);
  if (os == "windows")
    return ".dll";
  if (os == "macos")
    return ".dylib";
  return ".so";
}

static void appendLinkLibraries(std::string &linkCmd, const std::vector<std::string> &libs) {
  for (const auto &lib : libs) {
    if (lib.empty())
      continue;
    if (lib.rfind("-l", 0) == 0 || lib.rfind("-L", 0) == 0 || lib.rfind("/", 0) == 0 ||
        lib.rfind(".", 0) == 0) {
      linkCmd += " " + lib;
    } else {
      linkCmd += " -l" + lib;
    }
  }
}

static void appendDefaultLlvmLinkLibraries(std::string &linkCmd) {
#ifdef HAVEL_DEFAULT_LLVM_LINK_FLAGS
  constexpr const char *kDefaultLlvmLinkFlags = HAVEL_DEFAULT_LLVM_LINK_FLAGS;
  if (kDefaultLlvmLinkFlags[0] != '\0') {
    linkCmd += " ";
    linkCmd += kDefaultLlvmLinkFlags;
  }
#else
  (void)linkCmd;
#endif
}

// Append native (system) link flags baked in at CMake time from
// COMMON_LIBS. Required when linking the AOT executable: havel_core
// archive references X11/Wayland/DBus/PulseAudio/etc. symbols, so the
// standalone clang++ link command must supply the matching system
// libraries or fail with undefined symbols (XNextEvent, etc.).
//
// Also append -L<exeDir> so the build directory's own archives
// (libwayland-protos.a, etc.) can be found by the standalone clang++
// invocation. Without this the SO link using system /usr/bin/ld fails
// to resolve `-lwayland-protos` even though the executable link
// (which uses lld with explicit -Lbuild-release) succeeds.
static void appendDefaultNativeLinkLibraries(std::string &linkCmd) {
  // Add havel build dir to library search path.
  std::string exePath = Env::executable();
  if (!exePath.empty()) {
    std::string libDir = std::filesystem::path(exePath).parent_path().string();
    linkCmd += " -L\"";
    linkCmd += libDir;
    linkCmd += "\"";
  }
#ifdef HAVEL_DEFAULT_NATIVE_LINK_FLAGS
  constexpr const char *kDefaultNativeLinkFlags = HAVEL_DEFAULT_NATIVE_LINK_FLAGS;
  if (kDefaultNativeLinkFlags[0] != '\0') {
    linkCmd += " ";
    linkCmd += kDefaultNativeLinkFlags;
  }
#else
  (void)linkCmd;
#endif

  // AOT standalone executables are linked as static archives.  Under
  // --as-needed the linker only pulls members that resolve symbols
  // currently referenced by the link unit.  The wayland protocol
  // interface objects (zxdg_output_v1_interface, wl_registry_interface,
  // ...) live in wayland-protos but no symbol in the LLVM-generated AOT
  // main references them directly, so lld drops that archive member.
  // havel_core transitively requires those symbols on some platforms.
  // Force the entire archive in for the native-AOT link.
  linkCmd += " -Wl,--whole-archive -lwayland-protos -Wl,--no-whole-archive";
}
#endif

// ─── Shared Helpers ──────────────────────────────────────────────

static std::optional<std::pair<std::string, std::string>>
loadScriptFiles(const std::vector<std::string> &files) {
  std::vector<std::string> contents;
  contents.reserve(files.size());
  std::string names;
  for (const auto &f : files) {
    std::string content = readScriptFile(f);
    if (content.empty()) {
      error("Failed to read script file: {}", f);
      return std::nullopt;
    }
    contents.push_back(std::move(content));
    if (!names.empty())
      names += " + ";
    names += f;
  }
  // A single file is compiled VERBATIM: the bytecode cache validates an
  // entry against the exact text it would compile, so a byte the join adds
  // makes the entry unservable. See ScriptSourceJoin.hpp.
  return {{joinScriptContents(contents), names}};
}

static void appendEval(std::string &code, std::string &names, const std::string &eval,
                       bool printResult = false) {
  if (!eval.empty()) {
    // -e/--eval-print: wrap the expression so its value is printed, the
    // `havel -e '1+1'` -> 2 shape. -c/--code/-E stay silent.
    if (printResult) {
      code += "print(" + eval + ")\n";
    } else {
      code += eval + "\n";
    }
    if (!names.empty())
      names += " + ";
    names += "<eval>";
  }
}

static void readFromStdIn(std::string &code, std::string &names) {
  if (code.empty() && !isatty(STDIN_FILENO)) {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    code = ss.str();
    names = "<stdin>";
  }
}

// Script-level uncaught-error hook: `on_error(fn(e) { ... })` stores the
// handler in a VM global (set by the on_error host function); every strategy
// invokes it where it would report "Execution error". The handler receives
// {message, kind}; when it returns instead of calling exit(), the default
// report is emitted and exit 1 requested here.
static int dispatchScriptErrorHandler(havel::compiler::VM *vm,
                                      const std::string &message) {
  using havel::compiler::Value;
  if (!vm)
    return -1;
  static thread_local bool in_handler = false;
  if (in_handler)
    return -1; // a throwing handler is reported, not re-dispatched
  auto &globals = vm->getGlobals();
  auto it = globals.find("__on_error_handler");
  if (it == globals.end())
    return -1;
  const Value handler = it->second;
  if (!(handler.isFunctionObjId() || handler.isClosureId() ||
        handler.isHostFuncId()))
    return -1;
  auto obj = vm->createHostObject();
  auto msgRef = vm->getHeap().allocateString(message);
  auto kindRef = vm->getHeap().allocateString("runtime");
  vm->setHostObjectField(obj, "message", Value::makeStringId(msgRef.id));
  vm->setHostObjectField(obj, "kind", Value::makeStringId(kindRef.id));
  in_handler = true;
  try {
    vm->callFunction(handler, {Value::makeObjectId(obj.id)});
  } catch (const std::exception &e) {
    error("on_error handler failed: {}", e.what());
  } catch (...) {
    error("on_error handler failed: unknown exception");
  }
  in_handler = false;
  // The handler may take over the exit (exit(n) requests it on the VM).
  // If it returned without one, report and request exit 1 HERE: falling
  // back into the strategy's post-error path after the handler re-entered
  // the VM wedges shutdown (observed: the process sat until SIGTERM).
  if (!vm->exitRequested()) {
    error("Execution error: {}", message);
    vm->requestExit(1);
  }
  return static_cast<int>(vm->exit_code_.load());
}

static havel::EngineConfig makeEngineConfig(const havel::init::LaunchConfig &cfg) {
  return {.debugBytecode = cfg.debugBytecode,
          .debugLexer = cfg.debugLexer,
          .debugParser = cfg.debugParser,
          .debugAst = cfg.debugAst,
          .debugEmitter = cfg.debugEmitter,
          .traceExecution = cfg.traceExecution,
          .optimizeBytecode = cfg.optimizeBytecode,
          .stopOnError = cfg.stopOnError,
          .leanMinimalStartup = cfg.minimalMode,
          .headlessMode = cfg.headlessMode,
          .pureStdlib = cfg.pureStdlib,
          .vmConfig = cfg.vmConfig,
          .serviceIncludes = cfg.serviceIncludes,
          .serviceExcludes = cfg.serviceExcludes};
}

static havel::repl::REPLConfig makeREPLConfig(const havel::init::LaunchConfig &cfg) {
  havel::repl::REPLConfig replConfig;
  replConfig.debugMode = cfg.debugMode;
  replConfig.stopOnError = cfg.stopOnError;
  replConfig.debugBytecode = cfg.debugBytecode;
  replConfig.debugLexer = cfg.debugLexer;
  replConfig.debugParser = cfg.debugParser;
  replConfig.debugAst = cfg.debugAst;
  replConfig.outputLogFile = cfg.outputLogFile;
  replConfig.historyFile = cfg.historyFile;
  return replConfig;
}

static std::shared_ptr<HostAPI> createHostAPI(havel::Havel &inst) {
  // HostAPI ctor order: io, hotkeyManager, config, windowManager, audioManager,
  // guiManager, screenshotManager, clipboardManager, pixelAutomation,
  // automationManager, fileManager, processManager, mapManager,
  // brightnessManager, commandLineArgs. automationManager was passed as
  // nullptr, so HostContext.automationManager was null and the automation.*
  // host functions had no manager to drive (they stubbed false).
  return std::make_shared<HostAPI>(
      inst.getIOPtr(), inst.getHotkeyManagerPtr(), Configs::Get(),
      inst.getWindowManagerPtr(), inst.getAudioManager(), nullptr, nullptr,
      nullptr, nullptr, inst.getAutomationManager(), nullptr, nullptr,
      nullptr, inst.getBrightnessManagerPtr());
}

// Lint check: assignment used in condition position (if/while/do-while/
// ternary). `if clas = '' || ...` parses (assignment is an expression) but
// the branch then tests the assigned value, not the intended comparison -
// a silent logic bug found in hotkeys0.3.hv (inGroup title fallback never
// ran because of it). Only a bare top-level assignment in the condition is
// flagged; `a = b == c` (assignment of comparison) and comparisons
// containing nested assignments in sub-expressions are legal patterns this
// deliberately does not police.
static int lintAssignmentInCondition(
    const havel::ast::Expression *cond, const std::string &constructName,
    const std::string &primaryFile, const std::string &code,
    std::vector<std::pair<const havel::ast::Expression *, std::string>> &findings) {
  if (!cond)
    return 0;
  if (cond->kind == havel::ast::NodeType::AssignmentExpression) {
    findings.emplace_back(cond, constructName);
    return 1;
  }
  return 0;
}

// Recursive statement walker collecting condition-position assignments.
static void
lintWalkStatements(const havel::ast::Statement *stmt, const std::string &primaryFile,
                   const std::string &code,
                   std::vector<std::pair<const havel::ast::Expression *, std::string>> &findings) {
  if (!stmt)
    return;
  using havel::ast::NodeType;
  if (stmt->kind == NodeType::IfStatement) {
    const auto *n = static_cast<const havel::ast::IfStatement *>(stmt);
    lintAssignmentInCondition(n->condition.get(), "if", primaryFile, code, findings);
    lintWalkStatements(n->consequence.get(), primaryFile, code, findings);
    lintWalkStatements(n->alternative.get(), primaryFile, code, findings);
  } else if (stmt->kind == NodeType::WhileStatement) {
    const auto *n = static_cast<const havel::ast::WhileStatement *>(stmt);
    lintAssignmentInCondition(n->condition.get(), "while", primaryFile, code, findings);
    lintWalkStatements(n->body.get(), primaryFile, code, findings);
  } else if (stmt->kind == NodeType::DoWhileStatement) {
    const auto *n = static_cast<const havel::ast::DoWhileStatement *>(stmt);
    lintAssignmentInCondition(n->condition.get(), "do-while", primaryFile, code, findings);
    lintWalkStatements(n->body.get(), primaryFile, code, findings);
  } else if (stmt->kind == NodeType::ForStatement) {
    const auto *n = static_cast<const havel::ast::ForStatement *>(stmt);
    lintWalkStatements(n->body.get(), primaryFile, code, findings);
  } else if (stmt->kind == NodeType::BlockStatement) {
    const auto *n = static_cast<const havel::ast::BlockStatement *>(stmt);
    for (const auto &s : n->body)
      lintWalkStatements(s.get(), primaryFile, code, findings);
  }
}

// The global-name universe a VM-less compilation path must assume: every host
// function actually registered (derived at build time by
// scripts/gen_host_function_names.py into kHostFunctionNames), every module
// global (kModuleGlobals), and the runtime extras Pipeline.cpp seeds. Sidecar
// globals (G, force, ...) come from a probe VM that loads the same stdlib
// modules the engine loads - no script is ever executed, only registered.
//
// Shared by runLint and runBuild so the two paths cannot disagree about what a
// valid script may reference: a name --build accepts must not fail --lint, and
// a name --lint accepts must not fail at run time.
static std::unordered_set<std::string>
vmlessKnownGlobals(const havel::init::LaunchConfig &cfg) {
  (void)cfg;
  std::unordered_set<std::string> knownGlobals;
  for (const char *hf : havel::compiler::kHostFunctionNames) {
    knownGlobals.insert(hf);
    std::string name(hf);
    auto dotPos = name.find('.');
    if (dotPos != std::string::npos) {
      knownGlobals.insert(name.substr(0, dotPos));
    }
  }
  for (const char *g : havel::compiler::kModuleGlobals) {
    knownGlobals.insert(g);
  }
  knownGlobals.insert("process");
  knownGlobals.insert("sys");
  knownGlobals.insert("shell");
  knownGlobals.insert("_nativeTokenize");

  // Sidecar-module globals (G, force, momentum, ...) are declared in
  // modules/lang/**.hv and registered on the VM when its stdlib modules load
  // their sidecars. The script pipeline seeds the resolver from the live VM
  // (options.vm_override->getAllGlobals()); a VM-less path has no VM, so
  // construct one and take the same universe. Without this, lexical
  // resolution rejects any script touching sidecar globals (e.g. `G` from
  // modules/lang/math/physics.hv).
  try {
    havel::compiler::VM probeVm;
    // Configure module source resolution the same way engine startup does
    // (Havel.cpp): without these paths loadModule("math/physics") throws
    // "Module not found" and the sidecar globals never register. Must happen
    // BEFORE registerPureStdLib, which loads the math sidecars.
    {
      const char *envStdlib = std::getenv("HAVEL_STDLIB");
      std::string stdlibPath;
      if (envStdlib && envStdlib[0] != '\0') {
        stdlibPath = envStdlib;
      } else {
        std::string exePath = Env::executable();
        if (!exePath.empty()) {
          stdlibPath = (std::filesystem::path(exePath).parent_path() / ".." /
                        "modules" / "std")
                           .string();
        } else {
          stdlibPath = "./modules/std";
        }
      }
      probeVm.moduleLoader().setStdlibPath(stdlibPath);
      std::string exePath = Env::executable();
      if (!exePath.empty()) {
        auto modulesPath =
            std::filesystem::path(exePath).parent_path().parent_path() / "modules";
        std::error_code ec;
        if (std::filesystem::exists(modulesPath, ec)) {
          auto canonicalRoot = std::filesystem::canonical(modulesPath, ec).string();
          probeVm.moduleLoader().addSearchPath(canonicalRoot + "/lang");
          probeVm.moduleLoader().addSearchPath(canonicalRoot + "/std");
          probeVm.moduleLoader().addSearchPath(canonicalRoot + "/app");
          probeVm.moduleLoader().addSearchPath(canonicalRoot);
        }
      }
    }
    havel::registerPureStdLib(probeVm);
    // Stdlib modules registered lazily only register their host-function table
    // until first use; force-load the ones whose sidecar modules declare bare
    // globals (G, force, ...) so getAllGlobals() sees them.
    for (const char *modName : {"math", "physics", "array", "object", "string"}) {
      try {
        probeVm.ensureModuleLoaded(modName);
      } catch (...) {
      }
    }
    for (const auto &hfName : probeVm.getHostFunctionNames()) {
      if (hfName.empty())
        continue;
      knownGlobals.insert(hfName);
      auto dotPos = hfName.find('.');
      if (dotPos != std::string::npos) {
        knownGlobals.insert(hfName.substr(0, dotPos));
      }
    }
    for (const auto &[globalName, val] : probeVm.getAllGlobals()) {
      (void)val;
      if (globalName.empty())
        continue;
      knownGlobals.insert(globalName);
      auto dotPos = globalName.find('.');
      if (dotPos != std::string::npos) {
        knownGlobals.insert(globalName.substr(0, dotPos));
      }
    }
  } catch (const std::exception &e) {
    warn("could not probe VM globals for global-name seeding ({}); "
         "sidecar-module globals may not resolve",
         e.what());
  }
  return knownGlobals;
}

// Semantic pass for `havel --lint`. Returns false (after reporting) when the
// script would fail to compile.
//
// Without this pass lint reports "Linting successful" for scripts that fail
// at run time with "Unresolved identifier 'x'" - a rubber stamp on the exact
// error class lint exists to catch. Found on a scaffolded hpkg package: its
// entry point carries `export hello`, which --lint passed and `run` rejected
// with SemanticError, so a user following `hpkg init` got a package that
// could never be used.
static bool lintSemantic(const std::string &code, const std::string &primaryFile,
                         const havel::init::LaunchConfig &cfg,
                         const havel::ast::Program &program) {
  using havel::compiler::SemanticAnalyzer;
  SemanticAnalyzer::Options semOptions;
  // The same global-name universe --build assumes, so a name --build accepts
  // cannot fail --lint (see vmlessKnownGlobals).
  semOptions.knownGlobals = vmlessKnownGlobals(cfg);
  SemanticAnalyzer semanticAnalyzer(semOptions);
  try {
    auto semResult = semanticAnalyzer.analyze(program);
    if (semResult.errors.empty())
      return true;
    for (const auto &err : semResult.errors) {
      std::string sourceLine;
      // "Unresolved identifier 'x' at 3:1" carries line and column, so the
      // diagnostic can name the call site the way the compile errors do.
      size_t line = 0, col = 0;
      if (auto at = err.rfind(" at "); at != std::string::npos) {
        std::string tail = err.substr(at + 4);
        if (auto colon = tail.find(':'); colon != std::string::npos) {
          try {
            line = std::stoul(tail.substr(0, colon));
            col = std::stoul(tail.substr(colon + 1));
          } catch (...) {
          }
        }
      }
      if (line > 0) {
        std::istringstream ss(code);
        std::string l;
        for (size_t i = 1; i <= line && std::getline(ss, l); ++i) {
          if (i == line) {
            sourceLine = l;
            break;
          }
        }
      }
      std::string formatted = havel::ErrorPrinter::formatError(
          "error", err, primaryFile, line, col, 1, sourceLine);
      std::cerr << formatted;
    }
    error("Compilation failed with {} semantic error(s)",
          semResult.errors.size());
    return false;
  } catch (const std::exception &) {
    // The analyzer itself must not take lint down; the bytecode pass still
    // runs and reports what it finds.
    return true;
  }
}

static int runLint(const std::string &code, const std::string &primaryFile,
                   const havel::init::LaunchConfig &cfg) {
  havel::parser::Parser parser{
      {.lexer = cfg.debugLexer, .parser = cfg.debugParser, .ast = cfg.debugAst}};
  std::unique_ptr<havel::ast::Program> program;
  try {
    program = parser.produceAST(code);
  } catch (const std::exception &) {
  }

  if (parser.hasErrors()) {
    for (const auto &err : parser.getErrors()) {
      std::string sourceLine;
      if (err.line > 0) {
        std::istringstream ss(code);
        std::string line;
        for (size_t i = 1; i <= err.line; ++i) {
          if (!std::getline(ss, line))
            break;
          if (i == err.line) {
            sourceLine = line;
            break;
          }
        }
      }
      std::string formatted = havel::ErrorPrinter::formatError("error", err.message, primaryFile,
                                                               err.line, err.column, 1, sourceLine);
      std::cerr << formatted;
    }
    error("Linting failed with {} error(s)", parser.getErrors().size());
    return 1;
  }

  if (program) {
    // Condition-assignment lint: silent logic-bug class (see
    // lintAssignmentInCondition comment). Warnings, not errors - existing
    // scripts with intentional condition assignments keep linting green.
    std::vector<std::pair<const havel::ast::Expression *, std::string>> findings;
    for (const auto &stmt : program->body)
      lintWalkStatements(stmt.get(), primaryFile, code, findings);
    for (const auto &[node, constructName] : findings) {
      std::string sourceLine;
      if (node && node->line > 0) {
        std::istringstream ss(code);
        std::string line;
        for (size_t i = 1; i <= node->line; ++i) {
          if (!std::getline(ss, line))
            break;
          if (i == node->line) {
            sourceLine = line;
            break;
          }
        }
      }
      std::string formatted =
          havel::ErrorPrinter::formatError("warning",
                                           "assignment '=' used as " + constructName +
                                               " condition - did you mean '=='? the branch tests "
                                               "the assigned value, not a comparison",
                                           primaryFile, node->line, node->column, 1, sourceLine);
      std::cerr << formatted;
    }
    if (!findings.empty())
      warning("lint: {} assignment-in-condition warning(s) (logic bug "
              "class: hotkeys0.3.hv inGroup)",
              findings.size());

    havel::compiler::ByteCompiler compiler;
    compiler.setCollectErrors(true);
    if (!lintSemantic(code, primaryFile, cfg, *program)) {
      return 1;
    }
    try {
      auto chunk = compiler.compile(*program);
      (void)chunk;
    } catch (const std::exception &) {
    }
    if (compiler.hasErrors()) {
      for (const auto &err : compiler.errors()) {
        std::string sourceLine;
        if (err.line > 0) {
          std::istringstream ss(code);
          std::string line;
          for (size_t i = 1; i <= err.line; ++i) {
            if (!std::getline(ss, line))
              break;
            if (i == err.line) {
              sourceLine = line;
              break;
            }
          }
        }
        std::string formatted = havel::ErrorPrinter::formatError(
            "error", err.what(), primaryFile, err.line, err.column, 1, sourceLine);
        std::cerr << formatted;
      }
      error("Compilation failed with {} error(s)", compiler.errors().size());
      return 1;
    }
  }
  info("Linting successful");
  return 0;
}

static std::unique_ptr<havel::ast::Program> parseScript(const std::string &code,
                                                        const havel::init::LaunchConfig &cfg) {
  havel::parser::Parser parser{
      {.lexer = cfg.debugLexer, .parser = cfg.debugParser, .ast = cfg.debugAst}};
  try {
    return parser.produceAST(code);
  } catch (const std::exception &) {
    return nullptr;
  }
}

static bool programHasHotkeys(const havel::ast::Program &program) {
  for (const auto &stmt : program.body) {
    if (!stmt)
      continue;
    if (stmt->kind == havel::ast::NodeType::HotkeyBinding)
      return true;
    if (stmt->kind == havel::ast::NodeType::WhenBlockStatement) {
      const auto &wb = static_cast<const havel::ast::WhenBlock &>(*stmt);
      for (const auto &inner : wb.statements) {
        if (inner && inner->kind == havel::ast::NodeType::HotkeyBinding)
          return true;
      }
    }
  }
  return false;
}

// Does the script actually use a UI backend? Only ui-module imports (or a
// tray call through it) need QApplication + fontconfig. Hotkey-only scripts
// were historically routed through executeWithUIBackend too, which forced
// Qt instantiation for scripts that never touched ui - fontconfig loaded,
// its leak fired, startup paid the toolkit init. Hotkeys themselves run on
// the evdev/X11 input path and need no UI backend.
static bool programUsesUIBackend(const havel::ast::Program &program) {
  for (const auto &stmt : program.body) {
    if (!stmt)
      continue;
    if (stmt->kind == havel::ast::NodeType::UseStatement) {
      const auto &use = static_cast<const havel::ast::UseStatement &>(*stmt);
      for (const auto &name : use.moduleNames) {
        if (name == "ui" || name == "qt")
          return true;
      }
      // use "ui" / use "ui/..." as alias
      if (use.filePath == "ui" || use.filePath.rfind("ui/", 0) == 0 || use.filePath == "qt")
        return true;
    }
    if (stmt->kind == havel::ast::NodeType::ImportStatement) {
      const auto &imp = static_cast<const havel::ast::ImportStatement &>(*stmt);
      if (imp.modulePath == "ui" || imp.modulePath.rfind("ui/", 0) == 0)
        return true;
    }
  }
  return false;
}

static void installMinimalSignalHandlers() {
  struct sigaction sa;
  sa.sa_flags = 0;
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = [](int sig) {
    ExitReason reason = ExitReason::SignalInt;
    if (sig == SIGTERM)
      reason = ExitReason::SignalTerm;
    else if (sig == SIGQUIT)
      reason = ExitReason::SignalQuit;
    else if (sig == SIGHUP)
      reason = ExitReason::SignalHup;
    else if (sig == SIGSEGV)
      reason = ExitReason::SignalCrash;
    havel::exit(reason, 0);
  };
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGQUIT, &sa, nullptr);
  sigaction(SIGHUP, &sa, nullptr);
  sigaction(SIGSEGV, &sa, nullptr);
}

static int runBytecodeFiles(const havel::init::LaunchConfig &cfg,
                            const std::vector<std::string> &hvcFiles) {
  for (const auto &f : hvcFiles) {
    std::ifstream file(f, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
      error("Cannot open bytecode file: {}", f);
      return 2;
    }
    std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer(size);
    if (!file.read(reinterpret_cast<char *>(buffer.data()), size)) {
      error("Failed to read bytecode file: {}", f);
      return 2;
    }
    havel::compiler::ValueSerializer serializer;
    auto chunk = serializer.deserializeChunk(buffer);
    if (!chunk) {
      error("Failed to deserialize bytecode: {}", f);
      return 2;
    }
    havel::HostContext ctx;
    havel::compiler::VMConfig vmCfg = cfg.vmConfig;
    havel::compiler::VMConfig vmCfg2 = vmCfg;
    havel::compiler::VM tempVm(vmCfg2);
    ctx.vm = &tempVm;
    // Create a local BrightnessManager for non-self-hosted mode
    auto localBrightnessManager = std::make_shared<havel::BrightnessManager>();
    ctx.brightnessManager = localBrightnessManager.get();
    auto bridge = havel::createModules(ctx);
    auto *vm = static_cast<havel::compiler::VM *>(ctx.vm);
    const bool coreProfile = (cfg.profile == "core") || cfg.minimalMode;
#ifdef HAVEL_ENABLE_LLVM
    const bool wantJIT =
        cfg.useJIT || cfg.vmConfig.tiering_enabled ||
        (std::getenv("HAVEL_TIERING") && std::string(std::getenv("HAVEL_TIERING")) != "0");
    if (wantJIT && vm->getJITCompiler()) {
      auto *jit = static_cast<havel::compiler::BytecodeOrcJIT *>(vm->getJITCompiler());
      jit->setCompilationVM(vm);
      jit->setDebugMode(cfg.debugJIT);
      jit->setDumpIR(cfg.dumpIR);
      jit->setDumpAsmToFile(cfg.outputAsmToFile);
      jit->setShowWarnings(cfg.aotWarnings);
      vm->setHotFunctionCallback([jit](const havel::compiler::BytecodeFunction &func) {
        if (!jit->isCompiled(func.name))
          jit->compileFunction(func);
      });
      vm->setHotTraceCallback([jit](const havel::compiler::BytecodeFunction &func,
                                    uint32_t start_ip, uint64_t hot_count) {
        if (jit) {
          jit->compileTrace(func, start_ip, hot_count);
        }
      });
    }
#endif
    bridge->install(coreProfile ? havel::InstallProfile::Core : havel::InstallProfile::Full,
                    !coreProfile);
    if (coreProfile) {
      if (cfg.pureStdlib)
        havel::registerPureStdLib(*vm);
      else
        havel::registerCoreStdLib(*vm);
    }
    for (const auto &[name, fn] : bridge->options().host_functions)
      vm->registerHostFunction(name, fn);
    info("Loaded bytecode file: {} ({} function(s))", f, chunk->getFunctionCount());
    if (cfg.debugBytecode)
      info("Bytecode loaded successfully: {}", f);
    auto chunkPtr = std::make_shared<compiler::BytecodeChunk>(std::move(*chunk));
    vm->setMainChunkShared(chunkPtr);
    vm->setCurrentScriptDir(std::filesystem::path(f).parent_path().string());
    {
      std::vector<std::string> pargs;
      pargs.reserve(1 + cfg.scriptArgs.size());
      pargs.push_back(cfg.programName);
      pargs.insert(pargs.end(), cfg.scriptArgs.begin(), cfg.scriptArgs.end());
      vm->setProgramArgs(pargs);
    }
    if (!cfg.scriptArgs.empty()) {
      auto arrRef = vm->createHostArray();
      for (const auto &arg : cfg.scriptArgs) {
        auto strRef = vm->createRuntimeString(arg);
        vm->pushHostArrayValue(arrRef, havel::compiler::Value::makeStringId(strRef.id));
      }
      vm->setAppArgs(arrRef.id);
    }
    try {
      auto result = vm->execute(*chunkPtr, "__main__");
      (void)result;
    } catch (const std::exception &e) {
      error("Bytecode error in {}: {}", f, e.what());
      bridge->shutdown();
      return 1;
    } catch (...) {
      error("Unknown bytecode error in {}", f);
      bridge->shutdown();
      return 1;
    }
    bridge->shutdown();
  }
  return 0;
}

// ─── Strategy Classes ─────────────────────────────────────────────

class DaemonStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int argc, char *argv[]) override {
    auto result = loadScriptFiles(cfg.scriptFiles);
    if (!result)
      return 1;
    auto [combinedCode, combinedNames] = *result;

    // LINT-ONLY MODE
    if (cfg.lintOnly && !combinedCode.empty()) {
      info("Linting scripts: {}", combinedNames);
      return runLint(combinedCode, combinedNames.empty() ? "input" : combinedNames, cfg);
    }

    auto *backend = host::UIManager::instance().backend();
    if (!backend) {
      error("No UI backend available. Havel needs a UI backend (Qt6 or GTK4) "
            "for the system tray. Run 'havel --run <script>' for headless "
            "execution.");
      return 1;
    }
    host::UIBackend::ApplicationMetadata meta;
    meta.argc = &argc;
    meta.argv = argv;
    meta.applicationName = "havel";
    meta.applicationVersion = "1.0";
    meta.organizationName = "havel";
    meta.quitOnLastWindowClosed = false;
    backend->setApplicationMetadata(meta);

    while (true) {
      {
        std::vector<std::string> args;
        for (int i = 0; i < argc; ++i)
          args.emplace_back(argv[i]);

        havel::Havel havel_inst(cfg.isStartup, "", false, true, args);
        if (!havel_inst.isInitialized()) {
          error("Failed to initialize havel::Havel");
          return 1;
        }

        if (!combinedCode.empty()) {
          auto *bytecodeVM = havel_inst.getBytecodeVM();
          auto *modules = havel_inst.getModules();
          if (bytecodeVM && modules) {
            info("Executing combined scripts with bytecode VM: {}", combinedNames);
            havel::compiler::PipelineOptions options = modules->options();
            options.compile_unit_name = combinedNames;
            options.vm_override = bytecodeVM;
            options.debugBytecode = cfg.debugBytecode;
            options.traceExecution = cfg.traceExecution;
            options.optimizeBytecode = cfg.optimizeBytecode;
            auto *ee = havel_inst.getExecutionEngine();
            if (ee) {
              ee->setScriptReady(true);
              options.yield_callback = [ee]() { ee->processGoroutinesInline(); };
            }
            auto exec_t0 = havel::startup_now();
            try {
              havel::compiler::runBytecodePipeline(combinedCode, "__main__", options);
              havel::startup_timing_report("runBytecodePipeline", exec_t0);
              info("Execution completed successfully");
            } catch (const std::exception &e) {
              havel::startup_timing_report("runBytecodePipeline", exec_t0);
              int handled = dispatchScriptErrorHandler(bytecodeVM, e.what());
              if (handled >= 0)
                return handled;
              error("Execution error: {}", e.what());
            }
          }
        }

        info("Havel started successfully - running in system tray");
        // Capture the validated backend instead of re-fetching it: the
        // shutdown callback runs while the process tears down, and
        // UIManager::backend() can return null then (its backend_ is
        // destroyed without resetting initialized_, so the lazy re-create
        // never happens). quitEventLoopIfAlive also refuses to call
        // through a null pointer - quitEventLoop is pure virtual, so that
        // reached the pure-virtual thunk and aborted the process with
        // "pure virtual method called" instead of letting the script's
        // error exit cleanly.
        havel_inst.setShutdownCallback([backend](int code) {
          host::quitEventLoopIfAlive(backend, code);
        });

        if (auto *io = havel_inst.getIO()) {
          backend->setIdleCallback([io]() { io->PumpOnce(); });
        }

        int exitCode = backend->runEventLoop();
        if (exitCode != 42)
          return exitCode;
      }
      backend->resetPerRunState();
      info("Restart requested - relaunching application");
    }
  }
};

class ScriptStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int argc, char *argv[]) override {
    // Check for .hvc bytecode files
    std::vector<std::string> hvcFiles, hvFiles;
    for (const auto &f : cfg.scriptFiles) {
      if (f.size() >= 4 && f.substr(f.size() - 4) == ".hvc")
        hvcFiles.push_back(f);
      else
        hvFiles.push_back(f);
    }
    if (!hvcFiles.empty() && hvFiles.empty() && cfg.evalString.empty())
      return runBytecodeFiles(cfg, hvcFiles);

    auto result = loadScriptFiles(cfg.scriptFiles);
    if (!result)
      return 1;
    auto [combinedCode, combinedNames] = *result;
    appendEval(combinedCode, combinedNames, cfg.evalString, cfg.evalPrint);

    // Parse once to check for hotkey bindings and ui usage
    auto program = parseScript(combinedCode, cfg);
    bool hasHotkeys = program && programHasHotkeys(*program);
    bool needsUI = program && programUsesUIBackend(*program);

    if (needsUI) {
      // Full mode with UI backend
      if (debugging::debug_io)
        debug("UI usage detected - using full execution mode");

      auto *backend = host::UIManager::instance().backend();
      if (!backend) {
        error("No UI backend available to run hotkey scripts. Install a UI "
              "backend (Qt6 or GTK4) or run 'havel --run <script>' for "
              "headless execution (hotkeys will not register).");
        return 1;
      }
      host::UIBackend::ApplicationMetadata meta;
      meta.applicationName = "havel";
      meta.applicationVersion = "1.0";
      meta.organizationName = "havel";
      meta.quitOnLastWindowClosed = true;
      backend->setApplicationMetadata(meta);

      std::vector<std::string> args;
      for (int i = 0; i < argc; ++i)
        args.emplace_back(argv[i]);

      havel::Havel havel_inst(false, combinedNames, false, true, args);
      if (!havel_inst.isInitialized()) {
        error("Failed to initialize havel::Havel");
        return 1;
      }

      auto *bytecodeVM = havel_inst.getBytecodeVM();
      auto *modules = havel_inst.getModules();
      if (!bytecodeVM || !modules) {
        error("Bytecode VM not available");
        return 1;
      }

      auto *hkManager = havel_inst.getHotkeyManagerPtr();
      auto hostAPI = createHostAPI(havel_inst);
      havel::initializeServiceRegistry(hostAPI, cfg.serviceIncludes, cfg.serviceExcludes,
                                       cfg.headlessMode);
      hostAPI->SetVM(bytecodeVM);
      bytecodeVM->setTimerCheckFunction([modules]() { modules->checkTimers(); });

      auto *ee = havel_inst.getExecutionEngine();
      if (ee)
        ee->setScriptReady(true);

      try {
        havel::compiler::PipelineOptions options = modules->options();
        options.compile_unit_name = combinedNames;
        options.vm_override = bytecodeVM;
        options.debugBytecode = cfg.debugBytecode;
        options.traceExecution = cfg.traceExecution;
        options.optimizeBytecode = cfg.optimizeBytecode;
        if (ee) {
          // Pump goroutine scheduler from the main fiber yield hook so a
          // goroutine spawned by a hotkey script runs while main blocks in
          // a long sleep inside the chunked-sleep bytecode path.
          options.yield_callback = [ee]() { ee->processGoroutinesInline(); };
        }
        auto exec_t0 = havel::startup_now();
        havel::compiler::runBytecodePipeline(combinedCode, "__main__", options);
        havel::startup_timing_report("runBytecodePipeline", exec_t0);
      } catch (const std::exception &e) {
        int handled = dispatchScriptErrorHandler(bytecodeVM, e.what());
        if (handled >= 0)
          return handled;
        error("Execution error: {}", e.what());
        return 1;
      }

      // Capture the validated backend instead of re-fetching it: the
      // shutdown callback runs while the process tears down, and
      // UIManager::backend() can return null then (its backend_ is
      // destroyed without resetting initialized_, so the lazy re-create
      // never happens). quitEventLoopIfAlive also refuses to call
      // through a null pointer - quitEventLoop is pure virtual, so that
      // reached the pure-virtual thunk and aborted the process with
      // "pure virtual method called" instead of letting the script's
      // error exit cleanly.
      havel_inst.setShutdownCallback([backend](int code) {
        host::quitEventLoopIfAlive(backend, code);
      });

      if (auto *io = havel_inst.getIO()) {
        backend->setIdleCallback([io]() { io->PumpOnce(); });
      }

      if (!hkManager || hkManager->getHotkeyList().empty()) {
        info("No hotkeys registered - running event loop for goroutines");
      } else {
        info("Scripts loaded. Hotkeys registered. Press Ctrl+C to exit.");
      }

      // If the script requested exit during the pipeline (e.g. a hotkey or
      // goroutine ran exit() while main was executing), do not enter the UI
      // event loop. havel::exit() must NOT be called from the event thread
      // (it destroys the VM and calls std::exit() while the main thread is
      // still alive). Instead return the requested code so the Havel
      // instance destructor runs cleanup() on this thread.
      if (bytecodeVM && bytecodeVM->exitRequested()) {
        return bytecodeVM->exit_code_.load();
      }
      return backend->runEventLoop();
    }

    // Headless mode / hotkey-only (no UI usage)
    if (debugging::debug_io)
      debug(hasHotkeys ? "ScriptStrategy: hotkeys without ui usage - "
                         "engine loop, no UI backend"
                       : "ScriptStrategy: going headless (no hotkeys in AST)");
    try {
      havel::HavelEngine engine(makeEngineConfig(cfg));
      engine.initializeMinimal();
      auto exec_t0 = havel::startup_now();
      try {
        engine.execute(combinedCode, "__main__", combinedNames);
      } catch (const std::exception &e) {
        // The engine owns the VM that holds __on_error_handler, and it is
        // only alive here - the outer catch runs after unwinding destroyed
        // it. Dispatch the script-level handler; when none ran, rethrow so
        // the outer catch logs and returns 1.
        int handled = dispatchScriptErrorHandler(engine.vm(), e.what());
        if (handled >= 0)
          return handled;
        throw;
      }
      havel::startup_timing_report("engine.execute", exec_t0);

      if (engine.vm()->exitRequested()) {
        int exitCode = engine.vm()->exitCode();
        engine.shutdown();
        return exitCode;
      }

      // Hotkey-only: keep the process alive without any UI backend. Input
      // and timers run on the EventListener thread; this loop drives
      // goroutines and exit, replacing the QApplication event loop that
      // hotkey scripts were previously (and unnecessarily) routed through.
      if (hasHotkeys) {
        info("Scripts loaded. Hotkeys registered. Press Ctrl+C to exit.");
        while (!engine.vm()->exitRequested()) {
          engine.tickGoroutines();
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        int exitCode = engine.vm()->exitCode();
        engine.shutdown();
        return exitCode;
      }

      engine.shutdown();
      return 0;
    } catch (const std::exception &e) {
      error("Execution error: {}", e.what());
      return 1;
    }
  }
};

class ScriptOnlyStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int argc, char *argv[]) override {
    std::vector<std::string> hvcFiles, hvFiles;
    for (const auto &f : cfg.scriptFiles) {
      if (f.size() >= 4 && f.substr(f.size() - 4) == ".hvc")
        hvcFiles.push_back(f);
      else
        hvFiles.push_back(f);
    }
    if (!hvcFiles.empty() && hvFiles.empty())
      return runBytecodeFiles(cfg, hvcFiles);

    auto result = loadScriptFiles(cfg.scriptFiles);
    if (!result)
      return 1;
    auto [combinedCode, combinedNames] = *result;
    appendEval(combinedCode, combinedNames, cfg.evalString, cfg.evalPrint);
    readFromStdIn(combinedCode, combinedNames);

    havel::parser::Parser parser{
        {.lexer = cfg.debugLexer, .parser = cfg.debugParser, .ast = cfg.debugAst}};
    std::unique_ptr<havel::ast::Program> program;
    try {
      program = parser.produceAST(combinedCode);
    } catch (const std::exception &) {
    }

    if (parser.hasErrors() || !program) {
      for (const auto &err : parser.getErrors())
        std::cerr << "Parse error: " << err.message << " at line " << err.line << " col "
                  << err.column << std::endl;
      error("Failed to parse script");
      return 1;
    }

    if (programHasHotkeys(*program)) {
      if (debugging::debug_io)
        debug("Hotkey bindings detected - starting full IO/event loop");
      LaunchConfig fullCfg = cfg;
      fullCfg.mode = LaunchConfig::Mode::SCRIPT;
      return ScriptStrategy().execute(fullCfg, argc, argv);
    }

    if (cfg.lintOnly) {
      std::string primary = combinedNames.empty() ? "input" : combinedNames;
      return runLint(combinedCode, primary, cfg);
    }

    if (debugging::debug_io)
      debug("Running Havel scripts (pure mode): {}", combinedNames);

    installMinimalSignalHandlers();

    bool autoExit = Configs::Get().Get<bool>("Debug.AutoExit", false);
    if (autoExit) {
      int delay = Configs::Get().Get<int>("Debug.AutoExitDelay", 15);
      std::thread([delay]() {
        std::this_thread::sleep_for(std::chrono::seconds(delay));
        if (!Configs::Get().Get<bool>("Debug.AutoExit", false))
          return;
        if (debugging::debug_io)
          debug("AutoExit enabled - exiting after {} seconds", delay);
        havel::exit(ExitReason::Normal, 0);
      }).detach();
    }

    try {
      havel::HavelEngine engine(makeEngineConfig(cfg));
      auto t0 = std::chrono::high_resolution_clock::now();
      engine.initializeMinimal();

      if (!cfg.scriptArgs.empty()) {
        auto &vm = *engine.vm();
        auto arrRef = vm.createHostArray();
        for (const auto &arg : cfg.scriptArgs) {
          auto strRef = vm.createRuntimeString(arg);
          vm.pushHostArrayValue(arrRef, havel::compiler::Value::makeStringId(strRef.id));
        }
        vm.setAppArgs(arrRef.id);
      }
      {
        std::vector<std::string> pargs;
        pargs.reserve(1 + cfg.scriptArgs.size());
        pargs.push_back(cfg.programName);
        pargs.insert(pargs.end(), cfg.scriptArgs.begin(), cfg.scriptArgs.end());
        engine.vm()->setProgramArgs(pargs);
      }

      auto t1 = std::chrono::high_resolution_clock::now();
      auto exec_t0 = havel::startup_now();
      try {
        engine.execute(combinedCode, "__main__", combinedNames);
      } catch (const std::exception &e) {
        // Same contract as the other strategies: the script-level on_error
        // handler runs while the engine (and its VM globals) is still alive;
        // when none ran, the outer catch reports and returns 1.
        int handled = dispatchScriptErrorHandler(engine.vm(), e.what());
        if (handled >= 0)
          return handled;
        throw;
      }
      havel::startup_timing_report("engine.execute", exec_t0);
      auto t2 = std::chrono::high_resolution_clock::now();
      bool wantedExit = engine.vm()->exitRequested();
      int exitCode = engine.vm()->exitCode();
      engine.shutdown();
      auto t3 = std::chrono::high_resolution_clock::now();

      if (cfg.debugMode) {
        double init_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        double exec_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        double shut_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();
        double total_ms = std::chrono::duration<double, std::milli>(t3 - t0).count();
        info("benchmark: init={:.1f}ms exec={:.1f}ms shutdown={:.1f}ms "
             "total={:.1f}ms",
             init_ms, exec_ms, shut_ms, total_ms);
      }
      if (wantedExit)
        return exitCode;
      return 0;
    } catch (const std::exception &e) {
      error("Bytecode error: {}", e.what());
      return 1;
    }
  }
};

// Helper for all REPL strategies
static int setupFullReplCommon(const havel::init::LaunchConfig &cfg) {
  auto *replBackend = host::UIManager::instance().backend();
  if (!replBackend) {
    error("No UI backend available. Use --minimal or --run for REPL without UI.");
    return -1;
  }
  host::UIBackend::ApplicationMetadata meta;
  meta.applicationName = "havel";
  meta.organizationName = "havel";
  meta.quitOnLastWindowClosed = false;
  replBackend->setApplicationMetadata(meta);
  return 0;
}

static int runMinimalReplLoop(havel::HavelEngine &engine, const havel::init::LaunchConfig &cfg) {
  havel::repl::REPL repl(makeREPLConfig(cfg));
  repl.attach(engine.vm(), engine.modules(), collectKnownGlobals(engine.vm()));
  repl.setPumpCallback([&engine]() { engine.tickGoroutines(); });
  return repl.run();
}

static int runFullReplLoop(const havel::init::LaunchConfig &cfg, havel::Havel &havel_inst) {
  auto *bytecodeVM = havel_inst.getBytecodeVM();
  auto *modules = havel_inst.getModules();
  if (!bytecodeVM || !modules)
    return 1;

  havel::repl::REPL repl(makeREPLConfig(cfg));
  auto hostAPI = createHostAPI(havel_inst);
  havel::initializeServiceRegistry(hostAPI, cfg.serviceIncludes, cfg.serviceExcludes,
                                   cfg.headlessMode);
  hostAPI->SetVM(bytecodeVM);
  repl.attach(bytecodeVM, havel_inst.getModules(), collectKnownGlobals(bytecodeVM));

  auto *io = havel_inst.getIOPtr();
  auto *hkManager = havel_inst.getHotkeyManagerPtr();
  auto *sched = bytecodeVM ? bytecodeVM->getScheduler() : nullptr;
  if (io || sched) {
    // Pump both halves every loop tick (50ms):
    //  - io->PumpOnce(): EventListener/hotkey key events
    //  - tickScheduler(): run woken hotkey/event goroutines
    // The old pump only did PumpOnce, so a hotkey press marked its fiber
    // runnable and nothing ever executed it - hotkeys silently did nothing
    // for the whole REPL session (the reported failure). Minimal mode
    // already pumps goroutines via HavelEngine::tickGoroutines; this is
    // the full-mode equivalent, guarded by the same idle probe.
    repl.setPumpCallback([io, bytecodeVM, sched]() {
      if (io)
        io->PumpOnce();
      if (bytecodeVM && sched && sched->hasPendingWork()) {
        bytecodeVM->tickScheduler();
      }
    });
  }
  if (io) {
    repl.setUngrabCallback([io, hkManager]() {
      if (hkManager)
        hkManager->suspendGrabs();
      else
        io->UngrabAll();
    });
    repl.setResumeGrabsCallback([hkManager]() {
      if (hkManager)
        hkManager->resumeGrabs();
    });
  }
  return repl.run();
}

class ScriptAndReplStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int argc, char *argv[]) override {
    try {
      auto result = loadScriptFiles(cfg.scriptFiles);
      if (!result)
        return 1;
      auto [combinedCode, combinedNames] = *result;

      if (cfg.minimalMode) {
        if (cfg.scriptFiles.empty()) {
          error("No script file provided");
          return 1;
        }
        info("Running scripts and starting REPL in minimal mode...");
        havel::HavelEngine engine(makeEngineConfig(cfg));
        // execute() must return so runMinimalReplLoop can take over
        // pumping; the default HotkeyWait keep-alive would wedge here
        // forever right after a hotkey-registering script.
        engine.setKeepAliveForHotkeyWakes(false);
        engine.initializeMinimal();
        info("Executing script code...");
        try {
          engine.execute(combinedCode, "__main__",
                         combinedNames.empty() ? "script" : combinedNames);
        } catch (const std::exception &e) {
          error("Script execution failed: {}", e.what());
          return 1;
        }
        return runMinimalReplLoop(engine, cfg);
      }

      info("Running scripts and starting REPL with full features...");
      if (setupFullReplCommon(cfg) != 0)
        return 1;

      std::vector<std::string> args;
      havel::Havel havel_inst(false, combinedNames, true, true, args);
      if (!havel_inst.isInitialized())
        return 1;

      auto *bytecodeVM = havel_inst.getBytecodeVM();
      auto *modules = havel_inst.getModules();
      if (!bytecodeVM || !modules)
        return 1;

      bytecodeVM->setTimerCheckFunction([modules]() { modules->checkTimers(); });

      auto *ee = havel_inst.getExecutionEngine();
      if (ee)
        ee->setScriptReady(true);

      try {
        havel::compiler::PipelineOptions options = modules->options();
        options.compile_unit_name = combinedNames;
        options.vm_override = bytecodeVM;
        options.debugBytecode = cfg.debugBytecode;
        options.traceExecution = cfg.traceExecution;
        options.optimizeBytecode = cfg.optimizeBytecode;
        if (ee)
          options.yield_callback = [ee]() { ee->processGoroutinesInline(); };
        havel::compiler::runBytecodePipeline(combinedCode, "__main__", options);
      } catch (const std::exception &e) {
        error("Script execution error: {}", e.what());
        return 1;
      }

      auto *hkManager = havel_inst.getHotkeyManagerPtr();
      if (hkManager)
        hkManager->printHotkeys();
      info("Script loaded. Hotkeys registered. Enter REPL...");

      return runFullReplLoop(cfg, havel_inst);

    } catch (const std::exception &e) {
      error("Script+REPL error: {}", e.what());
      return 1;
    }
  }
};

class ReplStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int, char *[]) override {
    try {
      if (cfg.minimalMode) {
        info("Starting Havel REPL in minimal mode (no IO/hotkeys)...");
        auto result = loadScriptFiles(cfg.scriptFiles);
        if (!result)
          return 1;
        auto [combinedCode, combinedNames] = *result;

        havel::HavelEngine engine(makeEngineConfig(cfg));
        // REPL takes over pumping after execute() returns (see
        // ScriptAndReplStrategy's minimal branch).
        engine.setKeepAliveForHotkeyWakes(false);
        engine.initializeMinimal();

        if (!combinedCode.empty()) {
          info("Executing script code...");
          try {
            engine.execute(combinedCode, "__main__",
                           combinedNames.empty() ? "script" : combinedNames);
          } catch (const std::exception &e) {
            error("Script execution failed: {}", e.what());
            return 1;
          }
        }

        return runMinimalReplLoop(engine, cfg);
      }

      info("Starting Havel REPL with full features (hotkeys, GUI)...");
      havel::debug("Running in REPL mode (full):");
      havel::debug(" - GUI: enabled");
      havel::debug(" - IO/Hotkeys: enabled");

      if (setupFullReplCommon(cfg) != 0)
        return 1;

      std::vector<std::string> args;
      havel::Havel havel_inst(false, "", true, true, args);
      if (!havel_inst.isInitialized()) {
        error("Failed to initialize havel::Havel");
        return 1;
      }

      return runFullReplLoop(cfg, havel_inst);

    } catch (const std::exception &e) {
      error("REPL error: {}", e.what());
      return 1;
    }
  }
};

class SelfHostedStrategy : public RunStrategy {
public:
  // DEPRECATED: the self-hosted engine path is retired. The C++ pipeline in
  // src/havel-lang/ (Lexer.cpp -> Parser.cpp -> ByteCompiler.cpp) is
  // authoritative, and modules/lang/ is reference-only and not installed.
  // Reached only through the explicit --self-hosted flag. Do not extend this
  // path, and do not chase parse failures in modules/lang/ source: those files
  // use constructs the C++ parser does not accept and are not built.
  int execute(const havel::init::LaunchConfig &cfg_in, int argc, char *argv[]) override {
    // Mutable copy: the precompiled handoff replaces scriptFiles with .hvc paths.
    havel::init::LaunchConfig cfg = cfg_in;
    info("Engine: self-hosted (Havel)");

    char selfBuf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", selfBuf, sizeof(selfBuf) - 1);
    std::string binDir;
    if (len > 0) {
      selfBuf[len] = '\0';
      binDir = std::filesystem::path(selfBuf).parent_path().string();
    }

    std::vector<std::string> searchPaths = {
        binDir + "/../modules/lang/launcher.hv",
        binDir + "/../../modules/lang/launcher.hv",
        "modules/lang/launcher.hv",
        "../modules/lang/launcher.hv",
        "../../modules/lang/launcher.hv",
    };

    std::string launcherPath;
    for (const auto &candidate : searchPaths) {
      std::error_code ec;
      if (std::filesystem::exists(candidate, ec) && !ec) {
        launcherPath = candidate;
        break;
      }
    }
    if (launcherPath.empty()) {
      error("Cannot find modules/lang/launcher.hv");
      return 1;
    }

    std::error_code ec;
    auto absPath = std::filesystem::canonical(launcherPath, ec);
    if (!ec)
      launcherPath = absPath.string();

    // Load user script files to check for hotkeys (like ScriptStrategy does)
    std::vector<std::string> scriptContents;
    scriptContents.reserve(cfg.scriptFiles.size());
    std::string combinedNames;
    for (const auto &f : cfg.scriptFiles) {
      std::string content = readScriptFile(f);
      if (content.empty()) {
        error("Failed to read script file: {}", f);
        return 1;
      }
      scriptContents.push_back(std::move(content));
      if (!combinedNames.empty())
        combinedNames += " + ";
      combinedNames += f;
    }
    // A single file is compiled VERBATIM - see ScriptSourceJoin.hpp.
    std::string combinedCode = joinScriptContents(scriptContents);
    if (!cfg.evalString.empty()) {
      // -e/--eval-print wraps the expression so its value is printed (same
      // contract as appendEval on the other strategies).
      combinedCode += cfg.evalPrint ? ("print(" + cfg.evalString + ")\n")
                                    : (cfg.evalString + "\n");
      if (!combinedNames.empty())
        combinedNames += " + ";
      combinedNames += "<eval>";
    }

    // Parse user scripts to check for hotkeys
    auto program = parseScript(combinedCode, cfg);

    // Precompiled fast path (self-hosted split ticket, Milestone A):
    // compile user scripts via the NATIVE pipeline (C++ parser + ByteCompiler)
    // to .hvc bytecode BEFORE handing off to the self-hosted launcher, so the
    // launcher spawns precompiled bytecode instead of re-parsing source with
    // the interpreted Havel Pratt parser (~0.2-0.3 s/line - measured 225 s on
    // a 2200-line script). The launcher still runs on the VM; it just receives
    // .hvc paths instead of raw source.
    // Precompiled fast path (self-hosted split ticket, Milestone A):
    // user scripts are compiled via the NATIVE pipeline into .hvc bytecode
    // and the launcher receives .hvc paths instead of raw source. The
    // precompile itself runs after engine init (needs the host-function
    // registry from modules->options() so `print` etc resolve).
    std::vector<std::string> compiledScriptPaths;
    bool allPrecompiled = true;
    std::string precompiledScriptDir;
    for (const auto &f : cfg.scriptFiles) {
      bool isHvc = f.size() >= 4 && f.compare(f.size() - 4, 4, ".hvc") == 0;
      if (isHvc) {
        compiledScriptPaths.push_back(f);
        continue;
      }
      allPrecompiled = false;
    }
    if (!allPrecompiled && !cfg.scriptFiles.empty()) {
      std::error_code dirEc0;
      namespace fs = std::filesystem;
      fs::path origSrcDir = fs::path(cfg.scriptFiles.front()).parent_path();
      if (!dirEc0 && !origSrcDir.empty()) {
        auto canonOrig = std::filesystem::canonical(origSrcDir, dirEc0);
        precompiledScriptDir = dirEc0 ? origSrcDir.string() : canonOrig.string();
      }
    }
    auto precompileScripts = [&](const havel::compiler::PipelineOptions &baseOptions,
                                 havel::compiler::VM *vmOverride) -> int {
      namespace fs = std::filesystem;
      auto compile_t0 = havel::startup_now();
      // The CompilationService boundary (self-hosted split ticket, Milestone C):
      // the backend is replaceable; NativeCompiler fronts the C++ pipeline.
      havel::compiler::NativeCompiler backend;
      for (const auto &f : cfg.scriptFiles) {
        std::string content = readScriptFile(f);
        if (content.empty()) {
          error("Failed to read script file: {}", f);
          return 1;
        }
        havel::compiler::PipelineOptions options = baseOptions;
        options.compile_unit_name = f;
        options.vm_override = vmOverride;
        auto unit = backend.compileSource(content, "__main__", options);
        if (!unit.chunk) {
          error("Native precompile failed for {}", f);
          return 1;
        }
        if (unit.fromCache) {
          info("precompile: {} served from .hvc incremental cache", f);
        }
        havel::compiler::ValueSerializer serializer;
        std::error_code ec;
        std::string canonical = fs::canonical(f, ec).string();
        if (ec)
          canonical = f;
        // Same key derivation as the loader and the cache writer, so the
        // entry this writes is the entry the loader looks up.
        std::string cacheName = havel::ModuleLoader::cacheFileNameForContent(canonical);
        std::string cacheDir = havel::Env::cache() + "/havel";
        fs::create_directories(cacheDir, ec);
        auto bytes = serializer.serializeChunk(
            *unit.chunk, canonical,
            havel::compiler::computePipelineFingerprint(havel::ModuleLoader::getDefaultCacheDir()),
            options.strictSemantics, options.optimizeBytecode, content);
        std::ofstream out(cacheDir + "/" + cacheName + ".hvc", std::ios::binary);
        if (!out.is_open()) {
          error("Cannot write precompiled chunk for {}", f);
          return 1;
        }
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        out.close();
        compiledScriptPaths.push_back(cacheDir + "/" + cacheName + ".hvc");
      }
      havel::startup_timing_report("selfhosted: native precompile", compile_t0);
      cfg.scriptFiles = compiledScriptPaths;
      return 0;
    };
    std::string launcherCode = readScriptFile(launcherPath);
    if (launcherCode.empty()) {
      error("Cannot read launcher.hv at {}", launcherPath);
      return 1;
    }

    std::vector<std::string> appArgList;

    // Mode flag
    switch (cfg.launchMode) {
    case LaunchConfig::Mode::REPL:
      appArgList.push_back("--repl");
      break;
    case LaunchConfig::Mode::SCRIPT_AND_REPL:
      appArgList.push_back("--repl");
      break;
    case LaunchConfig::Mode::SCRIPT:
      appArgList.push_back("--run");
      break;
    case LaunchConfig::Mode::TEST:
      appArgList.push_back("--test");
      appArgList.push_back(cfg.testDir);
      appArgList.push_back(std::to_string(cfg.testTimeout));
      break;
    default:
      // SCRIPT_ONLY: pass script files directly
      break;
    }

    // Debug flags
    if (cfg.debugBytecode)
      appArgList.push_back("--debug-bytecode");
    if (cfg.debugLexer)
      appArgList.push_back("--debug-lexer");
    if (cfg.debugParser)
      appArgList.push_back("--debug-parser");
    if (cfg.debugAst)
      appArgList.push_back("--debug-ast");
    if (cfg.stopOnError)
      appArgList.push_back("--error");
    if (cfg.headlessMode)
      appArgList.push_back("--headless");

    // Eval string
    if (cfg.lintOnly)
      appArgList.push_back("--lint");
    if (!cfg.evalString.empty()) {
      appArgList.push_back(cfg.evalPrint ? "--eval-print" : "--eval");
      appArgList.push_back(cfg.evalString);
    }

    // Script args (after --)
    if (!cfg.scriptArgs.empty()) {
      appArgList.push_back("--");
      for (const auto &a : cfg.scriptArgs)
        appArgList.push_back(a);
    }

    installMinimalSignalHandlers();

    // UI backend (QApplication + fontconfig) only when the script really
    // uses ui/qt. Hotkey-only scripts run on the plain engine with a
    // keep-alive loop: the EventListener thread drives input and timers,
    // the loop drives goroutines and exit.
    bool needsUI = program && programUsesUIBackend(*program);
    if (needsUI && !cfg.headlessMode) {
      return executeWithUIBackend(cfg, argc, argv, launcherCode, launcherPath, appArgList,
                                  combinedNames);
    }
    bool hasHotkeys = program && programHasHotkeys(*program);

    // Headless / no hotkeys: run via engine.execute (which calls processGoroutines)
    try {
      havel::HavelEngine engine(makeEngineConfig(cfg));
      engine.initializeMinimal();

      auto &vm = *engine.vm();

      // Precompile user scripts natively NOW (needs modules->options() with
      // the host-function registry so `print` etc resolve during compile).
      // Swaps cfg.scriptFiles to .hvc cache paths, so the launcher spawns
      // precompiled bytecode instead of re-parsing source.
      if (!allPrecompiled && !cfg.scriptFiles.empty()) {
        auto *modules = engine.modules();
        if (modules) {
          int rc = precompileScripts(modules->options(), &vm);
          if (rc != 0)
            return rc;
        }
        // Script files are now .hvc paths; append them + the original
        // source dir for module resolution.
        for (const auto &f : cfg.scriptFiles)
          appArgList.push_back(f);
        if (!precompiledScriptDir.empty()) {
          appArgList.push_back("--script-dir");
          appArgList.push_back(precompiledScriptDir);
        }
      }
#ifdef HAVEL_ENABLE_LLVM
      // The precompiled-bytecode path (runBytecodeFiles) configures the ORC
      // JIT's debug knobs; the self-hosted path never did, so -djt/-S had no
      // effect on tiering compiles done through the TieredBackend. Apply
      // the same flags here, through the backend boundary.
      if (auto *jit = vm.getJITCompiler()) {
        jit->setDebugMode(cfg.debugJIT);
        jit->setDumpIR(cfg.dumpIR);
        jit->setDumpAsmToFile(cfg.outputAsmToFile);
        jit->setShowWarnings(cfg.aotWarnings);
      }
#endif
      auto arrRef = vm.createHostArray();
      for (const auto &arg : appArgList) {
        auto strRef = vm.createRuntimeString(arg);
        vm.pushHostArrayValue(arrRef, havel::compiler::Value::makeStringId(strRef.id));
      }
      vm.setAppArgs(arrRef.id);

      auto exec_t0 = havel::startup_now();
      engine.execute(launcherCode, "__main__", launcherPath);
      havel::startup_timing_report("engine.execute", exec_t0);

      if (engine.vm()->exitRequested()) {
        int exitCode = engine.vm()->exitCode();
        engine.shutdown();
        return exitCode;
      }

      // Hotkey-only scripts: the launcher returned with hotkeys registered
      // but the process must stay alive until exit()/Ctrl+C. No UI backend
      // is involved; the EventListener thread drives input + timers, this
      // loop drives goroutines and exit (same contract the Qt path's idle
      // callback provided, minus QApplication + fontconfig).
      if (hasHotkeys) {
        info("Scripts loaded. Hotkeys registered. Press Ctrl+C to exit.");
        while (!engine.vm()->exitRequested()) {
          engine.tickGoroutines();
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        int exitCode = engine.vm()->exitCode();
        engine.shutdown();
        return exitCode;
      }

      engine.shutdown();
      return 0;
    } catch (const std::exception &e) {
      error("Self-hosted error: {}", e.what());
      return 1;
    }
  }

private:
  int executeWithUIBackend(const havel::init::LaunchConfig &cfg, int argc, char *argv[],
                           const std::string &launcherCode, const std::string &launcherPath,
                           const std::vector<std::string> &appArgList,
                           const std::string &combinedNames) {
    auto *backend = host::UIManager::instance().backend();
    if (!backend) {
      error("No UI backend available to run hotkey scripts. Install a UI "
            "backend (Qt6 or GTK4) or run with --headless for "
            "headless execution (hotkeys will not register).");
      return 1;
    }
    host::UIBackend::ApplicationMetadata meta;
    meta.argc = &argc;
    meta.argv = argv;
    meta.applicationName = "havel";
    meta.applicationVersion = "1.0";
    meta.organizationName = "havel";
    meta.quitOnLastWindowClosed = true;
    backend->setApplicationMetadata(meta);

    try {
      havel::HavelEngine engine(makeEngineConfig(cfg));
      engine.initializeMinimal();

      auto &vm = *engine.vm();
#ifdef HAVEL_ENABLE_LLVM
      // The precompiled-bytecode path (runBytecodeFiles) configures the ORC
      // JIT's debug knobs; the self-hosted path never did, so -djt/-S had no
      // effect on tiering compiles done through the TieredBackend. Apply
      // the same flags here, through the backend boundary.
      if (auto *jit = vm.getJITCompiler()) {
        jit->setDebugMode(cfg.debugJIT);
        jit->setDumpIR(cfg.dumpIR);
        jit->setDumpAsmToFile(cfg.outputAsmToFile);
        jit->setShowWarnings(cfg.aotWarnings);
      }
#endif
      auto arrRef = vm.createHostArray();
      for (const auto &arg : appArgList) {
        auto strRef = vm.createRuntimeString(arg);
        vm.pushHostArrayValue(arrRef, havel::compiler::Value::makeStringId(strRef.id));
      }
      vm.setAppArgs(arrRef.id);

      // Compile and run launcher synchronously - it spawns user script goroutines
      auto exec_t0 = havel::startup_now();
      engine.compileAndRunMainSync(launcherCode, "__main__", launcherPath);
      havel::startup_timing_report("engine.compileAndRunMainSync", exec_t0);

      // If script requested exit during launcher execution, don't enter event loop
      if (engine.vm()->exitRequested()) {
        return engine.vm()->exitCode();
      }

      // Set up idle callback to drive goroutine scheduler and check for exit
      backend->setIdleCallback([&engine, backend]() {
        engine.tickGoroutines();
        if (engine.vm()->exitRequested()) {
          backend->quitEventLoop(engine.vm()->exitCode());
        }
      });

      info("Scripts loaded. Hotkeys registered. Press Ctrl+C to exit.");
      return backend->runEventLoop();
    } catch (const std::exception &e) {
      error("Self-hosted UI error: {}", e.what());
      return 1;
    }
  }
};

class TestStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &cfg, int, char *[]) override {
    if (cfg.testDir.empty()) {
      error("No test directory specified. Usage: havel --test <directory>");
      return 1;
    }

    std::vector<std::string> testFiles;
    try {
      for (const auto &entry : std::filesystem::directory_iterator(cfg.testDir)) {
        if (entry.is_regular_file()) {
          std::string path = entry.path().string();
          if (path.size() >= 3 && path.substr(path.size() - 3) == ".hv")
            testFiles.push_back(path);
        }
      }
    } catch (const std::exception &e) {
      error("Failed to read test directory '{}': {}", cfg.testDir, e.what());
      return 1;
    }

    if (testFiles.empty()) {
      error("No .hv files found in '{}'", cfg.testDir);
      return 1;
    }

    std::sort(testFiles.begin(), testFiles.end());

    std::string selfPath = "/proc/self/exe";
    char selfBuf[PATH_MAX];
    ssize_t len = readlink(selfPath.c_str(), selfBuf, sizeof(selfBuf) - 1);
    if (len == -1)
      selfPath = "havel";
    else {
      selfBuf[len] = '\0';
      selfPath = std::string(selfBuf);
    }

    int passed = 0, failed = 0, total = static_cast<int>(testFiles.size());
    info("Running {} tests from '{}'", total, cfg.testDir);

    for (const auto &testFile : testFiles) {
      std::string testName = testFile.substr(testFile.find_last_of('/') + 1);
      std::string cmd = std::format("timeout {} {} --run {}", cfg.testTimeout, selfPath, testFile);
      FILE *pipe = popen(cmd.c_str(), "r");
      if (!pipe) {
        error("  FAIL {} - failed to run", testName);
        failed++;
        continue;
      }
      std::string output;
      char buf[256];
      while (fgets(buf, sizeof(buf), pipe))
        output += buf;
      int status = pclose(pipe);
      int exitCode = WEXITSTATUS(status);

      if (exitCode == 0) {
        info("  PASS {}", testName);
        passed++;
      } else {
        std::string errLine;
        std::istringstream iss(output);
        std::string line;
        while (std::getline(iss, line)) {
          if (line.find("[ERROR]") != std::string::npos ||
              line.find("Error:") != std::string::npos) {
            errLine = line;
            errLine.erase(std::remove(errLine.begin(), errLine.end(), '\r'), errLine.end());
            break;
          }
        }
        if (exitCode == 124)
          error("  FAIL {} - timeout ({}s)", testName, cfg.testTimeout);
        else if (!errLine.empty()) {
          size_t pos = errLine.find("[ERROR]");
          if (pos != std::string::npos)
            errLine = errLine.substr(pos + 7);
          else {
            pos = errLine.find("Error:");
            if (pos != std::string::npos)
              errLine = errLine.substr(pos + 6);
          }
          while (!errLine.empty() && errLine[0] == ' ')
            errLine.erase(0, 1);
          error("  FAIL {} - {}", testName, errLine);
        } else
          error("  FAIL {} - exit code {}", testName, exitCode);
        failed++;
      }
    }

    std::cout << "\n";
    info("Test Results:");
    info("  Total:  {}", total);
    info("  Passed: {}", passed);
    info("  Failed: {}", failed);
    return failed > 0 ? 1 : 0;
  }
};

class CliStrategy : public RunStrategy {
public:
  int execute(const havel::init::LaunchConfig &, int, char *[]) override {
    error("CLI not available - interpreter removed");
    return 1;
  }
};

int HavelLauncher::run(int argc, char *argv[]) {
  try {
    LaunchConfig cfg = parseArgs(argc, argv);

    // Apply self-hosted config from main() (only if not --no-self-hosted)
    if (!cfg.noSelfHosted && !self_hosted_modules_path_config_.empty()) {
      cfg.vmConfig.self_hosted_modules_path = self_hosted_modules_path_config_;
    }

    if (cfg.target == LaunchConfig::Target::INTERPRET) {
      cfg.useJIT = false;
    } else if (cfg.target == LaunchConfig::Target::JIT) {
      cfg.useJIT = true;
    }

    Configs::Get().Set("Compiler.JIT", cfg.useJIT ? "true" : "false");
    Configs::Get().Set("Compiler.DebugJIT", cfg.debugJIT ? "true" : "false");
    Configs::Get().Set("Compiler.DumpIR", cfg.dumpIR ? "true" : "false");
    Configs::Get().Set("Compiler.OutputAsm", cfg.outputAsmToFile ? "true" : "false");
    Configs::Get().Set("Compiler.JITWarnings", cfg.aotWarnings ? "true" : "false");
#ifdef HAVEL_ENABLE_LLVM
    Configs::Get().Set("Compiler.JITTargetOS", normalizeTargetOS(cfg.targetOS));
#else
    Configs::Get().Set("Compiler.JITTargetOS", cfg.targetOS);
#endif

    // Mirror the debug flags into the config store.
    //
    // Three sources can set a debug flag - the environment (HAVEL_DEBUG_IO), a
    // CLI flag (--debug-io), and havel.cfg (Debug.DebugIo). They were kept in
    // sync only by hand, and each subsystem read a different one: EventListener
    // checked the runtime global, IO.cpp checked the config, so a flag set one
    // way lit some code paths and not others.
    //
    // Precedence, highest first: CLI flag, then environment, then havel.cfg.
    // The winning value is written back into Configs, so the config is the
    // single source of truth for the run and every reader agrees. A flag that
    // no source requested keeps its havel.cfg value untouched: "not on the
    // command line" must not mean "forced off".
    syncDebugFlag("Debug.DebugIo", "HAVEL_DEBUG_IO", cfg.debugIo);
    syncDebugFlag("Debug.DebugHotkeys", "HAVEL_DEBUG_HOTKEYS", cfg.debugHotkeys);
    syncDebugFlag("Debug.DebugVarChanged", "HAVEL_DEBUG_VAR_CHANGED", cfg.debugVarChanged);

    if (cfg.buildOnly)
      return runBuild(cfg);

    if (!cfg.noSelfHosted && !cfg.vmConfig.self_hosted_modules_path.empty()) {
      // User/overridden path: keep SELF_HOSTED available only when explicitly
      // requested (--self-hosted). Auto-promotion into SELF_HOSTED is off.
      namespace fs = std::filesystem;
      fs::path langDir = fs::path(cfg.vmConfig.self_hosted_modules_path) / "modules" / "lang";
      if (!fs::exists(langDir)) {
        cfg.vmConfig.self_hosted_modules_path.clear();
      }
    } else if (!cfg.noSelfHosted && cfg.vmConfig.self_hosted_modules_path.empty()) {
      // Default: C++ pipeline. Self-hosting is opt-in via --self-hosted.
    }

    if (!cfg.diffPipelinePath.empty()) {
      return diffPipeline(cfg);
    }

    auto strategy = createStrategy(cfg);
    return strategy->execute(cfg, argc, argv);
  } catch (const std::exception &e) {
    error("Fatal error: {}", e.what());
    return 1;
  }
}

std::unique_ptr<RunStrategy> HavelLauncher::createStrategy(const havel::init::LaunchConfig &cfg) {
  using Mode = LaunchConfig::Mode;
  switch (cfg.mode) {
  case Mode::DAEMON:
    return std::make_unique<DaemonStrategy>();
  case Mode::SCRIPT:
    return std::make_unique<ScriptStrategy>();
  case Mode::SCRIPT_ONLY:
    return std::make_unique<ScriptOnlyStrategy>();
  case Mode::REPL:
    return std::make_unique<ReplStrategy>();
  case Mode::SCRIPT_AND_REPL:
    return std::make_unique<ScriptAndReplStrategy>();
  case Mode::TEST:
    return std::make_unique<TestStrategy>();
  case Mode::CLI:
    return std::make_unique<CliStrategy>();
  case Mode::SELF_HOSTED:
    return std::make_unique<SelfHostedStrategy>();
  default:
    error("Unknown mode");
    return std::make_unique<CliStrategy>();
  }
}

// Truthiness for an environment variable that acts as a boolean flag.
//
// Absence and "0" both mean off, and so do the obvious negative spellings.
// Everything else means on, so HAVEL_DEBUG_IO=1, =true, =yes and a bare
// HAVEL_DEBUG_IO= (empty) all enable - an empty value is a script doing
// `HAVEL_DEBUG_IO= havel ...` to turn it on, not a request to turn it off.
// Callers pass the raw getenv() result, so nullptr (unset) is off.
static bool envFlagEnabled(const char *value) {
  if (!value || value[0] == '\0') return true;
  std::string v(value);
  for (auto &c : v)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return v != "0" && v != "false" && v != "no" && v != "off";
}

// Reconcile one boolean debug flag across its three sources.
//
// CLI wins, then the environment, then havel.cfg. The resolved value is written
// back into the config so every later reader sees the same answer - some
// subsystems read the Debug.* key, others read a runtime global, and the two
// must not disagree. When no source requested the flag, the config keeps
// whatever havel.cfg said.
void syncDebugFlag(const std::string &cfgKey, const char *envKey, bool fromCli) {
  bool enabled;
  if (fromCli) {
    enabled = true;
  } else if (const char *env = std::getenv(envKey)) {
    enabled = envFlagEnabled(env);
  } else {
    return; // leave the havel.cfg value alone
  }
  Configs::Get().Set(cfgKey, enabled ? "true" : "false");
}

LaunchConfig HavelLauncher::parseArgs(int argc, char *argv[]) {
  LaunchConfig cfg;
  if (argc > 0)
    cfg.programName = argv[0];

  // Read logging config from environment variables first
  if (const char *env = std::getenv("HAVEL_LOG_LEVEL")) {
    std::string level = env;
    if (level == "debug")
      Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
    else if (level == "info")
      Logger::getInstance().setLogLevel(Logger::LOG_INFO);
    else if (level == "warning")
      Logger::getInstance().setLogLevel(Logger::LOG_WARNING);
    else if (level == "error")
      Logger::getInstance().setLogLevel(Logger::LOG_ERROR);
    else if (level == "fatal")
      Logger::getInstance().setLogLevel(Logger::LOG_FATAL);
  }
  if (const char *env = std::getenv("HAVEL_LOG_FILE")) {
    Logger::getInstance().setLogFile(env);
  }
  if (std::getenv("HAVEL_LOG_NO_COLOR")) {
    Logger::getInstance().setColoredOutput(false);
  }
  if (const char *env = std::getenv("HAVEL_LOG_ORIGIN_FILTER")) {
    std::string filter = env;
    size_t p1 = filter.find(':');
    size_t p2 = filter.find(':', p1 + 1);
    std::string category = (p1 != std::string::npos) ? filter.substr(0, p1) : filter;
    std::string subsystem = "";
    int priority = 0;
    if (p1 != std::string::npos) {
      if (p2 != std::string::npos) {
        subsystem = filter.substr(p1 + 1, p2 - p1 - 1);
        priority = std::stoi(filter.substr(p2 + 1));
      } else {
        subsystem = filter.substr(p1 + 1);
      }
    }
    Logger::Origin origin("", "", 0, category.empty() ? nullptr : category.c_str(),
                          subsystem.empty() ? nullptr : subsystem.c_str(), priority);
    Logger::getInstance().setOriginFilter(origin);
  }

  // Debug flags from the environment. These are the env-side mirrors of the
  // --debug-* flags: the env sets the default for a run, the flag still wins
  // for that run, and both stay visible in the config (see applyEnvOverrides),
  // so a value written into havel.cfg is not silently skipped. Values are
  // "0"/"false"/"no"/"off" (any case) to disable; anything else enables, so an
  // unset var and HAVEL_DEBUG_IO=0 both mean off.
  if (const char *env = std::getenv("HAVEL_DEBUG_IO")) {
    if (envFlagEnabled(env))
      debugging::debug_io = true;
  }

  // havel.cfg is the third source for the runtime globals: a Debug.DebugIo set
  // in the file must reach the same flag the --debug-io branch reaches, because
  // the readers (BrowserModule, Havel.cpp) check the global and never look at
  // the config.
  if (Configs::Get().Get<bool>("Debug.DebugIo", false))
    debugging::debug_io = true;

  // Same three-source rule for the var-changed trace: --debug-var-changed needs
  // no env read here (its CLI branch already sets the global), but the config
  // value must reach the global too, and the env variable must reach the config
  // so syncDebugFlag can write the resolved value back.
  if (std::getenv("HAVEL_DEBUG_VAR_CHANGED") &&
      envFlagEnabled(std::getenv("HAVEL_DEBUG_VAR_CHANGED"))) {
    debugging::debug_var_changed = true;
    Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
  } else if (Configs::Get().Get<bool>("Debug.DebugVarChanged", false)) {
    debugging::debug_var_changed = true;
    Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
  }

  bool repl = false;
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];

    if (arg == "--startup" || arg == "-s") {
      cfg.isStartup = true;
    } else if (arg == "--debug" || arg == "-d") {
      cfg.debugMode = true;
      Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
    } else if (arg == "--debug-parser" || arg == "-dp") {
      debugging::debug_parser = true;
      cfg.debugParser = true;
    } else if (arg == "--debug-ast" || arg == "-da") {
      debugging::debug_ast = true;
      cfg.debugAst = true;
    } else if (arg == "--debug-lexer" || arg == "-dl") {
      debugging::debug_lexer = true;
      cfg.debugLexer = true;
    } else if (arg == "--debug-bytecode" || arg == "-dbc") {
      cfg.debugBytecode = true;
    } else if (arg == "--debug-emitter") {
      cfg.debugEmitter = true;
    } else if (arg == "--debug-gc" || arg == "-dgc") {
      debugging::debug_gc = true;
      cfg.debugGc = true;
    } else if (arg == "--debug-engine" || arg == "-de") {
      debugging::debug_engine = true;
      cfg.debugEngine = true;
    } else if (arg == "--debug-io" || arg == "-dio") {
      debugging::debug_io = true;
      cfg.debugIo = true;
    } else if (arg == "--debug-hotkeys" || arg == "-dhk") {
      debugging::debug_hotkeys = true;
      cfg.debugHotkeys = true;
    } else if (arg == "--debug-var-changed" || arg == "-dvc") {
      // Conditional-hotkey re-eval path: "[Havel] cond gid=... X->Y" lines
      // (Havel.cpp), "[Havel] focus poll" transitions, and the per-tick
      // VM var-changed trace. debug() is level-gated; raise the log level
      // or the flag prints nothing visible.
      debugging::debug_var_changed = true;
      Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
      // Recorded on cfg so run()'s syncDebugFlag writes the resolved value into
      // the config, where the other readers look for it.
      cfg.debugVarChanged = true;
    } else if (arg == "--debug-events" || arg == "-dev") {
      // Input-path debugging: event pump + grab lifecycle (EventListener)
      // and evdev adapter reads. debug() output is level-gated, so raise
      // the log level too or the flags produce nothing visible.
      debugging::debug_event_listener = true;
      debugging::debug_evdev = true;
      Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
    } else if (arg == "--trace" || arg == "-t") {
      cfg.traceExecution = true;
    } else if (arg == "--optimize-bytecode" || arg == "-O") {
      cfg.optimizeBytecode = true;
    } else if (arg == "--log-level" && i + 1 < argc) {
      std::string level = argv[++i];
      if (level == "debug")
        Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
      else if (level == "info")
        Logger::getInstance().setLogLevel(Logger::LOG_INFO);
      else if (level == "warning")
        Logger::getInstance().setLogLevel(Logger::LOG_WARNING);
      else if (level == "error")
        Logger::getInstance().setLogLevel(Logger::LOG_ERROR);
      else if (level == "fatal")
        Logger::getInstance().setLogLevel(Logger::LOG_FATAL);
      else
        error("Unknown log level: " + level);
    } else if (arg == "--log-file" && i + 1 < argc) {
      Logger::getInstance().setLogFile(argv[++i]);
    } else if (arg == "--log-no-color") {
      Logger::getInstance().setColoredOutput(false);
    } else if (arg == "--log-origin-filter" && i + 1 < argc) {
      std::string filter = argv[++i];
      // Format: category[:subsystem][:priority]
      size_t p1 = filter.find(':');
      size_t p2 = filter.find(':', p1 + 1);
      std::string category = (p1 != std::string::npos) ? filter.substr(0, p1) : filter;
      std::string subsystem = "";
      int priority = 0;
      if (p1 != std::string::npos) {
        if (p2 != std::string::npos) {
          subsystem = filter.substr(p1 + 1, p2 - p1 - 1);
          priority = std::stoi(filter.substr(p2 + 1));
        } else {
          subsystem = filter.substr(p1 + 1);
        }
      }
      Logger::Origin origin("", "", 0, category.empty() ? nullptr : category.c_str(),
                            subsystem.empty() ? nullptr : subsystem.c_str(), priority);
      Logger::getInstance().setOriginFilter(origin);
    } else if (arg == "--diff" || arg == "-diff") {
      cfg.diffBytecode = true;
      cfg.debugBytecode = true;
    } else if (arg == "--diff-pipeline" && i + 1 < argc) {
      cfg.diffPipelinePath = argv[++i];
    } else if (arg == "--error") {
      // The -e short now means --eval-print (python -c/-e style); --error
      // keeps the long form only.
      // Stop on first error/warning
      cfg.stopOnError = true;
    } else if (arg == "--minimal" || arg == "-m") {
      // Minimal mode - no IO/hotkeys/GUI
      cfg.minimalMode = true;
    } else if (arg == "--headless") {
      // Headless mode - skip X11/Brightness/EventListener initialization
      cfg.headlessMode = true;
      cfg.minimalMode = true;
    } else if (arg == "--repl" || arg == "-r" || arg == "--interactive" || arg == "-i") {
      repl = true;
    } else if (arg == "--gui") {
      cfg.mode = LaunchConfig::Mode::DAEMON; // GUI mode is now DAEMON
    } else if (arg == "--full-repl" || arg == "-fr") {
      repl = true;
    } else if (arg == "--no-jit") {
      cfg.useJIT = false;
      if (cfg.target == LaunchConfig::Target::JIT) {
        cfg.target = LaunchConfig::Target::INTERPRET;
      }
    } else if (arg == "--target") {
      if (i + 1 >= argc) {
        error("--target requires one of: interpret, jit, aot, asm, ir, wasm");
        continue;
      }
      std::string target = argv[++i];
      if (target == "interpret") {
        cfg.target = LaunchConfig::Target::INTERPRET;
        cfg.useJIT = false;
      } else if (target == "jit") {
        cfg.target = LaunchConfig::Target::JIT;
        cfg.useJIT = true;
      } else if (target == "aot") {
        cfg.target = LaunchConfig::Target::AOT;
        cfg.buildOnly = true;
        cfg.emitObj = true;
        cfg.emitBinary = true;
      } else if (target == "asm") {
        cfg.target = LaunchConfig::Target::ASM;
        cfg.buildOnly = true;
        cfg.emitAsm = true;
      } else if (target == "ir") {
        cfg.target = LaunchConfig::Target::IR;
        cfg.buildOnly = true;
        cfg.emitLLVM = true;
      } else if (target == "wasm") {
        cfg.target = LaunchConfig::Target::WASM;
        cfg.buildOnly = true;
        cfg.emitWasm = true;
      } else if (target == "elf" || target == "bin") {
        cfg.target = LaunchConfig::Target::ELF;
        cfg.buildOnly = true;
        cfg.emitElf = true;
        cfg.emitObj = true;
      } else {
        error("Unknown --target '{}'. Expected: interpret, jit, aot, asm, ir, "
              "wasm, elf, bin",
              target);
      }
    } else if (arg == "--debug-jit" || arg == "-djt") {
      cfg.debugJIT = true;
      cfg.dumpIR = true;
      Logger::getInstance().setLogLevel(Logger::LOG_DEBUG);
    } else if (arg == "-S") {
      cfg.outputAsmToFile = true;
      cfg.dumpIR = true;
    } else if (arg == "--os") {
      if (i + 1 >= argc) {
        error("--os requires one of: native, linux, windows, macos, wasm");
      } else {
        cfg.targetOS = argv[++i];
      }
    } else if (arg == "--aot-warnings") {
      cfg.aotWarnings = true;
    } else if (arg == "--no-aot-warnings") {
      cfg.aotWarnings = false;
    } else if (arg == "--link-lib") {
      if (i + 1 >= argc) {
        error("--link-lib requires a library name or linker flag");
      } else {
        cfg.linkLibs.push_back(argv[++i]);
      }
    } else if (arg == "--profile") {
      if (i + 1 >= argc) {
        error("--profile requires one of: full, core");
      } else {
        cfg.profile = argv[++i];
      }
    } else if (arg == "--full-aot") {
      cfg.fullAot = true;
      cfg.buildOnly = true;
      cfg.target = LaunchConfig::Target::AOT;
      cfg.emitLLVM = true;
      cfg.emitAsm = true;
      cfg.emitObj = true;
      cfg.emitBinary = true;
      cfg.emitElf = true;

    } else if (arg == "--config") {
      // Config file path. The -c short now belongs to --code (inline code),
      // matching the python -c convention.
      if (i + 1 < argc) {
        Configs::SetPath(argv[++i]);
      }
    } else if (arg == "--output-log") {
      if (i + 1 < argc) {
        cfg.outputLogFile = argv[++i];
      }
    } else if (arg == "--history-file") {
      if (i + 1 < argc) {
        cfg.historyFile = argv[++i];
      }
    } else if (arg == "--eval" || arg == "-E" || arg == "--code" ||
               arg == "-c") {
      if (i + 1 < argc) {
        cfg.evalString = argv[++i];
        if (cfg.mode == LaunchConfig::Mode::DAEMON)
          cfg.mode = LaunchConfig::Mode::SCRIPT_ONLY;
        cfg.minimalMode = true;
        cfg.pureStdlib = true;
      }
    } else if (arg == "--eval-print" || arg == "-e") {
      if (i + 1 < argc) {
        cfg.evalString = argv[++i];
        cfg.evalPrint = true;
        if (cfg.mode == LaunchConfig::Mode::DAEMON)
          cfg.mode = LaunchConfig::Mode::SCRIPT_ONLY;
        cfg.minimalMode = true;
        cfg.pureStdlib = true;
      }
    } else if (arg == "--run" || arg == "run") {
      cfg.mode = LaunchConfig::Mode::SCRIPT_ONLY;
      cfg.minimalMode = true;
      cfg.pureStdlib = true;
    } else if (arg == "--pure-stdlib") {
      cfg.pureStdlib = true;
    } else if (arg == "--strict-semantics") {
      cfg.strictSemantics = true;
    } else if (arg == "--no-strict-semantics") {
      cfg.strictSemantics = false;
    } else if (arg == "--ui") {
      if (i + 1 < argc) {
        std::string uiName = argv[++i];
        if (uiName == "qt" || uiName == "gtk" || uiName == "imgui" || uiName == "native" || uiName == "auto") {
          // Applies lazily at first backend creation; an unavailable
          // backend falls back to auto detection inside UIManager.
          host::UIManager::instance().setPreferredBackend(uiName);
        } else {
          warning("--ui expects qt, gtk, imgui, native or auto; ignoring '{}'", uiName);
        }
      } else {
        warning("--ui requires an argument (qt, gtk, imgui, native, auto)");
      }
    } else if (arg == "--convert" && i + 1 < argc) {
      cfg.mode = LaunchConfig::Mode::CLI;
      cfg.buildOnly = true;
      std::string target = argv[++i];
      if (target == "jit") {
        cfg.target = LaunchConfig::Target::JIT;
      } else if (target == "aot") {
        cfg.target = LaunchConfig::Target::AOT;
        cfg.emitBinary = true;
      } else if (target == "asm") {
        cfg.target = LaunchConfig::Target::ASM;
        cfg.emitAsm = true;
      } else if (target == "ir") {
        cfg.target = LaunchConfig::Target::IR;
        cfg.emitLLVM = true;
      } else {
        error("Unknown conversion target: {}", target);
      }
    } else if (arg == "--self-hosted") {
      cfg.mode = LaunchConfig::Mode::SELF_HOSTED;
      cfg.minimalMode = true;
      cfg.pureStdlib = true;
    } else if (arg == "--no-self-hosted") {
      cfg.noSelfHosted = true;
    } else if (arg == "--self-hosted-path" && i + 1 < argc) {
      cfg.vmConfig.self_hosted_modules_path = argv[++i];
    } else if (arg == "--test" || arg == "-t") {
      // Test mode - run all .hv files in a directory
      cfg.mode = LaunchConfig::Mode::TEST;
      cfg.minimalMode = true;
      cfg.pureStdlib = true;
      // Next argument should be the test directory
      if (i + 1 < argc) {
        cfg.testDir = argv[++i];
      }
      // If number on next arg use as timeout for each test
      if (i + 1 < argc) {
        try {
          cfg.testTimeout = std::stoi(argv[i + 1]);
          i++;
        } catch (const std::exception &) {
          // Not a number, ignore
        }
      }
    } else if (arg == "--lint") {
      cfg.lintOnly = true;
      if (i + 1 < argc) {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--build") {
      cfg.buildOnly = true;
      if (i + 1 < argc) {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--build-many") {
      // Batch build: consumes every following non-flag argument as a file
      // to build in ONE process (each cache-checked, compiled only on a
      // miss). emit_pipeline passes all module paths in one invocation.
      cfg.buildOnly = true;
      cfg.buildMany = true;
      while (i + 1 < argc && argv[i + 1][0] != '-') {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--output" || arg == "-o") {
      if (i + 1 < argc) {
        cfg.outputPath = argv[++i];
      }
    } else if (arg == "--emit-llvm") {
      cfg.target = LaunchConfig::Target::IR;
      cfg.emitLLVM = true;
      cfg.buildOnly = true;
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--emit-asm") {
      cfg.target = LaunchConfig::Target::ASM;
      cfg.emitAsm = true;
      cfg.buildOnly = true;
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--emit-obj") {
      cfg.target = LaunchConfig::Target::AOT;
      cfg.emitObj = true;
      cfg.buildOnly = true;
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        cfg.scriptFiles.push_back(argv[++i]);
      }
    } else if (arg == "--arch") {
      if (i + 1 < argc) {
        cfg.arch = argv[++i];
      }
    } else if (arg == "--syntax") {
      if (i + 1 < argc) {
        std::string syntax = argv[++i];
        if (syntax == "intel") {
          cfg.asmSyntax = LaunchConfig::AsmSyntax::INTEL;
        } else if (syntax == "att") {
          cfg.asmSyntax = LaunchConfig::AsmSyntax::ATT;
        } else {
          error("Unknown assembly syntax: {}. Supported: intel, att", syntax);
        }
      }
    } else if (arg == "--io") {
      if (i + 1 >= argc) {
        error("--io requires one of: evdev, x11, wayland, windows, auto");
        continue;
      }
      std::string backend = argv[++i];
      if (backend != "auto" && !InputBackend::ParseBackendType(backend)) {
        error("Unknown --io backend '{}'. Supported: evdev, x11, wayland, "
              "windows, auto",
              backend);
        continue;
      }
      // Runtime-only config write (not persisted). EventListener reads
      // IO.Backend when it initializes its input backend.
      Configs::Get().Set("IO.Backend", backend, false);
    } else if (arg == "--enable-service") {
      if (i + 1 < argc) {
        cfg.serviceIncludes.insert(argv[++i]);
      }
    } else if (arg == "--disable-service") {
      if (i + 1 < argc) {
        cfg.serviceExcludes.insert(argv[++i]);
      }
    } else if (arg == "--list-services") {
      cfg.listServices = true;
    } else if (arg == "--heap-max") {
      if (i + 1 < argc)
        cfg.vmConfig.heap_max_bytes = std::stoull(argv[++i]);
    } else if (arg == "--gc-budget") {
      if (i + 1 < argc)
        cfg.vmConfig.gc_budget = std::stoul(argv[++i]);
    } else if (arg == "--gc-incremental") {
      cfg.vmConfig.gc_incremental = true;
    } else if (arg == "--gc-stop-the-world") {
      cfg.vmConfig.gc_stop_the_world = true;
      cfg.vmConfig.gc_incremental = false;
    } else if (arg == "--gc-full-interval") {
      if (i + 1 < argc)
        cfg.vmConfig.gc_full_collection_interval = std::stoul(argv[++i]);
    } else if (arg == "--gc-promotion-age") {
      if (i + 1 < argc)
        cfg.vmConfig.gc_promotion_age = static_cast<uint8_t>(std::stoul(argv[++i]));
    } else if (arg == "--max-call-depth") {
      if (i + 1 < argc)
        cfg.vmConfig.max_call_depth = std::stoul(argv[++i]);
    } else if (arg == "--max-instructions") {
      if (i + 1 < argc)
        cfg.vmConfig.max_instructions = std::stoull(argv[++i]);
    } else if (arg == "--tick-instructions") {
      if (i + 1 < argc)
        cfg.vmConfig.goroutine_tick_instructions = std::stoull(argv[++i]);
    } else if (arg == "--hotkey-tick-instructions") {
      if (i + 1 < argc)
        cfg.vmConfig.goroutine_hotkey_tick_instructions = std::stoull(argv[++i]);
    } else if (arg == "--tier1-threshold") {
      if (i + 1 < argc)
        cfg.vmConfig.tier1_threshold = std::stoull(argv[++i]);
    } else if (arg == "--tier2-threshold") {
      if (i + 1 < argc)
        cfg.vmConfig.tier2_threshold = std::stoull(argv[++i]);
    } else if (arg == "--tiering") {
      cfg.vmConfig.tiering_enabled = true;
      cfg.useJIT = true;
    } else if (arg == "--timer-interval") {
      if (i + 1 < argc)
        cfg.vmConfig.timer_check_interval = std::stoul(argv[++i]);
    } else if (arg == "--") {
      // Everything after -- is script arguments (app.args), not flags
      for (int j = i + 1; j < argc; j++) {
        cfg.scriptArgs.push_back(argv[j]);
      }
      break;
    } else if (arg == "--help" || arg == "-h") {
      showHelp();
      havel::exit(ExitReason::Normal, 0);
    } else if (arg == "--version" || arg == "-v") {
      std::cout << "havel " << HAVEL_VERSION_STRING << "\n";
#ifdef HAVEL_HAVE_BUILD_IDENTITY
      std::cout << "commit " << HAVEL_BUILD_COMMIT << " (" << HAVEL_BUILD_BRANCH << ", "
                << HAVEL_BUILD_DIRTY << ")\n";
#endif
      havel::exit(ExitReason::Normal, 0);
    } else if (arg == "lexer") {
      cfg.mode = LaunchConfig::Mode::CLI;
      return cfg;
    } else {
      if (arg.size() < 3 || arg.substr(arg.size() - 3) != ".hv") {
        warning("Script file {} does not end with .hv extension", arg);
      }
      cfg.scriptFiles.push_back(arg);
      if (cfg.mode == LaunchConfig::Mode::DAEMON) {
        cfg.mode = LaunchConfig::Mode::SCRIPT;
      }
    }
  }

  // Determine mode based on flags and script file
  if (repl && !cfg.scriptFiles.empty()) {
    cfg.mode = LaunchConfig::Mode::SCRIPT_AND_REPL;
  } else if (repl) {
    cfg.mode = LaunchConfig::Mode::REPL;
  } else if (cfg.scriptFiles.empty() && cfg.mode == LaunchConfig::Mode::DAEMON) {
    cfg.mode = LaunchConfig::Mode::REPL;
  }
  // Check for debug flags (but don't force minimal mode when --repl is
  // explicitly used)
  if (Configs::Get().Get<bool>("Debug.ForceMinimal", false) &&
      cfg.mode != LaunchConfig::Mode::SCRIPT_AND_REPL) {
    cfg.minimalMode = true;
    debug("Debug.ForceMinimal is set - forcing minimal mode");
  }
  if (Configs::Get().Get<bool>("Debug.ForceMinimal", false) &&
      cfg.mode == LaunchConfig::Mode::SCRIPT_AND_REPL) {
    debug("Debug.ForceMinimal is set but --repl takes precedence");
  }

  // --list-services: print catalog and exit
  if (cfg.listServices) {
    havel::declareAllServices();
    auto &reg = host::ServiceRegistry::instance();
    auto all = reg.listServices();
    std::cout << "Available services:\n";
    for (auto &info : all) {
      std::cout << "  " << info.name;
      if (!info.group.empty())
        std::cout << " [" << info.group << "]";
      std::cout << "\n";
    }
    std::cout << "\nUse --enable-service <name> to include only specific services\n";
    std::cout << "Use --disable-service <name> to exclude specific services\n";
    havel::exit(ExitReason::Normal, 0);
  }

  // Otherwise use the mode already set (GUI_ONLY, SCRIPT_ONLY, SCRIPT, CLI)

  return cfg;
}

void havel::init::HavelLauncher::showHelp() {
  std::cout << R"(
Usage: havel [options] <script.hv>

Options:
  -h, --help          Show this help
  -v, --version       Print version and exit
  -d, --debug         Enable debug mode
  -dp, --debug-parser Enable parser debugging
  -da, --debug-ast    Enable AST debugging
  -dl, --debug-lexer  Enable lexer debugging
  -dbc, --debug-bytecode  Enable bytecode debugging
  -t, --trace         Trace bytecode execution (show each instruction)
  -dgc, --debug-gc    Enable GC debugging
  -de, --debug-engine Enable engine debugging
   -dio, --debug-io    Enable IO debugging
   -dhk, --debug-hotkeys Enable hotkey debugging
   -dvc, --debug-var-changed Enable conditional-hotkey re-eval + focus-poll debugging
   -dev, --debug-events  Enable input event + grab debugging (event listener, evdev)
   --ui BACKEND        Force UI backend for UI sessions (qt, gtk, imgui, native, auto)
  --error             Stop on first error/warning
  -c, --code CODE     Run inline code (multi-statement; -E/--eval are aliases)
  -E, --eval CODE     Run inline Havel code
  -e, --eval-print EXPR  Evaluate one expression and print its value
  -m, --minimal       Minimal mode (no IO/hotkeys/GUI)
  --headless            Headless mode (skip X11/BrightnessManager/EventListener)
  -r, --repl          Start interactive REPL
  -i, --interactive   Same as --repl
  --run               Run script in minimal mode
  --self-hosted       Run via pure Havel pipeline (opt-in; slower on interpreted parse)
  --no-self-hosted    Use the C++ parser (default)
  -t, --test DIR      Run all .hv files in a directory
  --lint FILE         Check syntax and compilation errors
  --build FILE        Compile to bytecode (.hvc)
  -o, --output PATH   Output path for --build
  --emit-llvm FILE    Output LLVM IR (.ll)
  --emit-asm FILE     Output native assembly (.s)
  --emit-obj FILE     Output object file (.o)
  --full-aot          Emit all artifacts in one run
  --target MODE       Target: interpret|jit|aot|asm|ir|wasm|elf|bin
  --os NAME           Target OS: native|linux|windows|macos|wasm
  --arch TRIPLE       Target architecture
  --syntax TYPE       Assembly syntax: att|intel
  --no-jit            Disable JIT compilation
  --debug-jit         Print LLVM IR and Assembly
  --io BACKEND        Input backend: evdev|x11|wayland|windows|auto
                      (default evdev; also settable via IO.Backend config)
  --enable-service NAME  Include service
  --disable-service NAME Exclude service
  --list-services     List available services
  --log-level LEVEL     Set log level: debug, info, warning, error, fatal
  --log-file PATH       Set log file path
  --log-no-color        Disable colored output
  --log-origin-filter   Filter by origin: category[:subsystem][:priority]

Environment variables:
  HAVEL_LOG_LEVEL          Same as --log-level
  HAVEL_LOG_FILE           Same as --log-file
  HAVEL_LOG_NO_COLOR       Same as --log-no-color
  HAVEL_LOG_ORIGIN_FILTER  Same as --log-origin-filter

Modes:
  havel                   - Start REPL (full features)
  havel script.hv         - Run script (full features)
  havel --run script.hv   - Run script (minimal mode)
  havel --repl script.hv  - Run script then REPL
  havel --test DIR        - Run tests in directory
  havel --lint FILE       - Lint script without running
  havel --build FILE      - Compile to bytecode
  havel --target jit FILE - Run with JIT enabled

VM Configuration:
  --heap-max <bytes>     --gc-budget <n>      --gc-incremental
  --gc-stop-the-world    --gc-full-interval   --gc-promotion-age
  --max-call-depth       --max-instructions   --tick-instructions
  --hotkey-tick-instructions --tier1-threshold  --tier2-threshold
  --tiering              --timer-interval
)" << std::flush;
}

int havel::init::HavelLauncher::runBuild(const havel::init::LaunchConfig &cfg) {
  // Build mode: compile .hv files to .hvc bytecode
  std::string combinedCode;
  std::string primaryFile;
  bool isBytecode = false;

  if (cfg.scriptFiles.size() == 1 && cfg.scriptFiles[0].size() >= 4 &&
      cfg.scriptFiles[0].substr(cfg.scriptFiles[0].size() - 4) == ".hvc") {
    isBytecode = true;
    primaryFile = cfg.scriptFiles[0];
  } else {
    std::vector<std::string> scriptContents;
    scriptContents.reserve(cfg.scriptFiles.size());
    for (const auto &f : cfg.scriptFiles) {
      std::string content = readScriptFile(f);
      if (!content.empty()) {
        scriptContents.push_back(std::move(content));
        if (primaryFile.empty())
          primaryFile = f;
      } else {
        error("Cannot open script file: {}", f);
        return 1;
      }
    }
    // A single file is compiled VERBATIM - see ScriptSourceJoin.hpp.
    combinedCode = joinScriptContents(scriptContents);
  }

  if (combinedCode.empty() && !isBytecode) {
    error("No script files to build");
    return 1;
  }

  // Compute cache path for a module. Uses the same flat-namespace naming as
  // ModuleLoader::cacheFileNameForContent (<ns>.<rel>.<content-hash>.hvc for
  // bundled modules / <stem>.<path-hash>.hvc for user modules) derived from
  // the canonical SOURCE path, so the resolver finds exactly what was
  // written here. Declared before the batch path so --build-many can derive
  // per-file cache paths.
  const auto companionCachePath = [](const std::string &path) {
    if (path.empty()) {
      return std::string{};
    }
    std::error_code ec;
    std::string canonical = std::filesystem::canonical(path, ec).string();
    if (ec) {
      canonical = path;
    }
    std::string cacheName = havel::ModuleLoader::cacheFileNameForContent(canonical);

    std::string cacheDir = havel::Env::cache() + "/havel";
    std::filesystem::create_directories(cacheDir, ec);
    return cacheDir + "/" + cacheName + ".hvc";
  };

  // Batch build: one process, N modules (TODO2.md #5 emit_pipeline wiring).
  // Each file's .hvc is cache-checked with the same validation discipline
  // as loadCachedScriptChunk (pipeline fingerprint, compile options, live
  // source hash) and compiled only on a miss. Amortizes the ~0.2s process
  // boot that dominates emit_pipeline when every module is unchanged
  // (observed: 23s for 103 unchanged modules = pure boot overhead).
  if (cfg.buildMany) {
    int pass = 0, fail = 0;
    for (const auto &f : cfg.scriptFiles) {
      const std::string fileCachePath = companionCachePath(f);
      if (fileCachePath.empty()) {
        error("Cannot derive cache path for {}", f);
        fail++;
        continue;
      }
      bool reusable = false;
      {
        std::error_code cacheEc, sourceEc;
        const bool cacheExists = std::filesystem::exists(fileCachePath, cacheEc) && !cacheEc;
        const bool sourceExists = std::filesystem::exists(f, sourceEc) && !sourceEc;
        if (cacheExists && sourceExists) {
          std::ifstream cacheIn(fileCachePath, std::ios::binary | std::ios::ate);
          if (cacheIn.is_open()) {
            std::streamsize size = cacheIn.tellg();
            cacheIn.seekg(0, std::ios::beg);
            std::vector<uint8_t> buffer(static_cast<size_t>(size));
            if (cacheIn.read(reinterpret_cast<char *>(buffer.data()), size)) {
              auto srcInfo = havel::compiler::ValueSerializer::peekSourceInfo(
                  std::span<const uint8_t>(buffer));
              // Same gates as the single-file path and loadCachedScriptChunk:
              // embedded identity, pipeline fingerprint, compile options,
              // then the live source hash (mtime alone lies).
              if (srcInfo.hasInfo && srcInfo.has_compile_flags &&
                  srcInfo.compiled_strict == cfg.strictSemantics &&
                  !srcInfo.pipelineFingerprint.empty()) {
                const std::string currentFp = havel::compiler::computePipelineFingerprint(
                    havel::ModuleLoader::getDefaultCacheDir());
                if (currentFp.empty() || currentFp == srcInfo.pipelineFingerprint) {
                  std::error_code hashEc;
                  const std::string liveHash = havel::ModuleLoader::sha256FileHex(f);
                  std::array<char, 65> embeddedHex{};
                  if (!hashEc && !liveHash.empty()) {
                    for (size_t i = 0; i < 32; ++i) {
                      static const char hexDigits[] = "0123456789abcdef";
                      embeddedHex[i * 2] = hexDigits[srcInfo.hash[i] >> 4];
                      embeddedHex[i * 2 + 1] = hexDigits[srcInfo.hash[i] & 0x0F];
                    }
                    embeddedHex[64] = '\0';
                    std::error_code sizeEc;
                    const uint64_t liveSize = std::filesystem::file_size(f, sizeEc);
                    if (!sizeEc && liveSize == srcInfo.size && liveHash == embeddedHex.data()) {
                      reusable = true;
                    }
                  }
                }
              }
            }
          }
        }
      }
      if (reusable) {
        pass++;
        continue;
      }
      // Miss: compile in-process, write version-6 stamped .hvc to the
      // same cache path the resolver looks up.
      std::string content = readScriptFile(f);
      if (content.empty()) {
        error("Cannot open script file: {}", f);
        fail++;
        continue;
      }
      try {
        havel::compiler::PipelineOptions options;
        options.compile_unit_name = f;
        options.strictSemantics = cfg.strictSemantics;
        auto chunk = havel::compiler::compileToBytecodeChunk(content, "__main__", options);
        if (!chunk) {
          error("Batch build failed for {}: null chunk", f);
          fail++;
          continue;
        }
        // The compile's serve path may have served this file's .hvc from
        // the cache (same key); nothing to write in that case.
        havel::compiler::ValueSerializer serializer;
        auto data = serializer.serializeChunk(
            *chunk, f,
            havel::compiler::computePipelineFingerprint(havel::ModuleLoader::getDefaultCacheDir()),
            cfg.strictSemantics, false, content);
        std::error_code writeDirEc;
        std::filesystem::create_directories(std::filesystem::path(fileCachePath).parent_path(),
                                            writeDirEc);
        std::ofstream outFile(fileCachePath, std::ios::binary);
        if (!outFile.is_open()) {
          error("Cannot open cache file for writing: {}", fileCachePath);
          fail++;
          continue;
        }
        outFile.write(reinterpret_cast<const char *>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        outFile.close();
        pass++;
      } catch (const std::exception &e) {
        error("Batch build failed for {}: {}", f, e.what());
        fail++;
      }
    }
    info("Build-many: {} compiled/reused, {} failed ({} files)", pass, fail,
         cfg.scriptFiles.size());
    return fail > 0 ? 1 : 0;
  }

  // Compute cache path for a module. Uses the same flat-namespace naming as
  // ModuleLoader::cacheFileNameForContent (<ns>.<rel>.<content-hash>.hvc for
  // bundled modules / <stem>.<path-hash>.hvc for user modules) derived from
  // the canonical SOURCE path, so the resolver finds exactly what was
  // written here.

  // Determine output path. Bytecode caches live only in ~/.cache/havel; the
  // default output for `--build FILE` is the flat cache path derived from the
  // canonical source path (same name the resolver looks up).
  std::string outputPath = cfg.outputPath;
  if (outputPath.empty()) {
    outputPath = companionCachePath(primaryFile);
    if (outputPath.empty()) {
      outputPath = "output.hvc";
    }
  }

  info("Building: {} -> {}", primaryFile.empty() ? "input" : primaryFile, outputPath);

  const std::string cachePath = companionCachePath(primaryFile);
  if (!isBytecode && !primaryFile.empty() && !cachePath.empty()) {
    std::error_code cacheEc;
    std::error_code sourceEc;
    const bool cacheExists = std::filesystem::exists(cachePath, cacheEc) && !cacheEc;
    const bool sourceExists = std::filesystem::exists(primaryFile, sourceEc) && !sourceEc;
    if (cacheExists && sourceExists) {
      const auto cacheTime = std::filesystem::last_write_time(cachePath, cacheEc);
      const auto sourceTime = std::filesystem::last_write_time(primaryFile, sourceEc);
      if (!cacheEc && !sourceEc && cacheTime >= sourceTime) {
        std::ifstream cacheIn(cachePath, std::ios::binary | std::ios::ate);
        if (cacheIn.is_open()) {
          std::streamsize size = cacheIn.tellg();
          cacheIn.seekg(0, std::ios::beg);
          std::vector<uint8_t> buffer(static_cast<size_t>(size));
          if (cacheIn.read(reinterpret_cast<char *>(buffer.data()), size)) {
            // mtime alone lies: GLBS trailer rewrites and other runtime
            // writers rewrite the .hvc (bumping its mtime) without
            // recompiling, so a source edit can end up older than a
            // cache that still holds pre-edit bytecode. When the cache
            // embeds a source hash (serializeChunk with a source
            // path), verify it against the live source before reusing.
            // Hash-less legacy caches compare the cache-copy .hv's
            // content hash against the live source instead - plain
            // mtime reuse is NOT safe for them (observed: a legacy
            // cache served pre-edit bytecode after a GLBS rewrite
            // bumped its mtime past the edit).
            auto srcInfo =
                havel::compiler::ValueSerializer::peekSourceInfo(std::span<const uint8_t>(buffer));
            bool reusable = true;
            if (srcInfo.hasInfo) {
              // The cache is global (~/.cache/havel) but source trees
              // are not: a parallel worktree's havel binary may have
              // compiled this entry against ITS copy of the module
              // (observed: lang.scope.hvc embedding a /havel-3/ path
              // while this tree's build happily reused it). The
              // recorded path says nothing about THIS tree's source,
              // so validate against the file being built: bytecode
              // depends only on source CONTENT, so compare the
              // embedded size+sha256 with primaryFile directly.
              // Identical content across trees reuses without a
              // ping-pong of recompiles; diverged content recompiles
              // and re-stamps the entry with this tree's identity.
              static const char hexDigits[] = "0123456789abcdef";
              std::string embeddedHex;
              embeddedHex.reserve(srcInfo.hash.size() * 2);
              for (uint8_t b : srcInfo.hash) {
                embeddedHex += hexDigits[b >> 4];
                embeddedHex += hexDigits[b & 0x0F];
              }
              const std::string primaryHashHex = havel::ModuleLoader::sha256FileHex(primaryFile);
              std::error_code sizeEc;
              const uintmax_t primarySize = std::filesystem::file_size(primaryFile, sizeEc);
              if (!primaryHashHex.empty() && !sizeEc && primarySize == srcInfo.size &&
                  primaryHashHex == embeddedHex) {
                // Source identity holds; check pipeline identity for
                // stamped (v5) entries the same way checkBcCache does.
                if (!srcInfo.pipelineFingerprint.empty()) {
                  const std::string currentFp = havel::compiler::computePipelineFingerprint(
                      havel::ModuleLoader::getDefaultCacheDir());
                  if (!currentFp.empty() && currentFp != srcInfo.pipelineFingerprint) {
                    reusable = false;
                    info("Bytecode cache pipeline mismatch (cache built with {} vs current {}), "
                         "recompiling: {}",
                         srcInfo.pipelineFingerprint.substr(0, 12), currentFp.substr(0, 12),
                         cachePath);
                  }
                }
                // Compile-option gate (version-6 entries): strict
                // resolution changes what a compile produces (undeclared
                // reads become errors), so an entry built with a
                // different strict setting must not be reused. Entries
                // without recorded flags (v4/v5) keep legacy behavior and
                // heal to stamped (v6) on the next compile.
                if (reusable && srcInfo.has_compile_flags &&
                    srcInfo.compiled_strict != cfg.strictSemantics) {
                  reusable = false;
                  info("Bytecode cache strict-semantics mismatch (cache built strict={} vs build "
                       "strict={}), recompiling: {}",
                       srcInfo.compiled_strict ? 1 : 0, cfg.strictSemantics ? 1 : 0, cachePath);
                }
              } else {
                reusable = false;
                info("Bytecode cache content mismatch (source is {} bytes/hash {} vs cache built "
                     "from {} bytes/hash {}), recompiling: {}",
                     sizeEc ? std::string("?") : std::to_string(primarySize),
                     primaryHashHex.empty() ? "?" : primaryHashHex.substr(0, 12),
                     srcInfo.hasInfo ? std::to_string(srcInfo.size) : "?",
                     embeddedHex.empty() ? "?" : embeddedHex.substr(0, 12), cachePath);
              }
            } else {
              // Legacy hash-less cache: the file predates source-hash
              // embedding and could have been written by any older
              // binary. The cache-copy .hv beside it is NOT evidence of
              // the hvc's content - emit_pipeline.sh copies the source
              // next to the cache unconditionally AFTER the build step,
              // so the copy can hold a newer source than the bytecode
              // beside it (observed live). mtime also lies: GLBS
              // rewrites bump it without recompiling. When a live
              // source exists, the only safe move is recompiling (and
              // the fresh compile embeds a hash, healing the cache for
              // future runs). Bundles with no live source (AOT
              // distribution) keep the mtime decision.
              std::error_code liveEc;
              if (std::filesystem::exists(primaryFile, liveEc) && !liveEc) {
                reusable = false;
                info("Legacy bytecode cache without source hash, recompiling: {}", cachePath);
              }
            }
            if (reusable) {
              // Strip the GLBS globals trailer: cold module loads append a
              // [globals][GLBS][size] section per load via
              // writeGlobalsToHvc, and interrupted writes can leave
              // partial sections no backward walk can cross. The first
              // marker's position gives the true chunk boundary
              // (chunk_end = firstMarker - size@firstMarker), so derive
              // it arithmetically - the warm-restore consumer is
              // disabled anyway (VM hasCachedGlobals=false).
              {
                const size_t chunkEnd = havel::compiler::ValueSerializer::chunkDataEnd(
                    std::span<const uint8_t>(buffer));
                if (chunkEnd > 0 && chunkEnd < buffer.size()) {
                  buffer.resize(chunkEnd);
                }
              }
              // Only write if output path differs from cache path.
              // If outputPath == cachePath, the cache file already contains
              // the correct data - don't rewrite it (avoids mtime update).
              if (outputPath != cachePath) {
                std::ofstream outFile(outputPath, std::ios::binary);
                if (outFile.is_open()) {
                  outFile.write(reinterpret_cast<const char *>(buffer.data()), buffer.size());
                  if (!outFile.good()) {
                    error("Failed to write output file: {}", outputPath);
                    return 1;
                  }
                  outFile.close();
                } else {
                  error("Cannot open output file: {}", outputPath);
                  return 1;
                }
              }
              info("Reused bytecode cache: {} -> {}", cachePath, outputPath);
              info("Build successful: {} ({} bytes)", outputPath, buffer.size());
              return 0;
            }
          }
        }
      }
    }
  }

  std::unique_ptr<havel::compiler::BytecodeChunk> chunk;

  if (isBytecode) {
    std::ifstream hvcFile(primaryFile, std::ios::binary | std::ios::ate);
    if (!hvcFile.is_open()) {
      error("Cannot open bytecode file: {}", primaryFile);
      return 1;
    }
    std::streamsize size = hvcFile.tellg();
    hvcFile.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (!hvcFile.read(reinterpret_cast<char *>(buffer.data()), size)) {
      error("Failed to read bytecode file: {}", primaryFile);
      return 1;
    }
    havel::compiler::ValueSerializer serializer;
    auto deserializedChunk = serializer.deserializeChunk(buffer);
    if (!deserializedChunk) {
      error("Failed to deserialize bytecode file: {}", primaryFile);
      return 1;
    }
    chunk = std::make_unique<havel::compiler::BytecodeChunk>(std::move(*deserializedChunk));
    info("Loaded bytecode from {}", primaryFile);
  } else {
    // Parse
    havel::parser::Parser parser{
        {.lexer = cfg.debugLexer, .parser = cfg.debugParser, .ast = cfg.debugAst}};
    std::unique_ptr<havel::ast::Program> program;
    try {
      program = parser.produceAST(combinedCode);
    } catch (const std::exception &e) {
      error("Parse error: {}", e.what());
      return 1;
    }
    if (parser.hasErrors()) {
      for (const auto &err : parser.getErrors()) {
        std::string formatted = havel::ErrorPrinter::formatError("error", err.message, primaryFile,
                                                                 err.line, err.column, 1, "");
        std::cerr << formatted;
      }
      error("Build failed with {} parse error(s)", parser.getErrors().size());
      return 1;
    }
    if (!program) {
      error("Parser returned null AST");
      return 1;
    }

    // Compile to bytecode
    havel::compiler::ByteCompiler compiler;
    if (cfg.debugBytecode) {
      compiler.setCollectErrors(true);
    }
    compiler.setStrictMode(cfg.strictSemantics);
    // Populate known globals for strict mode. The universe is the shared
    // vmlessKnownGlobals() (same one runLint uses), so --build and --lint
    // cannot disagree about what a valid script may reference. All
    // host-function names are derived from the actual registration sites at
    // build time (scripts/gen_host_function_names.py -> kHostFunctionNames,
    // freshness checked by the havel-launcher globals drift guard); no
    // hand-maintained copy. Language keywords never reach the
    // bare-identifier strict check, so no keyword list belongs here.
    if (cfg.strictSemantics) {
      compiler.setKnownGlobals(vmlessKnownGlobals(cfg));
    }
    try {
      chunk = compiler.compile(*program);
    } catch (const std::exception &e) {
      error("Compile error: {}", e.what());
      return 1;
    }
    if (compiler.hasErrors()) {
      for (const auto &err : compiler.errors()) {
        std::string formatted = havel::ErrorPrinter::formatError("error", err.what(), primaryFile,
                                                                 err.line, err.column, 1, "");
        std::cerr << formatted;
      }
      error("Build failed with {} compile error(s)", compiler.errors().size());
      return 1;
    }
  }

  if (!chunk) {
    error("Compiler returned null chunk");
    return 1;
  }

  info("Compilation successful, {} functions", chunk->getFunctionCount());

#ifdef HAVEL_ENABLE_LLVM
  // Handle AOT LLVM output
  if (cfg.emitLLVM || cfg.emitAsm || cfg.emitObj || cfg.emitWasm || cfg.emitBinary || cfg.emitElf) {
    // Import LLVM JIT for translation
    std::unique_ptr<havel::compiler::BytecodeOrcJIT> jit;
    const bool wantJIT =
        cfg.useJIT || cfg.vmConfig.tiering_enabled ||
        (std::getenv("HAVEL_TIERING") && std::string(std::getenv("HAVEL_TIERING")) != "0");
    if (wantJIT) {
      jit = std::make_unique<havel::compiler::BytecodeOrcJIT>();
      jit->setDebugMode(cfg.debugJIT);
      jit->setDumpIR(cfg.dumpIR);
      jit->setDumpAsmToFile(cfg.outputAsmToFile);
      jit->setShowWarnings(cfg.aotWarnings);
      jit->setLinkedLibraries(cfg.linkLibs);
      if (cfg.emitLLVM || cfg.debugJIT) {
        jit->setDumpIR(true);
      }
      const std::string normalizedOS = normalizeTargetOS(cfg.targetOS);
      if (normalizedOS == "linux") {
        jit->setTargetOS(havel::compiler::BytecodeOrcJIT::TargetOS::Linux);
      } else if (normalizedOS == "windows") {
        jit->setTargetOS(havel::compiler::BytecodeOrcJIT::TargetOS::Windows);
      } else if (normalizedOS == "macos") {
        jit->setTargetOS(havel::compiler::BytecodeOrcJIT::TargetOS::MacOS);
      } else if (normalizedOS == "wasm") {
        jit->setTargetOS(havel::compiler::BytecodeOrcJIT::TargetOS::Wasm);
      } else {
        jit->setTargetOS(havel::compiler::BytecodeOrcJIT::TargetOS::Native);
      }

      // Generate LLVM IR for each function
      llvm::LLVMContext ctx;
      auto module = std::make_unique<llvm::Module>(primaryFile + "_module", ctx);

      // First pass: find functions with unsupported opcodes
      std::vector<bool> hasUnsupported(chunk->getFunctionCount(), false);
      bool anyUnsupported = false;
      for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
        const auto *func = chunk->getFunction(i);
        if (func && havel::compiler::BytecodeOrcJIT::hasUnsupportedOpcodes(*func)) {
          hasUnsupported[i] = true;
          anyUnsupported = true;
          if (cfg.aotWarnings) {
            warn("AOT: skipping function '{}' - contains async/concurrency opcodes "
                 "not supported in AOT",
                 func->name);
          }
        }
      }

      // Second pass: also skip functions that have CALL instructions if there
      // are any unsupported functions, because CALL is dynamic and we can't
      // guarantee the callee is also AOT-compiled.
      std::vector<bool> shouldSkip = hasUnsupported;
      if (anyUnsupported) {
        for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
          if (shouldSkip[i])
            continue;
          const auto *func = chunk->getFunction(i);
          if (!func)
            continue;
          for (const auto &instr : func->instructions) {
            if (instr.opcode == compiler::OpCode::CALL ||
                instr.opcode == compiler::OpCode::TAIL_CALL ||
                instr.opcode == compiler::OpCode::CALL_METHOD ||
                instr.opcode == compiler::OpCode::CALL_SUPER ||
                instr.opcode == compiler::OpCode::SPREAD_CALL) {
              shouldSkip[i] = true;
              if (cfg.aotWarnings) {
                warn("AOT: skipping function '{}' - calls other functions "
                     "(dynamic dispatch may reach async code)",
                     func->name);
              }
              break;
            }
          }
        }
      }

      bool anyCompiled = false;
      bool mainCompiled = false;
      for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
        const auto *func = chunk->getFunction(i);
        bool skip = shouldSkip[i];
        if (func && !skip) {
          jit->translate(*func, *module);
          anyCompiled = true;
          if (func->name == "__main__") {
            mainCompiled = true;
          }
        }
      }

      if (!anyCompiled || !mainCompiled) {
        if (!anyCompiled) {
          warn("AOT: no functions compiled (all contain or call unsupported opcodes). "
               "Emitting dummy __main__ that exits with message.");
        } else if (!mainCompiled) {
          warn("AOT: entry point '__main__' not compiled (contains or calls unsupported opcodes). "
               "Emitting dummy executable that exits with message.");
        }
      }

      // Verify module
      if (llvm::verifyModule(*module, &llvm::errs())) {
        std::string failPath = "/tmp/havel_aot_verify_fail.ll";
        std::error_code ec;
        llvm::raw_fd_ostream failOut(failPath, ec, llvm::sys::fs::OF_None);
        if (!ec) {
          module->print(failOut, nullptr);
          error("LLVM IR verification failed (dumped to {})", failPath);
        } else {
          error("LLVM IR verification failed");
        }
        return 1;
      }

      // Determine output base path
      std::string aotOutput = cfg.outputPath.empty() ? primaryFile : cfg.outputPath;
      if (aotOutput.size() >= 3 && aotOutput.rfind(".hv") == aotOutput.size() - 3) {
        aotOutput = aotOutput.substr(0, aotOutput.size() - 3);
      }
      // If the user passed an explicit -o OUT with a known artifact extension
      // (.o, .ll, .s, .wasm, .exe), strip it so aotOutput is a true base path.
      // Otherwise, every emit step (.o appended -> .o.o, .ll appended -> .ll.o)
      // double-suffixes the file. Only strip well-known extensions, never
      // arbitrary ones like "ao" or random paths.
      if (!cfg.outputPath.empty()) {
        auto endsWith = [&](const char *ext) {
          size_t n = strlen(ext);
          return aotOutput.size() > n && aotOutput.compare(aotOutput.size() - n, n, ext) == 0;
        };
        if (endsWith(".o"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 2);
        else if (endsWith(".ll"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 3);
        else if (endsWith(".s"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 2);
        else if (endsWith(".wasm"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 5);
        else if (endsWith(".so"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 3);
        else if (endsWith(".exe"))
          aotOutput = aotOutput.substr(0, aotOutput.size() - 4);
      }
      if (aotOutput.empty()) {
        aotOutput = "output";
      }

      if (cfg.emitLLVM) {
        std::string llPath = aotOutput + ".ll";
        std::error_code ec;
        llvm::raw_fd_ostream out(llPath, ec, llvm::sys::fs::OF_None);
        if (ec) {
          error("Cannot open output file: {}", llPath);
          return 1;
        }
        module->print(out, nullptr);
        info("LLVM IR written to: {}", llPath);
      }

      if (cfg.emitAsm || cfg.emitObj || cfg.emitBinary || cfg.emitElf) {
        // Initialize target for native code gen
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();

        std::string targetTripleStr =
            cfg.arch.empty()
                ? mapTargetTripleForOS(cfg.targetOS, llvm::sys::getDefaultTargetTriple())
                : cfg.arch;
        llvm::Triple targetTriple(targetTripleStr);
        module->setTargetTriple(targetTriple);

        std::string err;
        auto target = llvm::TargetRegistry::lookupTarget(targetTriple, err);
        if (!target) {
          error("Cannot find target: {}", err);
          return 1;
        }
        info("AOT Target: {} ({})", target->getName(), targetTripleStr);

        llvm::TargetOptions opt;
        if (cfg.asmSyntax == LaunchConfig::AsmSyntax::INTEL) {
          opt.MCOptions.OutputAsmVariant = 1;
        }

        // Owned: createTargetMachine returns a raw pointer. Leaking it kept
        // its whole subtarget/TTI chain alive (LSan: 677KB indirect leak via
        // X86TargetMachine::getSubtargetImpl), which made every AOT compile
        // exit non-zero in ASAN builds and made hvtest --compare's AOT probe
        // report the column unavailable even in an ENABLE_LLVM build.
        std::unique_ptr<llvm::TargetMachine> targetMachine(target->createTargetMachine(
            targetTriple, llvm::sys::getHostCPUName(), "", opt, llvm::Reloc::PIC_));

        module->setDataLayout(targetMachine->createDataLayout());

        std::string nativeObjPath;

        if (cfg.emitAsm) {
          std::string asmPath = aotOutput + ".s";
          std::error_code ec;
          llvm::raw_fd_ostream out(asmPath, ec, llvm::sys::fs::OF_None);
          if (ec) {
            error("Cannot open output file: {}", asmPath);
            return 1;
          }
          llvm::legacy::PassManager pm;
          if (targetMachine->addPassesToEmitFile(pm, out, nullptr,
                                                 llvm::CodeGenFileType::AssemblyFile)) {
            error("Target '{}' cannot emit assembly", targetTripleStr);
            return 1;
          }
          pm.run(*module);
          info("Assembly written to: {}", asmPath);
        }

        if (cfg.emitObj || cfg.emitBinary || cfg.emitElf) {
          nativeObjPath = aotOutput + ".o";
          std::error_code ec;
          llvm::raw_fd_ostream out(nativeObjPath, ec, llvm::sys::fs::OF_None);
          if (ec) {
            error("Cannot open output file: {}", nativeObjPath);
            return 1;
          }
          llvm::legacy::PassManager pm;
          if (targetMachine->addPassesToEmitFile(pm, out, nullptr,
                                                 llvm::CodeGenFileType::ObjectFile)) {
            error("Target '{}' cannot emit object files", targetTripleStr);
            return 1;
          }
          pm.run(*module);
          info("Object file written to: {}", nativeObjPath);
        }

        const bool coreProfile = (cfg.profile == "core");

        if (cfg.emitBinary) {
          const std::string shExt = sharedLibraryExtensionForOS(cfg.targetOS);
          std::string soPath = aotOutput + shExt;
          std::string linkCmd;
          if (normalizeTargetOS(cfg.targetOS) == "windows") {
            linkCmd = "clang++ -shared \"" + nativeObjPath + "\" -o \"" + soPath + "\"";
          } else if (normalizeTargetOS(cfg.targetOS) == "macos") {
            linkCmd = "clang++ -dynamiclib \"" + nativeObjPath + "\" -o \"" + soPath + "\"";
          } else {
            linkCmd = "clang++ -shared -fPIC \"" + nativeObjPath + "\" -o \"" + soPath + "\"";
          }
          if (!coreProfile) {
            appendLinkLibraries(linkCmd, jit->linkedLibraries());
            if (jit->linkedLibraries().empty()) {
              appendDefaultLlvmLinkLibraries(linkCmd);
            }
            appendDefaultNativeLinkLibraries(linkCmd);
          }
          int linkRc = std::system(linkCmd.c_str());
          if (linkRc != 0) {
            error("Failed to link native shared binary with command: {}", linkCmd);
            return 1;
          }
          info("Native shared binary written to: {}", soPath);
        }

        if (cfg.emitElf) {
          const bool targetWindows = normalizeTargetOS(cfg.targetOS) == "windows";
          std::string binPath = aotOutput + (targetWindows ? ".exe" : "");
          std::string stubPath = aotOutput + "_stub.cpp";

          // Whole-program AOT artifact cache (TODO2.md #9, #26 item 13).
          // The ELF is deterministic from (the serialized chunk's bytecode,
          // the stub template, the link flags, the runtime's identity).
          // Key it content-addressed through the IncrementalDriver's
          // TieredCache: a rebuilt .hvc or a runtime change changes the
          // key, so a stale artifact can never serve; on a hit the ~1-5s
          // stub+link step is skipped. This is the whole-program role the
          // DependencyGraph/TieredCache were built for: the artifact
          // embeds the full program's bytecode tables. The driver and key
          // live at this scope so the post-link store can reach them.
          namespace inc = havel::compiler::incremental;
          std::error_code aotCacheEc;
          const std::string aotCacheRoot = havel::Env::cache() + "/havel/aot";
          std::filesystem::create_directories(aotCacheRoot, aotCacheEc);
          const std::string pipelineFp = havel::compiler::computePipelineFingerprint(
              havel::ModuleLoader::getDefaultCacheDir());
          // Config hash folds in the runtime build id, the ELF target,
          // and the core/full profile: the ELF links the runtime's
          // static libs, so a runtime change must invalidate.
          //
          // The binary's OWN build id (pipelineFp carries the ELF GNU
          // build-id, which changes exactly when the link inputs change)
          // is part of the key too. HAVEL_MODULE_BUILD_ID alone is
          // computed at CONFIGURE time from a fixed ABI-header list, so
          // a change to the AOT link command or the generated stub
          // (both in HavelLauncher.cpp, not an ABI header) left the key
          // unchanged and the cache served a STALE ELF - the rebuilt
          // binary kept the old stub and the old link line.
          const std::string aotConfigHash =
              inc::fingerprintString(std::string(HAVEL_MODULE_BUILD_ID_STR(HAVEL_MODULE_BUILD_ID)) +
                                     ":" + pipelineFp + ":" + normalizeTargetOS(cfg.targetOS) + ":" +
                                     (coreProfile ? "core" : "full"))
                  .value;
          inc::IncrementalConfig aotConfig;
          aotConfig.cache_root = aotCacheRoot;
          aotConfig.compiler_version = pipelineFp + ":" + aotConfigHash;
          inc::IncrementalDriver aotDriver(aotConfig);
          // Source fingerprint: the fresh chunk is deterministic from
          // (combinedCode, compiler, flags), so hashing the source text
          // is equivalent to hashing the chunk and always in scope here.
          const std::string chunkFp = (isBytecode ? *inc::fingerprintFile(primaryFile)
                                                  : inc::fingerprintString(combinedCode))
                                          .value;
          const std::string aotKey = inc::makeCacheKey(chunkFp, "", aotConfigHash);
          {
            if (auto cached = aotDriver.cache()->get(aotKey)) {
              std::error_code writeEc;
              std::filesystem::create_directories(std::filesystem::path(binPath).parent_path(),
                                                  writeEc);
              std::ofstream binOut(binPath, std::ios::binary);
              if (binOut.is_open()) {
                binOut.write(reinterpret_cast<const char *>(cached->data()),
                             static_cast<std::streamsize>(cached->size()));
                binOut.close();
                std::error_code permEc;
                std::filesystem::permissions(binPath,
                                             std::filesystem::perms::owner_all |
                                                 std::filesystem::perms::group_exec |
                                                 std::filesystem::perms::others_exec,
                                             permEc);
                if (!permEc) {
                  info("AOT ELF served from incremental cache ({} bytes, key {})", cached->size(),
                       aotKey.substr(0, 12));
                  return 0;
                }
                error("Failed to make cached AOT executable executable: {}", binPath);
              } else {
                error("Cannot open output file for cached AOT: {}", binPath);
              }
            }
          }

          // Get build directory for module search paths
          std::string buildDir;
          std::string exePath = Env::executable();
          if (!exePath.empty()) {
            buildDir = std::filesystem::path(exePath).parent_path().string();
          }

          info("AOT: generating stub at {}", stubPath);
          {
            std::ofstream stub(stubPath);
            if (!stub) {
              error("Failed to open stub file for writing: {}", stubPath);
              return 1;
            }
            const std::string initSymbol =
                coreProfile ? "havel_vm_init_standalone_core" : "havel_vm_init_standalone";
            const std::string initWithFuncsSymbol =
                coreProfile ? "havel_vm_init_standalone_with_functions_core"
                            : "havel_vm_init_standalone_with_functions";
            if (mainCompiled) {
              // Collect function metadata for closures.
              // IMPORTANT: Include ALL functions (even skipped ones) to preserve
              // original function indices used by CLOSURE opcode.
              std::vector<std::string> funcNames;
              std::vector<uint32_t> funcParamCounts;
              std::vector<uint32_t> funcLocalCounts;
              std::vector<uint32_t> funcUpvalueCounts;
              std::vector<uint32_t> funcIsGenerator;
              std::vector<uint32_t> upvalueIndices;
              std::vector<uint32_t> upvalueCapturesLocal;

              for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
                const auto *func = chunk->getFunction(i);
                if (func) {
                  funcNames.push_back(func->name);
                  funcParamCounts.push_back(func->param_count);
                  funcLocalCounts.push_back(func->local_count);
                  funcUpvalueCounts.push_back(static_cast<uint32_t>(func->upvalues.size()));
                  funcIsGenerator.push_back(func->is_generator ? 1 : 0);
                  for (const auto &uv : func->upvalues) {
                    upvalueIndices.push_back(uv.index);
                    upvalueCapturesLocal.push_back(uv.captures_local ? 1 : 0);
                  }
                } else {
                  // Empty placeholder for null function (shouldn't happen)
                  funcNames.push_back("");
                  funcParamCounts.push_back(0);
                  funcLocalCounts.push_back(0);
                  funcUpvalueCounts.push_back(0);
                  funcIsGenerator.push_back(0);
                }
              }

              // Generate arrays for function metadata
              stub << "#include <cstdint>\n";
              // The AOT binary embeds a full VM (havel_vm_init_standalone*),
              // so runtime source compilation works - but only if the
              // parse+compile pipeline is installed behind the VM's module
              // compiler hook. Without this, eval() (and any runtime
              // `use` of a source module) aborts with
              // "eval(): no compiler available in this runtime".
              // Forward-declared rather than included: the stub is compiled
              // by a bare clang++ invocation with no project include path.
              stub << "namespace havel::compiler { bool registerSourceModuleCompilerHook(); }\n";
              stub << "extern \"C\" uint64_t __main__(void*, uint64_t*, uint32_t);\n";
              stub << "extern \"C\" void* " << initWithFuncsSymbol << "(\n";
              stub << "    const char**, uint32_t,\n";
              stub << "    const char**, uint32_t,\n";
              stub << "    const uint32_t*, const uint32_t*,\n";
              stub << "    const uint32_t*, const uint32_t*,\n";
              stub << "    const uint32_t*, const uint32_t*, uint32_t,\n";
              stub << "    const uint32_t*, const uint64_t*,\n";
              stub << "    const uint32_t*, const uint64_t*, uint32_t,\n";
              stub << "    const char*);\n";
              stub << "int main() {\n";
              // Install the parse+compile pipeline before the VM starts, so
              // eval() and runtime `use` of source modules work in the AOT
              // binary. Mirrors src/main.cpp's startup order.
              stub << "    havel::compiler::registerSourceModuleCompilerHook();\n";
              stub << "    const char* strings[] = {\n";
              const auto &chunkStrings = chunk->getAllStrings();
              for (size_t i = 0; i < chunkStrings.size(); ++i) {
                const std::string &s = chunkStrings[i];
                std::string escaped;
                for (char c : s) {
                  if (c == '"')
                    escaped += "\\\"";
                  else if (c == '\\')
                    escaped += "\\\\";
                  else if (c == '\n')
                    escaped += "\\n";
                  else
                    escaped += c;
                }
                stub << "        \"" << escaped << "\",\n";
              }
              stub << "    };\n";

              // Function names
              stub << "    const char* func_names[] = {\n";
              for (size_t i = 0; i < funcNames.size(); ++i) {
                std::string escaped = funcNames[i];
                for (char &c : escaped) {
                  if (c == '"')
                    c = '\\'; // strings don't have quotes in names
                }
                stub << "        \"" << escaped << "\",\n";
              }
              stub << "    };\n";

              // Function param counts
              stub << "    const uint32_t func_param_counts[] = {\n";
              for (size_t i = 0; i < funcParamCounts.size(); ++i) {
                stub << "        " << funcParamCounts[i] << ",\n";
              }
              stub << "    };\n";

              // Function local counts
              stub << "    const uint32_t func_local_counts[] = {\n";
              for (size_t i = 0; i < funcLocalCounts.size(); ++i) {
                stub << "        " << funcLocalCounts[i] << ",\n";
              }
              stub << "    };\n";

              // Function upvalue counts
              stub << "    const uint32_t func_upvalue_counts[] = {\n";
              for (size_t i = 0; i < funcUpvalueCounts.size(); ++i) {
                stub << "        " << funcUpvalueCounts[i] << ",\n";
              }
              stub << "    };\n";

              // Function is_generator
              stub << "    const uint32_t func_is_generator[] = {\n";
              for (size_t i = 0; i < funcIsGenerator.size(); ++i) {
                stub << "        " << funcIsGenerator[i] << ",\n";
              }
              stub << "    };\n";

              // Upvalue indices
              stub << "    const uint32_t upvalue_indices[] = {\n";
              for (size_t i = 0; i < upvalueIndices.size(); ++i) {
                stub << "        " << upvalueIndices[i] << ",\n";
              }
              stub << "    };\n";

              // Upvalue captures_local
              stub << "    const uint32_t upvalue_captures_local[] = {\n";
              for (size_t i = 0; i < upvalueCapturesLocal.size(); ++i) {
                stub << "        " << upvalueCapturesLocal[i] << ",\n";
              }
              stub << "    };\n";

              // Function constants - serialize for interpreter fallback
              stub << "    // Function constants (serialized)\n";
              stub << "    const uint32_t func_const_counts[] = {\n";
              for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
                const auto *func = chunk->getFunction(i);
                uint32_t count = func ? static_cast<uint32_t>(func->constants.size()) : 0;
                stub << "        " << count << ",\n";
              }
              stub << "    };\n";

              // Flattened constant data: raw bits for each constant
              stub << "    const uint64_t func_const_data[] = {\n";
              for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
                const auto *func = chunk->getFunction(i);
                if (func) {
                  for (const auto &c : func->constants) {
                    stub << "        " << c.rawBits() << ",\n";
                  }
                }
              }
              stub << "    };\n";

              // Function instructions - serialize for interpreter fallback
              stub << "    // Function instructions (serialized)\n";
              stub << "    const uint32_t func_instr_counts[] = {\n";
              for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
                const auto *func = chunk->getFunction(i);
                uint32_t count = func ? static_cast<uint32_t>(func->instructions.size()) : 0;
                stub << "        " << count << ",\n";
              }
              stub << "    };\n";

              // Flattened instruction data: [opcode, num_operands, operand1, operand2, ...] for
              // each instruction
              stub << "    const uint64_t func_instr_data[] = {\n";
              for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
                const auto *func = chunk->getFunction(i);
                if (func) {
                  for (const auto &instr : func->instructions) {
                    stub << "        " << static_cast<uint32_t>(instr.opcode) << ",\n";
                    stub << "        " << instr.operands.size() << ",\n";
                    for (const auto &op : instr.operands) {
                      stub << "        " << op.rawBits() << ",\n";
                    }
                  }
                }
              }
              stub << "    };\n";

              std::string escapedBuildDir;
              escapedBuildDir.reserve(buildDir.size() * 2);
              for (char c : buildDir) {
                if (c == '"' || c == '\\')
                  escapedBuildDir += '\\';
                escapedBuildDir += c;
              }

              stub << "    void* vm = " << initWithFuncsSymbol << "(strings, "
                   << chunkStrings.size() << ",\n";
              stub << "        func_names, " << funcNames.size() << ",\n";
              stub << "        func_param_counts, func_local_counts,\n";
              stub << "        func_upvalue_counts, func_is_generator,\n";
              stub << "        upvalue_indices, upvalue_captures_local, " << upvalueIndices.size()
                   << ",\n";
              stub << "        func_const_counts, func_const_data,\n";
              stub << "        func_instr_counts, func_instr_data, " << chunk->getFunctionCount()
                   << ",\n";
              stub << "        \"" << escapedBuildDir << "\");\n";
              stub << "    uint64_t dummy_args[1024];\n";
              stub << "    for(int i=0; i<1024; ++i) dummy_args[i] = "
                      "0x7ffb000000000000ULL;\n";
              stub << "    __main__(vm, dummy_args, 0);\n";
              stub << "    return 0;\n";
              stub << "}\n";
            } else {
              // Entry point not compiled - emit a dummy main that prints message
              stub << "#include <cstdio>\n"
                   << "int main() {\n"
                   << "    fprintf(stderr, \"AOT: entry point '__main__' not compiled (contains or "
                      "calls unsupported opcodes). Run with interpreter.\\n\");\n"
                   << "    return 0;\n"
                   << "}\n";
            }
          }

          std::string linkCmd;
          if (targetWindows) {
            linkCmd =
                "clang++ \"" + stubPath + "\" \"" + nativeObjPath + "\" -o \"" + binPath + "\"";
          } else {
            linkCmd = "clang++ -flto -fuse-ld=lld \"" + stubPath + "\" \"" + nativeObjPath +
                      "\" -o \"" + binPath + "\" -Wl,--export-dynamic";
            std::string exePath = Env::executable();
            std::string libDir;
            if (!exePath.empty()) {
              libDir = std::filesystem::path(exePath).parent_path().string();
              linkCmd += " -L\"" + libDir + "\"";
            }
            if (coreProfile) {
              // The core shim's havel_vm_init_standalone_core path calls
              // into the host API (createHostContext, initializeServiceRegistry,
              // IO::IO, HotkeyManager, ...). Those live in libhavel_core.a,
              // so the core profile needs it too - without it the link
              // fails with a wall of undefined havel:: symbols.
              linkCmd += " -lhavel_aot_core_shim -lhavel_lang_core -lhavel_core";
              // The runtime still references the ORC JIT constructor and the
              // cranelift backend shim (hclb_*), both excluded from
              // libhavel_lang_core's source list. Pull them from the
              // compiler archive and the cranelift backend archive.
              linkCmd += " -lhavel_compiler";
              if (!libDir.empty()) {
                linkCmd += " -L\"" + libDir + "/cranelift-backend\"";
              }
              linkCmd += " -lhavel_cranelift_backend";
            } else {
              // The full profile links the SAME archives the havel
              // executable links: havel_lang is an INTERFACE umbrella
              // (CMakeLists.txt:2846) expanding to havel_runtime +
              // havel_compiler, so it has no archive of its own and
              // "-lhavel_lang" fails with "unable to find library".
              // libhavel_core.a supplies the host API symbols the AOT
              // stub's havel_vm_init_standalone* path needs.
              linkCmd += " -lhavel_runtime -lhavel_compiler -lhavel_core";
              // The cranelift backend archive carries hclb_* (the JIT
              // backend shim); without it the link fails on
              // hclb_create_with_symbols and friends. It lives in a
              // subdirectory of the build tree, so add that directory to
              // the search path rather than hardcoding a relative path
              // (the link runs with an arbitrary cwd).
              if (!libDir.empty()) {
                linkCmd += " -L\"" + libDir + "/cranelift-backend\"";
              }
              linkCmd += " -lhavel_cranelift_backend";
              // havel_modules is a static archive only when module plugins
              // are disabled (CMakeLists.txt:1057-1060). With
              // ENABLE_MODULE_PLUGINS=ON, havel_modules is an INTERFACE
              // target - no libhavel_modules.a archive is produced. Linking
              // against the missing archive fails the entire
              // --full-aot executable step.
#ifndef ENABLE_MODULE_PLUGINS
              linkCmd += " -lhavel_modules";
#endif
#if defined(ENABLE_QT_UI_BACKEND) || defined(HAVE_QT_EXTENSION)
              linkCmd += " -lhavel_gui";
#endif
            }
          }
          appendLinkLibraries(linkCmd, jit->linkedLibraries());
          if (jit->linkedLibraries().empty()) {
            appendDefaultLlvmLinkLibraries(linkCmd);
          }
          appendDefaultNativeLinkLibraries(linkCmd);
          int linkRc = std::system(linkCmd.c_str());
          if (linkRc != 0) {
            error("Failed to link native AOT executable with command: {}", linkCmd);
            // std::filesystem::remove(stubPath);
            return 1;
          }
          info("Native AOT executable written to: {}", binPath);

          // Store the ELF in the incremental cache (TODO2.md #9, #26 item
          // 13): the next build with the same source/config serves it and
          // skips the stub+link step. The key already folds in the source
          // fingerprint and the runtime identity, so a rebuilt .hvc or a
          // runtime change produces a different key and this entry
          // simply stops being consulted.
          {
            std::ifstream elfIn(binPath, std::ios::binary);
            if (elfIn.is_open()) {
              std::vector<uint8_t> elfBytes((std::istreambuf_iterator<char>(elfIn)), {});
              elfIn.close();
              inc::CacheEntryMeta meta;
              meta.key = aotKey;
              meta.fingerprint = chunkFp;
              meta.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
              meta.size_bytes = elfBytes.size();
              meta.opt_level = 0;
              meta.target_arch = normalizeTargetOS(cfg.targetOS);
              meta.ir_version = "1.0";
              meta.compiler_version = aotConfig.compiler_version;
              aotDriver.cache()->put(aotKey, elfBytes, meta);
              info("AOT ELF stored in incremental cache (key {})", aotKey.substr(0, 12));
            }
          }
        }
      }

      if (cfg.emitWasm) {
        std::string targetTripleStr = "wasm32-unknown-unknown";
        llvm::Triple targetTriple(targetTripleStr);
        module->setTargetTriple(targetTriple);

        std::string err;
        auto target = llvm::TargetRegistry::lookupTarget(targetTriple, err);
        if (!target) {
          error("Cannot find WebAssembly target: {}", err);
          return 1;
        }

        llvm::TargetOptions opt;
        // Owned: same LSan rationale as the native path above.
        std::unique_ptr<llvm::TargetMachine> targetMachine(
            target->createTargetMachine(targetTriple, "generic", "", opt, llvm::Reloc::PIC_));

        module->setDataLayout(targetMachine->createDataLayout());

        std::string wasmPath = aotOutput + ".wasm";
        std::error_code ec;
        llvm::raw_fd_ostream out(wasmPath, ec, llvm::sys::fs::OF_None);
        if (ec) {
          error("Cannot open output file: {}", wasmPath);
          return 1;
        }
        llvm::legacy::PassManager pm;
        if (targetMachine->addPassesToEmitFile(pm, out, nullptr,
                                               llvm::CodeGenFileType::ObjectFile)) {
          error("Target '{}' cannot emit WebAssembly object", targetTripleStr);
          return 1;
        }
        pm.run(*module);
        info("WebAssembly binary written to: {}", wasmPath);
      }

      return 0;
    }
  }
#else
  if (cfg.emitLLVM || cfg.emitAsm || cfg.emitObj || cfg.emitWasm || cfg.emitBinary) {
    error("AOT compilation requires LLVM support. Rebuild with ENABLE_LLVM=ON");
    return 1;
  }
#endif

  // Serialize and write bytecode. Pass the source path so the .hvc
  // embeds the source size + sha256: the cache-reuse gate above
  // validates this hash against the live source, making reuse immune
  // to mtime-only staleness (GLBS trailer appends rewrite the .hvc
  // and bump its mtime without recompiling). The build's strict
  // resolution setting is stamped (version-6 header) so cache readers
  // can require an exact compile-option match.
  havel::compiler::ValueSerializer serializer;
  auto data = serializer.serializeChunk(
      *chunk, primaryFile,
      havel::compiler::computePipelineFingerprint(havel::ModuleLoader::getDefaultCacheDir()),
      cfg.strictSemantics, false);

  info("Serialization complete, {} bytes", data.size());

  auto writeAtomically = [&](const std::string &targetPath,
                             const std::vector<uint8_t> &bytes) -> bool {
    std::string tempPath = targetPath + ".tmp." +
                           std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::ofstream outFile(tempPath, std::ios::binary);
    if (!outFile.is_open()) {
      error("Cannot open temporary output file: {}", tempPath);
      return false;
    }
    outFile.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (!outFile.good()) {
      error("Failed to write output file: {}", tempPath);
      std::error_code ec;
      std::filesystem::remove(tempPath, ec);
      return false;
    }
    outFile.close();

    std::error_code ec;
    std::filesystem::rename(tempPath, targetPath, ec);
    if (ec) {
      // Cross-device rename failed, fall back to copy + remove
      if (ec == std::errc::cross_device_link) {
        std::ifstream src(tempPath, std::ios::binary);
        std::ofstream dst(targetPath, std::ios::binary);
        if (src && dst) {
          dst << src.rdbuf();
          if (!dst.good()) {
            error("Failed to copy output file: {}", targetPath);
            std::filesystem::remove(tempPath, ec);
            return false;
          }
          dst.close();
        } else {
          error("Failed to copy output file: {}", targetPath);
          std::filesystem::remove(tempPath, ec);
          return false;
        }
        std::filesystem::remove(tempPath, ec);
      } else {
        error("Failed to rename temporary file to output: {}", ec.message());
        std::filesystem::remove(tempPath, ec);
        return false;
      }
    }
    return true;
  };

  if (!writeAtomically(outputPath, data)) {
    return 1;
  }

  const auto writeCompanionCache = [&](const std::string &path) {
    if (path.empty()) {
      return;
    }
    std::string cachePath = companionCachePath(path);
    if (cachePath == outputPath) {
      return; // already written as the build output
    }
    if (!writeAtomically(cachePath, data)) {
      warn("Failed to write bytecode cache file: {}", cachePath);
      return;
    }
    info("Bytecode cache written to: {}", cachePath);
  };

  writeCompanionCache(primaryFile);

  info("Build successful: {} ({} bytes)", outputPath, data.size());
  return 0;
}

int HavelLauncher::diffPipeline(const havel::init::LaunchConfig &cfg) {
  namespace fs = std::filesystem;
  std::string currentPath = cfg.vmConfig.self_hosted_modules_path;
  if (currentPath.empty()) {
    try {
      auto exePath = fs::read_symlink("/proc/self/exe");
      currentPath = (exePath.parent_path().parent_path() / "out").string();
    } catch (...) {
      currentPath = "./out";
    }
  }
  const std::string &baselinePath = cfg.diffPipelinePath;

  auto collectHvc = [](const fs::path &dir) -> std::map<std::string, std::vector<uint8_t>> {
    std::map<std::string, std::vector<uint8_t>> files;
    if (!fs::exists(dir))
      return files;
    for (auto &entry : fs::recursive_directory_iterator(dir)) {
      if (!entry.is_regular_file())
        continue;
      auto ext = entry.path().extension().string();
      if (ext != ".hvc")
        continue;
      auto rel = fs::relative(entry.path(), dir).string();
      std::ifstream f(entry.path(), std::ios::binary);
      std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
      files[rel] = std::move(data);
    }
    return files;
  };

  info("Diffing pipeline: current=out({}), baseline={}", currentPath, baselinePath);
  auto current = collectHvc(currentPath);
  auto baseline = collectHvc(baselinePath);

  int added = 0, removed = 0, changed = 0, unchanged = 0;

  for (auto &[name, data] : current) {
    auto it = baseline.find(name);
    if (it == baseline.end()) {
      info("+ {}", name);
      added++;
    } else if (data != it->second) {
      info("~ {}", name);
      changed++;
    } else {
      unchanged++;
    }
  }
  for (auto &[name, data] : baseline) {
    if (current.find(name) == current.end()) {
      info("- {}", name);
      removed++;
    }
  }

  info("Pipeline diff: {} added, {} removed, {} changed, {} unchanged", added, removed, changed,
       unchanged);
  return (added || removed || changed) ? 1 : 0;
}

// DEBUG
// #include <iostream>  // Moved to top of file

} // namespace havel::init
