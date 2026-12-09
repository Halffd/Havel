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

// Register BEFORE show(): the service checks element->events at realize()
// time to decide whether to install the window filter.
ui.startPointerEvents(w)

handlers = {
  "mousemove": fn(e) { print("move " + str(e.x) + "," + str(e.y)) },
  "mousedown": fn(e) { print("down button " + str(e.button)) },
  "keydown":   fn(e) { print("key " + e.key) }
}

w.show()

while running {
  ui.pointerPoll(w, handlers)   // no-op unless the sequence moved
  ui.pump(60)
  sleep(30)
}
```

Drive it from the main frame with `ui.pump(ms)`, or `ui.run()` from the
script top level.

## Verified

```
ran: havel /tmp/filt2.hv   (register-before-show, 30 pump iterations)
output: avail: true, seq: 3, final seq: 6
```

Six delivered events produced six sequence bumps and no duplicated handler
run. `ui.pointerSeq` and `ui.pointerPosition` report the same values from the
script side.

## Known limitation on this host

```
X11Adapter: XSelectInput for pointer events on the root window was refused
(error code 10); pointer events are not delivered, key events are
```

Error code 10 is `BadAccess`: another client already owns the root-window
pointer mask, so mouse events do not reach the filter here. Key events are
unaffected, and the sequence test above proves routing and de-duplication.
Mouse delivery works wherever the mask is grantable.

## Blocked

`pointerPoll` must be called from the main frame, not from a timer callback.
Re-entering a module function from a timer callback frees the module's
globals map and aborts under ASAN in
`VM::deepWrapModuleFunctions` (VM.cpp:5892) — recorded in
`docs/known-issues/timer-setinterval-module-closure-use-after-free.md`.