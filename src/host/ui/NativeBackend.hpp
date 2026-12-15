/*
 * NativeBackend.hpp - Toolkit-free Xlib UI backend
 *
 * Elements are retained in one tree and drawn into one X11 window per
 * top-level element. Child nativeHandle values identify that containing X11
 * window; child widgets are not separate server-side windows.
 */
#pragma once

#include "UIBackend.hpp"
#include "WaylandClient.hpp"
#include "x11.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace havel::host {

class NativeBackend final : public UIBackend {
public:
  NativeBackend();
  ~NativeBackend() override;

  Api getApi() const override { return Api::NATIVE; }
  std::string getApiName() const override { return "native"; }
  bool usingWayland() const { return useWayland_; }
  bool isAvailable() const override;
  bool initialize() override;
  void shutdown() override;

  std::shared_ptr<ui::UIElement> window(const std::string &title) override;
  std::shared_ptr<ui::UIElement> panel(const std::string &side) override;
  std::shared_ptr<ui::UIElement> modal(const std::string &title) override;
  std::shared_ptr<ui::UIElement> text(const std::string &content) override;
  std::shared_ptr<ui::UIElement> label(const std::string &content) override;
  std::shared_ptr<ui::UIElement> image(const std::string &path) override;
  std::shared_ptr<ui::UIElement> icon(const std::string &name) override;
  std::shared_ptr<ui::UIElement> divider() override;
  std::shared_ptr<ui::UIElement> spacer(int size) override;
  std::shared_ptr<ui::UIElement> progress(int value, int max) override;
  std::shared_ptr<ui::UIElement> spinner() override;
  std::shared_ptr<ui::UIElement> btn(const std::string &label) override;
  std::shared_ptr<ui::UIElement> input(const std::string &placeholder) override;
  std::shared_ptr<ui::UIElement> textarea(const std::string &placeholder) override;
  std::shared_ptr<ui::UIElement> checkbox(const std::string &label, bool checked) override;
  std::shared_ptr<ui::UIElement> toggle(const std::string &label, bool value) override;
  std::shared_ptr<ui::UIElement> slider(int min, int max, int value) override;
  std::shared_ptr<ui::UIElement> dropdown(const std::vector<std::string> &options) override;
  std::shared_ptr<ui::UIElement> row() override;
  std::shared_ptr<ui::UIElement> col() override;
  std::shared_ptr<ui::UIElement> grid(int cols) override;
  std::shared_ptr<ui::UIElement> table(int rows, int cols) override;
  std::shared_ptr<ui::UIElement> flex(const std::string &direction) override;
  std::shared_ptr<ui::UIElement> scroll() override;
  std::shared_ptr<ui::UIElement> canvas(int width, int height) override;
  std::shared_ptr<ui::UIElement> menu(const std::string &title) override;
  std::shared_ptr<ui::UIElement> menuItem(const std::string &label,
                                          const std::string &shortcut) override;
  std::shared_ptr<ui::UIElement> menuSeparator() override;

  void realize(std::shared_ptr<ui::UIElement> element) override;
  std::shared_ptr<ui::UIElement> resolve(ui::ElementId id) override;
  void addChild(std::shared_ptr<ui::UIElement> parent,
                std::shared_ptr<ui::UIElement> child) override;
  void show(std::shared_ptr<ui::UIElement> window) override;
  void hide(std::shared_ptr<ui::UIElement> window) override;
  void close(std::shared_ptr<ui::UIElement> window) override;

  void alert(const std::string &message) override;
  bool confirm(const std::string &message) override;
  std::string filePicker(const std::string &title) override;
  std::string dirPicker(const std::string &title) override;
  void notify(const std::string &message, const std::string &type) override;

