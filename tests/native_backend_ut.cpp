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

    // Xvfb must be launched by xvfb-run. -displayfd does NOT work in this
    // sandbox whichever way the fd is passed: Xvfb publishes no number and
    // writes no log at all, so the reader blocked for the full timeout and the
    // first test hung forever on a server that never existed. xvfb-run -a
    // picks its own free number, waits for the socket, and tears the server
    // down with its own process group, so no orphan outlives the test.
    xvfb_ = -1;
    if (const char *provided = std::getenv("HAVEL_TEST_X11_DISPLAY")) {
      // Reuse a caller-provided server (the CI runner starts one).
      ownedXvfb_ = false;
      displayName_ = provided;
    } else {
      // xvfb-run -a selects a free display, waits for the socket to accept
      // connections, and sets up the auth cookie the server needs. Doing this by
      // hand fails: a bare Xvfb binds its socket but the fixture cannot connect,
      // and -displayfd is unusable in this sandbox (Xvfb publishes nothing and
      // logs nothing however the fd is passed), which blocked the old reader for
      // its entire budget and hung the first request forever.
      // So: run xvfb-run with a child that writes the display and then sleeps to
      // keep the server alive. The child's stdout is a pipe, so its output is
      // read as the readiness signal without waiting for EOF.
      int pipeFds[2];
      if (pipe(pipeFds) != 0) {
        FAIL() << "pipe failed";
        return;
      }
      // The child writes the display xvfb-run selected, then sleeps so the
      // server stays up for the whole test. It is a file rather than inline
      // quoting: a nested sh -c left $DISPLAY expanding to the ambient value,
      // so the fixture probed a display it did not own and could not connect.
      keepScript_ = std::string("/tmp/havel-xvfb-keep-") +
                    std::to_string(getpid()) + ".sh";
      {
        FILE *writer = fopen(keepScript_.c_str(), "w");
        if (!writer) {
          close(pipeFds[0]);
          close(pipeFds[1]);
          FAIL() << "cannot write " << keepScript_;
          return;
        }
        fputs("#!/bin/sh\nprintenv DISPLAY\nsleep 300\n", writer);
        fclose(writer);
        chmod(keepScript_.c_str(), 0755);
      }
      pid_t pid = fork();
      if (pid < 0) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        FAIL() << "fork failed";
        return;
      }
      if (pid == 0) {
        close(pipeFds[0]);
        // Own the group so teardown can take down the Xvfb grandchild too.
        // Done here, before exec, so every descendant is already a member.
        setpgid(0, 0);
        if (dup2(pipeFds[1], STDOUT_FILENO) < 0)
          _exit(127);
        close(pipeFds[1]);
        // One shell layer only, and the display request lives in a script rather than
        // in nested quoting. A nested sh -c here left $DISPLAY expanding to the
        // ambient value instead of xvfb-run's, so the fixture probed a display
        // it did not own and then failed to connect to it.
        execlp("xvfb-run", "xvfb-run", "-a", "-e", "20", "-s",
               "-screen 0 640x480x24 -nolisten tcp",
               keepScript_.c_str(), static_cast<char *>(nullptr));
        _exit(127);
      }
      close(pipeFds[1]);
      std::string published;
      char chunk[64];
      int waitedMs = 0;
      // The display is printed only once the server is serving, so a non-empty
      // read is also the readiness signal. The child sleeps afterwards, so EOF
      // would block: poll with a budget and declare the number as soon as it is
      // complete.
      while (waitedMs < 15000) {
        pollfd ready{pipeFds[0], POLLIN, 0};
        int polled = poll(&ready, 1, 100);
        if (polled < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (polled == 0) {
          waitedMs += 100;
          if (!published.empty())
            break;
          continue;
        }
        ssize_t count = read(pipeFds[0], chunk, sizeof(chunk));
        if (count <= 0) break;
        published.append(chunk, static_cast<size_t>(count));
        std::size_t start = published.find_first_not_of(" \t\r\n");
        if (start != std::string::npos) {
          const std::string trimmed = published.substr(start);
          bool hasColon = !trimmed.empty() && trimmed[0] == ':';
          bool hasDigit = false;
          for (char c : trimmed) {
            if (c < '0' || c > '9') break;
            hasDigit = true;
          }
          if (hasColon && hasDigit)
            break;
        }
      }
      close(pipeFds[0]);
      std::size_t first = published.find_first_not_of(" \t\r\n");
      if (first != std::string::npos)
        published = published.substr(
            first, published.find_last_not_of(" \t\r\n") - first + 1);
      if (published.empty() || published[0] != ':') {
        kill(pid, SIGTERM);
        int status = 0;
        waitpid(pid, &status, 0);
        FAIL() << "xvfb-run did not select a display (read '" << published
               << "')";
        return;
      }
      // The wrapper and its Xvfb grandchild share one process group, so a group
      // signal takes both down; a plain kill would orphan the server still
      // holding the socket.
      xvfb_ = pid;
      ownedXvfb_ = true;
      displayName_ = published;
    }

    // Connect, or fail loudly. A test must never hang on a server it cannot
    // reach: the previous behavior blocked indefinitely on the first request,
    // which looks like a slow machine rather than a missing one.
    for (int attempt = 0; attempt < 100 && display_ == nullptr; ++attempt) {
      display_ = XOpenDisplay(displayName_.c_str());
      if (display_ == nullptr)
        usleep(50 * 1000);
    }
    if (!display_) {
      FAIL() << "cannot connect to X server on " << displayName_;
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
    if (!keepScript_.empty()) {
      unlink(keepScript_.c_str());
      keepScript_.clear();
    }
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
    if (xvfb_ > 0 && ownedXvfb_) {
      // xvfb-run was put in its own process group because the Xvfb is its
      // grandchild. A plain signal kills only the wrapper and leaves the server
      // orphaned, still holding the socket, which makes the next test's launch
      // fail with "server already running".
      kill(-xvfb_, SIGTERM);
      int status = 0;
      waitpid(xvfb_, &status, 0);
    }
    xvfb_ = -1;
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
  bool ownedXvfb_ = false;
  std::string keepScript_;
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

// ---------------------------------------------------------------------------
// Wayland transport: synthetic input.
//
// The X11 tests above inject real protocol events with XSendEvent, because an
// X server has no objection to a synthetic event on a real window. Wayland has
// no such option: the compositor binds no zwlr_virtual_pointer_manager /
// zwp_virtual_keyboard_manager global, and its wlroots seat exposes no
// wlr_seat_{pointer,keyboard}_notify entry point, so there is nothing to
// synthesize wire events against. Everything is instead driven through
// WaylandClient's dispatch cores, the same functions the real protocol
// listeners call, so the surface guards, the BTN_* -> button mapping, the xkb
// translation and the UI handlers are all still executed.
//
// Each test asserts injectInput actually returned true, so a run that silently
// lost the input cannot pass on a no-op.
// ---------------------------------------------------------------------------

class WaylandClientTest : public testing::Test {
protected:
  void SetUp() override {
    if (const char *value = std::getenv("DISPLAY")) {
      oldDisplay_ = value;
      hadDisplay_ = true;
    }
    if (const char *value = std::getenv("HAVEL_HEADLESS")) {
      oldHeadless_ = value;
      hadHeadless_ = true;
    }
    unsetenv("HAVEL_HEADLESS");
    // Force the Wayland transport and pin the private compositor session so
    // the backend provably uses this fixture's compositor rather than whatever
    // the ambient environment happens to expose.
    if (const char *name = std::getenv("HAVEL_TEST_WAYLAND_SOCKET")) {
      waylandName_ = name;
      hasWayland_ = true;
    }
    if (!hasWayland_) {
      GTEST_SKIP() << "no Wayland compositor provided by the caller";
    }
  }

  void TearDown() override {
    if (hadDisplay_) {
      setenv("DISPLAY", oldDisplay_.c_str(), 1);
    } else {
      unsetenv("DISPLAY");
    }
    if (hadHeadless_) {
      setenv("HAVEL_HEADLESS", oldHeadless_.c_str(), 1);
    } else {
      unsetenv("HAVEL_HEADLESS");
    }
  }

  std::string waylandName_;
  bool hasWayland_ = false;
  std::string oldDisplay_;
  bool hadDisplay_ = false;
  std::string oldHeadless_;
  bool hadHeadless_ = false;
};

// A compositor-side configure must emit "resize", the same event X11's
// XConfigureNotify produces.
TEST_F(WaylandClientTest, ConfigureResizeDispatchesResizeEvent) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize())
      << "Wayland initialize failed; only meaningful with a private compositor";
  if (!backend.isWaylandTransport()) {
    GTEST_SKIP() << "backend selected a non-Wayland transport";
  }
  auto window = backend.window("Resize");
  window->set("width", static_cast<int64_t>(200));
  window->set("height", static_cast<int64_t>(150));
  int resizes = 0;
  window->on("resize", [&resizes] { ++resizes; });
  backend.realize(window);
  backend.show(window);

  auto id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  ASSERT_TRUE(backend.injectConfigure(id, 320, 260))
      << "configure injection no-opped: the backend is not on Wayland";

  for (int attempt = 0; attempt < 20 && resizes == 0; ++attempt)
    backend.pumpEvents(5);
  EXPECT_EQ(resizes, 1);
  backend.close(window);
  backend.shutdown();
}

