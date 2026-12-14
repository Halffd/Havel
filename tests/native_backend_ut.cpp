// NativeBackend integration tests against a private Xvfb display.
// No live user display, toolkit, or input device is touched.

#include <gtest/gtest.h>

#include "host/ui/NativeBackend.hpp"
#include "x11.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <sys/wait.h>

namespace {

class NativeBackendTest : public testing::Test {
protected:
  void SetUp() override {
    if (const char *value = std::getenv("DISPLAY")) {
      oldDisplay_ = value;
      hadDisplay_ = true;
    }
    if (const char *value = std::getenv("HAVEL_NATIVE_DISPLAY")) {
      oldNativeDisplay_ = value;
      hadNativeDisplay_ = true;
    }
    if (const char *value = std::getenv("HAVEL_HEADLESS")) {
      oldHeadless_ = value;
      hadHeadless_ = true;
    }
    unsetenv("HAVEL_HEADLESS");

    int displayFd[2];
    ASSERT_EQ(pipe(displayFd), 0);
    xvfb_ = fork();
    if (xvfb_ < 0) {
      close(displayFd[0]);
      close(displayFd[1]);
      FAIL() << "fork failed";
      return;
    }
    if (xvfb_ == 0) {
      close(displayFd[0]);
      std::string fd = std::to_string(displayFd[1]);
      execlp("Xvfb", "Xvfb", "-displayfd", fd.c_str(), "-screen", "0",
             "640x480x24", "-nolisten", "tcp", static_cast<char *>(nullptr));
      _exit(127);
    }

    close(displayFd[1]);
    // Xvfb writes its chosen display number once it has bound a socket. It logs
    // socket-probe diagnostics to stderr first, which are not failures, so wait
    // for a complete numeric token rather than trusting the first byte.
    std::string published;
    auto hasCompleteNumber = [](const std::string &text) {
      // Xvfb writes "<digits>\n" - the terminator is not a failure. Accept a
      // run of digits optionally followed by whitespace, and require at least
      // one digit so an empty or purely-whitespace read never counts.
      std::size_t start = text.find_first_not_of(" \t\r\n");
      if (start == std::string::npos) return false;
      const std::string trimmed = text.substr(start);
      if (trimmed.empty()) return false;
      for (char c : trimmed) {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') break;
        if (c < '0' || c > '9') return false;
      }
      return std::strtol(trimmed.c_str(), nullptr, 10) > 0;
    };
    for (int attempt = 0; attempt < 400 && !hasCompleteNumber(published);
         ++attempt) {
      pollfd ready{displayFd[0], POLLIN, 0};
      int polled = poll(&ready, 1, 100);
      if (polled < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (polled == 0) continue;
      char chunk[32];
      ssize_t count = read(displayFd[0], chunk, sizeof(chunk));
      if (count <= 0) break;
      published.append(chunk, static_cast<std::size_t>(count));
    }
    close(displayFd[0]);
    if (!hasCompleteNumber(published)) {
      stopXvfb();
      FAIL() << "Xvfb did not publish a display number (read '" << published
             << "')";
      return;
    }
    std::size_t start = published.find_first_not_of(" \t\r\n");
    long number = std::strtol(published.c_str() + start, nullptr, 10);
    if (number <= 0) {
      stopXvfb();
      FAIL() << "Xvfb published a non-positive display number: " << number;
      return;
    }
    displayName_ = ":" + std::to_string(number);
    display_ = XOpenDisplay(displayName_.c_str());
    if (!display_) {
      stopXvfb();
      FAIL() << "Cannot connect to private Xvfb on " << displayName_;
      return;
    }
    ASSERT_EQ(setenv("DISPLAY", displayName_.c_str(), 1), 0);
    // Pin the display for the backend so it provably uses this fixture's
    // server rather than whatever the ambient environment inherits.
    ASSERT_EQ(setenv("HAVEL_NATIVE_DISPLAY", displayName_.c_str(), 1), 0);
  }

  void TearDown() override {
    if (display_) {
      XCloseDisplay(display_);
      display_ = nullptr;
    }
    stopXvfb();
    unsetenv("HAVEL_NATIVE_DISPLAY");
    if (hadDisplay_) {
      setenv("DISPLAY", oldDisplay_.c_str(), 1);
    } else {
      unsetenv("DISPLAY");
    }
    if (hadNativeDisplay_) {
      setenv("HAVEL_NATIVE_DISPLAY", oldNativeDisplay_.c_str(), 1);
    } else {
      unsetenv("HAVEL_NATIVE_DISPLAY");
    }
    if (hadHeadless_) {
      setenv("HAVEL_HEADLESS", oldHeadless_.c_str(), 1);
    } else {
      unsetenv("HAVEL_HEADLESS");
    }
  }

  void stopXvfb() {
    if (xvfb_ > 0) {
      kill(xvfb_, SIGTERM);
      int status = 0;
      waitpid(xvfb_, &status, 0);
      xvfb_ = -1;
    }
  }

  // Synthetic pointer input, delivered exactly as the real event loop sees it.
  void sendFocusChange(Window xid, Window other, bool gain) {
    XFocusChangeEvent event{};
    event.type = gain ? x11::XFocusIn : x11::XFocusOut;
    event.display = display_;
    event.window = xid;
    // NotifyNormal=0, NotifyNone=7: stable protocol constants. include/x11.h
    // withholds the notify macros (they collide with the toolkit headers), so
    // the values are spelled directly rather than through the absent names.
    event.mode = 0;
    event.detail = 7;
    (void)other;
    ASSERT_NE(XSendEvent(display_, xid, x11::XTrue, FocusChangeMask,
                         reinterpret_cast<XEvent *>(&event)), 0);
    XFlush(display_);
  }

  void sendConfigure(Window xid, int width, int height) {
    XConfigureEvent event{};
    event.type = x11::XConfigureNotify;
    event.display = display_;
    event.event = xid;
    event.window = xid;
    event.above = x11::XNone;
    event.x = 0;
    event.y = 0;
    event.width = width;
    event.height = height;
    event.border_width = 0;
    event.override_redirect = x11::XFalse;
    ASSERT_NE(XSendEvent(display_, xid, x11::XTrue,
                         x11::XStructureNotifyMask,
                         reinterpret_cast<XEvent *>(&event)), 0);
    XFlush(display_);
  }

  // The keycode is looked up through the display so the backend's XLookupKeysym
  // resolves the same symbol the server would report for that physical key.
  void sendKey(Window xid, char key, bool press) {
    XKeyEvent event{};
    event.type = press ? x11::XKeyPress : x11::XKeyRelease;
    event.display = display_;
    event.window = xid;
    event.root = DefaultRootWindow(display_);
    event.subwindow = x11::XNone;
    event.time = x11::XCurrentTime;
    event.x = 1;
    event.y = 1;
    event.x_root = 1;
    event.y_root = 1;
    event.state = 0;
    event.keycode = XKeysymToKeycode(display_, static_cast<KeySym>(key));
    event.same_screen = x11::XTrue;
    ASSERT_NE(XSendEvent(display_, xid, x11::XTrue,
                         press ? x11::XKeyPressMask : x11::XKeyReleaseMask,
                         reinterpret_cast<XEvent *>(&event)), 0);
    XFlush(display_);
  }

  void sendMotion(Window xid, int x, int y) {
    XMotionEvent event{};
    event.type = x11::XMotionNotify;
    event.display = display_;
    event.window = xid;
    event.root = DefaultRootWindow(display_);
    event.subwindow = x11::XNone;
    event.time = x11::XCurrentTime;
    event.x = x;
    event.y = y;
    event.x_root = x;
    event.y_root = y;
    event.state = 0;
    event.same_screen = x11::XTrue;
    ASSERT_NE(XSendEvent(display_, xid, x11::XTrue, x11::XPointerMotionMask,
                         reinterpret_cast<XEvent *>(&event)), 0);
    XFlush(display_);
  }

  void sendButton(Window xid, int x, int y, unsigned int button, bool press) {
    XButtonEvent event{};
    event.type = press ? x11::XButtonPress : x11::XButtonRelease;
    event.display = display_;
    event.window = xid;
    event.root = DefaultRootWindow(display_);
    event.subwindow = x11::XNone;
    event.time = x11::XCurrentTime;
    event.x = x;
    event.y = y;
    event.x_root = x;
    event.y_root = y;
    event.state = 0;
    event.button = button;
    event.same_screen = x11::XTrue;
    ASSERT_NE(XSendEvent(display_, xid, x11::XTrue,
                          press ? x11::XButtonPressMask : x11::XButtonReleaseMask,
                          reinterpret_cast<XEvent *>(&event)), 0);
    XFlush(display_);
  }

  Display *display_ = nullptr;
  pid_t xvfb_ = -1;
  std::string displayName_;
  std::string oldDisplay_;
  std::string oldNativeDisplay_;
  std::string oldHeadless_;
  bool hadDisplay_ = false;
  bool hadNativeDisplay_ = false;
  bool hadHeadless_ = false;
};

TEST_F(NativeBackendTest, WindowLifecycleUsesRealX11Window) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());

