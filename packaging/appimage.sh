#!/usr/bin/env bash
# Build a self-contained Havel runtime: AppImage when the tooling exists,
# and a portable tarball in every case.
#
# Why both: an AppImage is one squashed file with a runtime header, but it
# needs appimagetool (or mksquashfs + the AppImage runtime) and FUSE to run.
# The tarball is the same staged tree without the squashfs step, so a machine
# with neither tool still gets a runnable bundle. Both layouts are identical
# from the binary's point of view:
#
#   usr/bin/havel
#   usr/lib/libhavel_ffi_types.so        DT_NEEDED, RPATH $ORIGIN/../lib
#   usr/lib/libgamma_ramp.so             dlopen'd by soname
#   usr/lib/havel/modules/*.so           module plugins
#   usr/lib/havel/toolkits/*.so          toolkit plugins
#   usr/lib/havel/shims/*.so             havel_ui_shim.so
#   usr/lib/havel/extensions/*.so        image/ocr/gtk/imgui extensions
#   usr/lib/havel/bundle/*.so            bundled third-party .so closure
#   usr/share/havel/{modules,scripts,protocols}
#
# AppRun (AppImage) and the tarball's `havel` wrapper export the HAVEL_*_DIR
# variables that src/dl/Loader.c and modules/ui/_backend.hv consult, and put
# the bundled .so closure on LD_LIBRARY_PATH.
#
# Usage:
#   packaging/appimage.sh --build-dir build-release
#   packaging/appimage.sh --build-dir build-release --type bundle
#   packaging/appimage.sh --build-dir build-release --type appimage --out dist
#
# Exit status:
#   0  every requested artifact was produced
#   1  a requested artifact could not be produced
#   2  invalid usage / missing build inputs

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(dirname "$SCRIPT_DIR")"

BUILD_DIR=""
OUT_DIR="$REPO_ROOT/dist"
TYPE="both"
BUNDLE_LIBS=1

say()  { printf '%s\n' "$*"; }
warn() { printf '[warn] %s\n' "$*" >&2; }
err()  { printf '[error] %s\n' "$*" >&2; }
die()  { err "$1"; exit "${2:-2}"; }

usage() {
  sed -n '2,60p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir) BUILD_DIR="${2:-}"; shift 2 ;;
    --out)       OUT_DIR="${2:-}"; shift 2 ;;
    --type)      TYPE="${2:-}"; shift 2 ;;
    --no-bundle-libs) BUNDLE_LIBS=0; shift ;;
    -h|--help)   usage; exit 0 ;;
    *)           die "unknown argument '$1' (try --help)" ;;
  esac
done

case "$TYPE" in
  appimage|bundle|both) ;;
  *) die "--type must be appimage, bundle or both (got '$TYPE')" ;;
esac

[ -n "$BUILD_DIR" ] || {
  for candidate in "$REPO_ROOT/build-release" "$REPO_ROOT/build-debug"; do
    if [ -x "$candidate/havel" ]; then BUILD_DIR="$candidate"; break; fi
  done
}
[ -n "$BUILD_DIR" ] || die "no build dir given and neither build-release nor build-debug has a havel binary"
[ -x "$BUILD_DIR/havel" ] || die "$BUILD_DIR/havel is missing or not executable; build first"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd -P)"

VERSION="$(sed -n 's/^project(Havel VERSION \([0-9][0-9.]*\).*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -1)"
[ -n "$VERSION" ] || VERSION="dev"
ARCH="$(uname -m)"
case "$ARCH" in
  x86_64|aarch64|armv7l|riscv64) ;;
  *) warn "unrecognised architecture '$ARCH'; continuing" ;;
esac
COMMIT="$(git -c safe.directory='*' -C "$REPO_ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
# The binary may be older than HEAD; record what it actually contains so the
# artifact can be traced back to the code that produced it.
BINARY_COMMIT="$(HAVEL_HEADLESS=1 timeout 30 "$BUILD_DIR/havel" --version 2>/dev/null \
  | sed -n 's/^commit \([0-9a-f][0-9a-f]*\).*/\1/p' | head -1)"
