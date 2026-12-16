/*
 * UIModule.cpp - UI module implementation for Havel bytecode VM
 */
#include "UIModule.hpp"

#ifdef HAVE_QT_EXTENSION
#include "host/ui/GuiThreadManager.hpp"
#include <QCoreApplication>
#include <QGuiApplication>
#endif
#include "UIElement.hpp"
#include "havel-lang/compiler/vm/VM.hpp"
#include "host/ui/NativeBackend.hpp"
#include "host/ui/UIManager.hpp"

#include <stdexcept>
#include <unordered_map>

namespace havel::modules {

using compiler::Value;
using compiler::VMApi;

static host::UIBackend *requireUIBackend(const VMApi &api) {
    (void)api;
    auto &manager = host::UIManager::instance();
    auto *b = manager.backend();
#ifdef HAVE_NATIVE_UI_BACKEND
    const auto preference = host::UIManager::preferredBackend();
    if (!b && (preference.empty() || preference == "auto" ||
               preference == "AUTO" || preference == "Auto")) {
        manager.setBackend(host::UIBackend::Api::NATIVE);
        b = manager.backend();
    }
#endif
    if (!b) throw std::runtime_error("UI backend not available");
    return b;
}

static std::unordered_map<ui::ElementId, std::shared_ptr<ui::UIElement>>
    &elementRegistry() {
  static std::unordered_map<ui::ElementId, std::shared_ptr<ui::UIElement>>
      registry;
  return registry;
}

static std::unordered_map<ui::ElementId, std::vector<std::string>> &
elementBindings() {
  static std::unordered_map<ui::ElementId, std::vector<std::string>> bindings;
  return bindings;
}

static std::vector<std::string> &retiredElementBindings() {
  static std::vector<std::string> bindings;
  return bindings;
}

static void registerElement(std::shared_ptr<ui::UIElement> elem) {
  if (elem) {
    elementRegistry()[elem->id] = elem;
  }
}

static std::shared_ptr<ui::UIElement>
getElementFromObject(const VMApi &api, const Value &obj) {
  if (!obj.isObjectId())
    return nullptr;
  auto idVal = api.getField(obj, "__element");
  if (!idVal.isInt())
    return nullptr;
  auto it = elementRegistry().find(static_cast<ui::ElementId>(idVal.asInt()));
  return it != elementRegistry().end() ? it->second : nullptr;
}

static int toInt(const Value &v) {
  if (v.isInt())
    return static_cast<int>(v.asInt());
  if (v.isDouble())
    return static_cast<int>(v.asDouble());
  return 0;
}

static bool toBool(const Value &v) {
  if (v.isBool())
    return v.asBool();
  if (v.isInt())
    return v.asInt() != 0;
  if (v.isDouble())
    return v.asDouble() != 0;
  return false;
}

static Value getArgValue(const VMApi &api, const std::vector<Value> &args,
                         size_t index, const char *keyword = nullptr) {
  if (args.size() <= index) return Value::makeNull();
  const auto &candidate = args[index];
  if (keyword && candidate.isObjectId() &&
      api.getField(candidate, "__kwargs").isBool()) {
    auto named = api.getField(candidate, keyword);
    if (!named.isNull()) return named;
  }
  return candidate;
}

static std::string getStringArg(const VMApi &api,
                                const std::vector<Value> &args,
                                size_t index,
                                const std::string &defaultVal = "",
                                const char *keyword = nullptr) {
  auto value = getArgValue(api, args, index, keyword);
  return value.isNull() ? defaultVal : api.toString(value);
}

static int getIntArg(const VMApi &api, const std::vector<Value> &args,
                     size_t index, int defaultVal = 0,
                     const char *keyword = nullptr) {
  auto value = getArgValue(api, args, index, keyword);
  return value.isNull() ? defaultVal : toInt(value);
}

static bool getBoolArg(const VMApi &api, const std::vector<Value> &args,
                       size_t index, bool defaultVal = false,
                       const char *keyword = nullptr) {
  auto value = getArgValue(api, args, index, keyword);
  return value.isNull() ? defaultVal : toBool(value);
}

static void bindElementMethod(const VMApi &api, Value obj,
                              const std::shared_ptr<ui::UIElement> &element,
                              const std::string &field,
                              const std::string &target) {
  // Function-ref fields do not receive the receiver as an argument. Bind it
  // explicitly so native element methods receive [element, ...call args].
  std::string boundName =
      "ui.element." + std::to_string(element->id) + "." + field;
  api.registerFunction(boundName, [api, obj, target](const std::vector<Value> &args) {
    std::vector<Value> forwarded;
    forwarded.reserve(args.size() + 1);
    forwarded.push_back(obj);
    forwarded.insert(forwarded.end(), args.begin(), args.end());
    return api.vm().invokeHostFunctionDirect(target, forwarded);
  });
  api.setField(obj, field, api.makeFunctionRef(boundName));
  elementBindings()[element->id].push_back(std::move(boundName));
}

static void attachElementToObject(const VMApi &api, Value obj,
                                  std::shared_ptr<ui::UIElement> element) {
  for (const auto &name : retiredElementBindings()) {
    api.vm().unregisterHostFunction(name);
  }
  retiredElementBindings().clear();
  registerElement(element);
  api.setField(obj, "__element",
               Value::makeInt(static_cast<int64_t>(element->id)));
  bindElementMethod(api, obj, element, "on", "ui.element.on");
  bindElementMethod(api, obj, element, "style", "ui.element.style");
}

static void unbindElementMethods(const VMApi &api, ui::ElementId id) {
  auto bindings = elementBindings().find(id);
  if (bindings == elementBindings().end()) {
    return;
  }
  const std::string activeClose = "ui.element." + std::to_string(id) + ".close";
  for (const auto &name : bindings->second) {
    if (name == activeClose) {
      retiredElementBindings().push_back(name);
    } else {
      api.vm().unregisterHostFunction(name);
    }
  }
  elementBindings().erase(bindings);
}

// ============================================================================
// UI Creation Functions
// ============================================================================

static Value uiWindow(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Window");
  auto elem = requireUIBackend(api)->window(title);

  if (args.size() > 1 && args[1].isObjectId()) {
    auto widthVal = api.getField(args[1], "width");
    if (widthVal.isNull()) widthVal = api.getField(args[1], "w");
    if (!widthVal.isNull())
      elem->set("width", static_cast<int64_t>(toInt(widthVal)));
    auto heightVal = api.getField(args[1], "height");
    if (heightVal.isNull()) heightVal = api.getField(args[1], "h");
    if (!heightVal.isNull())
      elem->set("height", static_cast<int64_t>(toInt(heightVal)));
    auto xVal = api.getField(args[1], "x");
    if (!xVal.isNull()) elem->set("x", static_cast<int64_t>(toInt(xVal)));
    auto yVal = api.getField(args[1], "y");
    if (!yVal.isNull()) elem->set("y", static_cast<int64_t>(toInt(yVal)));
    auto resizeVal = api.getField(args[1], "resizable");
    if (!resizeVal.isNull())
      elem->set("resizable", toBool(resizeVal));
  }

  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  bindElementMethod(api, obj, elem, "show", "ui.element.show");
  bindElementMethod(api, obj, elem, "hide", "ui.element.hide");
  bindElementMethod(api, obj, elem, "close", "ui.element.close");
  bindElementMethod(api, obj, elem, "setTitle", "ui.element.setTitle");
  bindElementMethod(api, obj, elem, "setSize", "ui.element.setSize");
  bindElementMethod(api, obj, elem, "setPos", "ui.element.setPos");

  return obj;
}

static Value uiPanel(const VMApi &api, const std::vector<Value> &args) {
  std::string side = getStringArg(api, args, 0, "left", "side");
  auto elem = requireUIBackend(api)->panel(side);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiModal(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Dialog", "title");
  auto elem = requireUIBackend(api)->modal(title);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiToggle(const VMApi &api, const std::vector<Value> &args) {
  std::string label = getStringArg(api, args, 0, "", "label");
  bool value = getBoolArg(api, args, 1, false, "value");
  auto elem = requireUIBackend(api)->toggle(label, value);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiIcon(const VMApi &api, const std::vector<Value> &args) {
  std::string name = getStringArg(api, args, 0, "", "name");
  auto elem = requireUIBackend(api)->icon(name);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiBtn(const VMApi &api, const std::vector<Value> &args) {
  std::string label = getStringArg(api, args, 0, "Button", "label");
  auto elem = requireUIBackend(api)->btn(label);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiText(const VMApi &api, const std::vector<Value> &args) {
  std::string content = getStringArg(api, args, 0, "", "content");
  auto elem = requireUIBackend(api)->text(content);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiLabel(const VMApi &api, const std::vector<Value> &args) {
  std::string content = getStringArg(api, args, 0, "", "content");
  auto elem = requireUIBackend(api)->label(content);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiInput(const VMApi &api, const std::vector<Value> &args) {
  std::string placeholder = getStringArg(api, args, 0, "", "placeholder");
  auto elem = requireUIBackend(api)->input(placeholder);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "value", "ui.input.value");
  return obj;
}

static Value uiTextarea(const VMApi &api, const std::vector<Value> &args) {
  std::string placeholder = getStringArg(api, args, 0, "", "placeholder");
  auto elem = requireUIBackend(api)->textarea(placeholder);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "value", "ui.textarea.value");
  return obj;
}

static Value uiCheckbox(const VMApi &api, const std::vector<Value> &args) {
  std::string label = getStringArg(api, args, 0, "", "label");
  bool checked = getBoolArg(api, args, 1, false, "checked");
  auto elem = requireUIBackend(api)->checkbox(label, checked);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiSlider(const VMApi &api, const std::vector<Value> &args) {
  int min = getIntArg(api, args, 0, 0, "min");
  int max = getIntArg(api, args, 1, 100, "max");
  int value = getIntArg(api, args, 2, 0, "value");
  auto elem = requireUIBackend(api)->slider(min, max, value);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiDropdown(const VMApi &api, const std::vector<Value> &args) {
  std::vector<std::string> options;
  auto optionValues = getArgValue(api, args, 0, "options");
  if (optionValues.isArrayId()) {
    size_t len = api.length(optionValues);
    for (size_t i = 0; i < len; i++) {
      options.push_back(api.toString(api.getAt(optionValues, i)));
    }
  }
  auto elem = requireUIBackend(api)->dropdown(options);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiImage(const VMApi &api, const std::vector<Value> &args) {
  std::string path = getStringArg(api, args, 0, "", "path");
  auto elem = requireUIBackend(api)->image(path);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiDivider(const VMApi &api, const std::vector<Value> &args) {
  (void)args;
  auto elem = requireUIBackend(api)->divider();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiSpacer(const VMApi &api, const std::vector<Value> &args) {
  int size = getIntArg(api, args, 0, 10, "size");
  auto elem = requireUIBackend(api)->spacer(size);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiProgress(const VMApi &api, const std::vector<Value> &args) {
  int value = getIntArg(api, args, 0, 0, "value");
  int max = getIntArg(api, args, 1, 100, "max");
  auto elem = requireUIBackend(api)->progress(value, max);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiSpinner(const VMApi &api, const std::vector<Value> &args) {
  (void)args;
  auto elem = requireUIBackend(api)->spinner();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

// ============================================================================
// Menu Elements
// ============================================================================

static Value uiMenu(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Menu", "title");
  auto elem = requireUIBackend(api)->menu(title);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiMenuItem(const VMApi &api, const std::vector<Value> &args) {
  std::string label = getStringArg(api, args, 0, "Item", "label");
  std::string shortcut = getStringArg(api, args, 1, "", "shortcut");
  auto elem = requireUIBackend(api)->menuItem(label, shortcut);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiMenuSeparator(const VMApi &api, const std::vector<Value> &args) {
  (void)args;
  auto elem = requireUIBackend(api)->menuSeparator();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

// ============================================================================
// Layout Containers
// ============================================================================

static Value uiRow(const VMApi &api, const std::vector<Value> &args) {
  auto elem = requireUIBackend(api)->row();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiCol(const VMApi &api, const std::vector<Value> &args) {
  auto elem = requireUIBackend(api)->col();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiGrid(const VMApi &api, const std::vector<Value> &args) {
  int cols = getIntArg(api, args, 0, 2, "cols");
  auto elem = requireUIBackend(api)->grid(cols);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiTable(const VMApi &api, const std::vector<Value> &args) {
  int rows = getIntArg(api, args, 0, 3, "rows");
  int cols = getIntArg(api, args, 1, 2, "cols");
  auto elem = requireUIBackend(api)->table(rows, cols);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  return obj;
}

static Value uiFlex(const VMApi &api, const std::vector<Value> &args) {
  std::string direction = "row";
  if (args.size() > 0 && !args[0].isArrayId()) {
    direction = getStringArg(api, args, 0, "row", "direction");
  }
  auto elem = requireUIBackend(api)->flex(direction);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiScroll(const VMApi &api, const std::vector<Value> &args) {
  auto elem = requireUIBackend(api)->scroll();
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "add", "ui.element.add");
  return obj;
}

static Value uiCanvas(const VMApi &api, const std::vector<Value> &args) {
  int width = getIntArg(api, args, 0, 800, "width");
  int height = getIntArg(api, args, 1, 600, "height");
  auto elem = requireUIBackend(api)->canvas(width, height);
  auto obj = api.makeObject();
  attachElementToObject(api, obj, elem);
  bindElementMethod(api, obj, elem, "line", "ui.canvas.line");
  bindElementMethod(api, obj, elem, "rect", "ui.canvas.rect");
  bindElementMethod(api, obj, elem, "fillRect", "ui.canvas.fillRect");
  bindElementMethod(api, obj, elem, "circle", "ui.canvas.circle");
  bindElementMethod(api, obj, elem, "fillCircle", "ui.canvas.fillCircle");
  bindElementMethod(api, obj, elem, "arc", "ui.canvas.arc");
  bindElementMethod(api, obj, elem, "text", "ui.canvas.text");
  bindElementMethod(api, obj, elem, "moveTo", "ui.canvas.moveTo");
  bindElementMethod(api, obj, elem, "lineTo", "ui.canvas.lineTo");
  bindElementMethod(api, obj, elem, "bezier", "ui.canvas.bezier");
  bindElementMethod(api, obj, elem, "image", "ui.canvas.image");
  bindElementMethod(api, obj, elem, "setColor", "ui.canvas.setColor");
  bindElementMethod(api, obj, elem, "setStroke", "ui.canvas.setStroke");
  bindElementMethod(api, obj, elem, "setFill", "ui.canvas.setFill");
  bindElementMethod(api, obj, elem, "setLineWidth", "ui.canvas.setLineWidth");
  bindElementMethod(api, obj, elem, "setFont", "ui.canvas.setFont");
  bindElementMethod(api, obj, elem, "clear", "ui.canvas.clear");
  bindElementMethod(api, obj, elem, "flush", "ui.canvas.flush");
  return obj;
}

// ============================================================================
// Element Methods
// ============================================================================

static Value uiElementAdd(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() < 2)
    return Value::makeNull();

  auto parent = getElementFromObject(api, args[0]);
  auto child = getElementFromObject(api, args[1]);
  if (parent && child) {
    parent->add(child);
  }

  return args[0];
}

static Value uiElementShow(const VMApi &api, const std::vector<Value> &args) {
if (args.empty()) {
  return Value::makeNull();
}

    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        requireUIBackend(api)->realize(elem);
        requireUIBackend(api)->show(elem);
    }

    return args[0];
}

static Value uiElementHide(const VMApi &api, const std::vector<Value> &args) {
    if (args.empty())
        return Value::makeNull();

    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        requireUIBackend(api)->hide(elem);
    }

    return args[0];
}

static Value uiElementClose(const VMApi &api, const std::vector<Value> &args) {
    if (args.empty())
        return Value::makeNull();

    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        requireUIBackend(api)->close(elem);
        elementRegistry().erase(elem->id);
        unbindElementMethods(api, elem->id);
    }

    return args[0];
}

static Value uiElementSetTitle(const VMApi &api,
                               const std::vector<Value> &args) {
  if (args.size() < 2)
    return args.empty() ? Value::makeNull() : args[0];

  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->set("title", getStringArg(api, args, 1, ""));
  }

  return args[0];
}

static Value uiElementSetSize(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() < 3)
    return args[0];

  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->set("width", static_cast<int64_t>(toInt(args[1])));
    elem->set("height", static_cast<int64_t>(toInt(args[2])));
  }

  return args[0];
}

static Value uiElementSetPos(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() < 3)
    return args[0];

  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->set("x", static_cast<int64_t>(toInt(args[1])));
    elem->set("y", static_cast<int64_t>(toInt(args[2])));
  }

  return args[0];
}

// ============================================================================
// Canvas Drawing Methods
// ============================================================================

static Value uiCanvasLine(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasLine(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                     getIntArg(api, args, 3, 0), getIntArg(api, args, 4, 0));
  }
  return args[0];
}

static Value uiCanvasRect(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasRect(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                     getIntArg(api, args, 3, 0), getIntArg(api, args, 4, 0));
  }
  return args[0];
}

static Value uiCanvasFillRect(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasFillRect(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                         getIntArg(api, args, 3, 0), getIntArg(api, args, 4, 0));
  }
  return args[0];
}

static Value uiCanvasCircle(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasCircle(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                       getIntArg(api, args, 3, 0));
  }
  return args[0];
}

static Value uiCanvasFillCircle(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasFillCircle(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                           getIntArg(api, args, 3, 0));
  }
  return args[0];
}

static Value uiCanvasArc(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    double start = 0.0, span = 360.0;
    if (args.size() > 4 && args[4].isDouble()) start = args[4].asDouble();
    if (args.size() > 5 && args[5].isDouble()) span = args[5].asDouble();
    elem->canvasArc(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                    getIntArg(api, args, 3, 0), start, span);
  }
  return args[0];
}

static Value uiCanvasText(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasDrawText(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                         getStringArg(api, args, 3, ""));
  }
  return args[0];
}

static Value uiCanvasMoveTo(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasMoveTo(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0));
  }
  return args[0];
}

static Value uiCanvasLineTo(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasLineTo(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0));
  }
  return args[0];
}

