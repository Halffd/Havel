/*
 * UIService.cpp - Qt widget mapping implementation
 * Only compiled when HAVE_QT_EXTENSION is defined (in-process Qt backend).
 */
#ifdef HAVE_QT_EXTENSION

#include "UIService.hpp"

#include "utils/HeadlessRuntime.hpp"

#include <QColorDialog>
#include <QEvent>
#include <QMetaEnum>
#include <QFontDialog>
#include <QInputDialog>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QSettings>
#include <QGuiApplication>
#include <QMenu>
#include <QPainterPath>
#include <QScreen>
#include <QStyle>
#include <QStyleFactory>
#include <QSystemTrayIcon>

namespace havel::host {

namespace {
// Widgets created while the top-level window is still hidden keep their
// explicitly hidden state. A parent show does not necessarily clear it for
// children attached through layouts, so walk the tree and show it explicitly.
void showWidgetTree(QWidget *widget) {
  if (!widget)
    return;
  widget->show();
  for (QObject *child : widget->children()) {
    if (auto *childWidget = qobject_cast<QWidget *>(child)) {
      showWidgetTree(childWidget);
    }
  }
}
} // namespace

UIService::UIService() = default;

UIService::~UIService() {
  // Clean up windows. Use deleteLater() so the QWidget is destroyed on the
  // Qt event loop thread after any pending posted events for it drain -
  // direct delete races QDBusConnection/QXcbEventQueue threads that may
  // still hold a reference to the object's internal state.
  for (auto &[id, window] : windows_) {
    if (window) {
      window->close();
      window->deleteLater();
    }
  }
  windows_.clear();
  widgets_.clear();
}

void UIService::setApplicationMetadata(const UIBackend::ApplicationMetadata &meta) {
  appMeta_ = meta;
  appMetaSet_ = true;

  if (QApplication::instance()) {
    QApplication::setApplicationName(QString::fromStdString(meta.applicationName));
    QApplication::setOrganizationName(QString::fromStdString(meta.organizationName));
    if (!meta.applicationVersion.empty()) {
      QApplication::setApplicationVersion(QString::fromStdString(meta.applicationVersion));
    }
    QApplication::setQuitOnLastWindowClosed(meta.quitOnLastWindowClosed);
  }
}

void UIService::resetPerRunState() {
  for (auto &[id, window] : windows_) {
    if (window) {
      window->close();
      window->deleteLater();
    }
  }
  windows_.clear();
  widgets_.clear();
  openWindowCount_ = 0;
  allWindowsClosedCallback_ = nullptr;
  eventLoopRunning_ = false;
  eventLoopExitCode_ = 0;
}

void UIService::ensureApp() {
  // Qt aborts the process from the QApplication constructor when no display
  // server is reachable; sandboxed runs (hvtest/ctest) never construct one.
  if (havel::qtRuntimeUnavailable())
    return;
  if (!QApplication::instance()) {
    if (appMetaSet_ && appMeta_.argc && appMeta_.argv) {
      new QApplication(*appMeta_.argc, appMeta_.argv);
    } else {
      static int argc = 1;
      static char *argv[] = {const_cast<char *>("havel"), nullptr};
      new QApplication(argc, argv);
    }
    appOwned_ = true;

    if (appMetaSet_) {
      QApplication::setApplicationName(QString::fromStdString(appMeta_.applicationName));
      QApplication::setOrganizationName(QString::fromStdString(appMeta_.organizationName));
      if (!appMeta_.applicationVersion.empty()) {
        QApplication::setApplicationVersion(QString::fromStdString(appMeta_.applicationVersion));
      }
      QApplication::setQuitOnLastWindowClosed(appMeta_.quitOnLastWindowClosed);
    }
  }
}

// Element creation - these just create the UIElement tree
std::shared_ptr<ui::UIElement> UIService::window(const std::string &title) {
  ensureApp();
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::WINDOW);
  elem->id = nextId_++;
  elem->set("title", title);
  elem->set("width", static_cast<int64_t>(800));
  elem->set("height", static_cast<int64_t>(600));
  elem->set("resizable", true);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::panel(const std::string &side) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::PANEL);
  elem->id = nextId_++;
  elem->set("side", side);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::modal(const std::string &title) {
  ensureApp();
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::MODAL);
  elem->id = nextId_++;
  elem->set("title", title);
  elem->set("width", static_cast<int64_t>(400));
  elem->set("height", static_cast<int64_t>(300));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::text(const std::string &content) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::TEXT);
  elem->id = nextId_++;
  elem->set("text", content);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::label(const std::string &content) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::LABEL);
  elem->id = nextId_++;
  elem->set("text", content);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::image(const std::string &path) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::IMAGE);
  elem->id = nextId_++;
  elem->set("path", path);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::icon(const std::string &name) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::ICON);
  elem->id = nextId_++;
  elem->set("name", name);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::divider() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::DIVIDER);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::spacer(int size) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::SPACER);
  elem->id = nextId_++;
  elem->set("size", static_cast<int64_t>(size));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::progress(int value, int max) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::PROGRESS);
  elem->id = nextId_++;
  elem->set("value", static_cast<int64_t>(value));
  elem->set("max", static_cast<int64_t>(max));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::spinner() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::SPINNER);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::btn(const std::string &label) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::BUTTON);
  elem->id = nextId_++;
  elem->set("text", label);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::input(const std::string &placeholder) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::INPUT);
  elem->id = nextId_++;
  elem->set("placeholder", placeholder);
  elem->set("value", std::string(""));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::textarea(const std::string &placeholder) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::TEXTAREA);
  elem->id = nextId_++;
  elem->set("placeholder", placeholder);
  elem->set("value", std::string(""));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::checkbox(const std::string &label, bool checked) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::CHECKBOX);
  elem->id = nextId_++;
  elem->set("label", label);
  elem->set("checked", checked);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::toggle(const std::string &label, bool value) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::TOGGLE);
  elem->id = nextId_++;
  elem->set("label", label);
  elem->set("value", value);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::slider(int min, int max, int value) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::SLIDER);
  elem->id = nextId_++;
  elem->set("min", static_cast<int64_t>(min));
  elem->set("max", static_cast<int64_t>(max));
  elem->set("value", static_cast<int64_t>(value));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::dropdown(const std::vector<std::string> &options) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::DROPDOWN);
  elem->id = nextId_++;
  // Store options as comma-separated or in a custom prop
  std::string opts;
  for (size_t i = 0; i < options.size(); ++i) {
    if (i > 0)
      opts += "|";
    opts += options[i];
  }
  elem->set("options", opts);
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::row() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::ROW);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::col() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::COL);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::grid(int cols) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::GRID);
  elem->id = nextId_++;
  elem->set("cols", static_cast<int64_t>(cols));
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::scroll() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::SCROLL);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::canvas(int width, int height) {
  ensureApp();
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::CANVAS);
  elem->id = nextId_++;
  elem->set("width", static_cast<int64_t>(width));
  elem->set("height", static_cast<int64_t>(height));
  elem->set("background", std::string("white"));
  return elem;
}