[ -n "$BINARY_COMMIT" ] || BINARY_COMMIT="unknown"
BUILD_STAMP="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
ARTIFACT_BASE="havel-$VERSION-linux-$ARCH"

mkdir -p "$OUT_DIR" || die "cannot create output dir $OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd -P)"

# Stage on the same filesystem as the output. /tmp is a small tmpfs on many
# dev boxes, and cp -a from an NFS source into it spends most of its time
# failing setxattr() per file ("Operation not supported").
WORK="$(mktemp -d "$OUT_DIR/.work.XXXXXX")" || die "mktemp failed in $OUT_DIR"
trap 'rm -rf "$WORK"' EXIT

APPDIR="$WORK/AppDir"
mkdir -p "$APPDIR/usr/bin" \
         "$APPDIR/usr/lib/havel/modules" \
         "$APPDIR/usr/lib/havel/toolkits" \
         "$APPDIR/usr/lib/havel/shims" \
         "$APPDIR/usr/lib/havel/extensions" \
         "$APPDIR/usr/lib/havel/bundle" \
         "$APPDIR/usr/share/havel/modules" \
         "$APPDIR/usr/share/havel/scripts" \
         "$APPDIR/usr/share/havel/protocols"

say "staging $BUILD_DIR (havel $VERSION, commit $COMMIT)"

# --- binary and directly-linked runtime libraries -------------------------
install -m 0755 "$BUILD_DIR/havel" "$APPDIR/usr/bin/havel"
for lib in libhavel_ffi_types.so libhavel_runtime.so libhavel_compiler.so libgamma_ramp.so; do
  [ -e "$BUILD_DIR/$lib" ] && install -m 0644 "$BUILD_DIR/$lib" "$APPDIR/usr/lib/$lib"
done

# --- dlopen'd plugins -----------------------------------------------------
copy_glob() { # src-glob dest-dir label
  local src="$1" dest="$2" label="$3" found=0 f
  for f in $src; do
    [ -f "$f" ] || continue
    install -m 0755 "$f" "$dest/$(basename "$f")"
    found=$((found + 1))
  done
  [ "$found" -gt 0 ] && say "  $label: $found .so"
  return 0
}

copy_glob "$BUILD_DIR/modules/havel_mod_*.so" "$APPDIR/usr/lib/havel/modules" "module plugins"
copy_glob "$BUILD_DIR/toolkits/havel_toolkit_*.so" "$APPDIR/usr/lib/havel/toolkits" "toolkit plugins"
copy_glob "$BUILD_DIR/shims/havel_ui_shim.so" "$APPDIR/usr/lib/havel/shims" "ui shim"
copy_glob "$BUILD_DIR/*_extension.so" "$APPDIR/usr/lib/havel/extensions" "extensions"

# --- Havel modules / scripts / protocols ----------------------------------
# Prefer the release build's precompiled tree, then overlay the source .hv
# modules so a debug build (no .hvc) still gets a working stdlib.
# cp -R, not cp -a: preserving xattrs/ACLs from an NFS tree fails per file
# and turns a 28 MB copy into minutes of setxattr errors.
if [ -d "$BUILD_DIR/share/havel/modules" ]; then
  cp -R "$BUILD_DIR/share/havel/modules/." "$APPDIR/usr/share/havel/modules/"
fi
if [ -d "$REPO_ROOT/modules" ]; then
  cp -R "$REPO_ROOT/modules/." "$APPDIR/usr/share/havel/modules/"
fi
if [ -d "$REPO_ROOT/scripts" ]; then
  cp -R "$REPO_ROOT/scripts/." "$APPDIR/usr/share/havel/scripts/"
fi
if [ -d "$REPO_ROOT/protocols" ]; then
  cp -R "$REPO_ROOT/protocols/." "$APPDIR/usr/share/havel/protocols/"
fi

