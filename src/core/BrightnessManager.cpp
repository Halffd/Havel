#include "havel_platform.h"
#include "x11.h"
#include "core/display/DisplayManager.hpp"
#include <fstream>
#include <sstream>
#include <cstdlib>
#include "BrightnessManager.hpp"
#include "../utils/Logger.hpp"
#include "core/config/ConfigManager.hpp"
#include "window/WindowManagerDetector.hpp"
#include <algorithm>
#include <cmath>

#ifdef __WAYLAND__
#include <wayland-client.h>
#endif
#if HAVEL_PLATFORM_POSIX
// Backlight sysfs access. Windows drives the panel through the GDI gamma ramp
// instead, so none of these exist there.
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
// GDI gamma ramp access. The shim is what defines NOMINMAX: a plain
// <windows.h> defines min/max macros that turn every std::min/std::max in this
// file into std::( and MSVC rejects it. The shim also guards itself, so this is
// safe to include unconditionally.
#include "havel-lang/compiler/platform/platform_win.hpp"

#ifdef __WAYLAND__
// Wayland protocols
extern "C" {
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
}
#endif

#ifdef __WAYLAND__
// Wayland globals
static struct wl_display *wl_display = nullptr;
static struct wl_registry *wl_registry = nullptr;
static struct zwlr_gamma_control_manager_v1 *gamma_control_manager = nullptr;
static struct zxdg_output_manager_v1 *xdg_output_manager = nullptr;
#endif

#ifdef __WAYLAND__
// Wayland output structure
struct WaylandOutput {
  struct wl_output *wl_output = nullptr;
  struct zxdg_output_v1 *xdg_output = nullptr;
  std::string name;
  int32_t width = 0;
  int32_t height = 0;
  bool done = false;
  uint32_t registry_name = 0;
};
#endif

#ifdef __WAYLAND__
// Wayland globals for output tracking
static std::vector<WaylandOutput> wayland_outputs;
static std::mutex wayland_mutex;

#endif

namespace havel {

#if HAVEL_PLATFORM_WINDOWS
namespace {

// GDI ramps are a fixed 3 x WORD table, 256 entries per channel.
constexpr int kWinGammaSize = 256;

// Opens a display DC for a monitor named the way DisplayManager::GetMonitorNames()
// names them: the UTF-8 form of GetMonitorInfoW szDevice, e.g. "\\.\DISPLAY1".
// That is the same string CreateDCW wants, so one identifier covers both.
// An empty name opens the primary display, which is what the all-monitor
// overloads use. Returns null when there is no display device at all, which
// is the normal case under the headless sandbox.
HDC openMonitorDC(const std::string &monitor) {
  if (monitor.empty()) {
    return ::CreateDCW(nullptr, nullptr, nullptr, nullptr);
  }
  const std::wstring device(monitor.begin(), monitor.end());
  return ::CreateDCW(nullptr, device.c_str(), nullptr, nullptr);
}

}  // namespace
#endif  // HAVEL_PLATFORM_WINDOWS

// === CONSTRUCTOR/DESTRUCTOR ===
BrightnessManager::BrightnessManager() {
  // Check if we're running under Wayland
  const char *wayland_display = getenv("WAYLAND_DISPLAY");
  const char *xdg_session_type = getenv("XDG_SESSION_TYPE");

  if (WindowManagerDetector::IsWayland()) {
    // Running under Wayland
    try {
#ifdef __WAYLAND__
      initializeWayland();
      displayMethod = "wayland";
      debug("Initialized Wayland backend");
#else
      error("Wayland support not compiled in!");
#endif
    } catch (const std::exception &e) {
      error("Failed to initialize Wayland backend: " + std::string(e.what()));
      // Fall back to X11
#if !HAVEL_PLATFORM_WINDOWS
      x11_display = DisplayManager::GetDisplay();
      x11_root = DisplayManager::GetRootWindow();
      displayMethod = "x11";
#endif
    }
  } else {
#if HAVEL_PLATFORM_WINDOWS
    // Windows has no X11 display to probe and no WAYLAND_DISPLAY to honour.
    // Enumerate through DisplayManager and drive each panel through the GDI
    // gamma ramp; "none" means no display device, which is expected headless.
    DisplayManager::Initialize();
    displayMethod = "gdi";
    if (DisplayManager::GetMonitors().empty()) {
      displayMethod = "none";
      debug("No display devices available; brightness control is inactive");
    }
#else
    // Default to X11. GetDisplay() returns null under the headless sandbox
    // instead of throwing, but GetRootWindow() does throw -- and an
    // unconstructed BrightnessManager cannot serve the display-independent
    // parts of this class (gamma ramp readback, RGB curve math). Degrade to
    // "no display" rather than making construction depend on a live session.
    x11_display = DisplayManager::GetDisplay();
    if (x11_display) {
      x11_root = DisplayManager::GetRootWindow();
      displayMethod = "x11";
    } else {
      displayMethod = "none";
      debug("No X11 display available; brightness control is inactive");
    }
#endif
  }

  vector<string> monitors = getConnectedMonitors();
  if (!monitors.empty()) {
    primaryMonitor = monitors[0];
    for (string monitor : monitors) {
      brightness[monitor] = getBrightness(monitor);
      info("Brightness for " + monitor + ": " +
           std::to_string(brightness[monitor]));
      temperature[monitor] = getTemperature(monitor);
      info("Temperature for " + monitor + ": " +
           std::to_string(temperature[monitor]));
    }
    // Apply initial settings if auto-adjust is enabled
    if (dayNightSettings.autoAdjust) {
      applyCurrentTimeSettings();
    }
  } else if (displayMethod == "x11") {
    // Only an actual X11 session with no outputs is odd. Headless is expected.
    error("No monitors detected!");
  }
}

BrightnessManager::~BrightnessManager() {
  disableDayNightMode();

#ifdef __WAYLAND__
  if (wl_display) {
    // Clean up Wayland resources
    if (wl_registry) {
      wl_registry_destroy(wl_registry);
      wl_registry = nullptr;
    }

    // Clean up gamma control manager if it exists
    if (gamma_control_manager) {
      // Note: The protocol doesn't provide a destroy function for the manager
      // as it's a global object managed by the compositor
      gamma_control_manager = nullptr;
    }

    // Clean up XDG output manager if it exists
    if (xdg_output_manager) {
      // Note: The protocol doesn't provide a destroy function for the manager
      xdg_output_manager = nullptr;
    }

    // Clean up outputs
    for (auto &output : wayland_outputs) {
      if (output.xdg_output) {
        zxdg_output_v1_destroy(output.xdg_output);
        output.xdg_output = nullptr;
      }
      if (output.wl_output) {
        wl_output_destroy(output.wl_output);
        output.wl_output = nullptr;
      }
    }
    wayland_outputs.clear();

    // Disconnect from the display
    wl_display_disconnect(wl_display);
    wl_display = nullptr;
  }
#endif
}
string BrightnessManager::getMonitor(int index) {
  return getConnectedMonitors()[index];
}

// === WAYLAND INITIALIZATION ===
#ifdef __WAYLAND__
// Wayland registry listener callbacks
static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface,
                                   uint32_t version) {
  if (strcmp(interface, wl_output_interface.name) == 0) {
    WaylandOutput output;
    const uint32_t wl_output_version =
        std::min(version, 3u); // v3 gives you geometry + scale
    output.wl_output = static_cast<wl_output *>(wl_registry_bind(
        registry, name, &wl_output_interface, wl_output_version));
    output.registry_name = name;
    {
      std::scoped_lock lock(wayland_mutex);
      wayland_outputs.push_back(std::move(output));
    }
  } else if (strcmp(interface, zwlr_gamma_control_manager_v1_interface.name) ==
             0) {
    // One registry global name maps to exactly one interface. Binding this
    // same `name` again as zxdg_output_manager_v1 (as this branch used to do)
    // makes the compositor reject it with
    // "invalid interface for global 17: expected zwlr_gamma_control_manager_v1,
    // got zxdg_output_manager_v1" - a fatal protocol error that aborts the
    // whole connection. The xdg-output global has its own name and its own
    // branch below; bind only gamma here.
    gamma_control_manager =
        static_cast<zwlr_gamma_control_manager_v1 *>(wl_registry_bind(
            registry, name, &zwlr_gamma_control_manager_v1_interface,
            std::min(version, 1u)));
  } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
    xdg_output_manager = static_cast<zxdg_output_manager_v1 *>(
        wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface,
                         std::min(version, 2u)));
  }
}

static void registry_handle_global_remove(void *data,
                                          struct wl_registry *registry,
                                          uint32_t name) {
  // Remove the output with matching registry name
  std::scoped_lock lock(wayland_mutex);
  auto it = std::find_if(wayland_outputs.begin(), wayland_outputs.end(),
                         [name](const WaylandOutput &o) {
                           return o.registry_name == name;
                         });
  if (it != wayland_outputs.end()) {
    wayland_outputs.erase(it);
  }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove};