  void pumpEvents(int timeoutMs) override;
  // Synthetic input for the Wayland transport. X11 is covered by injecting
  // protocol events with XSendEvent; Wayland has no equivalent because the
  // headless compositor binds no virtual-input global and exposes no seat
  // notify hook, so a harness needs an explicit entry point. These forward to
  // WaylandClient's dispatch cores, which are what the real protocol listeners
  // call, so injected input does not bypass the production path. On X11 they
  // are no-ops, which keeps a transport-neutral test from silently asserting
  // on nothing.
  bool injectInput(const std::string &kind, uint32_t windowId, int x, int y,
                   uint32_t arg1, int arg2);
  bool injectConfigure(uint32_t windowId, int width, int height);
  // True when the Wayland transport was selected. A test needs this to tell
  // "the injector no-opped" apart from "we are not on Wayland", otherwise a
  // transport-neutral test could silently assert on nothing.
  bool isWaylandTransport() const { return useWayland_; }
  int runEventLoop() override;
  void quitEventLoop(int exitCode = 0) override;
  void setIdleCallback(std::function<void()> cb) override;
  void setApplicationMetadata(const ApplicationMetadata &meta) override;
  void resetPerRunState() override;
  bool hasActiveWindows() const override;
  void onAllWindowsClosed(std::function<void()> callback) override;

  std::string getValue(std::shared_ptr<ui::UIElement> element) override;
  void setValue(std::shared_ptr<ui::UIElement> element,
                const std::string &value) override;
  void trayIcon(const std::string &iconPath, const std::string &tooltip) override;
  void trayMenu(std::shared_ptr<ui::UIElement> menu) override;
  void trayNotify(const std::string &title, const std::string &message,
                  const std::string &iconType) override;
  void trayShow() override;
  void trayHide() override;
  bool trayIsVisible() const override;
  void applyStyle(std::shared_ptr<ui::UIElement> element, const std::string &key,
                  const ui::PropValue &value) override;

  void canvasFlush(std::shared_ptr<ui::UIElement> canvas) override;
  void canvasClear(std::shared_ptr<ui::UIElement> canvas) override;
  void canvasDrawLine(std::shared_ptr<ui::UIElement> canvas, int x1, int y1,
                      int x2, int y2) override;
  void canvasDrawRect(std::shared_ptr<ui::UIElement> canvas, int x, int y,
                      int w, int h) override;
  void canvasDrawCircle(std::shared_ptr<ui::UIElement> canvas, int cx, int cy,
                        int r) override;
  void canvasSetPen(std::shared_ptr<ui::UIElement> canvas, int r, int g, int b,
                    int width) override;
  void canvasFill(std::shared_ptr<ui::UIElement> canvas, int x, int y) override;
  void canvasBeginStroke(std::shared_ptr<ui::UIElement> canvas) override;
  void canvasEndStroke(std::shared_ptr<ui::UIElement> canvas) override;
  bool canvasUndo(std::shared_ptr<ui::UIElement> canvas) override;

  std::string colorPicker(const std::string &initialColor) override;
  std::string fontPicker(const std::string &initialFont) override;
  std::string inputText(const std::string &title, const std::string &label,
                        const std::string &defaultValue) override;
  int64_t inputInt(const std::string &title, const std::string &label,
                   int defaultValue, int min, int max, int step) override;
  std::string showMenu(const std::string &title,
                       const std::vector<std::string> &options,
                       bool multiSelect = false) override;
  std::string showContextMenu(const std::vector<std::string> &options) override;
  std::string showInputDialog(const std::string &title, const std::string &prompt,
                              const std::string &defaultValue) override;
  std::string showPasswordDialog(const std::string &title,
                                 const std::string &prompt) override;
  double showNumberDialog(const std::string &title, const std::string &prompt,
                          double defaultValue, double min, double max,
                          double step) override;
  std::string showFileDialog(const std::string &title, const std::string &startDir,
                             const std::string &filter, bool save) override;
  std::string showDirectoryDialog(const std::string &title,
                                  const std::string &startDir) override;
  std::string showColorPicker(const std::string &title,
                              const std::string &defaultColor) override;
  bool showConfirmDialog(const std::string &title,
                         const std::string &message) override;
  void showNotification(const std::string &title, const std::string &message,
                        const std::string &icon, int durationMs) override;
  bool setActiveWindowTransparency(double opacity) override;
  bool setWindowTransparencyById(uint64_t windowId, double opacity) override;
  bool setWindowTransparencyByTitle(const std::string &title,
                                    double opacity) override;

