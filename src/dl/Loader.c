/*
 * Loader.c - Pure C dynamic library and module loader
 *
 * Python-style module loading via dlopen/dlsym:
 * havel_loader_load(l, "foo") -> finds libfoo.so / foo.so
 * havel_loader_sym(h, "bar") -> get symbol from loaded lib
 * havel_loader_import(l, "x", a) -> find, dlopen, call init
 * havel_loader_attr(h, "method") -> python-style: resolve symbol
 *
 * Script resolution via priority search:
 * havel_loader_resolve(l, "mymod", "/scripts", &out) ->
 * 1. cache 2. scriptDir glob.hv 3. __cache__ glob.hvc
 * 4. stdlib glob.hv 5. ~/.havel/packages/ 6. searchPaths
 * 7. .so native 8. host builtin
 *
 * Module plugins: havel_mod_<name>.so with ABI validation.
 * Toolkit plugins: havel_toolkit_<name>.so with ABI validation.
 *
 * No C++ dependencies. No STL. Pure POSIX.
 */

#include "Loader.h"
#include "c/ModulePlugin.h"
#include "c/ToolkitPlugin.h"
#include "c/LoggerC.h"

#if defined(_WIN32) || defined(__CYGWIN__) || defined(__MINGW32__)
#define HAVEL_WINDOWS_BUILD 1
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <direct.h>
#define HAVE_STRUCT_TIMESPEC
#else
#define HAVEL_POSIX_BUILD 1
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>
#include <errno.h>
#endif

#define MAX_SEARCH_PATHS 64
#define MAX_LOADED 128
#define MAX_SCRIPT_PATHS 64
#define MAX_CACHE_ENTRIES 256
#define MAX_HOST_MODULES 128
#define MAX_LOADED_FLAGS 128
#define MAX_ALIAS_ENTRIES 256

/* Requested-name -> canonical plugin stem mapping (e.g. "cfg" -> "config").
 * Populated from plugin metadata only (havel_module_info); register_fn is
 * never invoked during discovery. Built lazily on the first exact-filename
 * miss, cached for the loader's lifetime. */
typedef struct {
  char requested[96];
  char canonical[96];
} AliasEntry;

struct HavelLoader {
  char *search_paths[MAX_SEARCH_PATHS];
  int search_path_count;
  HavelLoadedModule loaded[MAX_LOADED];
  int loaded_count;
  char *script_paths[MAX_SCRIPT_PATHS];
  int script_path_count;
  char stdlib_path[1024];
  struct {
    char key[256];
    uint64_t value;
    int used;
  } cache[MAX_CACHE_ENTRIES];
  int cache_count;
  char *host_modules[MAX_HOST_MODULES];
  int host_module_count;
  char loaded_flags[MAX_LOADED_FLAGS][256];
  int loaded_flag_count;
  AliasEntry alias_map[MAX_ALIAS_ENTRIES];
  int alias_map_count;
  int alias_map_built;
};

static const HavelModuleABI *loaded_module_abi(HavelLoader *loader, const char *lib_name);
static const char *alias_map_lookup(HavelLoader *loader, const char *name);
static void alias_map_build(HavelLoader *loader);

static const char *platform_suffix(void) {
#if defined(_WIN32)
  return ".dll";
#elif defined(__APPLE__)
  return ".dylib";
#else
  return ".so";
#endif
}

const char *havel_loader_suffix(void) {
  return platform_suffix();
}

HavelLoader *havel_loader_create(void) {
  HavelLoader *l = (HavelLoader *)calloc(1, sizeof(HavelLoader));
  if (!l)
    return NULL;
  havel_loader_add_standard_paths(l);
  return l;
}

void havel_loader_destroy(HavelLoader *loader) {
  if (!loader)
    return;
  for (int i = 0; i < loader->search_path_count; i++)
    free(loader->search_paths[i]);
  for (int i = 0; i < loader->script_path_count; i++)
    free(loader->script_paths[i]);
  for (int i = 0; i < loader->host_module_count; i++)
    free(loader->host_modules[i]);
  free(loader);
}

const char *havel_loader_error(void) {
  return dlerror();
}

void havel_loader_add_search_path(HavelLoader *loader, const char *path) {
  if (!loader || !path)
    return;
  if (loader->search_path_count >= MAX_SEARCH_PATHS) {
    return;
  }
  loader->search_paths[loader->search_path_count++] = strdup(path);
}

void havel_loader_add_standard_paths(HavelLoader *loader) {
  if (!loader)
    return;
  havel_loader_add_search_path(loader, ".");
  havel_loader_add_search_path(loader, "/usr/lib/havel/extensions");
  havel_loader_add_search_path(loader, "/usr/local/lib/havel/extensions");

  // Installed layout: <prefix>/bin/havel -> <prefix>/lib/havel/extensions.
  // Without it an installed (or Nix/AppImage-wrapped) binary cannot dlopen
  // the extension .so files it ships with.
  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/../lib/havel/extensions", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  const char *home = getenv("HOME");
  if (home) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s/.havel/extensions", home);
    havel_loader_add_search_path(loader, buf);
  }

  const char *ext_dir = getenv("HAVEL_EXTENSION_DIR");
  if (ext_dir)
    havel_loader_add_search_path(loader, ext_dir);
}