// XDG output listener callbacks
static void xdg_output_handle_logical_position(
    void *data, struct zxdg_output_v1 *xdg_output, int32_t x, int32_t y) {}

static void xdg_output_handle_logical_size(void *data,
                                           struct zxdg_output_v1 *xdg_output,
                                           int32_t width, int32_t height) {
  auto *output = static_cast<WaylandOutput *>(data);
  output->width = width;
  output->height = height;
}

static void xdg_output_handle_done(void *data,
                                   struct zxdg_output_v1 *xdg_output) {
  auto *output = static_cast<WaylandOutput *>(data);
  output->done = true;
}

static void xdg_output_handle_name(void *data,
                                   struct zxdg_output_v1 *xdg_output,
                                   const char *name) {
  auto *output = static_cast<WaylandOutput *>(data);
  output->name = name;
}

static void xdg_output_handle_description(void *data,
                                          struct zxdg_output_v1 *xdg_output,
                                          const char *description) {}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_output_handle_logical_position,
    .logical_size = xdg_output_handle_logical_size,
    .done = xdg_output_handle_done,
    .name = xdg_output_handle_name,
    // libwayland aborts the process with "listener function for opcode N of
    // zxdg_output_v1 is NULL" when a slot is missing, so every event the
    // protocol defines must have a handler even if it discards the value.
    .description = xdg_output_handle_description};

void BrightnessManager::initializeWayland() {
  // The connection state is file-static and shared by every BrightnessManager
  // instance in the process (each HavelEngine builds its own). A second
  // instance would otherwise re-bind the same registry globals.
  //
  // The mutex must NOT be held across the roundtrips below: dispatching a
  // registry event re-enters registry_handle_global, which takes the same
  // non-recursive mutex, so holding it here self-deadlocks the process inside
  // wl_display_roundtrip (observed: wedged in pthread_mutex_lock under
  // BrightnessManager.cpp initializeWayland -> registry_handle_global).
  if (wl_display) {
    debug("Wayland already connected, reusing existing connection");
    return;
  }

  debug("Initializing Wayland backend...");

  // Connect to the Wayland display
  wl_display = wl_display_connect(nullptr);
  if (!wl_display) {
    error("Failed to connect to Wayland display");
    throw std::runtime_error("Failed to connect to Wayland display");
  }

  debug("Connected to Wayland display");

  // Get the registry and add listener
  wl_registry = wl_display_get_registry(wl_display);
  if (!wl_registry) {
    wl_display_disconnect(wl_display);
    wl_display = nullptr;
    error("Failed to get Wayland registry");
    throw std::runtime_error("Failed to get Wayland registry");
  }

  debug("Got Wayland registry, adding listener...");
  wl_registry_add_listener(wl_registry, &registry_listener, nullptr);

  // Process initial registry events
  debug("Processing initial registry events...");
  if (wl_display_roundtrip(wl_display) == -1) {
    wl_registry_destroy(wl_registry);
    wl_display_disconnect(wl_display);
    wl_display = nullptr;
    error("Failed to process initial registry events");
    throw std::runtime_error("Failed to process initial registry events");
  }

  // Check if we have the required protocols
  if (!gamma_control_manager) {
    error("Compositor doesn't support wlr-gamma-control protocol");
    if (wl_registry)
      wl_registry_destroy(wl_registry);
    if (wl_display)
      wl_display_disconnect(wl_display);
    wl_display = nullptr;
    throw std::runtime_error(
        "Compositor doesn't support wlr-gamma-control protocol");
  }

  debug("Found required Wayland protocols");

  // Set up XDG output for each output if available. Scoped locks only: this
  // block runs while no registry event is being dispatched, but the roundtrip
  // at the end re-enters registry_handle_global, so never hold wayland_mutex
  // across it.
  if (!wayland_outputs.empty()) {
    debug("Setting up XDG outputs...");
    for (auto &output : wayland_outputs) {
      if (output.xdg_output) continue; // one listener per output entry
      {
        std::scoped_lock lock(wayland_mutex);
        if (xdg_output_manager && output.wl_output) {
          output.xdg_output = zxdg_output_manager_v1_get_xdg_output(
              xdg_output_manager, output.wl_output);
        }
      }
      if (output.xdg_output) {
        zxdg_output_v1_add_listener(output.xdg_output, &xdg_output_listener,
                                    &output);
        debug("Added XDG output listener");
      }
    }

    // Wait for all outputs to be configured
    debug("Waiting for output configuration...");
    if (wl_display_roundtrip(wl_display) == -1) {
      error("Failed to configure outputs");
      // Don't fail here, we might still be able to work without XDG output
    }
  } else {
    debug("No Wayland outputs found");
  }

  displayMethod = "wayland";
  debug("Wayland backend initialized successfully");
}
#endif

// === KELVIN TO RGB CONVERSION
// (Tanner Helland algorithm) ===
BrightnessManager::RGBColor BrightnessManager::kelvinToRGB(int kelvin) const {
  kelvin = std::clamp(kelvin, MIN_TEMPERATURE, MAX_TEMPERATURE);
  double temp = kelvin / 100.0;

  double red, green, blue;

  // Calculate Red
  if (temp <= 66) {
    red = 1.0;
  } else {
    red = temp - 60;
    red = 329.698727446 * std::pow(red, -0.1332047592);
    red = std::clamp(red / 255.0, 0.0, 1.0);
  }

  // Calculate Green
  if (temp <= 66) {
    green = temp;
    green = 99.4708025861 * std::log(green) - 161.1195681661;
  } else {
    green = temp - 60;
    green = 288.1221695283 * std::pow(green, -0.0755148492);
  }
  green = std::clamp(green / 255.0, 0.0, 1.0);

  // Calculate Blue
  if (temp >= 66) {
    blue = 1.0;
  } else if (temp <= 19) {
    blue = 0.0;
  } else {
    blue = temp - 10;
    blue = 138.5177312231 * std::log(blue) - 305.0447927307;
    blue = std::clamp(blue / 255.0, 0.0, 1.0);
  }

  return {red, green, blue};
}

// === X11 BACKEND IMPLEMENTATION
// ===
std::vector<std::string> BrightnessManager::getConnectedMonitors() const {
  // If we already have cached monitors and we're not forcing a refresh, return
  // them
  if (!monitors.empty()) {
    return std::vector<std::string>(monitors);
  }

#if HAVEL_PLATFORM_WINDOWS
  // DisplayManager already enumerates through EnumDisplayMonitors and yields
  // GetMonitorInfoW szDevice names, which is what CreateDCW wants.
  monitors.clear();
  for (const auto &name : DisplayManager::GetMonitorNames()) {
    monitors.push_back(name);
  }
  return monitors;
#else
  if (displayMethod == "wayland") {
#ifdef __WAYLAND__
    // Lock the mutex to safely access wayland_outputs
    std::lock_guard<std::mutex> lock(wayland_mutex);

    // Clear any existing monitors
    monitors.clear();

    // Add all connected Wayland outputs to our monitors list
    for (const auto &output : wayland_outputs) {
      if (!output.name.empty()) {
        monitors.push_back(output.name);
        debug("Found Wayland monitor: " + output.name);
      }
    }

    return monitors;
#else
    error("Wayland support not compiled in!");
    return {};
#endif
  } else {
    // Default to X11
    if (!x11_display) {
      error("X11 display not initialized!");
      return {};
    }

    XRRScreenResources *screen_res =
        XRRGetScreenResourcesCurrent(x11_display, x11_root);
    if (!screen_res) {
      error("Failed to get X11 screen resources");
      // DIAG (all-monitors step): an empty list here means increaseBrightness
      // / decreaseBrightness / setBrightness silently do nothing on the
      // 1-arg path while the 2-arg path still works.
      debug(std::string("getConnectedMonitors: XRRGetScreenResourcesCurrent "
                        "failed (display=") +
            (x11_display ? "set" : "null") +
            " root=" + std::to_string(static_cast<uint64_t>(x11_root)) + ")");
      return {};
    }

    monitors.clear();
    for (int i = 0; i < screen_res->noutput; ++i) {
      XRROutputInfo *output_info =
          XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);
      if (output_info && output_info->connection == RR_Connected) {
        monitors.emplace_back(output_info->name);
        debug("Found X11 monitor: " + std::string(output_info->name));
      }
      if (output_info)
        XRRFreeOutputInfo(output_info);
    }

    XRRFreeScreenResources(screen_res);
    return monitors;
  }