  auto window = backend.window("Native test");
  window->set("x", static_cast<int64_t>(11));
  window->set("y", static_cast<int64_t>(17));
  window->set("width", static_cast<int64_t>(320));
  window->set("height", static_cast<int64_t>(200));
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  ASSERT_NE(window->nativeHandle, nullptr);
  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  char *title = nullptr;
  ASSERT_NE(XFetchName(display_, xid, &title), 0);
  ASSERT_NE(title, nullptr);
  EXPECT_STREQ(title, "Native test");
  XFree(title);

  XWindowAttributes attributes{};
  ASSERT_NE(XGetWindowAttributes(display_, xid, &attributes), 0);
  EXPECT_EQ(attributes.width, 320);
  EXPECT_EQ(attributes.height, 200);
  EXPECT_EQ(attributes.x, 11);
  EXPECT_EQ(attributes.y, 17);
  EXPECT_TRUE(backend.hasActiveWindows());

  backend.close(window);
  backend.pumpEvents(10);
  EXPECT_FALSE(backend.hasActiveWindows());
  backend.shutdown();
}

TEST_F(NativeBackendTest, ButtonClickDispatchesElementCallback) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());

  auto window = backend.window("Events");
  auto column = backend.col();
  auto button = backend.btn("Run");
  window->add(column);
  column->add(button);
  bool clicked = false;
  button->on("click", [&clicked] { clicked = true; });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  std::array<XButtonEvent, 2> events{};
  events[0].type = x11::XButtonPress;
  events[1].type = x11::XButtonRelease;
  for (auto &event : events) {
    event.display = display_;
    event.window = xid;
    event.root = DefaultRootWindow(display_);
    event.subwindow = x11::XNone;
    event.time = x11::XCurrentTime;
    event.x = 16;
    event.y = 16;
    event.x_root = 16;
    event.y_root = 16;
    event.state = 0;
    event.button = Button1;
    event.same_screen = x11::XTrue;
  }
  ASSERT_NE(XSendEvent(display_, xid, x11::XTrue, x11::XButtonPressMask,
                       reinterpret_cast<XEvent *>(&events[0])), 0);
  ASSERT_NE(XSendEvent(display_, xid, x11::XTrue, x11::XButtonReleaseMask,
                       reinterpret_cast<XEvent *>(&events[1])), 0);
  XFlush(display_);

  for (int attempt = 0; attempt < 20 && !clicked; ++attempt) {
    backend.pumpEvents(5);
  }
  EXPECT_TRUE(clicked);
  backend.close(window);
  backend.shutdown();
}

