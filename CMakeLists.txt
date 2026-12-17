cmake_minimum_required(VERSION 3.16)
project(Havel VERSION 0.3.4 LANGUAGES C CXX)

# Resolve shared libraries that live in the build tree (havel_ffi_types.so)
# relative to the binary rather than through the absolute path CMake bakes
# into RUNPATH. Must be set before any target is created.
set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)

# -- build source identity ---------------------------------------------------
# Stamps the binary with the exact git commit it was built from so
# regression reports can name the commit ("havel --version" shows it).
#
# These values are derived at BUILD time, not configure time. A configure-time
# value is frozen into an object's command line, so an incremental rebuild
# that follows new commits keeps advertising the commit CMake was last
# CONFIGURED at - the "new code, old stamp" state recorded in
# docs/known-issues/build-commit-stamp-is-configure-time-only.md.
# BuildIdentity.generated.hpp is a real file dependency instead: Ninja
# re-derives it whenever HEAD, the refs or the index move, and rebuilds only
# the files that include it.
#
# A packager that builds from a source tarball (no git binary, no .git) can
# pass -DHAVEL_BUILD_COMMIT=<sha> -DHAVEL_BUILD_BRANCH=<name>
# -DHAVEL_BUILD_DIRTY=<state> to stamp the same identity. Those seeds are a
# fallback, never an override, so a value left in CMakeCache by an earlier
# configure cannot pin a live checkout forever - that is the staleness this
# mechanism removes. "unknown" is reported only when nothing ever knew.
set(HAVEL_BUILD_IDENTITY_HEADER
    "${CMAKE_BINARY_DIR}/generated/BuildIdentity.generated.hpp")
# Values substituted into the generator. Everything the generator needs is
# passed explicitly: it runs as `cmake -P`, where CMAKE_SOURCE_DIR is the
# working directory and would be wrong.
set(HAVEL_GITPROBE_CMAKE
    "${CMAKE_SOURCE_DIR}/cmake/GitProbe.cmake")
set(HAVEL_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
configure_file(${CMAKE_SOURCE_DIR}/cmake/BuildIdentity.cmake.in
               ${CMAKE_BINARY_DIR}/BuildIdentity.cmake @ONLY)
# .git itself covers a linked worktree, whose .git is a pointer file.
file(GLOB_RECURSE _HAVEL_GIT_IDENTITY_DEPS
    "${CMAKE_SOURCE_DIR}/.git/HEAD"
    "${CMAKE_SOURCE_DIR}/.git/index"
    "${CMAKE_SOURCE_DIR}/.git/packed-refs"
    "${CMAKE_SOURCE_DIR}/.git/refs/*"
    "${CMAKE_SOURCE_DIR}/.git/worktrees/*/HEAD")
add_custom_command(
    OUTPUT ${HAVEL_BUILD_IDENTITY_HEADER}
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_BINARY_DIR}/BuildIdentity.cmake
    DEPENDS ${CMAKE_BINARY_DIR}/BuildIdentity.cmake
            ${CMAKE_SOURCE_DIR}/cmake/BuildIdentity.cmake.in
            ${CMAKE_SOURCE_DIR}/cmake/GitProbe.cmake
            ${_HAVEL_GIT_IDENTITY_DEPS}
    COMMENT "Deriving build identity (commit, branch, dirty)")
add_custom_target(gen_build_identity ALL
    DEPENDS ${HAVEL_BUILD_IDENTITY_HEADER})
include(FindPkgConfig)

# ==============================================================================
# PLATFORM DETECTION (MUST RUN BEFORE ANY DEPENDENCY CHECKS)
# ==============================================================================
set(LINUX FALSE)
set(WINDOWS FALSE)
set(MACOS FALSE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(LINUX TRUE)
    message(STATUS "Platform:        Linux")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows" OR MINGW OR MSYS OR CYGWIN)
    set(WINDOWS TRUE)
    message(STATUS "Platform:        Windows (${CMAKE_SYSTEM_NAME})")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(MACOS TRUE)
    message(STATUS "Platform:        macOS")
else()
    message(STATUS "Platform:        Unknown (${CMAKE_SYSTEM_NAME}) - treating as generic POSIX")
endif()

# ==============================================================================
# PLATFORM-SPECIFIC LINKER / COMPILE FLAG SHIMS
# ==============================================================================
# GNU ld groups resolve the havel_core <-> havel_runtime symbol cycle. MSVC's
# link.exe and lld-link do not need them (and reject the flags), so they expand
# to nothing on Windows. The cycle is still resolved because link.exe scans
# archives iteratively by default.
if(WINDOWS)
    set(HAVEL_LINK_GROUP_BEGIN "")
    set(HAVEL_LINK_GROUP_END "")
    set(HAVEL_DL_LIBS "")
    set(HAVEL_NO_LTO_FLAG "")
    set(HAVEL_VISIBILITY_FLAGS "")
    set(HAVEL_ALLOW_UNRESOLVED "")
    set(HAVEL_EXPORT_DYNAMIC "")
    set(HAVEL_NO_GC_SECTIONS "")
    set(HAVEL_NO_PIE_FLAG "")
else()
    # These MUST be the literal GNU flags, not "${VAR}" of themselves.
    # An undefined CMake variable expands to the empty string, so a
    # self-referential set() silently erases the flag instead of defining it.
    # Losing --start-group/--end-group here does not fail loudly: the
    # havel_core <-> havel_runtime cycle then fails to resolve at link time,
    # which is the exact failure these groups exist to prevent.
    set(HAVEL_LINK_GROUP_BEGIN "-Wl,--start-group")
    set(HAVEL_LINK_GROUP_END "-Wl,--end-group")
    set(HAVEL_DL_LIBS "dl")
    set(HAVEL_NO_LTO_FLAG "-fno-lto")
    set(HAVEL_VISIBILITY_FLAGS "-fvisibility=hidden -fvisibility-inlines-hidden")
    set(HAVEL_ALLOW_UNRESOLVED "-Wl,--allow-shlib-undefined")
    set(HAVEL_EXPORT_DYNAMIC "-Wl,--export-dynamic")
    set(HAVEL_NO_GC_SECTIONS "-Wl,--no-gc-sections")
    set(HAVEL_NO_PIE_FLAG "-no-pie")
endif()

# libm is a separate library on ELF platforms and is part of the CRT on
# Windows. Linking it by name on MSVC fails with
# "LNK1181: cannot open input file 'm.lib'".
if(WINDOWS)
    set(HAVEL_MATH_LIBS "")
else()
    set(HAVEL_MATH_LIBS "m")
endif()

# ==============================================================================
# BUILD OPTIONS - Define these FIRST before any logic
# ==============================================================================
option(USE_CLANG "Force use of Clang compiler" ON)
option(ENABLE_LLVM "Enable LLVM JIT compilation" OFF)
option(ENABLE_CRANELIFT "Build the Cranelift backend prototype (requires cargo)" OFF)
option(ENABLE_TESTS "Enable building tests" ON)
option(ENABLE_HAVEL_LANG "Enable Havel language compilation" ON)
option(ENABLE_HVDB "Build Havel debugger (hvdb)" ON)
option(ENABLE_HAVEL_DAP "Build DAP server (havel-dap)" ON)
option(ENABLE_HVTEST "Build test runner (hvtest)" ON)
option(ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASAN/UBSAN)" OFF)
option(ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)
option(ENABLE_ASAN "Enable AddressSanitizer (default ON for Debug)" ON)
option(ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer (default ON for Debug)" ON)

# ASAN/UBSAN configuration options
option(ASAN_DETECT_LEAKS "ASAN: Detect memory leaks" ON)
option(ASAN_DETECT_ODR_VIOLATION "ASAN: Detect ODR violations" ON)
option(ASAN_DETECT_STACK_USE_AFTER_RETURN "ASAN: Detect stack-use-after-return" ON)
option(ASAN_DETECT_INITIALIZATION_ORDER_FIASCO "ASAN: Detect initialization order issues" ON)
option(ASAN_ALLOCATOR_MAY_RETURN_NULL "ASAN: Allow allocator to return null" OFF)
option(ASAN_ABORT_ON_ERROR "ASAN: Abort on error (for debugging)" OFF)
option(UBSAN_ABORT_ON_ERROR "UBSAN: Abort on error" OFF)

# ThreadSanitizer must instrument every target, not just `havel`. TSAN can only
# see a memory access if the code performing it was compiled with
# -fsanitize=thread, so with flags on the executable alone every race inside
# havel_lang (Scheduler, Fiber, VM) stayed invisible and the TSAN build silently
# reported nothing. These global options are set before any target is created.
#
# Scoped to ENABLE_TSAN on purpose: ASAN/UBSAN keep their existing per-target
# wiring below, so the default Debug dev build is unchanged.
if(ENABLE_TSAN AND CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WINDOWS)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()
option(UBSAN_ALIGNMENT "UBSAN: Check alignment" ON)
option(UBSAN_BOOL "UBSAN: Check bool" ON)
option(UBSAN_ENUM "UBSAN: Check enum" ON)
option(UBSAN_FLOAT_CAST_OVERFLOW "UBSAN: Check float cast overflow" ON)
option(UBSAN_FLOAT_DIVIDE_BY_ZERO "UBSAN: Check float divide by zero" ON)
option(UBSAN_FUNCTION "UBSAN: Check function" ON)
option(UBSAN_INTEGER "UBSAN: Check integer" ON)
option(UBSAN_NULL "UBSAN: Check null" ON)
option(UBSAN_POINTER_OVERFLOW "UBSAN: Check pointer overflow" ON)
option(UBSAN_RETURN "UBSAN: Check return" ON)
option(UBSAN_SHIFT "UBSAN: Check shift" ON)
option(UBSAN_SIGNED_INTEGER_OVERFLOW "UBSAN: Check signed integer overflow" ON)
option(UBSAN_UNREACHABLE "UBSAN: Check unreachable" ON)
option(UBSAN_VLA_BOUND "UBSAN: Check VLA bound" ON)

# UI Backend Options
set(UI_BACKEND "QT" CACHE STRING "UI Backend to use (QT, GTK, IMGUI, NATIVE, AUTO)")
set_property(CACHE UI_BACKEND PROPERTY STRINGS QT GTK IMGUI NATIVE AUTO)
option(ENABLE_GTK "Enable GTK4 native backend" OFF)
option(ENABLE_IMGUI "Enable Dear ImGui native backend" OFF)
option(ENABLE_QT "Enable Qt6 native backend (default)" ON)
option(ENABLE_QT_UI_BACKEND "Build in-process Qt6 UI backend (fallback to dynamic extension)" ON)
option(ENABLE_HEADLESS "Build without any GUI backend (server/headless mode)" OFF)
# Headless builds must drop Qt-only host modules before the source glob at
# line 1078; the later auto-select block runs too late and left *_gui sources
# in havel_modules while skipping the havel_gui target.
if(ENABLE_HEADLESS)
  set(ENABLE_QT_UI_BACKEND OFF)
endif()
option(ENABLE_MODULE_PLUGINS "Build stdlib/host modules as .so plugins" OFF)
option(PORTABLE_BUILD "Produce portable binaries (omit -march=native; for distro packaging)" OFF)

# set(CMAKE_PREFIX_PATH /usr ${CMAKE_PREFIX_PATH})
# set(Qt6_DIR /usr/lib/cmake/Qt6 CACHE PATH "Path to Qt6 CMake config" FORCE)
# ==============================================================================
# COMPILER AND STANDARDS CONFIGURATION
# ==============================================================================
# Validate compiler choice
if(USE_CLANG AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(WARNING
        "USE_CLANG is ON but compiler is ${CMAKE_CXX_COMPILER_ID}. "
        "Set CC=clang CXX=clang++ before running cmake for best results."
    )
endif()

# Language standards
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Build type default
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# -march=native produces binaries tied to the build host CPU. Distro packages
# and Docker images must set PORTABLE_BUILD=ON to stay distributable.
set(HAVEL_ARCH_FLAGS "")
if(NOT PORTABLE_BUILD AND NOT WINDOWS)
    set(HAVEL_ARCH_FLAGS "-march=native")
endif()

# Compiler-specific flags
# -fuse-ld=lld is applied only when the system lld actually runs. A distro
# upgrade can orphan it: /usr/bin/ld.lld linked against libLLVM.so.22.1 while
# the box now ships only libLLVM.so.21.1/23.1, so every link dies with
# "error while loading shared libraries" plus "clang++: error: unable to
# execute command". Probe the binary clang would actually invoke and fall
# back to the compiler default rather than hard-failing the whole build.
set(HAVEL_LLD_LINK_FLAG "")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT WINDOWS)
    execute_process(
        COMMAND ${CMAKE_CXX_COMPILER} -print-prog-name=ld.lld
        OUTPUT_VARIABLE _havel_lld_path
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(_havel_lld_path)
        execute_process(
            COMMAND ${_havel_lld_path} --version
            RESULT_VARIABLE _havel_lld_status
            OUTPUT_QUIET ERROR_QUIET)
        if(_havel_lld_status EQUAL 0)
            set(HAVEL_LLD_LINK_FLAG "-fuse-ld=lld")
        else()
            message(STATUS "lld unusable (${_havel_lld_path}, status ${_havel_lld_status}); using default linker")
        endif()
    endif()
endif()

if(WINDOWS AND CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
    # clang-cl / MSVC: use MSVC-style flags. No -march, -fvisibility, or GNU
    # ld flags. UCRT is the default runtime on modern Windows SDKs.
    #
    # Gated on the compiler ID, not on WINDOWS. A Windows build with a
    # GNU-style driver (MinGW gcc/g++) would otherwise be handed /Od /Zi /W4,
    # which it reads as linker input files and fails on for every single
    # translation unit.
    # /utf-8 is mandatory, not cosmetic. The sources are UTF-8 (em-dashes in
    # comments, E2 80 94). MSVC otherwise reads them in the system ANSI code
    # page, and this machine's is 932 (Shift_JIS), where E2 80 decodes as one
    # character and the trailing 94 swallows the byte after it - frequently the
    # newline. The result is a line that comments out the next one and a burst
    # of unrelated-looking "syntax error" diagnostics. /utf-8 also makes MSVC
    # emit UTF-8 narrow literals, which is what the Linux build already does.
    set(CMAKE_CXX_FLAGS_DEBUG "/utf-8 /Od /Zi /W4 /wd4100 /wd4101 /wd4189")
    set(CMAKE_CXX_FLAGS_RELEASE "/utf-8 /O2 /DNDEBUG")
    set(CMAKE_C_FLAGS_DEBUG "/utf-8 /Od /Zi /W4")
    set(CMAKE_C_FLAGS_RELEASE "/utf-8 /O2 /DNDEBUG")
    # The tree uses the POSIX spellings of the CRT throughout (strdup, fopen,
    # sscanf, getenv, strcpy). MSVC keeps those as deprecated aliases of the
    # _s variants and emits C4996 for every call. src/core/automation compiles
    # with /WX, so there those warnings are fatal, not cosmetic. Suppressing
    # them keeps one source spelling for both platforms instead of littering
    # the tree with per-platform #ifdef around ordinary string calls.
    #
    # NOMINMAX belongs here too, and not only in src/include/havel_platform.h.
    # <windows.h> defines min/max as function-like macros that break every
    # std::min/std::max call and the real min()/max() templates in
    # src/utils/Util.hpp. Defining it per-header only works when
    # havel_platform.h happens to be reached first, and it is not: a header
    # such as Util.hpp can be pulled in behind a <windows.h> from somewhere
    # else in the include graph. On the compiler command line it is set before
    # every include in every translation unit, which is the only ordering that
    # actually holds. Util.hpp compiles standalone and fails inside havel_core,
    # which is exactly that ordering problem.
    #
    # add_compile_definitions, not another CMAKE_*_FLAGS assignment, because
    # the _FLAGS variables above are set per-config and would be lost.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)

    # WINDOWS as a preprocessor macro, so the tree's `#ifdef WINDOWS` guards
    # actually fire on a Windows build. CMake's WINDOWS is a variable, not a
    # macro, so without this none of them did. The one that matters most is
    # src/core/io/WindowsIOBackend.hpp, which keeps the real Win32 backend
    # inside `#ifdef WINDOWS` and a stub returning false in the `#else`; that
    # is why the ported Windows input backend was dead code.
    #
    # Defining it costs errors unless every all-caps WINDOWS identifier is
    # gone first. Clipboard::Method had an enumerator named WINDOWS, which the
    # macro rewrote to 1 and which broke the enum; it is now WIN32. A
    # case-sensitive sweep of src/ and include/ reports zero bare all-caps
    # WINDOWS identifiers left, so the macro has nothing left to collide with.
    # Recompile and read that sweep before re-adding this if a new all-caps
    # WINDOWS identifier is ever introduced.
    add_compile_definitions(WINDOWS)
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "/OPT:REF /OPT:ICF")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g -gsplit-dwarf -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable")
    # No -ffast-math: core::Value is NaN-boxed (QNAN = 0x7ff8... is the
    # boxing tag). -ffast-math tells the compiler NaN values cannot exist,
    # making every tagged value undefined behavior. Observed: release
    # binaries built with it segfault at exit on a wild vtable call
    # (EventListener::Stop -> backend_->Shutdown); -fno-fast-math is clean,
    # with and without -g.
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 ${HAVEL_ARCH_FLAGS} -DNDEBUG -fno-fast-math ${HAVEL_VISIBILITY_FLAGS} -Wno-nan-infinity-disabled")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${HAVEL_LLD_LINK_FLAG} -Wl,--as-needed -Wl,--gc-sections -Wl,-z,nocopyreloc")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g -gsplit-dwarf -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable")
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 ${HAVEL_ARCH_FLAGS} -flto=auto -DNDEBUG -fno-fast-math ${HAVEL_VISIBILITY_FLAGS} -Wno-nan-infinity-disabled -fabi-version=14 -fno-gnu-unique")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "-flto=auto -Wl,--as-needed -Wl,--gc-sections -Wl,-z,nocopyreloc")
endif()

# LTO configuration - use thin LTO for faster builds, disable for debug
include(CheckIPOSupported)
check_ipo_supported(RESULT LTO_SUPPORTED OUTPUT LTO_OUTPUT)
if(LTO_SUPPORTED AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
find_program(CCACHE ccache)
if(CCACHE)
    set(CMAKE_CXX_COMPILER_LAUNCHER ccache)
    message("Using ccache")
endif()
# ==============================================================================
# DEPENDENCY VALIDATION
# ==============================================================================
# Critical: LLVM requires Havel Lang
if(ENABLE_LLVM AND NOT ENABLE_HAVEL_LANG)
    message(STATUS
        "LLVM JIT compilation requires Havel Language support. "
        "Automatically enabling ENABLE_HAVEL_LANG."
    )
    set(ENABLE_HAVEL_LANG ON CACHE BOOL "Auto-enabled for LLVM dependency" FORCE)
endif()

# ==============================================================================
# REQUIRED SYSTEM DEPENDENCIES
# ==============================================================================
if(WINDOWS)
  find_package(PkgConfig QUIET)
else()
  find_package(PkgConfig REQUIRED)
endif()
find_package(Threads REQUIRED)
if(WINDOWS)
  find_package(OpenGL QUIET)
else()
  find_package(OpenGL REQUIRED)
endif()

# X11 stack - Linux/X11 only
set(HAVE_X11 FALSE)
if(LINUX)
    find_package(X11 QUIET)
    if(X11_FOUND)
        set(HAVE_X11 TRUE)
        add_definitions(-DHAVE_X11)
        message(STATUS "X11:             ✓ FOUND")

        find_library(XTEST_LIB Xtst)
        find_library(XRANDR_LIB Xrandr)
        find_library(XINERAMA_LIB Xinerama)
        find_library(XI_LIBRARIES Xi)
        find_library(XCOMPOSITE_LIBRARIES Xcomposite)
        find_library(XDAMAGE_LIBRARIES Xdamage)
        find_library(XKB_LIBRARIES xkbcommon)
    else()
        message(STATUS "X11:             ✗ NOT FOUND (will use headless/Windows paths)")
    endif()
else()
    message(STATUS "X11:             ✗ SKIPPED (non-Linux platform)")
endif()

find_package(fmt CONFIG QUIET)
if(NOT fmt_FOUND)
    pkg_check_modules(FMT QUIET fmt)
    if(FMT_FOUND)
        if(NOT TARGET fmt::fmt)
            add_library(fmt::fmt UNKNOWN IMPORTED)
            set_target_properties(fmt::fmt PROPERTIES
                IMPORTED_LOCATION "${FMT_LINK_LIBRARIES}"
                INTERFACE_INCLUDE_DIRECTORIES "${FMT_INCLUDE_DIRS}"
            )
            if(FMT_CFLAGS_OTHER)
                set_target_properties(fmt::fmt PROPERTIES
                    INTERFACE_COMPILE_OPTIONS "${FMT_CFLAGS_OTHER}"
                )
            endif()
        endif()
        set(fmt_FOUND TRUE)
    else()
        find_library(FMT_LIBRARY NAMES fmt libfmt)
        find_path(FMT_INCLUDE_DIR NAMES fmt/core.h)
        if(FMT_LIBRARY AND FMT_INCLUDE_DIR)
            if(NOT TARGET fmt::fmt)
                add_library(fmt::fmt UNKNOWN IMPORTED)
                set_target_properties(fmt::fmt PROPERTIES
                    IMPORTED_LOCATION "${FMT_LIBRARY}"
                    INTERFACE_INCLUDE_DIRECTORIES "${FMT_INCLUDE_DIR}"
                )
            endif()
            set(fmt_FOUND TRUE)
        endif()
    endif()
endif()
# Windows fallback: fetch fmt from source if no system package is available.
if(NOT fmt_FOUND AND WINDOWS)
    include(FetchContent)
    FetchContent_Declare(fmt
        GIT_REPOSITORY https://github.com/fmtlib/fmt.git
        GIT_TAG 11.0.2
    )
    set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(fmt)
    set(fmt_FOUND TRUE)
endif()
if(NOT fmt_FOUND)
    message(FATAL_ERROR
        "fmt library not found. Install it using one of:\n"
        "  MSYS2/MinGW: pacman -S mingw-w64-x86_64-fmt\n"
        "  Ubuntu/Debian: apt install libfmt-dev\n"
        "  Fedora/RHEL: dnf install fmt-devel\n"
        "  Arch: pacman -S fmt\n"
        "Or set fmt_DIR to the directory containing fmtConfig.cmake"
    )
endif()

find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    pkg_check_modules(NLOHMANN_JSON QUIET nlohmann_json)
    if(NLOHMANN_JSON_FOUND)
        if(NOT TARGET nlohmann_json::nlohmann_json)
            add_library(nlohmann_json::nlohmann_json UNKNOWN IMPORTED)
            set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES "${NLOHMANN_JSON_INCLUDE_DIRS}"
            )
            if(NLOHMANN_JSON_CFLAGS_OTHER)
                set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
                    INTERFACE_COMPILE_OPTIONS "${NLOHMANN_JSON_CFLAGS_OTHER}"
                )
            endif()
        endif()
        set(nlohmann_json_FOUND TRUE)
    else()
        find_path(NLOHMANN_JSON_INCLUDE_DIR NAMES nlohmann/json.hpp)
        if(NLOHMANN_JSON_INCLUDE_DIR)
            if(NOT TARGET nlohmann_json::nlohmann_json)
                add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)
                set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
                    INTERFACE_INCLUDE_DIRECTORIES "${NLOHMANN_JSON_INCLUDE_DIR}"
                )
            endif()
            set(nlohmann_json_FOUND TRUE)
        endif()
    endif()
endif()
if(NOT nlohmann_json_FOUND AND WINDOWS)
    include(FetchContent)
    FetchContent_Declare(nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG v3.11.3
    )
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(nlohmann_json)
    set(nlohmann_json_FOUND TRUE)
endif()
if(NOT nlohmann_json_FOUND)
    message(FATAL_ERROR
        "nlohmann_json library not found. Install it using one of:\n"
        "  MSYS2/MinGW: pacman -S mingw-w64-x86_64-nlohmann-json\n"
        "  Ubuntu/Debian: apt install nlohmann-json3-dev\n"
        "  Fedora/RHEL: dnf install json-devel\n"
        "  Arch: pacman -S nlohmann-json\n"
        "Or set nlohmann_json_DIR to the directory containing nlohmann_jsonConfig.cmake"
    )
endif()

# Optional: GNU Readline for REPL line-editing/history (Linux/macOS only)
if(NOT WINDOWS)
    find_library(READLINE_LIB readline)
endif()
if(READLINE_LIB)
    message(STATUS "Readline:       ✓ ENABLED")
else()
    message(STATUS "Readline:       ✗ NOT FOUND (REPL falls back to std::getline)")
endif()

# D-Bus (optional - disabled, not used; Linux-only)
set(DBUS_FOUND FALSE)
if(LINUX)
    pkg_check_modules(DBUS QUIET dbus-1)
endif()
if(DBUS_FOUND)
    message(STATUS "D-Bus:          ✓ FOUND (not linked, feature disabled)")
else()
    message(STATUS "D-Bus:          ✗ SKIPPED (not required)")
endif()

# libcurl (HTTP client)
pkg_check_modules(CURL QUIET libcurl)
if(NOT CURL_FOUND)
    find_package(CURL QUIET)
    if(CURL_FOUND)
        set(CURL_LIBRARIES ${CURL_LIBRARIES})
        set(CURL_INCLUDE_DIRS ${CURL_INCLUDE_DIRS})
    endif()
endif()
if(NOT CURL_FOUND)
    message(WARNING "libcurl not found - HTTP/network features will be stubbed")
    set(CURL_LIBRARIES "")
    set(CURL_INCLUDE_DIRS "")
endif()

# PipeWire (optional - Linux only)
set(PIPEWIRE_FOUND FALSE)
set(PIPEWIRE_LIBRARIES "")
set(PIPEWIRE_INCLUDE_DIRS "")
if(LINUX)
    pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
endif()
if(PIPEWIRE_FOUND)
    message(STATUS "PipeWire:        ✓ ENABLED (${PIPEWIRE_VERSION})")
else()
    message(STATUS "PipeWire:        ✗ NOT FOUND")
endif()

# libffi (for FFI - Foreign Function Interface)
pkg_check_modules(LIBFFI QUIET libffi)
if(LIBFFI_FOUND)
    message(STATUS "libffi:       ✓ FOUND (${LIBFFI_VERSION})")
    set(HAVE_LIBFFI 1)
else()
    message(STATUS "libffi:       ✗ NOT FOUND (FFI will be limited)")
    set(HAVE_LIBFFI 0)
endif()

# X11 extensions were already handled above in the X11 Linux block.
# Duplicate legacy checks removed; the variables above are the source of truth.

# ==============================================================================
# WAYLAND SUPPORT
# ==============================================================================
if(NOT WINDOWS)
pkg_check_modules(WAYLAND REQUIRED wayland-client wayland-protocols)
pkg_check_modules(XKBCOMMON REQUIRED xkbcommon)
pkg_check_modules(FREETYPE REQUIRED freetype2)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# Protocol generation setup
set(PROTOCOLS_DIR /usr/share/wayland-protocols)
set(GENERATED_PROTO_DIR ${CMAKE_BINARY_DIR}/generated/wayland)
file(MAKE_DIRECTORY ${GENERATED_PROTO_DIR})

