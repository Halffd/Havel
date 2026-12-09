/*
 * QtBackend.hpp - Qt implementation of UIBackend
 *
 * Wraps UIService to provide Qt UI functionality through
 * the unified UIBackend interface.
 */
#pragma once

#include "UIBackend.hpp"
#include <memory>
#include <unordered_map>

namespace havel::host {

// Forward declaration
class UIService;

/**
 * QtBackend - Qt implementation of UI backend
 *
 * Uses the existing UIService internally.
 */
class QtBackend : public UIBackend {
public:
  QtBackend();
  ~QtBackend() override;

  // Backend info
  Api getApi() const override { return Api::QT; }
  std::string getApiName() const override { return "qt"; }
  bool isAvailable() const override;

  // Initialization
  bool initialize() override;
  void shutdown() override;

  // Element creation
  std::shared_ptr<ui::UIElement> window(const std::string &title) override;
  std::shared_ptr<ui::UIElement> panel(const std::string &side) override;
  std::shared_ptr<ui::UIElement> modal(const std::string &title) override;

  // Display elements
  std::shared_ptr<ui::UIElement> text(const std::string &content) override;
  std::shared_ptr<ui::UIElement> label(const std::string &content) override;
  std::shared_ptr<ui::UIElement> image(const std::string &path) override;
  std::shared_ptr<ui::UIElement> icon(const std::string &name) override;
  std::shared_ptr<ui::UIElement> divider() override;
  std::shared_ptr<ui::UIElement> spacer(int size) override;
  std::shared_ptr<ui::UIElement> progress(int value, int max) override;
  std::shared_ptr<ui::UIElement> spinner() override;

  // Input elements
  std::shared_ptr<ui::UIElement> btn(const std::string &label) override;
  std::shared_ptr<ui::UIElement> input(const std::string &placeholder) override;
  std::shared_ptr<ui::UIElement> textarea(const std::string &placeholder) override;
  std::shared_ptr<ui::UIElement> checkbox(const std::string &label, bool checked) override;
  std::shared_ptr<ui::UIElement> toggle(const std::string &label, bool value) override;
  std::shared_ptr<ui::UIElement> slider(int min, int max, int value) override;
  std::shared_ptr<ui::UIElement> dropdown(const std::vector<std::string> &options) override;

  // Layout containers
  std::shared_ptr<ui::UIElement> row() override;
  std::shared_ptr<ui::UIElement> col() override;
  std::shared_ptr<ui::UIElement> grid(int cols) override;
  std::shared_ptr<ui::UIElement> table(int rows, int cols) override;
  std::shared_ptr<ui::UIElement> flex(const std::string &direction) override;
  std::shared_ptr<ui::UIElement> scroll() override;
  std::shared_ptr<ui::UIElement> canvas(int width, int height) override;

  // Menu elements
  std::shared_ptr<ui::UIElement> menu(const std::string &title) override;
  std::shared_ptr<ui::UIElement> menuItem(const std::string &label,
                                          const std::string &shortcut) override;
  std::shared_ptr<ui::UIElement> menuSeparator() override;

  // Realization
  void realize(std::shared_ptr<ui::UIElement> element) override;

  // Show/hide
  void show(std::shared_ptr<ui::UIElement> window) override;
  void hide(std::shared_ptr<ui::UIElement> window) override;
  void close(std::shared_ptr<ui::UIElement> window) override;

  // Dialogs
  void alert(const std::string &message) override;
  bool confirm(const std::string &message) override;
  std::string filePicker(const std::string &title) override;
  std::string dirPicker(const std::string &title) override;
  void notify(const std::string &message, const std::string &type) override;

  // Event pumping
  void pumpEvents(int timeoutMs) override;

  // Event loop management (routed through UI module)
  int runEventLoop() override;
  int64_t pointerEventSeq(ui::ElementId elementId) override;
  void quitEventLoop(int exitCode = 0) override;

  void setApplicationMetadata(const ApplicationMetadata &meta) override;
  void resetPerRunState() override;
  void setIdleCallback(std::function<void()> cb) override;

  // Window state
  bool hasActiveWindows() const override;
  void onAllWindowsClosed(std::function<void()> callback) override;

  // Element value
  std::string getValue(std::shared_ptr<ui::UIElement> element) override;
  void setValue(std::shared_ptr<ui::UIElement> element, const std::string &value) override;

  // System Tray
  void trayIcon(const std::string &iconPath, const std::string &tooltip) override;
  void trayMenu(std::shared_ptr<ui::UIElement> menu) override;
  void trayNotify(const std::string &title, const std::string &message,
                  const std::string &iconType) override;
  void trayShow() override;
  void trayHide() override;
  bool trayIsVisible() const override;

