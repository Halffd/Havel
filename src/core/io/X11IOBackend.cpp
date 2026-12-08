#include "X11IOBackend.hpp"
#include "utils/Logger.hpp"
#include "utils/Util.hpp"
#include "utils/DebugFlags.hpp"
#include "core/display/DisplayManager.hpp"
#include "core/io/X11Adapter.hpp"
#include <unistd.h>
#include <cstring>
#include <xkbcommon/xkbcommon.h>

namespace havel {

static auto &g_keycodeCache = *new std::unordered_map<std::string, int>();
static std::mutex g_keycodeCacheMutex;

X11IOBackend::X11IOBackend(Display *display)
    : display_(display) {}

X11IOBackend::~X11IOBackend() { Cleanup(); }

int X11IOBackend::XErrorHandler(Display *dpy, XErrorEvent *ee) {
    // This handler used to `return 0` and discard every error. It is
    // installed on the SHARED DisplayManager connection, so a failed
    // XGrabKey (BadAccess: another X client owns that key/modifier, or
    // holds an active keyboard grab) vanished without a trace. The grab
    // then looked armed - hotkey.list() reported grab=true - while the X
    // server held no grab for it, and nothing ever retried it.
    //
    // Log it. BadWindow (3) and BadDrawable (9) stay suppressed: they are
    // the routine Wayland/XWayland races that DisplayManager's handler
    // also suppresses, and they say nothing about hotkey grabs.
    if (ee->error_code == 3 || ee->error_code == 9) {
        return 0;
    }
    char errorText[256] = {0};
    XGetErrorText(dpy, ee->error_code, errorText, sizeof(errorText));
    havel::error("X11 Error: {} (code: {}, request: {}, minor: {})",
                 errorText, static_cast<int>(ee->error_code),
                 static_cast<int>(ee->request_code),
                 static_cast<int>(ee->minor_code));
    return 0;
}

bool X11IOBackend::Initialize() {
    if (!display_) return false;
    XSetErrorHandler(XErrorHandler);
    UpdateNumLockMask();
    return true;
}

void X11IOBackend::Cleanup() {
  // display_ is owned by DisplayManager. Exit-cleanup order runs
  // DisplayManager::Close() before IO::cleanup(), so the display may
  // already be closed by the time this runs; touching it would crash in
  // XSync. Only use the pointer while DisplayManager still owns a live
  // display.
  //
  // IsInitialized() alone is not enough: it is a check-then-use race.
  // DisplayManager::Close() runs on whichever thread called havel::exit()
  // (the REPL's event-pump thread), while this cleanup can run on the main
  // thread. The check can pass, the close can then free the connection, and
  // the XSync below runs against freed memory - SIGSEGV in _XReply.
  // DisplayManager::WithDisplay() holds the display mutex across both the
  // liveness check and the use, and Close() takes the same mutex before it
  // frees the connection.
  if (display_) {
    DisplayManager::WithDisplay([this](Display *dpy) {
      if (dpy != display_) {
        // DisplayManager was reopened with a different connection; this
        // backend's pointer is stale and must not be used.
        display_ = nullptr;
        return;
      }
      UnregisterAll();
      display_ = nullptr;
    });
  }
}

bool X11IOBackend::IsAvailable() const { return display_ != nullptr; }
std::string X11IOBackend::GetName() const { return "x11"; }

void X11IOBackend::PressKey(int keycode) {
    if (!display_) return;
    XTestFakeKeyEvent(display_, keycode, x11::XTrue, CurrentTime);
    XFlush(display_);
}

void X11IOBackend::ReleaseKey(int keycode) {
    if (!display_) return;
    XTestFakeKeyEvent(display_, keycode, x11::XFalse, CurrentTime);
    XFlush(display_);
}

bool X11IOBackend::MovePointer(int dx, int dy) {
    if (!display_) return false;
    auto pos = GetCursorPosition();
    XTestFakeMotionEvent(display_, -1, pos.first + dx, pos.second + dy, CurrentTime);
    XFlush(display_);
    return true;
}

bool X11IOBackend::MovePointerTo(int x, int y) {
    if (!display_) return false;
    XTestFakeMotionEvent(display_, -1, x, y, CurrentTime);
    XFlush(display_);
    return true;
}

std::pair<int, int> X11IOBackend::GetCursorPosition() {
    if (!display_) return {0, 0};
    if (xinput2Available_ && xinput2DeviceId_ != -1) {
        ::Window root_return, child_return;
        double root_x, root_y, win_x, win_y;
        XIButtonState buttons;
        XIModifierState mods;
        XIGroupState group;
        if (XIQueryPointer(display_, xinput2DeviceId_, DefaultRootWindow(display_),
                           &root_return, &child_return, &root_x, &root_y, &win_x,
                           &win_y, &buttons, &mods, &group) == x11::XTrue) {
            return {(int)root_x, (int)root_y};
        }
    }
    ::Window root = DefaultRootWindow(display_);
    ::Window root_return, child_return;
    int root_x, root_y, win_x, win_y;
    unsigned int mask;
    if (XQueryPointer(display_, root, &root_return, &child_return, &root_x,
                      &root_y, &win_x, &win_y, &mask)) {
        return {root_x, root_y};
    }
    return {0, 0};
}

void X11IOBackend::SendButton(int button, bool down) {
    if (!display_) return;
    XTestFakeButtonEvent(display_, button, down ? x11::XTrue : x11::XFalse, CurrentTime);
    XSync(display_, x11::XFalse);
}

std::vector<unsigned int> GrabMaskVariants(unsigned int modifiers,
                                            unsigned int numlockMask) {
    // The lock bits are not part of the base mask: they select WHICH
    // variants the hotkey is grabbed under, not an extra constraint on the
    // base. ToPlatformMask() OR-ed them into `modifiers` when the script
    // asked for a CapsLock/NumLock modifier, and keeping them there made
    // the plain (no-lock) variant unreachable - so a hotkey that required
    // CapsLock also fired with CapsLock off, and the plain grab was never
    // installed, so it was never removed either.
    const unsigned int lockBits = LockMask | numlockMask;
    const unsigned int base = modifiers & ~lockBits;

    // Every combination of the two lock modifiers, so the hotkey fires
    // regardless of the CapsLock/NumLock state. Duplicates are dropped:
    // numlockMask is 0 on a keymap without NumLock (and can equal
    // LockMask), which would otherwise install the same grab twice.
    const unsigned int variants[] = {0, LockMask, numlockMask, numlockMask | LockMask};
    std::vector<unsigned int> result;
    result.reserve(4);
    for (unsigned int variant : variants) {
        const unsigned int mask = base | variant;
        bool seen = false;
        for (unsigned int existing : result) {
            if (existing == mask) { seen = true; break; }
        }
        if (!seen) result.push_back(mask);
    }
    return result;
}

bool X11IOBackend::RegisterHotkey(int keycode, int modifiers, bool isButton) {
    if (!display_) return false;
    // First ungrab any existing grab for this key/modifier combo to avoid leaks
    UnregisterHotkey(keycode, modifiers, isButton);
    bool success = true;
    ::Window root = DefaultRootWindow(display_);
    for (unsigned int finalMods :
         GrabMaskVariants(static_cast<unsigned int>(modifiers), numlockMask_)) {
        int result;
        if (isButton) {
            result = XGrabButton(display_, keycode, finalMods, root, x11::XTrue,
                                 ButtonPressMask | ButtonReleaseMask,
                                 GrabModeAsync, GrabModeAsync, x11::XNone, x11::XNone);
        } else {
            result = XGrabKey(display_, keycode, finalMods, root, x11::XTrue,
                              GrabModeAsync, GrabModeAsync);
        }
        if (result != x11::XSuccess) success = false;
    }
    XSync(display_, x11::XFalse);
    return success;
}

bool X11IOBackend::UnregisterHotkey(int keycode, int modifiers, bool isButton) {
    if (!display_) return false;
    ::Window root = DefaultRootWindow(display_);
    // The SAME mask list the grab was installed under. A different list
    // here leaves the grab on the X server: the key stays captured after
    // the hotkey was removed, and the binding keeps stealing it from every
    // other application.
    for (unsigned int finalMods :
         GrabMaskVariants(static_cast<unsigned int>(modifiers), numlockMask_)) {
        if (isButton) {
            XUngrabButton(display_, keycode, finalMods, root);
        } else {
            XUngrabKey(display_, keycode, finalMods, root);
        }
    }
    XSync(display_, x11::XFalse);
    return true;
}

void X11IOBackend::UnregisterAll() {
    if (!display_) return;
    // Same lifetime rule as Cleanup(): the connection is owned by
    // DisplayManager and may be closed by another thread (the exit path)
    // between the liveness check and the X requests. WithDisplay() holds
    // the display mutex for the whole sequence.
    DisplayManager::WithDisplay([this](Display *dpy) {
      if (dpy != display_) {
        display_ = nullptr;
        return;
      }
      XUngrabKey(display_, AnyKey, AnyModifier, DefaultRootWindow(display_));
      XUngrabButton(display_, AnyButton, AnyModifier, DefaultRootWindow(display_));
      XSync(display_, x11::XFalse);
    });
}

bool X11IOBackend::GrabKeyboard() {
    return false;
}

void X11IOBackend::UngrabKeyboard() {}

bool X11IOBackend::IsKeyDown(int keycode) {
    if (!display_) return false;
    char keymap[32];
    XQueryKeymap(display_, keymap);
    return (keymap[keycode / 8] & (1 << (keycode % 8))) != 0;
}

bool X11IOBackend::IsAnyKeyDown() {
    if (!display_) return false;
    char keymap[32];
    XQueryKeymap(display_, keymap);
    for (int i = 0; i < 32; i++) {
        if (keymap[i] != 0) return true;
    }
    return false;
}

bool X11IOBackend::SetupXInput2() {
    if (!display_) return false;
    int xi_opcode, event, xi_error;
    if (!XQueryExtension(display_, "XInputExtension", &xi_opcode, &event, &xi_error)) {
        error("X Input extension not available");
        return false;
    }
    int major = 2, minor = 0;
    if (XIQueryVersion(display_, &major, &minor) != x11::XSuccess) {
        error("XInput2 not supported by server");
        return false;
    }
    XIDeviceInfo *devices;
    int ndevices;
    devices = XIQueryDevice(display_, XIAllDevices, &ndevices);
    for (int i = 0; i < ndevices; i++) {
        XIDeviceInfo *dev = &devices[i];
        if (dev->use == XISlavePointer || dev->use == XIFloatingSlave) {
            xinput2DeviceId_ = dev->deviceid;
            break;
        }
    }
    XIFreeDeviceInfo(devices);
    if (xinput2DeviceId_ == -1) {
        error("No suitable XInput2 pointer device found");
        return false;
    }
    xinput2Available_ = true;
    return true;
}

bool X11IOBackend::SetHardwareSensitivity(double sensitivity) {
    if (!display_ || xinput2DeviceId_ == -1) return false;
    sensitivity = std::max(0.1, std::min(10.0, sensitivity));
    double accel_numerator = sensitivity * sensitivity * 10.0;
    double accel_denominator = 10.0;
    double threshold = 0.0;
    XDevice *dev = XOpenDevice(display_, xinput2DeviceId_);
    if (!dev) {
        error("Failed to open XInput2 device");
        return false;
    }
    XDeviceControl *control = (XDeviceControl *)XGetDeviceControl(display_, dev, DEVICE_RESOLUTION);
    if (!control) {
        XCloseDevice(display_, dev);
        return false;
    }
    XChangePointerControl(display_, x11::XTrue, x11::XTrue,
                          (int)(accel_numerator * 10), (int)(accel_denominator * 10), (int)threshold);
    XFree(control);
    XCloseDevice(display_, dev);
    if (debugging::debug_io) debug("Set hardware mouse sensitivity to: {}", sensitivity);
    return true;
}

void X11IOBackend::TypeText(const std::string &text) {
    // X11 clipboard-based text input not easily implemented without a clipboard manager.
    // Fallback: will be handled by IO sending individual keystrokes.
}

void X11IOBackend::UpdateNumLockMask() {
    if (!display_) return;
    XModifierKeymap *modmap = XGetModifierMapping(display_);
    if (!modmap) return;
    KeyCode nlock = XKeysymToKeycode(display_, XK_Num_Lock);
    // The FIRST modifier row that carries Num_Lock wins. A keymap can list
    // the keycode in more than one row, and the previous code took the LAST
    // match - so the resulting bit depended on the iteration order, and a
    // change of that order silently changed which masks the hotkeys were
    // grabbed under.
    for (int i = 0; i < 8 && numlockMask_ == 0; i++) {
        for (int j = 0; j < modmap->max_keypermod; j++) {
            KeyCode code = modmap->modifiermap[i * modmap->max_keypermod + j];
            if (code == nlock && code != 0) {
                numlockMask_ = 1 << i;
                break;
            }
        }
    }
    XFreeModifiermap(modmap);
}

int X11IOBackend::GetNumLockMask() {
  UpdateNumLockMask();
  return numlockMask_;
}

int X11StateToAbstractMask(unsigned int state, unsigned int numlockMask) {
  int result = 0;
  if (state & ShiftMask)   result |= ModifierMasks::SHIFT;
  if (state & ControlMask) result |= ModifierMasks::CONTROL;
  if (state & Mod1Mask)    result |= ModifierMasks::ALT;
  if (state & Mod4Mask)    result |= ModifierMasks::META;
  if (state & LockMask)    result |= ModifierMasks::LOCK;
  // NumLock is reported only when the server maps it to a modifier bit: on
  // a keymap without NumLock (numlockMask == 0) its state cannot be told
  // apart from the other modifiers.
  if (numlockMask != 0 && (state & numlockMask)) result |= ModifierMasks::NUMLOCK;
  return result;
}

int X11IOBackend::ToAbstractMask(int platformMask) const {
  return X11StateToAbstractMask(static_cast<unsigned int>(platformMask), numlockMask_);
}

int X11IOBackend::ToPlatformMask(int abstractMask) const {
  int result = 0;
  if (abstractMask & ModifierMasks::SHIFT) result |= ShiftMask;
  if (abstractMask & ModifierMasks::CONTROL) result |= ControlMask;
  if (abstractMask & ModifierMasks::ALT) result |= Mod1Mask;
  if (abstractMask & ModifierMasks::META) result |= Mod4Mask;
  if (abstractMask & ModifierMasks::LOCK) result |= LockMask;
  if (abstractMask & ModifierMasks::NUMLOCK) result |= numlockMask_;
  return result;
}

XkbCharMapping X11IOBackend::CharToKeycode(char32_t cp) {
  static struct xkb_context *sXkbCtx = nullptr;
  static struct xkb_keymap *sXkbKeymap = nullptr;
  static struct xkb_state *sXkbState = nullptr;
  static bool sXkbInit = false;
  static bool sXkbFailed = false;

  if (sXkbFailed) return {};
  if (!sXkbInit) {
    sXkbInit = true;
    sXkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!sXkbCtx) { sXkbFailed = true; return {}; }
    struct xkb_rule_names rules = {};
    rules.model = "pc105";
    const char *layoutEnv = getenv("XKB_DEFAULT_LAYOUT");
    const char *variantEnv = getenv("XKB_DEFAULT_VARIANT");
    const char *optionsEnv = getenv("XKB_DEFAULT_OPTIONS");
    const char *modelEnv = getenv("XKB_DEFAULT_MODEL");
    const char *rulesEnv = getenv("XKB_DEFAULT_RULES");
    if (layoutEnv) rules.layout = layoutEnv;
    if (variantEnv) rules.variant = variantEnv;
    if (optionsEnv) rules.options = optionsEnv;
    if (modelEnv) rules.model = modelEnv;
    if (rulesEnv) rules.rules = rulesEnv;
    sXkbKeymap = xkb_keymap_new_from_names(sXkbCtx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!sXkbKeymap) { sXkbFailed = true; return {}; }
    sXkbState = xkb_state_new(sXkbKeymap);
    if (!sXkbState) { sXkbFailed = true; return {}; }
  }

  xkb_keysym_t keysym = xkb_utf32_to_keysym(cp);
  if (keysym == XKB_KEY_NoSymbol) return {};

  xkb_keycode_t minKc = xkb_keymap_min_keycode(sXkbKeymap);
  xkb_keycode_t maxKc = xkb_keymap_max_keycode(sXkbKeymap);
  xkb_layout_index_t numLayouts = xkb_keymap_num_layouts(sXkbKeymap);

  for (xkb_keycode_t kc = minKc; kc <= maxKc; ++kc) {
    for (xkb_layout_index_t layout = 0; layout < numLayouts; ++layout) {
      xkb_level_index_t numLevels = xkb_keymap_num_levels_for_key(sXkbKeymap, kc, layout);
      for (xkb_level_index_t level = 0; level < numLevels; ++level) {
        const xkb_keysym_t *syms;
        int numSyms = xkb_keymap_key_get_syms_by_level(sXkbKeymap, kc, layout, level, &syms);
        for (int s = 0; s < numSyms; s++) {
          if (syms[s] == keysym) {
            XkbCharMapping result;
            result.keycode = static_cast<int>(kc) - 8;
            result.needsShift = (level >= 1);
            return result;
          }
        }
      }
    }
  }
  return {};
}

} // namespace havel
