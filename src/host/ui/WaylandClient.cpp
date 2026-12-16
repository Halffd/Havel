#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "WaylandClient.hpp"

#include "xdg-shell-client-protocol.h"

#include <linux/input-event-codes.h>
#include <poll.h>
// glibc used to ship <sys/memfd.h>; current Arch/musl moved memfd_create
// into <sys/mman.h> (with _GNU_SOURCE, defined above). Guard for both.
#if defined(__has_include)
#if __has_include(<sys/memfd.h>)
#include <sys/memfd.h>
#endif
#endif
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace havel::host {

struct WaylandClient::Impl {
  struct SurfaceData;

  struct Buffer {
    wl_buffer *handle = nullptr;
    void *data = nullptr;
    size_t size = 0;
    int width = 0;
    int height = 0;
    bool busy = false;
    bool retired = false;
    SurfaceData *owner = nullptr;
  };

  struct SurfaceData : std::enable_shared_from_this<SurfaceData> {
    SurfaceData(Impl *owner, std::shared_ptr<Surface> surface)
        : owner(owner), surface(std::move(surface)),
          pendingWidth(this->surface->width),
          pendingHeight(this->surface->height) {}

    ~SurfaceData() { destroy(); }

    void destroy();
    void applyPendingSize();
    void cleanupRetiredBuffers();
    Buffer *createBuffer(int width, int height);

    Impl *owner;
    std::shared_ptr<Surface> surface;
    wl_surface *wlSurface = nullptr;
    xdg_surface *xdgSurface = nullptr;
    xdg_toplevel *xdgToplevel = nullptr;
    std::vector<std::unique_ptr<Buffer>> buffers;
    int pendingWidth;
    int pendingHeight;
    bool needsPresent = true;
    bool destroyed = false;
  };

  explicit Impl(Callbacks callbacks) : callbacks(std::move(callbacks)) {}
  ~Impl() { shutdown(); }

  bool initialize() {
    if (available)
      return true;

    const char *headless = std::getenv("HAVEL_HEADLESS");
    if (headless && std::strcmp(headless, "1") == 0)
      return false;

    display = wl_display_connect(nullptr);
    if (!display)
      return false;

    xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    registry = wl_display_get_registry(display);
    if (!registry) {
      shutdown();
      return false;
    }

    wl_registry_add_listener(registry, &registryListener, this);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !wmBase) {
      shutdown();
      return false;
    }

    available = true;
    return true;
  }

  void shutdown() {
    available = false;

    for (auto &entry : surfaces)
      entry.second->destroy();
    surfaces.clear();

    destroySeat();

    if (registry) {
      wl_registry_destroy(registry);
      registry = nullptr;
    }
    if (wmBase) {
      xdg_wm_base_destroy(wmBase);
      wmBase = nullptr;
    }
    if (shm) {
      wl_shm_destroy(shm);
      shm = nullptr;
    }
    if (compositor) {
      wl_compositor_destroy(compositor);
      compositor = nullptr;
    }
    if (xkbContext) {
      xkb_context_unref(xkbContext);
      xkbContext = nullptr;
    }
    if (display) {
      // Drain every pending event before the connection goes away. Disconnecting
      // with events still queued is a protocol error in its own right, and the
      // roundtrip is what guarantees the compositor has processed the last
      // commit (and therefore sent any releases we are about to depend on).
      wl_display_roundtrip(display);
      wl_display_disconnect(display);
      display = nullptr;
    }
  }

  void destroySeat() {
    pointerSurfaceId = 0;
    keyboardSurfaceId = 0;
    seatGlobal = 0;

    if (keyboard) {
      wl_keyboard_destroy(keyboard);
      keyboard = nullptr;
    }
    if (pointer) {
      wl_pointer_destroy(pointer);
      pointer = nullptr;
    }
    if (seat) {
      wl_seat_destroy(seat);
      seat = nullptr;
    }
    if (xkbState) {
      xkb_state_unref(xkbState);
      xkbState = nullptr;
    }
    if (xkbKeymap) {
      xkb_keymap_unref(xkbKeymap);
      xkbKeymap = nullptr;
    }
  }

  std::shared_ptr<SurfaceData> findSurface(wl_surface *surface) const {
    for (const auto &entry : surfaces) {
      if (entry.second->wlSurface == surface)
        return entry.second;
    }
    return {};
  }

  SurfaceData *findSurface(uint32_t id) const {
    const auto it = surfaces.find(id);
    return it == surfaces.end() ? nullptr : it->second.get();
  }

  std::shared_ptr<Surface> createSurface(const std::string &title, int width,
                                         int height) {
    if (!available)
      return {};

    auto surface = std::make_shared<Surface>();
    surface->width = std::max(1, width);
    surface->height = std::max(1, height);
    surface->pixels.assign(
        static_cast<size_t>(surface->width) * static_cast<size_t>(surface->height),
        0);

    auto data = std::make_shared<SurfaceData>(this, surface);
    data->wlSurface = wl_compositor_create_surface(compositor);
    if (!data->wlSurface)
      return {};

    surface->id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(data->wlSurface));
    wl_surface_set_user_data(data->wlSurface, data.get());

    data->xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, data->wlSurface);
    if (!data->xdgSurface)
      return {};
    xdg_surface_add_listener(data->xdgSurface, &xdgSurfaceListener, data.get());

    data->xdgToplevel = xdg_surface_get_toplevel(data->xdgSurface);
    if (!data->xdgToplevel)
      return {};
    xdg_toplevel_add_listener(data->xdgToplevel, &xdgToplevelListener,
                              data.get());
    xdg_toplevel_set_title(data->xdgToplevel, title.c_str());
    xdg_toplevel_set_app_id(data->xdgToplevel, "havel");

    // The first xdg_surface commit must not have a buffer attached.
    wl_surface_commit(data->wlSurface);
    surfaces.emplace(surface->id, data);
    wl_display_flush(display);
    return surface;
  }

  void destroySurface(uint32_t id) {
    const auto it = surfaces.find(id);
    if (it == surfaces.end())
      return;

    auto data = it->second;
    surfaces.erase(it);
    data->destroy();
    if (display)
      wl_display_flush(display);
  }

  void show(uint32_t id) {
    auto *data = findSurface(id);
    if (!data || data->destroyed)
      return;

    data->surface->visible = true;
    if (data->surface->configured) {
      data->needsPresent = true;
      present(*data);
    } else if (display) {
      wl_display_flush(display);
    }
  }

  void hide(uint32_t id) {
    auto *data = findSurface(id);
    if (!data || data->destroyed)
      return;

    data->surface->visible = false;
    data->needsPresent = false;
    wl_surface_attach(data->wlSurface, nullptr, 0, 0);
    wl_surface_commit(data->wlSurface);
    if (display)
      wl_display_flush(display);
  }

  static void destroyBuffer(Buffer *buffer) {
    if (!buffer)
      return;
    buffer->owner = nullptr;
    // Detach the listener BEFORE destroying the proxy. libwayland fires the
    // release event for a wl_buffer from its own dispatch; with the listener
    // still attached, that callback runs against freed user data and the
    // client then issues a request on a destroyed proxy, which the compositor
    // reports as "invalid object N".
    if (buffer->handle) {
      wl_buffer_set_user_data(buffer->handle, nullptr);
      wl_buffer_destroy(buffer->handle);
      buffer->handle = nullptr;
    }
    if (buffer->data) {
      munmap(buffer->data, buffer->size);
      buffer->data = nullptr;
    }
  }

  void present(Surface &surface) {
    auto *data = findSurface(surface.id);
    if (!data || data->surface.get() != &surface)
      return;
    present(*data);
  }

  void present(SurfaceData &data) {
    Surface &surface = *data.surface;
    if (data.destroyed || !surface.configured || !surface.visible ||
        surface.width <= 0 || surface.height <= 0)
      return;

    const size_t pixelCount = static_cast<size_t>(surface.width) *
                              static_cast<size_t>(surface.height);
    if (surface.pixels.size() != pixelCount)
      surface.pixels.resize(pixelCount, 0);

    for (const auto &buffer : data.buffers) {
      if (!buffer->retired &&
          (buffer->width != surface.width || buffer->height != surface.height))
        buffer->retired = true;
    }
    data.cleanupRetiredBuffers();

    Buffer *selected = nullptr;
    for (const auto &buffer : data.buffers) {
      if (!buffer->busy && !buffer->retired &&
          buffer->width == surface.width && buffer->height == surface.height) {
        selected = buffer.get();
        break;
      }
    }
    if (!selected)
      selected = data.createBuffer(surface.width, surface.height);
    if (!selected)
      return;

    std::memcpy(selected->data, surface.pixels.data(), pixelCount * sizeof(uint32_t));
    selected->busy = true;
    wl_surface_attach(data.wlSurface, selected->handle, 0, 0);
    wl_surface_damage(data.wlSurface, 0, 0, surface.width, surface.height);
    wl_surface_commit(data.wlSurface);
    data.needsPresent = false;
    wl_display_flush(display);
  }

  void pumpEvents(int timeoutMs) {
    if (!display)
      return;

    if (wl_display_flush(display) < 0 && errno != EAGAIN)
      return;

    const int dispatched = wl_display_dispatch_pending(display);
    if (dispatched < 0)
      return;
    if (dispatched > 0) {
      wl_display_flush(display);
      return;
    }

    while (wl_display_prepare_read(display) != 0) {
      if (wl_display_dispatch_pending(display) < 0)
        return;
    }

    short events = POLLIN;
    if (wl_display_flush(display) < 0) {
      if (errno == EAGAIN)
        events |= POLLOUT;
      else {
        wl_display_cancel_read(display);
        return;
      }
    }

    pollfd descriptor{};
    descriptor.fd = wl_display_get_fd(display);
    descriptor.events = events;
    const int result = poll(&descriptor, 1, std::max(0, timeoutMs));

    if (result > 0 && (descriptor.revents & POLLIN)) {
      if (wl_display_read_events(display) < 0) {
        wl_display_dispatch_pending(display);
        return;
      }
    } else {
      wl_display_cancel_read(display);
    }

    wl_display_dispatch_pending(display);
    wl_display_flush(display);
  }

  static void registryGlobal(void *userData, wl_registry *registry,
                             uint32_t name, const char *interface,
                             uint32_t version) {
    auto &self = *static_cast<Impl *>(userData);
    // xdg_wm_base's ping/pong protocol exists since version 1, but binding it
    // at version 1 makes the compositor enforce the version-1 event set with
    // no way to negotiate higher, and wl_registry_bind with a version HIGHER
    // than advertised is a protocol error. Bind each interface at the version
    // this client was implemented against, capped by what the compositor offers.
    const uint32_t bindVersion = std::min(version, 1u);

    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
      if (!self.compositor) {
        self.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, bindVersion));
      }
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
      if (!self.shm) {
        self.shm = static_cast<wl_shm *>(
            wl_registry_bind(registry, name, &wl_shm_interface, bindVersion));
      }
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
      if (!self.wmBase) {
        self.wmBase = static_cast<xdg_wm_base *>(
            wl_registry_bind(registry, name, &xdg_wm_base_interface, bindVersion));
        if (self.wmBase)
          xdg_wm_base_add_listener(self.wmBase, &wmBaseListener, &self);
      }
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
      if (!self.seat) {
        self.seat = static_cast<wl_seat *>(
            wl_registry_bind(registry, name, &wl_seat_interface, bindVersion));
        if (self.seat) {
          self.seatGlobal = name;
          wl_seat_add_listener(self.seat, &seatListener, &self);
        }
      }
    }
  }

  static void registryGlobalRemove(void *userData, wl_registry *, uint32_t name) {
    auto &self = *static_cast<Impl *>(userData);
    if (name == self.seatGlobal)
      self.destroySeat();
  }

  static void wmBasePing(void *, xdg_wm_base *wmBase, uint32_t serial) {
    xdg_wm_base_pong(wmBase, serial);
  }

  static void xdgSurfaceConfigure(void *userData, xdg_surface *,
                                  uint32_t serial) {
    auto *raw = static_cast<SurfaceData *>(userData);
    auto data = raw->shared_from_this();
    if (data->destroyed)
      return;

    xdg_surface_ack_configure(data->xdgSurface, serial);
    data->applyPendingSize();
    data->surface->configured = true;
    data->needsPresent = true;

    auto &owner = *data->owner;
    if (owner.callbacks.configure) {
      owner.callbacks.configure(data->surface->id, data->surface->width,
                                data->surface->height);
    }
    if (!data->destroyed && data->surface->visible && data->needsPresent)
      owner.present(*data);
  }

  static void toplevelConfigure(void *userData, xdg_toplevel *, int32_t width,
                                int32_t height, wl_array *) {
    auto &data = *static_cast<SurfaceData *>(userData);
    if (width > 0)
      data.pendingWidth = width;
    if (height > 0)
      data.pendingHeight = height;
  }

  static void toplevelClose(void *userData, xdg_toplevel *) {
    auto *raw = static_cast<SurfaceData *>(userData);
    auto data = raw->shared_from_this();
    if (!data->destroyed && data->owner->callbacks.close)
      data->owner->callbacks.close(data->surface->id);
  }

  static void bufferRelease(void *userData, wl_buffer *) {
    // userData is nullptr whenever destroyBuffer() detached the listener, which
    // is the only case where the buffer is being torn down. Dereferencing it
    // unconditionally is a null-pointer crash, so bail out here.
    if (!userData)
      return;
    auto *buffer = static_cast<Buffer *>(userData);
    buffer->busy = false;
    if (buffer->retired && buffer->owner)
      buffer->owner->cleanupRetiredBuffers();
  }

  static void seatCapabilities(void *userData, wl_seat *seat,
                               uint32_t capabilities) {
    auto &self = *static_cast<Impl *>(userData);

    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !self.pointer) {
      self.pointer = wl_seat_get_pointer(seat);
      if (self.pointer)
        wl_pointer_add_listener(self.pointer, &pointerListener, &self);
    } else if (!(capabilities & WL_SEAT_CAPABILITY_POINTER) && self.pointer) {
      wl_pointer_destroy(self.pointer);
      self.pointer = nullptr;
      self.pointerSurfaceId = 0;
    }

    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !self.keyboard) {
      self.keyboard = wl_seat_get_keyboard(seat);
      if (self.keyboard)
        wl_keyboard_add_listener(self.keyboard, &keyboardListener, &self);
    } else if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && self.keyboard) {
      wl_keyboard_destroy(self.keyboard);
      self.keyboard = nullptr;
      self.keyboardSurfaceId = 0;
    }
  }

  // Dispatch cores. The protocol listeners below are thin shims that translate
  // wire arguments into these, so synthetic input exercises exactly the same
  // path - including the client-side pointer/keyboard surface guards - rather
  // than a parallel code path that could drift from it.
  void dispatchPointerEnter(uint32_t surfaceId, int x, int y) {
    if (findSurface(surfaceId) == nullptr)
      return;
    pointerSurfaceId = surfaceId;
    pointerX = x;
    pointerY = y;
    if (callbacks.motion)
      callbacks.motion(surfaceId, x, y);
  }

  void dispatchPointerLeave(uint32_t surfaceId) {
    if (findSurface(surfaceId) == nullptr || pointerSurfaceId != surfaceId)
      return;
    pointerSurfaceId = 0;
    // The pointer is gone, so no further motion can fire. Deliver the leave
    // here; waiting for a hit-test miss never happens once the pointer is out.
    if (callbacks.leave)
      callbacks.leave(surfaceId);
  }

  void dispatchPointerMotion(uint32_t surfaceId, int x, int y) {
    auto *data = findSurface(surfaceId);
    if (data == nullptr)
      return;
    pointerX = x;
    pointerY = y;
    if (callbacks.motion)
      callbacks.motion(data->surface->id, x, y);
  }

  void dispatchPointerButton(uint32_t surfaceId, int x, int y, uint32_t button,
                             uint32_t state) {
    auto *data = findSurface(surfaceId);
    if (data == nullptr || !callbacks.button)
      return;

    unsigned mappedButton = 0;
    switch (button) {
    case BTN_LEFT:
      mappedButton = 1;
      break;
    case BTN_RIGHT:
      mappedButton = 3;
      break;
    case BTN_MIDDLE:
      mappedButton = 2;
      break;
    default:
      return;
    }

    callbacks.button(data->surface->id, x, y, mappedButton,
                     state == WL_POINTER_BUTTON_STATE_PRESSED);
  }

  void dispatchPointerScroll(uint32_t surfaceId, int x, int y, uint32_t axis,
                             wl_fixed_t value) {
    auto *data = findSurface(surfaceId);
    if (data == nullptr || !callbacks.scroll)
      return;
    if (value == 0)
      return;
    // Vertical scroll only: the UI layer speaks in step counts, so a discrete
    // wire value of one 10px notch becomes direction -1 (up) or +1 (down).
    int steps = wl_fixed_to_int(value) / 10;
    if (steps == 0)
      steps = value > 0 ? 1 : -1;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
      return;
    callbacks.scroll(data->surface->id, x, y, steps);
  }

  void dispatchKeyboardEnter(uint32_t surfaceId) {
    if (findSurface(surfaceId) == nullptr)
      return;
    keyboardSurfaceId = surfaceId;
    if (callbacks.enter)
      callbacks.enter(surfaceId);
  }

  void dispatchKeyboardLeave(uint32_t surfaceId) {
    if (findSurface(surfaceId) == nullptr || keyboardSurfaceId != surfaceId)
      return;
    keyboardSurfaceId = 0;
    if (callbacks.leave)
      callbacks.leave(surfaceId);
  }

  void dispatchKey(uint32_t surfaceId, uint32_t key, uint32_t state) {
    auto *data = findSurface(surfaceId);
    if (data == nullptr || !callbacks.key)
      return;

    const bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    uint32_t keysym = 0;
    std::string utf8;
    if (xkbState) {
      const xkb_keycode_t keycode = key + 8;
      keysym = xkb_state_key_get_one_sym(xkbState, keycode);
      if (pressed) {
        const int size =
            xkb_state_key_get_utf8(xkbState, keycode, nullptr, 0);
        if (size > 0) {
          std::vector<char> buffer(static_cast<size_t>(size) + 1);
          if (xkb_state_key_get_utf8(xkbState, keycode, buffer.data(),
                                     buffer.size()) == size) {
            utf8.assign(buffer.data(), static_cast<size_t>(size));
          }
        }
      }
    }

    callbacks.key(data->surface->id, keysym, pressed, utf8);
  }

  static void seatName(void *, wl_seat *, const char *) {}

  static void pointerEnter(void *userData, wl_pointer *, uint32_t,
                           wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    auto &self = *static_cast<Impl *>(userData);
    auto data = self.findSurface(surface);
    if (!data)
      return;
    self.dispatchPointerEnter(data->surface->id, wl_fixed_to_int(x),
                              wl_fixed_to_int(y));
  }

  static void pointerLeave(void *userData, wl_pointer *, uint32_t,
                           wl_surface *surface) {
    auto &self = *static_cast<Impl *>(userData);
    auto data = self.findSurface(surface);
    if (!data)
      return;
    self.dispatchPointerLeave(data->surface->id);
  }

  static void pointerMotion(void *userData, wl_pointer *, uint32_t,
                            wl_fixed_t x, wl_fixed_t y) {
    auto &self = *static_cast<Impl *>(userData);
    if (self.pointerSurfaceId == 0)
      return;
    self.dispatchPointerMotion(self.pointerSurfaceId, wl_fixed_to_int(x),
                               wl_fixed_to_int(y));
  }

  static void pointerButton(void *userData, wl_pointer *, uint32_t, uint32_t,
                            uint32_t button, uint32_t state) {
    auto &self = *static_cast<Impl *>(userData);
    if (self.pointerSurfaceId == 0)
      return;
    self.dispatchPointerButton(self.pointerSurfaceId, self.pointerX,
                               self.pointerY, button, state);
  }

  static void pointerAxis(void *userData, wl_pointer *, uint32_t, uint32_t axis,
                          wl_fixed_t value) {
    auto &self = *static_cast<Impl *>(userData);
    if (self.pointerSurfaceId == 0)
      return;
    self.dispatchPointerScroll(self.pointerSurfaceId, self.pointerX,
                               self.pointerY, axis, value);
  }

  static void keyboardKeymap(void *userData, wl_keyboard *, uint32_t format,
                             int32_t fd, uint32_t size) {
    auto &self = *static_cast<Impl *>(userData);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0 ||
        !self.xkbContext) {
      close(fd);
      return;
    }

    void *mapping = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapping == MAP_FAILED) {
      close(fd);
      return;
    }

    auto *keymap = xkb_keymap_new_from_string(
        self.xkbContext, static_cast<const char *>(mapping),
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapping, size);
    close(fd);
    if (!keymap)
      return;

    xkb_state *state = xkb_state_new(keymap);
    if (!state) {
      xkb_keymap_unref(keymap);
      return;
    }

    if (self.xkbState)
      xkb_state_unref(self.xkbState);
    if (self.xkbKeymap)
      xkb_keymap_unref(self.xkbKeymap);
    self.xkbKeymap = keymap;
    self.xkbState = state;
  }

  static void keyboardEnter(void *userData, wl_keyboard *, uint32_t,
                           wl_surface *surface, wl_array *) {
    auto &self = *static_cast<Impl *>(userData);
    auto data = self.findSurface(surface);
    if (!data)
      return;
    self.dispatchKeyboardEnter(data->surface->id);
  }

  static void keyboardLeave(void *userData, wl_keyboard *, uint32_t,
                           wl_surface *surface) {
    auto &self = *static_cast<Impl *>(userData);
    auto data = self.findSurface(surface);
    if (!data)
      return;
    self.dispatchKeyboardLeave(data->surface->id);
  }

  static void keyboardKey(void *userData, wl_keyboard *, uint32_t, uint32_t,
                          uint32_t key, uint32_t state) {
    auto &self = *static_cast<Impl *>(userData);
    if (self.keyboardSurfaceId == 0)
      return;
    self.dispatchKey(self.keyboardSurfaceId, key, state);
  }

  static void keyboardModifiers(void *userData, wl_keyboard *, uint32_t,
                                uint32_t depressed, uint32_t latched,
                                uint32_t locked, uint32_t group) {
    auto &self = *static_cast<Impl *>(userData);
    if (self.xkbState) {
      xkb_state_update_mask(self.xkbState, depressed, latched, locked, 0, 0,
                            group);
    }
  }

  static void keyboardRepeatInfo(void *, wl_keyboard *, int32_t, int32_t) {}

  Callbacks callbacks;
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_compositor *compositor = nullptr;
  wl_shm *shm = nullptr;
  xdg_wm_base *wmBase = nullptr;
  wl_seat *seat = nullptr;
  wl_pointer *pointer = nullptr;
  wl_keyboard *keyboard = nullptr;
  xkb_context *xkbContext = nullptr;
  xkb_keymap *xkbKeymap = nullptr;
  xkb_state *xkbState = nullptr;
  std::unordered_map<uint32_t, std::shared_ptr<SurfaceData>> surfaces;
  uint32_t seatGlobal = 0;
  uint32_t pointerSurfaceId = 0;
  uint32_t keyboardSurfaceId = 0;
  int pointerX = 0;
  int pointerY = 0;
  bool available = false;

  static const wl_registry_listener registryListener;
  static const xdg_wm_base_listener wmBaseListener;
  static const xdg_surface_listener xdgSurfaceListener;
  static const xdg_toplevel_listener xdgToplevelListener;
  static const wl_buffer_listener bufferListener;
  static const wl_seat_listener seatListener;
  static const wl_pointer_listener pointerListener;
  static const wl_keyboard_listener keyboardListener;
};