static Value uiCanvasBezier(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasBezier(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                       getIntArg(api, args, 3, 0), getIntArg(api, args, 4, 0),
                       getIntArg(api, args, 5, 0), getIntArg(api, args, 6, 0));
  }
  return args[0];
}

static Value uiCanvasImage(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasDrawImage(getIntArg(api, args, 1, 0), getIntArg(api, args, 2, 0),
                          getIntArg(api, args, 3, 0), getIntArg(api, args, 4, 0),
                          getStringArg(api, args, 5, ""));
  }
  return args[0];
}

static Value uiCanvasSetColor(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasSetColor(getStringArg(api, args, 1, "black"));
  }
  return args[0];
}

static Value uiCanvasSetStroke(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasSetStroke(getStringArg(api, args, 1, "black"));
  }
  return args[0];
}

static Value uiCanvasSetFill(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasSetFill(getStringArg(api, args, 1, "transparent"));
  }
  return args[0];
}

static Value uiCanvasSetLineWidth(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    double w = 1.0;
    if (args.size() > 1) {
      if (args[1].isDouble()) w = args[1].asDouble();
      else if (args[1].isInt()) w = static_cast<double>(args[1].asInt());
    }
    elem->canvasSetLineWidth(w);
  }
  return args[0];
}

static Value uiCanvasSetFont(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
  auto elem = getElementFromObject(api, args[0]);
  if (elem) {
    elem->canvasSetFont(getStringArg(api, args, 1, "sans-serif"),
                        getIntArg(api, args, 2, 12));
  }
  return args[0];
}