void havel_loader_add_module_paths(HavelLoader *loader) {
  if (!loader)
    return;
  havel_loader_add_search_path(loader, "modules");

  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/modules", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  // Add build output directory (build-debug/modules relative to executable)
  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/modules", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  // Installed layout: <prefix>/bin/havel -> <prefix>/lib/havel/modules.
  // The CMake install rules put module plugins there, so a plain
  // <prefix>/bin/havel (no HAVEL_MODULE_DIR wrapper) must find them.
  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/../lib/havel/modules", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  havel_loader_add_search_path(loader, "/usr/lib/havel/modules");
  havel_loader_add_search_path(loader, "/usr/local/lib/havel/modules");

  const char *home = getenv("HOME");
  if (home) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s/.havel/modules", home);
    havel_loader_add_search_path(loader, buf);
  }

  const char *mod_dir = getenv("HAVEL_MODULE_DIR");
  if (mod_dir)
    havel_loader_add_search_path(loader, mod_dir);
}

void havel_loader_add_toolkit_paths(HavelLoader *loader) {
  if (!loader)
    return;
  havel_loader_add_search_path(loader, "toolkits");

  // Exe-relative: build-debug/toolkits resolves whether or not the user's CWD
  // is the build directory. Mirrors the modules lookup in
  // havel_loader_add_module_paths.
  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/toolkits", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  // Installed layout: <prefix>/bin/havel -> <prefix>/lib/havel/toolkits.
  // The CMake install rules put toolkit plugins there, so a plain
  // <prefix>/bin/havel (no HAVEL_TOOLKIT_DIR wrapper) must find them.
  {
    char exe_path[512];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
      exe_path[len] = '\0';
      char *last_slash = strrchr(exe_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        char buf[768];
        snprintf(buf, sizeof(buf), "%s/../lib/havel/toolkits", exe_path);
        havel_loader_add_search_path(loader, buf);
      }
    }
  }

  havel_loader_add_search_path(loader, "/usr/lib/havel/toolkits");
  havel_loader_add_search_path(loader, "/usr/local/lib/havel/toolkits");

  const char *home = getenv("HOME");
  if (home) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s/.havel/toolkits", home);
    havel_loader_add_search_path(loader, buf);
  }

  const char *tk_dir = getenv("HAVEL_TOOLKIT_DIR");
  if (tk_dir)
    havel_loader_add_search_path(loader, tk_dir);
}

static int file_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static int file_mtime(const char *path, time_t *out) {
  struct stat st;
  if (stat(path, &st) != 0)
    return -1;
  *out = st.st_mtime;
  return 0;
}

static char *find_library(HavelLoader *loader, const char *name) {
  const char *suffix = platform_suffix();

  for (int i = 0; i < loader->search_path_count; i++) {
    const char *dir = loader->search_paths[i];
    char buf[768];

    HAVEL_LOGF_DEBUG("find_library: searching in dir=%s for name=%s", dir, name);

    snprintf(buf, sizeof(buf), "%s/%s%s", dir, name, suffix);
    if (file_exists(buf)) {
      HAVEL_LOGF_DEBUG("find_library: found at %s", buf);
      return strdup(buf);
    }

    snprintf(buf, sizeof(buf), "%s/lib%s%s", dir, name, suffix);
    if (file_exists(buf)) {
      HAVEL_LOGF_DEBUG("find_library: found at %s", buf);
      return strdup(buf);
    }
  }

  return NULL;
}

static void register_loaded(HavelLoader *loader, const char *name, const char *path, void *handle) {
  if (loader->loaded_count >= MAX_LOADED)
    return;
  HavelLoadedModule *mod = &loader->loaded[loader->loaded_count++];
  snprintf(mod->name, sizeof(mod->name), "%s", name);
  snprintf(mod->path, sizeof(mod->path), "%s", path);
  mod->handle = handle;
  mod->is_loaded = 1;
}

void *havel_loader_open(HavelLoader *loader, const char *path) {
  if (!path)
    return NULL;
  (void)loader;

  void *handle = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
  if (!handle) {
    // Capture once: the first dlerror() call consumes the error message.
    const char *derr = dlerror();
    HAVEL_LOGF_ERROR("dlopen failed for %s: %s", path, derr ? derr : "unknown");
  }
  return handle;
}

void *havel_loader_load(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return NULL;

  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, name) == 0 && loader->loaded[i].is_loaded)
      return loader->loaded[i].handle;
  }

  char *path = find_library(loader, name);
  if (!path)
    return NULL;

  void *handle = havel_loader_open(loader, path);
  if (!handle) {
    free(path);
    return NULL;
  }

  register_loaded(loader, name, path, handle);
  free(path);
  return handle;
}

void *havel_loader_sym(void *handle, const char *symbol) {
  if (!handle || !symbol)
    return NULL;

  dlerror();
  void *sym = dlsym(handle, symbol);
  if (!sym) {
    const char *err = dlerror();
    if (err)
      HAVEL_LOGF_ERROR("dlsym '%s': %s", symbol, err);
  }
  return sym;
}

void *havel_loader_attr(void *handle, const char *name) {
  return havel_loader_sym(handle, name);
}