# Helper function to generate Wayland protocol headers
function(generate_wayland_protocol PROTO_NAME PROTO_XML)
  set(PROTO_HEADER ${GENERATED_PROTO_DIR}/${PROTO_NAME}-client-protocol.h)
  set(PROTO_CODE ${GENERATED_PROTO_DIR}/${PROTO_NAME}-protocol.c)
  add_custom_command(
    OUTPUT ${PROTO_HEADER} ${PROTO_CODE}
    COMMAND ${WAYLAND_SCANNER} client-header ${PROTO_XML} ${PROTO_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${PROTO_XML} ${PROTO_CODE}
    DEPENDS ${PROTO_XML}
    COMMENT "Generating ${PROTO_NAME} protocol headers"
  )
  set(PROTO_SOURCES ${PROTO_HEADER} ${PROTO_CODE} PARENT_SCOPE)
endfunction()

# Gamma control protocol (in-tree, wlroots)
set(GAMMA_XML ${CMAKE_SOURCE_DIR}/protocols/wlr/wlr-gamma-control-unstable-v1.xml)
generate_wayland_protocol(wlr-gamma-control-unstable-v1 ${GAMMA_XML})

# XDG shell protocol (native UI windows)
set(XDG_SHELL_XML ${PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)
generate_wayland_protocol(xdg-shell ${XDG_SHELL_XML})

# XDG output protocol (system)
set(XDG_XML ${PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml)
generate_wayland_protocol(xdg-output-unstable-v1 ${XDG_XML})

# Virtual keyboard protocol (in-tree, wlroots)
set(VKB_XML ${CMAKE_SOURCE_DIR}/protocols/wlr/virtual-keyboard-unstable-v1.xml)
generate_wayland_protocol(virtual-keyboard-unstable-v1 ${VKB_XML})

# Virtual pointer protocol (in-tree, wlroots)
set(VPTR_XML ${CMAKE_SOURCE_DIR}/protocols/wlr/wlr-virtual-pointer-unstable-v1.xml)
generate_wayland_protocol(wlr-virtual-pointer-unstable-v1 ${VPTR_XML})

# Foreign toplevel management protocol (in-tree, wlroots)
set(FTL_XML ${CMAKE_SOURCE_DIR}/protocols/wlr/wlr-foreign-toplevel-management-unstable-v1.xml)
generate_wayland_protocol(wlr-foreign-toplevel-management-unstable-v1 ${FTL_XML})

# WLR data control protocol (in-tree, wlroots)
set(WDC_XML ${CMAKE_SOURCE_DIR}/protocols/wlr/wlr-data-control-unstable-v1.xml)
generate_wayland_protocol(wlr-data-control-unstable-v1 ${WDC_XML})

# ext-data-control protocol (system, staging standard)
set(EDC_XML ${PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml)
if(EXISTS ${EDC_XML})
  generate_wayland_protocol(ext-data-control-v1 ${EDC_XML})
  set(HAS_EXT_DATA_CONTROL TRUE)
else()
  set(HAS_EXT_DATA_CONTROL FALSE)
  message(STATUS "ext-data-control-v1 not found in system protocols, using wlr-data-control fallback")
endif()

# Create wayland protocols library
set(ALL_PROTO_SOURCES
  ${PROTO_SOURCES}
  ${GENERATED_PROTO_DIR}/xdg-shell-client-protocol.h
  ${GENERATED_PROTO_DIR}/xdg-shell-protocol.c
  ${GENERATED_PROTO_DIR}/wlr-gamma-control-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/wlr-gamma-control-unstable-v1-protocol.c
  ${GENERATED_PROTO_DIR}/xdg-output-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/xdg-output-unstable-v1-protocol.c
  ${GENERATED_PROTO_DIR}/virtual-keyboard-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/virtual-keyboard-unstable-v1-protocol.c
  ${GENERATED_PROTO_DIR}/wlr-virtual-pointer-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/wlr-virtual-pointer-unstable-v1-protocol.c
  ${GENERATED_PROTO_DIR}/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/wlr-foreign-toplevel-management-unstable-v1-protocol.c
  ${GENERATED_PROTO_DIR}/wlr-data-control-unstable-v1-client-protocol.h
  ${GENERATED_PROTO_DIR}/wlr-data-control-unstable-v1-protocol.c
)
if(HAS_EXT_DATA_CONTROL)
  list(APPEND ALL_PROTO_SOURCES
    ${GENERATED_PROTO_DIR}/ext-data-control-v1-client-protocol.h
    ${GENERATED_PROTO_DIR}/ext-data-control-v1-protocol.c
  )
endif()

add_library(wayland-protos STATIC ${ALL_PROTO_SOURCES})
target_include_directories(wayland-protos PUBLIC ${GENERATED_PROTO_DIR})
target_link_libraries(wayland-protos PUBLIC ${WAYLAND_LIBRARIES} ${XKBCOMMON_LIBRARIES})
target_include_directories(wayland-protos PUBLIC ${XKBCOMMON_INCLUDE_DIRS})
# Keep real object files in the archive (no ThinLTO bitcode), so the AOT
# native -shared link, which invokes the system linker (/usr/bin/ld) directly,
# can pull members like the wayland interface objects without an LTO plugin.
set_target_properties(wayland-protos PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
else()
set(WAYLAND_LIBRARIES "")
set(XKBCOMMON_LIBRARIES "")
set(XKBCOMMON_INCLUDE_DIRS "")
set(WAYLAND_FOUND FALSE)
set(HAS_EXT_DATA_CONTROL FALSE)
endif()
# wayland-protos target only exists on non-Windows; expose a link-safe reference.
if(WINDOWS)
    set(HAVEL_WAYLAND_PROTOS_TARGET "")
else()
    set(HAVEL_WAYLAND_PROTOS_TARGET "wayland-protos")
endif()

# Audio: PulseAudio removed; ALSA (optional Linux-only)
set(PULSEAUDIO_FOUND FALSE)
set(ALSA_FOUND FALSE)
set(ALSA_LIBRARIES "")
set(ALSA_INCLUDE_DIRS "")
if(LINUX)
    pkg_check_modules(ALSA QUIET alsa)
endif()
if(ALSA_FOUND)
    message(STATUS "ALSA:            ✓ ENABLED")
else()
    message(STATUS "ALSA:            ✗ SKIPPED")
endif()

# ncurses (Linux/Unix only - for terminal UI stubs)
set(NCURSES_LIB "")
if(NOT WINDOWS)
    find_library(NCURSES_LIB ncurses)
endif()
if(NCURSES_LIB)
    message(STATUS "ncurses:         ✓ FOUND")
else()
    message(STATUS "ncurses:         ✗ SKIPPED")
endif()

# ==============================================================================
# QT6 GUI FRAMEWORK (CONDITIONAL - Default)
# ==============================================================================
if(ENABLE_QT AND UI_BACKEND MATCHES "^(QT|AUTO)$")
    set(CMAKE_AUTOMOC ON)
    set(CMAKE_AUTORCC ON)
    set(CMAKE_AUTOUIC ON)

    # Charts is deliberately absent. Nothing links Qt6::Charts --
    # Qt Charts dependency removed; dead stubs cleaned up.
    # Asking for the component anyway made Qt6_FOUND false wherever
    # libqt6charts is not installed, which turned a missing, unused charting
    # library into a hard "Qt6 backend requested but Qt6 not found" configure
    # failure for the whole build.
    find_package(Qt6 COMPONENTS Core Widgets Gui Test QUIET)

    if(Qt6_FOUND)
        # Handle X11/Qt keyword conflicts in MOC
        set(CMAKE_AUTOMOC_MOC_OPTIONS
            "-DMOC_PARSING"
            "-DNone=0L"
            "-DTrue=1"
            "-DFalse=0"
            "-DStatus=int"
            "-DBool=int"
            "-DSuccess=0"
        )
        set(QT_BACKEND_AVAILABLE TRUE)
        message(STATUS "Qt6 backend:     ✓ AVAILABLE")
    else()
        set(QT_BACKEND_AVAILABLE FALSE)
        message(STATUS "Qt6 backend:     ✗ NOT FOUND")
        if(UI_BACKEND STREQUAL "QT")
            message(FATAL_ERROR "Qt6 backend requested but Qt6 not found")
        endif()
    endif()
else()
    set(QT_BACKEND_AVAILABLE FALSE)
endif()

# ==============================================================================
# TESTING FRAMEWORK (OPTIONAL)
# ==============================================================================
if(ENABLE_TESTS)
    find_package(GTest QUIET)
    if(GTest_FOUND)
        enable_testing()
        message(STATUS "✓ GTest found - tests will be built")
    else()
        message(STATUS "⚠ GTest not found - tests will be skipped")
        set(ENABLE_TESTS OFF)
    endif()
endif()

# ==============================================================================
# LLVM JIT COMPILATION (OPTIONAL)
# ==============================================================================
if(ENABLE_LLVM AND ENABLE_HAVEL_LANG)
    message(STATUS "Searching for LLVM...")
    find_package(LLVM REQUIRED CONFIG)

    if(LLVM_FOUND)
        message(STATUS "✓ LLVM ${LLVM_PACKAGE_VERSION} found")

        # Use llvm-config directly for library information - it handles all dependencies
        execute_process(
            COMMAND llvm-config --libdir
            OUTPUT_VARIABLE LLVM_LIBDIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )

        execute_process(
            COMMAND llvm-config --libs all
            OUTPUT_VARIABLE LLVM_LINKFLAGS
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )

        execute_process(
            COMMAND llvm-config --system-libs
            OUTPUT_VARIABLE LLVM_SYSTEM_LIBS
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )

        # Combine all libraries - this returns raw flags like "-lLLVMCore -lLLVMSupport ..."
        set(LLVM_LIBS "${LLVM_LINKFLAGS} ${LLVM_SYSTEM_LIBS}")
        string(STRIP "${LLVM_LIBS}" LLVM_LIBS)
        separate_arguments(LLVM_LIBS) # Convert space-separated string to CMake list
        string(JOIN " " HAVEL_LLVM_LINK_FLAGS ${LLVM_LIBS})

        # Add LLVM library search directory to linker search path
        if(LLVM_LIBDIR)
            link_directories(${LLVM_LIBDIR})
            message(STATUS "  LLVM lib directory: ${LLVM_LIBDIR}")
        endif()

        message(STATUS "  LLVM link flags: ${LLVM_LINKFLAGS}")


    else()
        message(FATAL_ERROR
            "LLVM not found but ENABLE_LLVM=ON. Install LLVM development packages:\n"
            "  Ubuntu/Debian: apt install llvm-dev libllvm-dev\n"
            "  Fedora/RHEL: dnf install llvm-devel\n"
            "  Arch: pacman -S llvm\n"
            "Or disable with -DENABLE_LLVM=OFF"
        )
    endif()
else()
    message(STATUS "LLVM JIT compilation disabled")
endif()

# ==============================================================================
# SOURCE FILE COLLECTION
# ==============================================================================
# ==============================================================================
# CORE sources (always required)
file(GLOB_RECURSE CORE_SOURCES
    "src/core/*.cpp"
    "src/core/io/*.cpp"
    "src/core/net/*.cpp"
    "src/core/process/*.cpp"
    "src/c/*.c"
 "src/c/*.cpp"
 "src/dl/*.cpp"
    "src/host/async/*.cpp"
    "src/host/audio/*.cpp"
    "src/host/brightness/*.cpp"
    "src/host/browser/*.cpp"
    "src/host/chunker/*.cpp"
    "src/host/filesystem/*.cpp"
    "src/host/hotkey/*.cpp"
    "src/host/io/*.cpp"
    "src/host/media/*.cpp"
    "src/host/mouse/*.cpp"
    "src/host/mode/*.cpp"
"src/host/network/*.cpp"
    "src/host/process/*.cpp"
    "src/host/image/*.cpp"
    "src/host/timer/*.cpp"
    "src/host/window/AltTabService.cpp"
    "src/host/window/WindowService.cpp"
    "src/utils/*.cpp"
    "src/utils/*.c"
    "src/media/*.cpp"
    "src/ai/ocr/*.cpp"
  )
# Exclude daemon/client from core library (they are separate executables)
list(FILTER CORE_SOURCES EXCLUDE REGEX ".*HavelDaemon.*\\.cpp")
list(FILTER CORE_SOURCES EXCLUDE REGEX ".*HavelClient.*\\.cpp")
 list(FILTER CORE_SOURCES EXCLUDE REGEX ".*HavelDaemonMain.*\\.cpp")
 # Non-Qt host sources (always built)
file(GLOB_RECURSE _HOST_CORE_SOURCES
  "src/host/app/*.cpp"
  "src/host/automation/AutomationService.cpp"
)
list(APPEND CORE_SOURCES ${_HOST_CORE_SOURCES})

# Non-Qt host files in Qt-dependency directories (always built)
list(APPEND CORE_SOURCES
"src/host/module/ModuleLoader.cpp"
"src/host/module/ModularHostBridges.hpp"
"src/host/module/BridgeSelection.cpp"
"src/host/module/BridgeSelection.hpp"
# ModularHostBridges.cpp split per-domain (bridges/):
"src/host/module/bridges/AppBridge.cpp"
"src/host/module/bridges/AudioBridge.cpp"
"src/host/module/bridges/AutomationBridge.cpp"
"src/host/module/bridges/BridgesInternal.hpp"
"src/host/module/bridges/BrightnessBridge.cpp"
"src/host/module/bridges/BrowserBridge.cpp"
"src/host/module/bridges/ConfigBridge.cpp"
"src/host/module/bridges/DisplayBridge.cpp"
"src/host/module/bridges/EventBridge.cpp"
"src/host/module/bridges/IOBridge.cpp"
"src/host/module/bridges/InputBridge.cpp"
"src/host/module/bridges/MediaBridge.cpp"
"src/host/module/bridges/ModeBridge.cpp"
"src/host/module/bridges/NetworkBridge.cpp"
"src/host/module/bridges/SystemBridge.cpp"
"src/host/module/bridges/TimerBridge.cpp"
"src/host/module/bridges/ToolsBridge.cpp"
# Native event sources (platform boundary): inotify file watching + X11
# window events publish into the EventRuntime; the VM pump dispatches.
"src/host/platform/FileWatcher.cpp"
"src/host/platform/WindowEventSource.cpp"
"src/host/module/bridges/UIBridge.cpp"
"src/host/ui/GtkBackend.cpp"
"src/host/ui/ImGuiBackend.cpp"
"src/host/ui/UIBackendFactory.cpp"
"src/host/ui/UIManager.cpp"
"src/host/window/WindowService.cpp"
"src/Havel.cpp"
 "src/c/Config.c"
"src/modules/HostModules.cpp"
# Qt-free pixel service surface: the IPixelAutomation interface's value-type
# methods, plus the registration slot the Qt side fills with the concrete
# (havel_gui) implementation. Neither may name the Qt-using service class.
"src/host/automation/IPixelAutomation.cpp"
"src/host/automation/PixelAutomationFactory.cpp"
# Qt-free toolkit bridge installer: loads the havel_toolkit plugin at runtime
# and installs the clipboard/gui.notify pipeline functions. Replaces the
# QtBridge.cpp installer that havel_gui used to provide to the executable.
"src/host/module/bridges/ToolkitBridge.cpp"
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ENABLE_HEADLESS)
  list(APPEND CORE_SOURCES
    "src/host/ui/NativeBackend.cpp"
    "src/host/ui/WaylandClient.cpp")
  add_compile_definitions(HAVE_NATIVE_UI_BACKEND)
endif()

# ScreenshotService/AltTabService: NOT Qt-dependent despite their old
# placement (ScreenshotService.cpp includes only OpenCV + cstring;
# AltTabService.cpp only <memory>). Both are referenced unconditionally by
# core TUs (UIBridge, UIManager, HostModules), so they must build always --
# a Qt-UI-less configure (build.sh's headless modes) failed to link with
# undefined references to ScreenshotService otherwise. AltTabService.cpp is
# already in the unconditional glob above.
list(APPEND CORE_SOURCES "src/host/screenshot/ScreenshotService.cpp")

# Clipboard sources (always built, no Qt dependency)
set(_CLIPBOARD_CORE_SOURCES
  "src/host/clipboard/Clipboard.cpp"
  "src/host/clipboard/ClipboardBackendFactory.cpp"
  "src/host/clipboard/ClipboardInfo.cpp"
  "src/host/clipboard/ClipboardService.cpp"
  "src/host/clipboard/HistoryClipboard.cpp"
  "src/host/clipboard/MonitoringClipboard.cpp"
)
list(APPEND CORE_SOURCES ${_CLIPBOARD_CORE_SOURCES})

# Input backend adapters - re-enabled after API fixes

# GUI sources - only build when Qt UI backend is enabled
# (all gui/* files unconditionally include qt.hpp)
if(ENABLE_QT_UI_BACKEND AND QT_BACKEND_AVAILABLE)
  file(GLOB_RECURSE GUI_SOURCES "src/extensions/gui/*/*.cpp")
  # Qt half of UIBridge. Lives outside src/extensions/gui so the bridge tree
  # stays together, but compiled into havel_gui (optional) — never into
  # havel_core / havel_lang_core, which must stay Qt-free.
  list(APPEND GUI_SOURCES
      ${CMAKE_SOURCE_DIR}/src/host/module/bridges/qt/QtBridge.cpp
      # The Qt UI backend and its UIService glue. UIManager used to construct
      # these inline, which is what put Qt symbols in libhavel_core.a; it now
      # goes through the registry in src/host/ui/UIBackendFactory.hpp.
      ${CMAKE_SOURCE_DIR}/src/host/ui/QtBackend.cpp
      ${CMAKE_SOURCE_DIR}/src/host/ui/UIService.cpp
      # Pixel automation service (the whole TU is inside HAVE_QT_EXTENSION),
      # and the Qt half of screen capture, which answers the provider slot in
      # src/core/automation/ScreenCapture.hpp.
      ${CMAKE_SOURCE_DIR}/src/host/automation/PixelAutomationService.cpp
      ${CMAKE_SOURCE_DIR}/src/extensions/qt/QtScreenCapture.cpp
  )
else()
  set(GUI_SOURCES "")
endif()

# Note: gui extensions are independent GUI modules, each with its own __init__.py
# for Python import support. Common utilities are in src/extensions/gui/common/

# Havel language sources (conditional)
set(HAVEL_LANG_SOURCES "")
if(ENABLE_HAVEL_LANG)
    file(GLOB_RECURSE HAVEL_LANG_SOURCES "src/havel-lang/*.cpp")
    # Exclude LSP sources (they have their own target)
    # Exclude C API sources (not implemented)
    list(REMOVE_ITEM HAVEL_LANG_SOURCES
        ${CMAKE_SOURCE_DIR}/src/havel-lang/lsp/main.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/lsp/LanguageServer.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/tools/BytecodeSmokeMain.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/runtime/HostBridgeNew.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/Compiler.cpp
    )

    # C API host side: the extension registry behind api_register_function
    # (HavelCAPI.h). Excluded for a long time as "not implemented" while its
    # api_register_function stored into a function-local static with no
    # reader — the C-ABI extensions (qt.*, gtk.*, ...) were registered into
    # a black hole and the namespaces went dark. Now compiled in and
    # drained by Modules::install (takeRegisteredExtensionFunctions).
    # HavelValue.cpp lives outside src/havel-lang, so the glob misses it and
    # it has to be appended; HavelAPI.cpp is already globbed (see the
    # compiler/module pattern in the runtime/compiler partition below).
    # HavelValue.cpp carries no global state (refcounted calloc values), so
    # this copy coexists with the havel_extension_runtime copy the toolkit
    # plugins link.
    list(APPEND HAVEL_LANG_SOURCES
        ${CMAKE_SOURCE_DIR}/src/extensions/HavelValue.cpp
    )

# Exclude stdlib modules when building as plugins — they become havel_mod_*.so
# Exception: HotkeyModule stays in main binary (host bridges use its C++ class directly)
# Exception: StringModule is called from VMHostFunctions — must stay in static lib
if(ENABLE_MODULE_PLUGINS)
file(GLOB_RECURSE _STDLIB_MODULE_SOURCES "src/havel-lang/stdlib/*Module.cpp")
  list(REMOVE_ITEM _STDLIB_MODULE_SOURCES
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/HotkeyModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/StringModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/FsModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/StateModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/FormatModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/MathModule.cpp"
      "${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/BytecodeBuilderModule.cpp"
  )
list(REMOVE_ITEM HAVEL_LANG_SOURCES ${_STDLIB_MODULE_SOURCES})
endif()

# Exclude BytecodeOrcJIT if LLVM is not enabled (it requires LLVM libraries)
    if(NOT ENABLE_LLVM)
        # LLVM-dependent TUs: the ORC JIT monolith plus its decomposed
        # IR-lowering slice - they require LLVM headers and libraries.
        # JitRuntimeBridges.cpp is LLVM-free (RuntimeABI bridges over the
        # VM) and must stay in the build when Cranelift is enabled: the
        # CraneliftBackend adapter registers exactly those havel_vm_*
        # symbols with the Rust staticlib.
        list(REMOVE_ITEM HAVEL_LANG_SOURCES
            ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/BytecodeOrcJIT.cpp
            ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/BytecodeOrcJitLowering.cpp
        )
        if(NOT ENABLE_CRANELIFT)
            list(REMOVE_ITEM HAVEL_LANG_SOURCES
                ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/JitRuntimeBridges.cpp
            )
        endif()
    endif()

    # Exclude WaylandModule (Wayland support removed, not used)
    list(REMOVE_ITEM HAVEL_LANG_SOURCES
        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/WaylandModule.cpp
    )
    list(FILTER HAVEL_LANG_SOURCES EXCLUDE REGEX ".*/WaylandModule\\.cpp$")

    # -----------------------------------------------------------------------
    # Apply LLVM include fixes to BytecodeOrcJIT.cpp globally
    # This prevents LLVM 23's bare `namespace __detail` from polluting std::__detail
    # The fix applies to all targets that include HAVEL_LANG_SOURCES
    # -----------------------------------------------------------------------
    if(ENABLE_LLVM)
        set(JIT_SRC
            "${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/BytecodeOrcJIT.cpp"
            "${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/JitRuntimeBridges.cpp"
            "${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/BytecodeOrcJitLowering.cpp")
        set(LAUNCHER_SRC "${CMAKE_SOURCE_DIR}/src/core/init/HavelLauncher.cpp")
        # Convert list of include dirs to properly formatted -I flags
        # LLVM_INCLUDE_DIRS is a semicolon-separated list, so we need to prefix each with -I
        string(REGEX REPLACE ";" " -I" LLVM_INCLUDE_FLAGS "-I${LLVM_INCLUDE_DIRS}")
        set_source_files_properties(${JIT_SRC} ${LAUNCHER_SRC} PROPERTIES
            COMPILE_FLAGS "${LLVM_INCLUDE_FLAGS}"
        )
    endif()

    # -----------------------------------------------------------------------
    # Generate the canonical module-global name header from the actual
    # setGlobal("name") declarations in source. This is the Rust-like source
    # of truth for strict-mode resolution: the compiler's known-globals list
    # is DERIVED from the declarations it validates against, so a runtime
    # setGlobal("x") can never silently go unknown to --build/--full-aot.
    # The generated header is checked in; the custom command below regenerates
    # it whenever any scanned source changes, and the checked-in copy is what
    # compilation uses when Python is unavailable (e.g. a readonly checkout),
    # keeping stale-copy risk covered by the module-globals-drift-guard test.
    # -----------------------------------------------------------------------
    set(MODULE_GLOB_GEN_SCRIPT
        "${CMAKE_SOURCE_DIR}/scripts/gen_module_globals.py")
    set(MODULE_GLOB_OUTPUT
        "${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/core/ModuleGlobals.generated.hpp")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        file(GLOB_RECURSE MODULE_GLOB_DEP_SOURCES
            "${CMAKE_SOURCE_DIR}/src/*.cpp")
        add_custom_command(
            OUTPUT ${MODULE_GLOB_OUTPUT}
            COMMAND ${Python3_EXECUTABLE} ${MODULE_GLOB_GEN_SCRIPT}
                    ${CMAKE_SOURCE_DIR}/src ${MODULE_GLOB_OUTPUT}
            DEPENDS ${MODULE_GLOB_DEP_SOURCES} ${MODULE_GLOB_GEN_SCRIPT}
            COMMENT "Generating ModuleGlobals.generated.hpp from setGlobal() declarations"
            VERBATIM
        )
        add_custom_target(gen_module_globals DEPENDS ${MODULE_GLOB_OUTPUT})
    else()
        # No Python3: rely on the checked-in generated header. The drift-guard
        # test is skipped when Python is absent (see test registration below).
        message(STATUS "Python3 not found: ModuleGlobals.generated.hpp will not be regenerated")
    endif()

    # -----------------------------------------------------------------------
    # kHostFunctionNames — same Rust-like guarantee for host FUNCTION names:
    # the canonical list is DERIVED from the actual registration sites
    # (registerHostFunction / host_functions[] / registerFunction), so the
    # strict-mode resolver in HavelLauncher::runBuild (no VM instance there)
    # can never falsely reject a registered name. Previously a hand-maintained
    # literal missed the entire bridge surface (deleteFile/click/etc. were
    # rejected by --build --strict). The generated header is checked in; the
    # custom command regenerates it whenever any scanned source changes, and
    # staleness is caught by the havel-launcher globals drift guard.
    # -----------------------------------------------------------------------
    set(HOSTFN_GEN_SCRIPT
        "${CMAKE_SOURCE_DIR}/scripts/gen_host_function_names.py")
    set(HOSTFN_OUTPUT
        "${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/core/HostFunctionNames.generated.hpp")
    if(Python3_Interpreter_FOUND)
        file(GLOB_RECURSE HOSTFN_DEP_SOURCES
            "${CMAKE_SOURCE_DIR}/src/*.cpp")
        add_custom_command(
            OUTPUT ${HOSTFN_OUTPUT}
            COMMAND ${Python3_EXECUTABLE} ${HOSTFN_GEN_SCRIPT}
                    ${CMAKE_SOURCE_DIR}/src ${HOSTFN_OUTPUT}
            DEPENDS ${HOSTFN_DEP_SOURCES} ${HOSTFN_GEN_SCRIPT}
            COMMENT "Generating HostFunctionNames.generated.hpp from host-function registrations"
            VERBATIM
        )
        add_custom_target(gen_host_function_names DEPENDS ${HOSTFN_OUTPUT})
    else()
        message(STATUS "Python3 not found: HostFunctionNames.generated.hpp will not be regenerated")
    endif()
endif()

# Host modules (language bindings to system managers)
file(GLOB_RECURSE HOST_MODULES_SOURCES "src/modules/*.cpp")
list(FILTER HOST_MODULES_SOURCES EXCLUDE REGEX ".*clipboardmgr.*")
# Remove Qt-dependent modules when in-process Qt UI backend is disabled
if(NOT ENABLE_QT_UI_BACKEND OR NOT QT_BACKEND_AVAILABLE)
  file(GLOB_RECURSE _QT_MODULES
    # "src/modules/clipboardmgr/*.cpp"
    "src/modules/screenshot/*.cpp"
    "src/modules/clipboard/*.cpp"
    "src/modules/automation/PixelModule.cpp"
  )
  list(REMOVE_ITEM HOST_MODULES_SOURCES ${_QT_MODULES})
  # Every remaining Qt-only module lives in a directory suffixed _gui
  # (alt_tab_gui, file_automator_gui, map_manager_gui, screenshot_gui,
  # system_monitor_gui, text_chunker_gui). Matched by convention instead of
  # enumerated: a hand-kept list of paths drifts the moment someone adds a
  # GUI module, and the failure mode is compiling Qt sources with no Qt on
  # the include path, which is exactly what happens on a Windows build.
  list(FILTER HOST_MODULES_SOURCES EXCLUDE REGEX "src/modules/.*_gui/")
endif()

# Explicitly add new modules (GLOB might not catch new files)

list(APPEND HOST_MODULES_SOURCES "src/modules/mouse/MouseModule.cpp")

# Test sources (conditional)
set(TEST_SOURCES "")
if(ENABLE_TESTS)
    file(GLOB_RECURSE TEST_SOURCES "src/tests/*.cpp" "tests/*_test.cpp" "tests/phase2_integration_test.cpp")
    # The cranelift prototype driver is registered separately (needs the
    # Rust staticlib; only built when ENABLE_CRANELIFT is on). hpp_proto_test
    # is registered separately too: it links the runtime libs (which carry
    # the HAVEL_VERSION_STRING/UI_BACKEND definitions) instead of compiling
    # the full app sources, which the test loop cannot provide definitions
    # for.
    # Match on filename, not full path: file(GLOB_RECURSE) with a relative
    # pattern yields source-relative paths, which never string-equal the
    # ${CMAKE_SOURCE_DIR}-prefixed entries below, silently keeping them in
    # the list (and the explicit registrations then collide as CMP0002
    # duplicate targets).
    list(FILTER TEST_SOURCES EXCLUDE REGEX
        "/(cranelift_proto_driver|hpp_proto_test|window_manager_detector_test)\\.cpp$")
endif()




# ==============================================================================
# PCRE2 (regular expressions - required)
pkg_check_modules(PCRE2_8 QUIET libpcre2-8)
pkg_check_modules(PCRE2_16 QUIET libpcre2-16)
if(NOT PCRE2_8_FOUND OR NOT PCRE2_16_FOUND)
    message(STATUS "PCRE2 not found via pkg-config - trying system find_path...")
    find_path(PCRE2_INCLUDE_DIR pcre2.h)
    find_library(PCRE2_8_LIB pcre2-8)
    find_library(PCRE2_16_LIB pcre2-16)
    if(PCRE2_8_LIB AND PCRE2_16_LIB AND PCRE2_INCLUDE_DIR)
        set(PCRE2_8_FOUND TRUE)
        set(PCRE2_16_FOUND TRUE)
        set(PCRE2_8_LIBRARIES ${PCRE2_8_LIB})
        set(PCRE2_16_LIBRARIES ${PCRE2_16_LIB})
        set(PCRE2_8_INCLUDE_DIRS ${PCRE2_INCLUDE_DIR})
        set(PCRE2_16_INCLUDE_DIRS ${PCRE2_INCLUDE_DIR})
    endif()
endif()
# Windows fallback: fetch PCRE2 from source if no system package is available.
if((NOT PCRE2_8_FOUND OR NOT PCRE2_16_FOUND) AND WINDOWS)
    include(FetchContent)
    FetchContent_Declare(pcre2
        GIT_REPOSITORY https://github.com/PCRE2Project/pcre2.git
        GIT_TAG pcre2-10.44
    )
    set(PCRE2_BUILD_PCRE2_8 ON CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2_16 ON CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2_32 OFF CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_LIBZ OFF CACHE BOOL "" FORCE)
    set(PCRE2_SUPPORT_LIBBZ2 OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(pcre2)
    if(TARGET pcre2-8)
        set(PCRE2_8_FOUND TRUE)
        set(PCRE2_8_LIBRARIES pcre2-8)
        set(PCRE2_8_INCLUDE_DIRS ${pcre2_SOURCE_DIR}/src ${pcre2_BINARY_DIR})
    endif()
    if(TARGET pcre2-16)
        set(PCRE2_16_FOUND TRUE)
        set(PCRE2_16_LIBRARIES pcre2-16)
        set(PCRE2_16_INCLUDE_DIRS ${pcre2_SOURCE_DIR}/src ${pcre2_BINARY_DIR})
    endif()
endif()
if(NOT PCRE2_8_FOUND OR NOT PCRE2_16_FOUND)
    message(FATAL_ERROR
        "PCRE2 libraries (libpcre2-8, libpcre2-16) not found. Install them:\n"
        "  MSYS2/MinGW: pacman -S mingw-w64-x86_64-pcre2\n"
        "  Ubuntu/Debian: apt install libpcre2-dev\n"
        "  Fedora/RHEL: dnf install pcre2-devel\n"
        "  Arch: pacman -S pcre2"
    )
endif()

# Minizip for ZIP functionality (optional)
pkg_check_modules(MINIZIP QUIET minizip)
if(MINIZIP_FOUND)
    message(STATUS "Minizip:         ✓ FOUND")
else()
    message(STATUS "Minizip:         ✗ NOT FOUND (zip module stubbed)")
    set(MINIZIP_LIBRARIES "")
    set(MINIZIP_INCLUDE_DIRS "")
    # The fallback libzip is optional. Linking -lzip unconditionally breaks
    # hosts that have neither minizip nor libzip even though no source uses
    # zip symbols when the module is stubbed.
    find_library(ZIP_LIBRARY NAMES zip)
    if(ZIP_LIBRARY)
        message(STATUS "libzip:          ✓ FOUND (${ZIP_LIBRARY})")
    else()
        message(STATUS "libzip:          ✗ NOT FOUND (not linked)")
    endif()
endif()

# OCR libraries (optional)
pkg_check_modules(TESSERACT QUIET tesseract)
pkg_check_modules(LEPTONICA QUIET lept)

# OpenCV with workaround for FFmpeg symbol version mismatch (optional)
# Some systems have libavfilter/libavutil version conflicts
# We ignore unresolved symbols in OpenCV's FFmpeg dependencies since we don't use video
find_package(OpenCV COMPONENTS core imgproc imgcodecs QUIET)

if(OpenCV_FOUND)
    set(OPENCV_ESSENTIAL_LIBS
        opencv_core
        opencv_imgproc
        opencv_imgcodecs
    )

    if(OpenCV_LIBS MATCHES "avfilter")
        message(STATUS "OpenCV found with FFmpeg - applying linker workaround for libavutil symbols")
        set(OPENCV_FFMPEG_WORKAROUND "-Wl,--unresolved-symbols=ignore-in-shared-libs")
    endif()
    message(STATUS "OpenCV:          ✓ FOUND")
else()
    message(STATUS "OpenCV:          ✗ NOT FOUND (image module will be stubbed)")
    set(OPENCV_ESSENTIAL_LIBS "")
    set(OPENCV_FFMPEG_WORKAROUND "")
endif()

if(TESSERACT_FOUND)
    message(STATUS "Tesseract:       ✓ FOUND (OCR available)")
else()
    message(STATUS "Tesseract:       ✗ NOT FOUND (OCR stubbed)")
endif()
if(LEPTONICA_FOUND)
    message(STATUS "Leptonica:       ✓ FOUND")
else()
    message(STATUS "Leptonica:       ✗ NOT FOUND")
endif()

# ============================================================================
# Serialization formats for the state/config modules (optional)
#
# TOML is the default format for persisted state, so toml++ is the preferred
# dependency. Both are OPTIONAL: without them the state/config modules still
# work in JSON and INI (INI is parsed natively), and a script that asks for a
# format that is not compiled in gets an explicit error naming the format -
# never a silent fallback to a different file format.
# ============================================================================
find_path(TOMLPLUSPLUS_INCLUDE_DIR NAMES toml++/toml.hpp)
if(TOMLPLUSPLUS_INCLUDE_DIR)
    set(HAVEL_WITH_TOML ON)
    message(STATUS "toml++:          ✓ FOUND (${TOMLPLUSPLUS_INCLUDE_DIR})")
else()
    set(HAVEL_WITH_TOML OFF)
    message(STATUS "toml++:          ✗ NOT FOUND (TOML states will error)")
endif()

find_package(yaml-cpp QUIET)
if(yaml-cpp_FOUND)
    set(HAVEL_WITH_YAML ON)
    message(STATUS "yaml-cpp:        ✓ FOUND")
else()
    set(HAVEL_WITH_YAML OFF)
    message(STATUS "yaml-cpp:        ✗ NOT FOUND (YAML states will error)")
endif()

# The state/format modules are compiled both into the core library and into
# their .so plugin (ENABLE_MODULE_PLUGINS), so the format macros and toml++'s
# include dir are global: a plugin that lacks HAVEL_WITH_TOML would offer only
# JSON/INI while the core offers all four, and a script could not tell which
# binary it ran in.
if(HAVEL_WITH_TOML)
    add_compile_definitions(HAVEL_WITH_TOML)
    include_directories(SYSTEM ${TOMLPLUSPLUS_INCLUDE_DIR})
endif()
if(HAVEL_WITH_YAML)
    add_compile_definitions(HAVEL_WITH_YAML)
endif()

# ==============================================================================
# UI BACKEND LIBRARIES (DYNAMIC - Qt linked to main for core, extensions for additional UI)
# ==============================================================================
set(UI_BACKEND_DEFS "")
set(UI_BACKEND_INCLUDES "")

if(UI_BACKEND STREQUAL "QT" AND QT_BACKEND_AVAILABLE AND ENABLE_QT_UI_BACKEND)
    # Qt6 include directories: derive from the imported targets so this works
    # on every distro layout (/usr/include/qt6 on Arch, multiarch paths on
    # Debian/Fedora). Needed by targets that use Qt headers without linking
    # the Qt6::* targets (e.g. havel_gui).
    set(_QT6_TARGET_INCLUDES "")
    foreach(_qtcomp Core Widgets Gui)
        get_target_property(_qt_inc Qt6::${_qtcomp} INTERFACE_INCLUDE_DIRECTORIES)
        if(_qt_inc)
            list(APPEND _QT6_TARGET_INCLUDES ${_qt_inc})
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _QT6_TARGET_INCLUDES)
    list(APPEND UI_BACKEND_INCLUDES ${_QT6_TARGET_INCLUDES})
    list(APPEND BACKEND_LIBS Qt6::Core Qt6::Widgets Qt6::Gui)
    list(APPEND UI_BACKEND_DEFS HAVE_QT_EXTENSION)
    message(STATUS "Qt6:             ✓ Linked to main + dynamic extension available")
elseif(UI_BACKEND STREQUAL "GTK" AND GTK_BACKEND_AVAILABLE)
    list(APPEND UI_BACKEND_LIBS ${GTK4_LIBRARIES})
    list(APPEND UI_BACKEND_INCLUDES ${GTK4_INCLUDE_DIRS})
    list(APPEND UI_BACKEND_DEFS HAVE_GTK_BACKEND)
elseif(UI_BACKEND STREQUAL "IMGUI" AND IMGUI_BACKEND_AVAILABLE)
    list(APPEND UI_BACKEND_LIBS ${GLFW3_LIBRARIES} OpenGL::GL)
    list(APPEND UI_BACKEND_INCLUDES ${GLFW3_INCLUDE_DIRS} ${IMGUI_INCLUDE_DIR})
    list(APPEND UI_BACKEND_DEFS HAVE_IMGUI_BACKEND)
endif()

# ==============================================================================
# GTK4 BACKEND (OPTIONAL)
# ==============================================================================
if(ENABLE_GTK OR UI_BACKEND STREQUAL "GTK")
    pkg_check_modules(GTK4 gtk4)
    if(GTK4_FOUND)
        set(GTK_BACKEND_AVAILABLE TRUE)
        set(ENABLE_QT OFF)  # Disable Qt when GTK is selected
        set(UI_BACKEND "GTK")
        message(STATUS "GTK4 backend:    ✓ ENABLED")
        # Also check for cairo (required for canvas API)
        pkg_check_modules(CAIRO cairo)
        if(CAIRO_FOUND)
            list(APPEND GTK4_INCLUDE_DIRS ${CAIRO_INCLUDE_DIRS})
        endif()
    else()
        set(GTK_BACKEND_AVAILABLE FALSE)
        message(STATUS "GTK4 backend:    ✗ NOT FOUND (gtk4-dev not installed)")
        if(UI_BACKEND STREQUAL "GTK")
            message(FATAL_ERROR "GTK backend requested but GTK4 not found")
        endif()
    endif()
else()
    set(GTK_BACKEND_AVAILABLE FALSE)
# Check for GTK4 dev libs even when not selected as primary backend,
# so toolkit plugin .so can still be built for dynamic loading.
pkg_check_modules(GTK4_TOOLKIT gtk4)
set(GTK4_TOOLKIT_AVAILABLE ${GTK4_TOOLKIT_FOUND})
if(GTK4_TOOLKIT_AVAILABLE)
pkg_check_modules(CAIRO_TOOLKIT cairo)
if(CAIRO_TOOLKIT_FOUND)
list(APPEND GTK4_TOOLKIT_INCLUDE_DIRS ${CAIRO_TOOLKIT_INCLUDE_DIRS})
endif()
endif()
endif()

# ==============================================================================
# IMGUI BACKEND (OPTIONAL)
# ==============================================================================
if(ENABLE_IMGUI OR UI_BACKEND STREQUAL "IMGUI")
    pkg_check_modules(GLFW3 glfw3)
    find_package(OpenGL)

    # Find ImGui (typically bundled or system-installed)
    find_path(IMGUI_INCLUDE_DIR imgui.h
        PATHS
            /usr/include/imgui
            /usr/local/include/imgui
            ${CMAKE_SOURCE_DIR}/third_party/imgui
            ${CMAKE_SOURCE_DIR}/vendor/imgui
    )

    if(GLFW3_FOUND AND OpenGL_FOUND AND IMGUI_INCLUDE_DIR)
        set(IMGUI_BACKEND_AVAILABLE TRUE)
        set(ENABLE_QT OFF)  # Disable Qt when ImGui is selected
        set(UI_BACKEND "IMGUI")
        message(STATUS "ImGui backend:   ✓ ENABLED")
        message(STATUS "  GLFW3:         ${GLFW3_VERSION}")
        message(STATUS "  OpenGL:        ${OPENGL_VERSION}")
    else()
        set(IMGUI_BACKEND_AVAILABLE FALSE)
        message(STATUS "ImGui backend:   ✗ NOT FOUND")
        if(NOT GLFW3_FOUND)
            message(STATUS "  Missing:       glfw3-dev")
        endif()
        if(NOT OpenGL_FOUND)
            message(STATUS "  Missing:       OpenGL development libraries")
        endif()
        if(NOT IMGUI_INCLUDE_DIR)
            message(STATUS "  Missing:       Dear ImGui headers")
        endif()
        if(UI_BACKEND STREQUAL "IMGUI")
            message(FATAL_ERROR "ImGui backend requested but dependencies not found")
        endif()
    endif()
else()
    set(IMGUI_BACKEND_AVAILABLE FALSE)
endif()

# Auto-select backend if not specified
if(ENABLE_HEADLESS)
  set(UI_BACKEND "HEADLESS")
  set(ENABLE_QT OFF)
  set(ENABLE_QT_UI_BACKEND OFF)
  message(STATUS "UI backend: HEADLESS (no GUI)")
elseif(UI_BACKEND STREQUAL "AUTO")
  if(QT_BACKEND_AVAILABLE)
    set(UI_BACKEND "QT")
  elseif(GTK_BACKEND_AVAILABLE)
    set(UI_BACKEND "GTK")
  elseif(IMGUI_BACKEND_AVAILABLE)
    set(UI_BACKEND "IMGUI")
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(UI_BACKEND "NATIVE")
  else()
    set(UI_BACKEND "HEADLESS")
    set(ENABLE_QT OFF)
    set(ENABLE_QT_UI_BACKEND OFF)
    message(WARNING "No UI backend available - falling back to HEADLESS mode")
  endif()
  if(NOT UI_BACKEND STREQUAL "HEADLESS")
    message(STATUS "Auto-selected UI backend: ${UI_BACKEND}")
  endif()
endif()

set(COMMON_LIBS
# System libraries
${PCRE2_8_LIBRARIES}
${PCRE2_16_LIBRARIES}
)
# Conditionally append Linux/X11-only libs.
# Use find_library() results (never hardcoded /usr/lib/*.so paths) so that
# multiarch systems (Debian: /usr/lib/<triplet>, Fedora) resolve correctly.
if(LINUX)
    find_library(XI_LIB Xi QUIET)
    find_library(XTST_LIB Xtst QUIET)
    find_library(XRANDR_LIB2 Xrandr QUIET)
    find_library(XINERAMA_LIB2 Xinerama QUIET)
    find_library(XCOMPOSITE_LIB Xcomposite QUIET)
    find_library(XDAMAGE_LIB Xdamage QUIET)
    find_library(XKBCOMMON_LIB xkbcommon QUIET)
    set(_HAVEL_X11_LIBS ${X11_LIBRARIES})
    foreach(_xlib XI_LIB XTST_LIB XRANDR_LIB2 XINERAMA_LIB2 XCOMPOSITE_LIB XDAMAGE_LIB XKBCOMMON_LIB)
        if(${_xlib})
            list(APPEND _HAVEL_X11_LIBS ${${_xlib}})
        endif()
    endforeach()
    find_library(XFIXES_LIB Xfixes QUIET)
    if(XFIXES_LIB)
        list(APPEND _HAVEL_X11_LIBS ${XFIXES_LIB})
    endif()
    list(APPEND COMMON_LIBS ${_HAVEL_X11_LIBS})
else()
    set(_HAVEL_X11_LIBS "")
endif()
list(APPEND COMMON_LIBS
    OpenGL::GL
    ${WAYLAND_LIBRARIES}
    ${FREETYPE_LIBRARIES}
    ${DBUS_LIBRARIES}
    ${ALSA_LIBRARIES}
    Threads::Threads
)
if(NCURSES_LIB)
    list(APPEND COMMON_LIBS ${NCURSES_LIB})
endif()
# OCR libraries (only linked if found, see image_extension/ocr_extension targets)
list(APPEND COMMON_LIBS
$<$<BOOL:${TESSERACT_FOUND}>:${TESSERACT_LIBRARIES}>
$<$<BOOL:${LEPTONICA_FOUND}>:${LEPTONICA_LIBRARIES}>
$<$<BOOL:${OpenCV_FOUND}>:${OPENCV_ESSENTIAL_LIBS}>
    # Optional Readline
    ${READLINE_LIB}
)
# Platform-specific base libs
if(WINDOWS)
    list(APPEND COMMON_LIBS
        ws2_32 wsock32 crypt32 bcrypt user32 gdi32 advapi32 shell32 ole32
    )
    # OpenSSL on Windows: try system-installed first, otherwise stub network
    find_package(OpenSSL QUIET)
    if(OpenSSL_FOUND)
        list(APPEND COMMON_LIBS OpenSSL::SSL OpenSSL::Crypto)
    endif()
else()
    list(APPEND COMMON_LIBS dl crypto ssl pthread m)
endif()
list(APPEND COMMON_LIBS
    fmt::fmt
    ${CURL_LIBRARIES}
    # ZIP libraries (use minizip if available, otherwise fall back to generic zip on non-Windows)
    $<$<BOOL:${MINIZIP_FOUND}>:${MINIZIP_LIBRARIES}>
    # Note: Qt6 is loaded dynamically as an extension, not linked here
)
if(NOT WINDOWS AND NOT MINIZIP_FOUND AND ZIP_LIBRARY)
    list(APPEND COMMON_LIBS ${ZIP_LIBRARY})
endif()

# Append backend libs to common libs
list(APPEND COMMON_LIBS ${BACKEND_LIBS})

# Serialization formats for the state/config modules (optional).
# toml++ is header-only (TOML_HEADER_ONLY is not needed for the v3 API),
# yaml-cpp needs linking.
if(HAVEL_WITH_YAML)
    list(APPEND COMMON_LIBS yaml-cpp)
endif()

# Qt-free view of COMMON_LIBS. The executable, havel_core's link interface and
# the language archives (havel_runtime, havel_compiler, havel_lang_core) must
# not link Qt at all: Qt enters those processes at runtime through the toolkit
# plugin (UIManager::ensureQtToolkit), so a Qt version skew degrades to a log
# line instead of an unbootable binary. Targets that still need Qt at link
# time (tests, tools that link havel_gui) use COMMON_LIBS unchanged. In
# non-Qt builds the removal is a no-op; GTK/ImGui backend libs stay because
# those backends are compiled into havel_core.
set(_HAVEL_NON_QT_COMMON_LIBS ${COMMON_LIBS})
list(REMOVE_ITEM _HAVEL_NON_QT_COMMON_LIBS Qt6::Core Qt6::Widgets Qt6::Gui)

# ==============================================================================
# NATIVE EXTENSIONS (MODULE libraries loaded via dlopen)
# ==============================================================================

# Extension runtime library (shared by all extensions)
add_library(havel_extension_runtime STATIC
    src/extensions/HavelValue.cpp
)
target_include_directories(havel_extension_runtime PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/extensions
)
set_target_properties(havel_extension_runtime PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(havel_extension_runtime PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(havel_extension_runtime PRIVATE ${HAVEL_NO_LTO_FLAG})

# Image extension (OpenCV-based)
if(OpenCV_FOUND)
add_library(image_extension MODULE src/extensions/image/image_extension.cpp)
target_include_directories(image_extension PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/extensions
    ${OpenCV_INCLUDE_DIRS}
)
target_link_libraries(image_extension PRIVATE
    havel_extension_runtime
    ${OPENCV_ESSENTIAL_LIBS}
)
set_target_properties(image_extension PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(image_extension PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(image_extension PRIVATE ${HAVEL_NO_LTO_FLAG})
target_compile_definitions(image_extension PRIVATE HAVE_OPENCV)
endif()

# Gamma ramp extension for brightness module
add_library(gamma_ramp MODULE ${CMAKE_SOURCE_DIR}/src/core/brightness/gamma_ramp.c)
target_include_directories(gamma_ramp PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(gamma_ramp PRIVATE havel_extension_runtime ${HAVEL_MATH_LIBS})
set_target_properties(gamma_ramp PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
target_compile_options(gamma_ramp PRIVATE ${HAVEL_NO_LTO_FLAG} -O3)
target_link_options(gamma_ramp PRIVATE ${HAVEL_NO_LTO_FLAG})

# Gamma ramp extension for brightness module.
# Installed into the system library directory: modules/app/brightness.hv
# dlopen()s it via the plain soname or /usr/lib paths (see brightness.hv).
include(GNUInstallDirs)
install(TARGETS gamma_ramp
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    COMPONENT Runtime
)

# OCR extension (Tesseract-based)
if(TESSERACT_FOUND)
add_library(ocr_extension MODULE src/extensions/ocr/ocr_extension.cpp)
target_include_directories(ocr_extension PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/extensions
    ${TESSERACT_INCLUDE_DIRS}
    ${LEPTONICA_INCLUDE_DIRS}
)
target_link_libraries(ocr_extension PRIVATE
    havel_extension_runtime
    ${TESSERACT_LIBRARIES}
    ${LEPTONICA_LIBRARIES}
)
target_compile_definitions(ocr_extension PRIVATE HAVE_TESSERACT)
set_target_properties(ocr_extension PROPERTIES
    PREFIX ""
    C_STANDARD 11
    CXX_STANDARD 23
    C_VISIBILITY_PRESET default
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(ocr_extension PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(ocr_extension PRIVATE ${HAVEL_NO_LTO_FLAG})
endif()

# GTK4 extension (GTK4-based UI)
# Uses dynamic loading - no compile-time dependency on GTK4
add_library(gtk_extension MODULE src/extensions/gtk/gtk_extension.cpp)
target_include_directories(gtk_extension PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/src/extensions
    ${GTK4_INCLUDE_DIRS}
    /usr/include/cairo
    /usr/include/freetype2
    /usr/include/libpng16
    /usr/include/pixman-1
)
target_link_libraries(gtk_extension PRIVATE
    havel_extension_runtime
    ${GTK4_LIBRARIES}
    ${HAVEL_DL_LIBS}
)
target_compile_definitions(gtk_extension PRIVATE HAVE_GTK_BACKEND)
set_target_properties(gtk_extension PROPERTIES
    PREFIX ""
    C_STANDARD 11
    CXX_STANDARD 23
    C_VISIBILITY_PRESET default
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(gtk_extension PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(gtk_extension PRIVATE ${HAVEL_NO_LTO_FLAG})

# ImGui extension (Dear ImGui with GLFW/OpenGL)
# Uses dynamic loading - no compile-time dependency on ImGui/GLFW/OpenGL
if(IMGUI_BACKEND_AVAILABLE)
add_library(imgui_extension MODULE src/extensions/imgui/imgui_extension.cpp)
target_include_directories(imgui_extension PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/include
  ${CMAKE_SOURCE_DIR}/src/extensions
  ${GLFW3_INCLUDE_DIRS}
  ${IMGUI_INCLUDE_DIR}
)
target_link_libraries(imgui_extension PRIVATE
  havel_extension_runtime
  ${GLFW3_LIBRARIES}
  OpenGL::GL
  ${HAVEL_DL_LIBS}
)
target_compile_definitions(imgui_extension PRIVATE HAVE_IMGUI_BACKEND)
set_target_properties(imgui_extension PROPERTIES
  PREFIX ""
  C_STANDARD 11
  CXX_STANDARD 23
  C_VISIBILITY_PRESET default
  CXX_VISIBILITY_PRESET default
  VISIBILITY_INLINES_HIDDEN OFF
  INTERPROCEDURAL_OPTIMIZATION OFF
)
endif()

# Qt6 extension merged into havel_toolkit_qt.so
# (qt_extension.cpp is now compiled into the toolkit plugin)

# ==============================================================================
# TOOLKIT PLUGINS (per-toolkit .so providing all backends)
# ==============================================================================
if(QT_BACKEND_AVAILABLE)
add_library(havel_toolkit_qt MODULE
src/extensions/qt/havel_toolkit_qt.cpp
src/extensions/qt/qt_extension.cpp
# The executable no longer links havel_gui: Qt enters the process exclusively
# through this plugin, so everything havel_gui used to provide in-process has
# to be compiled here — the UI backend + its service glue, the pixel
# automation service, the screen pixel provider, and the factory installers.
src/extensions/qt/qt_toolkit_factories.cpp
src/host/ui/QtBackend.cpp
src/host/ui/UIService.cpp
src/host/automation/PixelAutomationService.cpp
src/extensions/qt/QtScreenCapture.cpp
# Host-side classes the plugin constructs or calls. The executable no longer
# links havel_gui (GUI window classes) and never extracts the pixel automation
# objects (nothing in the exe references them), so with RTLD_NOW the plugin
# must define its own copies: the GUI window classes it creates, and the
# Qt-free pixel trio (service implementation, value types, screen-provider
# slot — only the plugin writes and reads that slot now).
src/core/automation/PixelAutomation.cpp
src/core/automation/ScreenCapture.cpp
src/host/automation/IPixelAutomation.cpp
src/extensions/gui/alt_tab/AltTab.cpp
src/extensions/gui/clipboard_manager/ClipboardManager.cpp
src/extensions/gui/screenshot_manager/ScreenshotManager.cpp
src/extensions/gui/screenshot_manager/ScreenRegionSelector.cpp
src/extensions/qt/QtScreenshotBackend.hpp
src/extensions/qt/QtAltTabBackend.hpp
src/extensions/qt/QtClipboardBackend.hpp
src/extensions/qt/QtClipboardManagerBackend.hpp
)
target_include_directories(havel_toolkit_qt PRIVATE
${CMAKE_SOURCE_DIR}/src
${CMAKE_SOURCE_DIR}/src/include
${CMAKE_SOURCE_DIR}/include
${CMAKE_SOURCE_DIR}/src/extensions
${CMAKE_SOURCE_DIR}/src/havel-lang
${UI_BACKEND_INCLUDES}
)
target_link_libraries(havel_toolkit_qt PRIVATE
Qt6::Core Qt6::Widgets Qt6::Gui
fmt::fmt
havel_extension_runtime
# The GUI window classes and pixel capture sources this plugin owns call
# Xlib directly (same set havel_gui's consumers always linked).
${_HAVEL_X11_LIBS}
${HAVEL_DL_LIBS}
)
target_compile_definitions(havel_toolkit_qt PRIVATE
HAVE_QT_EXTENSION
HAVEL_MODULE_PLUGIN
)
set_target_properties(havel_toolkit_qt PROPERTIES
PREFIX ""
OUTPUT_NAME "havel_toolkit_qt"
LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/toolkits"
CXX_STANDARD 23
CXX_VISIBILITY_PRESET default
VISIBILITY_INLINES_HIDDEN OFF
INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(havel_toolkit_qt PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(havel_toolkit_qt PRIVATE ${HAVEL_NO_LTO_FLAG} ${HAVEL_ALLOW_UNRESOLVED})
endif() # QT_BACKEND_AVAILABLE


# GTK4 toolkit plugin
if(GTK4_TOOLKIT_AVAILABLE OR GTK_BACKEND_AVAILABLE)
add_library(havel_toolkit_gtk MODULE
    src/extensions/gtk/havel_toolkit_gtk.cpp
    src/extensions/gtk/gtk_extension.cpp
    src/host/ui/GtkBackend.cpp
)
set(_GTK_TK_INCLUDES ${GTK4_TOOLKIT_INCLUDE_DIRS})
if(GTK_BACKEND_AVAILABLE)
    set(_GTK_TK_INCLUDES ${GTK4_INCLUDE_DIRS})
endif()
list(APPEND _GTK_TK_INCLUDES
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/extensions
    ${CMAKE_SOURCE_DIR}/src/havel-lang
    /usr/include/cairo
    /usr/include/freetype2
    /usr/include/libpng16
    /usr/include/pixman-1
)
target_include_directories(havel_toolkit_gtk PRIVATE ${_GTK_TK_INCLUDES})
set(_GTK_TK_LIBS ${GTK4_TOOLKIT_LIBRARIES})
if(GTK_BACKEND_AVAILABLE)
    set(_GTK_TK_LIBS ${GTK4_LIBRARIES})
endif()
target_link_libraries(havel_toolkit_gtk PRIVATE ${_GTK_TK_LIBS} havel_extension_runtime ${HAVEL_DL_LIBS})
target_compile_definitions(havel_toolkit_gtk PRIVATE
    HAVE_GTK_BACKEND
    HAVEL_MODULE_PLUGIN
)
set_target_properties(havel_toolkit_gtk PROPERTIES
    PREFIX ""
    OUTPUT_NAME "havel_toolkit_gtk"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/toolkits"
    CXX_STANDARD 23
    C_VISIBILITY_PRESET default
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(havel_toolkit_gtk PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(havel_toolkit_gtk PRIVATE ${HAVEL_NO_LTO_FLAG} ${HAVEL_ALLOW_UNRESOLVED})
endif()

# ImGui toolkit plugin
if(IMGUI_BACKEND_AVAILABLE)
# Dear ImGui ships its runtime sources next to imgui.h, so the toolkit
# compiles them in and stays self-contained instead of depending on a system
# imgui library.
set(IMGUI_RUNTIME_SOURCES
    ${IMGUI_INCLUDE_DIR}/imgui.cpp
    ${IMGUI_INCLUDE_DIR}/imgui_draw.cpp
    ${IMGUI_INCLUDE_DIR}/imgui_tables.cpp
    ${IMGUI_INCLUDE_DIR}/imgui_widgets.cpp
    ${IMGUI_INCLUDE_DIR}/backends/imgui_impl_glfw.cpp
    ${IMGUI_INCLUDE_DIR}/backends/imgui_impl_opengl3.cpp
)
# GLFW3 already links glib on Linux, and the backend reports through the same
# g_debug/g_warning channel as the GTK backend.
pkg_check_modules(GLIB2 REQUIRED glib-2.0)
add_library(havel_toolkit_imgui MODULE
    src/extensions/imgui/havel_toolkit_imgui.cpp
    src/host/ui/ImGuiBackend.cpp
    ${IMGUI_RUNTIME_SOURCES}
)
target_include_directories(havel_toolkit_imgui PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/src/extensions
    ${GLFW3_INCLUDE_DIRS}
    ${GLIB2_INCLUDE_DIRS}
    ${IMGUI_INCLUDE_DIR}
    ${IMGUI_INCLUDE_DIR}/backends
)
target_link_libraries(havel_toolkit_imgui PRIVATE
    ${GLFW3_LIBRARIES}
    ${GLIB2_LIBRARIES}
    OpenGL::GL
    ${HAVEL_DL_LIBS}
)
target_compile_definitions(havel_toolkit_imgui PRIVATE
    HAVE_IMGUI_BACKEND
    HAVEL_MODULE_PLUGIN
)
set_target_properties(havel_toolkit_imgui PROPERTIES
    PREFIX ""
    OUTPUT_NAME "havel_toolkit_imgui"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/toolkits"
    CXX_STANDARD 23
    C_VISIBILITY_PRESET default
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(havel_toolkit_imgui PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(havel_toolkit_imgui PRIVATE ${HAVEL_NO_LTO_FLAG} ${HAVEL_ALLOW_UNRESOLVED})
endif() # IMGUI_BACKEND_AVAILABLE

# ==============================================================================
# UI SHIM (C ABI wrapper around UIBackend virtual methods for FFI)
# ==============================================================================
add_library(havel_ui_shim MODULE
	src/extensions/shim/ui_shim.cpp
)
target_include_directories(havel_ui_shim PRIVATE
	${CMAKE_SOURCE_DIR}/src
	${CMAKE_SOURCE_DIR}/src/include
	${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(havel_ui_shim PRIVATE
	havel_extension_runtime
	${HAVEL_DL_LIBS}
)
target_compile_definitions(havel_ui_shim PRIVATE
	HAVEL_MODULE_PLUGIN
)
set_target_properties(havel_ui_shim PROPERTIES
	PREFIX ""
	OUTPUT_NAME "havel_ui_shim"
	LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/shims"
	CXX_STANDARD 23
	CXX_VISIBILITY_PRESET default
	VISIBILITY_INLINES_HIDDEN OFF
	INTERPROCEDURAL_OPTIMIZATION OFF
)
target_compile_options(havel_ui_shim PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(havel_ui_shim PRIVATE ${HAVEL_NO_LTO_FLAG} ${HAVEL_ALLOW_UNRESOLVED})

# ==============================================================================
# PLUGIN INSTALL RULES
# ==============================================================================
# Toolkits, the UI shim and extensions are opened with dlopen(), not linked
# into havel, so they need explicit install rules. Before this block only
# module plugins and havel_ffi_types were installed: an installed binary
# could not find its toolkit/shim/extensions and silently degraded to a
# non-functional UI. Paths match the runtime search in src/dl/Loader.c
# (HAVEL_TOOLKIT_DIR / HAVEL_EXTENSION_DIR defaults) and modules/ui/_backend.hv
# (exe-relative and install fallbacks).
foreach(_havel_plugin_target
    havel_toolkit_qt havel_toolkit_gtk havel_toolkit_imgui)
  if(TARGET ${_havel_plugin_target})
    install(TARGETS ${_havel_plugin_target}
      LIBRARY DESTINATION lib/havel/toolkits
      COMPONENT Runtime)
    # <prefix>/lib/havel/toolkits/<name>.so -> <prefix>/lib
    set_target_properties(${_havel_plugin_target} PROPERTIES
      INSTALL_RPATH "$ORIGIN/../..")
  endif()
endforeach()

if(TARGET havel_ui_shim)
  install(TARGETS havel_ui_shim
    LIBRARY DESTINATION lib/havel/shims
    COMPONENT Runtime)
  set_target_properties(havel_ui_shim PROPERTIES
    INSTALL_RPATH "$ORIGIN/../..")
endif()

foreach(_havel_extension_target
    image_extension ocr_extension gtk_extension imgui_extension)
  if(TARGET ${_havel_extension_target})
    install(TARGETS ${_havel_extension_target}
      LIBRARY DESTINATION lib/havel/extensions
      COMPONENT Runtime)
    # <prefix>/lib/havel/extensions/<name>.so -> <prefix>/lib
    set_target_properties(${_havel_extension_target} PROPERTIES
      INSTALL_RPATH "$ORIGIN/../..")
  endif()
endforeach()

# ==============================================================================
# MAIN EXECUTABLE
# ==============================================================================
add_library(havel_core STATIC ${CORE_SOURCES})
set_target_properties(havel_core PROPERTIES
    C_STANDARD 17
    C_STANDARD_REQUIRED ON
)
# The build-identity header must exist before anything compiles. It is an
# OUTPUT of add_custom_command, so Ninja would order this anyway for files
# that depend on it; the target dependency makes it unconditional for the
# whole archive (and for a bare `ninja gen_build_identity`).
add_dependencies(havel_core gen_build_identity)
if(ENABLE_MODULE_PLUGINS)
    set_target_properties(havel_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
set_source_files_properties(
    src/core/hotkey/HotkeyActionContext.cpp
    PROPERTIES COMPILE_FLAGS "-ftls-model=initial-exec"
)
target_compile_definitions(havel_core PRIVATE
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_DEFAULT_LLVM_LINK_FLAGS=\"${HAVEL_LLVM_LINK_FLAGS}\">
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
${UI_BACKEND_DEFS}
$<$<BOOL:${HAVE_LIBFFI}>:HAVE_LIBFFI>
$<$<BOOL:${OpenCV_FOUND}>:HAVE_OPENCV>
$<$<BOOL:${TESSERACT_FOUND}>:HAVE_TESSERACT>
$<$<BOOL:${PIPEWIRE_FOUND}>:HAVE_PIPEWIRE>
$<$<BOOL:${ALSA_FOUND}>:HAVE_ALSA>
$<$<BOOL:${READLINE_LIB}>:HAVE_READLINE>
$<$<BOOL:${WAYLAND_FOUND}>:__WAYLAND__>
)

# Bake the native (system) link flags into havel_core so the AOT
# executable linker in HavelLauncher.cpp can use them. This avoids
# hardcoding a list of -lX11 etc. in C++ source. COMMON_LIBS contains
# cmake imported targets (fmt::fmt, OpenGL::GL, Qt6::*) which we cannot
# pass directly to clang++, so we filter them. CMake-imported targets
# contribute additional -l flags here, since they're externally
# installed system libraries (looked up via ldconfig).
#
# Absolute-path libs (libSM.so, libX11.so, etc.) are skipped because
# their embedded quotes break the C++ string-literal macro value when
# baked in. We instead pass the -lfoo form resolved via ldconfig.
set(_NATIVE_LINK_FLAGS "")
foreach(lib ${COMMON_LIBS})
    if(TARGET ${lib})
        # CMake imported targets -> resolve to plain -l names where possible
        if(${lib} STREQUAL "fmt::fmt")
            string(APPEND _NATIVE_LINK_FLAGS " -lfmt")
        elseif(${lib} STREQUAL "OpenGL::GL" OR ${lib} STREQUAL "OpenGL::GLX")
            string(APPEND _NATIVE_LINK_FLAGS " -lGL")
        elseif(${lib} STREQUAL "Threads::Threads")
            string(APPEND _NATIVE_LINK_FLAGS " -lpthread")
        elseif(${lib} MATCHES "^Qt6::")
            # Strip "Qt6::" prefix and map to libQt6Foo
            string(REPLACE "Qt6::" "" _qtmod "${lib}")
            string(APPEND _NATIVE_LINK_FLAGS " -lQt6${_qtmod}")
        else()
            # Generic CMake target (our own static libs, etc.)
            string(APPEND _NATIVE_LINK_FLAGS " -l${lib}")
        endif()
        continue()
    endif()
    if(IS_ABSOLUTE "${lib}")
        # Absolute paths come from find_library on multiarch systems
        # (e.g. /usr/lib/x86_64-linux-gnu/libX11.so).  Convert to -l form.
        get_filename_component(_libfile "${lib}" NAME)
        string(REGEX REPLACE "^lib([^/]*)\\.(so|a|dylib)$" "\\1" _libname "${_libfile}")
        if(_libname)
            string(APPEND _NATIVE_LINK_FLAGS " -l${_libname}")
        endif()
    else()
        if(lib MATCHES "^-l")
            string(APPEND _NATIVE_LINK_FLAGS " ${lib}")
        elseif(lib MATCHES "^[A-Za-z0-9_-]+$")
            string(APPEND _NATIVE_LINK_FLAGS " -l${lib}")
        endif()
    endif()
endforeach()
# Add system libraries that havel_core references but are only resolved
# via ldconfig at link time (ldd-confirmed .so names).
if(NOT WINDOWS)
    string(APPEND _NATIVE_LINK_FLAGS " -lX11 -lXext -lXtst")
    string(APPEND _NATIVE_LINK_FLAGS " -lreadline")
    string(APPEND _NATIVE_LINK_FLAGS " -lasound")
    string(APPEND _NATIVE_LINK_FLAGS " -ltesseract -lleptonica")
    string(APPEND _NATIVE_LINK_FLAGS " -lopencv_core -lopencv_imgproc -lopencv_imgcodecs")
else()
    string(APPEND _NATIVE_LINK_FLAGS " ws2_32 wsock32 crypt32 bcrypt user32 gdi32 advapi32 shell32 ole32")
endif()
string(STRIP "${_NATIVE_LINK_FLAGS}" _NATIVE_LINK_FLAGS)
set_property(TARGET havel_core APPEND PROPERTY
    COMPILE_DEFINITIONS "HAVEL_DEFAULT_NATIVE_LINK_FLAGS=\"${_NATIVE_LINK_FLAGS}\""
)

target_compile_definitions(havel_core PRIVATE
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)
if(NOT ENABLE_MODULE_PLUGINS)
add_library(havel_modules STATIC ${HOST_MODULES_SOURCES})
else()
add_library(havel_modules INTERFACE)
endif()
# havel_core's link interface must not carry Qt: Qt-free embedders (havel-wm,
# the cranelift AOT shim, the AOT runtime, havel-lsp) link this archive and
# must not be forced to link Qt. Strip just the Qt trio from the shared
# COMMON_LIBS — the GTK/ImGui backend libs stay, because GtkBackend.cpp and
# ImGuiBackend.cpp live in this archive and their consumers need them. Qt
# enters the process at runtime through the toolkit plugin
# (UIManager::ensureQtToolkit).
target_link_libraries(havel_core PUBLIC fmt::fmt ${HAVEL_WAYLAND_PROTOS_TARGET} ${_HAVEL_NON_QT_COMMON_LIBS})
target_include_directories(havel_core
    PUBLIC
        ${CMAKE_SOURCE_DIR}/src/include
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${FREETYPE_INCLUDE_DIRS}
)
if(ENABLE_HAVEL_LANG AND TARGET gen_module_globals)
  add_dependencies(havel_core gen_module_globals)
endif()
if(ENABLE_HAVEL_LANG AND TARGET gen_host_function_names)
  add_dependencies(havel_core gen_host_function_names)
endif()
if(ENABLE_QT_UI_BACKEND AND QT_BACKEND_AVAILABLE)
  add_library(havel_gui STATIC ${GUI_SOURCES})
endif()

# Shared configuration for the libraries
set(_LIBS havel_core)
if(NOT ENABLE_MODULE_PLUGINS)
list(APPEND _LIBS havel_modules)
endif()
if(ENABLE_QT_UI_BACKEND AND QT_BACKEND_AVAILABLE)
list(APPEND _LIBS havel_gui)
endif()
foreach(lib ${_LIBS})
target_include_directories(${lib} PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/extensions
    # BuildIdentity.generated.hpp (commit/branch/dirty stamp) is generated at
    # build time, so it lives in the build tree rather than the source tree.
    ${CMAKE_BINARY_DIR}/generated
    ${X11_INCLUDE_DIR}
    ${XI_INCLUDE_DIR}
${PIPEWIRE_INCLUDE_DIRS}
    ${ALSA_INCLUDE_DIRS}
    $<$<BOOL:${DBUS_FOUND}>:${DBUS_INCLUDE_DIRS}>
    $<$<BOOL:${TESSERACT_FOUND}>:${TESSERACT_INCLUDE_DIRS}>
    $<$<BOOL:${LEPTONICA_FOUND}>:${LEPTONICA_INCLUDE_DIRS}>
    $<$<BOOL:${OpenCV_FOUND}>:${OpenCV_INCLUDE_DIRS}>
    ${UI_BACKEND_INCLUDES}
    $<$<BOOL:${ENABLE_HAVEL_LANG}>:${CMAKE_SOURCE_DIR}/src/havel-lang>
    $<$<BOOL:${ENABLE_HAVEL_LANG}>:${CMAKE_SOURCE_DIR}/src/havel-lang/compiler>
  )
  target_compile_definitions(${lib} PRIVATE
    $<$<BOOL:${ENABLE_HAVEL_LANG}>:ENABLE_HAVEL_LANG>
    $<$<NOT:$<BOOL:${ENABLE_HAVEL_LANG}>>:DISABLE_HAVEL_LANG>
    $<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
    $<$<BOOL:${READLINE_LIB}>:HAVE_READLINE>
    $<$<BOOL:${PIPEWIRE_FOUND}>:HAVE_PIPEWIRE>
    $<$<BOOL:${ALSA_FOUND}>:HAVE_ALSA>
    $<$<BOOL:${HAVE_LIBFFI}>:HAVE_LIBFFI>
    $<$<BOOL:${OpenCV_FOUND}>:HAVE_OPENCV>
    $<$<BOOL:${DBUS_FOUND}>:HAVE_DBUS>
    $<$<BOOL:${TESSERACT_FOUND}>:HAVE_TESSERACT>
    ${UI_BACKEND_DEFS}
    UI_BACKEND=\"${UI_BACKEND}\"
    HAVEL_VERSION_STRING=\"${PROJECT_VERSION}\"
)
endforeach()

# The only consumer of HAVEL_BUILD_COMMIT/BRANCH/DIRTY is
# src/core/init/HavelLauncher.cpp, which includes the generated header rather
# than taking them as compile definitions (see the build-identity block near
# the top of this file). OBJECT_DEPENDS makes that object rebuild when the
# identity changes, so the stamp cannot drift from the code it describes.
set_source_files_properties(
    src/core/init/HavelLauncher.cpp
    PROPERTIES OBJECT_DEPENDS "${HAVEL_BUILD_IDENTITY_HEADER}")

add_executable(havel
    src/main.cpp
    src/utils/LsanSuppressions.cpp
    # Plugin symbol anchors - MUST be an executable object, not an archive
    # member: the linker only pulls archive members to satisfy references
    # from included objects, so an anchor living in havel_core.a is itself
    # skipped and forces nothing (observed: AudioService.cpp.o never pulled,
    # its HAVEL_EXPORT symbols absent from the dynamic symbol table). Being
    # an executable object guarantees the anchor's relocations are processed.
    src/host/plugin_symbol_anchors.cpp
)

target_link_libraries(havel PRIVATE
${HAVEL_LINK_GROUP_BEGIN}
$<$<BOOL:${ENABLE_HAVEL_LANG}>:havel_runtime havel_compiler>
havel_modules
havel_core
${HAVEL_LINK_GROUP_END}
)

# The Qt UI/toolkit side is not linked at all: the executable loads
# havel_toolkit_qt.so at runtime through UIManager::ensureQtToolkit, so a Qt
# version skew degrades to a log line instead of an unbootable binary. The
# core's Qt-free bridge installer (ToolkitBridge.cpp) is registered in
# src/main.cpp unconditionally — it only adds null-guarded pipeline functions
# when no toolkit is present.


# ==============================================================================
# DAEMON SERVER (persistent VM for fast script execution) - DISABLED due to namespace std pollution
# ==============================================================================
# set(DAEMON_SOURCES
#     src/core/init/HavelDaemon.cpp
#     src/core/init/HavelDaemonMain.cpp
#     src/c/LoggerC.c
#     src/c/Config.c
#     src/dl/Loader.c
# )
#
# add_executable(havel-daemon ${DAEMON_SOURCES})
#
# target_include_directories(havel-daemon PRIVATE
#     ${CMAKE_SOURCE_DIR}/src
#     ${CMAKE_SOURCE_DIR}/src/havel-lang
#     ${CMAKE_SOURCE_DIR}/include
# )
#
# target_link_libraries(havel-daemon PRIVATE
# ${HAVEL_LINK_GROUP_BEGIN}
# $<$<BOOL:${ENABLE_HAVEL_LANG}>:havel_lang>
# havel_modules
# havel_core
# ${HAVEL_LINK_GROUP_END}
# )
#
#
# ==============================================================================
# CLIENT (send scripts to running havel-daemon) - DISABLED
# ==============================================================================
# add_executable(havel-client
#     src/core/init/HavelClient.cpp
#     src/c/LoggerC.c
#     src/c/Config.c
#     src/dl/Loader.c
# )
#
# target_include_directories(havel-client PRIVATE
#     ${CMAKE_SOURCE_DIR}/src
#     ${CMAKE_SOURCE_DIR}/src/havel-lang
#     ${CMAKE_SOURCE_DIR}/include
# )
#
# target_link_libraries(havel-client PRIVATE
#     havel_core
# )


# ==============================================================================
# LANGUAGE SERVER PROTOCOL SERVER
# ==============================================================================

# LSP-specific sources (just lexer and parser, no Qt dependencies)
set(LSP_SOURCES
src/havel-lang/lsp/main.cpp
  src/havel-lang/lsp/LanguageServer.cpp
  src/havel-lang/ast/AST.cpp
  src/havel-lang/lexer/Lexer.cpp
  src/havel-lang/parser/Parser.cpp
  src/havel-lang/tools/ShellTranslate.cpp
  src/c/LoggerC.c
  src/c/Config.c
  src/dl/Loader.c
  )

add_executable(havel-lsp ${LSP_SOURCES})

set_target_properties(havel-lsp PROPERTIES
CXX_STANDARD 23
CXX_STANDARD_REQUIRED ON
CXX_EXTENSIONS OFF
C_STANDARD 17
C_STANDARD_REQUIRED ON
)

target_compile_options(havel-lsp PRIVATE ${HAVEL_NO_LTO_FLAG})
# link-level ${HAVEL_NO_LTO_FLAG} removed: the runtime archives contain LTO
# bitcode members; a non-LTO link skips them ("plugin needed to
# handle lto object"). The compile-level ${HAVEL_NO_LTO_FLAG} stays.

target_include_directories(havel-lsp PRIVATE
    ${CMAKE_SOURCE_DIR}/src/havel-lang/lexer
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/havel-lang
)

target_link_libraries(havel-lsp PRIVATE
nlohmann_json::nlohmann_json
Threads::Threads
fmt::fmt
havel_core
)

 if(ENABLE_COVERAGE)
 target_compile_options(havel-lsp PRIVATE --coverage)
 target_link_options(havel-lsp PRIVATE --coverage)
 endif()

# ==============================================================================
# UNIFIED TEST RUNNER
# ==============================================================================
if(ENABLE_HAVEL_LANG AND ENABLE_HVTEST)
set(HVTEST_SOURCES
  src/hvtest/main.cpp
  src/hvtest/smoke_runner.cpp
  src/hvtest/test_scheduler_rig.cpp
  src/c/LoggerC.c
  src/c/Config.c
  )

add_executable(hvtest ${HVTEST_SOURCES})
set_target_properties(hvtest PROPERTIES
CXX_STANDARD 23
CXX_STANDARD_REQUIRED ON
CXX_EXTENSIONS OFF
C_STANDARD 17
C_STANDARD_REQUIRED ON
)

target_compile_options(hvtest PRIVATE ${HAVEL_NO_LTO_FLAG})
# Link WITHOUT ${HAVEL_NO_LTO_FLAG}: the release archives contain LTO bitcode members,
# and a non-LTO link skips them ("plugin needed to handle lto object" —
# observed: Scheduler symbols unresolved from havel_lang.a). Dropping the
# flag lets the clang driver load the LTO plugin for the archives; the
# test's own objects stay non-LTO.

target_include_directories(hvtest PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/havel-lang
)

target_compile_definitions(hvtest PRIVATE
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)

target_link_libraries(hvtest PRIVATE
    ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core havel_modules $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
    ${HAVEL_LINK_GROUP_BEGIN}
    ${COMMON_LIBS}
    $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
    ${HAVEL_LINK_GROUP_END}
  )

if(ENABLE_MODULE_PLUGINS)
set_target_properties(hvtest PROPERTIES ENABLE_EXPORTS ON)
target_link_options(hvtest PRIVATE ${HAVEL_EXPORT_DYNAMIC})
endif()

# havel-hppc: Havel++ prototype compiler (TODO2.md #16 / #26 item 13).
# .hvp -> generated C++ (ModulePlugin.h boilerplate + Value<->native
# wrappers) -> clang++ -shared. Pure string processing + a compiler
# invocation; no runtime linkage.
add_executable(havel-hppc src/havel-lang/tools/HppCompiler.cpp)
set_target_properties(havel-hppc PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(havel-hppc PRIVATE ${HAVEL_NO_LTO_FLAG})
# The release config's global flags break this standalone tool: it builds
# as PIE, and vtable/iostream references to libstdc++ dynamic symbols
# (_ZTV*, cout/cerr) emit R_X86_64_PC32 relocations that cannot resolve
# against a dynamic symbol in a PIE — the link warns "causes overflow" and
# the relocated loads segfault at runtime (observed under gdb: a huge
# RIP-relative load in main). Non-PIE lets the linker emit copy
# relocations for the dynamic data. The tool links no runtime, so the
# default ABI/visibility is correct for it too.
target_compile_options(havel-hppc PRIVATE
  ${HAVEL_NO_LTO_FLAG}
  -fPIC
  -fvisibility=default)
# -fabi-version/-fgnu-unique are GCC-only (clang errors on them). They
# counter the release config's global -fabi-version=14 -fno-gnu-unique.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(havel-hppc PRIVATE -fabi-version=0 -fgnu-unique)
endif()

# hpp_proto_test: Havel++ prototype integration (TODO2.md #16 / #26 item 13).
# Proves .hvp -> native .so -> module ABI -> VMApi registration end to end.
# Registered separately (links the runtime libs, like havel_api_test) so it
# does not join the test-source loop, which compiles full app sources
# without the definitions they need.
# GTest is only imported when ENABLE_TESTS is on, so this target is guarded:
# without the guard, any ENABLE_TESTS=OFF configuration (mode 16 ThreadSanitizer)
# fails at generate time with "Target hpp_proto_test links to GTest::gtest but
# the target was not found".
if(ENABLE_TESTS)
add_executable(hpp_proto_test tests/hpp_proto_test.cpp)

# window_manager_detector_test: standalone gtest for the pure env-var
# predicate CheckEnvironmentVar (inline in the header). Registered outside
# the TEST_SOURCES loop: the loop compiles full CORE_SOURCES which pulls
# in wayland/media sources whose generated protocol and dbus headers the
# test include set does not carry, causing link failures.
add_executable(window_manager_detector_test tests/window_manager_detector_test.cpp)
target_include_directories(window_manager_detector_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_features(window_manager_detector_test PRIVATE cxx_std_23)
target_link_libraries(window_manager_detector_test PRIVATE GTest::gtest GTest::gtest_main)
add_test(NAME window_manager_detector_test COMMAND window_manager_detector_test)
set_target_properties(hpp_proto_test PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(hpp_proto_test PRIVATE ${HAVEL_NO_LTO_FLAG})
target_compile_definitions(hpp_proto_test PRIVATE
  HAVEL_SRC_DIR="${CMAKE_SOURCE_DIR}"
  $<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
)
target_include_directories(hpp_proto_test PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/include
  ${CMAKE_SOURCE_DIR}/src/havel-lang
)
target_link_libraries(hpp_proto_test PRIVATE
  GTest::gtest GTest::gtest_main
  ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
  ${HAVEL_LINK_GROUP_BEGIN}
  ${COMMON_LIBS}
  $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
  ${HAVEL_LINK_GROUP_END}
)
if(ENABLE_MODULE_PLUGINS)
set_target_properties(hpp_proto_test PROPERTIES ENABLE_EXPORTS ON)
target_link_options(hpp_proto_test PRIVATE ${HAVEL_EXPORT_DYNAMIC})
endif()
endif() # ENABLE_TESTS

add_executable(havel_api_test tests/test_embed_api.cpp)
set_target_properties(havel_api_test PROPERTIES
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(havel_api_test PRIVATE ${HAVEL_NO_LTO_FLAG})
# link-level ${HAVEL_NO_LTO_FLAG} removed: the runtime archives contain LTO
# bitcode members; a non-LTO link skips them ("plugin needed to
# handle lto object"). The compile-level ${HAVEL_NO_LTO_FLAG} stays.
target_compile_definitions(havel_api_test PRIVATE
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)
target_include_directories(havel_api_test PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/havel-lang
)
if(ENABLE_MODULE_PLUGINS)
set_target_properties(havel_api_test PROPERTIES ENABLE_EXPORTS ON)
target_link_options(havel_api_test PRIVATE ${HAVEL_EXPORT_DYNAMIC})
endif()
target_link_libraries(havel_api_test PRIVATE
    ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core havel_modules $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
    ${HAVEL_LINK_GROUP_BEGIN}
    ${COMMON_LIBS}
    ${HAVEL_LINK_GROUP_END}
  )

# brightness_test disabled - replaced by modules/app/brightness/brightness.hv (FFI-based)

# ctest support for every build type (the drift guards and the embedding
# invariant register below; previously only Debug builds had ctest).
enable_testing()

# ------------------------------------------------------------------------
# Embedding invariant (architectural): an executable that links ONLY
# libhavel_lang + libhavel_core must build, run and stay Qt-free. If a Qt
# symbol re-enters the language/core archives, this target fails to link
# (it deliberately does not link Qt) and embedding-qt-invariant fails in
# ctest. See scripts/ci/embedding-qt-audit.sh.
add_executable(embedding_minimal tests/embedding/minimal_embed.cpp)
# Link exactly the public embedding target. This proves consumers do not need
# to know the concrete archives or repeat the core<->runtime rescan group.
target_link_libraries(embedding_minimal PRIVATE havel_lang)
target_include_directories(embedding_minimal PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
add_test(NAME embedding_minimal COMMAND embedding_minimal)
add_test(NAME embedding-qt-invariant
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/ci/embedding-qt-audit.sh ${CMAKE_BINARY_DIR})


if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  enable_testing()
  # Pre-merge gate: full tier including slow stress runs. Dev-loop
  # invocations (bare `hvtest --smoke`) skip the slow tier by default.
  #
  # No per-test timeout: a smoke script's verdict must depend on its
  # assertions, not on how long the machine took to run it. A budget that
  # killed a script mid-run reported a FAIL for code that was correct, and
  # the verdict then tracked the machine's load rather than the code.
  add_test(NAME hvtest-smoke COMMAND hvtest --smoke --slow-too)
  # The language unit tests (scripts/tests/unit) were written but never
  # wired into any runner: the directory was referenced nowhere in the
  # build or test infrastructure, so a regression in any of them went
  # unnoticed. Every script there is side-effect free (no fs.write, no
  # process.run, no mouse/keyboard/brightness/window calls), so it is safe
  # to collect automatically.
  # The unit scripts read checked-in fixtures with paths relative to the
  # repo root ("scripts/tests/ui/fixtures/basic.css"). ctest runs a test with
  # the build directory as its working directory, so those reads missed the
  # fixture and the tests failed on a correct tree. Run them from the source
  # root, where the relative paths resolve.
  add_test(NAME hvtest-unit COMMAND hvtest --unit)
  set_tests_properties(hvtest-unit PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  )
  # Module globals drift guard: fails if a setGlobal() module global is not
  # listed in kModuleGlobals (ModuleGlobals.hpp), which strict-mode resolution
  # for --build/--full-aot depends on.
  add_test(NAME module-globals-drift-guard
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_module_globals.sh)
  # Host-function names drift guard: fails if HostFunctionNames.generated.hpp
  # is stale relative to the real registration sites, or if runBuild no longer
  # seeds strict-mode known globals from kHostFunctionNames. Previously a
  # hand-maintained literal missed the entire bridge surface
  # (deleteFile/click/etc. were rejected by --build --strict).
  add_test(NAME havel-launcher-globals-drift-guard
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_havel_launcher_globals.sh)
  # Runtime ABI drift guard (TODO #27): fails when a havel_vm_*/havel_gc_/
  # symbol defined in the runtime sources is missing from
  # the RuntimeABI.hpp X-macro, or an ABI entry has no runtime definition.
  # The JIT symbol map and backend declarations derive from that X-macro.
  add_test(NAME runtime-abi-drift-guard
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_runtime_abi.sh)
  # Lowering opcode drift guard (TODO2.md #11): fails when an opcode is
  # neither translated by BytecodeOrcJitLowering nor listed in
  # hasUnsupportedOpcodes (such an opcode would be silently dropped from
  # JIT-compiled code - observed: 39 opcodes, including every compound
  # assignment, were dropped while only the scheduler set was listed).
  add_test(NAME lowering-opcode-drift-guard
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_lowering_opcodes.sh)
  # Qt leak guard: libhavel_core.a and libhavel_lang.a are embedded by Qt-free
  # hosts (havel-wm, the cranelift AOT shim, the AOT runtime). Fails if a
  # core-facing bridge TU includes a Qt header or branches on
  # HAVE_QT_EXTENSION, if the language archives gain an undefined Qt symbol,
  # or if havel_core.a's Qt references drift from the pinned known-leaks
  # ledger in the script (both new leaks and stale entries fail).
  add_test(NAME core-no-qt-guard
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_core_no_qt.sh
                   ${CMAKE_BINARY_DIR})
  if(ENABLE_COVERAGE)
    target_compile_options(hvtest PRIVATE --coverage)
    target_link_options(hvtest PRIVATE --coverage)
  endif()
endif()
endif()

# ==============================================================================
# PACKAGE MANAGER
# ==============================================================================
if(ENABLE_HAVEL_LANG)
add_executable(hpkg src/hpkg/main.cpp)
set_target_properties(hpkg PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_options(hpkg PRIVATE ${HAVEL_NO_LTO_FLAG})
target_link_options(hpkg PRIVATE ${HAVEL_NO_LTO_FLAG})
endif()

# ==============================================================================
# HAVEL DEBUGGER (hvdb) & DUMPER (hvdump)
# ==============================================================================
if(ENABLE_HAVEL_LANG AND ENABLE_HVDB)
add_executable(hvdb src/hvdb/hvdb.cpp)
add_executable(hvdump src/hvtools/hvdump.cpp)
set_target_properties(hvdb PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
set_target_properties(hvdump PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_options(hvdb PRIVATE ${HAVEL_NO_LTO_FLAG})
target_compile_options(hvdump PRIVATE ${HAVEL_NO_LTO_FLAG})
# link-level ${HAVEL_NO_LTO_FLAG} removed: the runtime archives contain LTO
# bitcode members; a non-LTO link skips them ("plugin needed to
# handle lto object"). The compile-level ${HAVEL_NO_LTO_FLAG} stays.
# link-level ${HAVEL_NO_LTO_FLAG} removed: the runtime archives contain LTO
# bitcode members; a non-LTO link skips them ("plugin needed to
# handle lto object"). The compile-level ${HAVEL_NO_LTO_FLAG} stays.
target_include_directories(hvdb PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/havel-lang
)
target_include_directories(hvdump PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/havel-lang
)
target_link_libraries(hvdb PRIVATE
    ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core havel_modules $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
    ${HAVEL_LINK_GROUP_BEGIN}
    ${COMMON_LIBS}
    ${HAVEL_LINK_GROUP_END}
  )
target_link_libraries(hvdump PRIVATE
    ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core havel_modules $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
    ${HAVEL_LINK_GROUP_BEGIN}
    ${COMMON_LIBS}
    ${HAVEL_LINK_GROUP_END}
  )

target_compile_definitions(hvdb PRIVATE
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)
target_compile_definitions(hvdump PRIVATE
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)

if(ENABLE_MODULE_PLUGINS)
set_target_properties(hvdb PROPERTIES ENABLE_EXPORTS ON)
set_target_properties(hvdump PROPERTIES ENABLE_EXPORTS ON)
endif()
endif()

# ==============================================================================
# HAVEL DAP SERVER (havel-dap)
# ==============================================================================
if(ENABLE_HAVEL_LANG AND ENABLE_HAVEL_DAP)
add_executable(havel-dap src/havel-dap/havel-dap.cpp)
set_target_properties(havel-dap PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_options(havel-dap PRIVATE ${HAVEL_NO_LTO_FLAG})
# link-level ${HAVEL_NO_LTO_FLAG} removed: the runtime archives contain LTO
# bitcode members; a non-LTO link skips them ("plugin needed to
# handle lto object"). The compile-level ${HAVEL_NO_LTO_FLAG} stays.
target_include_directories(havel-dap PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/havel-lang
)
target_compile_definitions(havel-dap PRIVATE
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
)
target_link_libraries(havel-dap PRIVATE
    nlohmann_json::nlohmann_json
    ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core havel_modules $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui> ${HAVEL_LINK_GROUP_END}
    ${HAVEL_LINK_GROUP_BEGIN}
    ${COMMON_LIBS}
    ${HAVEL_LINK_GROUP_END}
  )
if(ENABLE_MODULE_PLUGINS)
set_target_properties(havel-dap PROPERTIES ENABLE_EXPORTS ON)
endif()
endif()

# Set target properties
set_target_properties(havel PROPERTIES
  CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

# Precompiled headers - standard library only (Qt headers cause issues)
target_precompile_headers(havel PRIVATE
    # Standard library (frequently used)
    <iostream>
    <string>
    <memory>
    <vector>
    <unordered_map>
    <algorithm>
    <functional>
    <future>
    <thread>
    <chrono>
    <fstream>
    <sstream>
    <regex>
    # Common system headers
    <unistd.h>
    <signal.h>
    <sys/types.h>
)

# Sanitizers - only for Debug builds to reduce binary size
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WINDOWS)
  if(ENABLE_TSAN)
    target_compile_options(havel PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_options(havel PRIVATE -fsanitize=thread)
    message(STATUS "ThreadSanitizer ENABLED")
  elseif(ENABLE_ASAN OR ENABLE_UBSAN)
    set(SANITIZE_FLAGS "")
    if(ENABLE_ASAN)
      list(APPEND SANITIZE_FLAGS "address")
      message(STATUS "AddressSanitizer ENABLED")
      # Build ASAN_OPTIONS string from CMake options
      set(ASAN_OPTIONS "")
      if(ASAN_DETECT_LEAKS)
        set(ASAN_OPTIONS "${ASAN_OPTIONS} detect_leaks=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS} detect_leaks=0")
      endif()
      if(ASAN_DETECT_ODR_VIOLATION)
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_odr_violation=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_odr_violation=0")
      endif()
      if(ASAN_DETECT_STACK_USE_AFTER_RETURN)
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_stack_use_after_return=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_stack_use_after_return=0")
      endif()
      if(ASAN_DETECT_INITIALIZATION_ORDER_FIASCO)
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_initialization_order_fiasco=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:detect_initialization_order_fiasco=0")
      endif()
      if(ASAN_ALLOCATOR_MAY_RETURN_NULL)
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:allocator_may_return_null=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:allocator_may_return_null=0")
      endif()
      if(ASAN_ABORT_ON_ERROR)
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:abort_on_error=1")
      else()
        set(ASAN_OPTIONS "${ASAN_OPTIONS}:abort_on_error=0")
      endif()
      message(STATUS "  ASAN_OPTIONS=${ASAN_OPTIONS}")
    endif()
    if(ENABLE_UBSAN)
      list(APPEND SANITIZE_FLAGS "undefined")
      message(STATUS "UndefinedBehaviorSanitizer ENABLED")
      # Build UBSAN_OPTIONS string from CMake options
      set(UBSAN_OPTIONS "")
      if(UBSAN_ALIGNMENT)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS} alignment=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS} alignment=0")
      endif()
      if(UBSAN_BOOL)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:bool=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:bool=0")
      endif()
      if(UBSAN_ENUM)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:enum=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:enum=0")
      endif()
      if(UBSAN_FLOAT_CAST_OVERFLOW)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:float_cast_overflow=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:float_cast_overflow=0")
      endif()
      if(UBSAN_FLOAT_DIVIDE_BY_ZERO)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:float_divide_by_zero=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:float_divide_by_zero=0")
      endif()
      if(UBSAN_FUNCTION)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:function=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:function=0")
      endif()
      if(UBSAN_INTEGER)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:integer=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:integer=0")
      endif()
      if(UBSAN_NULL)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:null=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:null=0")
      endif()
      if(UBSAN_POINTER_OVERFLOW)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:pointer_overflow=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:pointer_overflow=0")
      endif()
      if(UBSAN_RETURN)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:return=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:return=0")
      endif()
      if(UBSAN_SHIFT)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:shift=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:shift=0")
      endif()
      if(UBSAN_SIGNED_INTEGER_OVERFLOW)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:signed_integer_overflow=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:signed_integer_overflow=0")
      endif()
      if(UBSAN_UNREACHABLE)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:unreachable=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:unreachable=0")
      endif()
      if(UBSAN_VLA_BOUND)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:vla_bound=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:vla_bound=0")
      endif()
      if(UBSAN_ABORT_ON_ERROR)
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:abort_on_error=1")
      else()
        set(UBSAN_OPTIONS "${UBSAN_OPTIONS}:abort_on_error=0")
      endif()
      message(STATUS "  UBSAN_OPTIONS=${UBSAN_OPTIONS}")
    endif()
    # Pass sanitizer options as compile definitions for runtime use
    if(ASAN_OPTIONS)
      target_compile_options(havel PRIVATE -DASAN_DEFAULT_OPTIONS="${ASAN_OPTIONS}")
    endif()
    if(UBSAN_OPTIONS)
      target_compile_options(havel PRIVATE -DUBSAN_DEFAULT_OPTIONS="${UBSAN_OPTIONS}")
    endif()
    # Join sanitizer flags with commas for -fsanitize=
    string(REPLACE ";" "," SANITIZE_FLAGS_JOINED "${SANITIZE_FLAGS}")
    target_compile_options(havel PRIVATE -fsanitize=${SANITIZE_FLAGS_JOINED} -fno-omit-frame-pointer -g)
    target_link_options(havel PRIVATE -fsanitize=${SANITIZE_FLAGS_JOINED})
    # ASan's fixed shadow [0x7fff8000, 0x10007fff7fff] overlaps where
    # hardened kernels (linux-hardened with vm.mmap_rnd_bits=32) map large
    # PIE images (observed at 0x100000000), so the runtime aborts at
    # startup: "Shadow memory range interleaves with an existing memory
    # mapping". Linking non-PIE puts the binary at 0x400000, outside the
    # shadow, and keeps ASan usable on those kernels.
    if(ENABLE_ASAN)
      target_link_options(havel PRIVATE ${HAVEL_NO_PIE_FLAG})
    endif()
  endif()
endif()

 # Coverage instrumentation (mutually exclusive with sanitizers in CI)
 if(ENABLE_COVERAGE)
 target_compile_options(havel PRIVATE --coverage -fno-omit-frame-pointer)
 target_link_options(havel PRIVATE --coverage)
 endif()

# Include directories
target_include_directories(havel PRIVATE
${CMAKE_SOURCE_DIR}/src
${CMAKE_SOURCE_DIR}/include
${CMAKE_SOURCE_DIR}/src/extensions
${X11_INCLUDE_DIR}
${XI_INCLUDE_DIR}
${CURL_INCLUDE_DIRS}
    ${PIPEWIRE_INCLUDE_DIRS}
    ${ALSA_INCLUDE_DIRS}
    $<$<BOOL:${TESSERACT_FOUND}>:${TESSERACT_INCLUDE_DIRS}>
    $<$<BOOL:${LEPTONICA_FOUND}>:${LEPTONICA_INCLUDE_DIRS}>
    $<$<BOOL:${OpenCV_FOUND}>:${OpenCV_INCLUDE_DIRS}>
    ${UI_BACKEND_INCLUDES}
    $<$<BOOL:${ENABLE_HAVEL_LANG}>:${CMAKE_SOURCE_DIR}/src/havel-lang>
)

# Link libraries
# The executable must not link Qt at all: Qt enters the process at runtime
# through the havel_toolkit plugin (UIManager::ensureQtToolkit), so a Qt
# version skew degrades to a log line instead of an unbootable binary.
# COMMON_LIBS carries BACKEND_LIBS (Qt6::Core/Widgets/Gui) for the targets
# that still link havel_gui; the Qt-free view strips them.
target_link_libraries(havel PRIVATE
    ${_HAVEL_NON_QT_COMMON_LIBS}
    havel_extension_runtime
    $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
    $<$<BOOL:${HAVE_LIBFFI}>:ffi>
)

if(ENABLE_HAVEL_LANG)
    add_dependencies(havel havel_aot_core_shim)
endif()

# Compile definitions
target_compile_definitions(havel PRIVATE
$<$<BOOL:${ENABLE_HAVEL_LANG}>:ENABLE_HAVEL_LANG>
$<$<NOT:$<BOOL:${ENABLE_HAVEL_LANG}>>:DISABLE_HAVEL_LANG>
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
$<$<BOOL:${READLINE_LIB}>:HAVE_READLINE>
    $<$<BOOL:${PIPEWIRE_FOUND}>:HAVE_PIPEWIRE>
    $<$<BOOL:${HAVE_LIBFFI}>:HAVE_LIBFFI>
    $<$<BOOL:${OpenCV_FOUND}>:HAVE_OPENCV>
    $<$<BOOL:${TESSERACT_FOUND}>:HAVE_TESSERACT>
    ${UI_BACKEND_DEFS}
    UI_BACKEND=\"${UI_BACKEND}\"
)

# ==============================================================================
# HAVEL LANGUAGE LIBRARIES (CONDITIONAL)
#
# The language builds as two archives instead of one:
#
#   havel_runtime   the shippable VM. Values, GC, bytecode execution,
#                   stdlib, FFI + C API, module/plugin loading, AOT core
#                   exports. It must never need the compiler: every dynamic
#                   compile goes through ModuleCompilerHook (see
#                   src/havel-lang/compiler/vm/ModuleCompilerHook.hpp), which
#                   a runtime-only build leaves uninstalled so source imports
#                   fail with a clean NoCompiler diagnostic instead of a link
#                   error.
#   havel_compiler  the SDK. Lexer-driven frontend, parser, AST, semantic
#                   passes, bytecode compilation, JIT backends, incremental
#                   driver and developer tools.
#   havel_lang      the self-contained embedding target. Its interface carries
#                   runtime + compiler + core in a consumer-side rescan group,
#                   so a consumer can link this target without reproducing the
#                   archives or their cyclic dependency order.
#
# The partition below is derived from the real source list, so a new file
# cannot silently fall out of the build: anything that matches no runtime
# pattern lands in havel_compiler, and the count check fails the configure
# step if a source ends up in neither archive.
# ==============================================================================
if(ENABLE_HAVEL_LANG)
    set(HAVEL_LANG_LIB_SOURCES ${HAVEL_LANG_SOURCES})
    list(REMOVE_ITEM HAVEL_LANG_LIB_SOURCES
        ${CMAKE_SOURCE_DIR}/src/havel-lang/lsp/main.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/lsp/LanguageServer.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/tools/BytecodeSmokeMain.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/runtime/HostBridgeNew.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/Compiler.cpp
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/JIT.cpp
    )
# HostBridge.hpp inlines loadModule / isModuleAvailable → HostModuleLoader
    # PureStdLib.cpp and RuntimeErrorTracker.cpp are already globbed under
    # src/havel-lang; only the C sources and the host module loader are not.
    list(APPEND HAVEL_LANG_LIB_SOURCES
    ${CMAKE_SOURCE_DIR}/src/host/module/ModuleLoader.cpp
    ${CMAKE_SOURCE_DIR}/src/dl/Loader.c
    ${CMAKE_SOURCE_DIR}/src/c/LoggerC.c
    ${CMAKE_SOURCE_DIR}/src/c/Config.c
)

    # -----------------------------------------------------------------------
    # Runtime / compiler partition.
    #
    # compiler/vm, compiler/gc, compiler/runtime, compiler/module and
    # compiler/prototypes execute bytecode and are runtime even though they
    # live under compiler/. Only RuntimeProfiler joins them there: VM.hpp
    # includes it, so it is runtime despite its directory.
    # -----------------------------------------------------------------------
    set(HAVEL_RUNTIME_SOURCE_PATTERNS
        "/havel-lang/compiler/vm/"
        "/havel-lang/compiler/gc/"
        "/havel-lang/compiler/runtime/"
        "/havel-lang/compiler/module/"
        "/havel-lang/compiler/prototypes/"
        "/havel-lang/compiler/core/RuntimeProfiler\\.cpp$"
        "/havel-lang/runtime/"
        "/havel-lang/stdlib/"
        "/havel-lang/lexer/"
        "/havel-lang/core/"
        "/havel-lang/ffi/"
        "/havel-lang/capi/"
        "/havel-lang/utils/ErrorPrinter\\.cpp$"
        "/src/host/module/ModuleLoader\\.cpp$"
        "/src/extensions/HavelValue\\.cpp$"
        "/src/c/LoggerC\\.c$"
        "/src/c/Config\\.c$"
        "/src/dl/Loader\\.c$"
    )
    set(HAVEL_RUNTIME_LIB_SOURCES "")
    set(HAVEL_COMPILER_LIB_SOURCES "")
    foreach(_lang_src IN LISTS HAVEL_LANG_LIB_SOURCES)
        set(_lang_src_is_runtime FALSE)
        foreach(_runtime_pattern IN LISTS HAVEL_RUNTIME_SOURCE_PATTERNS)
            if(_lang_src MATCHES "${_runtime_pattern}")
                set(_lang_src_is_runtime TRUE)
                break()
            endif()
        endforeach()
        if(_lang_src_is_runtime)
            list(APPEND HAVEL_RUNTIME_LIB_SOURCES "${_lang_src}")
        else()
            list(APPEND HAVEL_COMPILER_LIB_SOURCES "${_lang_src}")
        endif()
    endforeach()

    list(LENGTH HAVEL_LANG_LIB_SOURCES _lang_src_count)
    list(LENGTH HAVEL_RUNTIME_LIB_SOURCES _runtime_src_count)
    list(LENGTH HAVEL_COMPILER_LIB_SOURCES _compiler_src_count)
    math(EXPR _partitioned_src_count "${_runtime_src_count} + ${_compiler_src_count}")
    if(NOT _lang_src_count EQUAL _partitioned_src_count)
        message(FATAL_ERROR
            "havel runtime/compiler partition lost sources: "
            "${_lang_src_count} language sources, "
            "${_runtime_src_count} runtime + ${_compiler_src_count} compiler")
    endif()
    message(STATUS "Havel runtime lib:  ${_runtime_src_count} sources")
    message(STATUS "Havel compiler lib: ${_compiler_src_count} sources")

    add_library(havel_runtime STATIC ${HAVEL_RUNTIME_LIB_SOURCES})
    add_library(havel_compiler STATIC ${HAVEL_COMPILER_LIB_SOURCES})
    # The SDK compiles for the runtime: Value, GC, BytecodeIR, prototypes.
    target_link_libraries(havel_compiler PUBLIC havel_runtime)

    add_library(havel_lang INTERFACE)
    # Keep the complete embedding surface in one rescan group at the FINAL
    # consumer's link step. Expanding plain interface libraries inside a
    # literal --start-group leaves havel_core outside it and drops the
    # core<->runtime cycle for embedders that link only havel_lang.
    if(WINDOWS)
        target_link_libraries(havel_lang INTERFACE havel_runtime havel_compiler havel_core)
    else()
        target_link_libraries(havel_lang INTERFACE
            "$<LINK_GROUP:RESCAN,havel_runtime,havel_compiler,havel_core>")
    endif()

    # -----------------------------------------------------------------------
    # havel_lang_core is the lean AOT "core profile" variant: the same sources
    # minus the ORC JIT and the log module. It still carries the compiler
    # partition for now; dropping it is what makes the core profile a genuine
    # runtime-only image.
    # -----------------------------------------------------------------------
    set(HAVEL_LANG_CORE_SOURCES ${HAVEL_LANG_LIB_SOURCES})
list(REMOVE_ITEM HAVEL_LANG_CORE_SOURCES
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/AppBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/AudioBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/AutomationBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/BrightnessBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/BrowserBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/ConfigBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/DisplayBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/IOBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/InputBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/MediaBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/ModeBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/NetworkBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/SystemBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/TimerBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/ToolsBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/host/module/bridges/UIBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/BytecodeOrcJIT.cpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/LogModule.cpp
)
    add_library(havel_lang_core STATIC ${HAVEL_LANG_CORE_SOURCES})

    # Shared compile configuration for every language archive. Kept in one
    # function so the split cannot give the runtime and the SDK divergent
    # include paths, feature defines or link libraries.
    function(havel_lang_configure_archive _lang_target)
        if(TARGET gen_module_globals)
            add_dependencies(${_lang_target} gen_module_globals)
        endif()
        if(TARGET gen_host_function_names)
            add_dependencies(${_lang_target} gen_host_function_names)
        endif()

        target_include_directories(${_lang_target} PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/include
            ${CMAKE_SOURCE_DIR}/include
            ${X11_INCLUDE_DIR}
            ${XI_INCLUDE_DIR}
            ${PIPEWIRE_INCLUDE_DIRS}
            ${ALSA_INCLUDE_DIRS}
            ${CMAKE_SOURCE_DIR}/src/havel-lang
            $<$<BOOL:${HAVE_LIBFFI}>:${LIBFFI_INCLUDE_DIRS}>
            # Note: LLVM_INCLUDE_DIRS intentionally omitted here - Qt headers cause issues
            # to prevent LLVM 23 namespace __detail from polluting std::__detail in all TUs.
        )

        # Qt-free view: these archives' objects reference no Qt symbol, and
        # PRIVATE link libs of a static archive propagate into every
        # consumer's link line — with COMMON_LIBS that made the executable,
        # havel-lsp and every embedder link Qt.
        target_link_libraries(${_lang_target} PRIVATE
${_HAVEL_NON_QT_COMMON_LIBS}
$<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
$<$<BOOL:${HAVE_LIBFFI}>:ffi>
dl
havel_core
)

        target_compile_definitions(${_lang_target} PRIVATE
$<$<BOOL:${ENABLE_CRANELIFT}>:HAVEL_ENABLE_CRANELIFT>
$<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
$<$<BOOL:${ENABLE_MODULE_PLUGINS}>:ENABLE_MODULE_PLUGINS>
$<$<BOOL:${READLINE_LIB}>:HAVE_READLINE>
$<$<BOOL:${PIPEWIRE_FOUND}>:HAVE_PIPEWIRE>
$<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:HAVE_QT_EXTENSION>
$<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_CORE_LIB>
$<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_GUI_LIB>
$<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_WIDGETS_LIB>
$<$<BOOL:${HAVE_LIBFFI}>:HAVE_LIBFFI>
HAVEL_VERSION_STRING=\"${PROJECT_VERSION}\"
)

        # Disable LTO for debug builds to avoid R_X86_64_PC32 relocation overflow
        # in PIE test binaries. Release builds keep LTO for performance.
        if(CMAKE_BUILD_TYPE STREQUAL "Debug")
            set_target_properties(${_lang_target} PROPERTIES
                INTERPROCEDURAL_OPTIMIZATION OFF
            )
            target_compile_options(${_lang_target} PRIVATE ${HAVEL_NO_LTO_FLAG})
        endif()
    endfunction()

    havel_lang_configure_archive(havel_runtime)
    havel_lang_configure_archive(havel_compiler)
    havel_lang_configure_archive(havel_lang_core)
    target_compile_definitions(havel_lang_core PRIVATE HAVEL_CORE_PROFILE)

    # PIC: havel is ENABLE_EXPORTS so the plugins resolve VM symbols from the
    # executable, and the language archives are embedded in it.
    set_target_properties(havel_runtime PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        INTERPROCEDURAL_OPTIMIZATION OFF
    )
    set_target_properties(havel_compiler PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        INTERPROCEDURAL_OPTIMIZATION OFF
    )

    # -----------------------------------------------------------------------
    # Note: LLVM_INCLUDE_DIRS handling is applied globally at source assembly
    # stage to all targets that use HAVEL_LANG_SOURCES (including tests).
    # This prevents LLVM 23's bare `namespace __detail` from polluting
    # std::__detail across every translation unit in the language archives.
    # -----------------------------------------------------------------------

endif()

# ==============================================================================
# MODULE PLUGIN BUILD IDENTITY (whenever the havel lang is on)
# ==============================================================================
# Module plugins (.so) inline host VM code (VMApi -> VM::setGlobal etc.), so
# a plugin compiled against a different VM layout crashes the host (observed:
# stale havel_mod_math.so SIGFPE in _Mod_range_hashing after VM.hpp gained
# new fields). Hash the ABI-critical headers at configure time and stamp the
# value into both the host binary and every plugin; the loader rejects
# plugins whose build id does not match the host's.
#
# Computed whenever ENABLE_HAVEL_LANG is on, NOT gated on
# ENABLE_MODULE_PLUGINS: a configure without the plugins flag must still give
# the host the same build id the existing plugin .so files carry, or every
# module load fails with a spurious build-id mismatch ("host 0") until the
# next full reconfigure. Drift happened twice; this removes the trigger.
if(ENABLE_HAVEL_LANG)
set(HAVEL_ABI_HEADERS
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/vm/VM.hpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/vm/VMApi.hpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/vm/VMInternals.hpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/vm/CallFrame.hpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/core/Value.hpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/runtime/RuntimeSupport.hpp
  ${CMAKE_SOURCE_DIR}/src/c/ModulePlugin.h
)
set(HAVEL_MODULE_BUILD_ID_SRC "")
foreach(_hdr ${HAVEL_ABI_HEADERS})
  file(READ ${_hdr} _hdr_content)
  string(APPEND HAVEL_MODULE_BUILD_ID_SRC "${_hdr_content}")
endforeach()
string(MD5 HAVEL_MODULE_BUILD_ID_MD5 "${HAVEL_MODULE_BUILD_ID_SRC}")
string(SUBSTRING "${HAVEL_MODULE_BUILD_ID_MD5}" 0 8 HAVEL_MODULE_BUILD_ID)
add_compile_definitions(HAVEL_MODULE_BUILD_ID=0x${HAVEL_MODULE_BUILD_ID})
message(STATUS "Module plugin build id: 0x${HAVEL_MODULE_BUILD_ID}")
endif()

# ==============================================================================
# MODULE PLUGINS (conditional .so modules loaded via dlopen)
# ==============================================================================
if(ENABLE_MODULE_PLUGINS AND ENABLE_HAVEL_LANG)
set(MODULE_PLUGIN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/modules")
file(MAKE_DIRECTORY ${MODULE_PLUGIN_OUTPUT_DIR})

# Helper function to define a module plugin .so target
# Usage: add_havel_module_plugin(name source [EXTRA_DEFS def1 def2 ...])
function(add_havel_module_plugin MODULE_NAME MODULE_SOURCE)
  set(MODULE_TARGET "havel_mod_${MODULE_NAME}")
  add_library(${MODULE_TARGET} MODULE ${MODULE_SOURCE})
  # Record the plugin .so this target produces so the prune below can tell a
  # legitimately-configured module from an orphan left by a previous build.
  # Directory scope: add_havel_module_plugin never runs inside another
  # function, so PARENT_SCOPE is not needed and the list stays visible to the
  # prune at the end of this block.
  list(APPEND HAVEL_MODULE_PLUGIN_TARGETS "${MODULE_TARGET}")
  set(HAVEL_MODULE_PLUGIN_TARGETS "${HAVEL_MODULE_PLUGIN_TARGETS}")
  set_target_properties(${MODULE_TARGET} PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${MODULE_PLUGIN_OUTPUT_DIR}"
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    C_STANDARD 17
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
    INTERPROCEDURAL_OPTIMIZATION OFF
    # Plugins are dlopen'd, and glibc resolves a dlopen'd object's OWN
    # dependencies from that object's RUNPATH - the executable's RUNPATH
    # does not propagate to it. havel_mod_ffi needs libhavel_ffi_types.so,
    # which lives in the build root and in <prefix>/lib, i.e. one and two
    # levels above the plugin in every layout (build: <build>/modules;
    # toolchain copy: <tc>/modules; install: <prefix>/lib/havel/modules).
    # Without this, the plugin loads only where an ld.so cache entry or
    # LD_LIBRARY_PATH happens to mask the gap (observed: a stale
    # /usr/lib/libhavel_ffi_types.so from an earlier `build.sh install`
    # made the build tree look healthy while a copied toolchain failed
    # with "libhavel_ffi_types.so: cannot open shared object file").
    BUILD_RPATH "$ORIGIN:$ORIGIN/.."
    INSTALL_RPATH "$ORIGIN:$ORIGIN/..:$ORIGIN/../.."
  )
  target_compile_options(${MODULE_TARGET} PRIVATE ${HAVEL_NO_LTO_FLAG})
  target_link_options(${MODULE_TARGET} PRIVATE ${HAVEL_NO_LTO_FLAG})
  target_compile_definitions(${MODULE_TARGET} PRIVATE
    HAVEL_MODULE_PLUGIN
    ENABLE_HAVEL_LANG
  )
  # Parse optional EXTRA_DEFS keyword
  set(_extra_defs "")
  if(ARGC GREATER 2)
    set(_parsing_defs FALSE)
    foreach(_arg ${ARGN})
      if(_arg STREQUAL "EXTRA_DEFS")
        set(_parsing_defs TRUE)
      elseif(_parsing_defs)
        list(APPEND _extra_defs ${_arg})
      endif()
    endforeach()
  endif()
  foreach(_def ${_extra_defs})
    target_compile_definitions(${MODULE_TARGET} PRIVATE ${_def})
  endforeach()
  target_include_directories(${MODULE_TARGET} PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/havel-lang
    ${CMAKE_SOURCE_DIR}/src/extensions
  )
  # Module .so resolves symbols from the main executable at runtime
  # via --export-dynamic. Do NOT link static libs -- they duplicate globals.
  target_link_libraries(${MODULE_TARGET} PRIVATE
    fmt::fmt
  )
  # Allow unresolved symbols at link time (resolved from main exe at runtime)
  target_link_options(${MODULE_TARGET} PRIVATE
    ${HAVEL_ALLOW_UNRESOLVED}
  )
  install(TARGETS ${MODULE_TARGET}
    LIBRARY DESTINATION lib/havel/modules
    COMPONENT Runtime
  )
  # <prefix>/lib/havel/modules/<name>.so links libhavel_ffi_types.so, which
  # lives in <prefix>/lib. Without this INSTALL_RPATH the plugin has no
  # RUNPATH of its own and dlopen() fails with "Failed to load native
  # extension: havel_mod_ffi.so" from any installed prefix.
  set_target_properties(${MODULE_TARGET} PROPERTIES
    INSTALL_RPATH "$ORIGIN/../..")
endfunction()

# -- stdlib module plugins -------------------------------------------------
add_havel_module_plugin(log          ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/LogModule.cpp)
add_havel_module_plugin(array        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/ArrayModule.cpp)
add_havel_module_plugin(bit          ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/BitModule.cpp)
add_havel_module_plugin(browser      ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/BrowserModule.cpp)
# add_havel_module_plugin(bytecodebuilder ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/BytecodeBuilderModule.cpp)
add_havel_module_plugin(fs           ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/FsModule.cpp)
add_havel_module_plugin(http ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/HttpModule.cpp)
# The http plugin is the only compilation unit that calls curl. The main
# executable's -lcurl is dropped by --as-needed (it never references curl
# itself), so "resolve from the main exe at runtime" does not work for the
# plugin: loading it died with 'undefined symbol: curl_global_init'. Link
# the shared lib explicitly.
target_link_libraries(havel_mod_http PRIVATE ${CURL_LIBRARIES})

# Python bridge plugin. The interpreter is reached exclusively through this
# dlopen'd module - havel_core/havel_lang never reference CPython (the Qt
# rule, applied to libpython). python3-embed is the pkg-config name for the
# embedding ABI and links the SHARED libpython, which is what a dlopen'd
# module wants; find_package(Development.Module) provides no usable
# Python3_LIBRARIES (it links the interpreter's own symbols instead), so it is
# only a fallback, via Development.Embed.
# A .pc file alone is not enough: some distros ship a stale python3-embed.pc
# or lua5.4.pc after removing the -dev headers, and a plugin target created
# from that metadata fails at compile time with "Python.h not found" (or
# "lauxlib.h not found"). Check the reported include dirs before creating a
# target; the bridge tests skip cleanly when the plugin is absent.
function(_havel_has_headers _out)
    cmake_parse_arguments(ARG "" "" "DIRS;NAMES" ${ARGN})
    set(${_out} FALSE PARENT_SCOPE)
    foreach(_name ${ARG_NAMES})
        set(_found FALSE)
        foreach(_dir ${ARG_DIRS})
            if(EXISTS "${_dir}/${_name}")
                set(_found TRUE)
            endif()
        endforeach()
        if(NOT _found)
            return()
        endif()
    endforeach()
    set(${_out} TRUE PARENT_SCOPE)
endfunction()

find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(PYEMBED python3-embed)
endif()
_havel_has_headers(_PYEMBED_HEADERS DIRS "${PYEMBED_INCLUDE_DIRS};${PYEMBED_INCLUDEDIR}" NAMES Python.h)
if(PYEMBED_FOUND AND _PYEMBED_HEADERS)
    add_havel_module_plugin(python ${CMAKE_SOURCE_DIR}/src/modules/python/PythonModule.cpp)
    target_include_directories(havel_mod_python PRIVATE ${PYEMBED_INCLUDE_DIRS})
    target_link_libraries(havel_mod_python PRIVATE ${PYEMBED_LIBRARIES})
else()
    find_package(Python3 COMPONENTS Development.Embed QUIET)
    _havel_has_headers(_PYTHON3_HEADERS DIRS "${Python3_INCLUDE_DIRS};${Python3_INCLUDE_DIR}" NAMES Python.h)
    if(Python3_Development.Embed_FOUND AND _PYTHON3_HEADERS)
        add_havel_module_plugin(python ${CMAKE_SOURCE_DIR}/src/modules/python/PythonModule.cpp)
        target_link_libraries(havel_mod_python PRIVATE Python3::Python)
    else()
        message(STATUS "no embeddable libpython headers found: py.* bridge plugin not built")
    endif()
endif()

# Lua 5.4 bridge plugin, same seam.
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(LUA54 lua5.4)
endif()
_havel_has_headers(_LUA54_HEADERS DIRS "${LUA54_INCLUDE_DIRS};${LUA54_INCLUDEDIR}" NAMES lua.h lauxlib.h lualib.h)
if(LUA54_FOUND AND _LUA54_HEADERS)
    add_havel_module_plugin(lua ${CMAKE_SOURCE_DIR}/src/modules/lua/LuaModule.cpp)
    target_include_directories(havel_mod_lua PRIVATE ${LUA54_INCLUDE_DIRS})
    target_link_libraries(havel_mod_lua PRIVATE ${LUA54_LIBRARIES})
else()
    message(STATUS "lua5.4 headers not found: lua.* bridge plugin not built")
endif()
# HotkeyModule stays in main binary — host bridges use its C++ class directly
# MathModule is in the static lib (registered eagerly by
# registerDefaultHostFunctions) — lazy plugin registration hit the
# math/math circular-dependency guard and lost the sidecar.
add_havel_module_plugin(math_native ${CMAKE_SOURCE_DIR}/src/modules/math/MathModule.cpp)
target_include_directories(havel_mod_math_native PRIVATE
  ${CMAKE_SOURCE_DIR}/src/havel-lang/runtime
)
add_havel_module_plugin(object       ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/ObjectModule.cpp)
add_havel_module_plugin(option       ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/OptionModule.cpp)
add_havel_module_plugin(pack         ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/PackModule.cpp)
add_havel_module_plugin(ptr          ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/PointerModule.cpp)
add_havel_module_plugin(random       ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/RandomModule.cpp)
add_havel_module_plugin(regex        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/RegexModule.cpp)
# The shell plugin deliberately does NOT compile ShellTranslate.cpp: the
# translator lives in the main binary (HAVEL_LANG_SOURCES glob) and the
# plugin resolves translateShellLine/translateShellBlock from it at dlopen
# time (module plugins do not link the static libs - see
# add_havel_module_plugin). A second copy inside the plugin would be a
# second implementation of the same translator.
add_havel_module_plugin(shell        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/ShellModule.cpp)
add_havel_module_plugin(readline        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/ReadlineModule.cpp)
if(READLINE_LIB)
  target_link_libraries(havel_mod_readline PRIVATE ${READLINE_LIB})
  target_compile_definitions(havel_mod_readline PRIVATE HAVE_READLINE)
endif()
add_havel_module_plugin(string       ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/StringModule.cpp)
add_havel_module_plugin(json_native  ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/JsonNativeModule.cpp)
add_havel_module_plugin(state        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/StateModule.cpp)
add_havel_module_plugin(sys          ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/SysModule.cpp)
add_havel_module_plugin(time         ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/TimeModule.cpp)
add_havel_module_plugin(timer        ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/TimerModule.cpp)
add_havel_module_plugin(type         ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/TypeModule.cpp)

# -- host module plugins ---------------------------------------------------
add_havel_module_plugin(app          ${CMAKE_SOURCE_DIR}/src/modules/app/AppModule.cpp)
add_havel_module_plugin(audio        ${CMAKE_SOURCE_DIR}/src/modules/audio/AudioModule.cpp)
add_havel_module_plugin(automation   ${CMAKE_SOURCE_DIR}/src/modules/automation/AutomationModule.cpp)
  add_havel_module_plugin(pixel        ${CMAKE_SOURCE_DIR}/src/modules/automation/PixelModule.cpp
    EXTRA_DEFS $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:HAVE_QT_EXTENSION>)
add_havel_module_plugin(clipboard    ${CMAKE_SOURCE_DIR}/src/modules/clipboard/ClipboardModule.cpp)
add_havel_module_plugin(historyclipboard ${CMAKE_SOURCE_DIR}/src/modules/clipboard/HistoryClipboardModule.cpp)
add_havel_module_plugin(monitoringclipboard ${CMAKE_SOURCE_DIR}/src/modules/clipboard/MonitoringClipboardModule.cpp)
add_havel_module_plugin(config       ${CMAKE_SOURCE_DIR}/src/modules/config/ConfigModule.cpp)
add_havel_module_plugin(display      ${CMAKE_SOURCE_DIR}/src/modules/display/DisplayModule.cpp)
# Shared library for FFI types registry — must be single instance shared
# between main binary and ffi plugin to avoid double-free at exit.
add_library(havel_ffi_types SHARED
  ${CMAKE_SOURCE_DIR}/src/havel-lang/ffi/FFITypes.cpp
)
target_include_directories(havel_ffi_types PUBLIC
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/include
  ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(havel_ffi_types PRIVATE ${LIBFFI_LIBRARIES})
# This is a SHARED library but havel links it directly (DT_NEEDED), so it
# has to travel with the binary: install it next to the other runtime
# artifacts. Without this rule an installed `bin/havel` starts with
# "error while loading shared libraries: libhavel_ffi_types.so".
install(TARGETS havel_ffi_types
    LIBRARY DESTINATION lib COMPONENT Runtime
    RUNTIME DESTINATION bin COMPONENT Runtime
)
# Link into main binary (via havel_runtime, which owns ffi/)
target_link_libraries(havel_runtime PRIVATE havel_ffi_types)

add_havel_module_plugin(ffi          ${CMAKE_SOURCE_DIR}/src/modules/ffi/FFIModule.cpp
  EXTRA_DEFS $<$<BOOL:${HAVE_LIBFFI}>:HAVE_LIBFFI>)
target_sources(havel_mod_ffi PRIVATE
  ${CMAKE_SOURCE_DIR}/src/havel-lang/ffi/FFIMemory.cpp
  ${CMAKE_SOURCE_DIR}/src/havel-lang/ffi/FFICall.cpp
)
target_link_libraries(havel_mod_ffi PRIVATE ${LIBFFI_LIBRARIES} havel_ffi_types)

# -- native modding (.so/.dll patching with hot reload) ----------------------
# The `mod` module gives scripts mod.load/reload/unload/hook/unhook. The
# lifecycle manager and the x86-64 detour engine are separate translation
# units (C), so the plugin is more than one source. -ldl is explicit: older
# glibc keeps dlopen out of libc proper, and the plugin resolves its
# dependencies from the main executable only for HAVEL's own symbols.
add_havel_module_plugin(mod ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/ModModule.cpp)
target_sources(havel_mod_mod PRIVATE
  ${CMAKE_SOURCE_DIR}/src/modding/hook.c
  ${CMAKE_SOURCE_DIR}/src/modding/ModManager.cpp)
target_include_directories(havel_mod_mod PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(havel_mod_mod PRIVATE ${CMAKE_DL_LIBS})

# Demo mod used by scripts/tests/modding/test_mod_hot_reload.hv and the host
# lifecycle gate (scripts/ci/mod-lifecycle-test.sh). Built beside the module
# plugins so a Havel test can locate it from the binary's directory, exactly
# the way the other binary-relative tests do. Not installed.
if(NOT WIN32)
  add_library(havel_demo_mod MODULE ${CMAKE_SOURCE_DIR}/examples/mods/demo_mod.c)
  set_target_properties(havel_demo_mod PROPERTIES
    PREFIX "lib"
    # libdemo_mod.so: the file's stem is the mod's name, per the SDK
    # (havel_demo_mod.so would load as the mod name "havel_demo_mod")
    OUTPUT_NAME "demo_mod"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/mods"
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON)
  target_include_directories(havel_demo_mod PRIVATE ${CMAKE_SOURCE_DIR}/include)
endif()
add_havel_module_plugin(filemanager  ${CMAKE_SOURCE_DIR}/src/modules/filesystem/FileManagerModule.cpp)
add_havel_module_plugin(help         ${CMAKE_SOURCE_DIR}/src/modules/help/HelpModule.cpp)
add_havel_module_plugin(image        ${CMAKE_SOURCE_DIR}/src/modules/image/ImageModule.cpp)
# IO module converted to pure Havel (modules/app/io.hv)
add_havel_module_plugin(mapmanager   ${CMAKE_SOURCE_DIR}/src/modules/mapmanager/MapManagerModule.cpp)
add_havel_module_plugin(media        ${CMAKE_SOURCE_DIR}/src/modules/media/MediaModule.cpp)

add_havel_module_plugin(mouse        ${CMAKE_SOURCE_DIR}/src/modules/mouse/MouseModule.cpp)
add_havel_module_plugin(textchunker  ${CMAKE_SOURCE_DIR}/src/modules/textchunker/TextChunkerModule.cpp)
add_havel_module_plugin(file_automator  ${CMAKE_SOURCE_DIR}/src/modules/file_automator/FileAutomatorModule.cpp)
add_havel_module_plugin(system_monitor  ${CMAKE_SOURCE_DIR}/src/modules/system_monitor/SystemMonitorModule.cpp)
# ui has non-Qt backends (gtk namespace, toolkit reachability) so the
# plugin builds everywhere; its Qt slice compiles only when the Qt
# backend exists. Same gate as the main targets use.
add_havel_module_plugin(ui           ${CMAKE_SOURCE_DIR}/src/modules/ui/UIModule.cpp
  EXTRA_DEFS $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:HAVE_QT_EXTENSION>
              $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_NO_KEYWORDS>)
# host/ui/NativeBackend.hpp declares emit()/signals-free members as ordinary
# identifiers and includes x11.h, whose `Bool` macro collides with Qt's
# QJsonValue::Bool enum. Qt_NO_KEYWORDS keeps X11's Bool visible here.
# havel_gui (src/extensions/gui/*, incl. AltTab.hpp `public slots:`) is a
# separate target and keeps Qt keywords enabled, so it is untouched.
target_compile_definitions(havel_core PRIVATE
  $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_NO_KEYWORDS>
)
add_havel_module_plugin(wayland ${CMAKE_SOURCE_DIR}/src/havel-lang/stdlib/WaylandModule.cpp)
target_include_directories(havel_mod_wayland PRIVATE
    ${CMAKE_BINARY_DIR}/generated/wayland
)
target_compile_definitions(havel_mod_wayland PRIVATE
    $<$<BOOL:${HAS_EXT_DATA_CONTROL}>:HAS_EXT_DATA_CONTROL>
)

# Qt-dependent modules
# Gated on Qt6 actually being found, not just on ENABLE_QT: the body below
# dereferences the Qt6::Core/Gui/Widgets imported targets, which do not exist
# when the lookup failed (the normal state on a Windows build).
if(ENABLE_QT AND QT_BACKEND_AVAILABLE AND ENABLE_QT_UI_BACKEND)
  # Qt-only GUI plugins (unconditional #include <QApplication> in their
  # sources) and the Qt-side sources of havel_mod_ui.
  add_havel_module_plugin(file_automator_gui ${CMAKE_SOURCE_DIR}/src/modules/file_automator_gui/FileAutomatorGuiModule.cpp EXTRA_DEFS HAVE_QT_EXTENSION)
  add_havel_module_plugin(system_monitor_gui ${CMAKE_SOURCE_DIR}/src/modules/system_monitor_gui/SystemMonitorGuiModule.cpp EXTRA_DEFS HAVE_QT_EXTENSION)
  target_sources(havel_mod_ui PRIVATE ${CMAKE_SOURCE_DIR}/src/host/ui/GuiThreadManager.cpp)
  target_link_libraries(havel_mod_ui PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets)
  add_havel_module_plugin(clipboardmgr ${CMAKE_SOURCE_DIR}/src/modules/clipboardmgr/ClipboardMgrModule.cpp EXTRA_DEFS HAVE_QT_EXTENSION)
  get_target_property(_qt_core_inc Qt6::Core INTERFACE_INCLUDE_DIRECTORIES)
  get_target_property(_qt_gui_inc Qt6::Gui INTERFACE_INCLUDE_DIRECTORIES)
  get_target_property(_qt_widgets_inc Qt6::Widgets INTERFACE_INCLUDE_DIRECTORIES)
  # target_include_directories(havel_mod_clipboardmgr PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_ui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_file_automator_gui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_system_monitor_gui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  
  add_havel_module_plugin(screenshot ${CMAKE_SOURCE_DIR}/src/modules/screenshot/ScreenshotModule.cpp EXTRA_DEFS HAVE_QT_EXTENSION)
  add_havel_module_plugin(screenshot_gui ${CMAKE_SOURCE_DIR}/src/modules/screenshot_gui/ScreenshotGuiModule.cpp EXTRA_DEFS HAVE_QT_EXTENSION)
  target_include_directories(havel_mod_screenshot PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_screenshot_gui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  # The Qt screenshot backend symbols are weak inline definitions in Qt 6
  # headers; link the imported Qt targets or the plugin loads with
  # "undefined symbol: QCoreApplication::self".
  target_link_libraries(havel_mod_screenshot PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets)
  target_link_libraries(havel_mod_screenshot_gui PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets)
  target_include_directories(havel_mod_clipboardmgr PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_ui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_file_automator_gui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
  target_include_directories(havel_mod_system_monitor_gui PRIVATE ${_qt_core_inc} ${_qt_gui_inc} ${_qt_widgets_inc})
endif()

# ==============================================================================
# PRUNE ORPHAN MODULE PLUGINS
# ==============================================================================
# A plugin .so whose target is no longer configured survives in the modules
# output dir forever (nothing else removes it), and the loader then rejects it
# on the build-id check - so the module is silently dead with a message that
# points at "rebuild the module", which is impossible because no target exists.
# Observed: a reconfigure in which lua5.4/python3-embed were not found left
# havel_mod_lua.so and havel_mod_python.so stranded while the host and the
# other 48 plugins were rebuilt with a new build id (the entry in
# docs/known-issues/stale-module-plugin-survives-reconfigure.md).
if(ENABLE_MODULE_PLUGINS AND ENABLE_HAVEL_LANG)
  file(GLOB _havel_plugin_sos "${MODULE_PLUGIN_OUTPUT_DIR}/havel_mod_*.so")
  if(_havel_plugin_sos)
    # Orphans only. Never seed this with target NAMES - file(REMOVE) would
    # treat them as paths relative to the build dir and, worse, mixing names
    # and paths is what made an earlier version of this prune legitimate
    # plugins. Collect full paths, remove only those.
    set(HAVEL_MODULE_PLUGIN_PRUNE_LIST "")
    foreach(_so ${_havel_plugin_sos})
      cmake_path(GET _so FILENAME _so_name)
      # Strip the trailing .so to get the target name. Do it with
      # string(REGEX REPLACE): cmake_path(REMOVE_EXTENSION) matches the LAST
      # dot, and a target name may legitimately contain none, so the naive
      # call leaves "havel_mod_app.so" intact and the TARGET check then fails
      # for every file - which deletes every plugin, not just orphans.
      string(REGEX REPLACE "\\.so$" "" _so_name "${_so_name}")
      # A target is only "configured" if it exists now; checking TARGET rather
      # than the name list keeps this correct if a plugin is renamed or a
      # helper call is added inside a conditional that did not fire.
      if(NOT TARGET ${_so_name})
        list(APPEND HAVEL_MODULE_PLUGIN_PRUNE_LIST "${_so}")
      endif()
    endforeach()
    unset(_havel_plugin_sos)
  endif()
  # Remove after the loop, never during: removing a file that is still
  # referenced would fail mid-enumeration on some platforms.
  if(HAVEL_MODULE_PLUGIN_PRUNE_LIST)
    file(REMOVE ${HAVEL_MODULE_PLUGIN_PRUNE_LIST})
    foreach(_p ${HAVEL_MODULE_PLUGIN_PRUNE_LIST})
      cmake_path(GET _p FILENAME _p_name)
      message(STATUS "pruned orphan module plugin: ${_p_name} (no target configured in this build)")
    endforeach()
  endif()
endif()

# Export symbols from main executable so plugins can resolve them
set_target_properties(havel PROPERTIES
  ENABLE_EXPORTS ON
)
target_link_options(havel PRIVATE ${HAVEL_EXPORT_DYNAMIC})
# -fvisibility=hidden + --gc-sections strips VM symbols that .so plugins need.
# Remove gc-sections so dlopen(RTLD_NOW) can resolve them at runtime.
target_link_options(havel PRIVATE ${HAVEL_NO_GC_SECTIONS})
endif()

# Dedicated AOT core runtime shim (lean entrypoint surface for --profile core).
if(ENABLE_HAVEL_LANG)
    # havel_runtime / havel_compiler already carry POSITION_INDEPENDENT_CODE
    # and INTERPROCEDURAL_OPTIMIZATION OFF (set where the split is defined);
    # the shim reuses havel_lang_core and matches them.

    add_library(havel_aot_core_shim STATIC
        src/havel-lang/runtime/AotCoreShim.cpp
        src/havel-lang/runtime/CoreRuntimeExports.cpp
    )
    target_include_directories(havel_aot_core_shim PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(havel_aot_core_shim PRIVATE
        havel_lang_core
    )
    set_target_properties(havel_aot_core_shim PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION OFF
    )
    target_compile_options(havel_aot_core_shim PRIVATE ${HAVEL_NO_LTO_FLAG})
endif()

# ==============================================================================
# TEST EXECUTABLES (CONDITIONAL)
# ==============================================================================
if(ENABLE_TESTS AND GTest_FOUND AND TEST_SOURCES)
    foreach(test_file ${TEST_SOURCES})
        get_filename_component(test_name ${test_file} NAME_WE)

        add_executable(${test_name}
                ${test_file}
                ${CORE_SOURCES}
                ${GUI_SOURCES}
                $<$<NOT:$<BOOL:${ENABLE_MODULE_PLUGINS}>>:${HOST_MODULES_SOURCES}>
                $<$<BOOL:${ENABLE_HAVEL_LANG}>:${HAVEL_LANG_SOURCES}>
        )

        target_include_directories(${test_name} PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/src/include
            ${X11_INCLUDE_DIR}
            ${XI_INCLUDE_DIR}
 ${CURL_INCLUDE_DIRS}
            ${PIPEWIRE_INCLUDE_DIRS}
  ${ALSA_INCLUDE_DIRS}
            $<$<BOOL:${ENABLE_HAVEL_LANG}>:${CMAKE_SOURCE_DIR}/src/havel-lang>
            $<$<BOOL:${ENABLE_LLVM}>:${LLVM_INCLUDE_DIRS}>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:/usr/include/qt6>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:/usr/include/qt6/QtCore>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:/usr/include/qt6/QtWidgets>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:/usr/include/qt6/QtGui>
        )

target_link_libraries(${test_name} PRIVATE
${COMMON_LIBS}
GTest::gtest
            GTest::gtest_main
            Qt6::Test
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:Qt6::Widgets>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:Qt6::Gui>
            havel_extension_runtime
            $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        )

        target_compile_definitions(${test_name} PRIVATE
            RUN_TESTS
            HAVEL_SRC_DIR="${CMAKE_SOURCE_DIR}"
            $<$<NOT:$<BOOL:${ENABLE_HAVEL_LANG}>>:DISABLE_HAVEL_LANG>
            $<$<BOOL:${ENABLE_LLVM}>:HAVEL_ENABLE_LLVM>
            $<$<BOOL:${READLINE_LIB}>:HAVE_READLINE>
            $<$<BOOL:${PIPEWIRE_FOUND}>:HAVE_PIPEWIRE>
            $<$<BOOL:${ALSA_FOUND}>:HAVE_ALSA>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:HAVE_QT_EXTENSION>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_CORE_LIB>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_GUI_LIB>
            $<$<AND:$<BOOL:${QT_BACKEND_AVAILABLE}>,$<BOOL:${ENABLE_QT_UI_BACKEND}>>:QT_WIDGETS_LIB>
        )

 # Add to CTest
 add_test(NAME ${test_name} COMMAND ${test_name})

 if(ENABLE_COVERAGE)
 target_compile_options(${test_name} PRIVATE --coverage)
 target_link_options(${test_name} PRIVATE --coverage)
 endif()
 endforeach()

    # Special GUI test if it exists
    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/TestGUI.cpp" AND ENABLE_QT_UI_BACKEND)
        add_executable(test_gui tests/TestGUI.cpp)

target_link_libraries(test_gui PRIVATE
Qt6::Widgets
            Qt6::Test
            GTest::gtest
            GTest::gtest_main
        )

        target_compile_definitions(test_gui PRIVATE RUN_TESTS)
        add_test(NAME test_gui COMMAND test_gui)
    endif()
endif()

# ==============================================================================
# LIGHTWEIGHT IR/CFG UNIT TEST
# ==============================================================================
# The CFG/IR layer (FunctionBuilder, validate_cfg, flatten_cfg) is self-contained
# and does not depend on the application core, GUI, or LLVM backends. It is
# tested by a dedicated, fast executable that compiles only the IR sources plus
# the test. This intentionally bypasses the whole-application test targets,
# which cannot compile the core sources (they require the generated
# havel_platform.h, absent from that target's include path).
if(ENABLE_TESTS AND GTest_FOUND)
    # Config store save pipeline (serialize -> diff -> backup -> atomic write).
    # Config.c is C; it is compiled as C and linked with its own logger so the
    # test does not drag in the application core.
    add_executable(config_store_test
        tests/config_store_ut.cpp
        src/c/Config.c
        src/c/LoggerC.c
    )
    set_target_properties(config_store_test PROPERTIES C_STANDARD 11)
    target_include_directories(config_store_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/c
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(config_store_test PRIVATE GTest::gtest GTest::gtest_main pthread)
    add_test(NAME config_store_test COMMAND config_store_test)

    add_executable(cfg_pipeline_test
        tests/cfg_pipeline_ut.cpp
        src/havel-lang/compiler/core/FunctionBuilder.cpp
        src/havel-lang/compiler/core/CFG.cpp
        src/havel-lang/compiler/core/BytecodePasses.cpp
        src/havel-lang/compiler/core/RuntimeProfiler.cpp
        src/havel-lang/compiler/incremental/Fingerprint.cpp
        src/havel-lang/compiler/incremental/DependencyGraph.cpp
        src/havel-lang/compiler/incremental/CacheLayer.cpp
        src/havel-lang/compiler/incremental/IncrementalDriver.cpp
    )
    target_include_directories(cfg_pipeline_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/core
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/runtime
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/incremental
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(cfg_pipeline_test PRIVATE cxx_std_23)
    target_link_libraries(cfg_pipeline_test PRIVATE GTest::gtest GTest::gtest_main ${OPENSSL_LIBRARIES} crypto)
    add_test(NAME cfg_pipeline_test COMMAND cfg_pipeline_test)

    # Query-system unit tests (TODO.md Phase 1: Query System Foundation).
    # QuerySystem.hpp is header-only: the test compiles standalone.
    add_executable(query_system_test
        tests/query_system_ut.cpp
    )
    target_include_directories(query_system_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/core
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(query_system_test PRIVATE cxx_std_23)
    target_link_libraries(query_system_test PRIVATE GTest::gtest GTest::gtest_main)
    add_test(NAME query_system_test COMMAND query_system_test)

    # sleepUntil() target parsing (docs/specs/Havel.md "Available Globals").
    # Self-contained: the parser only needs std, so this test links neither the
    # application core nor the VM.
    add_executable(sleep_until_parser_test
        tests/sleep_until_parser_ut.cpp
        src/havel-lang/compiler/vm/SleepUntilParser.cpp
    )
    target_include_directories(sleep_until_parser_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/vm
    )
    target_compile_features(sleep_until_parser_test PRIVATE cxx_std_23)
    target_link_libraries(sleep_until_parser_test PRIVATE GTest::gtest GTest::gtest_main)
    add_test(NAME sleep_until_parser_test COMMAND sleep_until_parser_test)

# Orphaned `else` after an unbraced if-body must be a parse error, not a
    # silently mis-ordered else body. Parser-only: compiles the same
    # lexer+parser source set as the LSP target, so it links neither app core
    # nor VM.
    add_executable(parser_orphan_else_test
        tests/parser_orphan_else_ut.cpp
        src/havel-lang/ast/AST.cpp
        src/havel-lang/lexer/Lexer.cpp
        src/havel-lang/parser/Parser.cpp
        src/havel-lang/tools/ShellTranslate.cpp
        src/core/io/KeyMap.cpp
        src/c/LoggerC.c
        src/c/Config.c
        src/dl/Loader.c
    )
    target_include_directories(parser_orphan_else_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(parser_orphan_else_test PRIVATE cxx_std_23)
    target_link_libraries(parser_orphan_else_test PRIVATE GTest::gtest GTest::gtest_main fmt::fmt nlohmann_json::nlohmann_json)
    add_test(NAME parser_orphan_else_test COMMAND parser_orphan_else_test)

    # Companion to parser_orphan_else_test: covers the other silent
    # ExpressionStatement{nullptr} family -- top-level closing delimiters.
    add_executable(parser_unmatched_delimiter_test
        tests/parser_unmatched_delimiter_ut.cpp
        src/havel-lang/ast/AST.cpp
        src/havel-lang/lexer/Lexer.cpp
        src/havel-lang/parser/Parser.cpp
        src/havel-lang/tools/ShellTranslate.cpp
        src/core/io/KeyMap.cpp
        src/c/LoggerC.c
        src/c/Config.c
        src/dl/Loader.c
    )
    target_include_directories(parser_unmatched_delimiter_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(parser_unmatched_delimiter_test PRIVATE cxx_std_23)
    target_link_libraries(parser_unmatched_delimiter_test PRIVATE GTest::gtest GTest::gtest_main fmt::fmt nlohmann_json::nlohmann_json)
    add_test(NAME parser_unmatched_delimiter_test COMMAND parser_unmatched_delimiter_test)

    # C-ABI value conversion round-trips (HavelValue <-> VM Value). The
    # qt.*/gtk.* extension wrappers depend on these; before the C-API
    # restoration strings/handles/arrays/objects silently degraded to null.
    # Links havel_lang for VM + HavelAPI.cpp + HavelValue.cpp; the suite
    # runs under ASan+LSan so refcount imbalance fails the test.
    add_executable(capi_value_conversion_test
        tests/capi_value_conversion_ut.cpp
    )
    target_include_directories(capi_value_conversion_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/extensions
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(capi_value_conversion_test PRIVATE cxx_std_23)
    # havel_core and havel_lang have a symbol cycle (EventListener ->
    # ExecutionEngine and back), so they must be grouped like the main
    # binary links them.
    target_link_libraries(capi_value_conversion_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END})
    add_test(NAME capi_value_conversion_test COMMAND capi_value_conversion_test)

    # IO::ParseKeyString - the pure tokenizer behind io.send's key syntax.
    # Regression cover for the unknown-{word} literal fallback: unknown
    # {word} in a sent string used to be silently swallowed (the token was
    # dropped, reading back as the string having been "interpolated");
    # fromBraces now marks brace-form tokens so the sender types the literal
    # text when the name resolves to no known key.
    add_executable(io_key_parse_test
        tests/io_key_parse_ut.cpp
    )
    target_include_directories(io_key_parse_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_key_parse_test PRIVATE cxx_std_23)
    target_link_libraries(io_key_parse_test PRIVATE
        # gtest_main has to precede the havel archives, same reason as
        # pixel_provider_test below. The three havel archives reference each
        # other cyclically (havel_core's EventBridge/FileWatcher call into
        # havel_runtime's EventRuntime), so all three must be in one group;
        # havel_lang alone leaves those unresolved when core is scanned last.
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_key_parse_test COMMAND io_key_parse_test)

    # evdev SYN_DROPPED resync - the hotkeys-stop-being-detected-under-
    # load fix. The kernel drops a window of events when the per-device
    # evdev buffer overflows (starved reader under high load) and marks
    # it with EV_SYN/SYN_DROPPED; without a resync, tracked key state
    # diverges from kernel truth and modifier-dependent hotkeys stop
    # matching. Headless-safe: uses a private uinput keyboard, no X
    # server, no real /dev/input grab.
    add_executable(evdev_syndropped_resync_test
        tests/evdev_syndropped_resync_ut.cpp
    )
    target_include_directories(evdev_syndropped_resync_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(evdev_syndropped_resync_test PRIVATE cxx_std_23)
    target_link_libraries(evdev_syndropped_resync_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME evdev_syndropped_resync_test COMMAND evdev_syndropped_resync_test)

    # evdev hotplug retry/reattach - unplug/replug must not permanently
    # kill hotkeys. Drives AttachDevice with injected capability answers
    # (no hardware, no /dev/uinput, no root).
    add_executable(evdev_hotplug_retry_test
        tests/evdev_hotplug_retry_ut.cpp
    )
    target_include_directories(evdev_hotplug_retry_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(evdev_hotplug_retry_test PRIVATE cxx_std_23)
    target_link_libraries(evdev_hotplug_retry_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME evdev_hotplug_retry_test COMMAND evdev_hotplug_retry_test)

    # X11 active-window async refresh - the gate must never block the
    # input thread on X11 latency. No X server needed (injected worker).
    add_executable(x11_gate_nonblocking_test
        tests/x11_gate_nonblocking_ut.cpp
    )
    target_include_directories(x11_gate_nonblocking_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(x11_gate_nonblocking_test PRIVATE cxx_std_23)
    target_link_libraries(x11_gate_nonblocking_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME x11_gate_nonblocking_test COMMAND x11_gate_nonblocking_test)

    # havel::ModifierMasks and IO::ParseModifiersAndFlags - ONE modifier bit
    # layout for every backend.
    #
    # The defect: the non-evdev branch of ParseModifiersAndFlags() produced
    # ModifierMasks (SHIFT on bit 0, CONTROL on bit 1), while the evdev
    # branch produced the bits inline (ctrl on bit 0, shift on bit 1) - and
    # the hotkey matchers read the evdev layout. On the X11 path the two
    # layouts disagreed, so a Ctrl hotkey was matched as if it required
    # Shift, and a Shift hotkey as if it required Ctrl.
    add_executable(io_modifier_layout_test
        tests/io_modifier_layout_ut.cpp
    )
    target_include_directories(io_modifier_layout_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_modifier_layout_test PRIVATE cxx_std_23)
    target_link_libraries(io_modifier_layout_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_modifier_layout_test COMMAND io_modifier_layout_test)

    # IO::selectGrabsToRetry - the rule that picks which hotkeys get their
    # OS-level key grab re-attempted. A failed X11 grab (BadAccess: another
    # X client owns the key, or holds an active keyboard grab) used to be
    # swallowed: IO::GrabHotkey discarded the grab result and reported
    # success, so the binding looked armed while the X server held no grab
    # for it, and nothing ever retried it. The hotkey then stayed dead for
    # the rest of the process lifetime.
    add_executable(io_hotkey_grab_retry_test
        tests/io_hotkey_grab_retry_ut.cpp
    )
    target_include_directories(io_hotkey_grab_retry_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_hotkey_grab_retry_test PRIVATE cxx_std_23)
    target_link_libraries(io_hotkey_grab_retry_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_hotkey_grab_retry_test COMMAND io_hotkey_grab_retry_test)

    # havel::GrabMaskVariants - the rule that decides which X11 modifier
    # masks a hotkey is grabbed under. The lock bits (CapsLock / NumLock)
    # were OR-ed into the base mask by ToPlatformMask() and the variant
    # expansion was applied on top, so the "no lock modifier" variant was
    # unreachable: it was never grabbed, never ungrabbed, and the removed
    # hotkey left a stale grab on the X server that kept stealing the key
    # from every other application.
    add_executable(io_x11_grab_mask_variants_test
        tests/io_x11_grab_mask_variants_ut.cpp
    )
    target_include_directories(io_x11_grab_mask_variants_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_x11_grab_mask_variants_test PRIVATE cxx_std_23)
    target_link_libraries(io_x11_grab_mask_variants_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_x11_grab_mask_variants_test COMMAND io_x11_grab_mask_variants_test)

    # havel::X11StateToAbstractMask - the conversion from an X11 event state
    # to the platform-neutral ModifierMasks layout.
    #
    # The defect: the (now removed) X11HotkeyMonitor compared the X11 event
    # state DIRECTLY against hotkey.modifiers. The X11 state uses the
    # server's modifier bits (Shift=0, Lock=1, Control=2, Mod1=3) while
    # ModifierMasks uses the evdev bits (Ctrl=0, Shift=1, Alt=2, Meta=3).
    # The layouts are not interchangeable, so such a comparison could never
    # match a hotkey that carries a modifier.
    #
    # The conversion now lives in one shared function used by every X11
    # consumer, so the layouts cannot drift apart again.
    add_executable(io_x11_state_mask_test
        tests/io_x11_state_mask_ut.cpp
    )
    target_include_directories(io_x11_state_mask_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_x11_state_mask_test PRIVATE cxx_std_23)
    target_link_libraries(io_x11_state_mask_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_x11_state_mask_test COMMAND io_x11_state_mask_test)

    # havel::X11IOBackend::Cleanup - the exit-cleanup ordering guard. Exit
    # cleanup runs DisplayManager::Close() (XCloseDisplay) BEFORE
    # IO::cleanup() reaches the backend, which still held the freed Display*
    # and died in XSync <- _XReply (coredump 3006494, REPL exit). The guard
    # skips all X protocol traffic once DisplayManager no longer owns a
    # display. The test runs that post-close state with a deliberately bogus
    # Display*: the pre-fix code faults, the guarded code is a no-op.
    add_executable(io_x11_exit_cleanup_order_test
        tests/io_x11_exit_cleanup_order_ut.cpp
    )
    target_include_directories(io_x11_exit_cleanup_order_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_x11_exit_cleanup_order_test PRIVATE cxx_std_23)
    target_link_libraries(io_x11_exit_cleanup_order_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_x11_exit_cleanup_order_test COMMAND io_x11_exit_cleanup_order_test)

    # havel::X11IOBackend::Cleanup - the exit-cleanup ORDER was not enough.
    # The order guard tested DisplayManager::IsInitialized(), a plain read of
    # a static pointer with no synchronisation, while DisplayManager::Close()
    # frees the connection on whichever thread called havel::exit() (the
    # REPL's event-pump thread). The close could land between the check and
    # the XSync, and the request then ran against freed memory - SIGSEGV in
    # _XReply (coredump 3006494, 2026-11-27, REPL exit). The display mutex
    # makes the check-then-use sequence atomic with respect to the close.
    add_executable(io_x11_exit_cleanup_race_test
        tests/io_x11_exit_cleanup_race_ut.cpp
    )
    target_include_directories(io_x11_exit_cleanup_race_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_x11_exit_cleanup_race_test PRIVATE cxx_std_23)
    target_link_libraries(io_x11_exit_cleanup_race_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_x11_exit_cleanup_race_test COMMAND io_x11_exit_cleanup_race_test)

    # havel::runExitCleanups - the cleanup ORDER was the defect, not the
    # guards. The exit path registers the owner of the X connection
    # (DisplayManager::Close) before its users (IO::cleanup), and running
    # the cleanups in registration order freed the connection while the
    # users still held a Display* - the process died in _XReply:
    #
    #   runExitCleanups -> IO::cleanup -> X11IOBackend::Cleanup
    #                    -> XSync -> _XReply   (SIGSEGV)
    #
    # That is the stack in the user's REPL coredump (2026-11-22) and in
    # coredump 3006494 (2026-11-27). The fix runs the cleanups in reverse
    # registration order (LIFO): the users unwind first, the owner frees
    # the connection last. The test states that rule directly, so it is
    # checked on every machine and needs no X server.
    add_executable(exit_cleanup_order_test
        tests/exit_cleanup_order_ut.cpp
    )
    target_include_directories(exit_cleanup_order_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(exit_cleanup_order_test PRIVATE cxx_std_23)
    target_link_libraries(exit_cleanup_order_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME exit_cleanup_order_test COMMAND exit_cleanup_order_test)

    # havel::IO - the exit cleanup used a raw `this` and outlived the
    # object. IO::ensureBackend() registered
    #
    #     registerExitCleanup([this]() { cleanup(); });
    #
    # capturing the IO's raw address, but the exit cleanup runs AFTER the
    # normal shutdown destroyed the IO (the Havel instance releases its
    # shared_ptr in Havel::cleanup()). runExitCleanups() then called
    # IO::cleanup() on freed memory - a use-after-free whose body stops
    # the EventListener, ungrabs X11 devices and calls XSync through the
    # backend.
    #
    # The bug was hidden by the cleanup order: under FIFO the IO cleanup
    # ran while the object was still alive. The LIFO fix for the X
    # connection moved it to after the object died and exposed the
    # use-after-free. The fix resolves the IO through a per-instance
    # liveness token that ~IO drops, so the cleanup no-ops once the
    # object is gone.
    add_executable(io_exit_cleanup_lifetime_test
        tests/io_exit_cleanup_lifetime_ut.cpp
    )
    target_include_directories(io_exit_cleanup_lifetime_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_exit_cleanup_lifetime_test PRIVATE cxx_std_23)
    target_link_libraries(io_exit_cleanup_lifetime_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_exit_cleanup_lifetime_test COMMAND io_exit_cleanup_lifetime_test)


    # havel::ShouldRetrySelectInput - the rule that decides whether the X11
    # adapter re-requests the root window event subscription. The X server
    # refuses XSelectInput on the root window (BadAccess) while another
    # client holds an active keyboard or pointer grab, and the refusal
    # means the client receives no key events at all. The cause is
    # transient, but the adapter used to ask once in Init() and never
    # again, so one refusal at startup left the process deaf for its whole
    # lifetime.
    add_executable(io_x11_select_input_retry_test
        tests/io_x11_select_input_retry_ut.cpp
    )
    target_include_directories(io_x11_select_input_retry_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(io_x11_select_input_retry_test PRIVATE cxx_std_23)
    target_link_libraries(io_x11_select_input_retry_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME io_x11_select_input_retry_test COMMAND io_x11_select_input_retry_test)

    # Drift guard for the three token-name registries: TokenType enum ->
    # TOKEN_TYPE_NAMES (TokenTypeNames.hpp) -> TID map (modules/lang/
    # lexer.hv). _nativeTokenize falls back to "Unknown" for an enum member
    # with no table row, and tokenize() then tags the token tid=null, which
    # reaches the Pratt binding-power lookup as a null object key (the
    # `emit` regression). Pure header test.
    add_executable(token_type_names_drift_test
        tests/token_type_names_drift_ut.cpp
    )
    target_include_directories(token_type_names_drift_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
    )
    target_compile_definitions(token_type_names_drift_test PRIVATE
        LEXER_HV_PATH="${CMAKE_SOURCE_DIR}/modules/lang/lexer.hv")
    target_compile_features(token_type_names_drift_test PRIVATE cxx_std_23)
    target_link_libraries(token_type_names_drift_test PRIVATE GTest::gtest GTest::gtest_main)
    add_test(NAME token_type_names_drift_test COMMAND token_type_names_drift_test)

    # Bytecode-cache source identity: the writer must stamp the text it
    # compiled, and the reader must report WHY it refused an entry. A
    # source-identity mismatch used to be reported as "entry-unreadable",
    # which points at an IO problem that is not there.
    add_executable(bytecode_cache_identity_test
        tests/bytecode_cache_identity_ut.cpp
    )
    target_include_directories(bytecode_cache_identity_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/core
        ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/runtime
        ${CMAKE_SOURCE_DIR}/src/havel-lang/runtime
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(bytecode_cache_identity_test PRIVATE cxx_std_23)
    target_link_libraries(bytecode_cache_identity_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME bytecode_cache_identity_test COMMAND bytecode_cache_identity_test)

    # The script-source join rule. The launcher used to append a newline to
    # EVERY file it read, so a single script's compiled text was one byte
    # longer than the file on disk - and the bytecode cache validates an
    # entry against the exact text it would compile, so the entry the
    # compile wrote could never be served. The rule lives in one header so
    # the launcher and this test cannot drift apart.
    add_executable(script_source_join_test
        tests/script_source_join_ut.cpp
    )
    target_include_directories(script_source_join_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/core/init
        ${CMAKE_SOURCE_DIR}/include
    )
    target_compile_features(script_source_join_test PRIVATE cxx_std_23)
    target_link_libraries(script_source_join_test PRIVATE
        GTest::gtest GTest::gtest_main
    )
    add_test(NAME script_source_join_test COMMAND script_source_join_test)

    # Screen-provider seam behind PixelAutomation. This test deliberately does
    # NOT link havel_gui: the whole point of the extraction is that the core
    # resolves on its own, so the link is part of what it verifies.
    add_executable(pixel_provider_test
        tests/pixel_provider_ut.cpp
    )
    target_compile_features(pixel_provider_test PRIVATE cxx_std_23)
    target_compile_definitions(pixel_provider_test PRIVATE
        $<$<BOOL:${OpenCV_FOUND}>:HAVE_OPENCV>
    )
    target_include_directories(pixel_provider_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(pixel_provider_test PRIVATE
        # gtest_main has to precede the havel archives: havel_lang contains
        # src/havel-lang/tools/HppCompiler.cpp, which defines its own main, and
        # with the archives first the linker resolves main from that instead.
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME pixel_provider_test COMMAND pixel_provider_test)

    # Headless gate must hold on the HAVEL_HEADLESS env flag alone, without
    # depending on SetHeadlessMode() having been called first. Regression cover
    # for IO::ensureBackend()'s call_once ordering and DisplayManager's ":0"
    # fallback, both of which could reach the live session.
    add_executable(headless_sandbox_test
        tests/headless_sandbox_ut.cpp
    )
    target_compile_features(headless_sandbox_test PRIVATE cxx_std_23)
    target_include_directories(headless_sandbox_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(headless_sandbox_test PRIVATE
        # gtest_main has to precede the havel archives, same reason as
        # pixel_provider_test above.
        GTest::gtest GTest::gtest_main
        # This test drives DisplayManager and IO::ensureBackend(), which reach
        # UIBridge and from there HostModules.cpp.o. That member constructs
        # PixelAutomationService under HAVE_QT_EXTENSION, and the class lives in
        # havel_gui. Release hides the resulting undefined reference behind
        # -O3 -flto=thin -Wl,--gc-sections; an -O0 build does not, so the link
        # fails there. Link havel_gui under the same condition the executables
        # use (_LIBS) so the dependency is satisfied in every configuration.
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core
        $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui>
        ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME headless_sandbox_test COMMAND headless_sandbox_test)

    # Gamma-ramp brightness readback. extractBrightnessFromGammaRamp() read
    # the ramp's middle index, which is exactly half the applied value for the
    # linear ramp the set path writes -- and brightness.increase() is
    # read-then-write, so the underread dimmed the display on first press.
    add_executable(brightness_ramp_test
        tests/brightness_ramp_ut.cpp
    )
    target_compile_features(brightness_ramp_test PRIVATE cxx_std_23)
    target_include_directories(brightness_ramp_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(brightness_ramp_test PRIVATE
        # gtest_main has to precede the havel archives, same reason as
        # pixel_provider_test above.
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME brightness_ramp_test COMMAND brightness_ramp_test)

    # Clipboard-backend registry seam behind Clipboard. Same shape as
    # pixel_provider_test: no havel_gui, so the link is part of what it
    # verifies.
    add_executable(clipboard_backend_test
        tests/clipboard_backend_ut.cpp
    )
    target_compile_features(clipboard_backend_test PRIVATE cxx_std_23)
    target_include_directories(clipboard_backend_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(clipboard_backend_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME clipboard_backend_test COMMAND clipboard_backend_test)

    # UI-backend shutdown path. The launcher's shutdown callback used to
    # call the pure-virtual quitEventLoop through a possibly-null backend,
    # which aborted the process with "pure virtual method called" while
    # tearing down after a script error. This drives the production helper
    # (quitEventLoopIfAlive) that the callback now uses.
    add_executable(ui_backend_shutdown_test
        tests/ui_backend_shutdown_ut.cpp
    )
    target_compile_features(ui_backend_shutdown_test PRIVATE cxx_std_23)
    target_include_directories(ui_backend_shutdown_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/havel-lang
        ${CMAKE_SOURCE_DIR}/src/include
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(ui_backend_shutdown_test PRIVATE
        GTest::gtest GTest::gtest_main
        ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
        ${HAVEL_LINK_GROUP_BEGIN}
        ${COMMON_LIBS}
        $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
        ${HAVEL_LINK_GROUP_END}
    )
    add_test(NAME ui_backend_shutdown_test COMMAND ui_backend_shutdown_test)

    # Direct Xlib UI backend. The fixture starts a private Xvfb so window
    # creation, drawing, and injected widget events never touch the user's
    # display or require Qt/GTK/ImGui.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ENABLE_HEADLESS)
        add_executable(native_backend_test
            tests/native_backend_ut.cpp
        )
        target_compile_features(native_backend_test PRIVATE cxx_std_23)
        target_include_directories(native_backend_test PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/havel-lang
            ${CMAKE_SOURCE_DIR}/src/include
            ${CMAKE_SOURCE_DIR}/include
            ${X11_INCLUDE_DIR}
        )
        target_link_libraries(native_backend_test PRIVATE
            GTest::gtest GTest::gtest_main
            ${HAVEL_LINK_GROUP_BEGIN} havel_runtime havel_compiler havel_core ${HAVEL_LINK_GROUP_END}
            ${HAVEL_LINK_GROUP_BEGIN}
            ${COMMON_LIBS}
            $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
            ${HAVEL_LINK_GROUP_END}
        )
        add_test(NAME native_backend_test COMMAND native_backend_test)
    endif()
endif()

# ==============================================================================
# CRANELIFT BACKEND PROTOTYPE (TODO #24 / section 42 step 15)
# ==============================================================================
# Opt-in: builds the Rust staticlib (requires cargo; CARGO_HOME must be
# writable) and a C test driver that verifies the hclb_* C ABI against the
# C++ Value NaN-boxing, then compiles and executes int-subset functions
# through Cranelift.
if(ENABLE_CRANELIFT AND ENABLE_HAVEL_LANG)
    find_program(CARGO_EXECUTABLE cargo)
    if(NOT CARGO_EXECUTABLE)
        message(WARNING "ENABLE_CRANELIFT=ON but cargo not found; prototype disabled")
    else()
        set(CRANELIFT_DIR ${CMAKE_SOURCE_DIR}/src/havel-lang/compiler/cranelift-backend)
        set(CRANELIFT_BUILD_DIR ${CMAKE_CURRENT_BINARY_DIR}/cranelift-backend)
        # Cargo invocations need a writable CARGO_HOME: default to the user's
        # home, fall back to a build-dir one when it is read-only.
        # Cargo needs a writable CARGO_HOME: prefer the environment, fall
        # back to the user's home, last resort a build-local directory.
        if(DEFINED ENV{CARGO_HOME})
            set(CRANELIFT_CARGO_HOME "$ENV{CARGO_HOME}")
        elseif(DEFINED ENV{HOME})
            set(CRANELIFT_CARGO_HOME "$ENV{HOME}/.cargo")
        else()
            set(CRANELIFT_CARGO_HOME "${CRANELIFT_BUILD_DIR}/cargo-home")
        endif()
        file(GLOB CRANELIFT_RUST_SOURCES ${CRANELIFT_DIR}/src/*.rs)
        add_custom_command(
            OUTPUT ${CRANELIFT_BUILD_DIR}/libhavel_cranelift_backend.a
            COMMAND ${CMAKE_COMMAND} -E env
                    CARGO_HOME=${CRANELIFT_CARGO_HOME}
                    ${CARGO_EXECUTABLE} build --release
                        --manifest-path ${CRANELIFT_DIR}/Cargo.toml
                        --target-dir ${CRANELIFT_BUILD_DIR}
            COMMAND ${CMAKE_COMMAND} -E copy
                    ${CRANELIFT_BUILD_DIR}/release/libhavel_cranelift_backend.a
                    ${CRANELIFT_BUILD_DIR}/libhavel_cranelift_backend.a
            DEPENDS ${CRANELIFT_RUST_SOURCES} ${CRANELIFT_DIR}/Cargo.toml
            WORKING_DIRECTORY ${CRANELIFT_DIR}
            COMMENT "Building Cranelift backend prototype (Rust staticlib)"
            VERBATIM
        )
        add_custom_target(cranelift_backend_lib
            DEPENDS ${CRANELIFT_BUILD_DIR}/libhavel_cranelift_backend.a)

        # Wire the Rust staticlib into the VM so the TieredBackend can
        # construct the Cranelift tier-1 backend (HAVEL_ENABLE_CRANELIFT).
        target_link_libraries(havel_runtime PRIVATE
            ${CRANELIFT_BUILD_DIR}/libhavel_cranelift_backend.a
            ${CMAKE_DL_LIBS})
        add_dependencies(havel_runtime cranelift_backend_lib)

        if(ENABLE_TESTS)
        add_executable(cranelift_proto_driver
            tests/cranelift_proto_driver.cpp
        )
        add_dependencies(cranelift_proto_driver cranelift_backend_lib)
        target_include_directories(cranelift_proto_driver PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/havel-lang
        )
        target_compile_definitions(cranelift_proto_driver PRIVATE
            HAVEL_ENABLE_CRANELIFT)
        target_compile_features(cranelift_proto_driver PRIVATE cxx_std_23)
        target_link_libraries(cranelift_proto_driver PRIVATE
            ${CRANELIFT_BUILD_DIR}/libhavel_cranelift_backend.a
            # The shim links havel_lang_core, which drags in the whole
            # language runtime and havel_core; complete the link with the
            # definitions those reference (gui managers via HAVE_QT_EXTENSION,
            # the ORC JIT in havel_lang) or the prototype driver cannot link.
            # Explicit order matters for the single-pass archive scan:
            # referents (lang_core, havel_core) must precede the archives
            # that define what they need (havel_runtime, havel_compiler,
            # havel_gui). CMake dedups repeats, so these explicit positions
            # also win over the shim's transitive expansion.
            # havel_gui exists only in Qt UI backend builds — headless crane
            # configs must not ask the linker for it (same guard as
            # hpp_proto_test below).
            havel_aot_core_shim
            havel_lang_core
            havel_core
            havel_runtime
            havel_compiler
            $<$<BOOL:${ENABLE_QT_UI_BACKEND}>:havel_gui>
            ${COMMON_LIBS}
            $<$<BOOL:${ENABLE_LLVM}>:${LLVM_LIBS}>
            ${CMAKE_DL_LIBS}
        )
        add_test(NAME cranelift_proto_driver COMMAND cranelift_proto_driver)
        endif()
    endif()
endif()

# ==============================================================================
# TEST SANDBOXING
# ==============================================================================
# Every ctest process must be inert against the display and input devices, even
# when it is a bare gtest binary that never goes through hvtest's
# script_runner. Two layers:
#   1. HAVEL_HEADLESS=1 makes DisplayManager::Initialize(), the IO backend, the
#      WindowManager and the Qt application guards no-ops.
#   2. Unsetting the display/session variables means XOpenDisplay(NULL) cannot
#      fall back to ":0" on a machine that happens to have an X server running,
#      so a missed guard degrades to a harmless failure instead of a real
#      connection to the user's session.
# Applied as a single pass over the collected test list so a newly added
# add_test() cannot accidentally escape the sandbox.
get_property(_havel_all_tests DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY TESTS)
if(_havel_all_tests)
  set_tests_properties(${_havel_all_tests} PROPERTIES ENVIRONMENT
    "HAVEL_HEADLESS=1;DISPLAY=;WAYLAND_DISPLAY=;XAUTHORITY=;XDG_SESSION_TYPE=;QT_QPA_PLATFORM=offscreen"
  )
  unset(_havel_all_tests)
endif()

# ==============================================================================
# SANITIZERS FOR THE TEST EXECUTABLES
# ==============================================================================
# The sanitizer flags above are applied with target_compile_options(havel
# PRIVATE ...), so they reach the havel binary ONLY. Every gtest
# executable was built WITHOUT instrumentation, which means:
#
#   - a use-after-free in a test's code path is invisible: the test
#     reads freed memory and the freed bytes still look plausible;
#   - a heap corruption in a test is invisible: no "tcache_thread_
#     shutdown(): unaligned tcache chunk detected";
#   - a mutation check that claims "ASAN caught it" is a claim about a
#     binary that had no ASAN in it.
#
# That is not hypothetical: the IO exit-cleanup use-after-free test
# passed against the BROKEN code for exactly this reason - the freed IO
# object still had a readable backendInitialized_ flag, so cleanup()
# returned early and nothing observable happened.
#
# Apply the same flags to every test target, so the tests can actually
# observe the defects they are written for.
if(ENABLE_TESTS AND CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WINDOWS AND NOT ENABLE_TSAN)
  if(ENABLE_ASAN OR ENABLE_UBSAN)
    # SANITIZE_FLAGS_JOINED is computed in the block above.
    #
    # The TESTS property holds test NAMES, and many of those are not
    # executables: "hvtest-smoke" runs hvtest with a flag, and the
    # "-guard" names run a shell script. Applying compile options to
    # those is a configure error. Only the executables this project
    # defines for its own gtest sources get the flags.
    #
    # The list is explicit rather than derived from the TESTS property:
    # a new test that is added to this list is instrumented, and one that
    # is not is visibly absent from it.
    set(_havel_sanitized_targets
      hpp_proto_test
      window_manager_detector_test
      exit_cleanup_order_test
      io_exit_cleanup_lifetime_test
      io_hotkey_grab_retry_test
      io_key_parse_test
      io_modifier_layout_test
      io_x11_exit_cleanup_order_test
      io_x11_exit_cleanup_race_test
      io_x11_grab_mask_variants_test
      io_x11_select_input_retry_test
      io_x11_state_mask_test
      parser_orphan_else_test
      parser_unmatched_delimiter_test
      token_type_names_drift_test
      bytecode_cache_identity_test
      script_source_join_test
      headless_sandbox_test
      brightness_ramp_test
      clipboard_backend_test
      ui_backend_shutdown_test
      pixel_provider_test
      capi_value_conversion_test
      cfg_pipeline_test
      config_store_test
      query_system_test
      sleep_until_parser_test
    )
    # Apply the flags ONE TARGET AT A TIME. Passing a list of targets to
    # target_compile_options()/target_link_options() fails with "called with
    # invalid arguments" in this CMake version - the list is not expanded
    # into separate target arguments the way the single-target form
    # expects. The per-target loop is the form that works.
    set(_havel_sanitized_count 0)
    foreach(_t ${_havel_sanitized_targets})
      if(TARGET ${_t})
        get_target_property(_t_type ${_t} TYPE)
        if(NOT _t_type STREQUAL "INTERFACE_LIBRARY")
          target_compile_options(${_t} PRIVATE
            -fsanitize=${SANITIZE_FLAGS_JOINED} -fno-omit-frame-pointer -g)
          target_link_options(${_t} PRIVATE
            -fsanitize=${SANITIZE_FLAGS_JOINED})
          # ASan's fixed shadow range overlaps where hardened kernels map
          # large PIE images, so the runtime aborts at startup. Linking
          # non-PIE puts the binary outside the shadow (the same reason as
          # for the havel binary itself).
          if(ENABLE_ASAN)
            target_link_options(${_t} PRIVATE ${HAVEL_NO_PIE_FLAG})
          endif()
          math(EXPR _havel_sanitized_count "${_havel_sanitized_count} + 1")
        endif()
      endif()
    endforeach()
    message(STATUS "Sanitizers ENABLED for ${_havel_sanitized_count} test executables")
    unset(_havel_sanitized_targets)

    # The CORE LIBRARIES have to be instrumented too, not just the test
    # executables. The code under test lives in the libraries, and ASAN
    # only checks the accesses it can see: an uninstrumented library
    # reading freed memory is not checked at all. That is why the IO
    # exit-cleanup use-after-free test passed against the broken code
    # even with an instrumented test binary - the test allocated the IO
    # (checked) but IO::cleanup(), which lives in the uninstrumented
    # library, read the freed object (unchecked).
    #
    # The libraries are instrumented through an INTERFACE target so the
    # flags reach every consumer that links them. Linking the interface
    # target is what brings in the sanitizer runtime; linking only the
    # instrumented library leaves the consumer without the runtime and
    # the link fails on the __asan_* symbols.
    add_library(havel_sanitized INTERFACE)
    target_compile_options(havel_sanitized INTERFACE
      -fsanitize=${SANITIZE_FLAGS_JOINED} -fno-omit-frame-pointer -g)
    target_link_options(havel_sanitized INTERFACE
      -fsanitize=${SANITIZE_FLAGS_JOINED})
    # ASan's fixed shadow range overlaps where hardened kernels map large
    # PIE images, so the runtime aborts at startup. Linking non-PIE puts
    # the binary outside the shadow (the same reason as for the havel
    # binary itself).
    if(ENABLE_ASAN)
      target_link_options(havel_sanitized INTERFACE ${HAVEL_NO_PIE_FLAG})
    endif()

    foreach(_lib havel_core havel_runtime havel_compiler)
      if(TARGET ${_lib})
        target_link_libraries(${_lib} PUBLIC havel_sanitized)
      endif()
    endforeach()
    message(STATUS "Sanitizers ENABLED for the core libraries")
  endif()
endif()

# ==============================================================================
# INSTALLATION RULES
# ==============================================================================
install(TARGETS havel
  RUNTIME DESTINATION bin
  COMPONENT Runtime
)
# Resolve build-tree/install-tree shared libraries relative to the binary
# instead of via the absolute path CMake bakes into RUNPATH. Without
# $ORIGIN the binary only starts from the exact directory it was linked
# in: move or sync the build tree and every DT_NEEDED lookup fails
# ("error while loading shared libraries: libhavel_ffi_types.so").
set_target_properties(havel PROPERTIES
  INSTALL_RPATH "$ORIGIN:$ORIGIN/../lib"
)

if(TARGET havel-lsp)
install(TARGETS havel-lsp
  RUNTIME DESTINATION bin
  COMPONENT Runtime
)
endif()

if(TARGET hvtest)
install(TARGETS hvtest
    RUNTIME DESTINATION bin
    COMPONENT Runtime
    )
endif()

if(TARGET hpkg)
install(TARGETS hpkg
    RUNTIME DESTINATION bin
    COMPONENT Runtime
    )
endif()

if(TARGET havel_runtime)
    install(TARGETS havel_runtime
        ARCHIVE DESTINATION lib
        COMPONENT Development
    )
endif()

if(TARGET havel_compiler)
    install(TARGETS havel_compiler
        ARCHIVE DESTINATION lib
        COMPONENT Development
    )
endif()

# Install protocol files for development
install(DIRECTORY ${CMAKE_SOURCE_DIR}/protocols/
    DESTINATION share/havel/protocols
    COMPONENT Development
)

# ==============================================================================
# BUILD SUMMARY
# ==============================================================================
message(STATUS "")
message(STATUS "=== HAVEL BUILD CONFIGURATION SUMMARY ===")
message(STATUS "Build type:      ${CMAKE_BUILD_TYPE}")
message(STATUS "Compiler:        ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "C++ Standard:    C++${CMAKE_CXX_STANDARD}")

# Feature status
message(STATUS "")
message(STATUS "=== FEATURES ===")
if(QT_BACKEND_AVAILABLE)
    message(STATUS "GUI (Qt6):       ✓ DYNAMIC EXTENSION (${Qt6_VERSION})")
else()
    message(STATUS "GUI (Qt6):       ✗ Not available")
endif()
if(PIPEWIRE_FOUND)
    message(STATUS "PipeWire:        ✓ ENABLED")
endif()
if(ALSA_FOUND)
    message(STATUS "ALSA:            ✓ ENABLED")
endif()
message(STATUS "X11:             ✓ ENABLED")

if(ENABLE_HAVEL_LANG)
    message(STATUS "Havel Language:  ✓ ENABLED")
else()
    message(STATUS "Havel Language:  ✗ DISABLED")
endif()

if(ENABLE_LLVM)
message(STATUS "LLVM JIT: ✓ ENABLED (${LLVM_PACKAGE_VERSION})")
else()
message(STATUS "LLVM JIT: ✗ DISABLED")
endif()

if(ENABLE_MODULE_PLUGINS)
message(STATUS "Module Plugins: ✓ ENABLED")
else()
message(STATUS "Module Plugins: ✗ DISABLED")
endif()

 if(ENABLE_TESTS AND GTest_FOUND AND TEST_SOURCES)
 message(STATUS "Tests: ✓ ENABLED")
 elseif(ENABLE_TESTS)
 message(STATUS "Tests: ⚠ REQUESTED BUT GTEST MISSING")
 else()
 message(STATUS "Tests: ✗ DISABLED")
 endif()

 if(ENABLE_COVERAGE)
 message(STATUS "Coverage: ✓ ENABLED (--coverage)")
 else()
 message(STATUS "Coverage: ✗ DISABLED")
 endif()

# Dependency versions
message(STATUS "")
message(STATUS "=== DEPENDENCIES ===")
message(STATUS "Qt6: ${Qt6_VERSION}")
if(ENABLE_LLVM)
    message(STATUS "LLVM:            ${LLVM_PACKAGE_VERSION}")
endif()
if(GTest_FOUND)
    message(STATUS "GTest:           Found")
endif()

# Build targets
message(STATUS "")
message(STATUS "=== BUILD TARGETS ===")
message(STATUS "Main executable: havel")
if(TARGET havel-lsp)
message(STATUS "LSP server: havel-lsp")
endif()
if(TARGET hvtest)
message(STATUS "Test runner: hvtest")
endif()
if(TARGET hpkg)
message(STATUS "Package manager: hpkg")
endif()
if(TARGET havel_runtime)
    message(STATUS "Runtime lib:     libhavel_runtime.a")
    message(STATUS "Compiler lib:    libhavel_compiler.a")
endif()

if(ENABLE_TESTS AND GTest_FOUND AND TEST_SOURCES)
    list(LENGTH TEST_SOURCES test_count)
    message(STATUS "Test executables: ${test_count} tests")
endif()

message(STATUS "")
message(STATUS "Installation prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "=== END CONFIGURATION ===")
message(STATUS "")

# ==============================================================================
# BYTECODE PRECOMPILATION FOR RELEASE (bundles .hvc with install)
# ==============================================================================
if(ENABLE_HAVEL_LANG AND CMAKE_BUILD_TYPE STREQUAL "Release")
    # Precompile standard library modules to bytecode (.hvc) and install them
    # alongside the binary so users get fast startup without JIT compilation.
    #
    # The .hvc files are installed to share/havel/modules/{std,lang} and
    # the runtime loads them from there via the module search path.
    set(HAVEL_STDLIB_SOURCES "${CMAKE_SOURCE_DIR}/modules/std")
    # NOTE: do *not* auto-derive a self-hosted module tree anymore. The former
    # modules/lang content lives at archive/lang/ for reference only; the C++
    # parse pipeline is authoritative.

    # Custom target to compile all .hv modules to .hvc bytecode
    # Uses a helper script since --build only compiles one file at a time
    configure_file(${CMAKE_SOURCE_DIR}/cmake/CompileStdlibBytecode.cmake.in
        ${CMAKE_BINARY_DIR}/CompileStdlibBytecode.cmake @ONLY)
    add_custom_target(compile-stdlib-bytecode
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_BINARY_DIR}/CompileStdlibBytecode.cmake
        DEPENDS havel
        COMMENT "Compiling standard library bytecode for release"
        VERBATIM
    )

    # Install precompiled bytecode
    install(DIRECTORY ${CMAKE_BINARY_DIR}/share/havel/modules/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/havel/modules
        COMPONENT Runtime
        FILES_MATCHING PATTERN "*.hvc"
    )

    # Also install source .hv files for debugging (optional, small)
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/modules/std/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/havel/modules/std
        COMPONENT Runtime
        FILES_MATCHING PATTERN "*.hv"
    )
    # NOTE: modules/lang no longer installed — self-hosted path is opt-in only.
    # Install all module directories from source tree that contain .hv files
    # (excluding build-generated and test directories)
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/modules/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/havel/modules
        COMPONENT Runtime
        FILES_MATCHING PATTERN "*.hv"
        PATTERN ".git" EXCLUDE
        PATTERN "build*" EXCLUDE
        PATTERN "*.pyc" EXCLUDE
    )
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/scripts/
        DESTINATION share/havel/scripts
        COMPONENT Runtime
        # Exclude AOT experiment artifacts (ELF .so/.o files poison RPM
        # auto-requires, e.g. scripts/tests/main/test_ranges.so)
        PATTERN "*.so" EXCLUDE
        PATTERN "*.o" EXCLUDE
        PATTERN "*.ll" EXCLUDE
        PATTERN "*.s" EXCLUDE
    )
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/protocols/
        DESTINATION share/havel/protocols
        COMPONENT Runtime
    )

    # Add compile-stdlib-bytecode runs after havel is built (via DEPENDS havel)
    # No add_dependencies(havel ...) to avoid cyclic dependency
endif()

# ==============================================================================
# CPACK PACKAGING (DEB/RPM)
# ==============================================================================
set(CPACK_PACKAGE_NAME "havel")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
set(CPACK_PACKAGE_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
set(CPACK_PACKAGE_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Havel window manager and scripting language")
set(CPACK_PACKAGE_VENDOR "Havel Project")
set(CPACK_PACKAGE_CONTACT "https://github.com/Halffd/Havel")

# Set package file name
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")

# Common dependencies mapped per distro
# Debian/Ubuntu package dependencies (adjust versions per distro release)
set(CPACK_DEBIAN_PACKAGE_DEPENDS
    "libx11-6, libxtst6, libxrandr2, libxinerama1, libxcomposite1, libxi6, libxfixes3, libxdamage1,
     libwayland-client0, libxkbcommon0, libfmt10, libpcre2-8-0, libpcre2-16-0,
     libgl1, libcurl4, libpipewire-0.3-0t64, libasound2t64,
     libtesseract5, libleptonica6, libopencv-core410, libopencv-imgproc410, libopencv-imgcodecs410,
     libreadline8t64, libncurses6, libffi8,
     libqt6core6t64, libqt6gui6, libqt6widgets6, libqt6charts6,
     libllvm18 | libllvm19 | libllvm20 | libllvm21"
)

# Fedora/RHEL package dependencies (RPM) - semicolon-separated for CPack
set(CPACK_RPM_PACKAGE_REQUIRES
    "libX11;libXtst;libXrandr;libXinerama;libXcomposite;libXi;libXfixes;libXdamage;wayland;libxkbcommon;fmt;pcre2;mesa-libGL;libcurl;pipewire;alsa-lib;tesseract;leptonica;opencv-core;opencv-imgproc;opencv-imgcodecs;readline;ncurses;libffi;qt6-qtbase-gui;qt6-qtcharts;llvm-libs"
)

# Debian package metadata
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Havel Project <https://github.com/Halffd/Havel>")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/Halffd/Havel")

# RPM package metadata
set(CPACK_RPM_PACKAGE_SUMMARY "Havel window manager and scripting language")
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_GROUP "Applications/System")
set(CPACK_RPM_PACKAGE_VENDOR "Havel Project")
set(CPACK_RPM_PACKAGE_URL "https://github.com/Halffd/Havel")

# Package components
set(CPACK_COMPONENTS_ALL "Runtime")

# Include CPack
include(CPack)

# ==============================================================================
# DEVELOPMENT HELPERS
# ==============================================================================
  if(ALSA_FOUND)
    target_compile_definitions(havel PRIVATE HAVE_ALSA)
  endif()
  if(PIPEWIRE_FOUND)
    target_compile_definitions(havel PRIVATE HAVE_PIPEWIRE)
  endif()
# src/havel-lang is already on the language archives' include path via
# havel_lang_configure_archive(); nothing left to add here.