// Realization - creates actual Qt widgets
void UIService::realize(std::shared_ptr<ui::UIElement> element) {
  if (!element || element->realized)
    return;

  element->realized = true;

  QWidget *widget = createWidget(element.get());
  if (!widget)
    return;

  widgets_[element->id] = widget;

  // Wire events
  wireEvents(element.get(), widget);

  // QMainWindow owns its layout on the central widget. Adding children to the
  // main window itself emits "QMainWindowLayout::addItem: Please use the public
  // QMainWindow API" and leaves the central area empty, so route window children
  // through the central widget's layout.
  QWidget *layoutHost = widget;
  if (auto *mainWindow = qobject_cast<QMainWindow *>(widget)) {
    layoutHost = mainWindow->centralWidget();
  }

  // Recursively realize children
  for (auto &child : element->children) {
    realize(child);

    // Add child widget to parent layout
    if (auto *childWidget = widgets_[child->id]) {
      if (layoutHost) {
        if (auto *layout = layoutHost->layout()) {
          layout->addWidget(childWidget);
        }
      }
    }
  }
}

QWidget *UIService::createWidget(ui::UIElement *element) {
  const std::string &type = element->type;

  if (type == ui::ElementType::WINDOW) {
    return createWindow(element);
  } else if (type == ui::ElementType::PANEL) {
    return createPanel(element);
  } else if (type == ui::ElementType::BUTTON) {
    return createButton(element);
  } else if (type == ui::ElementType::INPUT) {
    return createInput(element);
  } else if (type == ui::ElementType::TEXTAREA) {
    return createTextEdit(element);
  } else if (type == ui::ElementType::CHECKBOX) {
    return createCheckbox(element);
  } else if (type == ui::ElementType::SLIDER) {
    return createSlider(element);
  } else if (type == ui::ElementType::DROPDOWN) {
    return createDropdown(element);
  } else if (type == ui::ElementType::PROGRESS) {
    return createProgress(element);
  } else if (type == ui::ElementType::SPINNER) {
    return createSpinner(element);
  } else if (type == ui::ElementType::TEXT || type == ui::ElementType::LABEL) {
    return createLabel(element);
  } else if (type == ui::ElementType::IMAGE) {
    return createImage(element);
  } else if (type == ui::ElementType::DIVIDER) {
    return createDivider(element);
  } else if (type == ui::ElementType::SPACER) {
    return createSpacer(element);
  } else if (type == ui::ElementType::ROW) {
    return createRow(element);
  } else if (type == ui::ElementType::COL) {
    return createCol(element);
  } else if (type == ui::ElementType::GRID) {
    return createGrid(element);
  } else if (type == ui::ElementType::SCROLL) {
    return createScroll(element);
  } else if (type == ui::ElementType::CANVAS) {
    return createCanvas(element);
  }

  return nullptr;
}

QMainWindow *UIService::createWindow(ui::UIElement *element) {
  auto *window = new QMainWindow();

  std::string title = element->getProp("title", std::string("Window"));
  int width = element->getProp("width", 800);
  int height = element->getProp("height", 600);
  bool resizable = element->getProp("resizable", true);

  window->setWindowTitle(QString::fromStdString(title));
  window->resize(width, height);

  // Honor explicit position properties. element.set("x"/"y") was stored but
  // never read here, so setPos before show silently left the window at
  // Qt's default position.
  if (element->props.find("x") != element->props.end() &&
      element->props.find("y") != element->props.end()) {
    const int x = element->getProp("x", 0);
    const int y = element->getProp("y", 0);
    window->move(x, y);
  }

  if (!resizable) {
    window->setFixedSize(width, height);
  }

  // Create central widget with layout
  auto *central = new QWidget();
  window->setCentralWidget(central);

  // Default to vertical layout for windows
  new QVBoxLayout(central);

  // Store in windows map
  windows_[element->id] = window;
  openWindowCount_++;

  return window;
}

QWidget *UIService::createPanel(ui::UIElement *element) {
  auto *panel = new QWidget();

  std::string side = element->getProp("side", std::string("center"));
  int width = element->getProp("width", 200);
  int height = element->getProp("height", 0);

  if (width > 0) {
    panel->setMinimumWidth(width);
    panel->setMaximumWidth(width);
  }
  if (height > 0) {
    panel->setMinimumHeight(height);
    panel->setMaximumHeight(height);
  }

  // Default layout based on side
  if (side == "left" || side == "right") {
    new QVBoxLayout(panel);
  } else {
    new QHBoxLayout(panel);
  }

  applyStylesheet(panel, element);
  return panel;
}

QWidget *UIService::createButton(ui::UIElement *element) {
  std::string text = element->getProp("text", std::string("Button"));
  auto *btn = new QPushButton(QString::fromStdString(text));
  applyStylesheet(btn, element);
  return btn;
}

QWidget *UIService::createInput(ui::UIElement *element) {
  std::string placeholder = element->getProp("placeholder", std::string(""));
  std::string value = element->getProp("value", std::string(""));

  auto *input = new QLineEdit();
  input->setPlaceholderText(QString::fromStdString(placeholder));
  input->setText(QString::fromStdString(value));

  applyStylesheet(input, element);
  return input;
}

QWidget *UIService::createTextEdit(ui::UIElement *element) {
  std::string placeholder = element->getProp("placeholder", std::string(""));

  auto *textEdit = new QTextEdit();
  textEdit->setPlaceholderText(QString::fromStdString(placeholder));

  applyStylesheet(textEdit, element);
  return textEdit;
}