static Value uiCanvasClear(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        requireUIBackend(api)->canvasClear(elem);
    }
  return args[0];
}

static Value uiCanvasFlush(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) return Value::makeNull();
    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        requireUIBackend(api)->canvasFlush(elem);
    }
  return args[0];
}

// ============================================================================
// Generic event handler: elem.on("click", callback)
// ============================================================================

static Value uiElementOn(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() < 3)
    return args.empty() ? Value::makeNull() : args[0];

  auto elem = getElementFromObject(api, args[0]);
  std::string event = getStringArg(api, args, 1, "");

  if (elem && !event.empty()) {
    auto cbId = api.registerCallback(args[2]);
    elem->on(event, [&api, cbId]() {
      api.invokeCallback(cbId);
      api.releaseCallback(cbId);
    });
  }

  return args[0];
}

// ============================================================================
// Styling
// ============================================================================

static Value uiElementStyle(const VMApi &api, const std::vector<Value> &args) {
if (args.size() < 3) {
  return args.empty() ? Value::makeNull() : args[0];
}

    auto elem = getElementFromObject(api, args[0]);
    if (elem) {
        std::string key = getStringArg(api, args, 1, "");
        std::string value = getStringArg(api, args, 2, "");
        requireUIBackend(api)->applyStyle(elem, key, ui::PropValue{value});
    }

  return args[0];
}