#endif
}
// Shadow lift with highlight protection and midtone bias
BrightnessManager::RGBColor BrightnessManager::applyShadowLift(const BrightnessManager::RGBColor& input, double lift) {
  // Early return for no lift
  if (lift <= 0.0001) {
      return input;
  }

  // Get config values with sensible defaults
  const bool doHighlightProtect = Configs::Get().Get<bool>("Brightness.DoHighlightProtect", true);
  const double highlightThreshold = Configs::Get().Get<double>("Brightness.HighlightProtect", 0.9);
  const bool useMidtoneBias = Configs::Get().Get<bool>("Brightness.MidtoneBias", true);
  const double midtoneBiasAmount = Configs::Get().Get<double>("Brightness.MidtoneBiasAmount", 0.5);

  auto processChannel = [&](double channel) -> double {
      const double normalized = std::clamp(channel, 0.0, 1.0);
      double effectiveLift = lift;

      // Apply highlight protection if enabled
      if (doHighlightProtect && normalized > highlightThreshold) {
          const double protectionFactor = (1.0 - normalized) / (1.0 - highlightThreshold);
          effectiveLift *= protectionFactor;
      }

      // Apply midtone bias if enabled
      if (useMidtoneBias) {
          const double bias = std::pow(normalized, midtoneBiasAmount);
          effectiveLift *= bias;
      }

      // Apply shadow lift with gamma adjustment
      const double gammaAdjust = 1.0 / (1.0 + effectiveLift);
      const double gammaLifted = std::pow(normalized, gammaAdjust);
      const double additiveLifted = effectiveLift * (1.0 - normalized);
      
      return std::clamp(gammaLifted + additiveLifted, 0.0, 1.0);
  };

  return {
      processChannel(input.red),
      processChannel(input.green),
      processChannel(input.blue)
  };
}

bool BrightnessManager::setBrightnessAndShadowLift(double brightness, double shadowLift) {
  return setBrightness(brightness) && setShadowLift(shadowLift);
}

bool BrightnessManager::setBrightnessAndShadowLift(const string& monitor, double brightness, double shadowLift){
  return setBrightness(monitor, brightness) && setShadowLift(monitor, shadowLift);
}

// Initialize static member
std::unordered_map<std::string, double> BrightnessManager::monitorShadowLifts;

// === SHADOW LIFT METHODS ===
bool BrightnessManager::setShadowLift(const std::string& monitor, double lift) {
  if (lift < 0.001) lift = 0.0;
  if (lift > 4.0) lift = 4.0;
  if (lift < 0.0 || lift > 4.0) {
      error("Shadow lift must be between 0.0 and 4.0, got: {:.3f}", lift);
      return false;
  }
  
  // Store the shadow lift value for this monitor
  monitorShadowLifts[monitor] = lift;
  
  // Get current gamma values
  RGBColor currentGamma = getGammaRGB(monitor);
  
  // Apply shadow lift
  RGBColor liftedGamma = applyShadowLift(currentGamma, lift);
  
  // Set the modified gamma
  return setGammaRGB(monitor, liftedGamma.red, liftedGamma.green, liftedGamma.blue);
}

bool BrightnessManager::setShadowLift(double lift) {
  bool success = true;
  for (const auto& monitor : getConnectedMonitors()) {
      success = setShadowLift(monitor, lift) && success;
  }
  return success;
}

double BrightnessManager::getShadowLift(const string& monitor) const {
  // Return the stored shadow lift value, or 0.0 if not set
  auto it = monitorShadowLifts.find(monitor);
  if (it != monitorShadowLifts.end()) {
      return it->second;
  }
  // Initialize to 0.0 if not set
  monitorShadowLifts[monitor] = 0.0;
  return 0.0;
}

// All monitors version
double BrightnessManager::getShadowLift() const {
  if (primaryMonitor.empty()) {
      vector<string> monitors = getConnectedMonitors();
      if (monitors.empty()) {
          error("No monitors found");
          return 0.0;
      }
      return getShadowLift(monitors[0]);
  }
  return getShadowLift(primaryMonitor);
}
#if !HAVEL_PLATFORM_WINDOWS
double BrightnessManager::getBrightnessGamma(const std::string& monitor) const {
  if (!x11_display)
    return 1.0;

  XRRScreenResources *screen_res =
      XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!screen_res)
    return 1.0;

  double brightness = 1.0;

  for (int i = 0; i < screen_res->noutput; ++i) {
    XRROutputInfo *output_info =
        XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);

    if (output_info && output_info->connection == RR_Connected &&
        monitor == output_info->name && output_info->crtc != 0L) {

      int gamma_size = XRRGetCrtcGammaSize(x11_display, output_info->crtc);
      if (gamma_size > 0) {
        XRRCrtcGamma *crtc_gamma =
            XRRGetCrtcGamma(x11_display, output_info->crtc);
        if (crtc_gamma) {
          // Brightness estimate: the ramp's TOP value IS the applied
          // brightness - the SET path writes
          // value = brightness * tint * 65535 at j = gamma_size-1 (the
          // gamma curve term is pow(1, ...) = 1 at the top). Averaging the
          // whole ramp returned HALF the actual brightness for a linear
          // ramp (the average of normalized [0,1] is 0.5), so every
          // gamma-fallback read underread and the next increase() set
          // (underread + step), dimming the screens on the first keypress
          // after each restart. Max channel because the temperature tint
          // scales channels below 1.0; the max channel keeps the estimate
          // closest to the applied brightness.
          unsigned short top = std::max({
              crtc_gamma->red[gamma_size - 1],
              crtc_gamma->green[gamma_size - 1],
              crtc_gamma->blue[gamma_size - 1]});
          brightness = (double)top / 65535.0;
          XRRFreeGamma(crtc_gamma);
        }
      }
    }

    if (output_info)
      XRRFreeOutputInfo(output_info);
    if (brightness != 1.0)
      break;
  }

  XRRFreeScreenResources(screen_res);
  return brightness;
}
#else
// Windows: the live ramp is read straight from the display device. The top
// entry IS the applied brightness for the same reason it is on X11: the set
// path writes brightness * tint * 65535 there, because the gamma curve term
// is pow(1, ...) == 1 at the top. Averaging the ramp instead would read back
// half the real value for a linear ramp.
double BrightnessManager::getBrightnessGamma(const std::string &monitor) const {
  HDC dc = openMonitorDC(monitor);
  if (!dc) {
    return 1.0;
  }
  std::array<WORD, 3 * kWinGammaSize> ramp{};
  const BOOL ok = ::GetDeviceGammaRamp(dc, ramp.data());
  ::DeleteDC(dc);
  if (!ok) {
    return 1.0;
  }
  const double top =
      static_cast<double>(ramp[0 * kWinGammaSize + (kWinGammaSize - 1)]) / 65535.0;
  return std::clamp(top, 0.0, 1.0);
}
#endif

/**
 * Safely extracts brightness value from gamma ramp using proper bounds checking
 * and error handling. Uses the TOP of the ramp, across all three channels.
 *
 * The set path (fill_gamma_ramp / setBrightness) writes
 * value = pow(normalized, 1/gamma) * tint * brightness at index j, where
 * normalized = j/(size-1). At j = size-1 that is exactly
 * brightness * tint, so the top of the ramp IS the applied brightness. Any
 * interior index, or an average over the ramp, reads a fraction of it: for the
 * linear ramp the set path actually writes (gamma 1.0, no tint) the middle
 * index is 0.5*brightness and the ramp average is also 0.5*brightness.
 *
 * That underread was not cosmetic. brightness.increase() is read-then-write
 * (modules/app/brightness.hv: `let current = brightness.get()` then
 * `brightness.set(current + amount)`), so a halved readback made the write land
 * below the current value and the display DIMMED on the first keypress instead
 * of brightening.
 *
 * Max across channels rather than red alone: a temperature tint scales channels
 * below 1.0, so a blue-heavy ramp has a low blue top and any single channel
 * would underread. This matches getBrightnessGamma(), which had already been
 * corrected for the same reason.
 *
 * @param gamma - XRandR gamma ramp structure (must not be null)
 * @param monitor_name - Monitor identifier for logging purposes
 * @return brightness value [0.0, 1.0] or -1.0 on error
 */
#if !HAVEL_PLATFORM_WINDOWS
double BrightnessManager::extractBrightnessFromGammaRamp(
    XRRCrtcGamma *gamma, const std::string &monitor_name) const {
  // Validate input parameters
  if (!gamma) {
    error("Gamma ramp is null for monitor: {}", monitor_name);
    return -1.0;
  }

  if (!gamma->red) {
    error("Gamma red channel is null for monitor: {}", monitor_name);
    return -1.0;
  }

  // The estimate takes the max channel, so the other two are read too. XLib
  // always populates all three, but a caller-built ramp need not.
  if (!gamma->green || !gamma->blue) {
    error("Gamma green/blue channel is null for monitor: {}", monitor_name);
    return -1.0;
  }

  if (gamma->size <= 0) {
    error("Invalid gamma ramp size ({}) for monitor: {}", gamma->size,
                  monitor_name);
    return -1.0;
  }

  // Brightness lives at the TOP of the ramp -- see the note above on why an
  // interior index underreads. Take the max channel so a temperature tint that
  // scales some channels below 1.0 does not drag the estimate down.
  const int top_index = gamma->size - 1;
  const unsigned short raw_gamma_value =
      std::max({gamma->red[top_index], gamma->green[top_index],
                gamma->blue[top_index]});

  // Convert from 16-bit gamma value to normalized brightness [0.0, 1.0]
  // Max gamma value is 65535 (2^16 - 1)
  constexpr double MAX_GAMMA_VALUE = 65535.0;
  const double normalized_brightness =
      static_cast<double>(raw_gamma_value) / MAX_GAMMA_VALUE;

  // Clamp to valid range (paranoid safety check)
  const double clamped_brightness = std::clamp(normalized_brightness, 0.0, 1.0);

  debug("Monitor {}: gamma_size={}, top_index={}, raw_value={}, "
                "brightness={:.3f}",
                monitor_name, gamma->size, top_index, raw_gamma_value,
                clamped_brightness);

  return clamped_brightness;
}
#endif