QWidget *UIService::createCheckbox(ui::UIElement *element) {
  std::string label = element->getProp("label", std::string(""));
  bool checked = element->getProp("checked", false);

  auto *checkbox = new QCheckBox(QString::fromStdString(label));
  checkbox->setChecked(checked);

  applyStylesheet(checkbox, element);
  return checkbox;
}

QWidget *UIService::createSlider(ui::UIElement *element) {
  int min = element->getProp("min", 0);
  int max = element->getProp("max", 100);
  int value = element->getProp("value", 0);

  auto *slider = new QSlider(Qt::Horizontal);
  slider->setMinimum(min);
  slider->setMaximum(max);
  slider->setValue(value);

  applyStylesheet(slider, element);
  return slider;
}

QWidget *UIService::createDropdown(ui::UIElement *element) {
  std::string options = element->getProp("options", std::string(""));

  auto *dropdown = new QComboBox();

  // Parse options (pipe-separated)
  QString opts = QString::fromStdString(options);
  QStringList list = opts.split("|");
  for (const auto &item : list) {
    if (!item.isEmpty()) {
      dropdown->addItem(item);
    }
  }

  applyStylesheet(dropdown, element);
  return dropdown;
}

QWidget *UIService::createProgress(ui::UIElement *element) {
  int value = element->getProp("value", 0);
  int max = element->getProp("max", 100);

  auto *progress = new QProgressBar();
  progress->setMinimum(0);
  progress->setMaximum(max);
  progress->setValue(value);

  applyStylesheet(progress, element);
  return progress;
}

QWidget *UIService::createSpinner(ui::UIElement *element) {
  (void)element;
  // Qt doesn't have a native spinner, use progress bar with indeterminate mode
  auto *spinner = new QProgressBar();
  spinner->setRange(0, 0); // Indeterminate

  applyStylesheet(spinner, element);
  return spinner;
}

QWidget *UIService::createLabel(ui::UIElement *element) {
  std::string text = element->getProp("text", std::string(""));
  bool bold = element->getProp("bold", false);
  std::string align = element->getProp("align", std::string("left"));

  auto *label = new QLabel(QString::fromStdString(text));

  if (bold) {
    QFont font = label->font();
    font.setBold(true);
    label->setFont(font);
  }

  if (align == "center") {
    label->setAlignment(Qt::AlignCenter);
  } else if (align == "right") {
    label->setAlignment(Qt::AlignRight);
  }

  applyStylesheet(label, element);
  return label;
}

QWidget *UIService::createImage(ui::UIElement *element) {
  std::string path = element->getProp("path", std::string(""));

  auto *label = new QLabel();
  label->setPixmap(QPixmap(QString::fromStdString(path)));
  label->setScaledContents(true);

  applyStylesheet(label, element);
  return label;
}

QWidget *UIService::createDivider(ui::UIElement *element) {
  (void)element;
  auto *line = new QFrame();
  line->setFrameShape(QFrame::HLine);
  line->setFrameShadow(QFrame::Sunken);
  return line;
}

QWidget *UIService::createSpacer(ui::UIElement *element) {
  int size = element->getProp("size", 10);
  auto *spacer = new QSpacerItem(size, size, QSizePolicy::Expanding, QSizePolicy::Expanding);
  // Note: QSpacerItem isn't a QWidget, so we wrap it
  auto *widget = new QWidget();
  widget->setFixedSize(size, size);
  return widget;
}

QWidget *UIService::createRow(ui::UIElement *element) {
  auto *widget = new QWidget();
  auto *layout = new QHBoxLayout(widget);
  layout->setSpacing(5);
  layout->setContentsMargins(5, 5, 5, 5);
  applyStylesheet(widget, element);
  return widget;
}

QWidget *UIService::createCol(ui::UIElement *element) {
  auto *widget = new QWidget();
  auto *layout = new QVBoxLayout(widget);
  layout->setSpacing(5);
  layout->setContentsMargins(5, 5, 5, 5);
  applyStylesheet(widget, element);
  return widget;
}

QWidget *UIService::createGrid(ui::UIElement *element) {
  int cols = element->getProp("cols", 2);

  auto *widget = new QWidget();
  auto *layout = new QGridLayout(widget);
  layout->setSpacing(5);
  layout->setContentsMargins(5, 5, 5, 5);

  // Store column count for child placement
  element->set("__cols", static_cast<int64_t>(cols));

  applyStylesheet(widget, element);
  return widget;
}

QWidget *UIService::createScroll(ui::UIElement *element) {
  (void)element;
  auto *scroll = new QScrollArea();
  scroll->setWidgetResizable(true);

  auto *content = new QWidget();
  new QVBoxLayout(content);
  scroll->setWidget(content);

  applyStylesheet(scroll, element);
  return scroll;
}

// Event wiring
void UIService::wireEvents(ui::UIElement *element, QWidget *widget) {
  if (element->events.empty())
    return;

  const std::string &type = element->type;

  if (type == ui::ElementType::BUTTON) {
    if (auto *btn = qobject_cast<QPushButton *>(widget)) {
      wireButtonEvents(btn, element);
    }
  } else if (type == ui::ElementType::INPUT) {
    if (auto *input = qobject_cast<QLineEdit *>(widget)) {
      wireInputEvents(input, element);
    }
  } else if (type == ui::ElementType::TEXTAREA) {
    if (auto *textEdit = qobject_cast<QTextEdit *>(widget)) {
      wireTextEditEvents(textEdit, element);
    }
  } else if (type == ui::ElementType::CHECKBOX) {
    if (auto *checkbox = qobject_cast<QCheckBox *>(widget)) {
      wireCheckboxEvents(checkbox, element);
    }
  } else if (type == ui::ElementType::SLIDER) {
    if (auto *slider = qobject_cast<QSlider *>(widget)) {
      wireSliderEvents(slider, element);
    }
  } else if (type == ui::ElementType::DROPDOWN) {
    if (auto *dropdown = qobject_cast<QComboBox *>(widget)) {
      wireDropdownEvents(dropdown, element);
    }
  } else if (type == ui::ElementType::WINDOW) {
    if (auto *window = qobject_cast<QMainWindow *>(widget)) {
      wireWindowEvents(window, element);
    }
  }

  // Mouse and key events are delivered by a single filter on the element's
  // top-level window, which routes to every descendant that registered a
  // handler. One filter per window keeps press/move handlers from firing
  // more than once per event.
  if (element->events.count(ui::EventType::MOUSEMOVE) ||
      element->events.count(ui::EventType::MOUSEDOWN) ||
      element->events.count(ui::EventType::MOUSEUP) ||
      element->events.count(ui::EventType::KEYDOWN) ||
      element->events.count(ui::EventType::KEYUP) ||
      element->events.count(ui::EventType::KEYPRESS)) {
    wirePointerEvents(element, widget);
  }
}