void *havel_loader_import(HavelLoader *loader, const char *name, void *api) {
  if (!loader || !name)
    return NULL;

  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, name) == 0 && loader->loaded[i].is_loaded)
      return loader->loaded[i].handle;
  }

  char *path = find_library(loader, name);
  if (!path)
    return NULL;

  void *handle = havel_loader_open(loader, path);
  if (!handle) {
    free(path);
    return NULL;
  }

  HavelModuleInitFn init_fn = (HavelModuleInitFn)havel_loader_sym(handle, "havel_extension_init");
  if (init_fn && api)
    init_fn(api);

  register_loaded(loader, name, path, handle);
  free(path);
  return handle;
}

int havel_loader_is_loaded(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return 0;
  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, name) == 0 && loader->loaded[i].is_loaded)
      return 1;
  }
  return 0;
}

void *havel_loader_get_handle(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return NULL;
  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, name) == 0 && loader->loaded[i].is_loaded)
      return loader->loaded[i].handle;
  }
  /* Module plugins may be registered under their canonical stem while the
   * caller asks via an alias (loadModulePlugin resolves the alias inside
   * havel_loader_load_module, then queries the handle by the requested
   * name). Read-only over the existing alias map - never triggers a scan. */
  if (strncmp(name, "havel_mod_", 10) == 0 && loader->alias_map_built) {
    const char *canonical = alias_map_lookup(loader, name + 10);
    if (canonical) {
      char canon_name[300];
      snprintf(canon_name, sizeof(canon_name), "havel_mod_%s", canonical);
      for (int i = 0; i < loader->loaded_count; i++) {
        if (strcmp(loader->loaded[i].name, canon_name) == 0 && loader->loaded[i].is_loaded)
          return loader->loaded[i].handle;
      }
    }
  }
  return NULL;
}

/* ABI of an already-registered module plugin, or NULL if not loaded. */
static const HavelModuleABI *loaded_module_abi(HavelLoader *loader, const char *lib_name) {
  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, lib_name) == 0 && loader->loaded[i].is_loaded) {
      HavelModuleInfoFn info_fn =
          (HavelModuleInfoFn)havel_loader_sym(loader->loaded[i].handle, "havel_module_info");
      return info_fn ? info_fn() : NULL;
    }
  }
  return NULL;
}

static void alias_map_add(HavelLoader *loader, const char *requested, const char *canonical) {
  if (!loader || !requested || !canonical)
    return;
  if (!requested[0] || !canonical[0])
    return;
  if (strcmp(requested, canonical) == 0)
    return; /* identity mapping not needed */
  if (loader->alias_map_count >= MAX_ALIAS_ENTRIES)
    return;
  for (int i = 0; i < loader->alias_map_count; i++) {
    if (strcmp(loader->alias_map[i].requested, requested) == 0)
      return; /* first wins */
  }
  AliasEntry *e = &loader->alias_map[loader->alias_map_count++];
  snprintf(e->requested, sizeof(e->requested), "%s", requested);
  snprintf(e->canonical, sizeof(e->canonical), "%s", canonical);
}

static const char *alias_map_lookup(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return NULL;
  for (int i = 0; i < loader->alias_map_count; i++) {
    if (strcmp(loader->alias_map[i].requested, name) == 0)
      return loader->alias_map[i].canonical;
  }
  return NULL;
}

char **havel_loader_list_loaded(HavelLoader *loader, int *count) {
  if (!loader || !count)
    return NULL;
  *count = loader->loaded_count;

  char **names =
      (char **)malloc(sizeof(char *) * (loader->loaded_count > 0 ? loader->loaded_count : 1));
  if (!names) {
    *count = 0;
    return NULL;
  }

  for (int i = 0; i < loader->loaded_count; i++)
    names[i] = strdup(loader->loaded[i].name);
  return names;
}

void havel_loader_free_names(char **names, int count) {
  if (!names)
    return;
  for (int i = 0; i < count; i++)
    free(names[i]);
  free(names);
}

void havel_loader_close(void *handle) {
  if (handle)
    dlclose(handle);
}

