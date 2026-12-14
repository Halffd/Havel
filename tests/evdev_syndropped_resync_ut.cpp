// evdev SYN_DROPPED resync - the hotkeys-stop-being-detected-under-load fix.
//
// Defect: EvdevAdapter::ProcessEvent had no EV_SYN case. The kernel emits
// EV_SYN/SYN_DROPPED when the per-device evdev buffer (64 packets)
// overflows because userspace did not read fast enough - exactly what a
// starved EventListener thread under high system load produces. All
// events in the dropped window are lost, and the tracked key/modifier
// state diverges from kernel truth. Without a resync, a modifier stuck
// down (or missing) makes every subsequent combo mismatch: hotkeys stop
// being detected until a lucky press sequence repairs the state.
//
// Fix: on SYN_DROPPED, ResyncDeviceState() reads the kernel's truth via
// EVIOCGKEY and reconciles: keys we hold that the kernel released get
// synthetic releases; keys the kernel holds that we missed (press
// arrived inside the dropped window) get synthetic presses - so the
// hotkey can still fire.
//
// This test builds a REAL uinput virtual keyboard (headless-safe: no
// X server, no /dev/input grab), presses a key through it WITHOUT
// reading the events (the dropped-window shape), then runs the resync
// and asserts:
//   1. the adapter's key state now matches kernel truth (key down), and
//   2. exactly one synthetic press reached the key callback.
//
// /dev/uinput is root-only on a hardened mount, so where write access is
// unavailable the test SKIPS (never silently passes): the device-level
// reconstruction needs an injected kernel-truth press, which is a
// permission-gated environment property, not a property of the code.
//
// Mutation check: reverting ResyncDeviceState to a no-op fails
// assertion (2) and leaves key state stale.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/io/EvdevAdapter.hpp"

namespace {

// Minimal uinput virtual keyboard: KEY_A .. KEY_Z enabled.
struct UInputKeyboard {
  int ufd = -1;
  std::string eventPath;

  ~UInputKeyboard() {
    if (ufd >= 0) {
      ioctl(ufd, UI_DEV_DESTROY, nullptr);
      close(ufd);
    }
  }