TEST_F(NativeBackendTest, InputValueRoundTrips) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto input = backend.input("placeholder");
  EXPECT_EQ(backend.getValue(input), "");
  backend.setValue(input, "native value");
  EXPECT_EQ(backend.getValue(input), "native value");
  backend.shutdown();
}

TEST_F(NativeBackendTest, CanvasLineDrawsPixels) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Canvas");
  window->set("width", static_cast<int64_t>(160));
  window->set("height", static_cast<int64_t>(120));
  auto canvas = backend.canvas(120, 80);
  window->add(canvas);
  backend.canvasSetPen(canvas, 255, 0, 0, 1);
  backend.canvasDrawLine(canvas, 0, 0, 119, 79);
  backend.realize(window);
  backend.show(window);
  backend.canvasFlush(canvas);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  XImage *image = XGetImage(display_, xid, 0, 0, 160, 120, AllPlanes, ZPixmap);
  ASSERT_NE(image, nullptr);
  bool foundRed = false;
  for (int y = 0; y < 120 && !foundRed; ++y) {
    for (int x = 0; x < 160 && !foundRed; ++x) {
      unsigned long pixel = XGetPixel(image, x, y);
      foundRed = (pixel & 0xff0000UL) != 0 &&
                 (pixel & 0x00ff00UL) == 0 && (pixel & 0x0000ffUL) == 0;
    }
  }
  XDestroyImage(image);
  EXPECT_TRUE(foundRed);
  backend.close(window);
  backend.shutdown();
}

