/*
 * UIService.hpp - Qt widget mapping service for Havel UI
 *
 * Maps UIElement tree to actual Qt widgets/windows.
 * Handles realization, event wiring, and lifecycle.
 * Only compiled when HAVE_QT_EXTENSION is defined (in-process Qt backend).
 */
#pragma once

#ifdef HAVE_QT_EXTENSION

#include "modules/ui/UIElement.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFileDialog>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPaintEvent>
#include <QProgressBar>
#include <QKeyEvent>
#include <QMetaEnum>
#include <QMouseEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QSystemTrayIcon>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include "UIBackend.hpp"
#include "extensions/gui/screenshot_manager/ScreenshotManager.hpp"

#include <functional>
#include <memory>
#include <unordered_map>

namespace havel::host {

/**
 * UIService - Maps UIElement structures to Qt widgets
 *
 * Design:
 * - Create UIElement tree from Havel script
 * - Realize elements -> create Qt widgets
 * - Wire events to Bytecode callbacks
 * - Manage window lifetime
 */
class UIService {
public:
  UIService();
  ~UIService();

  // Allocate the next non-zero element id for backend-side elements that are
  // not created through one of the service creation helpers.
  ui::ElementId allocateId() { return nextId_++; }

  // Element creation (builds UIElement tree, not Qt widgets yet)
  std::shared_ptr<ui::UIElement> window(const std::string &title);
  std::shared_ptr<ui::UIElement> panel(const std::string &side = "center");
  std::shared_ptr<ui::UIElement> modal(const std::string &title);

  // Display elements
  std::shared_ptr<ui::UIElement> text(const std::string &content);
  std::shared_ptr<ui::UIElement> label(const std::string &content);
  std::shared_ptr<ui::UIElement> image(const std::string &path);
  std::shared_ptr<ui::UIElement> icon(const std::string &name);
  std::shared_ptr<ui::UIElement> divider();
  std::shared_ptr<ui::UIElement> spacer(int size = 10);
  std::shared_ptr<ui::UIElement> progress(int value = 0, int max = 100);
  std::shared_ptr<ui::UIElement> spinner();

  // Input elements
  std::shared_ptr<ui::UIElement> btn(const std::string &label);
  std::shared_ptr<ui::UIElement> input(const std::string &placeholder = "");
  std::shared_ptr<ui::UIElement> textarea(const std::string &placeholder = "");
  std::shared_ptr<ui::UIElement> checkbox(const std::string &label, bool checked = false);
  std::shared_ptr<ui::UIElement> toggle(const std::string &label, bool value = false);
  std::shared_ptr<ui::UIElement> slider(int min = 0, int max = 100, int value = 0);
  std::shared_ptr<ui::UIElement> dropdown(const std::vector<std::string> &options = {});

  // Layout containers
  std::shared_ptr<ui::UIElement> row();
  std::shared_ptr<ui::UIElement> col();
  std::shared_ptr<ui::UIElement> grid(int cols = 2);
  std::shared_ptr<ui::UIElement> scroll();
  std::shared_ptr<ui::UIElement> canvas(int width = 800, int height = 600);

  // Menu elements
  std::shared_ptr<ui::UIElement> menu(const std::string &title);
  std::shared_ptr<ui::UIElement> menuItem(const std::string &label,
                                          const std::string &shortcut = "");
  std::shared_ptr<ui::UIElement> menuSeparator();

  // Realization - creates actual Qt widgets from UIElement tree
  void realize(std::shared_ptr<ui::UIElement> element);

  // Show/hide windows
  void show(std::shared_ptr<ui::UIElement> window);
  void hide(std::shared_ptr<ui::UIElement> window);
  void close(std::shared_ptr<ui::UIElement> window);

  // Dialogs
  void alert(const std::string &message);
  bool confirm(const std::string &message);
  std::string filePicker(const std::string &title = "Select file");
  std::string dirPicker(const std::string &title = "Select directory");
  void notify(const std::string &message, const std::string &type = "info");

  // Idle callback - called periodically during event loop
  void setIdleCallback(std::function<void()> cb) { idleCallback_ = std::move(cb); }