  // Geometry of a laid-out element in window coordinates. Public because the
  // gtest fixture aims synthetic pointer events at these rects.
  struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool contains(int px, int py) const {
      return px >= x && py >= y && px < x + w && py < y + h;
    }
  };

  // Test-only: the laid-out rects of a window, so synthetic pointer events can
  // be aimed at a real element instead of guessed coordinates.
  std::vector<std::pair<ui::ElementId, Rect>>
  debugRects(const std::shared_ptr<ui::UIElement> &window) {
    std::vector<std::pair<ui::ElementId, Rect>> result;
    auto *state = stateFor(window);
    if (!state) return result;
    for (const auto &[id, rect] : state->rects) result.emplace_back(id, rect);
    return result;
  }

private:
  struct ImageData {
    int width = 0;
    int height = 0;
    std::vector<unsigned char> rgb;
  };

  struct TopLevel {
    std::shared_ptr<ui::UIElement> root;
    x11::Window id = 0;
    x11::GC gc = nullptr;
    std::shared_ptr<WaylandClient::Surface> waylandSurface;
    unsigned long foreground = 0;
    double opacity = 1.0;
    int width = 1;
    int height = 1;
    bool visible = false;
    bool utility = false;
    bool overrideRedirect = false;
    bool closing = false;
    ui::ElementId pressed = 0;
    ui::ElementId focused = 0;
    ui::ElementId openDropdown = 0;
    ui::ElementId hovered = 0;
    std::unordered_map<ui::ElementId, Rect> rects;
    std::unordered_map<ui::ElementId, std::size_t> cursors;
    std::vector<std::pair<Rect, std::size_t>> dropdownOptions;
    std::chrono::steady_clock::time_point expires{};
  };

  using Clock = std::chrono::steady_clock;

  std::shared_ptr<ui::UIElement> makeElement(const char *type);
  std::shared_ptr<ui::UIElement> canonical(std::shared_ptr<ui::UIElement> element);
  std::shared_ptr<ui::UIElement> rootFor(const std::shared_ptr<ui::UIElement> &element) const;
  TopLevel *stateFor(const std::shared_ptr<ui::UIElement> &element);
  TopLevel *stateFor(x11::Window id);
  const TopLevel *stateFor(x11::Window id) const;
  x11::Window createTopLevel(const std::shared_ptr<ui::UIElement> &root,
                             bool utility, bool overrideRedirect);
  void markRealized(const std::shared_ptr<ui::UIElement> &element,
                    x11::Window id, bool realized);
  void eraseTree(const std::shared_ptr<ui::UIElement> &element);
  void closeXWindow(x11::Window id, bool destroy, bool notify = true);
  void redraw(const std::shared_ptr<ui::UIElement> &element);
  void redraw(x11::Window id);
  void layout(TopLevel &state);
  void layoutElement(TopLevel &state, const std::shared_ptr<ui::UIElement> &element,
                     const Rect &rect);
  Rect preferred(const std::shared_ptr<ui::UIElement> &element) const;
  void drawElement(TopLevel &state, const std::shared_ptr<ui::UIElement> &element);
  void drawCanvas(TopLevel &state, const std::shared_ptr<ui::UIElement> &element,
                  const Rect &rect);
  void handleEvent(const x11::XEvent &event);
  void handleButton(x11::Window id, int x, int y, unsigned int button, bool press);
  void handleKey(x11::Window id, const x11::XKeyEvent &event);
  // Transport-neutral input entry points. Both X11 and Wayland funnel into
  // these so every event kind is emitted identically on either transport.
  void handleMotion(x11::Window id, int x, int y);
  void handleHover(x11::Window id, int x, int y);
  void handleScroll(x11::Window id, int x, int y, int direction);
  // Focus is a window-level transition on both transports, and the previous
  // window must be told it lost focus, not just the new window told it gained.
  void handleWindowFocus(x11::Window id);
  void handleWindowUnfocus(x11::Window id);
  // The pointer left the window outright: drop hover without a hit-test.
  void handlePointerLeave(x11::Window id);
  void handleInputKey(x11::Window id, uint32_t keysym,
                      const std::string &utf8, bool pressed);
  void initializeWaylandCallbacks();
  std::shared_ptr<ui::UIElement> hitTest(TopLevel &state, int x, int y) const;
  void activateElement(TopLevel &state, const std::shared_ptr<ui::UIElement> &element,
                       int x, int y, bool release);
  void updateSlider(TopLevel &state, const std::shared_ptr<ui::UIElement> &element,
                    int x);
  void focusElement(TopLevel &state, ui::ElementId id);
  void emit(const std::shared_ptr<ui::UIElement> &element, const char *name);
  void emit(const std::shared_ptr<ui::UIElement> &element, const char *name,
            const std::string &value);
  void emit(const std::shared_ptr<ui::UIElement> &element, const char *name,
            int x, int y);
  unsigned long color(const std::string &name);
  int textWidth(const std::string &value) const;
  void setForeground(TopLevel &state, const std::string &name);
  void fillRectangle(TopLevel &state, int x, int y, int w, int h);
  void drawRectangle(TopLevel &state, int x, int y, int w, int h);
  void drawLine(TopLevel &state, int x1, int y1, int x2, int y2);
  void drawArc(TopLevel &state, int x, int y, int w, int h, int start, int span);
  void fillArc(TopLevel &state, int x, int y, int w, int h, int start, int span);
  void drawPoint(TopLevel &state, int x, int y);
  void drawText(TopLevel &state, const Rect &rect, const std::string &value,
                const std::string &colorName, const std::string &align = "left",
                bool bold = false);
  void drawImage(TopLevel &state, const Rect &rect, const std::string &path);
  const ImageData *loadImage(const std::string &path);
  std::string textDialog(const std::string &title, const std::string &prompt,
                         const std::string &defaultValue, bool *accepted = nullptr,
                         bool password = false);
  void toggleTrayMenu();
  void expireNotifications();
  bool setOpacity(x11::Window id, double opacity);

  x11::Display *display_ = nullptr;
  std::unique_ptr<WaylandClient> wayland_;
  bool useWayland_ = false;
  void *ftLibrary_ = nullptr;
  void *ftFace_ = nullptr;
  XFontStruct *font_ = nullptr;
  x11::Atom wmDelete_ = 0;
  x11::Atom wmProtocols_ = 0;
  x11::Atom utf8String_ = 0;
  x11::Atom netWmName_ = 0;
  bool initialized_ = false;
  bool shuttingDown_ = false;
  bool loopRunning_ = false;
  int loopExitCode_ = 0;
  x11::Window activeWindow_ = 0;
  x11::Window trayWindow_ = 0;
  x11::Window trayMenuWindow_ = 0;
  std::string trayIconPath_;
  std::string trayTooltip_;
  std::shared_ptr<ui::UIElement> trayMenu_;
  ApplicationMetadata appMeta_;
  std::function<void()> idleCallback_;
  std::function<void()> allWindowsClosedCallback_;
  std::unordered_map<ui::ElementId, std::shared_ptr<ui::UIElement>> elements_;
  std::unordered_map<x11::Window, TopLevel> windows_;
  std::unordered_map<std::string, ImageData> images_;
};

} // namespace havel::host