  // Styling
  void applyStyle(std::shared_ptr<ui::UIElement> element, const std::string &key,
                  const ui::PropValue &value) override;

  // Canvas drawing
  void canvasFlush(std::shared_ptr<ui::UIElement> canvas) override;
  void canvasClear(std::shared_ptr<ui::UIElement> canvas) override;

  // Canvas drawing extras
  void canvasDrawLine(std::shared_ptr<ui::UIElement> canvasEl, int x1, int y1, int x2,
                      int y2) override;
  void canvasDrawRect(std::shared_ptr<ui::UIElement> canvasEl, int x, int y, int w, int h) override;
  void canvasDrawCircle(std::shared_ptr<ui::UIElement> canvasEl, int cx, int cy, int r) override;
  void canvasSetPen(std::shared_ptr<ui::UIElement> canvasEl, int r, int g, int b,
                    int width) override;
  void canvasFill(std::shared_ptr<ui::UIElement> canvasEl, int x, int y) override;
  void canvasBeginStroke(std::shared_ptr<ui::UIElement> canvasEl) override;
  void canvasEndStroke(std::shared_ptr<ui::UIElement> canvasEl) override;
  bool canvasUndo(std::shared_ptr<ui::UIElement> canvasEl) override;
  std::vector<int> canvasLassoSelect(std::shared_ptr<ui::UIElement> canvasEl, int x,
                                     int y) override;

  // Timer
  int64_t timerCreate(int intervalMs, bool singleShot, TimerCallback cb) override;
  void timerStart(int64_t timerId) override;
  void timerStop(int64_t timerId) override;
  bool timerIsActive(int64_t timerId) const override;
  void timerSetInterval(int64_t timerId, int intervalMs) override;
  void timerSetSingleShot(int64_t timerId, bool singleShot) override;
  void timerDestroy(int64_t timerId) override;

  // Settings
  void *settingsCreate(const std::string &org, const std::string &app) override;
  void settingsDestroy(void *settings) override;
  void settingsSetValue(void *settings, const std::string &key, const std::string &value) override;
  std::string settingsValue(void *settings, const std::string &key,
                            const std::string &defaultValue) override;
  bool settingsContains(void *settings, const std::string &key) override;
  void settingsRemove(void *settings, const std::string &key) override;
  void settingsSync(void *settings) override;

  // Extra dialogs
  std::string colorPicker(const std::string &initialColor) override;
  std::string fontPicker(const std::string &initialFont) override;
  std::string inputText(const std::string &title, const std::string &label,
                        const std::string &defaultValue) override;
  int64_t inputInt(const std::string &title, const std::string &label, int defaultValue, int min,
                   int max, int step) override;

  // High-level dialogs
  std::string showMenu(const std::string &title, const std::vector<std::string> &options,
                       bool multiSelect = false) override;
  std::string showContextMenu(const std::vector<std::string> &options) override;
  std::string showInputDialog(const std::string &title, const std::string &prompt,
                              const std::string &defaultValue) override;
  std::string showPasswordDialog(const std::string &title, const std::string &prompt) override;
  double showNumberDialog(const std::string &title, const std::string &prompt, double defaultValue,
                          double min, double max, double step) override;
  std::string showFileDialog(const std::string &title, const std::string &startDir,
                             const std::string &filter, bool save) override;
  std::string showDirectoryDialog(const std::string &title, const std::string &startDir) override;
  std::string showColorPicker(const std::string &title, const std::string &defaultColor) override;
  bool showConfirmDialog(const std::string &title, const std::string &message) override;
  void showNotification(const std::string &title, const std::string &message,
                        const std::string &icon, int durationMs) override;

  // Window transparency
  bool setActiveWindowTransparency(double opacity) override;
  bool setWindowTransparencyById(uint64_t windowId, double opacity) override;
  bool setWindowTransparencyByTitle(const std::string &title, double opacity) override;

  // Screenshot Manager
  void *getScreenshotManager() override;

  // Lazy AltTab backend initialization
  void ensureAltTabBackend();

  // Element resolution. The ffi shim only carries element ids, so the
  // backend must keep the authoritative element objects it hands out.
  std::shared_ptr<ui::UIElement> resolve(ui::ElementId id) override;

private:
  std::shared_ptr<ui::UIElement> remember(std::shared_ptr<ui::UIElement> element);

  std::unique_ptr<UIService> service_;
  std::unordered_map<ui::ElementId, std::shared_ptr<ui::UIElement>> elements_;
};

} // namespace havel::host