  // Event pumping (call this to process Qt events)
  void pumpEvents(int timeoutMs = 0);

  // Event loop management (routed through UI module)
  // runEventLoop() - runs the Qt event loop until quit() is called
  // returns the exit code passed to quit()
  int runEventLoop();

  // Latest pointer/key event sequence number for the window holding this
  // element, or 0 when it has no window. Lets a poller dispatch exactly once
  // per event without a value-returning callback ABI.
  int64_t pointerEventSeq(ui::ElementId elementId) const;

  // quitEventLoop(exitCode) - quits the event loop with given exit code
  void quitEventLoop(int exitCode = 0);

  // Application metadata
  void setApplicationMetadata(const UIBackend::ApplicationMetadata &meta);
  void resetPerRunState();

  // Check if any windows are still open
  bool hasActiveWindows() const;

  // Register callback for when all windows close
  void onAllWindowsClosed(std::function<void()> callback);

  // Get/set element value
  std::string getValue(std::shared_ptr<ui::UIElement> element);
  void setValue(std::shared_ptr<ui::UIElement> element, const std::string &value);

  // System Tray
  void trayIcon(const std::string &iconPath, const std::string &tooltip = "");
  void trayMenu(std::shared_ptr<ui::UIElement> menu);
  void trayNotify(const std::string &title, const std::string &message,
                  const std::string &iconType = "info");
  void trayShow();
  void trayHide();
  bool trayIsVisible() const;

  // Style helpers
  void applyStyle(std::shared_ptr<ui::UIElement> element, const std::string &key,
                  const ui::PropValue &value);

  // Canvas drawing
  void canvasFlush(std::shared_ptr<ui::UIElement> canvas);
  void canvasClear(std::shared_ptr<ui::UIElement> canvas);

  // Canvas drawing extras
  void canvasDrawLine(std::shared_ptr<ui::UIElement> canvasEl, int x1, int y1, int x2, int y2);
  void canvasDrawRect(std::shared_ptr<ui::UIElement> canvasEl, int x, int y, int w, int h);
  void canvasDrawCircle(std::shared_ptr<ui::UIElement> canvasEl, int cx, int cy, int r);
  void canvasSetPen(std::shared_ptr<ui::UIElement> canvasEl, int r, int g, int b, int width);
  void canvasFill(std::shared_ptr<ui::UIElement> canvasEl, int x, int y);
  void canvasBeginStroke(std::shared_ptr<ui::UIElement> canvasEl);
  void canvasEndStroke(std::shared_ptr<ui::UIElement> canvasEl);
  bool canvasUndo(std::shared_ptr<ui::UIElement> canvasEl);
  std::vector<int> canvasLassoSelect(std::shared_ptr<ui::UIElement> canvasEl, int x, int y);

  // Timer
  int64_t timerCreate(int intervalMs, bool singleShot, UIBackend::TimerCallback cb);
  void timerStart(int64_t timerId);
  void timerStop(int64_t timerId);
  bool timerIsActive(int64_t timerId) const;
  void timerSetInterval(int64_t timerId, int intervalMs);
  void timerSetSingleShot(int64_t timerId, bool singleShot);
  void timerDestroy(int64_t timerId);

  // Settings
  void *settingsCreate(const std::string &org, const std::string &app);
  void settingsDestroy(void *settings);
  void settingsSetValue(void *settings, const std::string &key, const std::string &value);
  std::string settingsValue(void *settings, const std::string &key,
                            const std::string &defaultValue);
  bool settingsContains(void *settings, const std::string &key);
  void settingsRemove(void *settings, const std::string &key);
  void settingsSync(void *settings);

  // Extra dialogs
  std::string colorPicker(const std::string &initialColor);
  std::string fontPicker(const std::string &initialFont);
  std::string inputText(const std::string &title, const std::string &label,
                        const std::string &defaultValue);
  int64_t inputInt(const std::string &title, const std::string &label, int defaultValue, int min,
                   int max, int step);