const HavelModuleABI *havel_loader_load_module(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return NULL;

  char lib_name[300];
  snprintf(lib_name, sizeof(lib_name), "havel_mod_%s", name);

  const HavelModuleABI *loaded = loaded_module_abi(loader, lib_name);
  if (loaded) {
    HAVEL_LOGF_INFO("havel_loader_load_module: %s already loaded, returning existing ABI", name);
    return loaded;
  }

  char *path = find_library(loader, lib_name);
  if (!path) {
    /* Alias fallback: "cfg" may be an alias of plugin "config" whose .so
     * is havel_mod_config.so. Build the alias index once (cached) from
     * plugin metadata, then retry the loaded-list check and filename
     * lookup under the canonical stem. */
    if (!loader->alias_map_built) {
      loader->alias_map_built = 1;
      alias_map_build(loader);
    }
    const char *canonical = alias_map_lookup(loader, name);
    if (!canonical) {
      /* Miss is a normal return here, not a failure: callers probe for a
       * native plugin before falling back to a Havel/C++ module, and every
       * one of them handles NULL. Logging at ERROR produced a false alarm
       * for scripts using no modules at all (e.g. print("hi") reported
       * "library not found for ffi"). Keep it at DEBUG. */
      HAVEL_LOGF_DEBUG("havel_loader_load_module: no native plugin for %s", name);
      return NULL;
    }
    snprintf(lib_name, sizeof(lib_name), "havel_mod_%s", canonical);
    loaded = loaded_module_abi(loader, lib_name);
    if (loaded) {
      HAVEL_LOGF_INFO(
          "havel_loader_load_module: %s already loaded (alias of %s), returning existing ABI", name,
          canonical);
      return loaded;
    }
    path = find_library(loader, lib_name);
    if (!path) {
      HAVEL_LOGF_DEBUG("havel_loader_load_module: no native plugin for %s (alias %s)", name,
                       canonical);
      return NULL;
    }
  }

  HAVEL_LOGF_INFO("havel_loader_load_module: dlopen %s for %s", path, name);
  void *handle = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
  if (!handle) {
    const char *derr = dlerror();
    HAVEL_LOGF_ERROR("dlopen failed for module '%s': %s", name, derr ? derr : "unknown");
    free(path);
    return NULL;
  }

  HavelModuleInfoFn info_fn = (HavelModuleInfoFn)havel_loader_sym(handle, "havel_module_info");
  if (!info_fn) {
    HAVEL_LOGF_ERROR("module '%s': missing havel_module_info", name);
    free(path);
    return NULL;
  }

  const HavelModuleABI *abi = info_fn();
  HAVEL_LOGF_INFO("havel_loader_load_module: %s abi=%p register_fn=%p", name, (void *)abi,
                  abi ? (void *)abi->register_fn : NULL);
  if (!abi) {
    HAVEL_LOGF_ERROR("module '%s': havel_module_info returned NULL", name);
    free(path);
    return NULL;
  }

  if (abi->abi_version < 1 || abi->abi_version > HAVEL_MODULE_ABI_VERSION) {
    HAVEL_LOGF_ERROR("module '%s': ABI mismatch (got %d, need 1-%d)", name, abi->abi_version,
                     HAVEL_MODULE_ABI_VERSION);
    free(path);
    return NULL;
  }

  /* Build identity: a plugin whose inlined host-VM code was compiled
   * against different ABI headers would corrupt memory at runtime
   * (SIGFPE in hash modulo from a stale plugin). Reject instead of
   * crashing. Older plugins (abi_version < 3) carry no build id and
   * can also not be trusted - reject them too: they predate the
   * current plugin interface anyway. */
  {
    const char *plugin_id = abi->build_id;
    const char *host_id = HAVEL_MODULE_BUILD_ID_STR(HAVEL_MODULE_BUILD_ID);
    if (!plugin_id || strcmp(plugin_id, host_id) != 0) {
      HAVEL_LOGF_ERROR("module '%s': build id mismatch (plugin %s, host %s) - stale plugin "
                       "compiled against different VM headers; rebuild the module",
                       name, plugin_id ? plugin_id : "(none)", host_id);
      free(path);
      return NULL;
    }
  }

  register_loaded(loader, lib_name, path, handle);
  HAVEL_LOGF_INFO("havel_loader_load_module: %s registered successfully", name);
  free(path);
  return abi;
}

void havel_loader_unload_module(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return;

  char lib_name[300];
  snprintf(lib_name, sizeof(lib_name), "havel_mod_%s", name);

  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, lib_name) == 0 && loader->loaded[i].is_loaded) {
      if (loader->loaded[i].handle) {
        dlclose(loader->loaded[i].handle);
      }
      // path is a fixed array, not a pointer, so no free needed
      loader->loaded[i].is_loaded = 0;
      HAVEL_LOGF_INFO("havel_loader_unload_module: %s unloaded", name);
      return;
    }
  }
}

void havel_loader_clear_loaded_modules(HavelLoader *loader) {
  if (!loader)
    return;

  for (int i = 0; i < loader->loaded_count; i++) {
    if (loader->loaded[i].is_loaded && loader->loaded[i].handle) {
      dlclose(loader->loaded[i].handle);
    }
    loader->loaded[i].is_loaded = 0;
    loader->loaded[i].path[0] = '\0';
  }
  HAVEL_LOG_INFO("havel_loader_clear_loaded_modules: all modules cleared");
}

const HavelToolkitABI *havel_loader_load_toolkit(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return NULL;

  char lib_name[300];
  snprintf(lib_name, sizeof(lib_name), "havel_toolkit_%s", name);

  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, lib_name) == 0 && loader->loaded[i].is_loaded) {
      havel_toolkit_info_fn info_fn =
          (havel_toolkit_info_fn)havel_loader_sym(loader->loaded[i].handle, "havel_toolkit_info");
      return info_fn ? info_fn() : NULL;
    }
  }

  char *path = find_library(loader, lib_name);
  if (!path)
    return NULL;

  void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    const char *derr = dlerror();
    HAVEL_LOGF_ERROR("dlopen failed for toolkit '%s': %s", name, derr ? derr : "unknown");
    free(path);
    return NULL;
  }

  havel_toolkit_info_fn info_fn =
      (havel_toolkit_info_fn)havel_loader_sym(handle, "havel_toolkit_info");
  if (!info_fn) {
    HAVEL_LOGF_ERROR("toolkit '%s': missing havel_toolkit_info", name);
    free(path);
    return NULL;
  }

  const HavelToolkitABI *abi = info_fn();
  if (!abi) {
    HAVEL_LOGF_ERROR("toolkit '%s': havel_toolkit_info returned NULL", name);
    free(path);
    return NULL;
  }

  if (abi->abi_version != HAVEL_TOOLKIT_ABI_VERSION) {
    HAVEL_LOGF_ERROR("toolkit '%s': ABI mismatch (got %d, need %d)", name, abi->abi_version,
                     HAVEL_TOOLKIT_ABI_VERSION);
    free(path);
    return NULL;
  }

  register_loaded(loader, lib_name, path, handle);
  free(path);
  return abi;
}