void WaylandClient::Impl::SurfaceData::destroy() {
  if (destroyed)
    return;
  destroyed = true;
  surface->visible = false;
  surface->configured = false;

  if (owner->pointerSurfaceId == surface->id)
    owner->pointerSurfaceId = 0;
  if (owner->keyboardSurfaceId == surface->id)
    owner->keyboardSurfaceId = 0;

  // Un-attach before destroying any buffer. The compositor only sends a
  // buffer's release event once no surface references it, so destroying a
  // still-attached wl_buffer makes the in-flight release land on a proxy the
  // client already destroyed - "wl_display#1: error 0: invalid object N".
  // Committing a null attach plus a roundtrip makes the compositor drop its
  // reference first, so the releases are guaranteed to have arrived.
  if (wlSurface && !buffers.empty()) {
    wl_surface_attach(wlSurface, nullptr, 0, 0);
    wl_surface_commit(wlSurface);
    if (owner && owner->display)
      wl_display_roundtrip(owner->display);
  }
  for (const auto &buffer : buffers)
    Impl::destroyBuffer(buffer.get());
  buffers.clear();

  if (xdgToplevel) {
    xdg_toplevel_destroy(xdgToplevel);
    xdgToplevel = nullptr;
  }
  if (xdgSurface) {
    xdg_surface_destroy(xdgSurface);
    xdgSurface = nullptr;
  }
  if (wlSurface) {
    wl_surface_set_user_data(wlSurface, nullptr);
    wl_surface_destroy(wlSurface);
    wlSurface = nullptr;
  }
}