# --- third-party .so closure ----------------------------------------------
# Bundle what ldd resolves for the binary and every plugin, except glibc,
# the dynamic loader, and graphics/audio driver libraries that must come
# from the host (bundling libGL/libdrm is how AppImages end up crashing on
# a different GPU driver).
is_elf() { readelf -h "$1" >/dev/null 2>&1; }

excluded_soname() {
  case "$1" in
    linux-vdso.so.*|ld-linux*.so.*|ld64.so.*) return 0 ;;
    libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|libresolv.so.*|libutil.so.*|libanl.so.*) return 0 ;;
    libnss_*.so.*|libnsl.so.*) return 0 ;;
    libGL.so.*|libGLX.so.*|libGLdispatch.so.*|libOpenGL.so.*|libEGL.so.*|libGLES*.so.*|libglapi.so.*) return 0 ;;
    libdrm.so.*|libgbm.so.*|libvulkan.so.*|libGLX_*.so.*|libEGL_*.so.*) return 0 ;;
    libcuda.so.*|libnvidia-*.so.*|libnvcuvid.so.*) return 0 ;;
    *) return 1 ;;
  esac
}

bundle_soname() { # path -> print soname or basename
  local p="$1" s
  s="$(readelf -d "$p" 2>/dev/null | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p' | head -1)"
  [ -n "$s" ] || s="$(basename "$p")"
  printf '%s\n' "$s"
}

bundle_deps_of() { # elf path, appends new sonames to $WORK/queue
  local elf="$1" line path soname
  ldd "$elf" 2>/dev/null | while IFS= read -r line; do
    case "$line" in
      *"not found"*) continue ;;
      *"=>"*) path="${line#*=> }"; path="${path%% (*}" ;;
      *) path="${line%% (*}" ;;
    esac
    case "$path" in /*) ;; *) continue ;; esac
    [ -f "$path" ] || continue
    soname="$(bundle_soname "$path")"
    excluded_soname "$soname" && continue
    [ -e "$APPDIR/usr/lib/havel/bundle/$soname" ] && continue
    printf '%s\n' "$soname" >> "$WORK/queue"
    printf '%s\t%s\n' "$soname" "$path" >> "$WORK/resolved"
  done
}

if [ "$BUNDLE_LIBS" = 1 ]; then
  : > "$WORK/queue"
  : > "$WORK/resolved"
  : > "$WORK/scanned"

  find "$APPDIR/usr/bin" "$APPDIR/usr/lib" -type f -name '*.so*' -o -type f -path '*/bin/havel' 2>/dev/null | while IFS= read -r f; do
    is_elf "$f" && bundle_deps_of "$f"
  done

  # Resolve transitively: a bundled Qt/OpenCV lib pulls more .so files.
  while :; do
    new=0
    while IFS= read -r soname; do
      [ -n "$soname" ] || continue
      grep -qxF "$soname" "$WORK/scanned" && continue
      printf '%s\n' "$soname" >> "$WORK/scanned"
      path="$(awk -F'\t' -v s="$soname" '$1==s {print $2; exit}' "$WORK/resolved")"
      [ -n "$path" ] || continue
      if [ ! -e "$APPDIR/usr/lib/havel/bundle/$soname" ]; then
        cp -L "$path" "$APPDIR/usr/lib/havel/bundle/$soname"
        new=1
        bundle_deps_of "$path"
      fi
    done < "$WORK/queue"
    [ "$new" = 1 ] || break
  done

  count="$(find "$APPDIR/usr/lib/havel/bundle" -type f | wc -l)"
  say "  bundled runtime libraries: $count"
fi

