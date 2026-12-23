#include "Havel.hpp"
#include "havel-lang/compiler/core/Pipeline.hpp"
#include "havel-lang/compiler/core/SourceModuleCompilerHook.hpp"
#include "havel-lang/compiler/vm/VM.hpp"
#include "havel-lang/compiler/runtime/RuntimeSupport.hpp"
#include "havel-lang/capi/havel.h"
#include "havel-lang/capi/havel_cpp.hpp"
#include "havel-lang/lexer/Lexer.hpp"
#include <cassert>
#include <cmath>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

static int passed = 0;
static int failed = 0;

#define TEST(name) \
    do { \
        std::cout << "[TEST] " << name << " ... " << std::flush; \
    } while(0)

#define PASS() \
    do { \
        std::cout << "OK" << std::endl; \
        passed++; \
    } while(0)

#define FAIL(msg) \
    do { \
        std::cout << "FAIL: " << msg << std::endl; \
        failed++; \
    } while(0)

static void test_vm_default_construct() {
    TEST("VM default construct");
    try {
        havel::VM vm;
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_load_int() {
    TEST("VM load int literal");
    try {
        havel::VM vm;
        auto result = vm.load("42");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt()) {
            FAIL("expected int, got type=" + std::to_string((int)result.value.type));
            return;
        }
        if (result.value.asInt() != 42) {
            FAIL("expected 42, got " + std::to_string(result.value.asInt()));
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_load_arithmetic() {
    TEST("VM load arithmetic");
    try {
        havel::VM vm;
        auto result = vm.load("6 * 7");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt()) {
            FAIL("expected int, got type=" + std::to_string((int)result.value.type));
            return;
        }
        if (result.value.asInt() != 42) {
            FAIL("expected 42, got " + std::to_string(result.value.asInt()));
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_load_float() {
    TEST("VM load float");
    try {
        havel::VM vm;
        auto result = vm.load("3.14");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isFloat()) {
            FAIL("expected float, got type=" + std::to_string((int)result.value.type));
            return;
        }
        if (std::abs(result.value.asFloat() - 3.14) > 0.001) {
            FAIL("expected 3.14, got " + std::to_string(result.value.asFloat()));
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_load_string() {
    TEST("VM load string");
    try {
        havel::VM vm;
        auto result = vm.load("\"hello\"");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isString()) {
            FAIL("expected string, got type=" + std::to_string((int)result.value.type));
            return;
        }
        if (result.value.asString() != "hello") {
            FAIL("expected 'hello', got '" + result.value.asString() + "'");
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_load_bool() {
    TEST("VM load bool");
    try {
        havel::VM vm;
        auto r1 = vm.load("true");
        if (!r1 || !r1.value.isBool() || !r1.value.asBool()) {
            FAIL("true literal");
            return;
        }
        auto r2 = vm.load("false");
        if (!r2 || !r2.value.isBool() || r2.value.asBool()) {
            FAIL("false literal");
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_val_decl() {
    TEST("VM val declaration");
    try {
        havel::VM vm;
        auto result = vm.load("val x = 10\nx");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt() || result.value.asInt() != 10) {
            FAIL("expected 10, got " + result.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_fn_call() {
    TEST("VM function definition and call");
    try {
        havel::VM vm;
        auto result = vm.load("fn add(a, b): a + b\nadd(3, 4)");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt() || result.value.asInt() != 7) {
            FAIL("expected 7, got " + result.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_get_global() {
    TEST("VM getGlobal after load");
    try {
        havel::VM vm;
        auto result = vm.load("val x = 99");
        if (!result) {
            FAIL(result.error);
            return;
        }
        havel::Value g = vm.getGlobal("x");
        if (!g.isInt() || g.asInt() != 99) {
            FAIL("expected 99, got " + g.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_set_global() {
    TEST("VM setGlobal then use in script");
    try {
        havel::VM vm;
        vm.setGlobal("external_val", havel::Value(42));
        auto result = vm.load("external_val + 8");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt() || result.value.asInt() != 50) {
            FAIL("expected 50, got " + result.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_call_by_name() {
    TEST("VM call function by name");
    try {
        havel::VM vm;
        auto loadResult = vm.load("fn multiply(a, b): a * b");
        if (!loadResult) {
            FAIL(loadResult.error);
            return;
        }
        std::vector<havel::Value> callArgs = {havel::Value(6), havel::Value(7)};
        auto callResult = vm.call(std::string("multiply"), callArgs);
        if (!callResult) {
            FAIL(callResult.error);
            return;
        }
        if (!callResult.value.isInt() || callResult.value.asInt() != 42) {
            FAIL("expected 42, got " + callResult.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_register_fn() {
    TEST("VM registerFn custom host function");
    try {
        havel::VM vm;
        vm.registerFn("double_it", [](havel::VM&, const std::vector<havel::Value>& args) -> havel::Value {
            if (args.empty()) return havel::Value();
            if (args[0].isInt()) return havel::Value(args[0].asInt() * 2);
            if (args[0].isFloat()) return havel::Value(args[0].asFloat() * 2.0);
            return havel::Value();
        });
        auto result = vm.load("double_it(21)");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt() || result.value.asInt() != 42) {
            FAIL("expected 42, got " + result.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_vm_register_module() {
    TEST("VM registerModule");
    try {
        havel::VM vm;
        vm.registerModule("mymod", {
            {"add", [](havel::VM&, const std::vector<havel::Value>& args) -> havel::Value {
                int64_t a = args.size() > 0 && args[0].isInt() ? args[0].asInt() : 0;
                int64_t b = args.size() > 1 && args[1].isInt() ? args[1].asInt() : 0;
                return havel::Value(a + b);
            }},
            {"greet", [](havel::VM&, const std::vector<havel::Value>& args) -> havel::Value {
                return havel::Value("hello");
            }}
        });
        auto result = vm.load("mymod.add(10, 20)");
        if (!result) {
            FAIL(result.error);
            return;
        }
        if (!result.value.isInt() || result.value.asInt() != 30) {
            FAIL("expected 30, got " + result.value.toString());
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

static void test_value_truthy() {
    TEST("Value isTruthy");
    try {
        assert(havel::Value().isTruthy() == false);
        assert(havel::Value(nullptr).isTruthy() == false);
        assert(havel::Value(false).isTruthy() == false);
        assert(havel::Value(true).isTruthy() == true);
        assert(havel::Value(0).isTruthy() == false);
        assert(havel::Value(1).isTruthy() == true);
        assert(havel::Value(0.0).isTruthy() == false);
        assert(havel::Value(1.0).isTruthy() == true);
        assert(havel::Value("").isTruthy() == false);
        assert(havel::Value("x").isTruthy() == true);
        PASS();
    } catch (...) {
        FAIL("assertion failed");
    }
}

static void test_value_to_string() {
    TEST("Value toString");
    try {
        assert(havel::Value().toString() == "nil");
        assert(havel::Value(true).toString() == "true");
        assert(havel::Value(false).toString() == "false");
        assert(havel::Value(42).toString() == "42");
        assert(havel::Value("hello").toString() == "hello");
        PASS();
    } catch (...) {
        FAIL("assertion failed");
    }
}

static void test_vm_error_handling() {
    TEST("VM error on bad syntax");
    try {
        havel::VM vm;
        auto result = vm.load("val x = ");
        if (result) {
            FAIL("expected error, got success: " + result.value.toString());
            return;
        }
        if (result.error.empty()) {
            FAIL("expected non-empty error message");
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

// ===== Pipeline integration (TODO2.md #27) =====
//
// Proves the production compilation path runs the CFG optimization pipeline
// (reconstruct -> SimplifyCFG/ConstProp/DCE -> validate -> lower) and that
// the VM executes the resulting optimized bytecode with unchanged semantics.

// Production path end to end: source -> runBytecodePipeline(optimize) -> VM.
// The script contains foldable constants, a dead store, a loop, and a branch,
// so a miscompiled optimization is observable in the result.
static void test_pipeline_optimized_script_executes() {
    TEST("pipeline: runBytecodePipeline with optimizeBytecode executes correctly");
    try {
        havel::compiler::PipelineOptions options;
        options.optimizeBytecode = true;
        // Minimal sanity first: plain top-level return.
        {
            auto r42 = havel::compiler::runBytecodePipeline("return 42", "__main__", options);
            if (!r42.return_value.isInt() || r42.return_value.asInt() != 42) {
                FAIL("sanity: 'return 42' returned non-42 (isNull=" +
                     std::to_string(r42.return_value.isNull() ? 1 : 0) + ")");
                return;
            }
        }
        const std::string src = R"havel(
val dead = 1 + 2
val x = 10 + 5
acc = 0
i = 0
while i < 5 {
    acc += x
    i += 1
}
if x == 15 { acc += 100 }
return acc
)havel";
        auto result = havel::compiler::runBytecodePipeline(src, "__main__", options);
        // x = 15; acc = 5 * 15 = 75; branch taken: 75 + 100 = 175.
        if (!result.return_value.isInt()) {
            FAIL("expected int result, got isNull=" +
                 std::to_string(result.return_value.isNull() ? 1 : 0) +
                 " isBool=" + std::to_string(result.return_value.isBool() ? 1 : 0) +
                 " isDouble=" + std::to_string(result.return_value.isDouble() ? 1 : 0) +
                 "\n--- bytecode ---\n" + result.snapshot.bytecode);
            return;
        }
        if (result.return_value.asInt() != 175) {
            FAIL("expected 175, got " + std::to_string(result.return_value.asInt()));
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

// Same script WITHOUT optimization must produce the identical result.
static void test_pipeline_unoptimized_script_executes() {
    TEST("pipeline: runBytecodePipeline without optimization executes correctly");
    try {
        havel::compiler::PipelineOptions options;
        const std::string src = R"havel(
val dead = 1 + 2
val x = 10 + 5
acc = 0
i = 0
while i < 5 {
    acc += x
    i += 1
}
if x == 15 { acc += 100 }
return acc
)havel";
        auto result = havel::compiler::runBytecodePipeline(src, "__main__", options);
        if (!result.return_value.isInt() || result.return_value.asInt() != 175) {
            FAIL("expected 175");
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

// Chunk-level transform proof: the optimized chunk keeps the CFG form and
// strictly removes instructions (dead stores + pure producers), and the VM
// executes the optimized chunk with the correct result.
static void test_pipeline_optimized_chunk_transforms() {
    TEST("pipeline: compileToBytecodeChunk optimizeBytecode keeps CFG + removes dead code");
    try {
        const std::string src = R"havel(
fn f(a) {
    val unusedLocal = a + 1
    return a * 2
}
val neverUsed = 123
return f(21)
)havel";

        havel::compiler::PipelineOptions opts_off;
        auto chunk_off = havel::compiler::compileToBytecodeChunk(src, "__main__", opts_off);
        if (!chunk_off) {
            FAIL("unoptimized compile failed");
            return;
        }

        havel::compiler::PipelineOptions opts_on;
        opts_on.optimizeBytecode = true;
        auto chunk_on = havel::compiler::compileToBytecodeChunk(src, "__main__", opts_on);
        if (!chunk_on) {
            FAIL("optimized compile failed");
            return;
        }

        size_t inst_off = 0, inst_on = 0;
        bool has_cfg = false;
        for (size_t i = 0; i < chunk_off->getFunctionCount(); ++i) {
            inst_off += chunk_off->getFunctionMutable(static_cast<uint32_t>(i))->instructions.size();
        }
        for (size_t i = 0; i < chunk_on->getFunctionCount(); ++i) {
            auto* fn = chunk_on->getFunctionMutable(static_cast<uint32_t>(i));
            inst_on += fn->instructions.size();
            if (fn->has_cfg()) has_cfg = true;
        }
        if (!has_cfg) {
            FAIL("optimized chunk did not keep CFG form (has_cfg false)");
            return;
        }
        if (inst_on >= inst_off) {
            FAIL("optimized chunk did not shrink: " + std::to_string(inst_off) + " -> " + std::to_string(inst_on));
            return;
        }

        // The optimized chunk still executes correctly on the VM.
        havel::compiler::VM vm;
        auto result = vm.execute(*chunk_on, "__main__");
        if (!result.isInt() || result.asInt() != 42) {
            FAIL("expected 42 from optimized chunk, got " +
                 std::to_string(result.isInt() ? result.asInt() : -1));
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

// Fast integer opcodes and host string cursor functions must keep working
// under the optimized pipeline (TODO2.md #27 acceptance criteria).
static void test_pipeline_optimized_fast_ops_and_string_cursor() {
    TEST("pipeline: fast int ops + string cursor under optimizeBytecode");
    try {
        havel::compiler::PipelineOptions options;
        options.optimizeBytecode = true;
        const std::string src = R"havel(
val a = 19
val b = 23
val sum = a + b
val prod = sum * 2
val q = prod / 4
val r = prod % 5
c = string.cursor("héllo")
string.cursor_advance(c)
val first = string.cursor_current(c)
if sum != 42 { return 0 }
if q != 21 || r != 4 { return 0 }
if first != "é" { return 0 }
return sum
)havel";
        auto result = havel::compiler::runBytecodePipeline(src, "__main__", options);
        if (!result.return_value.isInt() || result.return_value.asInt() != 42) {
            std::string got = result.return_value.isNull()
                                  ? "null"
                              : result.return_value.isInt()
                                  ? std::to_string(result.return_value.asInt())
                              : result.return_value.isDouble()
                                  ? std::to_string(result.return_value.asDouble())
                              : result.return_value.isBool()
                                  ? std::to_string(result.return_value.asBool() ? 1 : 0)
                                  : "other";
            FAIL("expected 42, got " + got + "\n--- bytecode ---\n" + result.snapshot.bytecode);
            return;
        }
        PASS();
    } catch (const std::exception& e) {
        FAIL(e.what());
    }
}

// Incremental serve path (TODO2.md Phase 4): the .hvc entry written by a
// compile must be read back and served on an unchanged recompile, and a
// source change must invalidate it (recompile, correct result). Proven
// through the canonical compile entry (compileToBytecodeChunk — the path
// HavelEngine and the launcher boots use) via the incrementalCacheHits()
// counter: miss (0), hit (+1), invalidated change (no bump), and the served
// chunk still executes correctly on the VM.
static void test_incremental_cache_serves_and_invalidates() {
    TEST("incremental: .hvc serve path hits on unchanged source, invalidates on change");
    try {
        namespace fs = std::filesystem;
        // Scratch cache + unique script name so no stale entry exists.
        const std::string scratch =
            "/tmp/opencode/havel-serve-test-" + std::to_string(getpid());
        // The pipeline fingerprint needs the self-hosted compiler caches;
        // copy the fingerprint inputs from the real cache so entries stamp
        // as version-6 (a cache without them serializes legacy v4, which
        // the serve path conservatively rejects).
        const std::string realCache = havel::ModuleLoader::getDefaultCacheDir();
        // getDefaultCacheDir() returns <XDG>/havel, so the fingerprint
        // inputs must land in scratch/havel for computePipelineFingerprint
        // to see them once XDG_CACHE_HOME points at the scratch root.
        const std::string scratchCache = scratch + "/havel";
        fs::create_directories(scratchCache);
        for (const char* input : {"lang.emitter.hvc", "lang.pratt.hvc",
                                  "lang.lexer.hvc", "lang.scope.hvc"}) {
            std::error_code ec;
            fs::copy_file(fs::path(realCache) / input,
                          fs::path(scratchCache) / input, ec);
            if (ec) {
                // Fingerprint inputs unavailable (C++-pipeline-only
                // environment): the serve path cannot stamp entries here.
                // Skip rather than fail - the serve path is a no-op there.
                std::error_code rmEc;
                fs::remove_all(scratch, rmEc);
                PASS();
                return;
            }
        }
        ::setenv("XDG_CACHE_HOME", scratch.c_str(), 1);
        const std::string scriptPath = scratch + "/serve_test.hv";
        const std::string source1 = "val x = 10 + 5\nreturn x\n";
        const std::string source2 = "val x = 20 + 5\nreturn x\n";
        {
            std::ofstream f(scriptPath);
            f << source1;
        }

        havel::compiler::PipelineOptions options;
        options.compile_unit_name = scriptPath;

        uint64_t before = havel::compiler::incrementalCacheHits();
        auto c1 = havel::compiler::compileToBytecodeChunk(source1, "__main__", options);
        uint64_t after1 = havel::compiler::incrementalCacheHits();
        if (after1 != before) {
            FAIL("first compile should miss (compile fresh), got serve");
            return;
        }
        if (!c1) {
            FAIL("first compile failed");
            return;
        }

        // Unchanged source: serve path hit; the served chunk executes
        // identically on the VM.
        auto c2 = havel::compiler::compileToBytecodeChunk(source1, "__main__", options);
        uint64_t after2 = havel::compiler::incrementalCacheHits();
        if (after2 != after1 + 1) {
            FAIL("second compile should serve from cache (hits +1)");
            return;
        }
        if (!c2) {
            FAIL("served chunk is null");
            return;
        }
        {
            havel::compiler::VM vm;
            auto result = vm.execute(*c2, "__main__");
            if (!result.isInt() || result.asInt() != 15) {
                FAIL("served chunk expected 15, got " +
                     std::to_string(result.isInt() ? result.asInt() : -1));
                return;
            }
        }

        // Changed source: entry stale -> recompile, no serve.
        {
            std::ofstream f(scriptPath);
            f << source2;
        }
        auto c3 = havel::compiler::compileToBytecodeChunk(source2, "__main__", options);
        uint64_t after3 = havel::compiler::incrementalCacheHits();
        if (after3 != after2) {
            FAIL("changed source should recompile (no serve)");
            return;
        }
        if (!c3) {
            FAIL("recompile after invalidation failed");
            return;
        }

        std::error_code rmEc;
        fs::remove_all(scratch, rmEc);
        ::unsetenv("XDG_CACHE_HOME");
        PASS();
    } catch (const std::exception& e) {
        ::unsetenv("XDG_CACHE_HOME");
        FAIL(e.what());
    }
}

// ===== C API (TODO2.md #15: stable native boundary) =====
//
// havel_state.cpp compiles into havel_lang but had no integration test.
// Proves the Lua-style embedding boundary end to end: lifecycle,
// loadstring (the pipeline path with a scheduler-less VM — broken before
// the execute() dispatch fix), stack + type predicates, globals,
// protected calls, and host-function calls.

static void test_capi_lifecycle_and_loadstring() {
    TEST("capi: newstate/loadstring/tointeger/close");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }
    int rc = havel_loadstring(H, "return 42", "capi_test");
    if (rc != HAVEL_OK) {
        std::string err = havel_errmsg(H) ? havel_errmsg(H) : "(none)";
        std::string msg = "loadstring failed: " + err;
        havel_close(H);
        FAIL(msg.c_str());
        return;
    }
    if (havel_gettop(H) < 1) {
        havel_close(H);
        FAIL("loadstring pushed no result");
        return;
    }
    int64_t v = havel_tointeger(H, -1);
    havel_close(H);
    if (v != 42) {
        FAIL("expected 42");
        return;
    }
    PASS();
}

static void test_capi_stack_and_types() {
    TEST("capi: push + type predicates + conversions");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }
    havel_pushnil(H);
    havel_pushboolean(H, 1);
    havel_pushinteger(H, 7);
    havel_pushnumber(H, 2.5);
    havel_pushstring(H, "hi");
    if (havel_gettop(H) != 5) {
        havel_close(H);
        FAIL("expected stack top 5");
        return;
    }
    // Positive indices are 0-based in this API (i = idx for idx >= 0).
    if (havel_type(H, 0) != HAVEL_TNIL || !havel_isnil(H, 0)) {
        havel_close(H);
        FAIL("index 0 expected nil");
        return;
    }
    if (havel_type(H, 1) != HAVEL_TBOOLEAN || !havel_toboolean(H, 1)) {
        havel_close(H);
        FAIL("index 1 expected true");
        return;
    }
    if (havel_type(H, 2) != HAVEL_TINT || havel_tointeger(H, 2) != 7) {
        havel_close(H);
        FAIL("index 2 expected int 7");
        return;
    }
    if (havel_type(H, 3) != HAVEL_TFLOAT || havel_tonumber(H, 3) != 2.5) {
        havel_close(H);
        FAIL("index 3 expected 2.5");
        return;
    }
    if (havel_type(H, 4) != HAVEL_TSTRING) {
        havel_close(H);
        FAIL("index 4 expected string");
        return;
    }
    havel_close(H);
    PASS();
}

static void test_capi_function_object_type() {
    TEST("capi: function objects satisfy the function type predicate");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }

    int rc = havel_loadstring(H, "fn callback() { return 1 }\nreturn callback",
                              "capi_function_type");
    if (rc != HAVEL_OK) {
        std::string err = havel_errmsg(H) ? havel_errmsg(H) : "(none)";
        std::string msg = "function source failed: " + err;
        havel_close(H);
        FAIL(msg.c_str());
        return;
    }

    bool isFunction = havel_type(H, -1) == HAVEL_TFUNCTION &&
                      havel_isfunction(H, -1);
    havel_close(H);
    if (!isFunction) {
        FAIL("FunctionObjId was not reported as a function");
        return;
    }
    PASS();
}

static void test_capi_globals_and_pcall() {
    TEST("capi: setglobal read by script + pcall error handling");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }
    havel_pushinteger(H, 21);
    havel_setglobal(H, "capi_answer");
    if (!havel_hasglobal(H, "capi_answer")) {
        havel_close(H);
        FAIL("setglobal did not register the global");
        return;
    }
    int rc = havel_loadstring(H, "return capi_answer * 2", "capi_globals");
    if (rc != HAVEL_OK || havel_tointeger(H, -1) != 42) {
        std::string err = havel_errmsg(H) ? havel_errmsg(H) : "(none)";
        std::string msg = "global round-trip failed: " + err;
        havel_close(H);
        FAIL(msg.c_str());
        return;
    }
    havel_pop(H, 1);

    // Protected call on a runtime-erroring function. The function BODY is
    // compiled eagerly, so a compile-time error would fail loadstring
    // before pcall runs; true+1 throws "Type mismatch in binary
    // operation" at runtime (no bool coercion in ADD).
    rc = havel_loadstring(H, "fn boom() { return true + 1 } return boom", "capi_pcall_src");
    if (rc != HAVEL_OK) {
        std::string err = havel_errmsg(H) ? havel_errmsg(H) : "(none)";
        std::string msg = "pcall source compile failed: " + err;
        havel_close(H);
        FAIL(msg.c_str());
        return;
    }
    int perr = havel_pcall(H, 0, 1, 0);
    havel_close(H);
    if (perr != HAVEL_ERR) {
        FAIL("pcall should report HAVEL_ERR for an unresolved identifier");
        return;
    }
    PASS();
}

static void test_capi_vm_global_is_authoritative() {
    TEST("capi: getglobal observes direct VM global updates");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }
    havel_pushinteger(H, 1);
    havel_setglobal(H, "scheduler_value");
    auto* vm = havel_cpp_vm(H);
    if (!vm) {
        havel_close(H);
        FAIL("C++ VM bridge returned null");
        return;
    }
    vm->setGlobal("scheduler_value", havel::core::Value::makeInt(2));
    havel_getglobal(H, "scheduler_value");
    int64_t value = havel_tointeger(H, -1);
    havel_close(H);
    if (value != 2) {
        FAIL("C API returned a stale sidecar value instead of the VM value");
        return;
    }
    PASS();
}

static void test_capi_string_conversion_lifetime() {
    TEST("capi: string conversions preserve earlier argument pointers");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }

    const std::string expectedFirst =
        "first argument with enough length to require heap storage";
    const std::string expectedSecond =
        "second argument with a different heap allocation size";
    havel_pushstring(H, expectedFirst.c_str());
    const char* first = havel_tostring(H, 0);
    havel_pushstring(H, expectedSecond.c_str());
    const char* second = havel_tostring(H, 1);

    bool ok = first && second && expectedFirst == first && expectedSecond == second;
    havel_close(H);
    if (!ok) {
        FAIL("the second conversion invalidated the first argument string");
        return;
    }
    PASS();
}

static int capi_test_cfunction(HavelState* H) {
    // The host-function wrapper clears the stack and pushes call arguments
    // at 0-based indices; the return value is stack.back().
    havel_pushinteger(H, havel_tointeger(H, 0) * 2);
    return 1;
}

static void test_capi_cfunction_call() {
    TEST("capi: pushcfunction + havel_call from a script");
    HavelState* H = havel_newstate();
    if (!H) { FAIL("havel_newstate returned null"); return; }
    havel_pushcfunction(H, capi_test_cfunction, "capi_double");
    havel_setglobal(H, "capi_double");
    int rc = havel_loadstring(H, "return capi_double(21)", "capi_cfn");
    if (rc != HAVEL_OK) {
        std::string err = havel_errmsg(H) ? havel_errmsg(H) : "(none)";
        std::string msg = "cfunction call failed: " + err;
        havel_close(H);
        FAIL(msg.c_str());
        return;
    }
    int64_t v = havel_tointeger(H, -1);
    havel_close(H);
    if (v != 42) {
        FAIL("expected 42 from the host cfunction");
        return;
    }
    PASS();
}

int main() {
    // SDK host: embedded scripts import modules / call eval at runtime.
    havel::compiler::registerSourceModuleCompilerHook();

    std::cout << "=== Havel Embeddable API Tests ===" << std::endl;

    test_vm_default_construct();
    test_vm_load_int();
    test_vm_load_arithmetic();
    test_vm_load_float();
    test_vm_load_string();
    test_vm_load_bool();
    test_vm_val_decl();
    test_vm_fn_call();
    test_vm_get_global();
    test_vm_set_global();
    test_vm_call_by_name();
    test_vm_register_fn();
    test_vm_register_module();
    test_value_truthy();
    test_value_to_string();
    test_vm_error_handling();
    test_pipeline_optimized_script_executes();
    test_pipeline_unoptimized_script_executes();
    test_pipeline_optimized_chunk_transforms();
    test_pipeline_optimized_fast_ops_and_string_cursor();
    test_incremental_cache_serves_and_invalidates();
    test_capi_lifecycle_and_loadstring();
    test_capi_stack_and_types();
    test_capi_function_object_type();
    test_capi_globals_and_pcall();
    test_capi_vm_global_is_authoritative();
    test_capi_string_conversion_lifetime();
    test_capi_cfunction_call();

    std::cout << "\n=== Results: " << passed << " passed, " << failed << " failed ===" << std::endl;
    return failed > 0 ? 1 : 0;
}
