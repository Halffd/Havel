#include "Pipeline.hpp"
#include "../../../utils/Logger.hpp"
#include "../../../utils/StartupTiming.hpp"

#include "../../errors/ErrorSystem.h"
#include "lexer/Lexer.hpp"
#include "../../parser/Parser.h"
#include "../../utils/ErrorPrinter.hpp"
#include "../semantic/TypeChecker.hpp"
#include "../semantic/SemanticAnalyzer.hpp"
#include "../vm/VM.hpp"
#include "ModuleGlobals.hpp"
#include "../../runtime/concurrency/Scheduler.hpp"
#include "ByteCompiler.hpp"
#include "OptimizerDriver.hpp"
#include "../runtime/RuntimeSupport.hpp"

#include "../../stdlib/RuntimeErrorTracker.hpp"
#include "../../runtime/ModuleLoader.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <utility>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <tuple>

// Macro for throwing errors with source location info
// Reports to unified ErrorReporter before throwing
#ifndef COMPILER_THROW
#define COMPILER_THROW(msg)                                                    \
  do {                                                                         \
    ::havel::errors::ErrorReporter::instance().report(                         \
        HAVEL_ERROR(::havel::errors::ErrorStage::Compiler, msg));              \
    throw std::runtime_error(std::string(msg) + " [" + __FILE__ + ":" +        \
                             std::to_string(__LINE__) + "]");                  \
  } while (0)
#endif

namespace havel::compiler {

namespace {
static const std::initializer_list<const char*> stdModuleGlobals = {
    "fs", "shell", "app", "bc", "readline", "string", "time", "display",
    "window", "process", "math", "array", "type", "ffi", "bit", "sys",
    "object", "hotkey", "io", "state", "gui", "image", "ocr", "audio",
    "setFlag", "isOn", "dumpBytecodeSummary", "dumpBytecode", "traceBytecode"
};

std::string bindingKindName(ResolvedBindingKind kind) {
  switch (kind) {
  case ResolvedBindingKind::Local:
    return "Local";
  case ResolvedBindingKind::Upvalue:
    return "Upvalue";
  case ResolvedBindingKind::Global:
    return "Global";
  case ResolvedBindingKind::Function:
    return "Function";
  case ResolvedBindingKind::HostFunction:
    return "HostFunction";
  case ResolvedBindingKind::ClassMember:
    return "ClassMember";
  }
  return "Unknown";
}

// Load the modules a script's `use x` statements name, BEFORE the semantic
// pass. Lazy modules only register their functions when loaded, so bare
// calls to their exports (regex_match, regex_escape, ...) are unknown to
// strict-mode resolution unless the module loads first - the same load the
// IMPORT opcode performs at runtime, just earlier, so the names are in
// knownGlobals by the time the resolver runs.
//
// ensureModuleLoaded, NOT loadModule: loadModule gives the module a fresh
// scope with globals.clear(), which would wipe the init-established global
// state (math's sidecar constants, namespace objects) - observed as
// physics/random smoke tests losing math.C. ensureModuleLoaded runs the lazy
// initFn (plugin register_fn), which only registers host functions.
// Without a VM there is nothing to load against; the runtime IMPORT still
// handles those paths.
void loadUseStatementModules(const ast::Program &program,
                             const PipelineOptions &options) {
  if (!options.vm_override) {
    return;
  }
  for (const auto &stmt : program.body) {
    if (stmt->kind != ast::NodeType::UseStatement) {
      continue;
    }
    const auto &use = static_cast<const ast::UseStatement &>(*stmt);
    if (use.isFileImport) {
      continue;
    }
    for (const auto &moduleName : use.moduleNames) {
      options.vm_override->ensureModuleLoaded(moduleName);
    }
  }
}

std::string sanitizeFileStem(const std::string &value) {
  if (value.empty()) {
    return "unit";
  }

  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      out.push_back(c);
      continue;
    }
    out.push_back('_');
  }
  return out;
}

[[maybe_unused]] std::string
displayNameForUnit(const std::string &compile_unit_name) {
  return compile_unit_name.empty() ? "<memory>" : compile_unit_name;
}

std::string sourceLineAt(const std::string &source, size_t one_based_line) {
  if (one_based_line == 0) {
    return {};
  }
  std::istringstream stream(source);
  std::string line;
  size_t current = 1;
  while (std::getline(stream, line)) {
    if (current == one_based_line) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      for (char &ch : line) {
        if (!std::isprint(static_cast<unsigned char>(ch))) {
          ch = ' ';
        }
      }
      return line;
    }
    ++current;
  }
  return {};
}

[[maybe_unused]] std::string formatCaretLine(size_t column, size_t length,
                                             const std::string &annotation) {
  const size_t safe_col = std::max<size_t>(1, column);
  const size_t safe_len = std::max<size_t>(1, length);
  std::string out = "   | ";
  out.append(safe_col - 1, ' ');
  out.append(safe_len, '^');
  if (!annotation.empty()) {
    out += " ";
    out += annotation;
  }
  return out;
}

std::string formatDiagnostic(const std::string &kind,
                             const std::string &message,
                             const std::string &compile_unit_name,
                             const std::string &source, size_t line,
                             size_t column, size_t length,
                             const std::string &annotation = "") {
  std::string file_path =
      compile_unit_name.empty() ? "<memory>" : compile_unit_name;
  std::string source_line = sourceLineAt(source, line);
  return ::havel::ErrorPrinter::formatError(
      kind, message + (annotation.empty() ? "" : " (" + annotation + ")"),
      file_path, line, column, length, source_line);
}

std::string enrichRuntimeError(const std::string &runtime_error,
                               const std::string &compile_unit_name,
                               const std::string &source) {
  static const std::regex at_re(R"((.*) at ([0-9]+):([0-9]+))");
  std::smatch match;
  if (!std::regex_match(runtime_error, match, at_re) || match.size() < 4) {
    return runtime_error;
  }

  const std::string message = match[1].str();
  const size_t line = static_cast<size_t>(std::stoul(match[2].str()));
  const size_t column = static_cast<size_t>(std::stoul(match[3].str()));

  std::string file_path =
      compile_unit_name.empty() ? "<memory>" : compile_unit_name;
  std::string source_line = sourceLineAt(source, line);

  return ::havel::ErrorPrinter::formatError("Runtime Error", message, file_path,
                                            line, column, 1, source_line);
}