# --- AppRun / desktop / icon ----------------------------------------------
cat > "$APPDIR/AppRun" <<'APPRUN'
#!/bin/sh
# Resolve the AppDir even when the AppImage is invoked through a symlink.
HERE="$(CDPATH= cd -- "$(dirname -- "$(readlink -f -- "$0")")" && pwd -P)"
export APPDIR="${APPDIR:-$HERE}"
export HAVEL_MODULE_DIR="$APPDIR/usr/lib/havel/modules"
export HAVEL_TOOLKIT_DIR="$APPDIR/usr/lib/havel/toolkits"
export HAVEL_SHIM_DIR="$APPDIR/usr/lib/havel/shims"
export HAVEL_EXTENSION_DIR="$APPDIR/usr/lib/havel/extensions"
export LD_LIBRARY_PATH="$APPDIR/usr/lib/havel/bundle:$APPDIR/usr/lib/havel:$APPDIR/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$APPDIR/usr/bin/havel" "$@"
APPRUN
chmod 0755 "$APPDIR/AppRun"

cat > "$APPDIR/havel.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Havel
Comment=Window manager and scripting language
Exec=havel
Icon=havel
Terminal=true
Categories=Utility;Development;
DESKTOP

cat > "$APPDIR/havel.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <rect width="256" height="256" rx="48" fill="#1b1b1f"/>
  <path d="M64 56v144M192 56v144M64 128h128" stroke="#f5f5f5" stroke-width="24" stroke-linecap="round"/>
</svg>
SVG

cat > "$APPDIR/build-info.txt" <<INFO
path=$BUILD_DIR
version=$VERSION
commit=$COMMIT
binary_commit=$BINARY_COMMIT
built_at=$BUILD_STAMP
arch=$ARCH
INFO

# --- portable tarball ------------------------------------------------------
make_bundle() {
  local name="$ARTIFACT_BASE"
  local root="$WORK/bundle/$name"
  mkdir -p "$root"
  cp -R "$APPDIR/usr" "$root/usr"
  cp "$APPDIR/build-info.txt" "$root/BUILD-INFO"

  cat > "$root/havel" <<'WRAPPER'
#!/bin/sh
HERE="$(CDPATH= cd -- "$(dirname -- "$(readlink -f -- "$0")")" && pwd -P)"
export HAVEL_MODULE_DIR="$HERE/usr/lib/havel/modules"
export HAVEL_TOOLKIT_DIR="$HERE/usr/lib/havel/toolkits"
export HAVEL_SHIM_DIR="$HERE/usr/lib/havel/shims"
export HAVEL_EXTENSION_DIR="$HERE/usr/lib/havel/extensions"
export LD_LIBRARY_PATH="$HERE/usr/lib/havel/bundle:$HERE/usr/lib/havel:$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HERE/usr/bin/havel" "$@"
WRAPPER
  chmod 0755 "$root/havel"

  local artifact="$OUT_DIR/$name.tar.gz"
  tar -C "$WORK/bundle" -czf "$artifact" "$name"
  say "wrote $artifact ($(du -h "$artifact" | cut -f1))"
  printf '%s  %s\n' "$(sha256sum "$artifact" | cut -d' ' -f1)" "$(basename "$artifact")" \
    > "$artifact.sha256"
}

# --- AppImage --------------------------------------------------------------
download_file() { # url dest -> 0 on success
  local url="$1" dest="$2"
  if command -v curl >/dev/null 2>&1; then
    curl -fL --retry 2 --connect-timeout 20 -o "$dest.tmp" "$url" 2>/dev/null
  elif command -v wget >/dev/null 2>&1; then
    wget -q -O "$dest.tmp" "$url" 2>/dev/null
  else
    warn "neither curl nor wget is available"
    return 1
  fi || { rm -f "$dest.tmp"; return 1; }
  mv "$dest.tmp" "$dest" || return 1
}

appimage_runtime() { # print path to a usable runtime, or fail
  local cache="$OUT_DIR/.cache"
  local name="appimage-runtime-$ARCH"
  local cached="${HAVEL_APPIMAGE_RUNTIME:-$cache/$name}"
  if [ -x "$cached" ] && is_elf "$cached"; then printf '%s\n' "$cached"; return 0; fi
  [ "${HAVEL_APPIMAGE_DOWNLOAD:-1}" = "0" ] && return 1
  mkdir -p "$cache" || return 1
  local url="https://github.com/AppImage/AppImageKit/releases/download/continuous/runtime-$ARCH"
  say "  downloading AppImage runtime: $url" >&2
  if download_file "$url" "$cached"; then
    chmod 0755 "$cached"
    if is_elf "$cached"; then printf '%s\n' "$cached"; return 0; fi
  fi
  rm -f "$cached"
  return 1
}

