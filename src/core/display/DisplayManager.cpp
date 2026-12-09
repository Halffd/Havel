#include "core/display/DisplayManager.hpp"
#include "utils/ExitHandler.hpp"
#include "utils/HeadlessRuntime.hpp"
#include "utils/Logger.hpp"
#include "havel_platform.h"
#if HAVEL_PLATFORM_WINDOWS
#include "havel-lang/compiler/platform/file.hpp"
#endif
#if HAVEL_PLATFORM_POSIX
#include "x11.h"
#include <X11/extensions/Xrandr.h>
#endif
#if HAVEL_PLATFORM_WINDOWS
#include <windows.h>
#endif
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>

#ifdef __WAYLAND__
#include <wayland-client.h>
// Include your Wayland protocol headers
#include "xdg-output-unstable-v1-client-protocol.h"
#endif

namespace havel {
#if HAVEL_PLATFORM_POSIX
Display *DisplayManager::display = nullptr;
::Window DisplayManager::root = 0;
std::recursive_mutex DisplayManager::displayMutex;
#endif
bool DisplayManager::initialized = false;
bool DisplayManager::headlessMode = false;
std::vector<DisplayManager::MonitorInfo> DisplayManager::cached_monitors;

void DisplayManager::Initialize() {
  if (initialized) return;
  // headlessMode alone is not enough: it is a settable flag, so a caller that
  // touches the display before SetHeadlessMode() (or forgets it entirely)
  // would fall through to the ":0" fallback below and attach to the real
  // session. HAVEL_HEADLESS is in the environment from the process's first
  // instruction, so treat it as authoritative.
  if (headlessMode || isHeadlessRuntime()) return;
#if HAVEL_PLATFORM_WINDOWS
  // Windows has no Display connection to make. Monitor enumeration goes
  // through EnumDisplayMonitors, which needs no setup, so being "initialized"
  // means only that headless was not requested.
  initialized = true;
  registerExitCleanup([]() { DisplayManager::Close(); });
#else
  // The same mutex Close() takes: opening a connection publishes the
  // pointer, and a concurrent close must not free it halfway through.
  std::lock_guard<std::recursive_mutex> lock(displayMutex);
  const char* displayName = std::getenv("DISPLAY");
    if (!displayName || displayName[0] == '\0') {
      displayName = ":0";
    }
    display = XOpenDisplay(displayName);
    if (display) {
      root = DefaultRootWindow(display);
      XSetErrorHandler(X11ErrorHandler);
      XSetIOErrorHandler([](Display *display) -> int {
        (void)display;
        havel::fatal("X11 I/O Error - Display connection lost");
        havel::exit(ExitReason::Forced, EXIT_FAILURE);
        return 0;
      });
      initialized = true;
      registerExitCleanup([]() {
        DisplayManager::Close();
      });
    }
#endif
}

#if HAVEL_PLATFORM_POSIX
void DisplayManager::Close() {
  // Take the display mutex before touching the connection. Without it,
  // Close() can free the Display* while another thread is between its
  // liveness check and its X request (X11IOBackend::Cleanup, the REPL's
  // grab-suspend callback), and that request then runs against freed
  // memory - SIGSEGV in _XReply.
  std::lock_guard<std::recursive_mutex> lock(displayMutex);
  if (display) {
    XUngrabKeyboard(display, CurrentTime);
    XUngrabPointer(display, CurrentTime);
    XUngrabKey(display, AnyKey, AnyModifier, root ? root : DefaultRootWindow(display));
    XUngrabButton(display, AnyButton, AnyModifier, root ? root : DefaultRootWindow(display));
    XSync(display, x11::XFalse);
    XCloseDisplay(display);
    display = nullptr;
    initialized = false;
    cached_monitors.clear();
  }
}

Display *DisplayManager::WithDisplay(const std::function<void(Display *)> &fn) {
  std::lock_guard<std::recursive_mutex> lock(displayMutex);
  if (!display) {
    return nullptr;
  }
  fn(display);
  return display;
}
#else
void DisplayManager::Close() {
  // Windows owns no X connection: Initialize() only sets the "initialized"
  // flag and monitor enumeration goes through EnumDisplayMonitors. Close()
  // still has to exist - Initialize() registers it as an exit cleanup and
  // the header declares it unconditionally - so it only clears the flag.
  initialized = false;
}
#endif

#if HAVEL_PLATFORM_POSIX
Display *DisplayManager::GetDisplay() {
  Initialize();
  // The mutex keeps the pointer read consistent with a concurrent Close().
  // The caller still gets a raw pointer: it must not assume the connection
  // stays alive after this returns. Use WithDisplay() when the pointer is
  // used for X traffic.
  std::lock_guard<std::recursive_mutex> lock(displayMutex);
  if (!display || display == (Display *)0xbebebebebebebebe) {
        havel::error("X11 display is invalid or corrupted");
    return nullptr;
  }
  return display;
}
#endif

#if HAVEL_PLATFORM_POSIX
::Window DisplayManager::GetRootWindow() {
  Initialize();
  if (!display) {
    throw std::runtime_error("No X11 display available");
  }
  return root;
}
#endif

#if HAVEL_PLATFORM_POSIX
bool DisplayManager::IsInitialized() { return display != nullptr; }
#else
// No connection to hold: on Windows "initialized" is the flag Initialize()
// sets once headless mode has been ruled out.
bool DisplayManager::IsInitialized() { return initialized; }
#endif

// ===== MONITOR MANAGEMENT METHODS =====

std::vector<DisplayManager::MonitorInfo> DisplayManager::GetMonitors() {
  Initialize();
  if (cached_monitors.empty()) {
    RefreshMonitorCache();
  }
  return cached_monitors;
}

DisplayManager::MonitorInfo DisplayManager::GetMonitorAt(int x, int y) {
  auto monitors = GetMonitors();
  for (const auto &monitor : monitors) {
    if (IsPointOnMonitor(x, y, monitor)) {
      return monitor;
    }
  }
  // Return primary as fallback
  return GetPrimaryMonitor();
}

DisplayManager::MonitorInfo DisplayManager::GetPrimaryMonitor() {
  auto monitors = GetMonitors();

  // First, try to find explicitly marked primary
  for (const auto &monitor : monitors) {
    if (monitor.isPrimary) {
      return monitor;
    }
  }

  // Fallback: return first monitor or empty if none
  if (!monitors.empty()) {
    return monitors[0];
  }

  // Return empty monitor info if no monitors found
  return MonitorInfo{};
}

DisplayManager::MonitorInfo
DisplayManager::GetMonitorByName(const std::string &name) {
  auto monitors = GetMonitors();
  for (const auto &monitor : monitors) {
    if (monitor.name == name) {
      return monitor;
    }
  }
  return MonitorInfo{}; // Return empty if not found
}

DisplayManager::MonitorInfo DisplayManager::GetMonitorByID(wID id) {
  auto monitors = GetMonitors();
  for (const auto &monitor : monitors) {
    if (monitor.id == id) {
      return monitor;
    }
  }
  return MonitorInfo{}; // Return empty if not found
}

DisplayManager::MonitorInfo DisplayManager::GetMonitorByIndex(int index) {
  auto monitors = GetMonitors();
  if (index >= 0 && index < static_cast<int>(monitors.size())) {
    return monitors[index];
  }
  return MonitorInfo{}; // Return empty if index out of range
}

bool DisplayManager::IsPointOnMonitor(int x, int y,
                                      const MonitorInfo &monitor) {
  return (x >= monitor.x && x < monitor.x + monitor.width && y >= monitor.y &&
          y < monitor.y + monitor.height);
}

std::string DisplayManager::GetMonitorNameAt(int x, int y) {
  auto monitor = GetMonitorAt(x, y);
  return monitor.name;
}

void DisplayManager::RefreshMonitorCache() {
  cached_monitors.clear();

  // Detect display method (could be made configurable)
  const char *waylandDisplay = std::getenv("WAYLAND_DISPLAY");
  if (waylandDisplay && strlen(waylandDisplay) > 0) {
#ifdef __WAYLAND__
    cached_monitors = GetMonitorsWayland();
    if (!cached_monitors.empty()) {
      return;
    }
#endif
  }

#if HAVEL_PLATFORM_WINDOWS
  cached_monitors = GetMonitorsWindows();
#else
  // Fall back to X11
  cached_monitors = GetMonitorsX11();
#endif
}

#if HAVEL_PLATFORM_POSIX
std::vector<DisplayManager::MonitorInfo> DisplayManager::GetMonitorsX11() {
  std::vector<MonitorInfo> monitors;

  if (!display) {
        havel::error("X11 display not initialized");
    return monitors;
  }

  XRRScreenResources *screen_res = XRRGetScreenResourcesCurrent(display, root);
  if (!screen_res) {
        havel::error("Failed to get X11 screen resources");
    return monitors;
  }

  // Get primary output
  RROutput primary_output = XRRGetOutputPrimary(display, root);

  for (int i = 0; i < screen_res->noutput; ++i) {
    XRROutputInfo *output_info =
        XRRGetOutputInfo(display, screen_res, screen_res->outputs[i]);
    if (output_info && output_info->connection == RR_Connected &&
        output_info->crtc) {

      XRRCrtcInfo *crtc_info =
          XRRGetCrtcInfo(display, screen_res, output_info->crtc);
      if (crtc_info) {
        MonitorInfo monitor;
        monitor.name = std::string(output_info->name);
        monitor.x = crtc_info->x;
        monitor.y = crtc_info->y;
        monitor.width = crtc_info->width;
        monitor.height = crtc_info->height;
        monitor.isPrimary = (screen_res->outputs[i] == primary_output);
        monitor.id = screen_res->outputs[i];
        monitor.crtc_id = output_info->crtc;

 monitors.push_back(monitor);

 XRRFreeCrtcInfo(crtc_info);
      }
    }
    if (output_info) {
      XRRFreeOutputInfo(output_info);
    }
  }

  XRRFreeScreenResources(screen_res);

  // If no primary was found, mark first monitor as primary
  if (!monitors.empty() && primary_output == 0) {
    monitors[0].isPrimary = true;
  }

  return monitors;
}

#ifdef __WAYLAND__
std::vector<DisplayManager::MonitorInfo> DisplayManager::GetMonitorsWayland() {
  std::vector<MonitorInfo> monitors;

  // Note: Full Wayland implementation would require setting up
  // the Wayland registry, output manager, and handling async events.
  // This is a simplified placeholder that should be expanded based on
  // your specific Wayland protocol integration.

    havel::warning("Wayland monitor detection not fully implemented");

  // You would implement this similar to how BrightnessManager handles Wayland:
  // 1. Connect to Wayland display
  // 2. Get registry and bind to xdg-output protocol
  // 3. Iterate through outputs and collect geometry info
  // 4. Handle async events to populate monitor info

  return monitors;
}
#endif

// ===== ERROR HANDLING =====

int DisplayManager::X11ErrorHandler(Display *display, XErrorEvent *event) {
  // Suppress common Wayland/XWayland errors
  if (event->error_code == 3) { // BadWindow
    return 0;                   // Suppress BadWindow errors
  }
  if (event->error_code == 9) { // BadDrawable
    return 0;                   // Suppress BadDrawable errors
  }

  char errorText[256];
  XGetErrorText(display, event->error_code, errorText, sizeof(errorText));
    havel::error("X11 Error: {} (code: {}, request: {}, minor: {})",
                errorText, static_cast<int>(event->error_code),
                static_cast<int>(event->request_code),
                static_cast<int>(event->minor_code));
  return 0; // Continue execution
}

#endif  // HAVEL_PLATFORM_POSIX

#if HAVEL_PLATFORM_WINDOWS

namespace {
struct MonitorEnumCtx {
  std::vector<DisplayManager::MonitorInfo> *list;
};

BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT rect, LPARAM param) {
  auto *ctx = reinterpret_cast<MonitorEnumCtx *>(param);
  DisplayManager::MonitorInfo info{};
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (::GetMonitorInfoW(hMonitor, &mi)) {
    info.name      = platform::wide_to_utf8(std::wstring(mi.szDevice));
    info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  }
  if (rect) {
    info.x      = rect->left;
    info.y      = rect->top;
    info.width  = rect->right  - rect->left;
    info.height = rect->bottom - rect->top;
  }
  // HMONITOR is the monitor identity on Windows; XRandR output/crtc have no
  // counterpart, so both fields carry the handle.
  info.id      = reinterpret_cast<wID>(hMonitor);
  info.crtc_id = reinterpret_cast<wID>(hMonitor);
  ctx->list->push_back(info);
  return TRUE;
}
}  // namespace

std::vector<DisplayManager::MonitorInfo> DisplayManager::GetMonitorsWindows() {
  std::vector<MonitorInfo> monitors;
  MonitorEnumCtx ctx{&monitors};
  ::EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc,
                        reinterpret_cast<LPARAM>(&ctx));
  return monitors;
}

#endif  // HAVEL_PLATFORM_WINDOWS

// ===== CLEANUP =====

DisplayManager::Cleanup::~Cleanup() {
#if HAVEL_PLATFORM_POSIX
  // Same mutex Close() takes: this destructor frees the connection, so it
  // must not run while another thread is using it. The destructor was
  // previously an unsynchronised XCloseDisplay - a second way to free the
  // connection under a live user.
  std::lock_guard<std::recursive_mutex> lock(displayMutex);
  if (display) {
    XCloseDisplay(display);
    display = nullptr;
    initialized = false;
  }
#endif
}
std::vector<std::string> DisplayManager::GetMonitorNames() {
  auto monitors = GetMonitors();
  std::vector<std::string> names;
  for (const auto &monitor : monitors) {
    names.push_back(monitor.name);
  }
  return names;
}
} // namespace havel