  bool create() {
    ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (ufd < 0)
      return false;
    ioctl(ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(ufd, UI_SET_EVBIT, EV_SYN);
    for (int code = KEY_A; code <= KEY_Z; ++code)
      ioctl(ufd, UI_SET_KEYBIT, code);

    uinput_setup us{};
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1234;
    us.id.product = 0x5678;
    std::strncpy(us.name, "havel-test-keyboard", UINPUT_MAX_NAME_SIZE);
    if (ioctl(ufd, UI_DEV_SETUP, &us) < 0)
      return false;
    if (ioctl(ufd, UI_DEV_CREATE, nullptr) < 0)
      return false;

    // Wait for the event node to appear.
    for (int i = 0; i < 100; ++i) {
      for (const auto &p : std::vector<std::string>{
               "/dev/input/by-id/havel-test-keyboard-event-kbd"}) {
        // by-id may not exist; fall through to sysfs scan below.
        (void)p;
      }
      // Scan /sys/devices/virtual/input for our name.
      for (int dev = 0; dev < 64; ++dev) {
        std::string namePath =
            "/sys/devices/virtual/input/input" + std::to_string(dev) + "/name";
        FILE *f = fopen(namePath.c_str(), "r");
        if (!f)
          continue;
        char buf[128] = {};
        fgets(buf, sizeof(buf), f);
        fclose(f);
        if (std::strstr(buf, "havel-test-keyboard")) {
          std::string ev = "/sys/devices/virtual/input/input" +
                           std::to_string(dev) + "/event";
          // Find the event node number via the handlers line.
          std::string cls = "/sys/devices/virtual/input/input" +
                            std::to_string(dev) + "/event";
          // Try the conventional eventN symlink: /sys/class/input/eventN
          for (int evn = 0; evn < 64; ++evn) {
            std::string link =
                "/sys/class/input/event" + std::to_string(evn) + "/device";
            char resolved[256] = {};
            if (realpath(link.c_str(), resolved) &&
                std::strstr(resolved, ("input" + std::to_string(dev)).c_str())) {
              eventPath = "/dev/input/event" + std::to_string(evn);
              return true;
            }
          }
        }
      }
      usleep(20'000);
    }
    return false;
  }

  bool press(uint32_t code) {
    input_event ev{};
    gettimeofday(&ev.time, nullptr);
    ev.type = EV_KEY;
    ev.code = static_cast<uint16_t>(code);
    ev.value = 1;
    if (write(ufd, &ev, sizeof(ev)) != sizeof(ev))
      return false;
    gettimeofday(&ev.time, nullptr);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    return write(ufd, &ev, sizeof(ev)) == sizeof(ev);
  }
};

bool kernelKeyIsDown(const std::string &eventPath, uint32_t code) {
  int fd = open(eventPath.c_str(), O_RDONLY | O_NONBLOCK);
  if (fd < 0)
    return false;
  unsigned char bits[(KEY_MAX + 7) / 8] = {};
  bool down = false;
  if (ioctl(fd, EVIOCGKEY(sizeof(bits)), bits) >= 0)
    down = bits[code / 8] & (1 << (code % 8));
  close(fd);
  return down;
}

TEST(EvdevSynDroppedResync, MissedPressIsReconstructed) {
  UInputKeyboard kb;
  if (!kb.create()) {
    GTEST_SKIP() << "uinput keyboard unavailable (no write access to "
                    "/dev/uinput) - cannot inject a kernel-truth press; the "
                    "device-level reconstruction path is a permission-gated "
                    "environment test";
  }
  ASSERT_TRUE(kernelKeyIsDown(kb.eventPath, KEY_A) == false);

  auto backend = havel::CreateEvdevAdapter();
  ASSERT_NE(backend, nullptr);
  havel::InputBackend &adapter = *backend;
  ASSERT_TRUE(adapter.OpenDevice(kb.eventPath));

  // The dropped-window shape: a press happened in the kernel but our
  // reader never saw it. Drain nothing; the adapter's tracked state is
  // "up" while kernel truth is "down".
  ASSERT_TRUE(kb.press(KEY_A));
  usleep(50'000); // let the kernel process the write
  ASSERT_TRUE(kernelKeyIsDown(kb.eventPath, KEY_A));

  std::atomic<int> keyCallbacks{0};
  adapter.SetKeyDownCallback([&](uint32_t code) {
    if (code == KEY_A) {
      keyCallbacks.fetch_add(1);
    }
  });
  adapter.SetKeyUpCallback([&](uint32_t) {});

  // No events have been read: the adapter believes KEY_A is up.
  EXPECT_FALSE(adapter.GetKeyState(KEY_A));

  // Run the resync exactly as the EV_SYN/SYN_DROPPED handler does.
  adapter.ResyncDeviceStateForTest(kb.eventPath);

  // Kernel truth is "down": the adapter must now agree, and the missed
  // press must have been synthesized so the hotkey layer sees it.
  EXPECT_TRUE(adapter.GetKeyState(KEY_A));
  EXPECT_EQ(keyCallbacks.load(), 1);

  adapter.CloseDevice(kb.eventPath);
}


namespace {

struct KernelFacts {
  uint32_t missed = KEY_A;
  uint32_t stale = KEY_LEFTCTRL;
};
bool injectedTruth(uint32_t code, void *ctx) {
  auto *f = static_cast<KernelFacts *>(ctx);
  // Kernel truth after the drop: it HOLDS the missed key, and has
  // RELEASED the key we still believe is held.
  return code == f->missed;
}

} // namespace

// Device-free: drives the reconciliation with INJECTED kernel truth, so
// the logic is verified on boxes where /dev/uinput is not writable.
// Shapes covered - the two things a SYN_DROPPED window produces:
//   * a missed press the kernel holds but we never saw (KEY_A), and
//   * a stale key we believe held but the kernel released (KEY_LEFTCTRL).
// Requires no synthesized kernel event: the seam only reconciles state
// and fires callbacks, both device-independent.
TEST(EvdevSynDroppedResync, ReconciliationWithInjectedKernelTruth) {
  auto backend = havel::CreateEvdevAdapter();
  ASSERT_NE(backend, nullptr);
  havel::InputBackend &adapter = *backend;

  // Attach to any readable event device; the reconciliation touches
  // tracked state and callbacks only, never the fd.
  auto devices = adapter.EnumerateDevices();
  std::string openedPath;
  for (const auto &d : devices) {
    std::string path = d.path;
    int probe = ::open(path.c_str(), O_RDONLY);
    if (probe >= 0) {
      ::close(probe);
      openedPath = path;
      break;
    }
  }
  if (openedPath.empty()) {
    GTEST_SKIP() << "no readable input device to attach the resync to";
  }
  ASSERT_TRUE(adapter.OpenDevice(openedPath));

  KernelFacts facts{};
  std::atomic<int> seenDown{0};
  std::atomic<int> seenUp{0};
  adapter.SetKeyDownCallback([&](uint32_t code) { seenDown.fetch_add(1); });
  adapter.SetKeyUpCallback([&](uint32_t code) {
    if (code == KEY_LEFTCTRL) seenUp.fetch_add(1);
  });

  // Tracked state entering the resync: KEY_LEFTCTRL believed held
  // (kernel released it), KEY_A untracked (missed in the dropped
  // window). Inject via the key-callback path: the adapter's tracked
  // state is only reachable through events, so replay the held press of
  // the stale key through the callback first.
  adapter.SetKeyStateForTest(KEY_LEFTCTRL, true);
  ASSERT_TRUE(adapter.GetKeyState(KEY_LEFTCTRL)) << "precondition: key held";
  ASSERT_FALSE(adapter.GetKeyState(KEY_A)) << "precondition: key untracked";

  int downBefore = seenDown.load();

  // Run the resync with injected truth: kernel says KEY_A is down (the
  // missed press) and KEY_LEFTCTRL is up (the stale release).
  adapter.ResyncDeviceStateForTest(openedPath, &injectedTruth, &facts);

  // Missed press reconstructed.
  EXPECT_TRUE(adapter.GetKeyState(KEY_A));
  EXPECT_EQ(seenDown.load() - downBefore, 1);

  // Stale key released.
  EXPECT_FALSE(adapter.GetKeyState(KEY_LEFTCTRL));
  EXPECT_EQ(seenUp.load(), 1);

  adapter.CloseDevice(openedPath);
}

} // namespace