void UIService::wireButtonEvents(QPushButton *btn, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CLICK);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallback>(handler)) {
      auto callback = std::get<ui::UIEventCallback>(handler);
      QObject::connect(btn, &QPushButton::clicked, [callback]() {
        if (callback)
          callback();
      });
    }
  }
}

void UIService::wireInputEvents(QLineEdit *input, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CHANGE);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(input, &QLineEdit::textChanged, [callback](const QString &text) {
        if (callback)
          callback(text.toStdString());
      });
    }
  }

  auto submitIt = element->events.find(ui::EventType::SUBMIT);
  if (submitIt != element->events.end()) {
    auto &handler = submitIt->second;
    if (std::holds_alternative<ui::UIEventCallback>(handler)) {
      auto callback = std::get<ui::UIEventCallback>(handler);
      QObject::connect(input, &QLineEdit::returnPressed, [callback]() {
        if (callback)
          callback();
      });
    }
  }
}

void UIService::wireTextEditEvents(QTextEdit *textEdit, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CHANGE);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(textEdit, &QTextEdit::textChanged, [callback, textEdit]() {
        if (callback)
          callback(textEdit->toPlainText().toStdString());
      });
    }
  }
}

void UIService::wireCheckboxEvents(QCheckBox *checkbox, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CHANGE);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(checkbox, &QCheckBox::checkStateChanged, [callback](int state) {
        if (callback)
          callback(state == Qt::Checked ? "true" : "false");
      });
    }
  }
}

void UIService::wireSliderEvents(QSlider *slider, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CHANGE);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(slider, &QSlider::valueChanged, [callback](int value) {
        if (callback)
          callback(std::to_string(value));
      });
    }
  }
}

void UIService::wireDropdownEvents(QComboBox *dropdown, ui::UIElement *element) {
  auto it = element->events.find(ui::EventType::CHANGE);
  if (it != element->events.end()) {
    auto &handler = it->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(dropdown, QOverload<int>::of(&QComboBox::currentIndexChanged),
                       [callback, dropdown](int) {
                         if (callback)
                           callback(dropdown->currentText().toStdString());
                       });
    }
  }

  auto selectIt = element->events.find(ui::EventType::SELECT);
  if (selectIt != element->events.end()) {
    auto &handler = selectIt->second;
    if (std::holds_alternative<ui::UIEventCallbackWithValue>(handler)) {
      auto callback = std::get<ui::UIEventCallbackWithValue>(handler);
      QObject::connect(dropdown, QOverload<int>::of(&QComboBox::currentIndexChanged),
                       [callback](int index) {
                         if (callback)
                           callback(std::to_string(index));
                       });
    }
  }
}

void UIService::wireWindowEvents(QMainWindow *window, ui::UIElement *element) {
  auto closeIt = element->events.find(ui::EventType::CLOSE);
  if (closeIt != element->events.end()) {
    auto &handler = closeIt->second;
    if (std::holds_alternative<ui::UIEventCallback>(handler)) {
      auto callback = std::get<ui::UIEventCallback>(handler);
      // Use close event filter
      window->installEventFilter(new QObject());
      QObject::connect(window, &QMainWindow::destroyed, [callback]() {
        if (callback)
          callback();
      });
    }
  }
}

void UIService::wirePointerEvents(ui::UIElement *element, QWidget *widget) {
  if (!element || !widget)
    return;

  // One filter per top-level window. Installing per element would multiply
  // the number of filters for the same physical window and re-run every
  // handler once per install.
  QWidget *top = widget->window();
  if (!top)
    return;

  const auto existing = pointerFilters_.find(top);
  if (existing != pointerFilters_.end() && existing->second) {
    existing->second->setElement(element);
    return;
  }

  auto *filter = new PointerEventFilter(element, top);
  top->installEventFilter(filter);
  pointerFilters_[top] = filter;
  // Qt needs mouse tracking on for move events to arrive between presses.
  top->setMouseTracking(true);
}

// Latest event sequence number for the window holding this element, or 0
// when the element has no window. The Havel poller compares this against the
// value it last saw to know a new pointer or key event arrived.
int64_t UIService::pointerEventSeq(ui::ElementId elementId) const {
  auto it = widgets_.find(static_cast<int64_t>(elementId));
  if (it == widgets_.end() || !it->second)
    return 0;
  auto fit = pointerFilters_.find(it->second->window());
  if (fit == pointerFilters_.end() || !fit->second)
    return 0;
  return static_cast<int64_t>(fit->second->eventSeq());
}

// Style application
void UIService::applyStylesheet(QWidget *widget, ui::UIElement *element) {
  QString style;

  // Background color
  if (auto it = element->props.find("background"); it != element->props.end()) {
    if (std::holds_alternative<std::string>(it->second)) {
      style += QString("background-color: %1; ")
                   .arg(QString::fromStdString(std::get<std::string>(it->second)));
    }
  }

  // Foreground color
  if (auto it = element->props.find("color"); it != element->props.end()) {
    if (std::holds_alternative<std::string>(it->second)) {
      style +=
          QString("color: %1; ").arg(QString::fromStdString(std::get<std::string>(it->second)));
    }
  }

  // Font size
  if (auto it = element->props.find("fontSize"); it != element->props.end()) {
    if (std::holds_alternative<int64_t>(it->second)) {
      style += QString("font-size: %1px; ").arg(static_cast<int>(std::get<int64_t>(it->second)));
    }
  }

  // Font family
  if (auto it = element->props.find("fontFamily"); it != element->props.end()) {
    if (std::holds_alternative<std::string>(it->second)) {
      style += QString("font-family: %1; ")
                   .arg(QString::fromStdString(std::get<std::string>(it->second)));
    }
  }

  // Padding
  if (auto it = element->props.find("padding"); it != element->props.end()) {
    if (std::holds_alternative<int64_t>(it->second)) {
      int pad = static_cast<int>(std::get<int64_t>(it->second));
      style += QString("padding: %1px; ").arg(pad);
    }
  }

  if (!style.isEmpty()) {
    widget->setStyleSheet(style);
  }
}

