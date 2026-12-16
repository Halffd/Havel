#include "NativeBackend.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
// FreeType 2.11+ moved FT_Done_Library out of freetype.h into ftmodapi.h.
#include <freetype/ftmodapi.h>
#include <freetype/ftsynth.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <poll.h>
#include <sstream>

namespace havel::host {
namespace {

std::atomic<ui::ElementId> nextElementId{1};
constexpr int kPadding = 8;
constexpr int kSpacing = 8;

std::string stringProp(const std::shared_ptr<ui::UIElement> &element,
                       const std::string &key,
                       const std::string &fallback = "") {
  if (!element) return fallback;
  return element->getProp<std::string>(key, fallback);
}

int intProp(const std::shared_ptr<ui::UIElement> &element,
            const std::string &key, int fallback) {
  if (!element) return fallback;
  auto value = element->getProp<int64_t>(key, static_cast<int64_t>(fallback));
  return static_cast<int>(value);
}

bool boolProp(const std::shared_ptr<ui::UIElement> &element,
              const std::string &key, bool fallback = false) {
  return element && element->getProp<bool>(key, fallback);
}

std::vector<std::string> splitOptions(const std::string &value) {
  std::vector<std::string> result;
  std::string current;
  std::istringstream input(value);
  while (std::getline(input, current, '\n')) result.push_back(current);
  return result;
}

std::string rgbString(int r, int g, int b) {
  char buffer[8];
  std::snprintf(buffer, sizeof(buffer), "#%02x%02x%02x",
                std::clamp(r, 0, 255), std::clamp(g, 0, 255),
                std::clamp(b, 0, 255));
  return buffer;
}

} // namespace

namespace {
// An exported-but-empty variable is "absent", not "present". Treating
// WAYLAND_DISPLAY="" as a Wayland session sent the X11 fallback path into a
// Wayland attempt that could never connect, and made a test believe it had
// verified Wayland while it was running on X11.
const char *envValue(const char *name) {
  const char *value = std::getenv(name);
  return value && *value ? value : nullptr;
}
} // namespace

NativeBackend::NativeBackend() = default;
NativeBackend::~NativeBackend() { shutdown(); }

bool NativeBackend::isAvailable() const {
  if (initialized_) return true;
  if (envValue("HAVEL_HEADLESS") &&
      std::string(envValue("HAVEL_HEADLESS")) == "1") return false;
  const char *forced = envValue("HAVEL_NATIVE_BACKEND");
  if (envValue("WAYLAND_DISPLAY") &&
      (!forced || std::string(forced) != "x11")) return true;
  const char *nativeDisplay = envValue("HAVEL_NATIVE_DISPLAY");
  Display *display = XOpenDisplay(nativeDisplay && *nativeDisplay
                                      ? nativeDisplay
                                      : nullptr);
  if (!display) return false;
  XCloseDisplay(display);
  return true;
}

bool NativeBackend::initialize() {
  if (initialized_) return true;
  if (envValue("HAVEL_HEADLESS") &&
      std::string(envValue("HAVEL_HEADLESS")) == "1") return false;
  const char *forced = envValue("HAVEL_NATIVE_BACKEND");
  const bool forceWayland = forced && std::string(forced) == "wayland";
  const bool forceX11 = forced && std::string(forced) == "x11";
  const char *waylandDisplay = envValue("WAYLAND_DISPLAY");
  if (forceWayland && !waylandDisplay) return false;
  if (waylandDisplay && !forceX11) {
    initializeWaylandCallbacks();
    if (wayland_ && wayland_->initialize()) {
      // Wayland is the transport; rendering must not depend on a font being
      // installed, so faces are loaded best-effort and text falls back empty.
      useWayland_ = true;
      initialized_ = true;
      shuttingDown_ = false;
      FT_Library library = nullptr;
      if (FT_Init_FreeType(&library) == 0) {
        ftLibrary_ = library;
        std::vector<std::string> fonts;
        if (const char *custom = envValue("HAVEL_NATIVE_FONT")) fonts.push_back(custom);
        fonts.insert(fonts.end(), {"/usr/share/fonts/TTF/DejaVuSans.ttf",
                                   "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                   "/usr/share/fonts/dejavu/DejaVuSans.ttf"});
        for (const auto &path : fonts) {
          FT_Face face = nullptr;
          if (FT_New_Face(library, path.c_str(), 0, &face) == 0) {
            ftFace_ = face;
            FT_Set_Pixel_Sizes(face, 0, 12);
            break;
          }
        }
      }
      return true;
    }
    wayland_.reset();
    if (forceWayland) return false;
  }

  // Honor an explicit display first, then fall back to the ambient DISPLAY.
  // XOpenDisplay(nullptr) resolves the environment itself, so an empty
  // "HAVEL_NATIVE_DISPLAY" must not be passed through as a display name.
  const char *nativeDisplay = envValue("HAVEL_NATIVE_DISPLAY");
  display_ = XOpenDisplay(nativeDisplay ? nativeDisplay : nullptr);
  if (!display_) return false;
  font_ = XLoadQueryFont(display_, "fixed");
  if (!font_) font_ = XLoadQueryFont(display_, "9x15");
  if (!font_) {
    XCloseDisplay(display_);
    display_ = nullptr;
    return false;
  }
  wmDelete_ = XInternAtom(display_, "WM_DELETE_WINDOW", x11::XFalse);
  wmProtocols_ = XInternAtom(display_, "WM_PROTOCOLS", x11::XFalse);
  utf8String_ = XInternAtom(display_, "UTF8_STRING", x11::XFalse);
  netWmName_ = XInternAtom(display_, "_NET_WM_NAME", x11::XFalse);
  initialized_ = true;
  shuttingDown_ = false;
  return true;
}

void NativeBackend::initializeWaylandCallbacks() {
  WaylandClient::Callbacks callbacks;
  callbacks.configure = [this](uint32_t id, int width, int height) {
    auto *state = stateFor(id);
    if (!state) return;
    if (width > 0 && height > 0) {
      state->width = width;
      state->height = height;
      state->root->set("width", static_cast<int64_t>(width))
          .set("height", static_cast<int64_t>(height));
      // The compositor resized the window outside our control; the script must
      // hear about it exactly as it does on X11's XConfigureNotify.
      emit(state->root, "resize");
    }
    redraw(state->id);
  };
  callbacks.close = [this](uint32_t id) {
    if (auto *state = stateFor(id)) emit(state->root, "close");
    closeXWindow(id, true);
  };
  callbacks.enter = [this](uint32_t id) { handleWindowFocus(id); };
  callbacks.leave = [this](uint32_t id) {
    handlePointerLeave(id);
    handleWindowUnfocus(id);
  };
  callbacks.button = [this](uint32_t id, int x, int y, unsigned button,
                            bool pressed) {
    handleButton(id, x, y, button, pressed);
  };
  callbacks.motion = [this](uint32_t id, int x, int y) {
    handleHover(id, x, y);
    handleMotion(id, x, y);
  };
  callbacks.scroll = [this](uint32_t id, int x, int y, int direction) {
    handleScroll(id, x, y, direction);
  };
  callbacks.key = [this](uint32_t id, uint32_t keysym, bool pressed,
                         const std::string &utf8) {
    handleInputKey(id, keysym, utf8, pressed);
  };
  wayland_ = std::make_unique<WaylandClient>(std::move(callbacks));
}

void NativeBackend::shutdown() {
  if (!initialized_) return;
  shuttingDown_ = true;
  loopRunning_ = false;
  std::vector<x11::Window> ids;
  ids.reserve(windows_.size());
  for (const auto &[id, state] : windows_) ids.push_back(id);
  for (auto id : ids) closeXWindow(id, true, false);
  if (!useWayland_) {
    if (trayWindow_) XDestroyWindow(display_, trayWindow_);
    if (trayMenuWindow_) XDestroyWindow(display_, trayMenuWindow_);
  }
  trayWindow_ = 0;
  trayMenuWindow_ = 0;
  elements_.clear();
  images_.clear();
  if (font_) XFreeFont(display_, font_);
  font_ = nullptr;
  if (display_) XCloseDisplay(display_);
  display_ = nullptr;
  if (ftFace_) FT_Done_Face(static_cast<FT_Face>(ftFace_));
  if (ftLibrary_) FT_Done_FreeType(static_cast<FT_Library>(ftLibrary_));
  ftFace_ = nullptr;
  ftLibrary_ = nullptr;
  wayland_.reset();
  useWayland_ = false;
  initialized_ = false;
  shuttingDown_ = false;
}

std::shared_ptr<ui::UIElement> NativeBackend::makeElement(const char *type) {
  auto element = std::make_shared<ui::UIElement>(type);
  element->id = nextElementId.fetch_add(1, std::memory_order_relaxed);
  elements_[element->id] = element;
  return element;
}

std::shared_ptr<ui::UIElement>
NativeBackend::canonical(std::shared_ptr<ui::UIElement> element) {
  if (!element) return nullptr;
  auto found = elements_.find(element->id);
  if (found != elements_.end()) return found->second;
  elements_[element->id] = element;
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::window(const std::string &title) {
  auto element = makeElement(ui::ElementType::WINDOW);
  element->set("title", title).set("width", static_cast<int64_t>(640))
      .set("height", static_cast<int64_t>(480));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::panel(const std::string &side) {
  auto element = makeElement(ui::ElementType::PANEL);
  element->set("side", side).set("width", static_cast<int64_t>(320))
      .set("height", static_cast<int64_t>(480));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::modal(const std::string &title) {
  auto element = makeElement(ui::ElementType::MODAL);
  element->set("title", title).set("width", static_cast<int64_t>(400))
      .set("height", static_cast<int64_t>(240));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::text(const std::string &content) {
  return makeElement(ui::ElementType::TEXT)->text(content).shared_from_this();
}

std::shared_ptr<ui::UIElement> NativeBackend::label(const std::string &content) {
  return makeElement(ui::ElementType::LABEL)->text(content).shared_from_this();
}

std::shared_ptr<ui::UIElement> NativeBackend::image(const std::string &path) {
  auto element = makeElement(ui::ElementType::IMAGE);
  element->set("path", path).set("width", static_cast<int64_t>(64))
      .set("height", static_cast<int64_t>(64));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::icon(const std::string &name) {
  auto element = makeElement(ui::ElementType::ICON);
  element->set("name", name).set("width", static_cast<int64_t>(32))
      .set("height", static_cast<int64_t>(32));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::divider() {
  return makeElement(ui::ElementType::DIVIDER);
}

std::shared_ptr<ui::UIElement> NativeBackend::spacer(int size) {
  auto element = makeElement(ui::ElementType::SPACER);
  element->set("size", static_cast<int64_t>(size));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::progress(int value, int max) {
  auto element = makeElement(ui::ElementType::PROGRESS);
  element->set("value", static_cast<int64_t>(value))
      .set("max", static_cast<int64_t>(std::max(1, max)));
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::spinner() {
  return makeElement(ui::ElementType::SPINNER);
}

std::shared_ptr<ui::UIElement> NativeBackend::btn(const std::string &labelText) {
  return makeElement(ui::ElementType::BUTTON)->text(labelText).shared_from_this();
}

std::shared_ptr<ui::UIElement> NativeBackend::input(const std::string &placeholder) {
  auto element = makeElement(ui::ElementType::INPUT);
  element->set("placeholder", placeholder).set("value", std::string());
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::textarea(const std::string &placeholder) {
  auto element = makeElement(ui::ElementType::TEXTAREA);
  element->set("placeholder", placeholder).set("value", std::string());
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::checkbox(const std::string &labelText,
                                                        bool checked) {
  auto element = makeElement(ui::ElementType::CHECKBOX);
  element->set("text", labelText).set("checked", checked);
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::toggle(const std::string &labelText,
                                                      bool value) {
  auto element = makeElement(ui::ElementType::TOGGLE);
  element->set("text", labelText).set("value", value);
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::slider(int min, int max, int value) {
  auto element = makeElement(ui::ElementType::SLIDER);
  element->set("min", static_cast<int64_t>(min))
      .set("max", static_cast<int64_t>(std::max(min + 1, max)))
      .set("value", static_cast<int64_t>(std::clamp(value, min, max)));
  return element;
}

std::shared_ptr<ui::UIElement>
NativeBackend::dropdown(const std::vector<std::string> &options) {
  auto element = makeElement(ui::ElementType::DROPDOWN);
  std::string joined;
  for (const auto &option : options) {
    if (!joined.empty()) joined += '\n';
    joined += option;
  }
  element->set("options", joined).set("selected", static_cast<int64_t>(0))
      .set("value", options.empty() ? std::string() : options.front());
  return element;
}

std::shared_ptr<ui::UIElement> NativeBackend::row() { return makeElement(ui::ElementType::ROW); }
std::shared_ptr<ui::UIElement> NativeBackend::col() { return makeElement(ui::ElementType::COL); }
std::shared_ptr<ui::UIElement> NativeBackend::grid(int cols) {
  auto element = makeElement(ui::ElementType::GRID);
  element->set("cols", static_cast<int64_t>(std::max(1, cols)));
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::table(int rows, int cols) {
  auto element = makeElement(ui::ElementType::TABLE);
  element->set("rows", static_cast<int64_t>(std::max(0, rows)))
      .set("cols", static_cast<int64_t>(std::max(1, cols)));
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::flex(const std::string &direction) {
  auto element = makeElement(ui::ElementType::FLEX);
  element->set("direction", direction);
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::scroll() { return makeElement(ui::ElementType::SCROLL); }
std::shared_ptr<ui::UIElement> NativeBackend::canvas(int width, int height) {
  auto element = makeElement(ui::ElementType::CANVAS);
  element->set("width", static_cast<int64_t>(std::max(1, width)))
      .set("height", static_cast<int64_t>(std::max(1, height)));
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::menu(const std::string &title) {
  auto element = makeElement(ui::ElementType::MENU);
  element->set("title", title);
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::menuItem(const std::string &labelText,
                                                        const std::string &shortcut) {
  auto element = makeElement(ui::ElementType::MENU_ITEM);
  element->set("text", labelText).set("shortcut", shortcut);
  return element;
}
std::shared_ptr<ui::UIElement> NativeBackend::menuSeparator() {
  return makeElement(ui::ElementType::MENU_SEP);
}

std::shared_ptr<ui::UIElement> NativeBackend::resolve(ui::ElementId id) {
  auto found = elements_.find(id);
  return found == elements_.end() ? nullptr : found->second;
}

void NativeBackend::addChild(std::shared_ptr<ui::UIElement> parent,
                             std::shared_ptr<ui::UIElement> child) {
  parent = canonical(parent);
  child = canonical(child);
  if (!parent || !child || parent == child) return;
  parent->add(child);
  redraw(parent);
}

std::shared_ptr<ui::UIElement>
NativeBackend::rootFor(const std::shared_ptr<ui::UIElement> &element) const {
  auto root = element;
  while (root) {
    auto parent = root->parent.lock();
    if (!parent) break;
    root = parent;
  }
  return root;
}

NativeBackend::TopLevel *
NativeBackend::stateFor(const std::shared_ptr<ui::UIElement> &element) {
  auto root = rootFor(element);
  if (!root) return nullptr;
  return stateFor(static_cast<x11::Window>(
      reinterpret_cast<uintptr_t>(root->nativeHandle)));
}

NativeBackend::TopLevel *NativeBackend::stateFor(x11::Window id) {
  auto found = windows_.find(id);
  return found == windows_.end() ? nullptr : &found->second;
}

const NativeBackend::TopLevel *NativeBackend::stateFor(x11::Window id) const {
  auto found = windows_.find(id);
  return found == windows_.end() ? nullptr : &found->second;
}

x11::Window NativeBackend::createTopLevel(
    const std::shared_ptr<ui::UIElement> &root, bool utility,
    bool overrideRedirect) {
  if (!root) return 0;
  int width = std::max(1, intProp(root, "width", intProp(root, "w", 640)));
  int height = std::max(1, intProp(root, "height", intProp(root, "h", 480)));
  std::string title = stringProp(root, "title", "Havel UI");

  if (useWayland_) {
    auto surface = wayland_->createSurface(title, width, height);
    if (!surface) return 0;
    auto id = static_cast<x11::Window>(surface->id);
    TopLevel state;
    state.root = root;
    state.id = id;
    state.waylandSurface = std::move(surface);
    state.width = width;
    state.height = height;
    state.utility = utility;
    state.overrideRedirect = overrideRedirect;
    windows_.emplace(id, std::move(state));
    root->nativeHandle = reinterpret_cast<void *>(static_cast<uintptr_t>(id));
    markRealized(root, id, true);
    layout(*stateFor(id));
    return id;
  }

  if (!display_) return 0;
  int x = intProp(root, "x", 0);
  int y = intProp(root, "y", 0);
  auto id = XCreateSimpleWindow(display_, DefaultRootWindow(display_), x, y,
                                width, height, 1, color("#303030"), color("#f4f4f4"));
  XSelectInput(display_, id,
               ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask |
                   ButtonReleaseMask | PointerMotionMask | StructureNotifyMask |
                   FocusChangeMask);
  XSetWMProtocols(display_, id, &wmDelete_, 1);
  XStoreName(display_, id, title.c_str());
  XChangeProperty(display_, id, netWmName_, utf8String_, 8, PropModeReplace,
                  reinterpret_cast<const unsigned char *>(title.data()), title.size());
  if (overrideRedirect) {
    XSetWindowAttributes attributes{};
    attributes.override_redirect = x11::XTrue;
    XChangeWindowAttributes(display_, id, CWOverrideRedirect, &attributes);
  }
  auto gc = XCreateGC(display_, id, 0, nullptr);
  TopLevel state;
  state.root = root;
  state.id = id;
  state.gc = gc;
  state.width = width;
  state.height = height;
  state.utility = utility;
  state.overrideRedirect = overrideRedirect;
  windows_.emplace(id, std::move(state));
  root->nativeHandle = reinterpret_cast<void *>(static_cast<uintptr_t>(id));
  markRealized(root, id, true);
  layout(*stateFor(id));
  return id;
}

void NativeBackend::markRealized(const std::shared_ptr<ui::UIElement> &element,
                                 x11::Window id, bool realized) {
  if (!element) return;
  element->nativeHandle = reinterpret_cast<void *>(static_cast<uintptr_t>(id));
  element->realized = realized;
  for (auto &child : element->children) markRealized(child, id, realized);
}

void NativeBackend::eraseTree(const std::shared_ptr<ui::UIElement> &element) {
  if (!element) return;
  for (auto &child : element->children) eraseTree(child);
  elements_.erase(element->id);
  element->nativeHandle = nullptr;
  element->realized = false;
  element->visible = false;
}

void NativeBackend::realize(std::shared_ptr<ui::UIElement> element) {
  if (!initialized_ && !initialize()) return;
  element = canonical(element);
  if (!element) return;
  auto root = rootFor(element);
  if (root != element) {
    realize(root);
    return;
  }
  if (!root->nativeHandle) createTopLevel(root, false, false);
}

void NativeBackend::show(std::shared_ptr<ui::UIElement> element) {
  realize(element);
  auto *state = stateFor(element);
  if (!state) return;
  if (useWayland_) wayland_->show(state->id);
  else XMapRaised(display_, state->id);
  state->visible = true;
  state->root->visible = true;
  activeWindow_ = state->id;
  redraw(state->id);
  if (display_) XFlush(display_);
}

void NativeBackend::hide(std::shared_ptr<ui::UIElement> element) {
  auto *state = stateFor(element);
  if (!state) return;
  if (useWayland_) wayland_->hide(state->id);
  else XUnmapWindow(display_, state->id);
  state->visible = false;
  state->root->visible = false;
  if (display_) XFlush(display_);
}

void NativeBackend::closeXWindow(x11::Window id, bool destroy, bool notify) {
  auto found = windows_.find(id);
  if (found == windows_.end() || found->second.closing) return;
  auto root = found->second.root;
  found->second.closing = true;
  if (destroy && useWayland_) wayland_->destroySurface(id);
  else if (destroy && display_) XDestroyWindow(display_, id);
  if (found->second.gc) XFreeGC(display_, found->second.gc);
  if (activeWindow_ == id) activeWindow_ = 0;
  if (trayWindow_ == id) trayWindow_ = 0;
  if (trayMenuWindow_ == id) trayMenuWindow_ = 0;
  windows_.erase(found);
  eraseTree(root);
  if (notify && !hasActiveWindows() && allWindowsClosedCallback_ && !shuttingDown_)
    allWindowsClosedCallback_();
}

void NativeBackend::close(std::shared_ptr<ui::UIElement> element) {
  auto root = rootFor(element);
  if (!root) return;
  auto *state = stateFor(root);
  if (state) closeXWindow(state->id, true);
  else eraseTree(root);
}

bool NativeBackend::hasActiveWindows() const {
  return std::any_of(windows_.begin(), windows_.end(), [](const auto &entry) {
    return entry.second.visible && !entry.second.utility;
  });
}

void NativeBackend::onAllWindowsClosed(std::function<void()> callback) {
  allWindowsClosedCallback_ = std::move(callback);
}

void NativeBackend::setApplicationMetadata(const ApplicationMetadata &meta) {
  appMeta_ = meta;
}

void NativeBackend::resetPerRunState() {
  std::vector<x11::Window> ids;
  for (const auto &[id, state] : windows_) ids.push_back(id);
  for (auto id : ids) closeXWindow(id, true, false);
  activeWindow_ = 0;
  loopRunning_ = false;
}

NativeBackend::Rect NativeBackend::preferred(
    const std::shared_ptr<ui::UIElement> &element) const {
  if (!element) return {};
  const auto &type = element->type;
  if (type == ui::ElementType::TEXT || type == ui::ElementType::LABEL)
    return {0, 0, textWidth(stringProp(element, "text")) + 8, 26};
  if (type == ui::ElementType::BUTTON)
    return {0, 0, std::max(80, textWidth(stringProp(element, "text")) + 24), 32};
  if (type == ui::ElementType::INPUT) return {0, 0, 180, 32};
  if (type == ui::ElementType::TEXTAREA) return {0, 0, 220, 80};
  if (type == ui::ElementType::CHECKBOX || type == ui::ElementType::TOGGLE)
    return {0, 0, textWidth(stringProp(element, "text")) + 38, 28};
  if (type == ui::ElementType::SLIDER) return {0, 0, 180, 30};
  if (type == ui::ElementType::DROPDOWN) return {0, 0, 180, 32};
  if (type == ui::ElementType::PROGRESS) return {0, 0, 180, 20};
  if (type == ui::ElementType::SPINNER) return {0, 0, 28, 28};
  if (type == ui::ElementType::DIVIDER || type == ui::ElementType::MENU_SEP)
    return {0, 0, 160, 9};
  if (type == ui::ElementType::SPACER) {
    int size = intProp(element, "size", 10);
    return {0, 0, size, size};
  }
  if (type == ui::ElementType::CANVAS || type == ui::ElementType::IMAGE ||
      type == ui::ElementType::ICON)
    return {0, 0, intProp(element, "width", 64), intProp(element, "height", 64)};
  if (type == ui::ElementType::MENU_ITEM)
    return {0, 0, std::max(120, textWidth(stringProp(element, "text")) +
                                  textWidth(stringProp(element, "shortcut")) + 28), 30};

  Rect result{0, 0, kPadding * 2, kPadding * 2};
  if (type == ui::ElementType::ROW ||
      (type == ui::ElementType::FLEX && stringProp(element, "direction", "row") == "row")) {
    for (const auto &child : element->children) {
      auto size = preferred(child);
      result.w += size.w + (result.h > kPadding * 2 ? kSpacing : 0);
      result.h = std::max(result.h, size.h + kPadding * 2);
    }
  } else {
    for (const auto &child : element->children) {
      auto size = preferred(child);
      result.w = std::max(result.w, size.w + kPadding * 2);
      result.h += size.h + (result.h > kPadding * 2 ? kSpacing : 0);
    }
  }
  return result;
}

void NativeBackend::layout(TopLevel &state) {
  state.rects.clear();
  layoutElement(state, state.root, {0, 0, state.width, state.height});
}

void NativeBackend::layoutElement(TopLevel &state,
                                  const std::shared_ptr<ui::UIElement> &element,
                                  const Rect &rect) {
  if (!element) return;
  state.rects[element->id] = rect;
  if (element->children.empty()) return;

  const auto &type = element->type;
  const bool horizontal = type == ui::ElementType::ROW ||
      (type == ui::ElementType::FLEX && stringProp(element, "direction", "row") == "row");
  const bool grid = type == ui::ElementType::GRID || type == ui::ElementType::TABLE;
  Rect content{rect.x + kPadding, rect.y + kPadding,
               std::max(1, rect.w - 2 * kPadding),
               std::max(1, rect.h - 2 * kPadding)};
  int x = content.x;
  int y = content.y;
  int cols = grid ? std::max(1, intProp(element, "cols", 2)) : 0;
  int cellWidth = grid ? std::max(1, content.w / cols) : 0;
  int cellHeight = grid ? 40 : 0;
  int index = 0;
  for (const auto &child : element->children) {
    auto size = preferred(child);
    Rect childRect;
    if (grid) {
      childRect = {x + (index % cols) * cellWidth,
                   y + (index / cols) * cellHeight,
                   std::max(1, cellWidth - kSpacing), cellHeight - kSpacing};
    } else if (horizontal) {
      childRect = {x, y, size.w, std::max(1, content.h)};
      x += size.w + kSpacing;
    } else {
      childRect = {x, y, content.w, size.h};
      y += size.h + kSpacing;
    }
    layoutElement(state, child, childRect);
    ++index;
  }
}

unsigned long NativeBackend::color(const std::string &name) {
  if (useWayland_) {
    static const std::unordered_map<std::string, unsigned long> named = {
        {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000},
        {"green", 0x008000}, {"blue", 0x0000ff}, {"transparent", 0x000000}};
    if (auto found = named.find(name); found != named.end()) return found->second;
    if (name.size() == 7 && name[0] == '#') {
      try {
        return std::stoul(name.substr(1), nullptr, 16);
      } catch (const std::exception &) {
        return 0;
      }
    }
    if (name.size() == 4 && name[0] == '#') {
      try {
        unsigned value = std::stoul(name.substr(1), nullptr, 16);
        unsigned r = (value >> 8) & 0xf;
        unsigned g = (value >> 4) & 0xf;
        unsigned b = value & 0xf;
        return (r * 17 << 16) | (g * 17 << 8) | b * 17;
      } catch (const std::exception &) {
        return 0;
      }
    }
    return 0x202020;
  }
  if (!display_) return 0;
  XColor color{};
  if (!XParseColor(display_, DefaultColormap(display_, DefaultScreen(display_)),
                   name.c_str(), &color) ||
      !XAllocColor(display_, DefaultColormap(display_, DefaultScreen(display_)), &color)) {
    return BlackPixel(display_, DefaultScreen(display_));
  }
  return color.pixel;
}

int NativeBackend::textWidth(const std::string &value) const {
  return font_ ? XTextWidth(font_, value.data(), value.size()) : value.size() * 7;
}

void NativeBackend::setForeground(TopLevel &state, const std::string &name) {
  if (useWayland_) state.foreground = color(name);
  else XSetForeground(display_, state.gc, color(name));
}

void NativeBackend::drawPoint(TopLevel &state, int x, int y) {
  if (!useWayland_) {
    XDrawPoint(display_, state.id, state.gc, x, y);
    return;
  }
  auto &surface = *state.waylandSurface;
  if (x < 0 || y < 0 || x >= surface.width || y >= surface.height) return;
  surface.pixels[static_cast<std::size_t>(y) * surface.width + x] =
      static_cast<uint32_t>(state.foreground);
}

void NativeBackend::fillRectangle(TopLevel &state, int x, int y, int w, int h) {
  if (!useWayland_) {
    XFillRectangle(display_, state.id, state.gc, x, y, w, h);
    return;
  }
  int x2 = std::min(x + w, state.waylandSurface->width);
  int y2 = std::min(y + h, state.waylandSurface->height);
  for (int py = std::max(0, y); py < y2; ++py)
    for (int px = std::max(0, x); px < x2; ++px) drawPoint(state, px, py);
}

void NativeBackend::drawLine(TopLevel &state, int x1, int y1, int x2, int y2) {
  if (!useWayland_) {
    XDrawLine(display_, state.id, state.gc, x1, y1, x2, y2);
    return;
  }
  int dx = std::abs(x2 - x1);
  int sx = x1 < x2 ? 1 : -1;
  int dy = -std::abs(y2 - y1);
  int sy = y1 < y2 ? 1 : -1;
  int error = dx + dy;
  while (true) {
    drawPoint(state, x1, y1);
    if (x1 == x2 && y1 == y2) break;
    int twice = 2 * error;
    if (twice >= dy) { error += dy; x1 += sx; }
    if (twice <= dx) { error += dx; y1 += sy; }
  }
}

void NativeBackend::drawRectangle(TopLevel &state, int x, int y, int w, int h) {
  if (!useWayland_) {
    XDrawRectangle(display_, state.id, state.gc, x, y, w, h);
    return;
  }
  drawLine(state, x, y, x + w, y);
  drawLine(state, x + w, y, x + w, y + h);
  drawLine(state, x + w, y + h, x, y + h);
  drawLine(state, x, y + h, x, y);
}

void NativeBackend::drawArc(TopLevel &state, int x, int y, int w, int h,
                            int start, int span) {
  if (!useWayland_) {
    XDrawArc(display_, state.id, state.gc, x, y, w, h, start, span);
    return;
  }
  constexpr double pi = 3.14159265358979323846;
  double cx = x + w / 2.0;
  double cy = y + h / 2.0;
  double rx = w / 2.0;
  double ry = h / 2.0;
  int px = 0;
  int py = 0;
  for (int degree = 0; degree <= span; degree += 64) {
    double angle = (start + degree) / 64.0 * pi / 180.0;
    int nx = static_cast<int>(cx + std::cos(angle) * rx);
    int ny = static_cast<int>(cy - std::sin(angle) * ry);
    if (degree) drawLine(state, px, py, nx, ny);
    px = nx;
    py = ny;
  }
}

void NativeBackend::fillArc(TopLevel &state, int x, int y, int w, int h,
                            int start, int span) {
  if (!useWayland_) {
    XFillArc(display_, state.id, state.gc, x, y, w, h, start, span);
    return;
  }
  constexpr double pi = 3.14159265358979323846;
  double cx = x + w / 2.0;
  double cy = y + h / 2.0;
  double rx = std::max(1.0, w / 2.0);
  double ry = std::max(1.0, h / 2.0);
  for (int py = y; py <= y + h; ++py) {
    for (int px = x; px <= x + w; ++px) {
      double nx = (px - cx) / rx;
      double ny = (cy - py) / ry;
      if (nx * nx + ny * ny > 1.0) continue;
      double angle = std::atan2(ny, nx) * 180.0 / pi;
      if (angle < 0) angle += 360.0;
      double begin = start / 64.0;
      double extent = span / 64.0;
      double relative = std::fmod(angle - begin + 360.0, 360.0);
      if (extent >= 360.0 || relative <= extent) drawPoint(state, px, py);
    }
  }
}

void NativeBackend::drawText(TopLevel &state, const Rect &rect,
                             const std::string &value,
                             const std::string &colorName,
                             const std::string &align, bool bold) {
  if (value.empty()) return;
  int width = textWidth(value);
  int x = rect.x + 4;
  if (align == "center") x = rect.x + std::max(2, (rect.w - width) / 2);
  else if (align == "right") x = rect.x + std::max(2, rect.w - width - 4);
  setForeground(state, colorName);

  if (useWayland_) {
    auto face = static_cast<FT_Face>(ftFace_);
    auto &surface = *state.waylandSurface;
    if (!face) return;
    int baseline = rect.y + (rect.h + 12) / 2;
    int penX = x;
    for (std::size_t offset = 0; offset < value.size();) {
      uint32_t codepoint = static_cast<unsigned char>(value[offset++]);
      if ((codepoint & 0xe0) == 0xc0 && offset < value.size()) {
        uint32_t b1 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        codepoint = ((codepoint & 0x1f) << 6) | b1;
      } else if ((codepoint & 0xf0) == 0xe0 && offset + 1 < value.size()) {
        uint32_t b1 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        uint32_t b2 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        codepoint = ((codepoint & 0x0f) << 12) | (b1 << 6) | b2;
      } else if ((codepoint & 0xf8) == 0xf0 && offset + 2 < value.size()) {
        uint32_t b1 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        uint32_t b2 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        uint32_t b3 = static_cast<unsigned char>(value[offset++]) & 0x3f;
        codepoint = ((codepoint & 0x07) << 18) | (b1 << 12) | (b2 << 6) | b3;
      }
      if (FT_Load_Char(face, codepoint, FT_LOAD_RENDER) != 0) continue;
      if (bold) FT_GlyphSlot_Embolden(face->glyph);
      const auto &bitmap = face->glyph->bitmap;
      for (unsigned int row = 0; row < bitmap.rows; ++row) {
        for (unsigned int column = 0; column < bitmap.width; ++column) {
          unsigned char alpha = bitmap.buffer[row * bitmap.pitch + column];
          if (!alpha) continue;
          int px = penX + face->glyph->bitmap_left + static_cast<int>(column);
          int py = baseline - face->glyph->bitmap_top + static_cast<int>(row);
          if (px < rect.x || py < rect.y || px >= rect.x + rect.w ||
              py >= rect.y + rect.h || px < 0 || py < 0 ||
              px >= surface.width || py >= surface.height) continue;
          auto &pixel = surface.pixels[static_cast<std::size_t>(py) * surface.width + px];
          unsigned r = (state.foreground >> 16) & 0xff;
          unsigned g = (state.foreground >> 8) & 0xff;
          unsigned b = state.foreground & 0xff;
          unsigned oldR = (pixel >> 16) & 0xff;
          unsigned oldG = (pixel >> 8) & 0xff;
          unsigned oldB = pixel & 0xff;
          pixel = ((r * alpha + oldR * (255 - alpha)) / 255 << 16) |
                  ((g * alpha + oldG * (255 - alpha)) / 255 << 8) |
                  ((b * alpha + oldB * (255 - alpha)) / 255);
        }
      }
      penX += face->glyph->advance.x >> 6;
    }
    return;
  }

  if (!font_) return;
  int baseline = rect.y + std::max(font_->ascent, (rect.h + font_->ascent - font_->descent) / 2);
  XRectangle clip{static_cast<short>(rect.x), static_cast<short>(rect.y),
                  static_cast<unsigned short>(std::max(0, rect.w)),
                  static_cast<unsigned short>(std::max(0, rect.h))};
  XSetClipRectangles(display_, state.gc, 0, 0, &clip, 1, 0);
  XDrawString(display_, state.id, state.gc, x, baseline, value.data(), value.size());
  XSetClipMask(display_, state.gc, x11::XNone);
  (void)bold;
}

const NativeBackend::ImageData *NativeBackend::loadImage(const std::string &path) {
  auto cached = images_.find(path);
  if (cached != images_.end()) return cached->second.rgb.empty() ? nullptr : &cached->second;
  ImageData data;
  std::ifstream input(path, std::ios::binary);
  std::string magic;
  input >> magic;
  if (magic == "P6" || magic == "P3") {
    auto nextToken = [&input] {
      std::string token;
      while (input >> token) {
        if (token[0] == '#') input.ignore(4096, '\n');
        else break;
      }
      return token;
    };
    data.width = std::atoi(nextToken().c_str());
    data.height = std::atoi(nextToken().c_str());
    int maxValue = std::atoi(nextToken().c_str());
    if (data.width > 0 && data.height > 0 && maxValue > 0 && maxValue <= 255) {
      std::size_t size = static_cast<std::size_t>(data.width) * data.height * 3;
      data.rgb.resize(size);
      if (magic == "P6") {
        input.get();
        input.read(reinterpret_cast<char *>(data.rgb.data()), size);
      } else {
        for (auto &channel : data.rgb) {
          int value = 0;
          input >> value;
          channel = static_cast<unsigned char>(std::clamp(value, 0, 255));
        }
      }
    }
  }
  if (!input && magic != "P3") data.rgb.clear();
  auto [ inserted, ok ] = images_.emplace(path, std::move(data));
  (void)ok;
  return inserted->second.rgb.empty() ? nullptr : &inserted->second;
}

void NativeBackend::drawImage(TopLevel &state, const Rect &rect,
                              const std::string &path) {
  const auto *image = loadImage(path);
  if (!image) {
    drawText(state, rect, path.empty() ? "image" : path, "#606060", "center");
    return;
  }
  for (int y = 0; y < rect.h; ++y) {
    int sy = std::min(image->height - 1, y * image->height / std::max(1, rect.h));
    for (int x = 0; x < rect.w; ++x) {
      int sx = std::min(image->width - 1, x * image->width / std::max(1, rect.w));
      std::size_t offset = (static_cast<std::size_t>(sy) * image->width + sx) * 3;
      setForeground(state, rgbString(image->rgb[offset], image->rgb[offset + 1],
                                    image->rgb[offset + 2]));
      drawPoint(state, rect.x + x, rect.y + y);
    }
  }
}

void NativeBackend::drawElement(TopLevel &state,
                                const std::shared_ptr<ui::UIElement> &element) {
  auto found = state.rects.find(element->id);
  if (found == state.rects.end()) return;
  const Rect rect = found->second;
  const auto &type = element->type;
  std::string background = stringProp(element, "background");
  if (!background.empty()) {
    setForeground(state, background);
    fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
  }
  std::string foreground = stringProp(element, "color", "#202020");
  if (type == ui::ElementType::TEXT || type == ui::ElementType::LABEL) {
    drawText(state, rect, stringProp(element, "text"), foreground,
             stringProp(element, "align", "left"), boolProp(element, "bold"));
  } else if (type == ui::ElementType::BUTTON) {
    setForeground(state, state.pressed == element->id ? "#a8c8e8" : "#d8d8d8");
    fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
    setForeground(state, "#505050");
    drawRectangle(state, rect.x, rect.y, rect.w - 1, rect.h - 1);
    drawText(state, rect, stringProp(element, "text"), foreground, "center");
  } else if (type == ui::ElementType::INPUT || type == ui::ElementType::TEXTAREA) {
    setForeground(state, "#ffffff");
    fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
    setForeground(state, state.focused == element->id ? "#3070c0" : "#808080");
    drawRectangle(state, rect.x, rect.y, rect.w - 1, rect.h - 1);
    std::string value = stringProp(element, "value");
    std::string displayed = value.empty() ? stringProp(element, "placeholder") : value;
    if (!value.empty() && boolProp(element, "password"))
      displayed = std::string(value.size(), '*');
    drawText(state, rect, displayed, value.empty() ? "#888888" : foreground);
  } else if (type == ui::ElementType::CHECKBOX || type == ui::ElementType::TOGGLE) {
    setForeground(state, foreground);
    drawRectangle(state, rect.x + 2, rect.y + 5, 16, 16);
    bool checked = type == ui::ElementType::CHECKBOX ? boolProp(element, "checked")
                                                     : boolProp(element, "value");
    if (checked) {
      drawLine(state, rect.x + 4, rect.y + 13,
                rect.x + 8, rect.y + 18);
      drawLine(state, rect.x + 8, rect.y + 18,
                rect.x + 17, rect.y + 7);
    }
    Rect labelRect{rect.x + 25, rect.y, rect.w - 25, rect.h};
    drawText(state, labelRect, stringProp(element, "text"), foreground);
  } else if (type == ui::ElementType::SLIDER) {
    int min = intProp(element, "min", 0);
    int max = std::max(min + 1, intProp(element, "max", 100));
    int value = std::clamp(intProp(element, "value", min), min, max);
    int handle = rect.x + (rect.w - 12) * (value - min) / (max - min);
    setForeground(state, "#808080");
    drawLine(state, rect.x, rect.y + rect.h / 2,
              rect.x + rect.w - 1, rect.y + rect.h / 2);
    setForeground(state, "#4080c0");
    fillRectangle(state, handle, rect.y + 3, 12, rect.h - 6);
  } else if (type == ui::ElementType::DROPDOWN) {
    setForeground(state, "#ffffff");
    fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
    setForeground(state, "#606060");
    drawRectangle(state, rect.x, rect.y, rect.w - 1, rect.h - 1);
    drawText(state, rect, stringProp(element, "value", "Select"), foreground);
    drawText(state, {rect.x + rect.w - 22, rect.y, 18, rect.h}, "v", foreground, "center");
  } else if (type == ui::ElementType::PROGRESS) {
    setForeground(state, "#d0d0d0");
    fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
    int max = std::max(1, intProp(element, "max", 100));
    int value = std::clamp(intProp(element, "value", 0), 0, max);
    setForeground(state, "#4080c0");
    fillRectangle(state, rect.x, rect.y, rect.w * value / max, rect.h);
  } else if (type == ui::ElementType::SPINNER) {
    setForeground(state, "#4080c0");
    drawArc(state, rect.x + 3, rect.y + 3,
             rect.w - 6, rect.h - 6, 30 * 64, 270 * 64);
  } else if (type == ui::ElementType::DIVIDER || type == ui::ElementType::MENU_SEP) {
    setForeground(state, "#a0a0a0");
    drawLine(state, rect.x, rect.y + rect.h / 2,
              rect.x + rect.w - 1, rect.y + rect.h / 2);
  } else if (type == ui::ElementType::ICON) {
    drawText(state, rect, stringProp(element, "name", "?"), foreground, "center");
  } else if (type == ui::ElementType::IMAGE) {
    drawImage(state, rect, stringProp(element, "path"));
  } else if (type == ui::ElementType::MENU_ITEM) {
    drawText(state, rect, stringProp(element, "text"), foreground);
    drawText(state, rect, stringProp(element, "shortcut"), "#707070", "right");
  } else if (type == ui::ElementType::CANVAS) {
    drawCanvas(state, element, rect);
  }
  for (const auto &child : element->children) drawElement(state, child);
}

void NativeBackend::redraw(const std::shared_ptr<ui::UIElement> &element) {
  auto *state = stateFor(element);
  if (state) redraw(state->id);
}

void NativeBackend::redraw(x11::Window id) {
  auto *state = stateFor(id);
  if (!state || (!display_ && !useWayland_)) return;
  int width = std::max(1, intProp(state->root, "width", state->width));
  int height = std::max(1, intProp(state->root, "height", state->height));
  if (width != state->width || height != state->height) {
    state->width = width;
    state->height = height;
    if (useWayland_) {
      state->waylandSurface->width = width;
      state->waylandSurface->height = height;
      state->waylandSurface->pixels.assign(
          static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0);
    } else {
      XResizeWindow(display_, id, width, height);
    }
  }
  layout(*state);
  setForeground(*state, "#f4f4f4");
  fillRectangle(*state, 0, 0, state->width, state->height);
  drawElement(*state, state->root);
  for (const auto &[rect, index] : state->dropdownOptions) {
    auto options = splitOptions(stringProp(resolve(state->openDropdown), "options"));
    if (index >= options.size()) continue;
    setForeground(*state, "#ffffff");
    fillRectangle(*state, rect.x, rect.y, rect.w, rect.h);
    setForeground(*state, "#606060");
    drawRectangle(*state, rect.x, rect.y, rect.w - 1, rect.h - 1);
    drawText(*state, rect, options[index], "#202020");
  }
  if (useWayland_) {
    if (state->opacity < 1.0) {
      for (auto &pixel : state->waylandSurface->pixels) {
        unsigned r = ((pixel >> 16) & 0xff) * state->opacity;
        unsigned g = ((pixel >> 8) & 0xff) * state->opacity;
        unsigned b = (pixel & 0xff) * state->opacity;
        pixel = (r << 16) | (g << 8) | b;
      }
    }
    wayland_->present(*state->waylandSurface);
  } else {
    XFlush(display_);
  }
}

std::shared_ptr<ui::UIElement> NativeBackend::hitTest(TopLevel &state, int x, int y) const {
  std::shared_ptr<ui::UIElement> best;
  int bestArea = std::numeric_limits<int>::max();
  for (const auto &[id, rect] : state.rects) {
    if (!rect.contains(x, y)) continue;
    auto foundElement = elements_.find(id);
    auto element = foundElement == elements_.end() ? nullptr : foundElement->second;
    if (!element || !element->children.empty()) continue;
    int area = rect.w * rect.h;
    if (area < bestArea) {
      bestArea = area;
      best = element;
    }
  }
  return best;
}

void NativeBackend::emit(const std::shared_ptr<ui::UIElement> &element,
                         const char *name) {
  if (!element) return;
  auto handler = element->events.find(name);
  if (handler == element->events.end()) return;
  if (auto *callback = std::get_if<ui::UIEventCallback>(&handler->second)) (*callback)();
  else if (auto *callback = std::get_if<ui::UIEventCallbackWithValue>(&handler->second))
    (*callback)(stringProp(element, "value"));
}

void NativeBackend::emit(const std::shared_ptr<ui::UIElement> &element,
                         const char *name, const std::string &value) {
  if (!element) return;
  auto handler = element->events.find(name);
  if (handler == element->events.end()) return;
  if (auto *callback = std::get_if<ui::UIEventCallbackWithValue>(&handler->second))
    (*callback)(value);
  else if (auto *callback = std::get_if<ui::UIEventCallback>(&handler->second)) (*callback)();
}

void NativeBackend::emit(const std::shared_ptr<ui::UIElement> &element,
                         const char *name, int x, int y) {
  if (!element) return;
  auto handler = element->events.find(name);
  if (handler == element->events.end()) return;
  if (auto *callback = std::get_if<ui::UIEventCallbackWithXY>(&handler->second))
    (*callback)(x, y);
  else if (auto *callback = std::get_if<ui::UIEventCallback>(&handler->second)) (*callback)();
}

void NativeBackend::focusElement(TopLevel &state, ui::ElementId id) {
  if (state.focused == id) return;
  auto previous = resolve(state.focused);
  state.focused = id;
  if (previous) emit(previous, "blur");
  if (auto current = resolve(id)) emit(current, "focus");
}

void NativeBackend::updateSlider(TopLevel &state,
                                 const std::shared_ptr<ui::UIElement> &element,
                                 int x) {
  auto rect = state.rects[element->id];
  int min = intProp(element, "min", 0);
  int max = std::max(min + 1, intProp(element, "max", 100));
  int value = min + (max - min) * std::clamp(x - rect.x, 0, rect.w) / std::max(1, rect.w);
  element->set("value", static_cast<int64_t>(value));
  element->set("text", std::to_string(value));
  emit(element, "change", std::to_string(value));
  redraw(state.id);
}

void NativeBackend::activateElement(
    TopLevel &state, const std::shared_ptr<ui::UIElement> &element, int x,
    int y, bool release) {
  if (!element) return;
  const auto &type = element->type;
  if (type == ui::ElementType::INPUT || type == ui::ElementType::TEXTAREA)
    focusElement(state, element->id);
  if (type == ui::ElementType::SLIDER) {
    updateSlider(state, element, x);
    return;
  }
  if (!release) return;
  if (type == ui::ElementType::BUTTON || type == ui::ElementType::MENU_ITEM) {
    emit(element, "click");
  } else if (type == ui::ElementType::CHECKBOX) {
    element->set("checked", !boolProp(element, "checked"));
    emit(element, "change");
    emit(element, "click");
  } else if (type == ui::ElementType::TOGGLE) {
    element->set("value", !boolProp(element, "value"));
    emit(element, "change");
    emit(element, "click");
  } else if (type == ui::ElementType::DROPDOWN) {
    if (state.openDropdown == element->id) {
      state.openDropdown = 0;
      state.dropdownOptions.clear();
    } else {
      state.openDropdown = element->id;
      state.dropdownOptions.clear();
      auto rect = state.rects[element->id];
      auto options = splitOptions(stringProp(element, "options"));
      for (std::size_t i = 0; i < options.size(); ++i)
        state.dropdownOptions.push_back({{rect.x, rect.y + static_cast<int>(rect.h * (i + 1)),
                                         rect.w, rect.h}, i});
    }
  } else if (type == ui::ElementType::CANVAS) {
    auto rect = state.rects[element->id];
    emit(element, "click", x - rect.x, y - rect.y);
  }
  redraw(state.id);
}

void NativeBackend::handleButton(x11::Window id, int x, int y,
                                 unsigned int button, bool press) {
  auto *state = stateFor(id);
  if (!state || button != Button1) return;
  if (press && state->openDropdown) {
    for (const auto &[rect, index] : state->dropdownOptions) {
      if (!rect.contains(x, y)) continue;
      auto dropdown = resolve(state->openDropdown);
      auto options = splitOptions(stringProp(dropdown, "options"));
      if (dropdown && index < options.size()) {
        dropdown->set("selected", static_cast<int64_t>(index)).set("value", options[index]);
        emit(dropdown, "change", options[index]);
      }
      state->openDropdown = 0;
      state->dropdownOptions.clear();
      redraw(id);
      return;
    }
  }
  auto element = hitTest(*state, x, y);
  if (press) {
    state->pressed = element ? element->id : 0;
    activateElement(*state, element, x, y, false);
  } else {
    if (element && element->id == state->pressed) activateElement(*state, element, x, y, true);
    state->pressed = 0;
    redraw(id);
  }
}

// Transport-neutral motion: a slider drag keeps working, and every other
// element now receives mousemove with coordinates relative to its own rect.
void NativeBackend::handleMotion(x11::Window id, int x, int y) {
  auto *state = stateFor(id);
  if (!state) return;
  if (auto element = resolve(state->pressed)) {
    if (element->type == ui::ElementType::SLIDER) {
      updateSlider(*state, element, x);
      return;
    }
  }
  auto element = resolve(state->hovered);
  if (!element) return;
  auto &rect = state->rects[element->id];
  emit(element, "mousemove", x - rect.x, y - rect.y);
}

// enter/leave are tracked from the same hover state, so crossing an element
// boundary emits leave on the old one and enter on the new one exactly once.
void NativeBackend::handleHover(x11::Window id, int x, int y) {
  auto *state = stateFor(id);
  if (!state) return;
  auto element = hitTest(*state, x, y);
  auto previous = resolve(state->hovered);
  auto current = element.get();
  if (previous.get() == current) return;
  if (previous) emit(previous, "leave");
  state->hovered = current ? current->id : 0;
  if (element) emit(element, "enter");
}

void NativeBackend::handleScroll(x11::Window id, int x, int y, int direction) {
  auto *state = stateFor(id);
  if (!state) return;
  auto element = hitTest(*state, x, y);
  if (!element) return;
  emit(element, "scroll", std::to_string(direction));
}

// The pointer can leave the window without a motion event arriving inside it,
// so hover is dropped by an explicit leave rather than by a hit-test miss.
void NativeBackend::handlePointerLeave(x11::Window id) {
  auto *state = stateFor(id);
  if (!state) return;
  auto previous = resolve(state->hovered);
  state->hovered = 0;
  if (previous) emit(previous, "leave");
}

void NativeBackend::handleWindowFocus(x11::Window id) {
  auto *state = stateFor(id);
  if (!state || activeWindow_ == id) return;
  if (activeWindow_) {
    if (auto *previous = stateFor(activeWindow_)) {
      if (previous != state) emit(previous->root, "blur");
    }
  }
  activeWindow_ = id;
  emit(state->root, "focus");
}

void NativeBackend::handleWindowUnfocus(x11::Window id) {
  auto *state = stateFor(id);
  if (!state) return;
  if (state->focused) {
    if (auto element = resolve(state->focused)) emit(element, "blur");
    state->focused = 0;
  }
  if (activeWindow_ == id) {
    emit(state->root, "blur");
    activeWindow_ = 0;
  }
}

void NativeBackend::handleKey(x11::Window id, const x11::XKeyEvent &event) {
  KeySym symbol = XLookupKeysym(const_cast<x11::XKeyEvent *>(&event), 0);
  char text[64];
  int count = XLookupString(const_cast<x11::XKeyEvent *>(&event), text,
                            sizeof(text), nullptr, nullptr);
  handleInputKey(id, symbol, std::string(text, count > 0 ? count : 0), true);
}

void NativeBackend::handleInputKey(x11::Window id, uint32_t keysym,
                                   const std::string &utf8, bool pressed) {
  auto *state = stateFor(id);
  if (!state) return;
  auto element = resolve(state->focused);
  if (!element) return;
  // Releases carry no text, but they are still observable: a script holding a
  // key needs both edges. Emit before the element-type gate so a release on a
  // non-text element is not silently swallowed.
  emit(element, pressed ? "keydown" : "keyup",
       std::to_string(static_cast<long>(keysym)));
  if (!pressed) return;
  if (element->type != ui::ElementType::INPUT &&
      element->type != ui::ElementType::TEXTAREA)
    return;
  std::string value = stringProp(element, "value");
  std::size_t &cursor = state->cursors[element->id];
  cursor = std::min(cursor, value.size());
  if (keysym == XK_BackSpace) {
    if (cursor > 0) value.erase(--cursor, 1);
  } else if (keysym == XK_Delete) {
    if (cursor < value.size()) value.erase(cursor, 1);
  } else if (keysym == XK_Left) {
    if (cursor > 0) --cursor;
  } else if (keysym == XK_Right) {
    if (cursor < value.size()) ++cursor;
  } else if (keysym == XK_Home) {
    cursor = 0;
  } else if (keysym == XK_End) {
    cursor = value.size();
  } else if (keysym == XK_Return || keysym == XK_KP_Enter) {
    emit(element, "change", value);
    emit(element, "submit", value);
  } else {
    for (unsigned char c : utf8) {
      if (c >= 32 && c != 127) value.insert(value.begin() + cursor++, c);
    }
  }
  element->set("value", value);
  emit(element, "input", value);
  redraw(id);
}

void NativeBackend::handleEvent(const x11::XEvent &event) {
  switch (event.type) {
  case x11::XExpose:
    redraw(event.xexpose.window);
    break;
  case x11::XConfigureNotify: {
    auto *state = stateFor(event.xconfigure.window);
    if (state && (state->width != event.xconfigure.width ||
                  state->height != event.xconfigure.height)) {
      state->width = event.xconfigure.width;
      state->height = event.xconfigure.height;
      state->root->set("width", static_cast<int64_t>(state->width))
          .set("height", static_cast<int64_t>(state->height));
      // The config notification only tells us a size changed. Apply it, or the
      // script sees "resize" while the native window keeps its old geometry.
      if (!useWayland_) {
        XResizeWindow(display_, state->id, static_cast<unsigned>(state->width),
                      static_cast<unsigned>(state->height));
      } else if (state->waylandSurface) {
        state->waylandSurface->width =
            static_cast<int>(state->width);
        state->waylandSurface->height =
            static_cast<int>(state->height);
      }
      emit(state->root, "resize");
      redraw(state->id);
    }
    break;
  }
  case x11::XButtonPress:
    handleButton(event.xbutton.window, event.xbutton.x, event.xbutton.y,
                 event.xbutton.button, true);
    if (event.xbutton.button == Button4) handleScroll(event.xbutton.window,
                                                       event.xbutton.x, event.xbutton.y, -1);
    else if (event.xbutton.button == Button5)
      handleScroll(event.xbutton.window, event.xbutton.x, event.xbutton.y, 1);
    break;
  case x11::XButtonRelease:
    handleButton(event.xbutton.window, event.xbutton.x, event.xbutton.y,
                 event.xbutton.button, false);
    break;
  case x11::XMotionNotify: {
    handleHover(event.xmotion.window, event.xmotion.x, event.xmotion.y);
    handleMotion(event.xmotion.window, event.xmotion.x, event.xmotion.y);
    break;
  }
  case x11::XKeyPress:
    handleKey(event.xkey.window, event.xkey);
    break;
  case x11::XKeyRelease: {
    // XLookupString needs a writeable copy of the event; it synthesises the
    // released key's own text rather than the currently-held modifiers'.
    x11::XKeyEvent released = event.xkey;
    handleInputKey(released.window,
                   XLookupKeysym(&released, 0), std::string(), false);
    break;
  }
  case x11::XFocusIn:
    handleWindowFocus(event.xfocus.window);
    break;
  case x11::XFocusOut:
    handleWindowUnfocus(event.xfocus.window);
    break;
  case x11::XDestroyNotify:
    closeXWindow(event.xdestroywindow.window, false);
    break;
  case x11::XClientMessage:
    if (event.xclient.message_type == wmProtocols_ &&
        static_cast<x11::Atom>(event.xclient.data.l[0]) == wmDelete_) {
      if (auto *state = stateFor(event.xclient.window)) emit(state->root, "close");
      closeXWindow(event.xclient.window, true);
    }
    break;
  default:
    break;
  }
}

bool NativeBackend::injectInput(const std::string &kind, uint32_t windowId,
                                int x, int y, uint32_t arg1, int arg2) {
  if (!useWayland_ || !wayland_) return false;
  if (kind == "enter") {
    wayland_->injectPointerEnter(windowId, x, y);
    return true;
  }
  if (kind == "leave") {
    wayland_->injectPointerLeave(windowId);
    return true;
  }
  if (kind == "motion") {
    wayland_->injectPointerMotion(windowId, x, y);
    return true;
  }
  if (kind == "button") {
    wayland_->injectPointerButton(windowId, arg1, arg2 != 0);
    return true;
  }
  if (kind == "scroll") {
    wayland_->injectPointerScroll(windowId, arg2);
    return true;
  }
  if (kind == "keyfocus") {
    wayland_->injectKeyboardEnter(windowId);
    return true;
  }
  if (kind == "keyblur") {
    wayland_->injectKeyboardLeave(windowId);
    return true;
  }
  if (kind == "key") {
    wayland_->injectKey(windowId, arg1, arg2 != 0);
    return true;
  }
  return false;
}

bool NativeBackend::injectConfigure(uint32_t windowId, int width, int height) {
  if (!useWayland_ || !wayland_) return false;
  wayland_->injectConfigure(windowId, width, height);
  return true;
}

void NativeBackend::pumpEvents(int timeoutMs) {
  if (useWayland_) {
    wayland_->pumpEvents(timeoutMs);
    expireNotifications();
    if (idleCallback_) idleCallback_();
    return;
  }
  if (!display_) return;
  auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
  do {
    while (XPending(display_)) {
      XEvent event{};
      XNextEvent(display_, &event);
      handleEvent(event);
    }
    expireNotifications();
    if (idleCallback_) idleCallback_();
    if (timeoutMs <= 0 || Clock::now() >= deadline || XPending(display_)) break;
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - Clock::now()).count();
    pollfd fd{ConnectionNumber(display_), POLLIN, 0};
    poll(&fd, 1, static_cast<int>(std::max<int64_t>(1, remaining)));
  } while (Clock::now() < deadline);
  XFlush(display_);
}

int NativeBackend::runEventLoop() {
  if (!initialized_ && !initialize()) return 1;
  loopRunning_ = true;
  while (loopRunning_ && hasActiveWindows()) pumpEvents(20);
  loopRunning_ = false;
  return loopExitCode_;
}

void NativeBackend::quitEventLoop(int exitCode) {
  loopExitCode_ = exitCode;
  loopRunning_ = false;
}

void NativeBackend::setIdleCallback(std::function<void()> cb) {
  idleCallback_ = std::move(cb);
}

std::string NativeBackend::getValue(std::shared_ptr<ui::UIElement> element) {
  element = canonical(element);
  if (!element) return "";
  if (element->type == ui::ElementType::CHECKBOX)
    return boolProp(element, "checked") ? "true" : "false";
  if (element->type == ui::ElementType::SLIDER ||
      element->type == ui::ElementType::PROGRESS)
    return std::to_string(intProp(element, "value", 0));
  if (element->type == ui::ElementType::TOGGLE)
    return boolProp(element, "value") ? "true" : "false";
  return stringProp(element, "value", stringProp(element, "text"));
}

void NativeBackend::setValue(std::shared_ptr<ui::UIElement> element,
                             const std::string &value) {
  element = canonical(element);
  if (!element) return;
  if (element->type == ui::ElementType::CHECKBOX)
    element->set("checked", value == "true" || value == "1");
  else if (element->type == ui::ElementType::TOGGLE)
    element->set("value", value == "true" || value == "1");
  else if (element->type == ui::ElementType::SLIDER ||
           element->type == ui::ElementType::PROGRESS)
    element->set("value", static_cast<int64_t>(std::atoi(value.c_str())));
  else if (element->type == ui::ElementType::DROPDOWN) {
    auto options = splitOptions(stringProp(element, "options"));
    auto found = std::find(options.begin(), options.end(), value);
    if (found != options.end())
      element->set("selected", static_cast<int64_t>(found - options.begin()))
          .set("value", value);
  } else {
    element->set("value", value);
  }
  redraw(element);
}

void NativeBackend::applyStyle(std::shared_ptr<ui::UIElement> element,
                               const std::string &key,
                               const ui::PropValue &value) {
  element = canonical(element);
  if (!element) return;
  element->set(key, value);
  redraw(element);
}

void NativeBackend::expireNotifications() {
  auto now = Clock::now();
  std::vector<x11::Window> expired;
  for (const auto &[id, state] : windows_)
    if (state.expires != Clock::time_point{} && state.expires <= now)
      expired.push_back(id);
  for (auto id : expired) closeXWindow(id, true, false);
}

void NativeBackend::drawCanvas(TopLevel &state,
                               const std::shared_ptr<ui::UIElement> &element,
                               const Rect &rect) {
  setForeground(state, "#ffffff");
  fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
  std::string pen = element->canvasStrokeColor;
  std::string fill = element->canvasFillColor;
  int lineWidth = std::max(1, static_cast<int>(element->canvasStrokeWidth));
  int lastX = 0;
  int lastY = 0;
  auto paramString = [](const ui::CanvasCmd &command, const char *key,
                        const std::string &fallback = "") {
    auto found = command.params.find(key);
    if (found == command.params.end()) return fallback;
    if (auto *value = std::get_if<std::string>(&found->second)) return *value;
    return fallback;
  };
  XRectangle clip{static_cast<short>(rect.x), static_cast<short>(rect.y),
                  static_cast<unsigned short>(rect.w),
                  static_cast<unsigned short>(rect.h)};
  if (!useWayland_) XSetClipRectangles(display_, state.gc, 0, 0, &clip, 1, 0);
  for (const auto &command : element->canvasCommands) {
    const auto &type = command.type;
    if (type == ui::CanvasCmdType::SET_COLOR || type == ui::CanvasCmdType::SET_STROKE) {
      pen = paramString(command, "color", pen);
      continue;
    }
    if (type == ui::CanvasCmdType::SET_FILL) {
      fill = paramString(command, "color", fill);
      continue;
    }
    if (type == ui::CanvasCmdType::SET_LINE_WIDTH) {
      lineWidth = std::max(1, command.getParam("width", lineWidth));
      continue;
    }
    if (type == ui::CanvasCmdType::SET_FONT || type == "begin_stroke" ||
        type == "end_stroke") continue;
    if (!useWayland_) XSetLineAttributes(display_, state.gc, lineWidth, LineSolid, CapRound, JoinRound);
    if (type == ui::CanvasCmdType::CLEAR) {
      setForeground(state, "#ffffff");
      fillRectangle(state, rect.x, rect.y, rect.w, rect.h);
    } else if (type == ui::CanvasCmdType::LINE) {
      setForeground(state, pen);
      drawLine(state,
                rect.x + command.getParam("x1", 0), rect.y + command.getParam("y1", 0),
                rect.x + command.getParam("x2", 0), rect.y + command.getParam("y2", 0));
    } else if (type == ui::CanvasCmdType::RECT) {
      setForeground(state, pen);
      drawRectangle(state,
                     rect.x + command.getParam("x", 0), rect.y + command.getParam("y", 0),
                     command.getParam("w", 0), command.getParam("h", 0));
    } else if (type == ui::CanvasCmdType::FILL_RECT) {
      setForeground(state, fill == "transparent" ? pen : fill);
      fillRectangle(state,
                     rect.x + command.getParam("x", 0), rect.y + command.getParam("y", 0),
                     command.getParam("w", 0), command.getParam("h", 0));
    } else if (type == ui::CanvasCmdType::CIRCLE || type == ui::CanvasCmdType::FILL_CIRCLE) {
      int r = command.getParam("r", 0);
      int x = rect.x + command.getParam("cx", 0) - r;
      int y = rect.y + command.getParam("cy", 0) - r;
      setForeground(state, type == ui::CanvasCmdType::FILL_CIRCLE && fill != "transparent" ? fill : pen);
      if (type == ui::CanvasCmdType::FILL_CIRCLE)
        fillArc(state, x, y, 2 * r, 2 * r, 0, 360 * 64);
      else
        drawArc(state, x, y, 2 * r, 2 * r, 0, 360 * 64);
    } else if (type == ui::CanvasCmdType::ARC) {
      int r = command.getParam("r", 0);
      setForeground(state, pen);
      drawArc(state,
               rect.x + command.getParam("cx", 0) - r,
               rect.y + command.getParam("cy", 0) - r, 2 * r, 2 * r,
               command.getParam("start", 0) * 64, command.getParam("span", 0) * 64);
    } else if (type == ui::CanvasCmdType::TEXT) {
      drawText(state, {rect.x + command.getParam("x", 0),
                       rect.y + command.getParam("y", 0), rect.w, 20},
               paramString(command, "text"), pen);
    } else if (type == ui::CanvasCmdType::MOVE_TO) {
      lastX = command.getParam("x", 0);
      lastY = command.getParam("y", 0);
    } else if (type == ui::CanvasCmdType::LINE_TO) {
      int x = command.getParam("x", 0);
      int y = command.getParam("y", 0);
      setForeground(state, pen);
      drawLine(state, rect.x + lastX, rect.y + lastY,
                rect.x + x, rect.y + y);
      lastX = x;
      lastY = y;
    } else if (type == ui::CanvasCmdType::BEZIER) {
      int x0 = lastX, y0 = lastY;
      int x1 = command.getParam("x1", 0), y1 = command.getParam("y1", 0);
      int x2 = command.getParam("x2", 0), y2 = command.getParam("y2", 0);
      int x3 = command.getParam("x3", 0), y3 = command.getParam("y3", 0);
      setForeground(state, pen);
      for (int i = 1; i <= 24; ++i) {
        double t = i / 24.0;
        double u = 1.0 - t;
        int x = static_cast<int>(u*u*u*x0 + 3*u*u*t*x1 + 3*u*t*t*x2 + t*t*t*x3);
        int y = static_cast<int>(u*u*u*y0 + 3*u*u*t*y1 + 3*u*t*t*y2 + t*t*t*y3);
        drawLine(state, rect.x + x0, rect.y + y0,
                  rect.x + x, rect.y + y);
        x0 = x;
        y0 = y;
      }
      lastX = x3;
      lastY = y3;
    } else if (type == ui::CanvasCmdType::IMAGE) {
      drawImage(state, {rect.x + command.getParam("x", 0),
                        rect.y + command.getParam("y", 0),
                        command.getParam("w", 32), command.getParam("h", 32)},
                paramString(command, "path"));
    }
  }
  if (!useWayland_) XSetLineAttributes(display_, state.gc, 1, LineSolid, CapRound, JoinRound);
  if (!useWayland_) XSetClipMask(display_, state.gc, x11::XNone);
  setForeground(state, "#606060");
  drawRectangle(state, rect.x, rect.y, rect.w - 1, rect.h - 1);
}

void NativeBackend::canvasFlush(std::shared_ptr<ui::UIElement> canvas) {
  redraw(canvas);
}

void NativeBackend::canvasClear(std::shared_ptr<ui::UIElement> canvas) {
  canvas = canonical(canvas);
  if (!canvas) return;
  canvas->canvasClear();
  redraw(canvas);
}

void NativeBackend::canvasDrawLine(std::shared_ptr<ui::UIElement> canvas,
                                   int x1, int y1, int x2, int y2) {
  canvas = canonical(canvas);
  if (canvas) canvas->canvasLine(x1, y1, x2, y2);
}

void NativeBackend::canvasDrawRect(std::shared_ptr<ui::UIElement> canvas,
                                   int x, int y, int w, int h) {
  canvas = canonical(canvas);
  if (canvas) canvas->canvasRect(x, y, w, h);
}

void NativeBackend::canvasDrawCircle(std::shared_ptr<ui::UIElement> canvas,
                                     int cx, int cy, int r) {
  canvas = canonical(canvas);
  if (canvas) canvas->canvasCircle(cx, cy, r);
}

void NativeBackend::canvasSetPen(std::shared_ptr<ui::UIElement> canvas,
                                 int r, int g, int b, int width) {
  canvas = canonical(canvas);
  if (!canvas) return;
  canvas->canvasStrokeColor = rgbString(r, g, b);
  canvas->canvasStrokeWidth = std::max(1, width);
  canvas->canvasSetStroke(canvas->canvasStrokeColor);
  canvas->canvasSetLineWidth(canvas->canvasStrokeWidth);
}

void NativeBackend::canvasFill(std::shared_ptr<ui::UIElement> canvas,
                               int x, int y) {
  canvas = canonical(canvas);
  auto *state = stateFor(canvas);
  if (!canvas || !state) return;
  auto rect = state->rects[canvas->id];
  if (x < 0 || y < 0 || x >= rect.w || y >= rect.h) return;
  if (useWayland_) {
    auto &surface = *state->waylandSurface;
    unsigned long target = surface.pixels[
        static_cast<std::size_t>(rect.y + y) * surface.width + rect.x + x];
    unsigned long replacement = color(canvas->canvasFillColor == "transparent"
                                          ? canvas->canvasStrokeColor
                                          : canvas->canvasFillColor);
    if (target != replacement) {
      std::vector<std::pair<int, int>> pending{{x, y}};
      while (!pending.empty()) {
        auto [px, py] = pending.back();
        pending.pop_back();
        if (px < 0 || py < 0 || px >= rect.w || py >= rect.h) continue;
        auto &pixel = surface.pixels[
            static_cast<std::size_t>(rect.y + py) * surface.width + rect.x + px];
        if (pixel != target) continue;
        pixel = replacement;
        pending.push_back({px - 1, py});
        pending.push_back({px + 1, py});
        pending.push_back({px, py - 1});
        pending.push_back({px, py + 1});
      }
      wayland_->present(surface);
    }
    return;
  }
  XImage *image = XGetImage(display_, state->id, rect.x, rect.y, rect.w, rect.h,
                            AllPlanes, ZPixmap);
  if (!image) return;
  unsigned long target = XGetPixel(image, x, y);
  unsigned long replacement = color(canvas->canvasFillColor == "transparent"
                                        ? canvas->canvasStrokeColor
                                        : canvas->canvasFillColor);
  if (target != replacement) {
    std::vector<std::pair<int, int>> pending{{x, y}};
    while (!pending.empty()) {
      auto [px, py] = pending.back();
      pending.pop_back();
      if (px < 0 || py < 0 || px >= rect.w || py >= rect.h ||
          XGetPixel(image, px, py) != target) continue;
      XPutPixel(image, px, py, replacement);
      pending.push_back({px - 1, py});
      pending.push_back({px + 1, py});
      pending.push_back({px, py - 1});
      pending.push_back({px, py + 1});
    }
    XPutImage(display_, state->id, state->gc, image, 0, 0, rect.x, rect.y,
              rect.w, rect.h);
  }
  XDestroyImage(image);
  XFlush(display_);
}

void NativeBackend::canvasBeginStroke(std::shared_ptr<ui::UIElement> canvas) {
  canvas = canonical(canvas);
  if (canvas) canvas->canvasCommands.push_back({"begin_stroke", {}});
}

void NativeBackend::canvasEndStroke(std::shared_ptr<ui::UIElement> canvas) {
  canvas = canonical(canvas);
  if (!canvas) return;
  canvas->canvasCommands.push_back({"end_stroke", {}});
  redraw(canvas);
}

bool NativeBackend::canvasUndo(std::shared_ptr<ui::UIElement> canvas) {
  canvas = canonical(canvas);
  if (!canvas || canvas->canvasCommands.empty()) return false;
  canvas->canvasCommands.pop_back();
  redraw(canvas);
  return true;
}

std::string NativeBackend::textDialog(const std::string &title,
                                      const std::string &prompt,
                                      const std::string &defaultValue,
                                      bool *accepted, bool password) {
  auto dialog = modal(title);
  dialog->set("width", static_cast<int64_t>(440)).set("height", static_cast<int64_t>(190));
  auto message = text(prompt);
  auto entry = input(defaultValue);
  entry->set("value", defaultValue).set("password", password);
  auto rowElement = row();
  auto ok = btn("OK");
  auto cancel = btn("Cancel");
  dialog->add(message);
  dialog->add(entry);
  dialog->add(rowElement);
  rowElement->add(ok);
  rowElement->add(cancel);
  bool done = false;
  bool acceptedValue = false;
  dialog->on("close", [&done] { done = true; });
  ok->on("click", [&done, &acceptedValue] { done = true; acceptedValue = true; });
  cancel->on("click", [&done] { done = true; });
  show(dialog);
  while (!done && stateFor(dialog)) pumpEvents(20);
  std::string result = acceptedValue ? getValue(entry) : std::string();
  if (accepted) *accepted = acceptedValue;
  if (stateFor(dialog)) close(dialog);
  return result;
}

void NativeBackend::alert(const std::string &message) {
  auto dialog = modal("Alert");
  dialog->set("width", static_cast<int64_t>(400)).set("height", static_cast<int64_t>(150));
  auto content = text(message);
  auto ok = btn("OK");
  dialog->add(content);
  dialog->add(ok);
  bool done = false;
  dialog->on("close", [&done] { done = true; });
  ok->on("click", [&done] { done = true; });
  show(dialog);
  while (!done && stateFor(dialog)) pumpEvents(20);
  if (stateFor(dialog)) close(dialog);
}

bool NativeBackend::confirm(const std::string &message) {
  auto dialog = modal("Confirm");
  dialog->set("width", static_cast<int64_t>(420)).set("height", static_cast<int64_t>(170));
  auto content = text(message);
  auto buttons = row();
  auto yes = btn("Yes");
  auto no = btn("No");
  dialog->add(content);
  dialog->add(buttons);
  buttons->add(yes);
  buttons->add(no);
  bool done = false;
  bool answer = false;
  dialog->on("close", [&done] { done = true; });
  yes->on("click", [&done, &answer] { done = true; answer = true; });
  no->on("click", [&done] { done = true; });
  show(dialog);
  while (!done && stateFor(dialog)) pumpEvents(20);
  if (stateFor(dialog)) close(dialog);
  return answer;
}

std::string NativeBackend::filePicker(const std::string &title) {
  bool accepted = false;
  std::string result = textDialog(title, "File path", "", &accepted);
  return accepted ? result : std::string();
}

std::string NativeBackend::dirPicker(const std::string &title) {
  bool accepted = false;
  std::string result = textDialog(title, "Directory path", "", &accepted);
  return accepted ? result : std::string();
}

void NativeBackend::notify(const std::string &message, const std::string &type) {
  if (!initialized_ && !initialize()) return;
  auto toast = window(type.empty() ? "Notification" : type);
  toast->set("width", static_cast<int64_t>(360)).set("height", static_cast<int64_t>(90));
  toast->add(text(message));
  auto id = createTopLevel(toast, true, true);
  auto *state = stateFor(id);
  if (!state) return;
  state->expires = Clock::now() + std::chrono::seconds(4);
  show(toast);
}

void NativeBackend::trayIcon(const std::string &iconPath,
                             const std::string &tooltip) {
  trayIconPath_ = iconPath;
  trayTooltip_ = tooltip;
  if (!initialized_ && !initialize()) return;
  if (trayWindow_) closeXWindow(trayWindow_, true, false);
  auto icon = panel("right");
  icon->set("title", tooltip).set("width", static_cast<int64_t>(24))
      .set("height", static_cast<int64_t>(24));
  if (!iconPath.empty()) icon->add(image(iconPath));
  trayWindow_ = createTopLevel(icon, true, true);
}

void NativeBackend::trayMenu(std::shared_ptr<ui::UIElement> menuElement) {
  trayMenu_ = canonical(menuElement);
  if (trayMenuWindow_) {
    closeXWindow(trayMenuWindow_, true, false);
    trayMenuWindow_ = 0;
  }
}

void NativeBackend::toggleTrayMenu() {
  if (!trayMenu_) return;
  if (trayMenuWindow_) {
    hide(trayMenu_);
    closeXWindow(trayMenuWindow_, true, false);
    trayMenuWindow_ = 0;
    return;
  }
  trayMenuWindow_ = createTopLevel(trayMenu_, true, true);
  if (trayMenuWindow_) show(trayMenu_);
}

void NativeBackend::trayNotify(const std::string &title,
                               const std::string &message,
                               const std::string &iconType) {
  notify(title + ": " + message, iconType);
}

void NativeBackend::trayShow() {
  if (!trayWindow_) trayIcon(trayIconPath_, trayTooltip_);
  if (auto *state = stateFor(trayWindow_)) {
    if (useWayland_) wayland_->show(trayWindow_);
    else XMapRaised(display_, trayWindow_);
    state->visible = true;
    state->root->visible = true;
    redraw(trayWindow_);
  }
}

void NativeBackend::trayHide() {
  if (auto *state = stateFor(trayWindow_)) {
    if (useWayland_) wayland_->hide(trayWindow_);
    else XUnmapWindow(display_, trayWindow_);
    state->visible = false;
    state->root->visible = false;
  }
}

bool NativeBackend::trayIsVisible() const {
  auto *state = stateFor(trayWindow_);
  return state && state->visible;
}

std::string NativeBackend::colorPicker(const std::string &initialColor) {
  return textDialog("Color", "Color", initialColor);
}

std::string NativeBackend::fontPicker(const std::string &initialFont) {
  return textDialog("Font", "Font", initialFont);
}

std::string NativeBackend::inputText(const std::string &title,
                                     const std::string &labelText,
                                     const std::string &defaultValue) {
  return textDialog(title, labelText, defaultValue);
}

int64_t NativeBackend::inputInt(const std::string &title,
                                const std::string &labelText,
                                int defaultValue, int min, int max, int step) {
  std::string result = textDialog(title, labelText, std::to_string(defaultValue));
  if (result.empty()) return defaultValue;
  try {
    int64_t value = std::stoll(result);
    if (step > 0) value = min + std::llround(static_cast<double>(value - min) / step) * step;
    return std::clamp<int64_t>(value, min, max);
  } catch (const std::exception &) {
    return defaultValue;
  }
}

std::string NativeBackend::showMenu(const std::string &title,
                                    const std::vector<std::string> &options,
                                    bool multiSelect) {
  auto dialog = modal(title);
  dialog->set("width", static_cast<int64_t>(360))
      .set("height", static_cast<int64_t>(std::min<std::size_t>(480, 100 + 40 * options.size())));
  bool done = false;
  std::string result;
  std::vector<bool> selected(options.size(), false);
  dialog->on("close", [&done] { done = true; });
  for (std::size_t i = 0; i < options.size(); ++i) {
    auto item = multiSelect ? checkbox(options[i], false) : btn(options[i]);
    if (multiSelect) {
      item->on("change", [&selected, i] { selected[i] = !selected[i]; });
    } else {
      item->on("click", [&done, &result, option = options[i]] {
        result = option;
        done = true;
      });
    }
    dialog->add(item);
  }
  if (multiSelect) {
    auto ok = btn("OK");
    ok->on("click", [&done] { done = true; });
    dialog->add(ok);
  }
  show(dialog);
  while (!done && stateFor(dialog)) pumpEvents(20);
  if (stateFor(dialog)) close(dialog);
  if (multiSelect) {
    result.clear();
    for (std::size_t i = 0; i < options.size(); ++i) {
      if (!selected[i]) continue;
      if (!result.empty()) result += ',';
      result += options[i];
    }
  }
  return result;
}

std::string NativeBackend::showContextMenu(
    const std::vector<std::string> &options) {
  return showMenu("Menu", options, false);
}

std::string NativeBackend::showInputDialog(const std::string &title,
                                           const std::string &prompt,
                                           const std::string &defaultValue) {
  return textDialog(title, prompt, defaultValue);
}

std::string NativeBackend::showPasswordDialog(const std::string &title,
                                              const std::string &prompt) {
  return textDialog(title, prompt, "", nullptr, true);
}

double NativeBackend::showNumberDialog(const std::string &title,
                                       const std::string &prompt,
                                       double defaultValue, double min,
                                       double max, double step) {
  std::string result = textDialog(title, prompt, std::to_string(defaultValue));
  if (result.empty()) return defaultValue;
  try {
    double value = std::stod(result);
    if (step > 0) value = min + std::round((value - min) / step) * step;
    return std::clamp(value, min, max);
  } catch (const std::exception &) {
    return defaultValue;
  }
}

std::string NativeBackend::showFileDialog(const std::string &title,
                                          const std::string &startDir,
                                          const std::string &filter, bool save) {
  (void)filter;
  return textDialog(title, save ? "Save file path" : "File path", startDir);
}

std::string NativeBackend::showDirectoryDialog(const std::string &title,
                                               const std::string &startDir) {
  return textDialog(title, "Directory path", startDir);
}

std::string NativeBackend::showColorPicker(const std::string &title,
                                           const std::string &defaultColor) {
  return textDialog(title, "Color", defaultColor);
}

bool NativeBackend::showConfirmDialog(const std::string &title,
                                      const std::string &message) {
  (void)title;
  return confirm(message);
}

void NativeBackend::showNotification(const std::string &title,
                                     const std::string &message,
                                     const std::string &icon, int durationMs) {
  (void)icon;
  if (!initialized_ && !initialize()) return;
  auto toast = window(title);
  toast->set("width", static_cast<int64_t>(380)).set("height", static_cast<int64_t>(100));
  toast->add(text(message));
  auto id = createTopLevel(toast, true, true);
  if (auto *state = stateFor(id)) {
    state->expires = Clock::now() + std::chrono::milliseconds(std::max(1, durationMs));
    show(toast);
  }
}

bool NativeBackend::setOpacity(x11::Window id, double opacity) {
  opacity = std::clamp(opacity, 0.0, 1.0);
  if (useWayland_) {
    auto *state = stateFor(id);
    if (!state) return false;
    state->opacity = opacity;
    redraw(id);
    return true;
  }
  if (!display_ || !id) return false;
  unsigned long value = static_cast<unsigned long>(opacity * 0xffffffffUL);
  Atom property = XInternAtom(display_, "_NET_WM_WINDOW_OPACITY", x11::XFalse);
  XChangeProperty(display_, static_cast<Window>(id), property, XA_CARDINAL, 32,
                  PropModeReplace, reinterpret_cast<unsigned char *>(&value), 1);
  XFlush(display_);
  return true;
}

bool NativeBackend::setActiveWindowTransparency(double opacity) {
  x11::Window id = activeWindow_;
  if (!id && display_) {
    Atom active = XInternAtom(display_, "_NET_ACTIVE_WINDOW", x11::XFalse);
    Atom actualType = 0;
    int actualFormat = 0;
    unsigned long count = 0;
    unsigned long remaining = 0;
    unsigned char *data = nullptr;
    if (XGetWindowProperty(display_, DefaultRootWindow(display_), active, 0, 1,
                           x11::XFalse, XA_WINDOW, &actualType, &actualFormat,
                           &count, &remaining, &data) == x11::XSuccess && data) {
      if (count == 1) id = *reinterpret_cast<Window *>(data);
      XFree(data);
    }
  }
  return setOpacity(id, opacity);
}

bool NativeBackend::setWindowTransparencyById(uint64_t windowId, double opacity) {
  return setOpacity(static_cast<x11::Window>(windowId), opacity);
}

bool NativeBackend::setWindowTransparencyByTitle(const std::string &title,
                                                 double opacity) {
  for (const auto &[id, state] : windows_) {
    if (stringProp(state.root, "title") == title) return setOpacity(id, opacity);
  }
  return false;
}

} // namespace havel::host