std::string formatResolverSnapshot(const LexicalResolutionResult &resolution) {
  std::ostringstream out;
  out << "[resolver.bindings]\n";
  std::vector<std::tuple<std::string, ResolvedBindingKind, uint32_t, uint32_t>>
      bindings;
  bindings.reserve(resolution.identifier_bindings.size());
  for (const auto &[identifier, binding] : resolution.identifier_bindings) {
    if (!identifier) {
      continue;
    }
    bindings.emplace_back(identifier->symbol, binding.kind, binding.slot,
                          binding.scope_distance);
  }
  std::sort(bindings.begin(), bindings.end(),
            [](const auto &lhs, const auto &rhs) {
              return std::get<0>(lhs) < std::get<0>(rhs);
            });
  for (const auto &[symbol, kind, slot, distance] : bindings) {
    out << symbol << " => kind=" << bindingKindName(kind) << ", slot=" << slot
        << ", distance=" << distance << "\n";
  }

  out << "\n[resolver.declarations]\n";
  std::vector<std::pair<std::string, uint32_t>> declarations;
  declarations.reserve(resolution.declaration_slots.size());
  for (const auto &[identifier, slot] : resolution.declaration_slots) {
    if (!identifier) {
      continue;
    }
    declarations.emplace_back(identifier->symbol, slot);
  }
  std::sort(
      declarations.begin(), declarations.end(),
      [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
  for (const auto &[symbol, slot] : declarations) {
    out << symbol << " => slot=" << slot << "\n";
  }

  out << "\n[resolver.upvalues]\n";
  std::vector<std::pair<std::string, std::vector<UpvalueDescriptor>>> captures;
  captures.reserve(resolution.function_upvalues.size());
  for (const auto &[function, vars] : resolution.function_upvalues) {
    const std::string fn =
        (function && function->name) ? function->name->symbol : "<anonymous>";
    captures.emplace_back(fn, vars);
  }
  std::sort(
      captures.begin(), captures.end(),
      [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
  for (const auto &[fn, vars] : captures) {
    out << fn << " => [";
    for (size_t i = 0; i < vars.size(); ++i) {
      if (i > 0) {
        out << ", ";
      }
      out << "{index=" << vars[i].index
          << ", local=" << (vars[i].captures_local ? "true" : "false") << "}";
    }
    out << "]\n";
  }

  return out.str();
}

std::string formatValue(const Value &value) {
  if (value.isNull()) {
    return "null";
  }
  if (value.isBool()) {
    return value.asBool() ? "true" : "false";
  }
  if (value.isInt()) {
    return std::to_string(value.asInt());
  }
  if (value.isDouble()) {
    return std::to_string(value.asDouble());
  }
  if (value.isStringValId()) {
    return "str[" + std::to_string(value.asStringValId()) + "]";
  }
  if (value.isFunctionObjId()) {
    return "fn[" + std::to_string(value.asFunctionObjId()) + "]";
  }
  if (value.isClosureId()) {
    return "closure[" + std::to_string(value.asClosureId()) + "]";
  }
  if (value.isArrayId()) {
    return "array[" + std::to_string(value.asArrayId()) + "]";
  }
  if (value.isObjectId()) {
    return "object[" + std::to_string(value.asObjectId()) + "]";
  }
  if (value.isSetId()) {
    return "set[" + std::to_string(value.asSetId()) + "]";
  }
  if (value.isHostFuncId()) {
    return "hostfn[" + std::to_string(value.asHostFuncId()) + "]";
  }
  return "<unknown>";
}


std::string formatBytecodeSnapshot(const BytecodeChunk &chunk) {
  std::ostringstream out;
  for (const auto &function : chunk.getAllFunctions()) {
    out << "fn " << function.name << "(params=" << function.param_count
        << ", locals=" << function.local_count << ")";
    if (!function.param_names.empty()) {
      out << " // params: ";
      for (size_t p = 0; p < function.param_names.size(); ++p) {
        if (p > 0)
          out << ", ";
        out << function.param_names[p];
        if (p < function.default_values.size() && function.default_values[p]) {
          out << "=" << formatValue(*function.default_values[p]);
        }
      }
    }
    if (!function.upvalues.empty()) {
      out << " // upvalues: " << function.upvalues.size();
    }
    if (function.is_generator) {
      out << " // generator";
    }
    out << "\n";

    // Collect try/catch block ranges
    std::vector<std::pair<size_t, size_t>> tryBlocks;
    for (size_t i = 0; i < function.instructions.size(); ++i) {
      if (function.instructions[i].opcode == OpCode::TRY_ENTER) {
        for (size_t j = i + 1; j < function.instructions.size(); ++j) {
          if (function.instructions[j].opcode == OpCode::TRY_EXIT) {
            tryBlocks.emplace_back(i, j);
            break;
          }
        }
      }
    }

    for (size_t i = 0; i < function.instructions.size(); ++i) {
      // Mark try/catch ranges
      for (const auto &[try_start, try_end] : tryBlocks) {
        if (i == try_start)
          out << "  ┌─ try ─\n";
      }

      out << "  " << i << ": " << opcodeName(function.instructions[i].opcode);
      for (size_t j = 0; j < function.instructions[i].operands.size(); ++j) {
        const auto &op = function.instructions[i].operands[j];
        out << (j == 0 ? " " : ", ");
        if (op.isStringValId()) {
          out << "str[" << op.asStringValId() << "]=\""
              << chunk.getString(op.asStringValId()) << "\"";
        } else {
          out << formatValue(op);
        }
      }
      if (function.instructions[i].location) {
        const auto &loc = *function.instructions[i].location;
        out << " @" << loc.line << ":" << loc.column;
      }
      out << "\n";

      for (const auto &[try_start, try_end] : tryBlocks) {
        if (i == try_end)
          out << "  └─ end try ─\n";
      }
    }

    if (!function.constants.empty()) {
      out << " constants:\n";
      for (size_t c = 0; c < function.constants.size(); ++c) {
        const auto &cv = function.constants[c];
        if (cv.isStringValId()) {
          out << "  [" << c << "] \"" << chunk.getString(cv.asStringValId())
              << "\"\n";
        } else {
          out << "  [" << c << "] " << formatValue(cv) << "\n";
        }
      }
    }
  }
  return out.str();
}
} // namespace

std::string opcodeName(OpCode opcode) {
  switch (opcode) {
  case OpCode::LOAD_CONST:
    return "LOAD_CONST";
  case OpCode::LOAD_GLOBAL:
    return "LOAD_GLOBAL";
  case OpCode::STORE_GLOBAL:
    return "STORE_GLOBAL";
  case OpCode::STORE_IMMUT_GLOBAL:
    return "STORE_IMMUT_GLOBAL";
  case OpCode::LOAD_VAR:
    return "LOAD_VAR";
  case OpCode::STORE_VAR:
    return "STORE_VAR";
  case OpCode::STORE_IMMUT_VAR:
    return "STORE_IMMUT_VAR";
  case OpCode::LOAD_UPVALUE:
    return "LOAD_UPVALUE";
  case OpCode::STORE_UPVALUE:
    return "STORE_UPVALUE";
  case OpCode::POP:
    return "POP";
  case OpCode::DUP:
    return "DUP";
  case OpCode::SWAP:
    return "SWAP";
  case OpCode::PUSH_NULL:
    return "PUSH_NULL";
  case OpCode::ADD:
    return "ADD";
  case OpCode::SUB:
    return "SUB";
  case OpCode::MUL:
    return "MUL";
  case OpCode::DIV:
    return "DIV";
  case OpCode::INT_DIV:
    return "INT_DIV";
  case OpCode::DIVMOD:
    return "DIVMOD";
  case OpCode::REMAINDER:
    return "REMAINDER";
  case OpCode::MOD:
    return "MOD";
  case OpCode::POW:
    return "POW";
  case OpCode::ADD_ASSIGN:
    return "ADD_ASSIGN";
  case OpCode::SUB_ASSIGN:
    return "SUB_ASSIGN";
  case OpCode::MUL_ASSIGN:
    return "MUL_ASSIGN";
  case OpCode::DIV_ASSIGN:
    return "DIV_ASSIGN";
  case OpCode::INT_DIV_ASSIGN:
    return "INT_DIV_ASSIGN";
  case OpCode::REMAINDER_ASSIGN:
    return "REMAINDER_ASSIGN";
  case OpCode::MOD_ASSIGN:
    return "MOD_ASSIGN";
  case OpCode::POW_ASSIGN:
    return "POW_ASSIGN";
  case OpCode::BITWISE_AND_ASSIGN:
    return "BITWISE_AND_ASSIGN";
  case OpCode::BITWISE_OR_ASSIGN:
    return "BITWISE_OR_ASSIGN";
  case OpCode::BITWISE_XOR_ASSIGN:
    return "BITWISE_XOR_ASSIGN";
  case OpCode::SHIFT_LEFT_ASSIGN:
    return "SHIFT_LEFT_ASSIGN";
  case OpCode::SHIFT_RIGHT_ASSIGN:
    return "SHIFT_RIGHT_ASSIGN";
  case OpCode::INCLOCAL:
    return "INCLOCAL";
  case OpCode::DECLOCAL:
    return "DECLOCAL";
  case OpCode::INCLOCAL_POST:
    return "INCLOCAL_POST";
  case OpCode::DECLOCAL_POST:
    return "DECLOCAL_POST";
  case OpCode::EQ:
    return "EQ";
  case OpCode::NEQ:
    return "NEQ";
  case OpCode::IS:
    return "IS";
  case OpCode::LT:
    return "LT";
  case OpCode::LTE:
    return "LTE";
  case OpCode::GT:
    return "GT";
  case OpCode::GTE:
    return "GTE";
  case OpCode::AND:
    return "AND";
  case OpCode::OR:
    return "OR";
  case OpCode::NOT:
    return "NOT";
  case OpCode::NEGATE:
    return "NEGATE";
  case OpCode::IS_NULL:
    return "IS_NULL";
  case OpCode::LENGTH:
    return "LENGTH";
  case OpCode::JUMP:
    return "JUMP";
  case OpCode::JUMP_IF_FALSE:
    return "JUMP_IF_FALSE";
  case OpCode::JUMP_IF_TRUE:
    return "JUMP_IF_TRUE";
  case OpCode::JUMP_IF_NULL:
    return "JUMP_IF_NULL";
  case OpCode::CALL:
    return "CALL";
  case OpCode::CALL_DYN:
    return "CALL_DYN";
  case OpCode::CALL_SPREAD:
    return "CALL_SPREAD";
  case OpCode::TAIL_CALL:
    return "TAIL_CALL";
  case OpCode::CALL_METHOD:
    return "CALL_METHOD";
  case OpCode::CALL_METHOD_SPREAD:
    return "CALL_METHOD_SPREAD";
  case OpCode::RETURN:
    return "RETURN";
  case OpCode::TRY_ENTER:
    return "TRY_ENTER";
  case OpCode::TRY_EXIT:
    return "TRY_EXIT";
  case OpCode::LOAD_EXCEPTION:
    return "LOAD_EXCEPTION";
  case OpCode::THROW:
    return "THROW";
  case OpCode::DEFINE_FUNC:
    return "DEFINE_FUNC";
  case OpCode::CLOSURE:
    return "CLOSURE";
  case OpCode::ARRAY_NEW:
    return "ARRAY_NEW";
  case OpCode::ARRAY_GET:
    return "ARRAY_GET";
  case OpCode::ARRAY_SET:
    return "ARRAY_SET";
  case OpCode::ARRAY_DEL:
    return "ARRAY_DEL";
  case OpCode::ARRAY_PUSH:
    return "ARRAY_PUSH";
  case OpCode::ARRAY_LEN:
    return "ARRAY_LEN";
  case OpCode::ARRAY_FREEZE:
    return "ARRAY_FREEZE";
  case OpCode::SET_SET:
    return "SET_SET";
  case OpCode::SET_DEL:
    return "SET_DEL";
  case OpCode::ITER_NEW:
    return "ITER_NEW";
  case OpCode::ITER_NEXT:
    return "ITER_NEXT";
  case OpCode::RANGE_NEW:
    return "RANGE_NEW";
  case OpCode::RANGE_STEP_NEW:
    return "RANGE_STEP_NEW";

  case OpCode::ENUM_NEW:
    return "ENUM_NEW";
  case OpCode::ENUM_TAG:
    return "ENUM_TAG";
  case OpCode::ENUM_PAYLOAD:
    return "ENUM_PAYLOAD";
  case OpCode::ENUM_MATCH:
    return "ENUM_MATCH";
  case OpCode::OBJECT_KEYS:
    return "OBJECT_KEYS";
  case OpCode::OBJECT_VALUES:
    return "OBJECT_VALUES";
  case OpCode::OBJECT_ENTRIES:
    return "OBJECT_ENTRIES";
  case OpCode::OBJECT_HAS:
    return "OBJECT_HAS";
  case OpCode::OBJECT_DELETE:
    return "OBJECT_DELETE";
  case OpCode::OBJECT_GET_RAW:
    return "OBJECT_GET_RAW";
  case OpCode::ARRAY_POP:
    return "ARRAY_POP";
  case OpCode::ARRAY_HAS:
    return "ARRAY_HAS";
  case OpCode::ARRAY_FIND:
    return "ARRAY_FIND";
  case OpCode::ARRAY_MAP:
    return "ARRAY_MAP";
  case OpCode::ARRAY_FILTER:
    return "ARRAY_FILTER";
  case OpCode::ARRAY_REDUCE:
    return "ARRAY_REDUCE";
  case OpCode::ARRAY_FOREACH:
    return "ARRAY_FOREACH";
  case OpCode::STRING_LEN:
    return "STRING_LEN";
  case OpCode::STRING_UPPER:
    return "STRING_UPPER";
  case OpCode::STRING_LOWER:
    return "STRING_LOWER";
  case OpCode::STRING_TRIM:
    return "STRING_TRIM";
  case OpCode::STRING_SUB:
    return "STRING_SUB";
  case OpCode::STRING_FIND:
    return "STRING_FIND";
  case OpCode::STRING_HAS:
    return "STRING_HAS";
  case OpCode::STRING_STARTS:
    return "STRING_STARTS";
  case OpCode::STRING_ENDS:
    return "STRING_ENDS";
  case OpCode::STRING_SPLIT:
    return "STRING_SPLIT";
  case OpCode::STRING_REPLACE:
    return "STRING_REPLACE";
  case OpCode::STRING_PROMOTE:
    return "STRING_PROMOTE";
  case OpCode::SET_NEW:
    return "SET_NEW";
  case OpCode::OBJECT_NEW:
    return "OBJECT_NEW";
  case OpCode::OBJECT_NEW_UNSORTED:
    return "OBJECT_NEW_UNSORTED";
  case OpCode::OBJECT_GET:
    return "OBJECT_GET";
  case OpCode::OBJECT_SET:
    return "OBJECT_SET";
  case OpCode::STRING_CONCAT:
    return "STRING_CONCAT";
  case OpCode::SPREAD:
    return "SPREAD";
  case OpCode::SPREAD_CALL:
    return "SPREAD_CALL";
  case OpCode::AS_TYPE:
    return "AS_TYPE";
  case OpCode::TO_INT:
    return "TO_INT";
  case OpCode::TO_FLOAT:
    return "TO_FLOAT";
  case OpCode::TO_STRING:
    return "TO_STRING";
  case OpCode::TO_BOOL:
    return "TO_BOOL";
  case OpCode::TYPE_OF:
    return "TYPE_OF";
  case OpCode::PRINT:
    return "PRINT";
  case OpCode::DEBUG:
    return "DEBUG";
  case OpCode::CLASS_NEW:
    return "CLASS_NEW";
  case OpCode::CLASS_GET_FIELD:
    return "CLASS_GET_FIELD";
  case OpCode::CLASS_SET_FIELD:
    return "CLASS_SET_FIELD";
  case OpCode::LOAD_CLASS_PROTO:
    return "LOAD_CLASS_PROTO";
  case OpCode::CALL_SUPER:
    return "CALL_SUPER";
  case OpCode::IMPORT:
    return "IMPORT";
  case OpCode::IMPORT_WILDCARD:
    return "IMPORT_WILDCARD";
  case OpCode::STRUCT_NEW:
    return "STRUCT_NEW";
  case OpCode::STRUCT_GET:
    return "STRUCT_GET";
  case OpCode::STRUCT_SET:
    return "STRUCT_SET";
  case OpCode::PROT_CHECK:
    return "PROT_CHECK";
  case OpCode::PROT_CAST:
    return "PROT_CAST";
  case OpCode::THREAD_SPAWN:
    return "THREAD_SPAWN";
  case OpCode::THREAD_JOIN:
    return "THREAD_JOIN";
  case OpCode::THREAD_SEND:
    return "THREAD_SEND";
  case OpCode::THREAD_RECEIVE:
    return "THREAD_RECEIVE";
  case OpCode::INTERVAL_START:
    return "INTERVAL_START";
  case OpCode::INTERVAL_STOP:
    return "INTERVAL_STOP";
  case OpCode::TIMEOUT_START:
    return "TIMEOUT_START";
  case OpCode::TIMEOUT_CANCEL:
    return "TIMEOUT_CANCEL";
  case OpCode::YIELD:
    return "YIELD";
  case OpCode::YIELD_RESUME:
    return "YIELD_RESUME";
  case OpCode::GO_ASYNC:
    return "GO_ASYNC";
  case OpCode::FIBER_AWAIT:
    return "FIBER_AWAIT";
  case OpCode::FIBER_SLEEP:
    return "FIBER_SLEEP";
  case OpCode::CHANNEL_NEW:
    return "CHANNEL_NEW";
  case OpCode::CHANNEL_SEND:
    return "CHANNEL_SEND";
  case OpCode::CHANNEL_RECEIVE:
    return "CHANNEL_RECEIVE";
  case OpCode::CHANNEL_CLOSE:
    return "CHANNEL_CLOSE";
  case OpCode::DEFER_PUSH:
    return "DEFER_PUSH";
  case OpCode::WAITGROUP_NEW:
    return "WAITGROUP_NEW";
  case OpCode::WAITGROUP_ADD:
    return "WAITGROUP_ADD";
  case OpCode::WAITGROUP_DONE:
    return "WAITGROUP_DONE";
  case OpCode::WAITGROUP_WAIT:
    return "WAITGROUP_WAIT";
  case OpCode::BEGIN_MODULE:
    return "BEGIN_MODULE";
  case OpCode::END_MODULE:
    return "END_MODULE";
  case OpCode::MATH_SIN:
    return "MATH_SIN";
  case OpCode::MATH_COS:
    return "MATH_COS";
  case OpCode::MATH_TAN:
    return "MATH_TAN";
  case OpCode::MATH_ASIN:
    return "MATH_ASIN";
  case OpCode::MATH_ACOS:
    return "MATH_ACOS";
  case OpCode::MATH_ATAN:
    return "MATH_ATAN";
  case OpCode::MATH_ATAN2:
    return "MATH_ATAN2";
  case OpCode::MATH_SINH:
    return "MATH_SINH";
  case OpCode::MATH_COSH:
    return "MATH_COSH";
  case OpCode::MATH_TANH:
    return "MATH_TANH";
  case OpCode::MATH_SQRT:
    return "MATH_SQRT";
  case OpCode::MATH_LOG:
    return "MATH_LOG";
  case OpCode::MATH_LOG2:
    return "MATH_LOG2";
  case OpCode::MATH_LOG10:
    return "MATH_LOG10";
  case OpCode::MATH_EXP:
    return "MATH_EXP";
  case OpCode::MATH_CEIL:
    return "MATH_CEIL";
  case OpCode::MATH_FLOOR:
    return "MATH_FLOOR";
  case OpCode::MATH_ROUND:
    return "MATH_ROUND";
  case OpCode::MATH_ABS:
    return "MATH_ABS";
  case OpCode::OBJECT_FREEZE:
    return "OBJECT_FREEZE";
  case OpCode::OBJECT_SEAL:
    return "OBJECT_SEAL";
  case OpCode::OBJECT_IS_FROZEN:
    return "OBJECT_IS_FROZEN";
  case OpCode::OBJECT_IS_SEALED:
    return "OBJECT_IS_SEALED";
  case OpCode::OBJECT_SIZE:
    return "OBJECT_SIZE";
  case OpCode::OBJECT_ASSIGN:
    return "OBJECT_ASSIGN";
  case OpCode::STRING_REVERSE:
    return "STRING_REVERSE";
  case OpCode::STRING_REPEAT:
    return "STRING_REPEAT";
  case OpCode::STRING_TRIM_START:
    return "STRING_TRIM_START";
  case OpCode::STRING_TRIM_END:
    return "STRING_TRIM_END";
  case OpCode::STRING_INCLUDES:
    return "STRING_INCLUDES";
  case OpCode::STRING_PAD_START:
    return "STRING_PAD_START";
  case OpCode::STRING_PAD_END:
    return "STRING_PAD_END";
  case OpCode::BIT_POPCOUNT:
    return "BIT_POPCOUNT";
  case OpCode::BIT_CTZ:
    return "BIT_CTZ";
  case OpCode::BIT_CLZ:
    return "BIT_CLZ";
  case OpCode::BIT_BSWAP:
    return "BIT_BSWAP";
  case OpCode::BIT_ROTL:
    return "BIT_ROTL";
  case OpCode::BIT_ROTR:
    return "BIT_ROTR";
  case OpCode::TIME_NOW:
    return "TIME_NOW";
  case OpCode::FORMAT_HEX:
    return "FORMAT_HEX";
  case OpCode::FORMAT_UNHEX:
    return "FORMAT_UNHEX";
  case OpCode::FORMAT_BASE64_ENCODE:
    return "FORMAT_BASE64_ENCODE";
  case OpCode::FORMAT_BASE64_DECODE:
    return "FORMAT_BASE64_DECODE";
  case OpCode::CALL_IF_FUNCTION:
    return "CALL_IF_FUNCTION";
  case OpCode::NOP:
    return "NOP";
  case OpCode::BIT_AND:
    return "BIT_AND";
  case OpCode::BIT_OR:
    return "BIT_OR";
  case OpCode::BIT_XOR:
    return "BIT_XOR";
  case OpCode::BIT_LSH:
    return "BIT_LSH";
  case OpCode::BIT_RSH:
    return "BIT_RSH";
  case OpCode::BIT_NOT:
    return "BIT_NOT";
  default:
    std::unreachable();
  }
  return "UNKNOWN";
}

// Hand ByteCompiler both halves of the resolver's name universe: the globals
// the script declared (codegen needs them to pick STORE_GLOBAL vs STORE_VAR)
// and the host functions / runtime globals (LexicalResolver only consults those
// to decide whether a name resolves, so strict mode still accepts them).
void seedByteCompilerGlobals(ByteCompiler &compiler,
                             const std::unordered_set<std::string> &declared,
                             const std::unordered_set<std::string> &known) {
  std::unordered_set<std::string> all = declared;
  all.insert(known.begin(), known.end());
  compiler.setKnownGlobals(all);
}

BytecodeSmokeResult runBytecodePipeline(const std::string &source,
                                        const std::string &entry_function,
                                        const PipelineOptions &options) {
  auto writeSnapshotArtifact = [&](const BytecodeSmokeResult &result,
                                   const std::string &error) {
    if (!options.write_snapshot_artifact || options.snapshot_dir.empty()) {
      return std::string{};
    }
    std::filesystem::create_directories(options.snapshot_dir);
    const auto artifact_name =
        sanitizeFileStem(options.compile_unit_name) + ".snapshot.txt";
    const std::filesystem::path artifact_path =
        std::filesystem::path(options.snapshot_dir) / artifact_name;
    std::ofstream out(artifact_path.string(), std::ios::trunc);
    if (!out.is_open()) {
      COMPILER_THROW("Failed to open snapshot artifact: " +
                     artifact_path.string());
    }
    out << "=== RESOLVER SNAPSHOT ===\n";
    out << result.snapshot.resolver << "\n";
    out << "=== BYTECODE SNAPSHOT ===\n";
    out << result.snapshot.bytecode << "\n";
    if (!error.empty()) {
      out << "=== ERROR ===\n";
      out << error << "\n";
    }
    return artifact_path.string();
  };

  parser::Parser parser{{.lexer = ::havel::debugging::debug_lexer,
                         .parser = ::havel::debugging::debug_parser,
                         .ast = ::havel::debugging::debug_ast}};
  std::unique_ptr<ast::Program> program;
  try {
    program = parser.produceAST(source);
  } catch (const ::havel::LexError &e) {
    COMPILER_THROW(formatDiagnostic("LexerError", e.what(),
                                    options.compile_unit_name, source, e.line,
                                    e.column, e.length, "unexpected token"));
  } catch (const ::havel::parser::ParseError &e) {
    COMPILER_THROW(formatDiagnostic("ParseError", e.what(),
                                    options.compile_unit_name, source, e.line,
                                    e.column, e.length, "here"));
  }
  if (!program) {
    COMPILER_THROW("Bytecode pipeline failed: parser returned null AST");
  }
  if (parser.hasErrors()) {
    std::string allErrors;
    for (const auto &err : parser.getErrors()) {
      if (err.severity != ErrorSeverity::Error)
        continue;
      allErrors +=
          formatDiagnostic("ParseError", err.message, options.compile_unit_name,
                           source, err.line, err.column, 1, "");
    }
    COMPILER_THROW(allErrors);
  }
for (const auto &err : parser.getErrors()) {
    if (err.severity == ErrorSeverity::Warning) {
      std::cerr << formatDiagnostic("Warning", err.message,
                                    options.compile_unit_name, source, err.line,
                                    err.column, 1, "")
              << std::endl;
    }
  }

  loadUseStatementModules(*program, options);

  // Run standalone semantic analysis pass
  SemanticAnalyzer::Options semOptions;
  semOptions.checkTypes = true;
  semOptions.resolveNames = true;
  semOptions.collectErrors = true;
  semOptions.treatUndefinedAsError = options.strictSemantics;
  // Pre-populate known globals so host functions (print, str, etc.) resolve
  for (const auto& [name, fn] : options.host_functions) {
    (void)fn;
    semOptions.knownGlobals.insert(name);
    auto dotPos = name.find('.');
    if (dotPos != std::string::npos) {
      semOptions.knownGlobals.insert(name.substr(0, dotPos));
    }
  }
  for (const auto* modName : stdModuleGlobals) {
    semOptions.knownGlobals.insert(modName);
  }
  for (const char *moduleGlobal : kModuleGlobals) {
    semOptions.knownGlobals.insert(moduleGlobal);
  }
  // Also add known globals that are not host functions but are available at runtime
  semOptions.knownGlobals.insert("process");
  semOptions.knownGlobals.insert("sys");
  semOptions.knownGlobals.insert("shell");
  // Native host functions registered in registerDefaultHostFunctions (VM bootstrap)
  semOptions.knownGlobals.insert("_nativeTokenize");
  // Include host functions and globals actually registered on the target VM
  // (print, sleep, int, num, exit, system, fs, shell, ...). These are real
  // runtime globals dispatched via CALL + HostFunctionRef or plain global
  // lookup; strict-mode resolution must accept them.
  if (options.vm_override) {
    for (const auto &hfName : options.vm_override->getHostFunctionNames()) {
      if (hfName.empty()) continue;
      semOptions.knownGlobals.insert(hfName);
      auto dotPos = hfName.find('.');
      if (dotPos != std::string::npos) {
        semOptions.knownGlobals.insert(hfName.substr(0, dotPos));
      }
    }
    // Every global name a script-level READ can currently reach, not just
    // the ambient map. getAllGlobals() returns the AMBIENT map, which during
    // a module call is the module's sandbox - the calling script's own
    // top-level functions live on the VM's globals_stack_ and would be
    // reported as unresolved identifiers even though the runtime resolves
    // them. collectVisibleGlobalNames walks the same chain LOAD_GLOBAL uses.
    std::unordered_set<std::string> visibleGlobals;
    options.vm_override->collectVisibleGlobalNames(visibleGlobals);
    for (const auto &globalName : visibleGlobals) {
      if (globalName.empty()) continue;
      semOptions.knownGlobals.insert(globalName);
      auto dotPos = globalName.find('.');
      if (dotPos != std::string::npos) {
        semOptions.knownGlobals.insert(globalName.substr(0, dotPos));
      }
    }
  }

  if (::getenv("HAVEL_SEED_DEBUG")) {
    fprintf(stderr,
            "[seed] unit=%s hf=%zu vm=%p hfnames=%zu kg=%zu gaps=%d\n",
            options.compile_unit_name.c_str(),
            options.host_functions.size(), (void *)options.vm_override,
            options.vm_override ? options.vm_override->getHostFunctionNames().size() : 0,
            semOptions.knownGlobals.size(),
            (int)(semOptions.knownGlobals.count("gaps") +
                  semOptions.knownGlobals.count("print")));
  }
  SemanticAnalyzer semanticAnalyzer(semOptions);
  auto semResult = semanticAnalyzer.analyze(*program);

  // Report semantic errors
  if (!semResult.errors.empty()) {
    std::string allErrors;
    for (const auto& err : semResult.errors) {
      allErrors += err + "\n";
      ::havel::errors::ErrorReporter::instance().error(
          ::havel::errors::ErrorStage::Compiler, err);
    }
    if (!allErrors.empty()) {
      COMPILER_THROW(allErrors);
    }
  }
  for (const auto& warn : semResult.warnings) {
    std::cerr << formatDiagnostic("SemanticWarning", warn,
                                  options.compile_unit_name, source, 0, 0, 0, "")
              << std::endl;
  }

  // Use the lexical resolution from semantic analysis
  ByteCompiler compiler;
  compiler.setTypeCheckResult(std::move(semResult.typeCheckResult));
  // Pre-populate lexical resolution in the compiler
  seedByteCompilerGlobals(compiler, semResult.lexicalResolution.global_variables,
                           semOptions.knownGlobals);
  compiler.setSourceFile(options.compile_unit_name);
  BytecodeSmokeResult result;
  std::unique_ptr<BytecodeChunk> chunk;
  try {
    chunk = compiler.compile(*program);
    if (!chunk) {
      COMPILER_THROW(
          "Bytecode smoke pipeline failed: compiler returned null chunk");
    }
    // Optional CFG optimization pipeline (reconstruct -> passes -> validate ->
    // lower) over the compiled functions, mirroring compileToBytecodeChunk.
    // Opt-in via PipelineOptions::optimizeBytecode so the production script
    // path honors -O/--optimize-bytecode. Functions with opcodes the CFG model
    // cannot carry are skipped untouched; semantics never change.
    if (options.optimizeBytecode) {
      namespace cfi = havel::compiler::cfgintegration;
      HAVEL_LOG_INFO(cfi::describe_optimize_stats(cfi::optimize_chunk_cfg(*chunk)));
    }
    result.snapshot.resolver =
        formatResolverSnapshot(compiler.lexicalResolution());
    result.snapshot.bytecode = formatBytecodeSnapshot(*chunk);
    if (options.debugBytecode) {
      std::cerr << "=== BYTECODE ===\n" << result.snapshot.bytecode;
    }
    result.snapshot.artifact_path = writeSnapshotArtifact(result, "");

    // Auto-cache compiled chunk to ~/.cache/havel, stamped with the
    // compile options this request used (version-6 header).
    //
    // The stamped source identity is the text that was COMPILED - the same
    // text the serve path (loadCachedScriptChunk) validates against, and
    // for a file-backed unit the same text the module loader validates
    // against (the launcher compiles a single script file verbatim).
    autoCacheBytecodeChunk(options.compile_unit_name, *chunk,
                         options.strictSemantics, options.optimizeBytecode,
                         source);
  } catch (const std::exception &e) {
    std::string formatted = e.what();
    static const std::regex unresolved_re(
        R"(Lexical resolution failed.*Unresolved identifier '([^']+)'\s*at\s*([0-9]+):([0-9]+))");
    static const std::regex duplicate_re(
        R"(Lexical resolution failed.*Duplicate declaration:\s*'([^']+)'\s*already defined.*?at\s*([0-9]+):([0-9]+))");
    static const std::regex missing_binding_re(
        R"(Missing lexical binding for identifier:\s*(\S+)\s+at line\s*([0-9]+):([0-9]+))");
    std::smatch unresolved_match;
    std::smatch duplicate_match;
    std::smatch missing_binding_match;
    if (std::regex_search(formatted, unresolved_match, unresolved_re) &&
        unresolved_match.size() >= 4) {
      const std::string symbol = unresolved_match[1].str();
      const size_t line =
          static_cast<size_t>(std::stoul(unresolved_match[2].str()));
      const size_t column =
          static_cast<size_t>(std::stoul(unresolved_match[3].str()));
      formatted = formatDiagnostic(
          "SemanticError", "undefined variable '" + symbol + "'",
          options.compile_unit_name, source, line, column,
          std::max<size_t>(1, symbol.size()), "not found in this scope");
    } else if (std::regex_search(formatted, duplicate_match, duplicate_re) &&
               duplicate_match.size() >= 4) {
      const std::string symbol = duplicate_match[1].str();
      const size_t line =
          static_cast<size_t>(std::stoul(duplicate_match[2].str()));
      const size_t column =
          static_cast<size_t>(std::stoul(duplicate_match[3].str()));
      formatted = formatDiagnostic(
          "SemanticError", "duplicate declaration '" + symbol + "'",
          options.compile_unit_name, source, line, column,
          std::max<size_t>(1, symbol.size()), "already defined in this scope");
    } else if (std::regex_search(formatted, missing_binding_match,
                                 missing_binding_re) &&
               missing_binding_match.size() >= 4) {
      const std::string symbol = missing_binding_match[1].str();
      const size_t line =
          static_cast<size_t>(std::stoul(missing_binding_match[2].str()));
      const size_t column =
          static_cast<size_t>(std::stoul(missing_binding_match[3].str()));
      formatted = formatDiagnostic(
          "SemanticError", "undefined variable '" + symbol + "'",
          options.compile_unit_name, source, line, column,
          std::max<size_t>(1, symbol.size()), "not found in this scope");
    }
    result.snapshot.resolver =
        formatResolverSnapshot(compiler.lexicalResolution());
    // Try to emit partial bytecode even if compilation failed
    chunk = compiler.takeCurrentChunk();
    if (chunk && !chunk->getAllFunctions().empty()) {
      result.snapshot.bytecode = formatBytecodeSnapshot(*chunk);
      if (options.debugBytecode) {
        std::cerr << "=== BYTECODE ===\n" << result.snapshot.bytecode;
      }
    } else {
      result.snapshot.bytecode = "<no bytecode generated>";
    }
    result.snapshot.artifact_path = writeSnapshotArtifact(result, formatted);
    COMPILER_THROW(formatted);
  }

  std::unique_ptr<VM> owned_vm;
  VM *vm = options.vm_override ? options.vm_override : (owned_vm = std::make_unique<VM>(), owned_vm.get());
  for (const auto &[name, fn] : options.host_functions) {
    vm->registerHostFunction(name, fn);
    // registerHostFunction already adds to globals
  }
  vm->buildNamespaceGlobals();
  if (options.vm_setup) {
    vm->setPostResetSetup([&setup = options.vm_setup](VM &vm) { setup(vm); });
  }
  // Register protocols and impls from AST with VM
  for (const auto &stmt : program->body) {
    if (!stmt)
      continue;
    if (stmt->kind == ast::NodeType::ProtocolDeclaration) {
      const auto &protDecl =
          static_cast<const ast::ProtocolDeclaration &>(*stmt);
      std::unordered_set<std::string> methodNames;
      for (const auto &method : protDecl.methods) {
        if (method && method->name) {
          methodNames.insert(method->name->symbol);
        }
      }
      if (protDecl.name) {
        vm->registerProtocol(protDecl.name->symbol, methodNames);
      }
    }
    if (stmt->kind == ast::NodeType::ImplDeclaration) {
      const auto &implDecl = static_cast<const ast::ImplDeclaration &>(*stmt);
      std::string traitName =
          implDecl.traitName ? implDecl.traitName->symbol : "";
      std::string typeName = implDecl.typeName ? implDecl.typeName->symbol : "";
      if (!traitName.empty() && !typeName.empty()) {
        vm->registerProtocolImpl(traitName, typeName);
      }
    }
    if (stmt->kind == ast::NodeType::ClassDeclaration) {
      const auto &classDecl = static_cast<const ast::ClassDeclaration &>(*stmt);
      for (const auto &protoName : classDecl.protocolNames) {
        vm->registerProtocolImpl(protoName, classDecl.name);
      }
    }
    if (stmt->kind == ast::NodeType::StructDeclaration) {
      const auto &structDecl =
          static_cast<const ast::StructDeclaration &>(*stmt);
      for (const auto &protoName : structDecl.protocolNames) {
        vm->registerProtocolImpl(protoName, structDecl.name);
      }
    }
  }
  // Set up system object initializer to run after execute() initializes state
  if (options.system_object_initializer) {
    vm->setSystemObjectInitializer(options.system_object_initializer);
  }
  // Set script directory for relative imports (use compile_unit_name if it's a
  // file path)
  if (!options.compile_unit_name.empty() &&
      options.compile_unit_name != "unit" &&
      options.compile_unit_name != "script") {
    namespace fs = std::filesystem;
    std::string name = options.compile_unit_name;
    auto plusPos = name.find(" + ");
    if (plusPos != std::string::npos)
      name = name.substr(0, plusPos);
    fs::path p(name);
    if (p.is_absolute() && fs::exists(p)) {
      vm->setCurrentScriptDir(fs::canonical(p).parent_path().string());
    } else if (!p.is_absolute()) {
      fs::path resolved = fs::current_path() / p;
      if (fs::exists(resolved)) {
        vm->setCurrentScriptDir(fs::canonical(resolved).parent_path().string());
      }
    }
  }
  try {
    vm->setMaxInstructions(options.max_instructions);
    if (options.debugBytecode || options.traceExecution) {
      vm->setTraceExecution(true);
    }
    // Set up a yield callback to process events and wake sleeping goroutines
    // when the main fiber suspends (e.g., for time.sleep)
    auto default_yield = [vm]() {
        vm->processPendingEvents();
        if (vm->getScheduler()) {
            vm->getScheduler()->wakeSleepingGoroutines();
        }
    };
    if (options.yield_callback) {
      // Caller-provided hook (e.g., HavelEngine::processGoroutinesInline).
      // Wrap it so pending events and sleep wakeups still run first.
      auto caller_cb = std::move(options.yield_callback);
      vm->setYieldCallback([default_yield, caller_cb = std::move(caller_cb)]() {
        default_yield();
        caller_cb();
      });
    } else {
      vm->setYieldCallback(std::move(default_yield));
    }
    if (options.vm_override) {
      auto shared_chunk = std::shared_ptr<BytecodeChunk>(std::move(chunk));
      vm->storeMainChunk(shared_chunk);
      result.return_value = vm->execute(*shared_chunk, entry_function);
    } else {
      result.return_value = vm->execute(*chunk, entry_function);
    }
  } catch (const ScriptError &e) {
    ::havel::errors::ErrorReporter::instance().errorAt(
        ::havel::errors::ErrorStage::VM, e.message,
        static_cast<size_t>(std::max(1, static_cast<int>(e.line))),
        static_cast<size_t>(std::max(1, static_cast<int>(e.column))));
    ::havel::stdlib::notifyRuntimeError(e.message);
    if (e.line > 0) {
      throw std::runtime_error(
          formatDiagnostic("RuntimeError", e.message, options.compile_unit_name,
                           source, static_cast<size_t>(e.line),
                           std::max<size_t>(1, e.column), 1, "uncaught throw"));
    }
    throw std::runtime_error(e.message);
  } catch (const std::exception &e) {
    ::havel::errors::ErrorReporter::instance().error(
        ::havel::errors::ErrorStage::VM, e.what());
    ::havel::stdlib::notifyRuntimeError(e.what());
    throw std::runtime_error(
        enrichRuntimeError(e.what(), options.compile_unit_name, source));
  }
  return result;
}

std::unique_ptr<BytecodeChunk> compileToBytecodeChunk(
    const std::string &source,
    const std::string &entry_function,
    const PipelineOptions &options,
    bool *fromCache) {
  if (fromCache) *fromCache = false;
  const bool timing = ::havel::startup_timing_enabled();
  const auto t_total = ::havel::startup_now();
  auto t_stage = ::havel::startup_now();
  // [compile] diagnostics block (self-hosted split ticket #42). Emitted via
  // the startup-timing channel (HAVEL_STARTUP_TIMING=1) so regressions are
  // obvious without a debugger. Cache: HIT/MISS + per-stage wall times.
  if (timing) {
    fprintf(stderr, "[compile] source:     %s\n",
            options.compile_unit_name.c_str());
    fprintf(stderr, "[compile] frontend:   native\n");
    fprintf(stderr, "[compile] cache:      miss\n");
    fflush(stderr);
  }
  // Incremental serve path (TODO2.md Phase 4): reuse the .hvc entry that
  // autoCacheBytecodeChunk wrote for this compile unit when it validates
  // against the live source text, the current pipeline fingerprint, and the
  // compile options this request would use. Bytecode is deterministic from
  // (source, compiler identity, options), so the served chunk is
  // semantically identical to a fresh compile; a mismatch of any dimension
  // compiles fresh. Runs before the parse so the dominant compile cost
  // (parseAST) is skipped on a hit.
  if (auto cached = loadCachedScriptChunk(options.compile_unit_name, source,
                                          options.strictSemantics,
                                          options.optimizeBytecode)) {
    if (fromCache) *fromCache = true;
    if (timing) {
      fprintf(stderr, "[compile] cache:      hit\n");
      ::havel::startup_timing_report("compile.total", t_total);
    }
    return std::make_unique<BytecodeChunk>(std::move(*cached));
  }
  parser::Parser parser{{.lexer = ::havel::debugging::debug_lexer,
                         .parser = ::havel::debugging::debug_parser,
                         .ast = ::havel::debugging::debug_ast}};
  std::unique_ptr<ast::Program> program;
  try {
    program = parser.produceAST(source);
  } catch (const ::havel::LexError &e) {
    COMPILER_THROW(formatDiagnostic("LexerError", e.what(),
                                    options.compile_unit_name, source, e.line,
                                    e.column, e.length, "unexpected token"));
  } catch (const ::havel::parser::ParseError &e) {
    COMPILER_THROW(formatDiagnostic("ParseError", e.what(),
                                    options.compile_unit_name, source, e.line,
                                    e.column, e.length, "here"));
  }
  if (timing) {
    ::havel::startup_timing_report("compile.tokenize+parse", t_stage);
    t_stage = ::havel::startup_now();
  }
  if (!program) {
    COMPILER_THROW("Bytecode pipeline failed: parser returned null AST");
  }
  if (parser.hasErrors()) {
    std::string allErrors;
    for (const auto &err : parser.getErrors()) {
      if (err.severity != ErrorSeverity::Error)
        continue;
      allErrors +=
          formatDiagnostic("ParseError", err.message, options.compile_unit_name,
                           source, err.line, err.column, 1, "");
    }
    COMPILER_THROW(allErrors);
  }

  loadUseStatementModules(*program, options);

  TypeChecker typeChecker;
  auto typeCheckResult = typeChecker.check(*program);
  if (timing) {
    ::havel::startup_timing_report("compile.typecheck", t_stage);
    t_stage = ::havel::startup_now();
  }
  if (!typeCheckResult.errors.empty()) {
    std::string allTypeErrors;
    for (const auto &err : typeCheckResult.errors) {
      allTypeErrors += "TypeError: " + err + "\n";
      ::havel::errors::ErrorReporter::instance().error(
          ::havel::errors::ErrorStage::Compiler, err);
    }
    if (!allTypeErrors.empty()) {
      COMPILER_THROW(allTypeErrors);
    }
}

// Run standalone semantic analysis pass for name resolution
  SemanticAnalyzer::Options semOptions;
  semOptions.checkTypes = false; // Already type-checked above
  semOptions.resolveNames = true;
  for (const auto& [name, fn] : options.host_functions) {
    (void)fn;
    semOptions.knownGlobals.insert(name);
    auto dotPos = name.find('.');
    if (dotPos != std::string::npos) {
      semOptions.knownGlobals.insert(name.substr(0, dotPos));
    }
  }
  for (const auto* modName : stdModuleGlobals) {
    semOptions.knownGlobals.insert(modName);
  }
  for (const char *moduleGlobal : kModuleGlobals) {
    semOptions.knownGlobals.insert(moduleGlobal);
  }
  // Also add known globals that are not host functions but are available at runtime
  semOptions.knownGlobals.insert("process");
  semOptions.knownGlobals.insert("sys");
  semOptions.knownGlobals.insert("shell");
  // Native host functions registered in registerDefaultHostFunctions (VM bootstrap)
  semOptions.knownGlobals.insert("_nativeTokenize");
  // Include host functions and globals actually registered on the target VM
  // (print, sleep, int, num, exit, system, fs, shell, ...). These are real
  // runtime globals dispatched via CALL + HostFunctionRef or plain global
  // lookup; strict-mode resolution must accept them.
  if (options.vm_override) {
    for (const auto &hfName : options.vm_override->getHostFunctionNames()) {
      if (hfName.empty()) continue;
      semOptions.knownGlobals.insert(hfName);
      auto dotPos = hfName.find('.');
      if (dotPos != std::string::npos) {
        semOptions.knownGlobals.insert(hfName.substr(0, dotPos));
      }
    }
    // Every global name a script-level READ can currently reach, not just
    // the ambient map. getAllGlobals() returns the AMBIENT map, which during
    // a module call is the module's sandbox - the calling script's own
    // top-level functions live on the VM's globals_stack_ and would be
    // reported as unresolved identifiers even though the runtime resolves
    // them. collectVisibleGlobalNames walks the same chain LOAD_GLOBAL uses.
    std::unordered_set<std::string> visibleGlobals;
    options.vm_override->collectVisibleGlobalNames(visibleGlobals);
    for (const auto &globalName : visibleGlobals) {
      if (globalName.empty()) continue;
      semOptions.knownGlobals.insert(globalName);
      auto dotPos = globalName.find('.');
      if (dotPos != std::string::npos) {
        semOptions.knownGlobals.insert(globalName.substr(0, dotPos));
      }
    }
  }
  semOptions.collectErrors = true;
  semOptions.treatUndefinedAsError = options.strictSemantics;
  
  // Pre-populate known globals with live registered host functions so they
  // don't trigger "Unresolved identifier" errors in strict mode. Sources are
  // the host-bridge registrations in options.host_functions plus, when a VM
  // is provided, the VM's own registered host function names. Both are
  // derived from real registrations, so the set cannot desync like a
  // hand-maintained list. No hardcoded host_global_names.
  for (const auto &kv : options.host_functions) {
    semOptions.knownGlobals.insert(kv.first);
  }
  if (options.vm_override) {
    const auto &vmNames = options.vm_override->getHostFunctionNames();
    semOptions.knownGlobals.insert(vmNames.begin(), vmNames.end());
    // Namespace-object globals (process, shell, os, ...) set via
    // VM::setGlobal are also real, live global names.
    for (const auto &kv : options.vm_override->getGlobals()) {
      semOptions.knownGlobals.insert(kv.first);
    }
  }

  if (::getenv("HAVEL_SEED_DEBUG")) {
    fprintf(stderr,
            "[seed] unit=%s hf=%zu vm=%p hfnames=%zu kg=%zu gaps=%d\n",
            options.compile_unit_name.c_str(),
            options.host_functions.size(), (void *)options.vm_override,
            options.vm_override ? options.vm_override->getHostFunctionNames().size() : 0,
            semOptions.knownGlobals.size(),
            (int)(semOptions.knownGlobals.count("gaps") +
                  semOptions.knownGlobals.count("print")));
  }
  SemanticAnalyzer semanticAnalyzer(semOptions);
  auto semResult = semanticAnalyzer.analyze(*program);
  if (timing) {
    ::havel::startup_timing_report("compile.semantic", t_stage);
    t_stage = ::havel::startup_now();
  }

  // Report semantic errors
  if (!semResult.errors.empty()) {
    std::string allErrors;
    for (const auto& err : semResult.errors) {
      allErrors += err + "\n";
      ::havel::errors::ErrorReporter::instance().error(
          ::havel::errors::ErrorStage::Compiler, err);
    }
    if (!allErrors.empty()) {
      COMPILER_THROW(allErrors);
    }
  }

  ByteCompiler compiler;
  compiler.setTypeCheckResult(std::move(typeCheckResult));
  seedByteCompilerGlobals(compiler, semResult.lexicalResolution.global_variables,
                           semOptions.knownGlobals);
  compiler.setSourceFile(options.compile_unit_name);

  auto chunk = compiler.compile(*program);
  if (!chunk) {
    COMPILER_THROW("Bytecode compilation failed");
  }

  // Optional CFG optimization pass over the compiled functions. Opt-in via
  // PipelineOptions::optimizeBytecode; functions whose bytecode the CFG model
  // cannot faithfully carry are skipped untouched, so enabling this never
  // changes semantics for unsupported shapes.
  if (options.optimizeBytecode) {
    namespace cfi = havel::compiler::cfgintegration;
    HAVEL_LOG_INFO(cfi::describe_optimize_stats(cfi::optimize_chunk_cfg(*chunk)));
  }

  // Auto-cache compiled chunk to ~/.cache/havel, stamped with the
  // compile options this request used (version-6 header).
  //
  // The stamped source identity is the text that was COMPILED - the same
  // text the serve path (loadCachedScriptChunk) validates against, and for
  // a file-backed unit the same text the module loader validates against
  // (the launcher compiles a single script file verbatim).
  autoCacheBytecodeChunk(options.compile_unit_name, *chunk,
                         options.strictSemantics, options.optimizeBytecode,
                         source);
  if (timing) {
    ::havel::startup_timing_report("compile.emit", t_stage);
    ::havel::startup_timing_report("compile.total", t_total);
  }

  return chunk;
}

} // namespace havel::compiler