// Show/hide/close
void UIService::show(std::shared_ptr<ui::UIElement> element) {
  if (!element)
    return;

  // Realize if needed
  if (!element->realized) {
    realize(element);
  }

  auto it = windows_.find(element->id);
  if (it != windows_.end()) {
    it->second->show();
    showWidgetTree(it->second);
    element->visible = true;
  }
}

void UIService::hide(std::shared_ptr<ui::UIElement> element) {
  if (!element)
    return;

  auto it = windows_.find(element->id);
  if (it != windows_.end()) {
    it->second->hide();
    element->visible = false;
  }
}

void UIService::close(std::shared_ptr<ui::UIElement> element) {
  if (!element)
    return;

  auto it = windows_.find(element->id);
  if (it != windows_.end()) {
    it->second->close();
    // Remove from maps
    windows_.erase(it);
    widgets_.erase(element->id);

    openWindowCount_--;
    if (openWindowCount_ <= 0 && allWindowsClosedCallback_) {
      allWindowsClosedCallback_();
    }
  }
}

// Dialogs
void UIService::alert(const std::string &message) {
  ensureApp();
  QMessageBox::information(nullptr, "Alert", QString::fromStdString(message));
}

bool UIService::confirm(const std::string &message) {
  ensureApp();
  auto result = QMessageBox::question(nullptr, "Confirm", QString::fromStdString(message),
                                      QMessageBox::Yes | QMessageBox::No);
  return result == QMessageBox::Yes;
}

std::string UIService::filePicker(const std::string &title) {
  ensureApp();
  QString path = QFileDialog::getOpenFileName(nullptr, QString::fromStdString(title));
  return path.toStdString();
}

std::string UIService::dirPicker(const std::string &title) {
  ensureApp();
  QString path = QFileDialog::getExistingDirectory(nullptr, QString::fromStdString(title));
  return path.toStdString();
}

void UIService::notify(const std::string &message, const std::string &type) {
  (void)type;
  ensureApp();
  // Use a simple message box for now
  QMessageBox::information(nullptr, "Notification", QString::fromStdString(message));
}

// Event pumping
void UIService::pumpEvents(int timeoutMs) {
  if (!QApplication::instance())
    return;

  if (timeoutMs <= 0) {
    QApplication::processEvents();
  } else {
    QApplication::processEvents(QEventLoop::WaitForMoreEvents, timeoutMs);
  }
}

// Event loop management - routes event loop through UI module
int UIService::runEventLoop() {
  ensureApp();
  eventLoopRunning_ = true;
  eventLoopExitCode_ = 0;

  int result = QApplication::exec();

  eventLoopRunning_ = false;
  return result;
}

void UIService::quitEventLoop(int exitCode) {
  if (QApplication::instance()) {
    eventLoopExitCode_ = exitCode;
    QApplication::quit();
    if (exitCode != 0) {
      QApplication::exit(exitCode);
    }
  }
}

bool UIService::hasActiveWindows() const {
  return openWindowCount_ > 0;
}

void UIService::onAllWindowsClosed(std::function<void()> callback) {
  allWindowsClosedCallback_ = std::move(callback);
}

// Get/set element value
std::string UIService::getValue(std::shared_ptr<ui::UIElement> element) {
  if (!element)
    return "";

  auto it = widgets_.find(element->id);
  if (it == widgets_.end())
    return "";

  QWidget *widget = it->second;

  if (element->type == ui::ElementType::INPUT) {
    if (auto *input = qobject_cast<QLineEdit *>(widget)) {
      return input->text().toStdString();
    }
  } else if (element->type == ui::ElementType::TEXTAREA) {
    if (auto *textEdit = qobject_cast<QTextEdit *>(widget)) {
      return textEdit->toPlainText().toStdString();
    }
  } else if (element->type == ui::ElementType::CHECKBOX) {
    if (auto *checkbox = qobject_cast<QCheckBox *>(widget)) {
      return checkbox->isChecked() ? "true" : "false";
    }
  } else if (element->type == ui::ElementType::SLIDER) {
    if (auto *slider = qobject_cast<QSlider *>(widget)) {
      return std::to_string(slider->value());
    }
  } else if (element->type == ui::ElementType::DROPDOWN) {
    if (auto *dropdown = qobject_cast<QComboBox *>(widget)) {
      return dropdown->currentText().toStdString();
    }
  }

  return "";
}

void UIService::setValue(std::shared_ptr<ui::UIElement> element, const std::string &value) {
  if (!element)
    return;

  // Update element property
  element->set("value", value);

  // Update widget if realized
  auto it = widgets_.find(element->id);
  if (it == widgets_.end())
    return;

  QWidget *widget = it->second;

  if (element->type == ui::ElementType::INPUT) {
    if (auto *input = qobject_cast<QLineEdit *>(widget)) {
      input->setText(QString::fromStdString(value));
    }
  } else if (element->type == ui::ElementType::TEXTAREA) {
    if (auto *textEdit = qobject_cast<QTextEdit *>(widget)) {
      textEdit->setPlainText(QString::fromStdString(value));
    }
  } else if (element->type == ui::ElementType::CHECKBOX) {
    if (auto *checkbox = qobject_cast<QCheckBox *>(widget)) {
      checkbox->setChecked(value == "true");
    }
  } else if (element->type == ui::ElementType::SLIDER) {
    if (auto *slider = qobject_cast<QSlider *>(widget)) {
      try {
        slider->setValue(std::stoi(value));
      } catch (...) {
      }
    }
  } else if (element->type == ui::ElementType::DROPDOWN) {
    if (auto *dropdown = qobject_cast<QComboBox *>(widget)) {
      int index = dropdown->findText(QString::fromStdString(value));
      if (index >= 0) {
        dropdown->setCurrentIndex(index);
      }
    }
  } else if (element->type == ui::ElementType::PROGRESS) {
    if (auto *progress = qobject_cast<QProgressBar *>(widget)) {
      try {
        progress->setValue(std::stoi(value));
      } catch (...) {
      }
    }
  }
}

// Menu elements
std::shared_ptr<ui::UIElement> UIService::menu(const std::string &title) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::MENU);
  elem->set("title", title);
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::menuItem(const std::string &label,
                                                   const std::string &shortcut) {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::MENU_ITEM);
  elem->set("label", label);
  if (!shortcut.empty()) {
    elem->set("shortcut", shortcut);
  }
  elem->id = nextId_++;
  return elem;
}

