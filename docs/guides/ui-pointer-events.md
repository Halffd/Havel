# UI pointer and key events

How mouse position, mouse buttons, and keyboard input are exposed from the
Qt-backed `ui` module, and why delivery is a poll rather than a callback.

## Shape

| Layer | Piece |
|---|---|
| Qt | `UIService::PointerEventFilter` (`src/host/ui/UIService.hpp`) |
| UIBackend | `pointerEventSeq(ElementId)` |
| Toolkit shim | `havel_ui_shim_pointer_event_seq`, `..._register_pointer_event`, `..._get_element_property_string` |
| Havel backend | `modules/ui/_backend.hv` - `pointerEventSeq`, `getElementPropertyString`, `registerPointerEvent` |
| Havel wrapper | `modules/ui/ui.hv` - `startPointerLoop`, `stopPointerLoop`, `pointerSeq`, `pointerPosition` |

## One event, one delivery

A single `PointerEventFilter` is installed per top-level window
(`UIService::pointerFilters_`). It walks the whole element subtree once per Qt
event. Installing a filter per subscribing element would re-run every handler
once per install, which is the duplication the shared filter removes.

Two more guards keep a single delivery:

- the filter never returns `true` from `eventFilter`, so Qt's own widget
  handling still runs and does not re-deliver;
- the Havel side reads one monotonic `__eventSeq` and only dispatches when it
  moves, so a poll cannot repeat an already-handled event.

## Payload

The filter writes the numeric data into element props, because a C ABI cannot
marshal a Havel closure's arguments:

| prop | meaning |
|---|---|
| `__eventX`, `__eventY` | element-relative cursor position |
| `__eventButton` | Qt::MouseButton as int |
| `__eventKey` | typed key text, falling back to the Qt::Key enum name |
| `__eventType` | event name (`mousemove`, `mousedown`, ...) |
| `__eventSeq` | monotonic per-window counter |

`ui.pointerPosition(element)` returns `{x, y}` from these props.

## Goroutine dispatch

`pointerPoll` hands the payload to the registered handlers inside `go fn()`,
so a handler that blocks (clipboard, subprocess, sleep) cannot stall the Qt
loop. The scheduler owns that dispatch rather than the Qt callback thread.

## Using it

```havel
use "ui" as ui
w = ui.window("probe", {width: 500, height: 320})
w.show()
handlers = {
  "mousemove": fn(e) { print("move " + str(e.x) + "," + str(e.y)) },
  "mousedown": fn(e) { print("down button " + str(e.button)) },
  "keydown":   fn(e) { print("key " + e.key) }
}
timer = ui.startPointerLoop(w, handlers, 16)
// ... drive the loop ...
ui.stopPointerLoop(timer)
```

Drive it with `ui.pump(ms)` from the main frame, or `ui.run()` from the script
top level.

## Known limitation

Pointer events are refused on this host's X server:

```
X11Adapter: XSelectInput for pointer events on the root window was refused
(error code 10); pointer events are not delivered, key events are
```

Error code 10 is `BadAccess`: another client already owns the root-window
pointer mask. Key events are unaffected and are the part that can be
demonstrated here. Mouse delivery works wherever the mask is grantable.

## Blocked

`startPointerLoop` currently registers its timer with `timer.setInterval`,
which frees the closure created inside a module function on the first tick.
See `docs/known-issues/timer-setinterval-module-closure-use-after-free.md`.
Until that is fixed, the helper is written but not runnable; the C++ filter,
shim exports, and Havel poll logic are all verified by build and symbol
resolution.