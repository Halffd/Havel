---
title: "UI Module"
description: "Build native windows and widget trees with imperative calls or declarative ui blocks."
---

# UI Module

```hv
use ui
```

The `ui` module creates windows, layouts, controls, menus, canvases, dialogs,
and tray icons. It has two calling styles:

- **Declarative**: nested `ui { ... }` blocks construct and parent a widget
  tree automatically.
- **Imperative**: call constructors such as `ui.window()` and `ui.btn()`, then
  connect them with `add()`.

A native plugin or the pure Havel implementation can provide the module. The
core constructors and declarative syntax are shared; implementation-specific
helpers are identified below.

## Declarative UI

```hv
use ui

ui {
    window("Controls", width: 640, height: 480, x: 40, y: 40) {
        column {
            text("Settings")
            button("Save", onClick: fn() { print("saved") })
            checkbox("Enabled", checked: true) {
                onChange => { print("changed") }
            }
            slider(min: 0, max: 100, value: 40)
            progress(value: 40, max: 100)
        }
    }
}
```

Each nested element is added to its parent automatically. `button` is an alias
for `btn`, and `column` is an alias for `col`.

Parentheses are optional for a single implicit argument:

```hv
ui {
    window "Demo" {
        column {
            text "Hello"
            button "Close"
        }
    }
}
```

### Named options

Inside a `ui` block, named options use `name: value` syntax:

```hv
window("Panel", x: 0, y: 0, w: output.w, h: 32) {
    row {
        icon("settings")
        spacer(size: 12)
        toggle("Dark", value: true)
    }
}
```

For `window`, named options are collected into its options object. Both `w` /
`width` and `h` / `height` are accepted. Position keys are `x` and `y`; the
native implementation also accepts `resizable`.

For other elements, named options are passed to the corresponding constructor.
For example, `slider(min: 0, max: 10, value: 5)` calls the slider constructor
with those three named parameters.

Outside a `ui` block, ordinary Havel keyword arguments use `=` rather than
`:`:

```hv
slider = ui.slider(min = 0, max = 100, value = 40)
win = ui.window("Controls", {width: 640, height: 480, x: 40, y: 40})
```

### Event handlers

Handlers can be named options or statements inside an element block:

```hv
ui {
    window("Events") {
        column {
            button("Named", onClick: fn() { print("clicked") })
            checkbox("Statement", checked: false) {
                onChange => { print("changed") }
            }
        }
    }
}
```

The leading `on` is removed and the next letter is lowercased: `onClick`
registers `click`, while `onChange` registers `change`. Statement handlers may
also use a single expression instead of a braced body.

## Constructors

| Constructor | Arguments | Purpose |
|---|---|---|
| `ui.window(title, opts)` | Title and optional options object | Top-level window |
| `ui.panel(side)` | Side, default `"left"` | Panel container |
| `ui.modal(title)` | Title, default `"Dialog"` | Modal container |
| `ui.btn(label)` | Label, default `"Button"` | Push button |
| `ui.text(content)` | Text content | Text element |
| `ui.label(content)` | Label content | Label element |
| `ui.input(placeholder)` | Placeholder text | Single-line input |
| `ui.textarea(placeholder)` | Placeholder text | Multi-line input |
| `ui.checkbox(label, checked)` | Label and initial boolean | Checkbox |
| `ui.toggle(label, value)` | Label and initial boolean | Toggle |
| `ui.slider(min, max, value)` | Defaults `0`, `100`, `0` | Numeric slider |
| `ui.dropdown(options)` | Array of options | Drop-down selector |
| `ui.image(path)` | Image path | Image element |
| `ui.icon(name)` | Icon name | Icon element |
| `ui.divider()` | None | Divider |
| `ui.spacer(size)` | Size, default `10` | Fixed spacer |
| `ui.progress(value, max)` | Defaults `0`, `100` | Progress indicator |
| `ui.spinner()` | None | Activity indicator |
| `ui.menu(title)` | Menu title | Menu container |
| `ui.menuItem(label, shortcut)` | Label and optional shortcut | Menu item |
| `ui.menuSeparator()` | None | Menu separator |
| `ui.row()` | None | Horizontal layout |
| `ui.col()` | None | Vertical layout |
| `ui.grid(cols)` | Column count, default `2` | Grid layout |
| `ui.table(rows, cols)` | Row and column counts | Table layout |
| `ui.flex(direction)` | Direction, default `"row"` | Flex layout |
| `ui.scroll()` | None | Scroll container |
| `ui.canvas(width, height)` | Explicit dimensions recommended | Drawing surface |