std::shared_ptr<ui::UIElement> UIService::menuSeparator() {
  auto elem = std::make_shared<ui::UIElement>(ui::ElementType::MENU_SEP);
  elem->id = nextId_++;
  return elem;
}

// ============================================================================
// System Tray
// ============================================================================

void UIService::trayIcon(const std::string &iconPath, const std::string &tooltip) {
  ensureApp();

  if (!trayIcon_) {
    trayIcon_ = new QSystemTrayIcon();
  }

  if (!iconPath.empty()) {
    trayIcon_->setIcon(QIcon(QString::fromStdString(iconPath)));
  }

  if (!tooltip.empty()) {
    trayIcon_->setToolTip(QString::fromStdString(tooltip));
  }
}

void UIService::trayMenu(std::shared_ptr<ui::UIElement> menu) {
  ensureApp();

  if (!trayIcon_) {
    trayIcon_ = new QSystemTrayIcon();
  }

  // Clean up old menu
  if (trayMenu_) {
    trayMenu_->clear();
  } else {
    trayMenu_ = new QMenu();
  }

  // Build menu from UIElement
  if (menu) {
    for (const auto &child : menu->children) {
      if (child->type == ui::ElementType::MENU_ITEM) {
        std::string label = child->getProp("label", std::string("Item"));
        std::string shortcut = child->getProp("shortcut", std::string(""));

        QString text = QString::fromStdString(label);
        if (!shortcut.empty()) {
          text += "\t" + QString::fromStdString(shortcut);
        }

        QAction *action = trayMenu_->addAction(text);

        // Connect click handler if present
        if (auto it = child->events.find("click"); it != child->events.end()) {
          auto &handler = it->second;
          if (std::holds_alternative<ui::UIEventCallback>(handler)) {
            auto callback = std::get<ui::UIEventCallback>(handler);
            QObject::connect(action, &QAction::triggered, [callback]() {
              if (callback)
                callback();
            });
          }
        }
      } else if (child->type == ui::ElementType::MENU_SEP) {
        trayMenu_->addSeparator();
      }
    }
  }

  trayIcon_->setContextMenu(trayMenu_);
}

void UIService::trayNotify(const std::string &title, const std::string &message,
                           const std::string &iconType) {
  ensureApp();

  if (!trayIcon_) {
    trayIcon_ = new QSystemTrayIcon();
  }

  QSystemTrayIcon::MessageIcon icon = QSystemTrayIcon::Information;
  if (iconType == "warning") {
    icon = QSystemTrayIcon::Warning;
  } else if (iconType == "error") {
    icon = QSystemTrayIcon::Critical;
  }

  trayIcon_->showMessage(QString::fromStdString(title), QString::fromStdString(message), icon,
                         5000);
}

void UIService::trayShow() {
  if (trayIcon_) {
    trayIcon_->show();
  }
}

void UIService::trayHide() {
  if (trayIcon_) {
    trayIcon_->hide();
  }
}

bool UIService::trayIsVisible() const {
  return trayIcon_ && trayIcon_->isVisible();
}

// Apply style to element
void UIService::applyStyle(std::shared_ptr<ui::UIElement> element, const std::string &key,
                           const ui::PropValue &value) {
  if (!element)
    return;
  element->set(key, value);
}

// ============================================================================
// Canvas Widget - custom QWidget that paints from UIElement canvasCommands
// ============================================================================

class CanvasWidget : public QWidget {
public:
  explicit CanvasWidget(std::shared_ptr<ui::UIElement> elem, QWidget *parent = nullptr)
      : QWidget(parent), elem_(std::move(elem)) {
    int w = elem_->getProp("width", 800);
    int h = elem_->getProp("height", 600);
    setFixedSize(w, h);
    setAutoFillBackground(true);
  }

  void triggerRepaint() { update(); }

protected:
  void paintEvent(QPaintEvent *) override {
    if (!elem_)
      return;

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);

    std::string bg = elem_->getProp("background", std::string("white"));
    p.fillRect(rect(), QColor(QString::fromStdString(bg)));

    QPen pen;
    QBrush brush(Qt::NoBrush);
    QFont font;
    pen.setColor(Qt::black);
    pen.setWidthF(elem_->canvasStrokeWidth);
    p.setPen(pen);