// Motion must reach the element under the pointer, not only a pressed slider.
TEST_F(NativeBackendTest, MotionDispatchesMousemoveToHoveredElement) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Motion");
  auto canvas = backend.canvas(80, 80);
  window->add(canvas);
  int moves = 0;
  canvas->on("mousemove", [&moves](int, int) { ++moves; });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  const auto rects = backend.debugRects(window);
  ASSERT_FALSE(rects.empty());
  const auto &target = rects.front().second;
  sendMotion(xid, target.x + 1, target.y + 1);
  for (int attempt = 0; attempt < 20 && moves == 0; ++attempt)
    backend.pumpEvents(5);
  EXPECT_GT(moves, 0);
  backend.close(window);
  backend.shutdown();
}

// enter/leave come from the same hover tracking, so they must be one-shot per
// boundary crossing rather than re-fired on every motion.
TEST_F(NativeBackendTest, HoverDispatchesEnterAndLeaveOncePerBoundary) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Hover");
  auto row = backend.row();
  auto first = backend.btn("One");
  auto second = backend.btn("Two");
  window->add(row);
  row->add(first);
  row->add(second);
  int enters = 0;
  int leaves = 0;
  first->on("enter", [&enters] { ++enters; });
  first->on("leave", [&leaves] { ++leaves; });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  // Aim at the first button's real laid-out rect: the rects include container
  // (non-leaf) rects that hitTest never returns, so match the element by id.
  const auto rects = backend.debugRects(window);
  ASSERT_FALSE(rects.empty());
  const havel::host::NativeBackend::Rect *target = nullptr;
  for (const auto &[id, rect] : rects) {
    if (id == first->id) target = &rect;
  }
  if (!target) target = &rects.back().second;
  ASSERT_TRUE(target->w > 0 && target->h > 0);
  // Onto the first button: enter once.
  sendMotion(xid, target->x + 1, target->y + 1);
  // Repeat motion inside it: no further enter/leave.
  sendMotion(xid, target->x + 2, target->y + 2);
  // Off both buttons: leave once.
  sendMotion(xid, target->x + target->w + 60, target->y + target->h + 60);
  for (int attempt = 0; attempt < 20 && (enters == 0 || leaves == 0); ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(enters, 1);
  EXPECT_EQ(leaves, 1);
  backend.close(window);
  backend.shutdown();
}

// Button4/Button5 are vertical scroll; they must not be treated as clicks.
TEST_F(NativeBackendTest, ScrollButtonsDispatchScrollEvent) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Scroll");
  auto canvas = backend.canvas(80, 80);
  window->add(canvas);
  int ups = 0;
  int downs = 0;
  canvas->on("scroll", [&ups, &downs](const std::string &direction) {
    if (direction == "-1") ++ups;
    else if (direction == "1") ++downs;
  });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  sendButton(xid, 10, 10, Button4, true);
  sendButton(xid, 10, 10, Button4, false);
  sendButton(xid, 10, 10, Button5, true);
  sendButton(xid, 10, 10, Button5, false);
  for (int attempt = 0; attempt < 20 && (ups == 0 || downs == 0); ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(ups, 1);
  EXPECT_EQ(downs, 1);
  backend.close(window);
  backend.shutdown();
}

// An element with no handler for an event must not break the others, and a
// handler registered under a different name must not fire.
TEST_F(NativeBackendTest, UnhandledEventsAreSilentlyDropped) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Unhandled");
  auto column = backend.col();
  auto button = backend.btn("Run");
  auto bystander = backend.btn("Bystander");
  window->add(column);
  column->add(button);
  column->add(bystander);
  int bystanderClicks = 0;
  bystander->on("click", [&bystanderClicks] { ++bystanderClicks; });
  // button hears motion but NOT click; its rect is where the click lands.
  button->on("mousemove", [](int, int) {});
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  // Click the button directly.
  sendButton(xid, 16, 16, Button1, true);
  sendButton(xid, 16, 16, Button1, false);
  for (int attempt = 0; attempt < 20; ++attempt) backend.pumpEvents(5);
  EXPECT_EQ(bystanderClicks, 0);
  backend.close(window);
  backend.shutdown();
}

