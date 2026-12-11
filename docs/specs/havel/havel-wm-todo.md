Alright. No fantasy roadmap. No “we’ll see later.”
This is a realistic, production-grade compositor roadmap assuming:

* wlroots base
* C++ core
* Your own scripting layer (Havel)
* You want long-term extensibility

This is the **correct dependency order** so you don’t rewrite the renderer five times.

---

# PHASE 0 — Foundation (Weeks 1–3)

## 0.1 Language & Core Structure

Choose **C++** for the compositor core.

Reason:

* RAII for wlroots object lifetimes
* Cleaner scene graph abstractions
* Easier plugin / effect system
* Future scripting integration

Structure:

```
/core
  server.cpp
  backend.cpp
  renderer.cpp
  input.cpp
  output.cpp
  client.cpp
/layout
/effects
/overlay
/havel
```

---

## 0.2 Minimal wlroots Compositor

Must support:

* Wayland backend init
* DRM / libinput
* wlr_scene
* xdg-shell
* xwayland
* multiple outputs
* keyboard + pointer
* damage tracking

Goal:
You can open:

* foot
* alacritty
* firefox (via Xwayland)

No layout system yet.
Just floating windows.

---

# PHASE 1 — Core WM Logic (Weeks 4–6)

## 1.1 Client Management

* Track clients
* Focus stack
* Raise/lower
* Destroy handling
* Output assignment

## 1.2 Layout Engine Abstraction

Define:

```cpp
class Layout {
public:
    virtual void arrange(Monitor&) = 0;
};
```

Implement:

* Floating (default)
* Basic tiling
* Monocle

Do NOT hardcode layout behavior into client code.

---

## 1.3 Workspaces

Per monitor:

```cpp
struct Workspace {
    std::vector<Client*>
    Layout* layout;
};
```

Implement:

* Workspace switching
* Moving clients between workspaces

---

## 1.4 Input System

You need:

* Keybinding registry
* Pointer bindings
* Input modes (normal, resize, move, overlay, draw)

Define:

```cpp
enum class InputMode {
    Normal,
    Move,
    Resize,
    Overlay,
    Draw
};
```

This is critical for later overlay systems.

---

# PHASE 2 — Rendering Architecture Upgrade (Weeks 7–9)

⚠️ This is where most DIY compositors fail.

You must insert a post-processing stage now.

## 2.1 Rendering Pipeline Redesign

Current:

```
Scene → Output
```

New:

```
Scene → Optional Offscreen FBO → Post Effects Chain → Output
```

Implement:

```cpp
class RenderPipeline {
public:
    void render(Output&);
};
```

Support:

* Render to framebuffer
* Custom shader passes
* Effect chaining

Even if unused yet.

---

## 2.2 Overlay System

Add a top-level scene tree:

```
root
 ├─ workspace tree
 └─ overlay tree
```

Overlay always renders above normal windows.

This will power:

* Alt-tab
* Overview
* Launcher
* Draw layer

---

## 2.3 Animation Engine (Optional but Smart)

Add basic:

* time delta tracking
* easing functions
* animation state per client

Without this, overview will look primitive.

---

# PHASE 3 — Output Control Features (Weeks 10–11)

## 3.1 Gamma / Temperature (Easy)

Use:

`wlr_output_set_gamma`

Implement:

* Per monitor brightness
* Temperature (Kelvin slider)
* Night mode scheduling (optional)

Low complexity.
High usability.

---

## 3.2 Per-Monitor Zoom (Simple Mode)

Option A:
Use output scale

Option B:
Render crop region + scale

Start simple.

---

# PHASE 4 — Overlay Features (Weeks 12–15)

## 4.1 Alt-Tab With Thumbnails

Mechanism:

* Freeze current workspace
* Create scaled preview nodes
* Render in overlay tree
* Capture keyboard input
* Animate selection

No screenshots.
Reuse scene textures.

---

## 4.2 Workspace Overview (Exposé)

New layout mode:

```cpp
class OverviewLayout : public Layout {};
```

Switch monitor layout temporarily.

* Grid layout
* Animate scale
* Mouse-select window
* Exit cleanly

---

## 4.3 Custom App Launcher

Overlay UI:

* Text input
* Desktop entry parser
* Fuzzy matching
* Spawn app

Should be scriptable in Havel.

Do NOT bake logic into C++.

---

# PHASE 5 — Post-Processing Effects (Weeks 16–18)

Now your rendering architecture pays off.

## 5.1 Full-Screen Shader Effects

Implement:

* Negative display
* Grayscale
* Contrast boost

Each effect:

```cpp
class ShaderEffect : public RenderEffect {};
```

Attach per monitor.

---

## 5.2 Magnifier Zoom

Advanced zoom:

* Cursor-centered crop
* Smooth scaling
* Optional follow mode

Requires proper FBO handling.

---

# PHASE 6 — Draw / Annotation Layer (Weeks 19–22)

Harder than it looks.

You need:

* InputMode::Draw
* Stroke storage
* Custom OpenGL draw pass
* Clear undo
* Per workspace storage

Overlay tree holds drawing canvas node.

Optional:

* Save PNG
* Fade out mode

---

# PHASE 7 — XWayland Polish (Weeks 23–24)

* Proper focus handling
* ICCCM compliance
* EWMH hints
* Override-redirect handling
* Drag-and-drop
* Clipboard managers

Test with:

* Steam
* Discord
* Electron apps

---

# PHASE 8 — Havel Integration (Parallel Development)

Expose:

* Clients
* Workspaces
* Monitor properties
* Effects
* Input bindings

Example:

```
monitor[1].zoom = 1.25
workspace[2].layout = "tiling"
effect("negative").enable()
```

You want:
Event hooks:

```
on window_create {}
on workspace_change {}
```

This makes your compositor programmable.

---

# PHASE 9 — Stability & Performance (Ongoing)

Add:

* Frame timing metrics
* FPS debug overlay
* Memory tracking
* Logging system
* Crash handler

Test:

* Multi-monitor
* High DPI
* NVIDIA (pain)
* AMD
* Intel

---

# PHASE 10 — Optional Advanced Features

If you still have energy:

* Blur with Kawase shader
* Rounded corners
* Per-window shader effects
* HDR pipeline (hard)
* Color management
* Wayland screencopy protocol
* PipeWire integration
* Remote desktop support

---

# Total Timeline (Realistic)

If part-time:

6–9 months

If obsessive 3AM coding mode:

4–6 months

If you over-engineer everything:

Infinite.

---

# Critical Design Rules

1. Never hardcode layout behavior.
2. Never special-case overlay logic.
3. Never add effects without render pipeline abstraction.
4. Separate input modes cleanly.
5. Think per-output always.

---

# Final Structure of Your Compositor

Core Systems:

* Backend
* Scene manager
* Layout engine
* Render pipeline
* Overlay system
* Effects chain
* Input manager
* Workspace manager
* Output manager
* Scripting engine

If done right:

You won’t have “a fork of dwl”.

You’ll have a programmable display engine with WM capabilities.

That’s a different class of software entirely.

Build foundations cleanly now or suffer refactors later. —










# PHASE 1 — Core WM Logic (Weeks 4–6)

## 1.1 Client Management

* Track clients
* Focus stack
* Raise/lower
* Destroy handling
* Output assignment

## 1.2 Layout Engine Abstraction

Define:

```cpp
class Layout {
public:
    virtual void arrange(Monitor&) = 0;
};
```

Implement:

* Floating (default)
* Basic tiling
* Monocle

Do NOT hardcode layout behavior into client code.

---

## 1.3 Workspaces

Per monitor:

```cpp
struct Workspace {
    std::vector<Client*>
    Layout* layout;
};
```

Implement:

* Workspace switching
* Moving clients between workspaces

---

## 1.4 Input System

You need:

* Keybinding registry
* Pointer bindings
* Input modes (normal, resize, move, overlay, draw)

Define:

```cpp
enum class InputMode {
    Normal,
    Move,
    Resize,
    Overlay,
    Draw
};
```

This is critical for later overlay systems.

---

# PHASE 2 — Rendering Architecture Upgrade (Weeks 7–9)

You must insert a post-processing stage now.

## 2.1 Rendering Pipeline Redesign

Current:

```
Scene → Output
```

New:

```
Scene → Optional Offscreen FBO → Post Effects Chain → Output
```

Implement:

```cpp
class RenderPipeline {
public:
    void render(Output&);
};
```

Support:

* Render to framebuffer
* Custom shader passes
* Effect chaining

Even if unused yet.

---

## 2.2 Overlay System

Add a top-level scene tree:

```
root
 ├─ workspace tree
 └─ overlay tree
```

Overlay always renders above normal windows.

This will power:

* Alt-tab
* Overview
* Launcher
* Draw layer

---

## 2.3 Animation Engine (Optional but Smart)

* time delta tracking
* easing functions
* animation state per client

---

# PHASE 3 — Output Control Features (Weeks 10–11)

## 3.1 Gamma / Temperature (Easy)

Use:

`wlr_output_set_gamma`

Implement:

* Per monitor brightness
* Temperature (Kelvin slider)
* Night mode scheduling (optional)

Low complexity.
High usability.

---

## 3.2 Per-Monitor Zoom

Render crop region + scale
Fullscreen mode
Follow cursor
Centered, Push or Proportional
Lens mode

## 3.3 Per-Window Zoom

---

# PHASE 4 — Overlay Features (Weeks 12–15)

## 4.1 Alt-Tab With Thumbnails

Mechanism:

* Freeze current workspace
* Create scaled preview nodes
* Render in overlay tree
* Capture keyboard input
* Animate selection
---

## 4.2 Workspace Overview (Exposé)

New layout mode:

```cpp
class OverviewLayout : public Layout {};
```

Switch monitor layout temporarily.

* Grid layout
* Animate scale
* Mouse-select window
* Exit cleanly

---

## 4.3 Custom App Launcher

Overlay UI:

* Text input
* Desktop entry parser
* Fuzzy matching
* Spawn app

Should be scriptable in Havel.

---

# PHASE 5 — Post-Processing Effects (Weeks 16–18)

Now your rendering architecture pays off.

## 5.1 Full-Screen Shader Effects

Implement:

* Negative display
* Grayscale
* Contrast boost

Each effect:

```cpp
class ShaderEffect : public RenderEffect {};
```

Attach per monitor.

---

## 5.2 Magnifier Zoom

Advanced zoom:

* Cursor-centered crop
* Smooth scaling
* Optional follow mode

Requires proper FBO handling.

---

# PHASE 6 — Draw / Annotation Layer (Weeks 19–22)

Harder than it looks.

You need:

* InputMode::Draw
* Stroke storage
* Custom OpenGL draw pass
* Clear undo
* Per workspace storage

Overlay tree holds drawing canvas node.

Optional:

* Save PNG
* Fade out mode

---

# PHASE 7 — XWayland Polish (Weeks 23–24)

* Proper focus handling
* ICCCM compliance
* EWMH hints
* Override-redirect handling
* Drag-and-drop
* Clipboard managers

Test with:

* Steam
* Discord
* Electron apps

---

# PHASE 8 — Havel Integration (Parallel Development)

Expose:

* Clients
* Workspaces
* Monitor properties
* Effects
* Input bindings
* Configuration

Do not make it from scratch, it already exists
Location: havel-lang/ (~/repos/havel-wm/havel/src/havel-lang)
Example:

```
monitor[1].zoom = 1.25
workspace[2].layout = "tiling"
effect("negative").enable()
^Up => zoomIn
^Down => zoomOut
Meta => openLauncher
!End => {
  if !workspace.empty {
    workspace.move("last")
  }
  print workspace.get
}
F if title ~ "Firefox" {
  if window.pos in monitor[2] {
    window.move(monitor[1])
  }
  window.resize("fullscreen")
}
config {
  workspace {
     count = 9
     perMonitor = false
  }
  mouse {
    sensitivity = 1.2
    scrollSpeed = 1.5
  }
  panel {
    layout = [launcher, windowList, split, cpuUsage, ramUsage, netUsage, storage, tray, clock, showDesktop]
    autoHide = true
  }
  monitor {
    [HDMI-A-1, 1920x1080@75, 1366x0, 1.2, primary]
    [DVI-D-1, 1366x768@60, 0x312, 1.1]
    [DP-1, 2566x2160@144, rightOf(monitor[1]), 1.1]
  }
  zoom.increment = 0.1
}
```

You want:
Event hooks:

```
on window_create {
  window.setTheme("dark")
  if window.group == "terminal" {
    window.tiling(true)
  }
}
on workspace_change {
  workspace.wallpaper = wallpapers[workspace.current]
}
```

This makes your compositor programmable.

---

# PHASE 9 — Stability & Performance 

Add:

* Frame timing metrics
* FPS debug overlay
* Memory tracking
* Logging system
* Crash handler
---

# PHASE 10 — Advanced Features
* Blur with Kawase shader
* Rounded corners
* Per-window shader effects
* HDR pipeline (hard)
* Color management
* Wayland screencopy protocol
* PipeWire integration
* Remote desktop support
# Critical Design Rules

1. Never hardcode layout behavior.
2. Never special-case overlay logic.
3. Never add effects without render pipeline abstraction.
4. Separate input modes cleanly.
5. Think per-output always.

---

# Final Structure of Your Compositor

Core Systems:

* Backend
* Scene manager
* Layout engine
* Render pipeline
* Overlay system
* Effects chain
* Input manager
* Workspace manager
* Output manager
* Scripting engine