    for (const auto &cmd : elem_->canvasCommands) {
      if (cmd.type == ui::CanvasCmdType::CLEAR) {
        p.fillRect(rect(), QColor(QString::fromStdString(bg)));
        pen.setColor(Qt::black);
        pen.setWidthF(1.0);
        brush = QBrush(Qt::NoBrush);
        p.setPen(pen);
        p.setBrush(brush);
      } else if (cmd.type == ui::CanvasCmdType::SET_COLOR) {
        auto it = cmd.params.find("color");
        if (it != cmd.params.end() && std::holds_alternative<std::string>(it->second)) {
          auto c = QString::fromStdString(std::get<std::string>(it->second));
          pen.setColor(QColor(c));
          brush.setColor(QColor(c));
          p.setPen(pen);
          p.setBrush(brush);
        }
      } else if (cmd.type == ui::CanvasCmdType::SET_STROKE) {
        auto it = cmd.params.find("color");
        if (it != cmd.params.end() && std::holds_alternative<std::string>(it->second)) {
          auto c = QString::fromStdString(std::get<std::string>(it->second));
          pen.setColor(QColor(c));
          p.setPen(pen);
        }
      } else if (cmd.type == ui::CanvasCmdType::SET_FILL) {
        auto it = cmd.params.find("color");
        if (it != cmd.params.end() && std::holds_alternative<std::string>(it->second)) {
          auto c = QString::fromStdString(std::get<std::string>(it->second));
          brush = QBrush(QColor(c));
          p.setBrush(brush);
        }
      } else if (cmd.type == ui::CanvasCmdType::SET_LINE_WIDTH) {
        auto it = cmd.params.find("width");
        if (it != cmd.params.end() && std::holds_alternative<double>(it->second)) {
          pen.setWidthF(std::get<double>(it->second));
          p.setPen(pen);
        }
      } else if (cmd.type == ui::CanvasCmdType::SET_FONT) {
        auto fi = cmd.params.find("family");
        auto si = cmd.params.find("size");
        if (fi != cmd.params.end() && std::holds_alternative<std::string>(fi->second) &&
            si != cmd.params.end() && std::holds_alternative<int64_t>(si->second)) {
          font.setFamily(QString::fromStdString(std::get<std::string>(fi->second)));
          font.setPointSize(static_cast<int>(std::get<int64_t>(si->second)));
          p.setFont(font);
        }
      } else if (cmd.type == ui::CanvasCmdType::LINE) {
        int x1 = cmd.getParam("x1", 0), y1 = cmd.getParam("y1", 0);
        int x2 = cmd.getParam("x2", 0), y2 = cmd.getParam("y2", 0);
        p.drawLine(x1, y1, x2, y2);
      } else if (cmd.type == ui::CanvasCmdType::RECT) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        int w = cmd.getParam("w", 0), h = cmd.getParam("h", 0);
        p.drawRect(x, y, w, h);
      } else if (cmd.type == ui::CanvasCmdType::FILL_RECT) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        int w = cmd.getParam("w", 0), h = cmd.getParam("h", 0);
        p.fillRect(x, y, w, h, brush);
      } else if (cmd.type == ui::CanvasCmdType::CIRCLE) {
        int cx = cmd.getParam("cx", 0), cy = cmd.getParam("cy", 0);
        int r = cmd.getParam("r", 0);
        p.drawEllipse(cx - r, cy - r, r * 2, r * 2);
      } else if (cmd.type == ui::CanvasCmdType::FILL_CIRCLE) {
        int cx = cmd.getParam("cx", 0), cy = cmd.getParam("cy", 0);
        int r = cmd.getParam("r", 0);
        p.setBrush(brush);
        p.drawEllipse(cx - r, cy - r, r * 2, r * 2);
      } else if (cmd.type == ui::CanvasCmdType::ARC) {
        int cx = cmd.getParam("cx", 0), cy = cmd.getParam("cy", 0);
        int r = cmd.getParam("r", 0);
        auto si = cmd.params.find("start");
        auto spi = cmd.params.find("span");
        double startAngle = si != cmd.params.end() && std::holds_alternative<double>(si->second)
                                ? std::get<double>(si->second)
                                : 0.0;
        double spanAngle = spi != cmd.params.end() && std::holds_alternative<double>(spi->second)
                               ? std::get<double>(spi->second)
                               : 360.0;
        p.drawArc(cx - r, cy - r, r * 2, r * 2, static_cast<int>(startAngle * 16),
                  static_cast<int>(spanAngle * 16));
      } else if (cmd.type == ui::CanvasCmdType::TEXT) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        auto ti = cmd.params.find("text");
        if (ti != cmd.params.end() && std::holds_alternative<std::string>(ti->second)) {
          p.drawText(x, y, QString::fromStdString(std::get<std::string>(ti->second)));
        }
      } else if (cmd.type == ui::CanvasCmdType::MOVE_TO) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        path_ = QPainterPath();
        path_.moveTo(x, y);
      } else if (cmd.type == ui::CanvasCmdType::LINE_TO) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        path_.lineTo(x, y);
      } else if (cmd.type == ui::CanvasCmdType::BEZIER) {
        int x1 = cmd.getParam("x1", 0), y1 = cmd.getParam("y1", 0);
        int x2 = cmd.getParam("x2", 0), y2 = cmd.getParam("y2", 0);
        int x3 = cmd.getParam("x3", 0), y3 = cmd.getParam("y3", 0);
        path_.cubicTo(x1, y1, x2, y2, x3, y3);
      } else if (cmd.type == ui::CanvasCmdType::IMAGE) {
        int x = cmd.getParam("x", 0), y = cmd.getParam("y", 0);
        int w = cmd.getParam("w", 0), h = cmd.getParam("h", 0);
        auto pi = cmd.params.find("path");
        if (pi != cmd.params.end() && std::holds_alternative<std::string>(pi->second)) {
          QPixmap pix(QString::fromStdString(std::get<std::string>(pi->second)));
          p.drawPixmap(x, y, w, h, pix);
        }
      }
    }

    if (!path_.isEmpty()) {
      p.drawPath(path_);
    }
  }

private:
  std::shared_ptr<ui::UIElement> elem_;
  QPainterPath path_;
};

QWidget *UIService::createCanvas(ui::UIElement *element) {
  auto shared = element->shared_from_this();
  auto *canvas = new CanvasWidget(shared);
  applyStylesheet(static_cast<QWidget *>(canvas), element);
  return static_cast<QWidget *>(canvas);
}

void UIService::canvasFlush(std::shared_ptr<ui::UIElement> canvas) {
  if (!canvas)
    return;
  auto it = widgets_.find(canvas->id);
  if (it != widgets_.end()) {
    if (auto *cw = dynamic_cast<CanvasWidget *>(it->second)) {
      cw->triggerRepaint();
    }
  }
}

void UIService::canvasClear(std::shared_ptr<ui::UIElement> canvas) {
  if (!canvas)
    return;
  canvas->canvasCommands.clear();
  canvas->canvasCommands.push_back({ui::CanvasCmdType::CLEAR, {}});
  canvasFlush(canvas);
}

void UIService::canvasDrawLine(std::shared_ptr<ui::UIElement> canvasEl, int x1, int y1, int x2,
                               int y2) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::LINE,
                                      {{"x1", static_cast<int64_t>(x1)},
                                       {"y1", static_cast<int64_t>(y1)},
                                       {"x2", static_cast<int64_t>(x2)},
                                       {"y2", static_cast<int64_t>(y2)}}});
  canvasFlush(canvasEl);
}

void UIService::canvasDrawRect(std::shared_ptr<ui::UIElement> canvasEl, int x, int y, int w,
                               int h) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::RECT,
                                      {{"x", static_cast<int64_t>(x)},
                                       {"y", static_cast<int64_t>(y)},
                                       {"w", static_cast<int64_t>(w)},
                                       {"h", static_cast<int64_t>(h)}}});
  canvasFlush(canvasEl);
}

void UIService::canvasDrawCircle(std::shared_ptr<ui::UIElement> canvasEl, int cx, int cy, int r) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::CIRCLE,
                                      {{"cx", static_cast<int64_t>(cx)},
                                       {"cy", static_cast<int64_t>(cy)},
                                       {"r", static_cast<int64_t>(r)}}});
  canvasFlush(canvasEl);
}

