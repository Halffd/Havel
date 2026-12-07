# Pinned runtime build for Havel.
#
# The point of this derivation is not just "a Nix package": it fixes the
# runtime .so closure. havel dlopen()s module plugins, toolkit plugins and
# extensions, so a binary copied between build trees picks up whatever
# libX11/libQt/libstdc++ happened to be next to it. Building in Nix makes
# every one of those DT_NEEDED edges resolve to a store path from the same
# nixpkgs pin, and autoPatchelfHook writes those paths into the RPATH of the
# main binary and of every dlopen'd .so.
#
# Layout (must match src/utils/InstallPaths.hpp and src/dl/Loader.c):
#   $out/bin/havel
#   $out/lib/libhavel_ffi_types.so          (DT_NEEDED by havel)
#   $out/lib/libgamma_ramp.so               (dlopen'd by soname; found via $ORIGIN/../lib)
#   $out/lib/havel/modules/*.so             (modulePluginRoot: exe/../lib/havel/modules)
#   $out/lib/havel/toolkits/*.so            (Loader.c: HAVEL_TOOLKIT_DIR)
#   $out/lib/havel/shims/*.so               (ui._backend: HAVEL_SHIM_DIR)
#   $out/lib/havel/extensions/*.so          (Loader.c: HAVEL_EXTENSION_DIR)
#   $out/share/havel/modules/**.hv|.hvc     (install_paths::modulesRoot)
#   $out/share/havel/scripts, protocols
#
# The wrapper exports the three HAVEL_*_DIR overrides that the C loader and
# modules/ui/_backend.hv consult. Without them a $out/bin/havel from a
# non-/usr prefix cannot find its own toolkit/shim plugins.

{ lib
, stdenv
, cmake
, ninja
, pkg-config
, makeWrapper
, autoPatchelfHook
, lld

# runtime / build deps
, fmt
, nlohmann_json
, spdlog
, lua5_4
, tesseract
, leptonica
, opencv
, libx11
, libxtst
, libxrandr
, libxinerama
, libxcomposite
, libxi
, libxfixes
, libxdamage
, libxext
, libSM
, libICE
, wayland
, wayland-protocols
, wayland-scanner
, libxkbcommon
, pcre2
, libGL
, dbus
, openssl
, libzip
, libffi
, curl
, pipewire
, alsa-lib
, readline
, ncurses
, libarchive
, qt6
, gcc
, llvmPackages
, python3

, enableLLVM ? true
, enableQt ? true
}:

let
  inherit (lib) optional optionalString;
  versionLine = lib.findFirst
    (line: lib.hasPrefix "project(Havel VERSION " line)
    ""
    (lib.splitString "\n" (builtins.readFile ../CMakeLists.txt));
  version = lib.removeSuffix " LANGUAGES C CXX)"
    (lib.removePrefix "project(Havel VERSION " versionLine);

  # Single source of truth for the runtime closure: consumed by buildInputs
  # and by LD_LIBRARY_PATH in postBuild, so the two can never drift apart.
  deps = [
    fmt
    nlohmann_json
    spdlog
    lua5_4
    tesseract
    leptonica
    opencv
    libx11
    libxtst
    libxrandr
    libxinerama
    libxcomposite
    libxi
    libxfixes
    libxdamage
    libxext
    libSM
    libICE
    wayland
    wayland-protocols
    libxkbcommon
    pcre2
    libGL
    dbus
    openssl
    libzip
    libffi
    curl
    pipewire
    alsa-lib
    readline
    ncurses
    libarchive
    python3
  ] ++ optional enableQt qt6.qtbase
    ++ optional enableLLVM llvmPackages.llvm;