The pure Havel implementation also exposes `ui.button()` and `ui.column()` as
imperative aliases. Declarative code can use these aliases with either
implementation because the parser normalizes them.

## Element methods

All elements support event registration and styling:

| Method | Description |
|---|---|
| `element.on(event, handler)` | Register an event callback |
| `element.style(key, value)` | Set a native style property |
| `container.add(child)` | Append a child to a container |

Windows and other elements exposing window operations support:

| Method | Description |
|---|---|
| `window.show()` | Realize and show the window |
| `window.hide()` | Hide the window |
| `window.close()` | Close and release the window |
| `window.setTitle(title)` | Change the title |
| `window.setSize(width, height)` | Resize the window |
| `window.setPos(x, y)` | Move the window |

Inputs expose `value()` to read their current value. The pure implementation
also accepts `value(newValue)` to set it.

Element methods return the element where applicable, so calls can be chained:

```hv
win = ui.window("Demo", {w: 320, h: 200})
win.setPos(20, 30).setTitle("Updated").show()
```

The pure implementation additionally provides `listen(event, handler)`, an
alias for `on`, and `unlisten(event)`.

## Canvas drawing

Both implementations provide `line`, `rect`, `circle`, `clear`, and `flush`.
The pure implementation also provides `setPen(r, g, b, width)` and `fill(x, y)`.

The native canvas additionally exposes `fillRect`, `fillCircle`, `arc`, `text`,
`moveTo`, `lineTo`, `bezier`, `image`, `setColor`, `setStroke`, `setFill`,
`setLineWidth`, and `setFont`.

## Dialogs, notifications, and tray

Common functions:

| Function | Description |
|---|---|
| `ui.alert(message)` | Show an alert |
| `ui.confirm(message)` | Ask for confirmation; returns a boolean |
| `ui.filePicker(title)` | Choose a file |
| `ui.dirPicker(title)` | Choose a directory |
| `ui.notify(message, type)` | Show a notification |
| `ui.trayIcon(path, tooltip)` | Configure the tray icon |
| `ui.trayShow()` / `ui.trayHide()` | Show or hide the tray icon |
| `ui.trayMenu(menuId)` | Attach a tray menu |
| `ui.trayNotify(title, message, iconType)` | Show a tray notification |

The native implementation also provides `showMenu`, `showContextMenu`,
`showInputDialog`, `showPasswordDialog`, `showNumberDialog`, `showFileDialog`,
`showDirectoryDialog`, `showColorPicker`, `showConfirmDialog`, and
`showNotification`.

## Backend selection and lifecycle

```hv
if ui.isAvailable("native") {
    ui.setApi("native")
    print(ui.getApi())
}
```

- `ui.isAvailable(name)` reports whether a named backend is available.
- `ui.getApi()` returns the active backend name.
- `ui.setApi(name)` selects `"qt"`, `"gtk"`, `"imgui"`, `"native"`, or
  `"auto"`.

On Linux, `"native"` is a built-in Xlib backend. It creates real X11 windows,
renders the element tree, dispatches widget events, and draws canvases without
loading Qt, GTK, ImGui, or a toolkit plugin. Automatic backend selection falls
back to it when no toolkit backend is available. It still requires an X11
display. Command-line sessions can select it with `--ui native`. Builds using
`ENABLE_HEADLESS=ON` omit it along with the graphical toolkit backends.

The pure Havel implementation additionally exposes `init(toolkitName)`,
`run()`, `quit(code)`, `pump(timeoutMs)`, and `shutdown()` for explicit backend
initialization and event-loop control.

When `HAVEL_HEADLESS=1`, pure UI initialization returns `false` rather than
loading a graphical toolkit.

## Styling and component helpers

The pure Havel implementation includes a small virtual-node and styling layer:

| Function | Description |
|---|---|
| `ui.addStylesheet(cssText)` | Parse and add CSS rules |
| `ui.addStylesheetFile(path)` | Load CSS rules from a file |
| `ui.resolveStyles(element)` | Compute styles for an element |
| `ui.defineStyle(name, base, variants)` | Define a reusable style |
| `ui.context()` | Create a component context |
| `ui.component(fn, props, children)` | Create a component descriptor |
| `ui.widget(class, props, children)` | Create a widget descriptor |
| `ui.mount(descriptor, ctx)` | Expand, render, and show a component tree |
| `ui.render(vdom)` | Render a virtual-node tree |
| `ui.applyProps(element, node)` | Apply virtual-node props to an element |

---

**Previous:** [Window Module](/stdlib/window)
**Next:** [Brightness Module →](/stdlib/brightness)