void WaylandClient::Impl::SurfaceData::applyPendingSize() {
  if (surface->width == pendingWidth && surface->height == pendingHeight)
    return;

  surface->width = std::max(1, pendingWidth);
  surface->height = std::max(1, pendingHeight);
  surface->pixels.assign(static_cast<size_t>(surface->width) *
                             static_cast<size_t>(surface->height),
                         0);
  for (const auto &buffer : buffers)
    buffer->retired = true;
  cleanupRetiredBuffers();
}

void WaylandClient::Impl::SurfaceData::cleanupRetiredBuffers() {
  for (auto it = buffers.begin(); it != buffers.end();) {
    Buffer *buffer = it->get();
    if (buffer->retired && !buffer->busy) {
      Impl::destroyBuffer(buffer);
      it = buffers.erase(it);
    } else {
      ++it;
    }
  }
}

WaylandClient::Impl::Buffer *
WaylandClient::Impl::SurfaceData::createBuffer(int width, int height) {
  if (!owner->shm || width <= 0 || height <= 0 || width > INT_MAX / 4)
    return nullptr;

  const int stride = width * 4;
  const size_t size = static_cast<size_t>(stride) * static_cast<size_t>(height);
  if (size == 0 || size > static_cast<size_t>(INT_MAX))
    return nullptr;

  const int fd = memfd_create("havel-wayland", MFD_CLOEXEC);
  if (fd < 0)
    return nullptr;
  if (ftruncate(fd, static_cast<off_t>(size)) < 0) {
    close(fd);
    return nullptr;
  }

  void *pixels = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    close(fd);
    return nullptr;
  }

  wl_shm_pool *pool =
      wl_shm_create_pool(owner->shm, fd, static_cast<int32_t>(size));
  close(fd);
  if (!pool) {
    munmap(pixels, size);
    return nullptr;
  }

  wl_buffer *handle = wl_shm_pool_create_buffer(
      pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  if (!handle) {
    munmap(pixels, size);
    return nullptr;
  }

  auto buffer = std::make_unique<Buffer>();
  buffer->handle = handle;
  buffer->data = pixels;
  buffer->size = size;
  buffer->width = width;
  buffer->height = height;
  buffer->owner = this;
  wl_buffer_add_listener(handle, &Impl::bufferListener, buffer.get());
  buffers.push_back(std::move(buffer));
  return buffers.back().get();
}