// ============================================================================
// Input value getters/setters
// ============================================================================

static Value uiInputValue(const VMApi &api, const std::vector<Value> &args) {
if (args.empty()) {
  return Value::makeNull();
}

auto elem = getElementFromObject(api, args[0]);
if (!elem) {
  return Value::makeNull();
}

auto *backend = requireUIBackend(api);

    if (args.size() == 1) {
        return api.makeString(backend->getValue(elem));
    } else {
        backend->setValue(elem, getStringArg(api, args, 1, ""));
        return args[0];
    }
}

static Value uiTextareaValue(const VMApi &api, const std::vector<Value> &args) {
    if (args.empty())
        return Value::makeNull();

    auto elem = getElementFromObject(api, args[0]);
    if (!elem)
        return Value::makeNull();

    auto *backend = requireUIBackend(api);

    if (args.size() == 1) {
        return api.makeString(backend->getValue(elem));
    } else {
        backend->setValue(elem, getStringArg(api, args, 1, ""));
        return args[0];
    }
}

// ============================================================================
// Dialogs
// ============================================================================

static Value uiAlert(const VMApi &api, const std::vector<Value> &args) {
  std::string message = getStringArg(api, args, 0, "");
  requireUIBackend(api)->alert(message);
  return Value::makeBool(true);
}

static Value uiConfirm(const VMApi &api, const std::vector<Value> &args) {
  std::string message = getStringArg(api, args, 0, "");
  bool result = requireUIBackend(api)->confirm(message);
  return Value::makeBool(result);
}

static Value uiFilePicker(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Select file");
  std::string result = requireUIBackend(api)->filePicker(title);
  return api.makeString(result);
}

static Value uiDirPicker(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Select directory");
  std::string result = requireUIBackend(api)->dirPicker(title);
  return api.makeString(result);
}

static Value uiNotify(const VMApi &api, const std::vector<Value> &args) {
  std::string message = getStringArg(api, args, 0, "");
  std::string type = getStringArg(api, args, 1, "info");
  requireUIBackend(api)->notify(message, type);
  return Value::makeBool(true);
}

// ============================================================================
// System Tray
// ============================================================================

static Value uiTrayIcon(const VMApi &api, const std::vector<Value> &args) {
  std::string iconPath = getStringArg(api, args, 0, "");
  std::string tooltip = getStringArg(api, args, 1, "");
  requireUIBackend(api)->trayIcon(iconPath, tooltip);
  return Value::makeBool(true);
}

static Value uiTrayShow(const VMApi &api, const std::vector<Value> &args) {
    (void)args;
    requireUIBackend(api)->trayShow();
    return Value::makeBool(true);
}

static Value uiTrayHide(const VMApi &api, const std::vector<Value> &args) {
    (void)args;
    requireUIBackend(api)->trayHide();
    return Value::makeBool(true);
}

static Value uiTrayMenu(const VMApi &api, const std::vector<Value> &args) {
  auto elem = args.empty() ? nullptr : getElementFromObject(api, args[0]);
  requireUIBackend(api)->trayMenu(elem);
  return Value::makeBool(true);
}

static Value uiTrayNotify(const VMApi &api, const std::vector<Value> &args) {
  std::string title = getStringArg(api, args, 0, "Notification");
  std::string message = getStringArg(api, args, 1, "");
  std::string iconType = getStringArg(api, args, 2, "info");
  requireUIBackend(api)->trayNotify(title, message, iconType);
  return Value::makeBool(true);
}

