// NativeBackend integration tests against a private Xvfb display.
// No live user display, toolkit, or input device is touched.

#include <gtest/gtest.h>

#include "host/ui/NativeBackend.hpp"
#include "x11.h"

#include <array>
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
    pollfd ready{displayFd[0], POLLIN, 0};
    if (poll(&ready, 1, 5000) != 1) {
      close(displayFd[0]);
      stopXvfb();
      FAIL() << "Xvfb did not publish a display";
      return;
    }
    char buffer[32];
    ssize_t count = read(displayFd[0], buffer, sizeof(buffer) - 1);
    close(displayFd[0]);
    if (count <= 0) {
      stopXvfb();
      FAIL() << "Xvfb displayfd was empty";
      return;
    }
    buffer[count] = '\0';
    displayName_ = ":" + std::string(buffer);
    displayName_.erase(displayName_.find_last_not_of("\r\n") + 1);
    display_ = XOpenDisplay(displayName_.c_str());
    if (!display_) {
      stopXvfb();
      FAIL() << "Cannot connect to private Xvfb";
      return;
    }
    ASSERT_EQ(setenv("DISPLAY", displayName_.c_str(), 1), 0);
  }

  void TearDown() override {
    if (display_) {
      XCloseDisplay(display_);
    }
    stopXvfb();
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

  void stopXvfb() {
    if (xvfb_ > 0) {
      int status = 0;
      kill(xvfb_, SIGTERM);
      waitpid(xvfb_, &status, 0);
      xvfb_ = -1;
    }
  }

  Display *display_ = nullptr;
  pid_t xvfb_ = -1;
  std::string displayName_;
  std::string oldDisplay_;
  std::string oldHeadless_;
  bool hadDisplay_ = false;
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

} // namespace