void UIService::canvasSetPen(std::shared_ptr<ui::UIElement> canvasEl, int r, int g, int b,
                             int width) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::SET_STROKE,
                                      {{"r", static_cast<int64_t>(r)},
                                       {"g", static_cast<int64_t>(g)},
                                       {"b", static_cast<int64_t>(b)},
                                       {"width", static_cast<int64_t>(width)}}});
}

void UIService::canvasFill(std::shared_ptr<ui::UIElement> canvasEl, int x, int y) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back(
      {ui::CanvasCmdType::FILL_RECT,
       {{"x", static_cast<int64_t>(x)}, {"y", static_cast<int64_t>(y)}}});
  canvasFlush(canvasEl);
}

void UIService::canvasBeginStroke(std::shared_ptr<ui::UIElement> canvasEl) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::SET_STROKE, {}});
}

void UIService::canvasEndStroke(std::shared_ptr<ui::UIElement> canvasEl) {
  if (!canvasEl)
    return;
  canvasEl->canvasCommands.push_back({ui::CanvasCmdType::SET_FILL, {}});
  canvasFlush(canvasEl);
}

bool UIService::canvasUndo(std::shared_ptr<ui::UIElement> canvasEl) {
  if (!canvasEl)
    return false;
  return false;
}

std::vector<int> UIService::canvasLassoSelect(std::shared_ptr<ui::UIElement> canvasEl, int x,
                                              int y) {
  (void)canvasEl;
  (void)x;
  (void)y;
  return {};
}

int64_t UIService::timerCreate(int intervalMs, bool singleShot, UIBackend::TimerCallback cb) {
  ensureApp();
  auto *timer = new QTimer();
  timer->setInterval(intervalMs);
  timer->setSingleShot(singleShot);
  if (cb) {
    QObject::connect(timer, &QTimer::timeout, [cb]() { cb(); });
  }
  int64_t id = nextTimerId_++;
  timers_[id] = timer;
  return id;
}

void UIService::timerStart(int64_t timerId) {
  auto it = timers_.find(timerId);
  if (it != timers_.end())
    it->second->start();
}

void UIService::timerStop(int64_t timerId) {
  auto it = timers_.find(timerId);
  if (it != timers_.end())
    it->second->stop();
}

bool UIService::timerIsActive(int64_t timerId) const {
  auto it = timers_.find(timerId);
  if (it != timers_.end())
    return it->second->isActive();
  return false;
}

void UIService::timerSetInterval(int64_t timerId, int intervalMs) {
  auto it = timers_.find(timerId);
  if (it != timers_.end())
    it->second->setInterval(intervalMs);
}

void UIService::timerSetSingleShot(int64_t timerId, bool singleShot) {
  auto it = timers_.find(timerId);
  if (it != timers_.end())
    it->second->setSingleShot(singleShot);
}

void UIService::timerDestroy(int64_t timerId) {
  auto it = timers_.find(timerId);
  if (it != timers_.end()) {
    it->second->deleteLater();
    timers_.erase(it);
  }
}

void *UIService::settingsCreate(const std::string &org, const std::string &app) {
  return new QSettings(QString::fromStdString(org), QString::fromStdString(app));
}

void UIService::settingsDestroy(void *settings) {
  static_cast<QSettings *>(settings)->deleteLater();
}

void UIService::settingsSetValue(void *settings, const std::string &key, const std::string &value) {
  auto *s = static_cast<QSettings *>(settings);
  if (s)
    s->setValue(QString::fromStdString(key), QString::fromStdString(value));
}

std::string UIService::settingsValue(void *settings, const std::string &key,
                                     const std::string &defaultValue) {
  auto *s = static_cast<QSettings *>(settings);
  if (!s)
    return defaultValue;
  QVariant v = s->value(QString::fromStdString(key), QString::fromStdString(defaultValue));
  return v.toString().toStdString();
}

bool UIService::settingsContains(void *settings, const std::string &key) {
  auto *s = static_cast<QSettings *>(settings);
  if (!s)
    return false;
  return s->contains(QString::fromStdString(key));
}

void UIService::settingsRemove(void *settings, const std::string &key) {
  auto *s = static_cast<QSettings *>(settings);
  if (s)
    s->remove(QString::fromStdString(key));
}

void UIService::settingsSync(void *settings) {
  auto *s = static_cast<QSettings *>(settings);
  if (s)
    s->sync();
}

std::string UIService::colorPicker(const std::string &initialColor) {
  QColor initial = QColor(QString::fromStdString(initialColor));
  QColor color = QColorDialog::getColor(initial, nullptr, "Select Color");
  if (color.isValid())
    return color.name().toStdString();
  return "";
}

std::string UIService::fontPicker(const std::string &initialFont) {
  bool ok = false;
  QFont initial;
  if (!initialFont.empty())
    initial.fromString(QString::fromStdString(initialFont));
  QFont font = QFontDialog::getFont(&ok, initial, nullptr, "Select Font");
  if (ok)
    return font.toString().toStdString();
  return "";
}

std::string UIService::inputText(const std::string &title, const std::string &label,
                                 const std::string &defaultValue) {
  bool ok = false;
  QString text =
      QInputDialog::getText(nullptr, QString::fromStdString(title), QString::fromStdString(label),
                            QLineEdit::Normal, QString::fromStdString(defaultValue), &ok);
  if (ok)
    return text.toStdString();
  return "";
}

int64_t UIService::inputInt(const std::string &title, const std::string &label, int defaultValue,
                            int min, int max, int step) {
  bool ok = false;
  (void)step;
  int value =
      QInputDialog::getInt(nullptr, QString::fromStdString(title), QString::fromStdString(label),
                           defaultValue, min, max, step, &ok);
  if (ok)
    return static_cast<int64_t>(value);
  return static_cast<int64_t>(defaultValue);
}

ScreenshotManager *UIService::getScreenshotManager() {
  if (!screenshotManager_) {
    // Only create ScreenshotManager if QApplication exists AND display is available
    if (QApplication::instance()) {
      // Check if we have a display connection
      QGuiApplication *guiApp = qobject_cast<QGuiApplication *>(QApplication::instance());
      if (guiApp && !guiApp->screens().isEmpty()) {
        screenshotManager_ = std::make_unique<ScreenshotManager>(nullptr);
      }
    }
  }
  return screenshotManager_.get();
}

} // namespace havel::host

#endif // HAVE_QT_EXTENSION