# Prints the path of a usable appimagetool. Most build machines do not have
# one installed, so the release binary is cached in $OUT_DIR/.cache and
# extracted with --appimage-extract, which needs no FUSE.
appimagetool_path() {
  if command -v appimagetool >/dev/null 2>&1; then
    command -v appimagetool
    return 0
  fi
  local root="$OUT_DIR/.cache/appimagetool-$ARCH"
  if [ -x "$root/usr/bin/appimagetool" ]; then
    printf '%s\n' "$root/usr/bin/appimagetool"
    return 0
  fi
  [ "${HAVEL_APPIMAGE_DOWNLOAD:-1}" = "0" ] && return 1
  command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 || return 1
  mkdir -p "$OUT_DIR/.cache" || return 1

  local img="$OUT_DIR/.cache/appimagetool-$ARCH.AppImage"
  local url="https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-$ARCH.AppImage"
  if [ ! -s "$img" ]; then
    say "  downloading appimagetool: $url" >&2
    download_file "$url" "$img" || { warn "could not download appimagetool"; return 1; }
    chmod 0755 "$img"
  fi

  local tmp="$OUT_DIR/.cache/extract.$$"
  rm -rf "$tmp"; mkdir -p "$tmp" || return 1
  if ! ( cd "$tmp" && APPIMAGE_EXTRACT_AND_RUN=1 "$img" --appimage-extract >/dev/null 2>&1 ); then
    rm -rf "$tmp"
    warn "appimagetool did not extract"
    return 1
  fi
  rm -rf "$root"
  mv "$tmp/squashfs-root" "$root" || { rm -rf "$tmp"; return 1; }
  rm -rf "$tmp"
  [ -x "$root/usr/bin/appimagetool" ] || return 1
  printf '%s\n' "$root/usr/bin/appimagetool"
}

make_appimage() {
  local artifact="$OUT_DIR/$ARTIFACT_BASE.AppImage"

  local tool tooldir
  if tool="$(appimagetool_path)"; then
    tooldir="$(dirname "$tool")"
    say "  appimagetool: $tool"
    if PATH="$tooldir:$PATH" ARCH="$ARCH" "$tool" --no-appstream \
         "$APPDIR" "$artifact" >/dev/null 2>&1; then
      chmod 0755 "$artifact"
      say "wrote $artifact ($(du -h "$artifact" | cut -f1))"
      return 0
    fi
    warn "appimagetool failed; trying the manual squashfs path"
  else
    warn "appimagetool not available (see --type bundle for the fallback artifact)"
  fi

  if command -v mksquashfs >/dev/null 2>&1; then
    local runtime
    if runtime="$(appimage_runtime)"; then
      say "  mksquashfs + runtime: $(command -v mksquashfs), $runtime"
      if mksquashfs "$APPDIR" "$WORK/havel.squashfs" -root-owned -noappend -comp gzip >/dev/null 2>&1; then
        cat "$runtime" "$WORK/havel.squashfs" > "$artifact"
        chmod 0755 "$artifact"
        say "wrote $artifact ($(du -h "$artifact" | cut -f1))"
        return 0
      fi
      warn "mksquashfs failed"
    else
      warn "could not obtain the AppImage runtime binary"
    fi
  else
    warn "mksquashfs not found"
  fi

  return 1
}

status=0
case "$TYPE" in
  bundle)
    make_bundle
    ;;
  appimage)
    make_appimage || { err "AppImage requested but no usable appimagetool/mksquashfs+runtime"; status=1; }
    ;;
  both)
    make_bundle
    make_appimage || warn "AppImage not produced; the portable tarball above is the fallback"
    ;;
esac

exit "$status"