// XFocusIn/XFocusOut are the window-level focus events. Both edges must fire:
// gaining focus on one window and losing it on the other, or a script that
// dims on blur never sees the un-dim.
TEST_F(NativeBackendTest, WindowFocusAndBlurDispatchBothEdges) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto first = backend.window("First");
  auto second = backend.window("Second");
  int focusCount = 0;
  int blurCount = 0;
  first->on("focus", [&focusCount] { ++focusCount; });
  first->on("blur", [&blurCount] { ++blurCount; });
  backend.realize(first);
  backend.realize(second);
  backend.show(first);
  backend.show(second);
  backend.pumpEvents(10);

  auto firstXid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(first->nativeHandle));
  auto secondXid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(second->nativeHandle));
  sendFocusChange(firstXid, secondXid, true);
  for (int attempt = 0; attempt < 20 && focusCount == 0; ++attempt)
    backend.pumpEvents(5);
  sendFocusChange(firstXid, secondXid, false);
  for (int attempt = 0; attempt < 20 && blurCount == 0; ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(focusCount, 1);
  EXPECT_EQ(blurCount, 1);
  backend.close(first);
  backend.close(second);
  backend.shutdown();
}

// A release must be observable. The backend previously returned before emitting
// anything for !pressed, so a keyup handler was dead code.
TEST_F(NativeBackendTest, KeyReleaseIsNotSwallowed) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Keys");
  auto input = backend.input("type");
  window->add(input);
  int downs = 0;
  int ups = 0;
  input->on("keydown", [&downs](const std::string &) { ++downs; });
  input->on("keyup", [&ups](const std::string &) { ++ups; });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  // A key only reaches a focused element; click into the field first, exactly
  // as a user does, so the backend's focus bookkeeping has run.
  const auto rects = backend.debugRects(window);
  ASSERT_FALSE(rects.empty());
  const auto &field = rects.front().second;
  sendButton(xid, field.x + field.w / 2, field.y + field.h / 2, Button1, true);
  sendButton(xid, field.x + field.w / 2, field.y + field.h / 2, Button1, false);
  for (int attempt = 0; attempt < 20; ++attempt) backend.pumpEvents(5);
  sendKey(xid, 'a', true);
  sendKey(xid, 'a', false);
  backend.pumpEvents(10);
  for (int attempt = 0; attempt < 20 && (downs == 0 || ups == 0); ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(downs, 1);
  EXPECT_EQ(ups, 1);
  // The press must still edit the text; the release must not.
  EXPECT_EQ(backend.getValue(input), "a");
  sendKey(xid, 'b', true);
  sendKey(xid, 'b', false);
  for (int attempt = 0; attempt < 20; ++attempt) backend.pumpEvents(5);
  EXPECT_EQ(backend.getValue(input), "ab");
  backend.close(window);
  backend.shutdown();
}

// XConfigureNotify drives resize. A compositor-side resize must reach the
// script, which is how a layout that recomputes on window size learns.
TEST_F(NativeBackendTest, ConfigureResizeDispatchesResizeEvent) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  auto window = backend.window("Resize");
  window->set("width", static_cast<int64_t>(200));
  window->set("height", static_cast<int64_t>(150));
  int resizes = 0;
  window->on("resize", [&resizes] { ++resizes; });
  backend.realize(window);
  backend.show(window);
  backend.pumpEvents(10);

  auto xid = static_cast<Window>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  sendConfigure(xid, 320, 260);
  for (int attempt = 0; attempt < 20 && resizes == 0; ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(resizes, 1);
  // The new size must reach the native window too, not only the event.
  XWindowAttributes attributes{};
  ASSERT_NE(XGetWindowAttributes(display_, xid, &attributes), 0);
  EXPECT_EQ(attributes.width, 320);
  EXPECT_EQ(attributes.height, 260);
  backend.close(window);
  backend.shutdown();
}

} // namespace