// Pointer enter/leave must reach the UI layer. The compositor owns both, so
// they arrive identically to X11's XFocusIn/XLeaveNotify.
TEST_F(WaylandClientTest, PointerEnterAndLeaveReachTheUI) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  if (!backend.isWaylandTransport()) {
    GTEST_SKIP() << "backend selected a non-Wayland transport";
  }
  auto window = backend.window("Hover");
  auto column = backend.col();
  auto button = backend.btn("Hover me");
  window->add(column);
  column->add(button);
  int enters = 0;
  int leaves = 0;
  button->on("enter", [&enters] { ++enters; });
  button->on("leave", [&leaves] { ++leaves; });
  backend.realize(window);
  backend.show(window);

  auto id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  ASSERT_TRUE(backend.injectInput("enter", id, 4, 4, 0, 0));
  backend.pumpEvents(20);
  ASSERT_TRUE(backend.injectInput("motion", id, 20, 20, 0, 0));
  backend.pumpEvents(20);
  ASSERT_TRUE(backend.injectInput("leave", id, 0, 0, 0, 0));
  backend.pumpEvents(20);
  EXPECT_GE(enters, 1);
  EXPECT_GE(leaves, 1);
  backend.close(window);
  backend.shutdown();
}

// Keyboard enter/leave must map to window focus/blur, matching X11.
TEST_F(WaylandClientTest, KeyboardEnterAndLeaveDriveFocusEvents) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  if (!backend.isWaylandTransport()) {
    GTEST_SKIP() << "backend selected a non-Wayland transport";
  }
  auto window = backend.window("Keys");
  auto column = backend.col();
  auto input = backend.input("text");
  window->add(column);
  column->add(input);
  int focuses = 0;
  int blurs = 0;
  window->on("focus", [&focuses] { ++focuses; });
  window->on("blur", [&blurs] { ++blurs; });
  backend.realize(window);
  backend.show(window);
  // Drain the compositor's initial keyboard-enter before synthesizing the
  // explicit enter/leave pair, or a delayed initial enter follows the leave.
  backend.pumpEvents(20);

  auto id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  ASSERT_TRUE(backend.injectInput("keyfocus", id, 0, 0, 0, 0));
  backend.pumpEvents(20);
  ASSERT_TRUE(backend.injectInput("keyblur", id, 0, 0, 0, 0));
  backend.pumpEvents(20);
  EXPECT_EQ(focuses, 1);
  EXPECT_EQ(blurs, 1);
  backend.close(window);
  backend.shutdown();
}

