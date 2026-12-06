# std modules that `use` another module cannot be precompiled standalone

Status: open (workaround shipped)
Discovered: 2026-12-06, while making the Nix/AppImage packaging derivations
build `compile-stdlib-bytecode`.

## Symptom

`cmake --build <build-dir> --target compile-stdlib-bytecode` (the release
bytecode precompile step, `cmake/CompileStdlibBytecode.cmake.in`) fails for
these `modules/std` modules:

    crypto, fsuv, log, mutex, os, semaphore, terminal

Each fails with `Lexical resolution failed with N error(s)` and an
`Unresolved identifier '<alias>'` for a bare `use <name>` import, e.g.:

    modules/std/os.hv:8:  use shell as _shellmod
    - Unresolved identifier '_shellmod' at 36:16

The same import works at runtime: a script that does `use shell` and calls
`shell.run("echo hi")` runs fine, and the module's own source file compiles
when loaded as an import (`use { sleep } from "async_mod"` works).

Evidence (2026-12-06, `/mnt/nfs-repos/havel-2/build-host/havel`, release
build, commit `9a083019df64`):

    $ HAVEL_HEADLESS=1 build-host/havel --build modules/std/os.hv -o /tmp/os.hvc
    Compile error: Lexical resolution failed with 3 error(s):
      - Unresolved identifier '_shellmod' at 36:16

    $ HAVEL_HEADLESS=1 build-host/havel /tmp/dbg3.hv   # use shell; shell.run(...)
    hi

So only the standalone `--build` path of a module that does a bare `use`
is affected. Not cwd dependent (same failure from `/tmp` and from
`modules/std`).

## What was done

`cmake/CompileStdlibBytecode.cmake.in` now:

1. compiles every `.hv`, then retries the failures once (a std module that
   imports another std module was order-dependent: `crypto.hv` needs
   `random.hv` first), and
2. treats a still-failing module as a warning instead of a fatal error,
   because the install rules already ship every `.hv` source next to the
   `.hvc` files. A missing `.hvc` costs startup time, not correctness.

This keeps the release/AppImage/Nix packaging path green.

## Root cause (not yet fixed)

The bare-name `use <name>` import resolution used by the compile entry point
does not consult the same search order as the runtime import (see
`havel_loader_add_module_paths` in `src/dl/Loader.c` and the VM's
`loadModule`). Where exactly the standalone compile looks up `shell` is not
established; the next step is to instrument `ModuleLoader`/VM import
resolution for the `--build` entry point and compare with the runtime path.

## Next step

Make `use <bare>` resolve for a std module compiled standalone, then drop the
skip-and-warn branch in `CompileStdlibBytecode.cmake.in` and restore the
fatal error so a genuinely broken module fails the build again.