const wl_registry_listener WaylandClient::Impl::registryListener = {
    WaylandClient::Impl::registryGlobal,
    WaylandClient::Impl::registryGlobalRemove,
};

const xdg_wm_base_listener WaylandClient::Impl::wmBaseListener = {
    WaylandClient::Impl::wmBasePing,
};

const xdg_surface_listener WaylandClient::Impl::xdgSurfaceListener = {
    WaylandClient::Impl::xdgSurfaceConfigure,
};

const xdg_toplevel_listener WaylandClient::Impl::xdgToplevelListener = {
    WaylandClient::Impl::toplevelConfigure,
    WaylandClient::Impl::toplevelClose,
};

const wl_buffer_listener WaylandClient::Impl::bufferListener = {
    WaylandClient::Impl::bufferRelease,
};

const wl_seat_listener WaylandClient::Impl::seatListener = {
    WaylandClient::Impl::seatCapabilities,
    WaylandClient::Impl::seatName,
};

const wl_pointer_listener WaylandClient::Impl::pointerListener = {
    WaylandClient::Impl::pointerEnter, WaylandClient::Impl::pointerLeave,
    WaylandClient::Impl::pointerMotion, WaylandClient::Impl::pointerButton,
    WaylandClient::Impl::pointerAxis,
};