/**
 * Gets current brightness for specified monitor using X11/XRandR
 * Handles all resource cleanup automatically via RAII wrapper
 */
#if !HAVEL_PLATFORM_WINDOWS
double
BrightnessManager::getCurrentBrightnessX11(const std::string &monitor_name) {
  if (!x11_display) {
    error("X11 display not initialized");
    return -1.0;
  }

  // RAII wrapper for automatic resource cleanup
  struct XRRResourceGuard {
    XRRScreenResources *screen_res = nullptr;
    XRROutputInfo *output_info = nullptr;
    XRRCrtcInfo *crtc_info = nullptr;
    XRRCrtcGamma *gamma = nullptr;
    Display *display;

    explicit XRRResourceGuard(Display *disp) : display(disp) {}

    ~XRRResourceGuard() {
      if (gamma)
        XRRFreeGamma(gamma);
      if (crtc_info)
        XRRFreeCrtcInfo(crtc_info);
      if (output_info)
        XRRFreeOutputInfo(output_info);
      if (screen_res)
        XRRFreeScreenResources(screen_res);
    }
  } guard(x11_display);

  // Get screen resources
  guard.screen_res = XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!guard.screen_res) {
    error("Failed to get screen resources");
    return -1.0;
  }

  // Find the target output
  RROutput target_output = 0L;
  for (int i = 0; i < guard.screen_res->noutput; ++i) {
    guard.output_info = XRRGetOutputInfo(x11_display, guard.screen_res,
                                         guard.screen_res->outputs[i]);

    if (!guard.output_info)
      continue;

    if (guard.output_info->connection == RR_Connected &&
        monitor_name == guard.output_info->name) {
      target_output = guard.screen_res->outputs[i];
      break;
    }

    // Clean up for next iteration
    XRRFreeOutputInfo(guard.output_info);
    guard.output_info = nullptr;
  }

  if (target_output == 0L) {
    error("Monitor '{}' not found or not connected", monitor_name);
    return -1.0;
  }

  // Get CRTC for this output
  if (!guard.output_info->crtc) {
    error("Monitor '{}' has no active CRTC", monitor_name);
    return -1.0;
  }

  guard.crtc_info =
      XRRGetCrtcInfo(x11_display, guard.screen_res, guard.output_info->crtc);
  if (!guard.crtc_info) {
    error("Failed to get CRTC info for monitor '{}'", monitor_name);
    return -1.0;
  }

  // Get gamma ramp
  guard.gamma = XRRGetCrtcGamma(x11_display, guard.output_info->crtc);
  if (!guard.gamma) {
    error("Failed to get gamma ramp for monitor '{}'", monitor_name);
    return -1.0;
  }

  // Extract brightness from gamma ramp
  const double brightness =
      extractBrightnessFromGammaRamp(guard.gamma, monitor_name);

  if (brightness >= 0.0) {
    info("Successfully retrieved brightness {:.3f} for monitor '{}'",
                 brightness, monitor_name);
  }

  return brightness;
}
#endif
#if !HAVEL_PLATFORM_WINDOWS
bool BrightnessManager::setBrightnessXrandr(const std::string &monitor,
                                            double brightness) {
  if (!x11_display)
    return false;

  brightness = std::clamp(brightness, 0.0, 1.0);

  XRRScreenResources *screen_res =
      XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!screen_res)
    return false;

  bool success = false;

  for (int i = 0; i < screen_res->noutput; ++i) {
    XRROutputInfo *output_info =
        XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);

    if (output_info && output_info->connection == RR_Connected &&
        monitor == output_info->name) {

      // Try different brightness property names
      const char *property_names[] = {"Brightness", "brightness", "Backlight",
                                      "BACKLIGHT", nullptr};

      for (int prop_idx = 0; property_names[prop_idx] != nullptr; prop_idx++) {
        Atom brightness_atom =
            XInternAtom(x11_display, property_names[prop_idx], 0);

        if (brightness_atom != 0L) {
          XRRPropertyInfo *prop_info = XRRQueryOutputProperty(
              x11_display, screen_res->outputs[i], brightness_atom);

          if (prop_info) {
            if (prop_info->num_values >= 2) {
              // Has min/max range
              int32_t brightness_value = static_cast<int32_t>(
                  brightness * (prop_info->values[1] - prop_info->values[0]) +
                  prop_info->values[0]);

              XRRChangeOutputProperty(x11_display, screen_res->outputs[i],
                                      brightness_atom, XA_INTEGER, 32,
                                      PropModeReplace,
                                      (unsigned char *)&brightness_value, 1);
            } else {
              // No range - assume it's a float value
              if (strcmp(property_names[prop_idx], "Brightness") == 0) {
                // Store float as int bits
                float float_brightness = (float)brightness;
                int32_t int_bits = *((int32_t *)&float_brightness);
                XRRChangeOutputProperty(x11_display, screen_res->outputs[i],
                                        brightness_atom, XA_INTEGER, 32,
                                        PropModeReplace,
                                        (unsigned char *)&int_bits, 1);
              }
            }

            XFlush(x11_display);
            success = true;
            XFree(prop_info);
            break;
          }
        }
      }
    }

    if (output_info)
      XRRFreeOutputInfo(output_info);
    if (success)
      break;
  }

  XRRFreeScreenResources(screen_res);
  return success;
}
#endif
bool BrightnessManager::setBrightnessGamma(const std::string &monitor, double brightness) {
#if HAVEL_PLATFORM_WINDOWS
  // Nothing to guard: SetDeviceGammaRamp needs no connection state. The
  // X11 branch below still returns false with no display.
#else
  if (!x11_display)
      return false;
#endif

  brightness = std::clamp(brightness, 0.0, 2.0);
  
  // Store brightness for this monitor
  this->brightness[monitor] = brightness;
  
  return applyAllSettings(monitor);
}

bool BrightnessManager::setGammaXrandrRGB(const std::string &monitor, double red, double green, double blue) {
#if HAVEL_PLATFORM_WINDOWS
#else
  if (!x11_display)
      return false;
#endif

  red = std::clamp(red, 0.1, 10.0);
  green = std::clamp(green, 0.1, 10.0);
  blue = std::clamp(blue, 0.1, 10.0);
  
  // Store gamma values for this monitor (you'll need to add this map)
  gammaRGB[monitor] = {red, green, blue};
  
  return applyAllSettings(monitor);
}