in
stdenv.mkDerivation {
  pname = "havel";
  inherit version;

  src = lib.cleanSourceWith {
    src = ../.;
    filter = path: type:
      let base = baseNameOf path; in
      !(builtins.elem base [
        ".git" ".direnv" "dist" "result" "memory-backend-memfd"
      ])
      && !(type == "directory" && lib.hasPrefix "build" base)
      && !(type == "directory" && base == "packaging-out")
      && !(lib.hasSuffix ".deb" base)
      && !(lib.hasSuffix ".rpm" base)
      && !(lib.hasSuffix ".AppImage" base);
  };

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    makeWrapper
    autoPatchelfHook
    # wayland-scanner is a build-time program, not a link target; without it
    # CMake fails at find_program(WAYLAND_SCANNER).
    wayland-scanner
    lld
  ];

  buildInputs = deps;

  cmakeFlags = [
    "-DCMAKE_BUILD_TYPE=Release"
    "-DPORTABLE_BUILD=ON"
    "-DUSE_CLANG=ON"
    "-DENABLE_TESTS=OFF"
    "-DENABLE_HAVEL_LANG=ON"
    "-DENABLE_MODULE_PLUGINS=ON"
    # A runtime package does not ship the test runner or the interactive
    # debugger. Building them roughly doubles the target count for no
    # distribution benefit.
    "-DENABLE_HVTEST=OFF"
    "-DENABLE_HVDB=OFF"
    "-DENABLE_LLVM=${if enableLLVM then "ON" else "OFF"}"
    "-DENABLE_QT=${if enableQt then "ON" else "OFF"}"
    "-DENABLE_QT_UI_BACKEND=${if enableQt then "ON" else "OFF"}"
    "-DENABLE_GTK=OFF"
    "-DENABLE_IMGUI=OFF"
    "-DENABLE_HEADLESS=OFF"
    # Keep the build-tree binary runnable (compile-stdlib-bytecode executes
    # it) and make the installed binary resolve libhavel_ffi_types.so.
    # No CMAKE_BUILD_WITH_INSTALL_RPATH here: that flag would strip the
    # build-tree RPATH to the install one, and then the build-tree havel
    # cannot find libX11/libstdc++ when postBuild runs it.
    "-DCMAKE_INSTALL_RPATH=\$ORIGIN/../lib"
  ];

  # The repository accidentally tracks compiled artifacts under scripts/
  # (scripts/tests/io/padctl, scripts/tests/main/test_ranges). autoPatchelfHook
  # scans every ELF under $out, and those binaries link opencv/LLVM versions
  # that are not part of this pin, which fails the whole derivation on files
  # that have nothing to do with havel. Drop any extension-less file in
  # scripts/ before configuring: compiled artifacts have no extension, every
  # tracked .hv/.md/.sh/.json/.toml file does.
  preConfigure = ''
    scripts_dir=""
    for candidate in "$sourceRoot/scripts" "source/scripts" "./scripts"; do
      if [ -d "$candidate" ]; then scripts_dir="$candidate"; break; fi
    done
    if [ -n "$scripts_dir" ]; then
      find "$scripts_dir" -type f ! -name '*.*' -print -delete
    else
      echo "warning: scripts directory not found; stray artifacts left in place" >&2
    fi
  '';

  # Precompiled stdlib bytecode is what an installed havel loads at startup.
  # HAVEL_HEADLESS=1 keeps the compiler from trying to open a display while
  # running inside the Nix build sandbox, and LD_LIBRARY_PATH points at this
  # pin's store paths: CMAKE_BUILD_WITH_INSTALL_RPATH=ON means the build-tree
  # binary has no link-time RPATH, so without it the bytecode compiler step
  # dies on "libX11.so.6: cannot open shared object file".
  postBuild = ''
    # The build-tree RPATH covers the linked libs, but the compiler's own
    # runtime (libstdc++/libgcc_s) is not in buildInputs, so it has to be
    # spelled out or the bytecode compiler step dies on the first
    # libstdc++.so.6 lookup. HAVEL_HEADLESS=1 keeps the compiler from
    # trying to open a display inside the Nix sandbox.
    LD_LIBRARY_PATH="${
        lib.makeLibraryPath (deps ++ [ gcc gcc.cc.lib ])
      }''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
      HAVEL_HEADLESS=1 cmake --build . --target compile-stdlib-bytecode
  '';

  installPhase = ''
    runHook preInstall
    cmake --install . --prefix "$out" --component Runtime
    runHook postInstall
  '';

  # autoPatchelfHook rewrites every ELF in $out (binary, modules, toolkits,
  # shims, extensions) to point at the store paths from this pin.
  dontStrip = false;

  # Qt is loaded through the dlopen'd havel_toolkit_qt, not linked as a
  # wrapper target. The Qt6 setup hook refuses to stay quiet unless this is
  # set; qtbase bakes its own plugin path into the store, so the wrapper
  # below only needs the HAVEL_* variables.
  dontWrapQtApps = true;

  postFixup = ''
    wrapProgram "$out/bin/havel" \
      --prefix HAVEL_MODULE_DIR : "$out/lib/havel/modules" \
      --prefix HAVEL_TOOLKIT_DIR : "$out/lib/havel/toolkits" \
      --prefix HAVEL_SHIM_DIR : "$out/lib/havel/shims" \
      --prefix HAVEL_EXTENSION_DIR : "$out/lib/havel/extensions"
  '';

  meta = with lib; {
    description = "Havel window manager and scripting language";
    homepage = "https://github.com/Halffd/Havel";
    license = licenses.mit;
    platforms = platforms.linux;
    mainProgram = "havel";
  };
}