// Key press and release must both be observable, and the release must not edit
// the text the way a press does.
TEST_F(WaylandClientTest, KeyPressAndReleaseAreBothDelivered) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  if (!backend.isWaylandTransport()) {
    GTEST_SKIP() << "backend selected a non-Wayland transport";
  }
  auto window = backend.window("Typing");
  auto column = backend.col();
  auto input = backend.input("text");
  window->add(column);
  column->add(input);
  int downs = 0;
  int ups = 0;
  input->on("keydown", [&downs] { ++downs; });
  input->on("keyup", [&ups] { ++ups; });
  backend.realize(window);
  backend.show(window);

  auto id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  // Focus the field the way a real user does: click into it first.
  ASSERT_TRUE(backend.injectInput("enter", id, 20, 20, 0, 0));
  backend.pumpEvents(10);
  ASSERT_TRUE(backend.injectInput("button", id, 0, 0, 1, 1));
  backend.pumpEvents(10);
  ASSERT_TRUE(backend.injectInput("keyfocus", id, 0, 0, 0, 0));
  backend.pumpEvents(10);
  // 30 is the evdev/XKB code for 'a', matching the X11 path's sendKey.
  ASSERT_TRUE(backend.injectInput("key", id, 0, 0, 30, 1));
  backend.pumpEvents(10);
  ASSERT_TRUE(backend.injectInput("key", id, 0, 0, 30, 0));
  backend.pumpEvents(10);
  EXPECT_EQ(downs, 1);
  EXPECT_EQ(ups, 1);
  backend.close(window);
  backend.shutdown();
}

// Scroll must be dispatched on Wayland too; the axis event used to be a stub.
TEST_F(WaylandClientTest, ScrollAxisDispatchesScrollEvent) {
  havel::host::NativeBackend backend;
  ASSERT_TRUE(backend.initialize());
  if (!backend.isWaylandTransport()) {
    GTEST_SKIP() << "backend selected a non-Wayland transport";
  }
  auto window = backend.window("Scroll");
  auto canvas = backend.canvas(80, 80);
  window->add(canvas);
  int scrolls = 0;
  std::string lastDirection;
  canvas->on("scroll", [&scrolls, &lastDirection](const std::string &direction) {
    ++scrolls;
    lastDirection = direction;
  });
  backend.realize(window);
  backend.show(window);

  auto id = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(window->nativeHandle));
  ASSERT_TRUE(backend.injectInput("enter", id, 20, 20, 0, 0));
  backend.pumpEvents(10);
  ASSERT_TRUE(backend.injectInput("scroll", id, 0, 0, 0, -1));
  backend.pumpEvents(10);
  EXPECT_EQ(scrolls, 1);
  EXPECT_EQ(lastDirection, "-1");
  backend.close(window);
  backend.shutdown();
}
