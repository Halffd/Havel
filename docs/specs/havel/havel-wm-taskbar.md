# Taskbar

> Running apps are primary.

compositor must expose:

* App IDs
* Window grouping
* Focus state
* Urgency state
* Workspace membership
* Minimize state

You can’t fake a taskbar.
It requires correct window metadata plumbing.

---

# What Order To Build

Do NOT start with visuals.

Start with data model.

---

## Phase 1 — Window Model (in compositor)
* Window list API
* Signals for create/destroy/focus
* Workspace info
* Minimize support
* App ID extraction (xdg_toplevel.app_id)

If this isn’t solid, your taskbar will glitch forever.

---

## Phase 2 — Simple Panel (Layer-Shell Client)
* Horizontal bar
* List running windows as text buttons
* Click to focus
---

## Phase 3 — Add Features

In this order:

1. Focus highlight
2. Workspace filtering
3. Urgency indicator
4. Minimize toggle
5. Pinned apps
6. Right-click menu
7. Tray
---

## Phase 4
1. Add launcher. With Search + favorites.
2. Support pinning to taskbar
3. Support panels/bars and waybar/others
4. Notifications
5. Clock and system info
6. Stub a settings window

Bottom panel
Left: launcher button
Center: running apps
Right: clock

Use Qt6 for UI
implement them at src/shell
