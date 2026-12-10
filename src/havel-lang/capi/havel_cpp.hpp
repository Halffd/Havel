#pragma once

#include "havel.h"
#include <cstdint>

// C++ embedding access to the VM already owned by HavelState. This keeps
// scheduler and callback lifetime in the existing C++ runtime instead of
// recreating them through synthetic C API globals.
namespace havel::compiler {
class VM;
}

havel::compiler::VM* havel_cpp_vm(HavelState* H);
uint64_t havel_cpp_register_callback(HavelState* H, int idx);
