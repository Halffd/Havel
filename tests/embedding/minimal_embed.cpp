// minimal_embed.cpp — the architectural invariant test.
//
// Links ONLY libhavel_lang (runtime + compiler) and libhavel_core. If a Qt
// symbol ever re-enters those archives, this target fails to link (the
// executable deliberately does not link Qt), and
// scripts/ci/embedding-qt-audit.sh fails on the Qt-mangled symbols in the
// archives. See the embedding-qt-invariant ctest entry.

#include "havel-lang/capi/havel.h"
#include "havel-lang/compiler/core/SourceModuleCompilerHook.hpp"

#include <cstdio>
#include <cstring>

static int failures = 0;

static void check(int cond, const char *name) {
  std::printf("%s: %s\n", cond ? "PASS" : "FAIL", name);
  if (!cond)
    failures++;
}

int main() {
  // SDK hosts install the parse+compile pipeline at startup; without it the
  // runtime answers every loadstring with "no compiler available".
  havel::compiler::registerSourceModuleCompilerHook();

  HavelState *H = havel_newstate();
  if (!H) {
    std::printf("FAIL: havel_newstate returned null\n");
    return 1;
  }
  check(H != nullptr, "havel_newstate");

  // Pure-language arithmetic: compiler + VM, no host services.
  int rc = havel_loadstring(H, "return 40 + 2", "embed_arith");
  if (rc != HAVEL_OK) {
    std::printf("  loadstring error: %s\n", havel_lasterror(H));
  }
  check(rc == HAVEL_OK, "loadstring arithmetic");
  if (rc == HAVEL_OK) {
    int top = havel_gettop(H);
    // The C API stack is 0-based: the last pushed value sits at top-1.
    double v = havel_tonumber(H, top - 1);
    check(v == 42.0, "arithmetic result 42");
  }

  // Runtime stdlib reachable from an embedding: string method call.
  rc = havel_loadstring(H, "return \"hello\".upper()", "embed_string");
  check(rc == HAVEL_OK, "loadstring string.upper");
  if (rc == HAVEL_OK) {
    int top = havel_gettop(H);
    const char *s = havel_tostring(H, top - 1);
    check(s != nullptr && std::strcmp(s, "HELLO") == 0, "string.upper result");
  }

  // Error surface: a syntax error must surface as HAVEL_ERR, not a crash.
  rc = havel_loadstring(H, "this is not (valid havel {{{", "embed_bad");
  check(rc == HAVEL_ERR, "syntax error surfaces as HAVEL_ERR");

  // Iteration works for both C-API sidecar arrays and VM-heap arrays. Each
  // successful step pushes the key and value; the caller pops both.
  havel_settop(H, 0);
  havel_pusharray(H);
  for (int64_t i = 1; i <= 3; ++i) {
    havel_pushinteger(H, i);
    havel_arrayappend(H, 0);
  }
  int iterations = 0;
  int64_t sum = 0;
  while (havel_iternext(H, 0)) {
    check(havel_tointeger(H, -2) == iterations, "sidecar iteration index");
    sum += havel_tointeger(H, -1);
    havel_pop(H, 2);
    ++iterations;
  }
  check(iterations == 3 && sum == 6, "sidecar array iteration");

  havel_settop(H, 0);
  rc = havel_loadstring(H, "return [4, 5, 6]", "embed_heap_iteration");
  check(rc == HAVEL_OK, "loadstring heap array");
  iterations = 0;
  sum = 0;
  while (havel_iternext(H, 0)) {
    check(havel_tointeger(H, -2) == iterations, "heap iteration index");
    sum += havel_tointeger(H, -1);
    havel_pop(H, 2);
    ++iterations;
  }
  check(iterations == 3 && sum == 15, "heap array iteration");

  havel_gc(H, HAVEL_GC_STOP);
  havel_gc(H, HAVEL_GC_RESTART);
  havel_gc(H, HAVEL_GC_COLLECT);
  check(havel_rawlen(H, 0) == 3, "GC preserves C-API stack roots");

  check(havel_ffi_typeid(H, "int32") > 0, "FFI type registry");
  check(havel_ffi_sizeof(H, "int32") == sizeof(int32_t), "FFI type size");
  check(havel_ffi_alignof(H, "int32") == alignof(int32_t), "FFI type alignment");
  auto *numbers = static_cast<int32_t *>(havel_ffi_alloc(H, "int32", 2));
  check(numbers != nullptr, "FFI array allocation");
  if (numbers) {
    havel_ffi_set_int32(H, numbers + 1, 42);
    check(havel_ffi_get_int32(H, numbers + 1) == 42, "FFI array accessors");
    check(havel_ffi_cast(H, "int32", numbers) == numbers, "FFI checked cast");
  }
  havel_ffi_free(H, numbers);
  auto *byte = static_cast<int8_t *>(havel_ffi_alloc(H, "int8", 1));
  check(havel_ffi_cast(H, "int64", byte) == nullptr, "FFI cast rejects oversized type");
  havel_ffi_free(H, byte);
  havel_ffi_cdef(H, "typedef int32 embed_int;");
  check(havel_ffi_sizeof(H, "embed_int") == sizeof(int32_t), "FFI cdef typedef");
#if defined(__linux__)
  void *libc = havel_ffi_load(H, "libc.so.6");
  check(libc != nullptr, "FFI dynamic library load");
  check(havel_ffi_sym(H, libc, "strlen") != nullptr, "FFI dynamic symbol lookup");
  havel_ffi_unload(H, libc);
#endif

  // A thread shares its parent's VM. Resuming a generator executes through
  // each yield and finally returns the generator's result.
  HavelState *co = havel_newthread(H);
  check(co != nullptr, "havel_newthread");
  rc = havel_loadstring(
      co, "co fn gen() { yield 10; yield 20; return 30 } return gen", "embed_coroutine");
  check(rc == HAVEL_OK, "loadstring generator");
  int status = havel_resume(H, co, 0);
  if (status != HAVEL_YIELD || havel_tointeger(H, -1) != 10)
    std::printf("  resume 1: status=%d top=%d value=%lld error=%s\n", status,
                havel_gettop(H), static_cast<long long>(havel_tointeger(H, -1)),
                havel_errmsg(co));
  check(status == HAVEL_YIELD && havel_tointeger(H, -1) == 10, "resume first yield");
  havel_pop(H, 1);
  status = havel_resume(H, co, 0);
  if (status != HAVEL_YIELD || havel_tointeger(H, -1) != 20)
    std::printf("  resume 2: status=%d top=%d value=%lld error=%s\n", status,
                havel_gettop(H), static_cast<long long>(havel_tointeger(H, -1)),
                havel_errmsg(co));
  check(status == HAVEL_YIELD && havel_tointeger(H, -1) == 20, "resume second yield");
  havel_pop(H, 1);
  status = havel_resume(H, co, 0);
  if (status != HAVEL_OK || havel_tointeger(H, -1) != 30)
    std::printf("  resume 3: status=%d top=%d value=%lld error=%s\n", status,
                havel_gettop(H), static_cast<long long>(havel_tointeger(H, -1)),
                havel_errmsg(co));
  check(status == HAVEL_OK && havel_tointeger(H, -1) == 30, "resume generator return");
  havel_pop(H, 1);
  check(havel_status(H, co) == HAVEL_DEAD, "completed coroutine is dead");
  status = havel_resume(H, co, 0);
  check(status == HAVEL_ERR, "completed coroutine cannot resume");
  havel_close(co);

  havel_close(H);
  check(failures == 0, "no failures");
  return failures == 0 ? 0 : 1;
}
