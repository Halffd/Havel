#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace havel::host {

class WaylandClient {
public:
  struct Surface {
    uint32_t id = 0;
    int width = 1;
    int height = 1;
    bool configured = false;
    bool visible = false;
    std::vector<uint32_t> pixels; // XRGB8888, width * height
  };

  struct Callbacks {
    std::function<void(uint32_t id, int width, int height)> configure;
    std::function<void(uint32_t id)> close;
    // Window-level focus and pointer-exit. The compositor owns both, so the
    // X11 XFocusIn/XFocusOut/XLeaveNotify equivalents arrive here.
    std::function<void(uint32_t id)> enter;
    std::function<void(uint32_t id)> leave;
    std::function<void(uint32_t id, int x, int y, unsigned button,
                       bool pressed)>
        button;
    std::function<void(uint32_t id, int x, int y)> motion;
    std::function<void(uint32_t id, int x, int y, int direction)> scroll;
    std::function<void(uint32_t id, uint32_t keysym, bool pressed,
                       const std::string &utf8)>
        key;
  };

  explicit WaylandClient(Callbacks callbacks);
  ~WaylandClient();

  WaylandClient(const WaylandClient &) = delete;
  WaylandClient &operator=(const WaylandClient &) = delete;

  bool initialize();
  bool isAvailable() const;
  std::shared_ptr<Surface> createSurface(const std::string &title, int width,
                                         int height);
  void destroySurface(uint32_t id);
  void show(uint32_t id);
  void hide(uint32_t id);
  void present(Surface &surface);
  void pumpEvents(int timeoutMs);
  int fd() const;

  // Synthetic input, driven through the same dispatch cores the protocol
  // listeners call. A headless compositor cannot inject input: it binds no
  // virtual-pointer/virtual-keyboard global and its wlroots seat exposes no
  // notify entry point, so there is nothing to synthesize wire events against.
  // Routing a harness through these keeps it on the production code path -
  // surface guards, button mapping, xkb translation - instead of letting it
  // fork into a second implementation that can drift.
  void injectPointerEnter(uint32_t id, int x, int y);
  void injectPointerLeave(uint32_t id);
  void injectPointerMotion(uint32_t id, int x, int y);
  void injectPointerButton(uint32_t id, uint32_t button, bool pressed);
  void injectPointerScroll(uint32_t id, int direction);
  void injectKeyboardEnter(uint32_t id);
  void injectKeyboardLeave(uint32_t id);
  void injectKey(uint32_t id, uint32_t key, bool pressed);
  // A compositor-side resize, i.e. the opposite end of configure.
  void injectConfigure(uint32_t id, int width, int height);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace havel::host