const wl_keyboard_listener WaylandClient::Impl::keyboardListener = {
    WaylandClient::Impl::keyboardKeymap, WaylandClient::Impl::keyboardEnter,
    WaylandClient::Impl::keyboardLeave, WaylandClient::Impl::keyboardKey,
    WaylandClient::Impl::keyboardModifiers, WaylandClient::Impl::keyboardRepeatInfo,
};

WaylandClient::WaylandClient(Callbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}

WaylandClient::~WaylandClient() = default;

bool WaylandClient::initialize() { return impl_->initialize(); }

bool WaylandClient::isAvailable() const { return impl_->available; }

std::shared_ptr<WaylandClient::Surface>
WaylandClient::createSurface(const std::string &title, int width, int height) {
  return impl_->createSurface(title, width, height);
}

void WaylandClient::destroySurface(uint32_t id) { impl_->destroySurface(id); }

void WaylandClient::show(uint32_t id) { impl_->show(id); }

void WaylandClient::hide(uint32_t id) { impl_->hide(id); }

void WaylandClient::present(Surface &surface) { impl_->present(surface); }

void WaylandClient::pumpEvents(int timeoutMs) { impl_->pumpEvents(timeoutMs); }

int WaylandClient::fd() const {
  return impl_->display ? wl_display_get_fd(impl_->display) : -1;
}