// New helper function that combines all settings
#if !HAVEL_PLATFORM_WINDOWS
bool BrightnessManager::applyAllSettings(const std::string &monitor) {
  if (!x11_display)
      return false;

  XRRScreenResources *screen_res = XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!screen_res)
      return false;

  bool success = false;

  // Get current settings for this monitor
  double currentBrightness = brightness.count(monitor) ? brightness[monitor] : 1.0;
  RGBColor currentGamma = gammaRGB.count(monitor) ? gammaRGB[monitor] : RGBColor{1.0, 1.0, 1.0};
  RGBColor tempColor = {1.0, 1.0, 1.0};
  
  // Apply temperature if set
  if (temperature.count(monitor)) {
      tempColor = kelvinToRGB(temperature[monitor]);
  }

  // Find the CRTC for this output
  // Track processed CRTCs to avoid double-applying on shared CRTCs
  std::set<RRCrtc> processed_crtcs;

  for (int i = 0; i < screen_res->noutput; ++i) {
      XRROutputInfo *output_info = XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);

      if (output_info && output_info->connection == RR_Connected &&
          monitor == output_info->name && output_info->crtc != 0L) {

          // Skip if this CRTC was already processed (shared CRTC case)
          if (processed_crtcs.count(output_info->crtc)) {
              XRRFreeOutputInfo(output_info);
              continue;
          }

          XRRCrtcInfo *crtc_info = XRRGetCrtcInfo(x11_display, screen_res, output_info->crtc);
          if (crtc_info) {
              int gamma_size = XRRGetCrtcGammaSize(x11_display, output_info->crtc);
              if (gamma_size > 0) {
                  XRRCrtcGamma *gamma = XRRAllocGamma(gamma_size);
                  if (gamma) {
                      // Generate combined gamma ramps
                      for (int j = 0; j < gamma_size; ++j) {
                          double normalized = (double)j / (gamma_size - 1);
                          
                          // Apply gamma curve, then temperature tint, then brightness
                          double redValue = std::pow(normalized, 1.0 / currentGamma.red) * tempColor.red * currentBrightness;
                          double greenValue = std::pow(normalized, 1.0 / currentGamma.green) * tempColor.green * currentBrightness;
                          double blueValue = std::pow(normalized, 1.0 / currentGamma.blue) * tempColor.blue * currentBrightness;
                          
                          gamma->red[j] = (unsigned short)std::clamp(redValue * 65535.0, 0.0, 65535.0);
                          gamma->green[j] = (unsigned short)std::clamp(greenValue * 65535.0, 0.0, 65535.0);
                          gamma->blue[j] = (unsigned short)std::clamp(blueValue * 65535.0, 0.0, 65535.0);
                      }

                      XRRSetCrtcGamma(x11_display, output_info->crtc, gamma);
                      XFlush(x11_display);
                      success = true;

                      XRRFreeGamma(gamma);
                  }
              }
              XRRFreeCrtcInfo(crtc_info);
          }
          
          // Mark this CRTC as processed
          processed_crtcs.insert(output_info->crtc);
      }

      if (output_info)
          XRRFreeOutputInfo(output_info);
      if (success)
          break;
  }

  XRRFreeScreenResources(screen_res);
  return success;
}
#else
// Windows: the same inputs and the same combination order as the XRR path
// below - gamma curve, then temperature tint, then brightness - written into
// the fixed 256-entry GDI ramp.
bool BrightnessManager::applyAllSettings(const std::string &monitor) {
  HDC dc = openMonitorDC(monitor);
  if (!dc) {
    error("applyAllSettings: no display device for monitor '" + monitor + "'");
    return false;
  }

  const double currentBrightness =
      brightness.count(monitor) ? brightness[monitor] : 1.0;
  const RGBColor currentGamma = gammaRGB.count(monitor)
                                     ? gammaRGB[monitor]
                                     : RGBColor{1.0, 1.0, 1.0};
  RGBColor tint = {1.0, 1.0, 1.0};
  if (temperature.count(monitor)) {
    tint = kelvinToRGB(temperature[monitor]);
  }

  std::array<WORD, 3 * kWinGammaSize> ramp{};
  for (int j = 0; j < kWinGammaSize; ++j) {
    const double normalized = static_cast<double>(j) / (kWinGammaSize - 1);
    const double rv = std::pow(normalized, 1.0 / currentGamma.red) * tint.red *
                      currentBrightness;
    const double gv = std::pow(normalized, 1.0 / currentGamma.green) * tint.green *
                      currentBrightness;
    const double bv = std::pow(normalized, 1.0 / currentGamma.blue) * tint.blue *
                      currentBrightness;
    ramp[0 * kWinGammaSize + j] =
        static_cast<WORD>(std::clamp(rv * 65535.0, 0.0, 65535.0));
    ramp[1 * kWinGammaSize + j] =
        static_cast<WORD>(std::clamp(gv * 65535.0, 0.0, 65535.0));
    ramp[2 * kWinGammaSize + j] =
        static_cast<WORD>(std::clamp(bv * 65535.0, 0.0, 65535.0));
  }

  const BOOL ok = ::SetDeviceGammaRamp(dc, ramp.data());
  ::DeleteDC(dc);
  if (!ok) {
    error("applyAllSettings: SetDeviceGammaRamp failed for monitor '" +
          monitor + "'");
    return false;
  }
  return true;
}
#endif

// Helper: get monitor name by index (for hotkeys script compatibility)
string BrightnessManager::getMonitorByIndex(size_t index) const {
  auto monitors = getConnectedMonitors();
  if (index < monitors.size()) {
    return monitors[index];
  }
  return "";
}

// === WAYLAND BACKEND IMPLEMENTATION ===
#ifdef __WAYLAND__

// Gamma control listener for getting gamma_size
static void gamma_handle_size(void *data,
                              struct zwlr_gamma_control_v1 *control,
                              uint32_t size) {
  *static_cast<uint32_t *>(data) = size;
}

static const struct zwlr_gamma_control_v1_listener gamma_listener = {
    .gamma_size = gamma_handle_size,
};

// Helper to apply a gamma LUT via memfd and the zwlr protocol
static bool applyGammaLut(struct zwlr_gamma_control_v1 *control,
                          double rMul, double rExp,
                          double gMul, double gExp,
                          double bMul, double bExp) {
  // Step 1: get gamma_size from compositor
  uint32_t gamma_size = 0;
  zwlr_gamma_control_v1_add_listener(control, &gamma_listener, &gamma_size);
  if (wl_display_roundtrip(wl_display) == -1 || gamma_size == 0) {
    zwlr_gamma_control_v1_destroy(control);
    return false;
  }

  // Step 2: create memfd with packed LUT (R, G, B each gamma_size uint16)
  const size_t lut_bytes = static_cast<size_t>(gamma_size) * 3 * sizeof(uint16_t);
  int fd = memfd_create("havel-gamma", MFD_CLOEXEC);
  if (fd < 0) {
    zwlr_gamma_control_v1_destroy(control);
    return false;
  }
  if (ftruncate(fd, static_cast<off_t>(lut_bytes)) != 0) {
    close(fd);
    zwlr_gamma_control_v1_destroy(control);
    return false;
  }

  // Step 3: write LUT
  std::vector<uint16_t> lut(gamma_size * 3);
  for (uint32_t i = 0; i < gamma_size; ++i) {
    double t = (gamma_size > 1) ? static_cast<double>(i) / (gamma_size - 1)
                                : 1.0;
    auto calc = [](double mul, double exp, double t) -> uint16_t {
      if (exp == 1.0) {
        return static_cast<uint16_t>(
            std::clamp(mul * t * 65535.0, 0.0, 65535.0));
      }
      double v = std::pow(t, 1.0 / exp) * mul * 65535.0;
      return static_cast<uint16_t>(std::clamp(v, 0.0, 65535.0));
    };
    lut[i] = calc(rMul, rExp, t);                     // R
    lut[gamma_size + i] = calc(gMul, gExp, t);        // G
    lut[2 * gamma_size + i] = calc(bMul, bExp, t);    // B
  }

  if (write(fd, lut.data(), lut_bytes) != static_cast<ssize_t>(lut_bytes)) {
    close(fd);
    zwlr_gamma_control_v1_destroy(control);
    return false;
  }

  // Step 4: send fd and wait for compositor to consume
  zwlr_gamma_control_v1_set_gamma(control, fd);
  close(fd);
  if (wl_display_roundtrip(wl_display) == -1) {
    zwlr_gamma_control_v1_destroy(control);
    return false;
  }

  zwlr_gamma_control_v1_destroy(control);
  return true;
}

bool BrightnessManager::setBrightnessWayland(const std::string &monitor,
                                             double brightness) {
  if (!wl_display || !gamma_control_manager)
    return false;

  brightness = std::clamp(brightness, 0.0, 1.0);

  std::lock_guard<std::mutex> lock(wayland_mutex);
  bool success = false;

  for (const auto &output : wayland_outputs) {
    if (output.name == monitor || (monitor.empty() && !output.name.empty())) {
      auto gamma_control = zwlr_gamma_control_manager_v1_get_gamma_control(
          gamma_control_manager, output.wl_output);

      if (gamma_control) {
        // Brightness = linear ramp scaled by brightness (mul=brightness, exp=1)
        if (applyGammaLut(gamma_control, brightness, 1.0, brightness, 1.0,
                          brightness, 1.0)) {
          // Cache last-set brightness for getter
          this->brightness[monitor] = brightness;
          success = true;
        }
      }

      if (!monitor.empty())
        break; // Only process the specified monitor
    }
  }

  return success;
}

bool BrightnessManager::setGammaWaylandRGB(const std::string &monitor,
                                           double red, double green,
                                           double blue) {
  if (!wl_display || !gamma_control_manager)
    return false;

  red = std::clamp(red, 0.1, 10.0);
  green = std::clamp(green, 0.1, 10.0);
  blue = std::clamp(blue, 0.1, 10.0);

  std::lock_guard<std::mutex> lock(wayland_mutex);
  bool success = false;

  for (const auto &output : wayland_outputs) {
    if (output.name == monitor || (monitor.empty() && !output.name.empty())) {
      auto gamma_control = zwlr_gamma_control_manager_v1_get_gamma_control(
          gamma_control_manager, output.wl_output);

      if (gamma_control) {
        // Gamma = pow curve per channel (mul=1, exp=gamma)
        if (applyGammaLut(gamma_control, 1.0, red, 1.0, green, 1.0, blue)) {
          success = true;
        }
      }

      if (!monitor.empty())
        break; // Only process the specified monitor
    }
  }

  return success;
}

// Wayland brightness getter - reads cached value (no protocol read capability)
double BrightnessManager::getBrightnessWayland(const string& monitor) const {
  auto it = brightness.find(monitor);
  if (it != brightness.end()) {
    return it->second;
  }
  return 1.0; // Default to full brightness if never set
}
#endif
// === KELVIN TEMPERATURE METHODS ===
bool BrightnessManager::setTemperature(int kelvin) {
  kelvin = std::clamp(kelvin, MIN_TEMPERATURE, MAX_TEMPERATURE);
  
  bool success = true;
  for(const auto& monitor : getConnectedMonitors()){
      temperature[monitor] = kelvin;
      success &= applyAllSettings(monitor);
  }
  return success;
}