// ============================================================================
// API Selection
// ============================================================================

static Value uiSetApi(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty())
    return Value::makeBool(false);
  std::string apiName = getStringArg(api, args, 0, "");
  bool success = host::UIManager::instance().setBackend(apiName);
  return Value::makeBool(success);
}

static Value uiGetApi(const VMApi &api) {
  return api.makeString(host::UIManager::instance().currentApiName());
}

static Value uiTransport(const VMApi &api) {
  // "native" alone does not say which transport the backend chose. A fixture
  // that cannot tell X11 from Wayland will silently pass on the wrong one.
  auto *backend = host::UIManager::instance().backend();
  if (const auto *native = dynamic_cast<const host::NativeBackend *>(backend)) {
    return api.makeString(native->usingWayland() ? "wayland" : "x11");
  }
  return api.makeString("none");
}

static Value uiIsAvailable(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty())
    return Value::makeBool(false);
  std::string apiName = getStringArg(api, args, 0, "");
  bool available = host::UIManager::instance().isBackendAvailable(apiName);
  return Value::makeBool(available);
}

// ============================================================================
// High-level dialog implementations
// ============================================================================

static Value uiShowMenu(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::vector<std::string> options;
  if (args[1].isArrayId()) {
    size_t len = api.length(args[1]);
    for (size_t i = 0; i < len; ++i) {
      options.push_back(api.toString(api.getAt(args[1], i)));
    }
  }
  bool multiSelect = args.size() > 2 ? toBool(args[2]) : false;
  std::string result = backend->showMenu(title, options, multiSelect);
  return api.makeString(result);
}

static Value uiShowContextMenu(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.empty()) return api.makeString("");
  std::vector<std::string> options;
  if (args[0].isArrayId()) {
    size_t len = api.length(args[0]);
    for (size_t i = 0; i < len; ++i) {
      options.push_back(api.toString(api.getAt(args[0], i)));
    }
  }
  std::string result = backend->showContextMenu(options);
  return api.makeString(result);
}

static Value uiShowInputDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::string prompt = getStringArg(api, args, 1, "");
  std::string defaultValue = args.size() > 2 ? getStringArg(api, args, 2, "") : "";
  std::string result = backend->showInputDialog(title, prompt, defaultValue);
  return api.makeString(result);
}

static Value uiShowPasswordDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::string prompt = getStringArg(api, args, 1, "");
  std::string result = backend->showPasswordDialog(title, prompt);
  return api.makeString(result);
}

static Value uiShowNumberDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return Value::makeDouble(0.0);
  std::string title = getStringArg(api, args, 0, "");
  std::string prompt = getStringArg(api, args, 1, "");
  double defaultValue = args.size() > 2 ? (args[2].isDouble() ? args[2].asDouble() : static_cast<double>(toInt(args[2]))) : 0.0;
  double min = args.size() > 3 ? (args[3].isDouble() ? args[3].asDouble() : static_cast<double>(toInt(args[3]))) : -1000000.0;
  double max = args.size() > 4 ? (args[4].isDouble() ? args[4].asDouble() : static_cast<double>(toInt(args[4]))) : 1000000.0;
  double step = args.size() > 5 ? (args[5].isDouble() ? args[5].asDouble() : static_cast<double>(toInt(args[5]))) : 1.0;
  double result = backend->showNumberDialog(title, prompt, defaultValue, min, max, step);
  return Value::makeDouble(result);
}

static Value uiShowFileDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::string startDir = getStringArg(api, args, 1, "");
  std::string filter = args.size() > 2 ? getStringArg(api, args, 2, "") : "";
  bool save = args.size() > 3 ? toBool(args[3]) : false;
  std::string result = backend->showFileDialog(title, startDir, filter, save);
  return api.makeString(result);
}

static Value uiShowDirectoryDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::string startDir = getStringArg(api, args, 1, "");
  std::string result = backend->showDirectoryDialog(title, startDir);
  return api.makeString(result);
}

static Value uiShowColorPicker(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return api.makeString("");
  std::string title = getStringArg(api, args, 0, "");
  std::string defaultColor = getStringArg(api, args, 1, "");
  std::string result = backend->showColorPicker(title, defaultColor);
  return api.makeString(result);
}

static Value uiShowConfirmDialog(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return Value::makeBool(false);
  std::string title = getStringArg(api, args, 0, "");
  std::string message = getStringArg(api, args, 1, "");
  bool result = backend->showConfirmDialog(title, message);
  return Value::makeBool(result);
}

static Value uiShowNotification(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return Value::makeNull();
  std::string title = getStringArg(api, args, 0, "");
  std::string message = getStringArg(api, args, 1, "");
  std::string icon = args.size() > 2 ? getStringArg(api, args, 2, "info") : "info";
  int durationMs = args.size() > 3 ? toInt(args[3]) : 0;
  backend->showNotification(title, message, icon, durationMs);
  return Value::makeNull();
}

static Value uiSetActiveWindowTransparency(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.empty()) return Value::makeBool(false);
  double opacity = args[0].isDouble() ? args[0].asDouble() : static_cast<double>(toInt(args[0]));
  bool result = backend->setActiveWindowTransparency(opacity);
  return Value::makeBool(result);
}

static Value uiSetWindowTransparencyById(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return Value::makeBool(false);
  uint64_t windowId = args[0].isInt() ? static_cast<uint64_t>(args[0].asInt()) : 0;
  double opacity = args[1].isDouble() ? args[1].asDouble() : static_cast<double>(toInt(args[1]));
  bool result = backend->setWindowTransparencyById(windowId, opacity);
  return Value::makeBool(result);
}

static Value uiSetWindowTransparencyByTitle(const VMApi &api, const std::vector<Value> &args) {
  auto *backend = requireUIBackend(api);
  if (args.size() < 2) return Value::makeBool(false);
  std::string title = getStringArg(api, args, 0, "");
  double opacity = args[1].isDouble() ? args[1].asDouble() : static_cast<double>(toInt(args[1]));
  bool result = backend->setWindowTransparencyByTitle(title, opacity);
  return Value::makeBool(result);
}

// ============================================================================
// Register UI Module
// ============================================================================