void WaylandClient::injectPointerEnter(uint32_t id, int x, int y) {
  impl_->dispatchPointerEnter(id, x, y);
}

void WaylandClient::injectPointerLeave(uint32_t id) {
  impl_->dispatchPointerLeave(id);
}

void WaylandClient::injectPointerMotion(uint32_t id, int x, int y) {
  impl_->dispatchPointerMotion(id, x, y);
}

void WaylandClient::injectPointerButton(uint32_t id, uint32_t button,
                                        bool pressed) {
  uint32_t wireButton = 0;
  switch (button) {
  case 1:
    wireButton = BTN_LEFT;
    break;
  case 2:
    wireButton = BTN_MIDDLE;
    break;
  case 3:
    wireButton = BTN_RIGHT;
    break;
  default:
    return;
  }
  impl_->dispatchPointerButton(
      id, impl_->pointerX, impl_->pointerY, wireButton,
      pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
}

void WaylandClient::injectPointerScroll(uint32_t id, int direction) {
  // Direction steps are the UI-language form; a step maps back to the wire's
  // 10px notch so the translation in the dispatch core is exercised too.
  impl_->dispatchPointerScroll(id, impl_->pointerX, impl_->pointerY,
                               WL_POINTER_AXIS_VERTICAL_SCROLL,
                               wl_fixed_from_int(direction * 10));
}

void WaylandClient::injectKeyboardEnter(uint32_t id) {
  impl_->dispatchKeyboardEnter(id);
}

void WaylandClient::injectKeyboardLeave(uint32_t id) {
  impl_->dispatchKeyboardLeave(id);
}

void WaylandClient::injectKey(uint32_t id, uint32_t key, bool pressed) {
  impl_->dispatchKey(
      id, key,
      pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
}

void WaylandClient::injectConfigure(uint32_t id, int width, int height) {
  auto *data = impl_->findSurface(id);
  if (data == nullptr)
    return;
  data->pendingWidth = width > 0 ? width : data->pendingWidth;
  data->pendingHeight = height > 0 ? height : data->pendingHeight;
  data->needsPresent = true;
  if (impl_->callbacks.configure)
    impl_->callbacks.configure(id, data->pendingWidth, data->pendingHeight);
}

} // namespace havel::host