bool BrightnessManager::setTemperature(const std::string &monitor, int kelvin) {
  kelvin = std::clamp(kelvin, MIN_TEMPERATURE, MAX_TEMPERATURE);
  temperature[monitor] = kelvin;
  return applyAllSettings(monitor);
}

// === COMBINED OPERATIONS ===
bool BrightnessManager::setBrightnessAndRGB(double brightness, double red,
                                            double green, double blue) {
  bool brightness_success = setBrightness(brightness);
  bool gamma_success = setGammaRGB(red, green, blue);
  return brightness_success && gamma_success;
}

bool BrightnessManager::setBrightnessAndRGB(const std::string &monitor,
                                            double brightness, double red,
                                            double green, double blue) {
  bool brightness_success = setBrightness(monitor, brightness);
  bool gamma_success = setGammaRGB(monitor, red, green, blue);
  return brightness_success && gamma_success;
}

bool BrightnessManager::setBrightnessAndTemperature(double brightness,
                                                    int kelvin) {
  auto rgb = kelvinToRGB(kelvin);
  temperature[primaryMonitor] = kelvin;
  return setBrightnessAndRGB(brightness, rgb.red, rgb.green, rgb.blue);
}

bool BrightnessManager::setBrightnessAndTemperature(const std::string &monitor,
                                                    double brightness,
                                                    int kelvin) {
  auto rgb = kelvinToRGB(kelvin);
  temperature[monitor] = kelvin;
  return setBrightnessAndRGB(monitor, brightness, rgb.red, rgb.green, rgb.blue);
}

// === RGB GAMMA METHODS ===
bool BrightnessManager::setGammaRGB(double red, double green, double blue) {
  if (displayMethod == "wayland") {
#ifdef __WAYLAND__
    return setGammaWaylandRGB(red, green, blue);
#else
    error("Wayland support not compiled in!");
    return false;
#endif
  } else {
    return setGammaXrandrRGB(red, green, blue);
  }
}

bool BrightnessManager::setGammaRGB(const std::string &monitor, double red,
                                    double green, double blue) {
  if (displayMethod == "wayland") {
#ifdef __WAYLAND__
    return setGammaWaylandRGB(monitor, red, green, blue);
#else
    error("Wayland support not compiled in!");
    return false;
#endif
  } else {
    return setGammaXrandrRGB(monitor, red, green, blue);
  }
}

// === TEMPERATURE INCREMENT METHODS ===
bool BrightnessManager::increaseTemperature(int amount) {
  // Per-monitor increment: each monitor moves by `amount` from ITS current
  // temperature, preserving relative differences. The old primary-based
  // implementation set every monitor to primary+amount, dragging warmer
  // monitors down instead of raising them. getTemperature(monitor) falls
  // back to gamma for monitors without a stored value; brightness[monitor]
  // (operator[]) would insert a bogus 0 entry instead.
  bool success = false;
  for (const auto &monitor : getConnectedMonitors()) {
    int newTemp =
        std::min(MAX_TEMPERATURE, getTemperature(monitor) + amount);
    if (setTemperature(monitor, newTemp)) success = true;
  }
  return success;
}

bool BrightnessManager::increaseTemperature(const std::string &monitor,
                                            int amount) {
  int newTemp =
      std::min(MAX_TEMPERATURE, getTemperature(monitor) + amount);
  return setTemperature(monitor, newTemp);
}

// === BRIGHTNESS CONTROL METHODS ===
bool BrightnessManager::setBrightness(const std::string &monitor,
                                      double brightness) {
  brightness = std::clamp(brightness, 0.0, 1.0);
  bool success = false;

  if (displayMethod == "wayland") {
#ifdef __WAYLAND__
    success = setBrightnessWayland(monitor, brightness);
#else
    error("Wayland support not compiled in!");
    return false;
#endif
  } else {
    success = setBrightnessGamma(monitor, brightness);
  }

  if (success) {
    this->brightness[monitor] = brightness;
  }

  return success;
}

bool BrightnessManager::setBrightness(double brightness) {
  brightness = std::clamp(brightness, 0.0, 1.0);
  bool success = false;

  if (displayMethod == "wayland") {
#ifdef __WAYLAND__
    success = setBrightnessWayland(brightness);
#else
    error("Wayland support not compiled in!");
    return false;
#endif
  } else {
    for (const auto &monitor : getConnectedMonitors()) {
      success = setBrightnessGamma(monitor, brightness);
    }
  }

  if (success) {
    // Update brightness for all monitors
    auto monitors = getConnectedMonitors();
    for (const auto &monitor : monitors) {
      this->brightness[monitor] = brightness;
    }
  }

  return success;
}

// === BRIGHTNESS GETTERS ===
double BrightnessManager::getBrightness() const {
  // Get brightness from primary/first monitor
  auto monitors = getConnectedMonitors();
  if (monitors.empty())
    return 0.0;
  return getBrightness(monitors[0]);
}

double BrightnessManager::getBrightness(const std::string& monitor) const {
  // Return stored brightness value if available (user-set value),
  // otherwise fall back to gamma computation for backwards compatibility
  auto it = brightness.find(monitor);
  if (it != brightness.end()) {
    return it->second;
  }
  if (WindowManagerDetector::IsX11()) {
    return getBrightnessGamma(monitor);
  }
#ifdef __WAYLAND__
  else if (WindowManagerDetector::IsWayland()) {
    // Wayland doesn't have a direct brightness query API
    // We'd need to track our last-set values or use sysfs
    return getBrightnessWayland(monitor);
  }
#endif
  return 0.0;
}

// === GAMMA GETTERS ===
BrightnessManager::RGBColor BrightnessManager::getGammaRGB() const {
  auto monitors = getConnectedMonitors();
  if (monitors.empty())
    return {1.0, 1.0, 1.0};
  return getGammaRGB(monitors[0]);
}

// === TEMPERATURE GETTERS ===
int BrightnessManager::getTemperature() const {
  auto monitors = getConnectedMonitors();
  if (monitors.empty())
    return 6500;
  return getTemperature(monitors[0]);
}

int BrightnessManager::getTemperature(const std::string& monitor) const {
  // Get current RGB gamma values and reverse-engineer the temperature
  RGBColor currentGamma = getGammaRGB(monitor);
  int temp = rgbToKelvin(currentGamma);
  temperature[monitor] = temp;
  return temp;
}
bool BrightnessManager::decreaseGamma(int amount) {
    bool success = true;
    for (const auto &monitor : getConnectedMonitors()) {
        success = decreaseGamma(monitor, amount) && success;
    }
    return success;
}
bool BrightnessManager::decreaseGamma(const string& monitor, int amount) {
  RGBColor currentGamma = getGammaRGB(monitor);
  double reduction = amount / 1000.0;  // Convert to 0.0-1.0 range
  
  double newRed = std::max(0.1, currentGamma.red - reduction);   // Subtract, don't multiply
  double newGreen = std::max(0.1, currentGamma.green - reduction);
  double newBlue = std::max(0.1, currentGamma.blue - reduction);
  
  return setGammaRGB(monitor, newRed, newGreen, newBlue);
}

bool BrightnessManager::increaseGamma(int amount) {
    bool success = true;
    for (const auto &monitor : getConnectedMonitors()) {
        success = increaseGamma(monitor, amount) && success;
    }
    return success;
}

bool BrightnessManager::increaseGamma(const string& monitor, int amount) {
    try {
        // Increase gamma = higher gamma values = darker image
        RGBColor currentGamma = getGammaRGB(monitor);
        double factor = 1.0 + (amount / 1000.0); // Smaller steps
        
        double newRed = std::min(3.0, currentGamma.red * factor);   // Cap at 3.0
        double newGreen = std::min(3.0, currentGamma.green * factor);
        double newBlue = std::min(3.0, currentGamma.blue * factor);
        
        bool result = setGammaRGB(monitor, newRed, newGreen, newBlue);
        
        if (result) {
            debug("Increased gamma for {}: {:.3f}, {:.3f}, {:.3f}", 
                 monitor, newRed, newGreen, newBlue);
        } else {
            error("Failed to increase gamma for {}", monitor);
        }
        return result;
    } catch (const std::exception& e) {
        error("Error in increaseGamma: {}", e.what());
        return false;
    }
}

// === SYSFS BRIGHTNESS FALLBACK ===
#if !HAVEL_PLATFORM_WINDOWS
    double
    BrightnessManager::getBrightnessSysfs(const std::string &monitor) {
  // Try common backlight paths
  std::vector<std::string> backlight_paths = {
      "/sys/class/backlight/intel_backlight/brightness",
      "/sys/class/backlight/acpi_video0/brightness",
      "/sys/class/backlight/amdgpu_bl0/brightness"};

  for (const auto &brightness_path : backlight_paths) {
    std::ifstream brightness_file(brightness_path);
    std::ifstream max_brightness_file(
        brightness_path.substr(0, brightness_path.rfind('/')) +
        "/max_brightness");

    if (brightness_file.is_open() && max_brightness_file.is_open()) {
      int current, max;
      brightness_file >> current;
      max_brightness_file >> max;

      return (double)current / max;
    }
  }

  return 0.0; // Couldn't read
}
#endif