void havel_loader_set_stdlib_path(HavelLoader *loader, const char *path) {
  if (!loader || !path)
    return;
  snprintf(loader->stdlib_path, sizeof(loader->stdlib_path), "%s", path);
}

const char *havel_loader_get_stdlib_path(const HavelLoader *loader) {
  if (!loader)
    return NULL;
  return loader->stdlib_path[0] ? loader->stdlib_path : NULL;
}

void havel_loader_add_script_path(HavelLoader *loader, const char *path) {
  if (!loader || !path)
    return;
  if (loader->script_path_count >= MAX_SCRIPT_PATHS)
    return;
  loader->script_paths[loader->script_path_count++] = strdup(path);
}

int havel_loader_get_script_path_count(const HavelLoader *loader) {
  if (!loader)
    return 0;
  return loader->script_path_count;
}

const char *havel_loader_get_script_path(const HavelLoader *loader, int index) {
  if (!loader || index < 0 || index >= loader->script_path_count)
    return NULL;
  return loader->script_paths[index];
}

int havel_loader_is_cached(HavelLoader *loader, const char *key) {
  if (!loader || !key)
    return 0;
  for (int i = 0; i < loader->cache_count; i++) {
    if (loader->cache[i].used && strcmp(loader->cache[i].key, key) == 0)
      return 1;
  }
  return 0;
}

void havel_loader_put_cache(HavelLoader *loader, const char *key, uint64_t value) {
  if (!loader || !key)
    return;
  for (int i = 0; i < loader->cache_count; i++) {
    if (loader->cache[i].used && strcmp(loader->cache[i].key, key) == 0) {
      loader->cache[i].value = value;
      return;
    }
  }
  if (loader->cache_count >= MAX_CACHE_ENTRIES)
    return;
  int idx = loader->cache_count++;
  snprintf(loader->cache[idx].key, sizeof(loader->cache[idx].key), "%s", key);
  loader->cache[idx].value = value;
  loader->cache[idx].used = 1;
}

int havel_loader_get_cache(HavelLoader *loader, const char *key, uint64_t *out_value) {
  if (!loader || !key || !out_value)
    return 0;
  for (int i = 0; i < loader->cache_count; i++) {
    if (loader->cache[i].used && strcmp(loader->cache[i].key, key) == 0) {
      *out_value = loader->cache[i].value;
      return 1;
    }
  }
  return 0;
}

void havel_loader_clear_cache(HavelLoader *loader) {
  if (!loader)
    return;
  for (int i = 0; i < loader->cache_count; i++)
    loader->cache[i].used = 0;
  loader->cache_count = 0;
}

int havel_loader_has_host_module(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return 0;
  for (int i = 0; i < loader->host_module_count; i++) {
    if (strcmp(loader->host_modules[i], name) == 0)
      return 1;
  }
  return 0;
}

void havel_loader_register_host_module(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return;
  if (havel_loader_has_host_module(loader, name))
    return;
  if (loader->host_module_count >= MAX_HOST_MODULES)
    return;
  loader->host_modules[loader->host_module_count++] = strdup(name);
}

void havel_loader_mark_loaded(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return;
  if (havel_loader_was_loaded(loader, name))
    return;
  if (loader->loaded_flag_count >= MAX_LOADED_FLAGS)
    return;
  snprintf(loader->loaded_flags[loader->loaded_flag_count], 256, "%s", name);
  loader->loaded_flag_count++;
}

int havel_loader_was_loaded(HavelLoader *loader, const char *name) {
  if (!loader || !name)
    return 0;
  for (int i = 0; i < loader->loaded_flag_count; i++) {
    if (strcmp(loader->loaded_flags[i], name) == 0)
      return 1;
  }
  return 0;
}

static int is_absolute_path(const char *path) {
  if (!path)
    return 0;
  return path[0] == '/';
}

static int is_relative_import(const char *path) {
  if (!path)
    return 0;
  return (path[0] == '.' && path[1] == '/') || (path[0] == '.' && path[1] == '.' && path[2] == '/');
}

static int string_ends_with(const char *s, const char *suffix) {
  size_t slen = strlen(s);
  size_t suflen = strlen(suffix);
  if (suflen > slen)
    return 0;
  return strcmp(s + slen - suflen, suffix) == 0;
}

static int string_starts_with(const char *s, const char *prefix) {
  return strncmp(s, prefix, strlen(prefix)) == 0;
}