  // Screenshot Manager access
  ScreenshotManager *getScreenshotManager();

private:
  // Routes Qt mouse and key events to the UIElement tree that registered
  // them. A single instance is installed per top-level window, so a press or
  // a move fires exactly once per gesture no matter how many descendants
  // subscribed. Without this shared filter each subscribing element would
  // need its own filter and every handler would run more than once.
  //
  // The element tree is owned by the service and outlives every filter, so
  // the filter keeps a non-owning view of the root element. Owning it would
  // keep every subtree alive for as long as the window exists.
  //
  // Event data is also written into element props (__eventX/__eventY/...)
  // because the pure-Havel UI path has no C ABI to marshal closure
  // arguments; a polling reader on the Havel side drains those props.
  class PointerEventFilter : public QObject {
  public:
    PointerEventFilter(ui::UIElement *element, QObject *parent = nullptr)
        : QObject(parent), element_(element) {}

    void setElement(ui::UIElement *element) { element_ = element; }

    // Monotonic per-filter sequence, bumped once per delivered event. The
    // Havel poller compares it to the value it last saw, which is what makes
    // dispatch happen exactly once per event.
    ui::ElementId eventSeq() const { return eventSeq_; }

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
      if (!element_)
        return QObject::eventFilter(watched, event);

      switch (event->type()) {
      case QEvent::MouseMove:
        dispatchPointer(ui::EventType::MOUSEMOVE, watched, event);
        break;
      case QEvent::MouseButtonPress:
        dispatchPointer(ui::EventType::MOUSEDOWN, watched, event);
        break;
      case QEvent::MouseButtonRelease:
        dispatchPointer(ui::EventType::MOUSEUP, watched, event);
        break;
      case QEvent::KeyPress:
        dispatchKey(ui::EventType::KEYDOWN, watched, event);
        break;
      case QEvent::KeyRelease:
        dispatchKey(ui::EventType::KEYUP, watched, event);
        break;
      case QEvent::Resize:
        dispatchResize(ui::EventType::RESIZE, watched, event);
        break;
      default:
        break;
      }
      // Never consume: Qt's own widget handling must still run.
      return QObject::eventFilter(watched, event);
    }

  private:
    // Element-relative coordinates: global position minus the receiving
    // widget's origin, which is what a script needs to place a selection box.
    int relativeX(QWidget *receiver, const QPoint &global) const {
      return receiver ? global.x() - receiver->mapToGlobal(QPoint(0, 0)).x() : global.x();
    }

    int relativeY(QWidget *receiver, const QPoint &global) const {
      return receiver ? global.y() - receiver->mapToGlobal(QPoint(0, 0)).y() : global.y();
    }

    void dispatchPointer(const char *type, QObject *watched, QEvent *event) {
      auto *mouseEvent = static_cast<QMouseEvent *>(event);
      auto *receiver = qobject_cast<QWidget *>(watched);
      const QPoint global = mouseEvent->globalPosition().toPoint();
      walk(element_, type, relativeX(receiver, global), relativeY(receiver, global),
           static_cast<int>(mouseEvent->button()));
    }

    void dispatchKey(const char *type, QObject *watched, QEvent *event) {
      auto *keyEvent = static_cast<QKeyEvent *>(event);
      // Qt's key() is a Qt::Key enum; scripts need a name. Prefer the typed
      // text and fall back to the enum name.
      std::string key = keyEvent->text().toStdString();
      if (key.empty()) {
        QMetaEnum meta = QMetaEnum::fromType<Qt::Key>();
        const char *name = meta.valueToKey(static_cast<int>(keyEvent->key()));
        key = name ? std::string(name) : std::to_string(keyEvent->key());
      }
      lastKey_ = key;
      walk(element_, type, 0, 0, 0);
    }

    void dispatchResize(const char *type, QObject *watched, QEvent *event) {
      auto *receiver = qobject_cast<QWidget *>(watched);
      if (!receiver)
        return;
      walk(element_, type, receiver->width(), receiver->height(), 0);
    }