// === X11 GAMMA GETTER ===
#if !HAVEL_PLATFORM_WINDOWS
double BrightnessManager::getGammaXrandr(const std::string &monitor) {
  if (!x11_display)
    return 1.0;

  XRRScreenResources *screen_res =
      XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!screen_res)
    return 1.0;

  double gamma = 1.0;

  for (int i = 0; i < screen_res->noutput; ++i) {
    XRROutputInfo *output_info =
        XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);

    if (output_info && output_info->connection == RR_Connected &&
        monitor == output_info->name && output_info->crtc != 0L) {

      XRRCrtcInfo *crtc_info =
          XRRGetCrtcInfo(x11_display, screen_res, output_info->crtc);
      if (crtc_info) {
        int gamma_size = XRRGetCrtcGammaSize(x11_display, output_info->crtc);
        if (gamma_size > 0) {
          XRRCrtcGamma *crtc_gamma =
              XRRGetCrtcGamma(x11_display, output_info->crtc);
          if (crtc_gamma) {
            // Calculate average gamma from the ramp (simplified)
            // In reality, you'd want to analyze the curve more carefully
            double red_gamma =
                (double)crtc_gamma->red[static_cast<int>(gamma_size / 2)] /
                65535.0;
            double green_gamma =
                (double)crtc_gamma->green[static_cast<int>(gamma_size / 2)] /
                65535.0;
            double blue_gamma =
                (double)crtc_gamma->blue[static_cast<int>(gamma_size / 2)] /
                65535.0;

            gamma = (red_gamma + green_gamma + blue_gamma) / 3.0;

            XRRFreeGamma(crtc_gamma);
          }
        }
        XRRFreeCrtcInfo(crtc_info);
      }
    }

    if (output_info)
      XRRFreeOutputInfo(output_info);
    if (gamma != 1.0)
      break;
  }

  XRRFreeScreenResources(screen_res);
  return gamma;
}
#endif

// === RGB TO KELVIN CONVERSION ===
int BrightnessManager::rgbToKelvin(const RGBColor &rgb) const {
  // Convert RGB to XYZ color space
  double r = (rgb.red > 0.04045) ? pow((rgb.red + 0.055) / 1.055, 2.4) : rgb.red / 12.92;
  double g = (rgb.green > 0.04045) ? pow((rgb.green + 0.055) / 1.055, 2.4) : rgb.green / 12.92;
  double b = (rgb.blue > 0.04045) ? pow((rgb.blue + 0.055) / 1.055, 2.4) : rgb.blue / 12.92;

  // Convert to XYZ
  double X = r * 0.4124 + g * 0.3576 + b * 0.1805;
  double Y = r * 0.2126 + g * 0.7152 + b * 0.0722;
  double Z = r * 0.0193 + g * 0.1192 + b * 0.9505;

  // Calculate chromaticity coordinates
  double x = X / (X + Y + Z);
  double y = Y / (X + Y + Z);

  // Calculate CCT using McCamy's approximation
  double n = (x - 0.3320) / (0.1858 - y);
  double cct = 437 * pow(n, 3) + 3601 * pow(n, 2) + 6861 * n + 5517;

  return static_cast<int>(cct);
}

// === GET CURRENT RGB GAMMA VALUES ===
BrightnessManager::RGBColor BrightnessManager::getGammaRGB(const std::string& monitor) const {
  if (WindowManagerDetector::IsX11()) {
    return getGammaXrandrRGB(monitor);
  }
#ifdef __WAYLAND__
  else if (WindowManagerDetector::IsWayland()) {
    // Wayland: we'd need to track our last-set values
    // or implement gamma reading from compositor
    std::scoped_lock lock(wayland_mutex);
    // Return last known values or neutral
    return {1.0, 1.0, 1.0};
  }
#endif
  return {1.0, 1.0, 1.0}; // neutral
}

#if !HAVEL_PLATFORM_WINDOWS
BrightnessManager::RGBColor BrightnessManager::getGammaXrandrRGB(const std::string& monitor) const {
  // Similar to getGammaX11 but returns RGB components separately
  if (!x11_display)
    return {1.0, 1.0, 1.0};

  XRRScreenResources *screen_res =
      XRRGetScreenResourcesCurrent(x11_display, x11_root);
  if (!screen_res)
    return {1.0, 1.0, 1.0};

  RGBColor rgb = {1.0, 1.0, 1.0};

  for (int i = 0; i < screen_res->noutput; ++i) {
    XRROutputInfo *output_info =
        XRRGetOutputInfo(x11_display, screen_res, screen_res->outputs[i]);

    if (output_info && output_info->connection == RR_Connected &&
        monitor == output_info->name && output_info->crtc != 0L) {

      int gamma_size = XRRGetCrtcGammaSize(x11_display, output_info->crtc);
      if (gamma_size > 0) {
        XRRCrtcGamma *crtc_gamma =
            XRRGetCrtcGamma(x11_display, output_info->crtc);
        if (crtc_gamma) {
          // Get RGB values from middle of gamma ramp
          int mid = gamma_size / 2;
          rgb.red = (double)crtc_gamma->red[mid] / 65535.0;
          rgb.green = (double)crtc_gamma->green[mid] / 65535.0;
          rgb.blue = (double)crtc_gamma->blue[mid] / 65535.0;

          XRRFreeGamma(crtc_gamma);
        }
      }
    }

    if (output_info)
      XRRFreeOutputInfo(output_info);
    if (rgb.red != 1.0 || rgb.green != 1.0 || rgb.blue != 1.0)
      break;
  }

  XRRFreeScreenResources(screen_res);
  return rgb;
}
#else
// Windows: same sampling point as the XRR reader, the midpoint of each
// channel of the live ramp.
BrightnessManager::RGBColor
BrightnessManager::getGammaXrandrRGB(const std::string &monitor) const {
  HDC dc = openMonitorDC(monitor);
  if (!dc) {
    return {1.0, 1.0, 1.0};
  }
  std::array<WORD, 3 * kWinGammaSize> ramp{};
  const BOOL ok = ::GetDeviceGammaRamp(dc, ramp.data());
  ::DeleteDC(dc);
  if (!ok) {
    return {1.0, 1.0, 1.0};
  }
  const int mid = kWinGammaSize / 2;
  RGBColor rgb;
  rgb.red = static_cast<double>(ramp[0 * kWinGammaSize + mid]) / 65535.0;
  rgb.green = static_cast<double>(ramp[1 * kWinGammaSize + mid]) / 65535.0;
  rgb.blue = static_cast<double>(ramp[2 * kWinGammaSize + mid]) / 65535.0;
  return rgb;
}
#endif
bool BrightnessManager::increaseBrightness(double amount) {
  // Per-monitor increment: each monitor moves by `amount` from ITS current
  // value, preserving relative differences. The old primary-based
  // implementation computed primary+amount and set every monitor to that
  // SAME value, so monitors brighter than the primary were dragged DOWN
  // (observed: dvi 0.149 -> 0.199, hdmi 0.1998 -> 0.1988 on one +0.05 call).
  // getBrightness(monitor) falls back to gamma for monitors without a
  // stored value; brightness[monitor] (operator[]) would insert a bogus 0.
  bool success = false;
  auto connected = getConnectedMonitors();
  // DIAG (all-monitors step): the 1-arg form reports no effect while the
  // 2-arg form works, and the only difference is this loop. Log the inputs
  // so a live run shows whether the monitor list is empty, the cache is
  // stale, or setBrightness is failing per monitor.
  debug("increaseBrightness(amount=" + std::to_string(amount) + "): " +
        std::to_string(connected.size()) + " connected monitor(s)");
  for (const auto &monitor : connected) {
    double current = getBrightness(monitor);
    double newBrightness = std::min(1.0, current + amount);
    bool set = setBrightness(monitor, newBrightness);
    debug("  " + monitor + ": current=" + std::to_string(current) +
          " -> new=" + std::to_string(newBrightness) +
          " set=" + (set ? "true" : "false"));
    if (set) success = true;
  }
  if (connected.empty()) {
    // displayMethod is the part that matters on every platform: it is what
    // says whether there was a display to talk to at all. The X11 handle
    // detail only exists where there is an X11 handle.
    std::string detail = "  no monitors: displayMethod=" + displayMethod;
#if !HAVEL_PLATFORM_WINDOWS
    detail += " x11_display=" + std::string(x11_display ? "set" : "null") +
              " x11_root=" + std::to_string(x11_root);
#endif
    debug(detail);
  }
  return success;
}

bool BrightnessManager::increaseBrightness(const std::string &monitor,
                                           double amount) {
  double newBrightness = std::min(1.0, getBrightness(monitor) + amount);
  return setBrightness(monitor, newBrightness);
}