static char *extract_module_name(const char *filename, const char *prefix, const char *suffix) {
  size_t plen = strlen(prefix);
  size_t slen = strlen(suffix);
  size_t flen = strlen(filename);
  if (flen <= plen + slen)
    return NULL;
  if (!string_starts_with(filename, prefix))
    return NULL;
  if (!string_ends_with(filename, suffix))
    return NULL;
  size_t namelen = flen - plen - slen;
  char *name = (char *)malloc(namelen + 1);
  if (!name)
    return NULL;
  memcpy(name, filename + plen, namelen);
  name[namelen] = '\0';
  return name;
}

static void make_path(char *buf, size_t bufsz, const char *dir, const char *name, const char *ext) {
  if (dir && dir[0]) {
    if (name && name[0])
      snprintf(buf, bufsz, "%s/%s%s", dir, name, ext ? ext : "");
    else
      snprintf(buf, bufsz, "%s%s", dir, ext ? ext : "");
  } else {
    snprintf(buf, bufsz, "%s%s", name ? name : "", ext ? ext : "");
  }
}

static void replace_extension(char *buf, size_t bufsz, const char *path, const char *old_ext,
                              const char *new_ext) {
  size_t len = strlen(path);
  size_t old_len = strlen(old_ext);
  size_t new_len = strlen(new_ext);
  if (len + new_len - old_len + 1 > bufsz) {
    buf[0] = 0;
    return;
  }
  if (string_ends_with(path, old_ext)) {
    size_t base_len = len - old_len;
    memcpy(buf, path, base_len);
    memcpy(buf + base_len, new_ext, new_len + 1);
  } else {
    snprintf(buf, bufsz, "%s%s", path, new_ext);
  }
}

static int pick_hv_or_hvc(const char *dir, const char *name, HavelResolvedModule *out,
                          HavelSourceType hv_type) {
  char hv_path[1024];
  char hvc_path[1024];

  make_path(hv_path, sizeof(hv_path), dir, name, ".hv");
  make_path(hvc_path, sizeof(hvc_path), dir, name, ".hvc");

  int hv_exists = file_exists(hv_path);
  int hvc_exists = file_exists(hvc_path);

  if (hvc_exists && hv_exists) {
    time_t hvc_time, hv_time;
    int have_hvc_time = (file_mtime(hvc_path, &hvc_time) == 0);
    int have_hv_time = (file_mtime(hv_path, &hv_time) == 0);
    if (have_hvc_time && have_hv_time && hvc_time >= hv_time) {
      out->type = HAVEL_SOURCE_BYTECODE_CACHE;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", hvc_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", name);
      return 1;
    }
    out->type = hv_type;
    snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", hv_path);
    snprintf(out->original_name, sizeof(out->original_name), "%s", name);
    return 1;
  }

  if (hvc_exists) {
    out->type = HAVEL_SOURCE_BYTECODE_CACHE;
    snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", hvc_path);
    snprintf(out->original_name, sizeof(out->original_name), "%s", name);
    return 1;
  }

  if (hv_exists) {
    out->type = hv_type;
    snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", hv_path);
    snprintf(out->original_name, sizeof(out->original_name), "%s", name);
    return 1;
  }

  return 0;
}