    void walk(ui::UIElement *element, const char *type, int x, int y, int button) {
      if (!element)
        return;
      element->set("__eventX", static_cast<int64_t>(x));
      element->set("__eventY", static_cast<int64_t>(y));
      element->set("__eventButton", static_cast<int64_t>(button));
      element->set("__eventType", std::string(type));
      element->set("__eventKey", lastKey_);
      element->set("__eventSeq", static_cast<int64_t>(++eventSeq_));

      auto it = element->events.find(type);
      if (it != element->events.end() &&
          std::holds_alternative<ui::UIEventCallbackWithXY>(it->second)) {
        auto callback = std::get<ui::UIEventCallbackWithXY>(it->second);
        if (callback)
          callback(x, y);
      }
      for (const auto &child : element->children) {
        walk(child.get(), type, x, y, button);
      }
    }

    ui::ElementId eventSeq_ = 0;
    ui::UIElement *element_ = nullptr;
    std::string lastKey_;
  };

  std::map<int64_t, QTimer *> timers_;
  int64_t nextTimerId_ = 1;
  // Qt widget creation for each element type
  QWidget *createWidget(ui::UIElement *element);
  QMainWindow *createWindow(ui::UIElement *element);
  QWidget *createPanel(ui::UIElement *element);
  QWidget *createButton(ui::UIElement *element);
  QWidget *createInput(ui::UIElement *element);
  QWidget *createTextEdit(ui::UIElement *element);
  QWidget *createCheckbox(ui::UIElement *element);
  QWidget *createSlider(ui::UIElement *element);
  QWidget *createDropdown(ui::UIElement *element);
  QWidget *createProgress(ui::UIElement *element);
  QWidget *createSpinner(ui::UIElement *element);
  QWidget *createLabel(ui::UIElement *element);
  QWidget *createImage(ui::UIElement *element);
  QWidget *createDivider(ui::UIElement *element);
  QWidget *createSpacer(ui::UIElement *element);

  // Layout containers
  QWidget *createRow(ui::UIElement *element);
  QWidget *createCol(ui::UIElement *element);
  QWidget *createGrid(ui::UIElement *element);
  QWidget *createScroll(ui::UIElement *element);
  QWidget *createCanvas(ui::UIElement *element);

  // Menu creation
  void buildMenu(QMenuBar *menuBar, ui::UIElement *menuElement);

  // Event wiring
  void wireEvents(ui::UIElement *element, QWidget *widget);
  void wireButtonEvents(QPushButton *btn, ui::UIElement *element);
  void wireInputEvents(QLineEdit *input, ui::UIElement *element);
  void wireTextEditEvents(QTextEdit *textEdit, ui::UIElement *element);
  void wireCheckboxEvents(QCheckBox *checkbox, ui::UIElement *element);
  void wireSliderEvents(QSlider *slider, ui::UIElement *element);
  void wireDropdownEvents(QComboBox *dropdown, ui::UIElement *element);
  void wireWindowEvents(QMainWindow *window, ui::UIElement *element);
  void wirePointerEvents(ui::UIElement *element, QWidget *widget);

  // Style application
  void applyStylesheet(QWidget *widget, ui::UIElement *element);

  // Element -> Widget mapping
  std::unordered_map<ui::ElementId, QWidget *> widgets_;
  std::unordered_map<ui::ElementId, QMainWindow *> windows_;

  // Next element ID
  ui::ElementId nextId_ = 1;

  // One shared event filter per top-level window, so a mouse or key event is
  // delivered once and walks the element subtree instead of multiplying
  // filters per subscribing element.
  std::unordered_map<QWidget *, PointerEventFilter *> pointerFilters_;

  // Callback for when all windows close
  std::function<void()> allWindowsClosedCallback_;

  // Count of open windows
  int openWindowCount_ = 0;

  // Idle callback
  std::function<void()> idleCallback_;

  // System Tray
  QSystemTrayIcon *trayIcon_ = nullptr;
  QMenu *trayMenu_ = nullptr;

  // Event loop management
  bool eventLoopRunning_ = false;
  int eventLoopExitCode_ = 0;

  // Screenshot Manager
  std::unique_ptr<ScreenshotManager> screenshotManager_;

  // Ensure QApplication exists
  void ensureApp();
  bool appOwned_ = false;
  UIBackend::ApplicationMetadata appMeta_;
  bool appMetaSet_ = false;
};

} // namespace havel::host

#endif // HAVE_QT_EXTENSION