bool BrightnessManager::decreaseBrightness(double amount) {
  // Per-monitor decrement, same rationale as increaseBrightness above.
  bool success = false;
  for (const auto &monitor : getConnectedMonitors()) {
    double newBrightness = std::max(0.0, getBrightness(monitor) - amount);
    if (setBrightness(monitor, newBrightness)) success = true;
  }
  return success;
}

bool BrightnessManager::decreaseBrightness(const std::string &monitor,
                                           double amount) {
  double newBrightness = std::max(0.0, getBrightness(monitor) - amount);
  return setBrightness(monitor, newBrightness);
}

// === TEMPERATURE INCREMENT METHODS (CONTINUED) ===
bool BrightnessManager::decreaseTemperature(int amount) {
  // Per-monitor decrement, same rationale as increaseTemperature above.
  bool success = false;
  for (const auto &monitor : getConnectedMonitors()) {
    int newTemp =
        std::max(MIN_TEMPERATURE, getTemperature(monitor) - amount);
    if (setTemperature(monitor, newTemp)) success = true;
  }
  return success;
}

bool BrightnessManager::decreaseTemperature(const std::string &monitor,
                                            int amount) {
  int newTemp =
      std::max(MIN_TEMPERATURE, getTemperature(monitor) - amount);
  return setTemperature(monitor, newTemp);
}

// === X11/WAYLAND BACKEND WRAPPERS ===
#if !HAVEL_PLATFORM_WINDOWS
bool BrightnessManager::setBrightnessXrandr(double brightness) {
  auto monitors = getConnectedMonitors();
  if (monitors.empty())
    return false;

  bool success = true;
  for (const auto &monitor : monitors) {
    if (!setBrightnessXrandr(monitor, brightness)) {
      success = false;
    }
  }
  return success;
}
#endif

#ifdef __WAYLAND__
bool BrightnessManager::setBrightnessWayland(double brightness) {
  bool success = true;
  for (const auto &monitor : getConnectedMonitors()) {
    if (!setBrightnessWayland(monitor, brightness)) {
      error("Failed to set brightness for monitor: " + monitor);
      success = false;
    }
  }
  return success;
}
#else
bool BrightnessManager::setBrightnessWayland(double brightness) {
  return false;
}
#endif

bool BrightnessManager::setGammaXrandrRGB(double red, double green,
                                          double blue) {
  auto monitors = getConnectedMonitors();
  if (monitors.empty())
    return false;

  bool success = true;
  for (const auto &monitor : monitors) {
    if (!setGammaXrandrRGB(monitor, red, green, blue)) {
      success = false;
    }
  }
  return success;
}

#ifdef __WAYLAND__
bool BrightnessManager::setGammaWaylandRGB(double red, double green,
                                           double blue) {
  bool success = true;
  for (const auto &monitor : getConnectedMonitors()) {
    if (!setGammaWaylandRGB(monitor, red, green, blue)) {
      error("Failed to set gamma for monitor: " + monitor);
      success = false;
    }
  }
  return success;
}
#else
bool BrightnessManager::setGammaWaylandRGB(double red, double green,
                                           double blue) {
  return false;
}
#endif

// === DAY/NIGHT AUTOMATION ===
void BrightnessManager::enableDayNightMode(const DayNightSettings &settings) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  dayNightSettings = settings;
  dayNightSettings.autoAdjust = true;

  // Stop existing thread if running
  if (dayNightThread) {
    stopDayNightThread = true;
    dayNightThread->join();
  }

  // Start new thread
  stopDayNightThread = false;
  dayNightThread =
      std::make_unique<std::thread>([this]() { dayNightWorkerThread(); });

  // Save settings to config
  Configs::Get().Set("Brightness.DayNightAutoAdjust",
                     dayNightSettings.autoAdjust);
  Configs::Get().Set("Brightness.DayStartHour", dayNightSettings.dayStartHour);
  Configs::Get().Set("Brightness.NightStartHour",
                     dayNightSettings.nightStartHour);
  Configs::Get().Set("Brightness.DayBrightness",
                     dayNightSettings.dayBrightness);
  Configs::Get().Set("Brightness.NightBrightness",
                     dayNightSettings.nightBrightness);
  Configs::Get().Set("Brightness.DayTemperature",
                     dayNightSettings.dayTemperature);
  Configs::Get().Set("Brightness.NightTemperature",
                     dayNightSettings.nightTemperature);
}

void BrightnessManager::disableDayNightMode() {
  {
    std::lock_guard<std::mutex> lock(settingsMutex);
    dayNightSettings.autoAdjust = false;
    stopDayNightThread = true;
  }

  if (dayNightThread && dayNightThread->joinable()) {
    dayNightThread->join();
    dayNightThread.reset();
  }
}

bool BrightnessManager::isDay() {
  auto now = std::chrono::system_clock::now();
  auto time_t = std::chrono::system_clock::to_time_t(now);
  auto *tm = std::localtime(&time_t);

  int currentHour = tm->tm_hour;

  std::lock_guard<std::mutex> lock(settingsMutex);
  return currentHour >= dayNightSettings.dayStartHour &&
         currentHour < dayNightSettings.nightStartHour;
}

void BrightnessManager::dayNightWorkerThread() {
  while (!stopDayNightThread) {
    applyCurrentTimeSettings();

    // Sleep for the check interval
    std::this_thread::sleep_for(dayNightSettings.checkInterval);
  }
}

void BrightnessManager::applyCurrentTimeSettings() {
  std::lock_guard<std::mutex> lock(settingsMutex);

  if (!dayNightSettings.autoAdjust)
    return;

  if (isDay()) {
    setBrightnessAndTemperature(dayNightSettings.dayBrightness,
                                dayNightSettings.dayTemperature);
    if (Configs::Get().GetVerboseWindowLogging()) {
      info("Applied day settings: brightness=" +
           std::to_string(dayNightSettings.dayBrightness) +
           ", temp=" + std::to_string(dayNightSettings.dayTemperature) + "K");
    }
  } else {
    setBrightnessAndTemperature(dayNightSettings.nightBrightness,
                                dayNightSettings.nightTemperature);
    if (Configs::Get().GetVerboseWindowLogging()) {
      info("Applied night settings: brightness=" +
           std::to_string(dayNightSettings.nightBrightness) +
           ", temp=" + std::to_string(dayNightSettings.nightTemperature) + "K");
    }
  }
}

// === MANUAL DAY/NIGHT SWITCHING ===
bool BrightnessManager::switchToDay() {
  std::lock_guard<std::mutex> lock(settingsMutex);
  return setBrightnessAndTemperature(dayNightSettings.dayBrightness,
                                     dayNightSettings.dayTemperature);
}

bool BrightnessManager::switchToNight() {
  std::lock_guard<std::mutex> lock(settingsMutex);
  return setBrightnessAndTemperature(dayNightSettings.nightBrightness,
                                     dayNightSettings.nightTemperature);
}

bool BrightnessManager::switchToDay(const std::string &monitor) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  return setBrightnessAndTemperature(monitor, dayNightSettings.dayBrightness,
                                     dayNightSettings.dayTemperature);
}

bool BrightnessManager::switchToNight(const std::string &monitor) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  return setBrightnessAndTemperature(monitor, dayNightSettings.nightBrightness,
                                     dayNightSettings.nightTemperature);
}

// === CONFIGURATION HELPERS ===
void BrightnessManager::setDaySettings(double brightness, int temperature) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  dayNightSettings.dayBrightness = std::clamp(brightness, 0.0, 1.0);
  dayNightSettings.dayTemperature =
      std::clamp(temperature, MIN_TEMPERATURE, MAX_TEMPERATURE);

  // Save to config
  Configs::Get().Set("General.DayBrightness",
                     std::to_string(dayNightSettings.dayBrightness));
  Configs::Get().Set("General.DayTemperature",
                     std::to_string(dayNightSettings.dayTemperature));
}

void BrightnessManager::setNightSettings(double brightness, int temperature) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  dayNightSettings.nightBrightness = std::clamp(brightness, 0.0, 1.0);
  dayNightSettings.nightTemperature =
      std::clamp(temperature, MIN_TEMPERATURE, MAX_TEMPERATURE);

  // Save to config
  Configs::Get().Set("General.NightBrightness",
                     std::to_string(dayNightSettings.nightBrightness));
  Configs::Get().Set("General.NightTemperature",
                     std::to_string(dayNightSettings.nightTemperature));
}

void BrightnessManager::setDayNightTiming(int dayStart, int nightStart) {
  std::lock_guard<std::mutex> lock(settingsMutex);
  dayNightSettings.dayStartHour = std::clamp(dayStart, 0, 23);
  dayNightSettings.nightStartHour = std::clamp(nightStart, 0, 23);

  // Save to config
  Configs::Get().Set("General.DayStartHour",
                     std::to_string(dayNightSettings.dayStartHour));
  Configs::Get().Set("General.NightStartHour",
                     std::to_string(dayNightSettings.nightStartHour));
}
} // namespace havel