int havel_loader_resolve(HavelLoader *loader, const char *module_path, const char *script_dir,
                         HavelResolvedModule *out) {
  if (!loader || !module_path || !out)
    return 0;
  memset(out, 0, sizeof(*out));

  const char *name = module_path;

  if (is_absolute_path(module_path)) {
    if (file_exists(module_path)) {
      out->type = HAVEL_SOURCE_USER;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", module_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", module_path);
      return 1;
    }
    char hvc_path[1024];
    replace_extension(hvc_path, sizeof(hvc_path), module_path, ".hv", ".hvc");
    if (file_exists(hvc_path)) {
      out->type = HAVEL_SOURCE_BYTECODE_CACHE;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", hvc_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", module_path);
      return 1;
    }
    return 0;
  }

  if (is_relative_import(module_path)) {
    char resolved[1024];
    make_path(resolved, sizeof(resolved), script_dir, module_path, NULL);
    if (file_exists(resolved)) {
      out->type = HAVEL_SOURCE_USER;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", resolved);
      snprintf(out->original_name, sizeof(out->original_name), "%s", module_path);
      return 1;
    }
    char hvc_path[1024];
    if (string_ends_with(module_path, ".hv")) {
      size_t len = strlen(module_path);
      memcpy(hvc_path, module_path, len - 3);
      memcpy(hvc_path + len - 3, ".hvc", 5);
      char full_hvc[1024];
      make_path(full_hvc, sizeof(full_hvc), script_dir, hvc_path, NULL);
      if (file_exists(full_hvc)) {
        out->type = HAVEL_SOURCE_BYTECODE_CACHE;
        snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", full_hvc);
        snprintf(out->original_name, sizeof(out->original_name), "%s", module_path);
        return 1;
      }
    } else {
      char full_hvc[1024];
      make_path(full_hvc, sizeof(full_hvc), script_dir, module_path, ".hvc");
      if (file_exists(full_hvc)) {
        out->type = HAVEL_SOURCE_BYTECODE_CACHE;
        snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", full_hvc);
        snprintf(out->original_name, sizeof(out->original_name), "%s", module_path);
        return 1;
      }
    }
    return 0;
  }

  if (havel_loader_is_cached(loader, name)) {
    out->type = HAVEL_SOURCE_CACHED;
    out->resolved_path[0] = 0;
    snprintf(out->original_name, sizeof(out->original_name), "%s", name);
    return 1;
  }

  if (script_dir && script_dir[0]) {
    if (pick_hv_or_hvc(script_dir, name, out, HAVEL_SOURCE_USER))
      return 1;

    char pkg_dir[1024];
    make_path(pkg_dir, sizeof(pkg_dir), script_dir, name, NULL);
    if (pick_hv_or_hvc(pkg_dir, name, out, HAVEL_SOURCE_USER))
      return 1;
  }

  if (loader->stdlib_path[0]) {
    if (pick_hv_or_hvc(loader->stdlib_path, name, out, HAVEL_SOURCE_STDLIB))
      return 1;
  }

  {
    const char *home = getenv("HOME");
    if (home) {
      char pkg_base[1024];
      snprintf(pkg_base, sizeof(pkg_base), "%s/.havel/packages", home);
      char pkg_dir[1024];
      make_path(pkg_dir, sizeof(pkg_dir), pkg_base, name, NULL);
      if (pick_hv_or_hvc(pkg_dir, name, out, HAVEL_SOURCE_PACKAGE))
        return 1;
    }
  }

  for (int i = 0; i < loader->script_path_count; i++) {
    const char *sp = loader->script_paths[i];
    if (pick_hv_or_hvc(sp, name, out, HAVEL_SOURCE_USER))
      return 1;

    char pkg_dir[1024];
    make_path(pkg_dir, sizeof(pkg_dir), sp, name, NULL);
    if (pick_hv_or_hvc(pkg_dir, name, out, HAVEL_SOURCE_USER))
      return 1;
  }

  const char *suffix = platform_suffix();
  for (int i = 0; i < loader->script_path_count; i++) {
    const char *sp = loader->script_paths[i];
    char so_path[1024];
    snprintf(so_path, sizeof(so_path), "%s/%s%s", sp, name, suffix);
    if (file_exists(so_path)) {
      out->type = HAVEL_SOURCE_NATIVE_EXTENSION;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", so_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", name);
      return 1;
    }
    snprintf(so_path, sizeof(so_path), "%s/libhavel_%s%s", sp, name, suffix);
    if (file_exists(so_path)) {
      out->type = HAVEL_SOURCE_NATIVE_EXTENSION;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", so_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", name);
      return 1;
    }
    // Also try havel_mod_<name>.so (plugin naming convention)
    snprintf(so_path, sizeof(so_path), "%s/havel_mod_%s%s", sp, name, suffix);
    if (file_exists(so_path)) {
      out->type = HAVEL_SOURCE_NATIVE_EXTENSION;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", so_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", name);
      return 1;
    }
  }

  // Also check search_paths (extension/module paths) for havel_mod_<name>.so
  for (int i = 0; i < loader->search_path_count; i++) {
    const char *sp = loader->search_paths[i];
    char so_path[1024];
    snprintf(so_path, sizeof(so_path), "%s/havel_mod_%s%s", sp, name, suffix);
    if (file_exists(so_path)) {
      out->type = HAVEL_SOURCE_NATIVE_EXTENSION;
      snprintf(out->resolved_path, sizeof(out->resolved_path), "%s", so_path);
      snprintf(out->original_name, sizeof(out->original_name), "%s", name);
      return 1;
    }
  }

  if (havel_loader_has_host_module(loader, name)) {
    out->type = HAVEL_SOURCE_HOST_BUILTIN;
    out->resolved_path[0] = 0;
    snprintf(out->original_name, sizeof(out->original_name), "%s", name);
    return 1;
  }

  return 0;
}

const HavelModuleABI *havel_loader_probe_module(HavelLoader *loader, const char *name,
                                                HavelModuleInfo *out_info) {
  if (!loader || !name)
    return NULL;

  char lib_name[300];
  snprintf(lib_name, sizeof(lib_name), "havel_mod_%s", name);

  for (int i = 0; i < loader->loaded_count; i++) {
    if (strcmp(loader->loaded[i].name, lib_name) == 0 && loader->loaded[i].is_loaded) {
      HavelModuleInfoFn info_fn =
          (HavelModuleInfoFn)havel_loader_sym(loader->loaded[i].handle, "havel_module_info");
      if (!info_fn)
        return NULL;
      const HavelModuleABI *abi = info_fn();
      if (!abi || abi->abi_version < 2)
        return abi;
      if (out_info) {
        snprintf(out_info->name, sizeof(out_info->name), "%s", abi->name ? abi->name : name);
        out_info->alias_count = 0;
        for (int j = 0; j < 8 && abi->aliases[j]; j++) {
          snprintf(out_info->aliases[j], sizeof(out_info->aliases[j]), "%s", abi->aliases[j]);
          out_info->alias_count++;
        }
        out_info->eager = abi->eager;
      }
      return abi;
    }
  }

  char *path = find_library(loader, lib_name);
  if (!path)
    return NULL;

  void *handle = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
  if (!handle) {
    free(path);
    return NULL;
  }

  HavelModuleInfoFn info_fn = (HavelModuleInfoFn)havel_loader_sym(handle, "havel_module_info");
  if (!info_fn) {
    dlclose(handle);
    free(path);
    return NULL;
  }

  const HavelModuleABI *abi = info_fn();
  if (!abi) {
    dlclose(handle);
    free(path);
    return NULL;
  }

  if (abi->abi_version != HAVEL_MODULE_ABI_VERSION) {
    dlclose(handle);
    free(path);
    return NULL;
  }

  {
    const char *plugin_id = abi->build_id;
    const char *host_id = HAVEL_MODULE_BUILD_ID_STR(HAVEL_MODULE_BUILD_ID);
    if (!plugin_id || strcmp(plugin_id, host_id) != 0) {
      HAVEL_LOGF_ERROR("module '%s': build id mismatch (plugin %s, host %s) - stale plugin "
                       "compiled against different VM headers; rebuild the module",
                       name, plugin_id ? plugin_id : "(none)", host_id);
      dlclose(handle);
      free(path);
      return NULL;
    }
  }

  register_loaded(loader, lib_name, path, handle);
  free(path);

  if (out_info) {
    snprintf(out_info->name, sizeof(out_info->name), "%s", abi->name ? abi->name : name);
    out_info->alias_count = 0;
    for (int j = 0; j < 8 && abi->aliases[j]; j++) {
      snprintf(out_info->aliases[j], sizeof(out_info->aliases[j]), "%s", abi->aliases[j]);
      out_info->alias_count++;
    }
    out_info->eager = abi->eager;
  }

  return abi;
}