void registerUIModule(const compiler::VMApi &api) {
#ifdef HAVE_QT_EXTENSION
  // Initialize GUI thread manager for Qt event loop on dedicated thread
  // Only initialize if display is available
  auto& guiThread = havel::host::GuiThreadManager::instance();
  if (!guiThread.isRunning()) {
    bool hasDisplay = false;
    if (qgetenv("DISPLAY").size() > 0 || qgetenv("WAYLAND_DISPLAY").size() > 0) {
      hasDisplay = true;
    } else if (QGuiApplication::instance()) {
      auto* guiApp = qobject_cast<QGuiApplication*>(QGuiApplication::instance());
      if (guiApp && !guiApp->screens().isEmpty()) {
        hasDisplay = true;
      }
    }
    
    if (hasDisplay) {
      guiThread.initialize();
    }

    // Set idle callback to process VM goroutines from GUI thread
    auto& vm = api.vm();
    guiThread.setIdleCallback([&vm]() {
      if (vm.hasYieldCallback()) {
        auto cb = vm.yield_callback_;
        if (cb) cb();
      }
    });
    vm.registerShutdownCallback([&guiThread]() {
      guiThread.setIdleCallback(nullptr);
    });
  }
#endif

  // Element creation
  api.registerFunction("ui.panel",
                       [api](const std::vector<Value> &args) {
                         return uiPanel(api, args);
                       });

  api.registerFunction("ui.modal",
                       [api](const std::vector<Value> &args) {
                         return uiModal(api, args);
                       });

  api.registerFunction("ui.toggle",
                       [api](const std::vector<Value> &args) {
                         return uiToggle(api, args);
                       });

  api.registerFunction("ui.icon",
                       [api](const std::vector<Value> &args) {
                         return uiIcon(api, args);
                       });

  api.registerFunction("ui.window",
                       [api](const std::vector<Value> &args) {
                         return uiWindow(api, args);
                       });

  api.registerFunction("ui.btn",
                       [api](const std::vector<Value> &args) {
                         return uiBtn(api, args);
                       });

  api.registerFunction("ui.text",
                       [api](const std::vector<Value> &args) {
                         return uiText(api, args);
                       });

  api.registerFunction("ui.label",
                       [api](const std::vector<Value> &args) {
                         return uiLabel(api, args);
                       });

  api.registerFunction("ui.input",
                       [api](const std::vector<Value> &args) {
                         return uiInput(api, args);
                       });

  api.registerFunction("ui.textarea",
                       [api](const std::vector<Value> &args) {
                         return uiTextarea(api, args);
                       });

  api.registerFunction("ui.checkbox",
                       [api](const std::vector<Value> &args) {
                         return uiCheckbox(api, args);
                       });

  api.registerFunction("ui.slider",
                       [api](const std::vector<Value> &args) {
                         return uiSlider(api, args);
                       });

  api.registerFunction("ui.dropdown",
                       [api](const std::vector<Value> &args) {
                         return uiDropdown(api, args);
                       });

  api.registerFunction("ui.image",
                       [api](const std::vector<Value> &args) {
                         return uiImage(api, args);
                       });

  api.registerFunction("ui.divider",
                       [api](const std::vector<Value> &args) {
                         return uiDivider(api, args);
                       });

  api.registerFunction("ui.spacer",
                       [api](const std::vector<Value> &args) {
                         return uiSpacer(api, args);
                       });

  api.registerFunction("ui.progress",
                       [api](const std::vector<Value> &args) {
                         return uiProgress(api, args);
                       });

  api.registerFunction("ui.spinner",
                       [api](const std::vector<Value> &args) {
                         return uiSpinner(api, args);
                       });

  // Menu elements
  api.registerFunction("ui.menu",
                       [api](const std::vector<Value> &args) {
                         return uiMenu(api, args);
                       });

  api.registerFunction("ui.menuItem",
                       [api](const std::vector<Value> &args) {
                         return uiMenuItem(api, args);
                       });

  api.registerFunction("ui.menuSeparator",
                       [api](const std::vector<Value> &args) {
                         return uiMenuSeparator(api, args);
                       });

  // Layout containers
  api.registerFunction("ui.row",
                       [api](const std::vector<Value> &args) {
                         return uiRow(api, args);
                       });

  api.registerFunction("ui.col",
                       [api](const std::vector<Value> &args) {
                         return uiCol(api, args);
                       });

  api.registerFunction("ui.grid",
                       [api](const std::vector<Value> &args) {
                         return uiGrid(api, args);
                       });

  api.registerFunction("ui.table",
                       [api](const std::vector<Value> &args) {
                         return uiTable(api, args);
                       });

  api.registerFunction("ui.flex",
                       [api](const std::vector<Value> &args) {
                         return uiFlex(api, args);
                       });

  api.registerFunction("ui.scroll",
                       [api](const std::vector<Value> &args) {
                         return uiScroll(api, args);
                       });

  api.registerFunction("ui.canvas",
  [api](const std::vector<Value> &args) {
    return uiCanvas(api, args);
  });

  // Canvas drawing methods
  api.registerFunction("ui.canvas.line",
  [api](const std::vector<Value> &args) {
    return uiCanvasLine(api, args);
  });
  api.registerFunction("ui.canvas.rect",
  [api](const std::vector<Value> &args) {
    return uiCanvasRect(api, args);
  });
  api.registerFunction("ui.canvas.fillRect",
  [api](const std::vector<Value> &args) {
    return uiCanvasFillRect(api, args);
  });
  api.registerFunction("ui.canvas.circle",
  [api](const std::vector<Value> &args) {
    return uiCanvasCircle(api, args);
  });
  api.registerFunction("ui.canvas.fillCircle",
  [api](const std::vector<Value> &args) {
    return uiCanvasFillCircle(api, args);
  });
  api.registerFunction("ui.canvas.arc",
  [api](const std::vector<Value> &args) {
    return uiCanvasArc(api, args);
  });
  api.registerFunction("ui.canvas.text",
  [api](const std::vector<Value> &args) {
    return uiCanvasText(api, args);
  });
  api.registerFunction("ui.canvas.moveTo",
  [api](const std::vector<Value> &args) {
    return uiCanvasMoveTo(api, args);
  });
  api.registerFunction("ui.canvas.lineTo",
  [api](const std::vector<Value> &args) {
    return uiCanvasLineTo(api, args);
  });
  api.registerFunction("ui.canvas.bezier",
  [api](const std::vector<Value> &args) {
    return uiCanvasBezier(api, args);
  });
  api.registerFunction("ui.canvas.image",
  [api](const std::vector<Value> &args) {
    return uiCanvasImage(api, args);
  });
  api.registerFunction("ui.canvas.setColor",
  [api](const std::vector<Value> &args) {
    return uiCanvasSetColor(api, args);
  });
  api.registerFunction("ui.canvas.setStroke",
  [api](const std::vector<Value> &args) {
    return uiCanvasSetStroke(api, args);
  });
  api.registerFunction("ui.canvas.setFill",
  [api](const std::vector<Value> &args) {
    return uiCanvasSetFill(api, args);
  });
  api.registerFunction("ui.canvas.setLineWidth",
  [api](const std::vector<Value> &args) {
    return uiCanvasSetLineWidth(api, args);
  });
  api.registerFunction("ui.canvas.setFont",
  [api](const std::vector<Value> &args) {
    return uiCanvasSetFont(api, args);
  });
  api.registerFunction("ui.canvas.clear",
  [api](const std::vector<Value> &args) {
    return uiCanvasClear(api, args);
  });
  api.registerFunction("ui.canvas.flush",
  [api](const std::vector<Value> &args) {
    return uiCanvasFlush(api, args);
  });

  // Element methods
  api.registerFunction("ui.element.add",
                       [api](const std::vector<Value> &args) {
                         return uiElementAdd(api, args);
                       });

  api.registerFunction("ui.element.show",
                       [api](const std::vector<Value> &args) {
                         return uiElementShow(api, args);
                       });

  api.registerFunction("ui.element.hide",
                       [api](const std::vector<Value> &args) {
                         return uiElementHide(api, args);
                       });

  api.registerFunction("ui.element.close",
                       [api](const std::vector<Value> &args) {
                         return uiElementClose(api, args);
                       });

  api.registerFunction("ui.element.setTitle",
                       [api](const std::vector<Value> &args) {
                         return uiElementSetTitle(api, args);
                       });

  api.registerFunction("ui.element.setSize",
                       [api](const std::vector<Value> &args) {
                         return uiElementSetSize(api, args);
                       });

  api.registerFunction("ui.element.setPos",
                       [api](const std::vector<Value> &args) {
                         return uiElementSetPos(api, args);
                       });

  // Generic event handler
  api.registerFunction("ui.element.on",
                       [api](const std::vector<Value> &args) {
                         return uiElementOn(api, args);
                       });

  // Styling
  api.registerFunction("ui.element.style",
                       [api](const std::vector<Value> &args) {
                         return uiElementStyle(api, args);
                       });

  // Input value
  api.registerFunction("ui.input.value",
                       [api](const std::vector<Value> &args) {
                         return uiInputValue(api, args);
                       });

  api.registerFunction("ui.textarea.value",
                       [api](const std::vector<Value> &args) {
                         return uiTextareaValue(api, args);
                       });

  // Dialogs
  api.registerFunction("ui.alert",
                       [api](const std::vector<Value> &args) {
                         return uiAlert(api, args);
                       });

  api.registerFunction("ui.confirm",
                       [api](const std::vector<Value> &args) {
                         return uiConfirm(api, args);
                       });

  api.registerFunction("ui.filePicker",
                       [api](const std::vector<Value> &args) {
                         return uiFilePicker(api, args);
                       });

  api.registerFunction("ui.dirPicker",
                       [api](const std::vector<Value> &args) {
                         return uiDirPicker(api, args);
                       });

  api.registerFunction("ui.notify",
                       [api](const std::vector<Value> &args) {
                         return uiNotify(api, args);
                       });

  // System Tray
  api.registerFunction("ui.trayIcon",
                       [api](const std::vector<Value> &args) {
                         return uiTrayIcon(api, args);
                       });

    api.registerFunction("ui.trayShow",
        [api](const std::vector<Value> &args) {
            return uiTrayShow(api, args);
        });

    api.registerFunction("ui.trayHide",
        [api](const std::vector<Value> &args) {
            return uiTrayHide(api, args);
        });

  api.registerFunction("ui.trayMenu",
                       [api](const std::vector<Value> &args) {
                         return uiTrayMenu(api, args);
                       });

  api.registerFunction("ui.trayNotify",
                       [api](const std::vector<Value> &args) {
                         return uiTrayNotify(api, args);
                       });

  // API selection
  api.registerFunction("ui.setApi",
                       [api](const std::vector<Value> &args) {
                         return uiSetApi(api, args);
                       });

  api.registerFunction("ui.getApi",
                       [api](const std::vector<Value> &args) {
                         (void)args;
                         return uiGetApi(api);
                       });

  api.registerFunction("ui.transport",
                       [api](const std::vector<Value> &args) {
                         (void)args;
                         return uiTransport(api);
                       });

  api.registerFunction("ui.isAvailable",
                       [api](const std::vector<Value> &args) {
                         return uiIsAvailable(api, args);
                       });

  // High-level dialogs
  api.registerFunction("ui.showMenu",
                       [api](const std::vector<Value> &args) {
                         return uiShowMenu(api, args);
                       });

  api.registerFunction("ui.showContextMenu",
                       [api](const std::vector<Value> &args) {
                         return uiShowContextMenu(api, args);
                       });

  api.registerFunction("ui.showInputDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowInputDialog(api, args);
                       });

  api.registerFunction("ui.showPasswordDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowPasswordDialog(api, args);
                       });

  api.registerFunction("ui.showNumberDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowNumberDialog(api, args);
                       });

  api.registerFunction("ui.showFileDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowFileDialog(api, args);
                       });

  api.registerFunction("ui.showDirectoryDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowDirectoryDialog(api, args);
                       });

  api.registerFunction("ui.showColorPicker",
                       [api](const std::vector<Value> &args) {
                         return uiShowColorPicker(api, args);
                       });

  api.registerFunction("ui.showConfirmDialog",
                       [api](const std::vector<Value> &args) {
                         return uiShowConfirmDialog(api, args);
                       });

  api.registerFunction("ui.showNotification",
                       [api](const std::vector<Value> &args) {
                         return uiShowNotification(api, args);
                       });

  // Window transparency
  api.registerFunction("ui.setActiveWindowTransparency",
                       [api](const std::vector<Value> &args) {
                         return uiSetActiveWindowTransparency(api, args);
                       });

  api.registerFunction("ui.setWindowTransparencyById",
                       [api](const std::vector<Value> &args) {
                         return uiSetWindowTransparencyById(api, args);
                       });

  api.registerFunction("ui.setWindowTransparencyByTitle",
                       [api](const std::vector<Value> &args) {
                         return uiSetWindowTransparencyByTitle(api, args);
                       });

  // Register global 'ui' object
  auto uiObj = api.makeObject();

  api.setField(uiObj, "panel", api.makeFunctionRef("ui.panel"));
  api.setField(uiObj, "modal", api.makeFunctionRef("ui.modal"));
  api.setField(uiObj, "toggle", api.makeFunctionRef("ui.toggle"));
  api.setField(uiObj, "icon", api.makeFunctionRef("ui.icon"));
  api.setField(uiObj, "window", api.makeFunctionRef("ui.window"));
  api.setField(uiObj, "btn", api.makeFunctionRef("ui.btn"));
  api.setField(uiObj, "text", api.makeFunctionRef("ui.text"));
  api.setField(uiObj, "label", api.makeFunctionRef("ui.label"));
  api.setField(uiObj, "input", api.makeFunctionRef("ui.input"));
  api.setField(uiObj, "textarea", api.makeFunctionRef("ui.textarea"));
  api.setField(uiObj, "checkbox", api.makeFunctionRef("ui.checkbox"));
  api.setField(uiObj, "slider", api.makeFunctionRef("ui.slider"));
  api.setField(uiObj, "dropdown", api.makeFunctionRef("ui.dropdown"));
  api.setField(uiObj, "image", api.makeFunctionRef("ui.image"));
  api.setField(uiObj, "divider", api.makeFunctionRef("ui.divider"));
  api.setField(uiObj, "spacer", api.makeFunctionRef("ui.spacer"));
  api.setField(uiObj, "progress", api.makeFunctionRef("ui.progress"));
  api.setField(uiObj, "spinner", api.makeFunctionRef("ui.spinner"));
  api.setField(uiObj, "menu", api.makeFunctionRef("ui.menu"));
  api.setField(uiObj, "menuItem", api.makeFunctionRef("ui.menuItem"));
  api.setField(uiObj, "menuSeparator", api.makeFunctionRef("ui.menuSeparator"));
  api.setField(uiObj, "row", api.makeFunctionRef("ui.row"));
  api.setField(uiObj, "col", api.makeFunctionRef("ui.col"));
  api.setField(uiObj, "grid", api.makeFunctionRef("ui.grid"));
  api.setField(uiObj, "table", api.makeFunctionRef("ui.table"));
  api.setField(uiObj, "flex", api.makeFunctionRef("ui.flex"));
  api.setField(uiObj, "scroll", api.makeFunctionRef("ui.scroll"));
  api.setField(uiObj, "canvas", api.makeFunctionRef("ui.canvas"));
  api.setField(uiObj, "alert", api.makeFunctionRef("ui.alert"));
  api.setField(uiObj, "confirm", api.makeFunctionRef("ui.confirm"));
  api.setField(uiObj, "filePicker", api.makeFunctionRef("ui.filePicker"));
  api.setField(uiObj, "dirPicker", api.makeFunctionRef("ui.dirPicker"));
  api.setField(uiObj, "notify", api.makeFunctionRef("ui.notify"));
  api.setField(uiObj, "trayIcon", api.makeFunctionRef("ui.trayIcon"));
  api.setField(uiObj, "trayShow", api.makeFunctionRef("ui.trayShow"));
  api.setField(uiObj, "trayHide", api.makeFunctionRef("ui.trayHide"));
  api.setField(uiObj, "trayMenu", api.makeFunctionRef("ui.trayMenu"));
  api.setField(uiObj, "trayNotify", api.makeFunctionRef("ui.trayNotify"));
  api.setField(uiObj, "setApi", api.makeFunctionRef("ui.setApi"));
  api.setField(uiObj, "getApi", api.makeFunctionRef("ui.getApi"));
  api.setField(uiObj, "transport", api.makeFunctionRef("ui.transport"));
  api.setField(uiObj, "isAvailable", api.makeFunctionRef("ui.isAvailable"));
  api.setField(uiObj, "showMenu", api.makeFunctionRef("ui.showMenu"));
  api.setField(uiObj, "showContextMenu", api.makeFunctionRef("ui.showContextMenu"));
  api.setField(uiObj, "showInputDialog", api.makeFunctionRef("ui.showInputDialog"));
  api.setField(uiObj, "showPasswordDialog", api.makeFunctionRef("ui.showPasswordDialog"));
  api.setField(uiObj, "showNumberDialog", api.makeFunctionRef("ui.showNumberDialog"));
  api.setField(uiObj, "showFileDialog", api.makeFunctionRef("ui.showFileDialog"));
  api.setField(uiObj, "showDirectoryDialog", api.makeFunctionRef("ui.showDirectoryDialog"));
  api.setField(uiObj, "showColorPicker", api.makeFunctionRef("ui.showColorPicker"));
  api.setField(uiObj, "showConfirmDialog", api.makeFunctionRef("ui.showConfirmDialog"));
  api.setField(uiObj, "showNotification", api.makeFunctionRef("ui.showNotification"));
  api.setField(uiObj, "setActiveWindowTransparency", api.makeFunctionRef("ui.setActiveWindowTransparency"));
  api.setField(uiObj, "setWindowTransparencyById", api.makeFunctionRef("ui.setWindowTransparencyById"));
  api.setField(uiObj, "setWindowTransparencyByTitle", api.makeFunctionRef("ui.setWindowTransparencyByTitle"));

  api.setGlobal("ui", uiObj);
}

} // namespace havel::modules

#ifdef HAVEL_MODULE_PLUGIN
#include "c/ModulePlugin.h"

HAVEL_MODULE_PLUGIN_IMPL(ui, "1.0.0", "UI module",
    havel::modules::registerUIModule(*api);
)
#endif