/* Build the alias map from plugin metadata. Discovery order:
 * 1. Plugins already registered in the loaded list - probe is metadata-only
 *    (no dlopen, no register_fn).
 * 2. havel_mod_*.so files in the search paths not yet loaded - probed via
 *    havel_loader_probe_module, which dlopens (running the plugin's ELF
 *    constructors, which for havel plugins are trivial static ABI structs)
 *    and keeps it registered; register_fn is never invoked. */
static void alias_map_build(HavelLoader *loader) {
  for (int i = 0; i < loader->loaded_count; i++) {
    if (!loader->loaded[i].is_loaded)
      continue;
    if (strncmp(loader->loaded[i].name, "havel_mod_", 10) != 0)
      continue;
    const char *stem = loader->loaded[i].name + 10;
    HavelModuleInfoFn info_fn =
        (HavelModuleInfoFn)havel_loader_sym(loader->loaded[i].handle, "havel_module_info");
    if (!info_fn)
      continue;
    const HavelModuleABI *abi = info_fn();
    if (!abi || !abi->name)
      continue;
    alias_map_add(loader, abi->name, stem);
    for (int j = 0; j < HAVEL_MODULE_MAX_ALIASES && abi->aliases[j]; j++) {
      alias_map_add(loader, abi->aliases[j], stem);
    }
  }

  const char *suffix = platform_suffix();
  for (int si = 0; si < loader->search_path_count; si++) {
    DIR *d = opendir(loader->search_paths[si]);
    if (!d)
      continue;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
      char *stem = extract_module_name(entry->d_name, "havel_mod_", suffix);
      if (!stem)
        continue;
      int known = 0;
      for (int k = 0; k < loader->alias_map_count && !known; k++) {
        if (strcmp(loader->alias_map[k].canonical, stem) == 0)
          known = 1;
      }
      for (int k = 0; k < loader->loaded_count && !known; k++) {
        char ln[300];
        snprintf(ln, sizeof(ln), "havel_mod_%s", stem);
        if (strcmp(loader->loaded[k].name, ln) == 0 && loader->loaded[k].is_loaded)
          known = 1;
      }
      if (known) {
        free(stem);
        continue;
      }
      HavelModuleInfo info;
      const HavelModuleABI *abi = havel_loader_probe_module(loader, stem, &info);
      if (abi && abi->name) {
        alias_map_add(loader, abi->name, stem);
        for (int j = 0; j < HAVEL_MODULE_MAX_ALIASES && abi->aliases[j]; j++) {
          alias_map_add(loader, abi->aliases[j], stem);
        }
      }
      free(stem);
    }
    closedir(d);
  }
}

int havel_loader_scan_modules(HavelLoader *loader, HavelModuleInfo *out, int max_out) {
  if (!loader || !out || max_out <= 0)
    return 0;

  const char *suffix = platform_suffix();
  const char *prefix = "havel_mod_";
  int count = 0;

  for (int si = 0; si < loader->search_path_count && count < max_out; si++) {
    const char *dir = loader->search_paths[si];
    DIR *d = opendir(dir);
    if (!d) {
      continue;
    }

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL && count < max_out) {
      char *mod_name = extract_module_name(entry->d_name, prefix, suffix);
      if (!mod_name)
        continue;

      int already = 0;
      for (int k = 0; k < count; k++) {
        if (strcmp(out[k].name, mod_name) == 0) {
          already = 1;
          break;
        }
      }
      if (already) {
        free(mod_name);
        continue;
      }

      HavelModuleInfo info;
      const HavelModuleABI *abi = havel_loader_probe_module(loader, mod_name, &info);
      if (abi) {
        out[count] = info;
        count++;
      }
      free(mod_name);
    }
    closedir(d);
  }

  return count;
}
