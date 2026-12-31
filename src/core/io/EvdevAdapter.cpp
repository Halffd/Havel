#include "InputBackend.hpp"
// For ModifierMasks: the platform-neutral modifier bit layout.
#include "IOBackend.hpp"
#include "KeyMap.hpp"
#include "UinputDevice.hpp"
#include "utils/Logger.hpp"
#include "utils/DebugFlags.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <mutex>
#include <poll.h>
#include <shared_mutex>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <thread>
#include <unistd.h>

namespace havel {

namespace {
std::atomic<EvdevAdapter *> g_active_adapter{nullptr};

// Havel's own uinput devices (UinputDevice::Setup / CreateVirtualMouse)
// always carry this vendor/product fingerprint. Reading or EVIOCGRAB'ing
// them feeds havel's forwarded events back into its own input path,
// creating a self-sustaining feedback loop (constant REL_X/REL_Y storm
// that starves the real keyboard and mouse). Name/bus filters alone are
// not sufficient: the name can be mangled while the device is still being
// created, and the bustype is BUS_USB, not BUS_VIRTUAL. Reject by
// identity on every adoption path.
bool IsHavelSynthesizedDevice(const input_id &id) {
    return id.vendor == 0x1234 &&
           (id.product == 0x5678 || id.product == 0x5679);
}

// TEST-ONLY escape hatch for the injector in tools/havel-inject.
//
// Both exclusions above (IsVirtualDevicePath and the BUS_VIRTUAL/identity
// check) exist because havel's own uinput devices would otherwise feed
// forwarded `send()`/`click()` events back into its own input path and
// self-sustain a storm. That reasoning is sound for a real desktop and must
// stay the default.
//
// But it also means no test can drive the evdev hotkey path at all: there is
// no other way to present a keyboard without physical hardware. With
// HAVEL_TEST_ALLOW_VIRTUAL_INPUT=1 a virtual keyboard is tracked like any
// other device, so the injector can exercise matching, grab transitions and
// hotkey delivery for real. Unset (the default, and every production run)
// the exclusion applies exactly as before.
//
// Only set this in a test harness, never in a user session: with havel's own
// uinput devices visible, its output events can loop back into its input
// path.
static bool VirtualInputAllowedForTest() {
  static const bool allowed = []() {
    const char *v = std::getenv("HAVEL_TEST_ALLOW_VIRTUAL_INPUT");
    return v != nullptr && v[0] == '1';
  }();
  return allowed;
}

// A uinput device always links /sys/class/input/eventN to
// /devices/virtual/input/..., regardless of the bustype/name/id its creator
// chose. Physical devices link into /devices/pci*/ or /devices/platform*/.
// This catches havel's own devices even when created by a binary predating
// the uinput_setup struct fix (mangled "rtual-device" name, garbage
// Bus=0x6168/Vendor=0x6576/Product=0x2d6c id), plus any third-party virtual
// device.
bool IsVirtualDevicePath(const std::string &path) {
    auto slash = path.find_last_of('/');
    std::string node =
        (slash == std::string::npos) ? path : path.substr(slash + 1);
    std::string link = "/sys/class/input/" + node;
    char buf[256];
    ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    return strstr(buf, "/devices/virtual/") != nullptr;
}
}

class EvdevAdapter : public InputBackend {
public:
    EvdevAdapter();
    ~EvdevAdapter() override;

    InputBackendType GetType() const override { return InputBackendType::Evdev; }
    std::string GetName() const override { return "evdev"; }

    bool Init() override;
    void Shutdown() override;

    bool IsInitialized() const override { return initialized_; }

    std::vector<DeviceInfo> EnumerateDevices() override;
    bool OpenDevice(const std::string &path) override;
    void CloseDevice(const std::string &path) override;

    bool GrabDevice(const std::string &path) override;
    void UngrabDevice(const std::string &path) override;
    void UngrabAllDevices() override;

    std::vector<int> GetInputFds() const override;
    void OnFdsReady(const std::vector<std::pair<int, short>> &ready) override;
    void RecheckDevices() override;
    void RetryFailedGrabsLocked();

    // Hotplug handling: inotify watch on /dev/input drives attach/detach.
    // RecheckDevices() remains as the polling fallback.
    void InitHotplugMonitor();
    void DrainHotplugEvents();
    bool AttachDevice(const std::string &path) override;
    void DetachDevice(const std::string &path) override;

    std::pair<int, int> GetMousePosition() const override;
    bool GetKeyState(uint32_t code) const override;
    uint32_t GetModifiers() const override;
    std::unordered_set<uint32_t> GetPressedKeys() const override;

    // Test seam for the SYN_DROPPED resync (evdev_syndropped_resync_test):
    // runs the reconciliation for the named open device exactly as the
    // EV_SYN/SYN_DROPPED handler would.
    void ResyncDeviceStateForTest(const std::string &path) override;
    void SetKeyStateForTest(uint32_t code, bool down) override {
        std::unique_lock<std::shared_mutex> lock(stateMutex_);
        keyStates_[code] = down;
        physicalKeyStates_[code] = down;
    }

    // Device-free seam with INJECTED kernel truth, so the reconciliation
    // logic is verifiable where /dev/uinput is not writable (hardened
    // CI boxes). `path` picks an open device; `kernelTruth` supplies what
    // EVIOCGKEY would have said.
    void ResyncDeviceStateForTest(const std::string &path,
                                  bool (*kernelTruth)(uint32_t, void *),
                                  void *opaque) override;

    // Hotplug test seams (evdev_hotplug_retry_test): drive attach/retry
    // without hardware. The capability hook replaces the EVIOCGBIT query
    // so a test can script "query failed" then "query succeeded"; the
    // ignore query exposes the name blacklist; MarkDeviceDeadForTest
    // simulates an unplug whose /dev/input node was never deleted (the
    // fd is closed and invalidated but the entry stays tracked).
    void SetCapabilityQueryHookForTest(
        std::function<CapabilityAnswer(const std::string &path)> hook) override {
        capabilityQueryHook_ = std::move(hook);
    }
    bool IsDeviceIgnoredForTest(const std::string &name) const override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        return ignoredNames_.count(name) != 0;
    }
    void MarkDeviceDeadForTest(const std::string &path) override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        for (auto &dev : devices_) {
            if (dev.path == path) {
                if (dev.fd >= 0) close(dev.fd);
                dev.fd = -1;
                return;
            }
        }
    }
    void SetGrabDesiredForTest(bool desired) override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        grabEnabled_ = desired;
    }
    size_t GetGrabAttemptCountForTest() const override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        return grabAttemptCountForTest_;
    }
    void RetryFailedGrabsForTest() override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        RetryFailedGrabsLocked();
    }

    bool SupportsGrab() const override { return true; }
    bool SupportsSynthesis() const override { return uinput_ != nullptr; }

    bool SendKeyEvent(uint32_t code, bool down) override;
    bool SendMouseEvent(const MouseEvent &event) override;

    // Sensitivity settings
    void SetMouseSensitivity(double sens) override;
    double GetMouseSensitivity() const override { return mouseSensitivity_; }
    void SetScrollSpeed(double speed) override;
    double GetScrollSpeed() const override { return scrollSpeed_; }

    // Key remapping (passes through to EventListener)
    void SetKeyRemap(uint32_t from, uint32_t to) override;
    void RemoveKeyRemap(uint32_t from) override;

    // Event batching for reduced syscall overhead
    void BeginBatch() override;
    void QueueEvent(int type, int code, int value) override;
    void EndBatch() override;

    // Key management
    void ReleaseAllKeys() override;
    void ReleaseAllVirtualKeys() override;
    void EmergencyReleaseAllKeys() override;

    void rebuildSignalSafeFds();
    void SignalSafeUngrabAll();

    // Input blocking
    void SetBlockInput(bool block) override;
    bool IsInputBlocked() const override { return blockInput_.load(); }

    // Emergency shutdown
    void SetEmergencyShutdownKey(uint32_t code) override;
    uint32_t GetEmergencyShutdownKey() const override { return emergencyShutdownKey_; }

    // Active input tracking
    const std::unordered_map<uint32_t, ActiveInput>& GetActiveInputs() const override { return activeInputs_; }
    std::string GetActiveInputsString() const override;

    // Modifier state
    havel::ModifierState GetModifierState() const override;
    int GetCurrentModifiersMask() const override;

    // Physical key state checking
    bool ArePhysicalKeysPressed(const std::vector<uint32_t> &keys) const override;

    // Mouse button state
    bool GetMouseButtonState(uint32_t button) const override;

    // Key down time tracking
    std::chrono::steady_clock::time_point GetKeyDownTime(uint32_t code) const override;

    // Callbacks - these feed into EventListener
    void SetKeyDownCallback(KeyCallback cb) override { keyDownCallback_ = std::move(cb); }
    void SetKeyUpCallback(KeyCallback cb) override { keyUpCallback_ = std::move(cb); }
    void SetAnyKeyPressCallback(AnyKeyPressCallback cb) override { anyKeyPressCallback_ = std::move(cb); }
    void SetMouseMovementCallback(MouseMovementCallback cb) override { mouseMovementCallback_ = std::move(cb); }
    void SetInputNotificationCallback(std::function<void()> cb) override { inputNotificationCallback_ = std::move(cb); }

    void SetInputEventCallback(std::function<void(const InputEvent &)> cb) override { inputEventCallback_ = std::move(cb); }
    void SetInputBlockCallback(std::function<bool(const InputEvent &)> cb) override { inputBlockCallback_ = std::move(cb); }

    // Combo hotkey time window
    void SetComboTimeWindow(int ms) override { comboTimeWindow_ = ms; }
    int GetComboTimeWindow() const override { return comboTimeWindow_; }

    // Wheel event tracking
    std::chrono::steady_clock::time_point GetLastWheelUpTime() const override { return lastWheelUpTime_; }
    std::chrono::steady_clock::time_point GetLastWheelDownTime() const override { return lastWheelDownTime_; }

    // Stats
    size_t GetDeviceCount() const override { return devices_.size(); }
    size_t GetGrabbedDeviceCount() const override {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        size_t count = 0;
        for (const auto &dev : devices_) {
            if (dev.grab && dev.grab->isGrabbed()) count++;
        }
        return count;
    }

private:
    // RAII wrapper for EVIOCGRAB - guarantees release on all exit paths
    // (including exceptions). Kernel also releases grab on FD close,
    // so the critical rule is: don't leak the FD into detached threads.
    class EvdevGrab {
    public:
        explicit EvdevGrab(int fd) : fd_(fd), grabbed_(false) {
            if (fd_ >= 0 && ioctl(fd_, EVIOCGRAB, 1) == 0) {
                grabbed_ = true;
            }
        }

        ~EvdevGrab() {
            if (grabbed_) {
                ioctl(fd_, EVIOCGRAB, 0);
            }
        }

        EvdevGrab(const EvdevGrab&) = delete;
        EvdevGrab& operator=(const EvdevGrab&) = delete;

        EvdevGrab(EvdevGrab&& other) noexcept
            : fd_(other.fd_), grabbed_(other.grabbed_) {
            other.fd_ = -1;
            other.grabbed_ = false;
        }

        EvdevGrab& operator=(EvdevGrab&& other) noexcept {
            if (this != &other) {
                if (grabbed_) ioctl(fd_, EVIOCGRAB, 0);
                fd_ = other.fd_;
                grabbed_ = other.grabbed_;
                other.fd_ = -1;
                other.grabbed_ = false;
            }
            return *this;
        }

        bool isGrabbed() const { return grabbed_; }
        int fd() const { return fd_; }

    private:
        int fd_;
        bool grabbed_;
    };

    struct Device {
        std::string path;
        std::string name;
        int fd = -1;
        std::unique_ptr<EvdevGrab> grab;  // RAII grab state
        uint32_t capabilities = 0;
        // True when the kernel positively answered EVIOCGBIT(0). False means
        // capabilities are UNKNOWN (transient failure), not "no keyboard".
        bool caps_known = false;
        int32_t pending_wheel_hi_res = 0;
        int32_t pending_hwheel_hi_res = 0;

        Device() = default;
        Device(Device&&) = default;
        Device& operator=(Device&&) = default;
        Device(const Device&) = delete;
        Device& operator=(const Device&) = delete;
    };

    enum Capability : uint32_t {
        CAP_KEYBOARD = 1 << 0,
        CAP_MOUSE = 1 << 1,
        CAP_TOUCHPAD = 1 << 2,
        CAP_JOYSTICK = 1 << 3,
        CAP_TABLET = 1 << 4,
    };

    void ProcessEvent(Device &dev, const input_event &ev);
    void ProcessKeyEvent(Device &dev, const input_event &ev);
    void ProcessRelativeEvent(Device &dev, const input_event &ev);
    void ProcessAbsoluteEvent(Device &dev, const input_event &ev);
    void ProcessMouseButtonEvent(Device &dev, const input_event &ev);
    void ResyncDeviceState(Device &dev, bool (*kernelTruth)(uint32_t, void *),
                           void *opaque = nullptr);
    void ResyncDeviceState(Device &dev);

    void UpdateModifiers(uint32_t code, bool down);
    void UpdateModifierState(uint32_t code, bool down);
    uint32_t RemapKey(uint32_t code, bool down);

    // Returns true only when the kernel positively answered the capability
    // query. A false return means "unknown" (device still initializing,
    // transient ENODEV/EIO under IO stall) - callers must NOT treat it as
    // "not an input device" and must NOT blacklist the device by name.
    bool QueryDeviceCapabilities(Device &dev);
    void ReleasePressedKeys(Device &dev);
    void DrainDeviceEvents(Device &dev);

    void SendUinputEvent(int type, int code, int value);
    void SendSync();

    bool SetupUinput();
    void DestroyUinput();

    bool initialized_ = false;
    std::vector<Device> devices_;
    std::unordered_set<int> grabbedFds_;
    mutable std::recursive_mutex devicesMutex_;
    mutable std::shared_mutex stateMutex_;

    // Signal-safe grabbed FD tracking: lock-free array for async-signal-safe ungrab.
    // Updated alongside grabbedFds_ under devicesMutex_, but readable without lock.
    static constexpr size_t MAX_GRABBED_FDS = 32;
    int signalSafeGrabbedFds_[MAX_GRABBED_FDS] = {};
    std::atomic<size_t> signalSafeGrabbedCount_{0};

    // Key state tracking (raw state, no hotkey logic)
    std::unordered_map<uint32_t, bool> keyStates_;
    std::unordered_map<uint32_t, bool> buttonStates_;
    std::unordered_map<uint32_t, bool> physicalKeyStates_;
    std::unordered_map<uint32_t, ActiveInput> activeInputs_;
    std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> keyDownTime_;
    havel::ModifierState modifierState_;
    uint32_t modifiers_ = 0;

    // Mouse position
    int32_t mouseX_ = 0;
    int32_t mouseY_ = 0;

    // Key remapping (for event synthesis)
    std::unordered_map<uint32_t, uint32_t> keyRemaps_;
    std::unordered_map<uint32_t, uint32_t> activeRemaps_;
    mutable std::mutex remapMutex_;

    // Sensitivity
    double mouseSensitivity_ = 1.0;
    double scrollSpeed_ = 1.0;

    // Input blocking
    std::atomic<bool> blockInput_{false};

    // Grab enabled state
    bool grabEnabled_ = false;
    size_t grabAttemptCountForTest_ = 0;
    std::function<CapabilityAnswer(const std::string &path)> capabilityQueryHook_;

    // Devices rejected as non-input (no keyboard/mouse capabilities),
    // keyed by device NAME (not path) so the same model stays rejected
    // across hotplug eventN renumbering.
    std::unordered_set<std::string> ignoredNames_;

    // inotify hotplug watch on /dev/input (hotplugFd_ < 0 when
    // unavailable; RecheckDevices still polls as a fallback)
    int hotplugFd_ = -1;
    int hotplugWatch_ = -1;

    // Emergency shutdown
    uint32_t emergencyShutdownKey_ = 0;

    // Uinput for event synthesis
    std::unique_ptr<UinputDevice> uinput_;
    std::vector<input_event> batchBuffer_;
    bool batching_ = false;
    static constexpr size_t MAX_BATCH_SIZE = 16;

    // Track pressed virtual keys
    std::unordered_set<uint32_t> pressedVirtualKeys_;

    // Wheel tracking
    std::chrono::steady_clock::time_point lastWheelUpTime_{};
    std::chrono::steady_clock::time_point lastWheelDownTime_{};

    // Combo time window (passed through)
    int comboTimeWindow_ = 0;

    // Shutdown coordination
    std::atomic<bool> running_{false};

    // Callbacks - feed to EventListener
    KeyCallback keyDownCallback_;
    KeyCallback keyUpCallback_;
    AnyKeyPressCallback anyKeyPressCallback_;
    MouseMovementCallback mouseMovementCallback_;
    std::function<void()> inputNotificationCallback_;
    std::function<void(const InputEvent &)> inputEventCallback_;
    std::function<bool(const InputEvent &)> inputBlockCallback_;
};

EvdevAdapter::EvdevAdapter() {
    g_active_adapter.store(this, std::memory_order_release);
}

EvdevAdapter::~EvdevAdapter() {
    g_active_adapter.store(nullptr, std::memory_order_release);
    Shutdown();
}

bool EvdevAdapter::Init() {
    if (initialized_) return true;

    if (!SetupUinput()) {
        warn("EvdevAdapter: uinput not available, event synthesis disabled");
    }

    InitHotplugMonitor();

    running_ = true;
    initialized_ = true;
    debug("EvdevAdapter: Initialized");
    return true;
}

void EvdevAdapter::Shutdown() {
    running_ = false;

    if (hotplugFd_ >= 0) {
        if (hotplugWatch_ >= 0) {
            inotify_rm_watch(hotplugFd_, hotplugWatch_);
            hotplugWatch_ = -1;
        }
        close(hotplugFd_);
        hotplugFd_ = -1;
    }

    ReleaseAllVirtualKeys();
    UngrabAllDevices();

    {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        for (auto &dev : devices_) {
            if (dev.fd >= 0) {
                close(dev.fd);
                dev.fd = -1;
            }
        }
        devices_.clear();
    }

    DestroyUinput();
    initialized_ = false;
}

void EvdevAdapter::InitHotplugMonitor() {
    hotplugFd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (hotplugFd_ < 0) {
        warn("EvdevAdapter: inotify_init1 failed ({}); hotplug detection falls back to polling",
             strerror(errno));
        return;
    }
    // IN_MOVED_FROM/TO because udev mks the node name-atomically.
    // IN_ATTRIB catches udev chmod/chown making a previously-unreadable
    // node openable.
    hotplugWatch_ = inotify_add_watch(hotplugFd_, "/dev/input",
        IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB);
    if (hotplugWatch_ < 0) {
        warn("EvdevAdapter: inotify_add_watch /dev/input failed ({}); hotplug detection falls back to polling",
             strerror(errno));
        close(hotplugFd_);
        hotplugFd_ = -1;
        return;
    }
    debug("EvdevAdapter: hotplug inotify watch active on /dev/input");
}

void EvdevAdapter::DrainHotplugEvents() {
    if (hotplugFd_ < 0) return;
    alignas(struct inotify_event) char buf[4096];
    for (;;) {
        ssize_t n = read(hotplugFd_, buf, sizeof(buf));
        if (n <= 0) return; // EAGAIN (non-blocking) or error - nothing pending
        const char *p = buf;
        const char *end = buf + n;
        while (p < end) {
            const auto *ev = reinterpret_cast<const struct inotify_event *>(p);
            p += sizeof(struct inotify_event) + ev->len;
            if (ev->len == 0 || strncmp(ev->name, "event", 5) != 0) continue;
            std::string path = std::string("/dev/input/") + ev->name;
            if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                DetachDevice(path);
            } else if (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB)) {
                AttachDevice(path);
            }
        }
    }
}

bool EvdevAdapter::AttachDevice(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    for (const auto &dev : devices_) {
        if (dev.path != path) continue;
        // Already tracked. A dead fd (unplug without a node delete, or a
        // hangup the poll loop has not drained yet) must not block
        // re-attachment: probe liveness and re-attach when the old entry
        // is dead instead of returning "already tracked" forever.
        if (dev.fd >= 0) {
            input_id probe{};
            if (ioctl(dev.fd, EVIOCGID, &probe) == 0 || errno != ENODEV)
                return false; // alive (or inconclusive) - genuinely tracked
        }
        DetachDevice(path); // recursive lock
        break;
    }

    // Cheap pre-filter by name (requiring enumeration): skipped devices in
    // ignoredNames_ or with no keyboard/mouse caps are never opened.
    DeviceInfo devInfo;
    {
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        if (!VirtualInputAllowedForTest() && IsVirtualDevicePath(path)) {
            close(fd);
            return false;
        }
        input_id vid{};
        if (ioctl(fd, EVIOCGID, &vid) == 0 &&
            ((!VirtualInputAllowedForTest() &&
              (vid.bustype == BUS_VIRTUAL || IsHavelSynthesizedDevice(vid))))) {
            close(fd);
            return false;
        }
        char name[256] = "Unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        close(fd);
        devInfo.path = path;
        devInfo.name = name;
        if (!devInfo.name.empty() && ignoredNames_.count(devInfo.name)) return false;
    }

    const size_t before = devices_.size();
    if (!OpenDevice(path)) return false;
    if (devices_.size() == before) return false; // defensive: nothing appended

    Device &dev = devices_.back();
    // Only intercept keyboard/mouse-class devices. Audio jacks, power
    // buttons, video buses and similar report no keyboard/mouse
    // capabilities, but they do carry keys (volume/power/brightness);
    // grabbing them while an input grab is active steals those keys from
    // the desktop for no benefit.
    if (!(dev.capabilities & (CAP_KEYBOARD | CAP_MOUSE))) {
        if (!dev.caps_known) {
            // Transient failure (device still initializing, ENODEV/EIO under
            // IO stall): close and let the next inotify event or the 5s
            // RecheckDevices sweep retry. Blacklisting here permanently
            // killed hotkeys for any keyboard that had ONE bad read - the
            // reported "unplug/replug stops hotkeys" and "never recovers
            // after load stall" failure.
            debug("EvdevAdapter: capabilities unknown for {} ({}); will retry",
                  dev.name, path);
            CloseDevice(path);
            return false;
        }
        debug("EvdevAdapter: Rejecting non-input device {} ({})", dev.name, path);
        // Only blacklist on a POSITIVE non-input determination, and never on
        // an empty/unknown name (that would poison every future device whose
        // name ioctl also fails).
        if (!dev.name.empty() && dev.name != "Unknown")
            ignoredNames_.insert(dev.name);
        CloseDevice(path);
        return false;
    }
    info("EvdevAdapter: Tracking device {} ({})", dev.name, path);
    if (grabEnabled_) {
        GrabDevice(path);
    } else {
        DrainDeviceEvents(dev);
    }
    return true;
}

void EvdevAdapter::DetachDevice(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    auto it = std::find_if(devices_.begin(), devices_.end(),
                           [&](const Device &d) { return d.path == path; });
    if (it == devices_.end()) return; // not tracked - nothing to do
    debug("EvdevAdapter: Detaching device {} ({})", it->name, path);
    it->grab.reset();
    grabbedFds_.erase(it->fd);
    if (it->fd >= 0) close(it->fd);
    devices_.erase(it);
    rebuildSignalSafeFds();
}

std::vector<DeviceInfo> EvdevAdapter::EnumerateDevices() {
    std::vector<DeviceInfo> result;
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        error("EvdevAdapter: Cannot open /dev/input: {}", strerror(errno));
        return result;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "event", 5) != 0) continue;

        std::string path = std::string("/dev/input/") + entry->d_name;
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        // Never enumerate virtual (uinput) devices: their events are
        // synthesized by processes (including havel's own uinput device)
        // and must never become tracked/grabbed input. Filtering here
        // covers both initial enumeration and hotplug re-enumeration.
        if (!VirtualInputAllowedForTest() && IsVirtualDevicePath(path)) {
            close(fd);
            continue;
        }
        input_id vid{};
        if (ioctl(fd, EVIOCGID, &vid) == 0 &&
            ((!VirtualInputAllowedForTest() &&
              (vid.bustype == BUS_VIRTUAL || IsHavelSynthesizedDevice(vid))))) {
            close(fd);
            continue;
        }

        char name[256] = "Unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        close(fd);

        DeviceInfo info;
        info.path = path;
        info.name = name;
        info.backend = InputBackendType::Evdev;
        result.push_back(info);
    }

    closedir(dir);
    return result;
}

bool EvdevAdapter::OpenDevice(const std::string &path) {
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        error("EvdevAdapter: Cannot open {}: {}", path, strerror(errno));
        return false;
    }

    // Reject virtual (uinput) input devices: their events are synthesized
    // by processes (including havel itself), so reading them would loop
    // own-generated input back into the hotkey matcher. This covers both
    // generic BUS_VIRTUAL uinput devices and havel's own devices (which
    // use BUS_USB + a fixed vendor/product fingerprint).
    if (!VirtualInputAllowedForTest() && IsVirtualDevicePath(path)) {
        close(fd);
        if (havel::debugging::debug_io)
            debug("EvdevAdapter: Skipping virtual device {}", path);
        return false;
    }
    input_id id{};
    if (ioctl(fd, EVIOCGID, &id) == 0 &&
        ((!VirtualInputAllowedForTest() &&
          (id.bustype == BUS_VIRTUAL || IsHavelSynthesizedDevice(id))))) {
        close(fd);
        if (havel::debugging::debug_io)
            debug("EvdevAdapter: Skipping virtual device {}", path);
        return false;
    }

    char name[256] = "Unknown";
    ioctl(fd, EVIOCGNAME(sizeof(name)), name);

    std::string lowerName(name);
    std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);
    if (lowerName.find("havel-virtual") != std::string::npos ||
        lowerName.find("havel uinput") != std::string::npos) {
        close(fd);
        debug("EvdevAdapter: Skipping own virtual device {} ({})", name, path);
        return false;
    }

    Device dev;
    dev.path = path;
    dev.name = name;
    dev.fd = fd;
    if (capabilityQueryHook_) {
        auto answer = capabilityQueryHook_(path);
        dev.capabilities = answer.capabilities;
        dev.caps_known = answer.known;
    } else {
        dev.caps_known = QueryDeviceCapabilities(dev);
    }
    DrainDeviceEvents(dev);

    {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        devices_.push_back(std::move(dev));
    }

    debug("EvdevAdapter: Opened device {} ({})", name, path);
    return true;
}

void EvdevAdapter::CloseDevice(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    auto it = std::find_if(devices_.begin(), devices_.end(),
                           [&](const Device &d) { return d.path == path; });
    if (it != devices_.end()) {
        // RAII grab destructor releases EVIOCGRAB automatically
        it->grab.reset();
        grabbedFds_.erase(it->fd);
        if (it->fd >= 0) close(it->fd);
        devices_.erase(it);
        rebuildSignalSafeFds();
    }
}

bool EvdevAdapter::GrabDevice(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    grabEnabled_ = true;
    ++grabAttemptCountForTest_;
    auto it = std::find_if(devices_.begin(), devices_.end(),
        [&](const Device &d) { return d.path == path; });
    if (it == devices_.end() || it->fd < 0) return false;

    // Refuse to grab havel's own uinput device even if it somehow got
    // adopted: reading it would feed forwarded events back into the input
    // path (infinite REL feedback loop). Detach it entirely.
    input_id id{};
    if ((!VirtualInputAllowedForTest() && IsVirtualDevicePath(path)) ||
        (ioctl(it->fd, EVIOCGID, &id) == 0 && IsHavelSynthesizedDevice(id))) {
        error("EvdevAdapter: refusing to grab own uinput device {}", path);
        it->grab.reset();
        DetachDevice(path);
        return false;
    }

    it->grab = std::make_unique<EvdevGrab>(it->fd);
    if (!it->grab->isGrabbed()) {
        error("EvdevAdapter: Failed to grab {}: {}", path, strerror(errno));
        it->grab.reset();
        return false;
    }

    grabbedFds_.insert(it->fd);
    if (signalSafeGrabbedCount_.load(std::memory_order_relaxed) < MAX_GRABBED_FDS) {
        signalSafeGrabbedFds_[signalSafeGrabbedCount_.load(std::memory_order_relaxed)] = it->fd;
        signalSafeGrabbedCount_.store(signalSafeGrabbedCount_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    ReleasePressedKeys(*it);
    DrainDeviceEvents(*it);

    debug("EvdevAdapter: Grabbed device {}", path);
    return true;
}

void EvdevAdapter::UngrabDevice(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    auto it = std::find_if(devices_.begin(), devices_.end(),
                           [&](const Device &d) { return d.path == path; });
    if (it != devices_.end() && it->grab && it->grab->isGrabbed()) {
        it->grab.reset();  // RAII destructor releases grab
        grabbedFds_.erase(it->fd);
        rebuildSignalSafeFds();
    }
}

void EvdevAdapter::UngrabAllDevices() {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    for (auto &dev : devices_) {
        if (dev.grab && dev.grab->isGrabbed()) {
            dev.grab.reset();  // RAII destructor releases grab
        }
    }
    grabbedFds_.clear();
    signalSafeGrabbedCount_.store(0, std::memory_order_release);
    // A full ungrab ends the grab session: devices that (re)appear later
    // must not be auto-grabbed until a new GrabDevice/SetGrabDevices(true).
    grabEnabled_ = false;
}

void EvdevAdapter::rebuildSignalSafeFds() {
    size_t idx = 0;
    for (const auto &dev : devices_) {
        if (dev.grab && dev.grab->isGrabbed() && idx < MAX_GRABBED_FDS) {
            signalSafeGrabbedFds_[idx] = dev.fd;
            idx++;
        }
    }
    signalSafeGrabbedCount_.store(idx, std::memory_order_release);
}

void EvdevAdapter::SignalSafeUngrabAll() {
    size_t count = signalSafeGrabbedCount_.load(std::memory_order_acquire);
    for (size_t i = 0; i < count && i < MAX_GRABBED_FDS; ++i) {
        int fd = signalSafeGrabbedFds_[i];
        if (fd >= 0) ioctl(fd, EVIOCGRAB, 0);
    }
    signalSafeGrabbedCount_.store(0, std::memory_order_release);
}

std::vector<int> EvdevAdapter::GetInputFds() const {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    std::vector<int> fds;
    fds.reserve(devices_.size() + 1);
    if (hotplugFd_ >= 0) {
        fds.push_back(hotplugFd_);
    }
    for (const auto &dev : devices_) {
        if (dev.fd >= 0) {
            fds.push_back(dev.fd);
        }
    }
    return fds;
}

void EvdevAdapter::OnFdsReady(const std::vector<std::pair<int, short>> &ready) {
    // Hotplug first: an IN_DELETE/IN_CREATE may attach or detach devices
    // that other entries in `ready` refer to.
    for (const auto &[fd, revents] : ready) {
        if (fd == hotplugFd_ && (revents & POLLIN)) {
            DrainHotplugEvents();
            break;
        }
    }

    // Match by fd value, not index: the device list may have changed between
    // the caller's GetInputFds() snapshot and this call.
    auto findDev = [&](int fd) -> int {
        std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i].fd == fd) return static_cast<int>(i);
        }
        return -1;
    };

    // Handle dead devices first so we never read from a bad fd below.
    for (const auto &[fd, revents] : ready) {
        if (fd == hotplugFd_) continue;
        if (!(revents & (POLLERR | POLLHUP))) continue;
        int idx = findDev(fd);
        if (idx < 0) continue; // already detached by the hotplug drain above
        // A hangup means the device is gone. Drop the entry entirely instead
        // of leaving a dead fd=-1 slot: the inotify watcher (or the periodic
        // RecheckDevices fallback) re-adopts it when the node comes back.
        std::string path;
        {
            std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
            size_t i = static_cast<size_t>(idx);
            if (i >= devices_.size() || devices_[i].fd < 0) continue;
            path = devices_[i].path; // RAII grab releases EVIOCGRAB on close
        }
        DetachDevice(path);
    }

    // Read and dispatch events from readable devices.
    for (const auto &[fd, revents] : ready) {
        if (!(revents & POLLIN)) continue;
        int idx = findDev(fd);
        if (idx < 0) continue;

        // Copy only fields needed for event processing (not grab state)
        Device devCopy;
        {
            std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
            const Device &src = devices_[static_cast<size_t>(idx)];
            devCopy.path = src.path;
            devCopy.name = src.name;
            devCopy.fd = src.fd;
            devCopy.capabilities = src.capabilities;
            devCopy.pending_wheel_hi_res = src.pending_wheel_hi_res;
            devCopy.pending_hwheel_hi_res = src.pending_hwheel_hi_res;
            // Note: grab state is NOT copied - it's tied to the original device
            if (devCopy.fd < 0) continue;
        }

        // Drain in batches and coalesce REL_X/REL_Y to cut per-event work.
        struct input_event buf[64];
        int acc_dx = 0;
        int acc_dy = 0;
        bool have_acc = false;
        auto flush_acc = [&]() {
            if (!have_acc) return;
            if (acc_dx != 0) {
                input_event e{};
                e.type = EV_REL;
                e.code = REL_X;
                e.value = acc_dx;
                ProcessEvent(devCopy, e);
            }
            if (acc_dy != 0) {
                input_event e{};
                e.type = EV_REL;
                e.code = REL_Y;
                e.value = acc_dy;
                ProcessEvent(devCopy, e);
            }
            acc_dx = 0;
            acc_dy = 0;
            have_acc = false;
        };

        for (;;) {
            ssize_t n = read(devCopy.fd, buf, sizeof(buf));
            if (n <= 0)
                break;
            size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            for (size_t i = 0; i < count; ++i) {
                const auto &event = buf[i];
                if (event.type == EV_REL && (event.code == REL_X || event.code == REL_Y)) {
                    if (event.code == REL_X) acc_dx += event.value;
                    else acc_dy += event.value;
                    have_acc = true;
                    continue;
                }
                flush_acc();
                ProcessEvent(devCopy, event);
            }
            if (static_cast<size_t>(n) < sizeof(buf))
                break;
        }
        flush_acc();

        {
            std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
            size_t i = static_cast<size_t>(idx);
            if (i < devices_.size()) {
                devices_[i].pending_wheel_hi_res = devCopy.pending_wheel_hi_res;
                devices_[i].pending_hwheel_hi_res = devCopy.pending_hwheel_hi_res;
            }
        }
    }
}

void EvdevAdapter::RecheckDevices() {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);

    // Periodic reconciliation fallback. The inotify watcher on /dev/input
    // performs attach/detach in real time; this cheap sweep exists only for
    // events inotify can miss (queue overflow, transient failure, suspend/
    // resume races that lose a node event).
    std::vector<DeviceInfo> currentDevices = EnumerateDevices();
    std::unordered_set<std::string> currentPaths;
    currentPaths.reserve(currentDevices.size());
    for (const auto &info : currentDevices) currentPaths.insert(info.path);

    // Devices whose node vanished get detached; hangup detection
    // (POLLERR/POLLHUP) may have already done this via OnFdsReady.
    for (size_t i = 0; i < devices_.size();) {
        if (!currentPaths.count(devices_[i].path)) {
            std::string path = devices_[i].path;
            DetachDevice(path); // acquires the same (recursive) lock
            continue;            // vector shifted - don't advance index
        }
        ++i;
    }

    // Adopt enumerated nodes not currently tracked. AttachDevice skips
    // virtual/havel names and rejects devices with no keyboard/mouse
    // capabilities (ignoredNames_ captures them by name so subsequent
    // passes do not re-open them).
    for (const auto &info : currentDevices) {
        bool tracked = false;
        for (const auto &dev : devices_) {
            if (dev.path == info.path) { tracked = true; break; }
        }
        if (tracked) continue;
        if (!info.name.empty() && ignoredNames_.count(info.name)) continue;
        AttachDevice(info.path);
    }

    RetryFailedGrabsLocked();
}

void EvdevAdapter::RetryFailedGrabsLocked() {
    if (!grabEnabled_)
        return;
    for (auto &dev : devices_) {
        if (dev.fd < 0)
            continue;
        if (dev.grab && dev.grab->isGrabbed())
            continue;
        GrabDevice(dev.path);
    }
}

std::pair<int, int> EvdevAdapter::GetMousePosition() const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    return {mouseX_, mouseY_};
}

bool EvdevAdapter::GetKeyState(uint32_t code) const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    auto it = keyStates_.find(code);
    return it != keyStates_.end() && it->second;
}

uint32_t EvdevAdapter::GetModifiers() const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    return modifiers_;
}

bool EvdevAdapter::SendKeyEvent(uint32_t code, bool down) {
    if (!uinput_) {
        static bool logged = false;
        if (!logged) {
            error("EvdevAdapter::SendKeyEvent: uinput not available, event dropped (code={} down={})", code, down);
            logged = true;
        }
        return false;
    }

    uinput_->SendEvent(EV_KEY, code, down ? 1 : 0);
    uinput_->SendEvent(EV_SYN, SYN_REPORT, 0);

    {
        std::unique_lock<std::shared_mutex> lock(stateMutex_);
        if (down) {
            pressedVirtualKeys_.insert(code);
        } else {
            pressedVirtualKeys_.erase(code);
        }
    }

    return true;
}

bool EvdevAdapter::SendMouseEvent(const MouseEvent &event) {
    if (!uinput_) return false;

    switch (event.type) {
        case MouseEvent::Type::Move:
            uinput_->SendEvent(EV_REL, REL_X, event.dx);
            uinput_->SendEvent(EV_REL, REL_Y, event.dy);
            break;
        case MouseEvent::Type::Wheel:
            uinput_->SendEvent(EV_REL, REL_WHEEL, event.wheel);
            break;
        case MouseEvent::Type::Button:
            uinput_->SendEvent(EV_KEY, event.button, event.down ? 1 : 0);
            break;
        case MouseEvent::Type::Absolute:
            uinput_->SendEvent(EV_ABS, ABS_X, event.absoluteX);
            uinput_->SendEvent(EV_ABS, ABS_Y, event.absoluteY);
            break;
    }
    uinput_->SendEvent(EV_SYN, SYN_REPORT, 0);
    return true;
}

void EvdevAdapter::SetMouseSensitivity(double sens) {
    mouseSensitivity_ = sens;
}

void EvdevAdapter::SetScrollSpeed(double speed) {
    scrollSpeed_ = speed;
}

void EvdevAdapter::SetKeyRemap(uint32_t from, uint32_t to) {
    std::lock_guard<std::mutex> lock(remapMutex_);
    keyRemaps_[from] = to;
}

void EvdevAdapter::RemoveKeyRemap(uint32_t from) {
    std::lock_guard<std::mutex> lock(remapMutex_);
    keyRemaps_.erase(from);
}

void EvdevAdapter::BeginBatch() {
    if (!uinput_) return;
    batching_ = true;
    uinput_->BeginBatch();
}

void EvdevAdapter::QueueEvent(int type, int code, int value) {
    if (!batching_ || !uinput_) return;
    uinput_->SendEvent(type, code, value);
}

void EvdevAdapter::EndBatch() {
    if (!batching_ || !uinput_) return;
    uinput_->EndBatch();
    batching_ = false;
}

void EvdevAdapter::ReleaseAllKeys() {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    for (auto &[code, pressed] : keyStates_) {
        if (pressed && uinput_) {
            uinput_->SendEvent(EV_KEY, code, 0);
        }
    }
    if (uinput_) {
        uinput_->SendEvent(EV_SYN, SYN_REPORT, 0);
    }
}

void EvdevAdapter::ReleaseAllVirtualKeys() {
    if (!uinput_) return;

    std::unique_lock<std::shared_mutex> lock(stateMutex_);
    for (uint32_t code : pressedVirtualKeys_) {
        uinput_->SendEvent(EV_KEY, code, 0);
    }
    uinput_->SendEvent(EV_SYN, SYN_REPORT, 0);
    pressedVirtualKeys_.clear();
}

void EvdevAdapter::EmergencyReleaseAllKeys() {
    if (uinput_) {
        uinput_->ReleaseAllKeys();
    }
    pressedVirtualKeys_.clear();
}

void EvdevAdapter::SetBlockInput(bool block) {
    blockInput_.store(block);
}

void EvdevAdapter::SetEmergencyShutdownKey(uint32_t code) {
    emergencyShutdownKey_ = code;
}

std::string EvdevAdapter::GetActiveInputsString() const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    if (activeInputs_.empty()) return "[none]";

    std::string result;
    for (const auto &[code, input] : activeInputs_) {
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - input.timestamp).count();
        result += std::to_string(code) + "(mods:0x" +
            std::to_string(input.modifiers) + ", " +
            std::to_string(elapsed) + "ms) ";
    }
    return result;
}

havel::ModifierState EvdevAdapter::GetModifierState() const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    return modifierState_;
}

int EvdevAdapter::GetCurrentModifiersMask() const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    int mask = 0;
    // ModifierMasks layout - see IOBackend.hpp.
    if (modifierState_.IsCtrlPressed()) mask |= ModifierMasks::CONTROL;
    if (modifierState_.IsShiftPressed()) mask |= ModifierMasks::SHIFT;
    if (modifierState_.IsAltPressed()) mask |= ModifierMasks::ALT;
    if (modifierState_.IsMetaPressed()) mask |= ModifierMasks::META;
    return mask;
}

bool EvdevAdapter::ArePhysicalKeysPressed(const std::vector<uint32_t> &keys) const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    for (uint32_t code : keys) {
        auto it = physicalKeyStates_.find(code);
        if (it == physicalKeyStates_.end() || !it->second) {
            return false;
        }
    }
    return true;
}

bool EvdevAdapter::GetMouseButtonState(uint32_t button) const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    auto it = buttonStates_.find(button);
    return it != buttonStates_.end() && it->second;
}

std::chrono::steady_clock::time_point EvdevAdapter::GetKeyDownTime(uint32_t code) const {
    std::shared_lock<std::shared_mutex> lock(stateMutex_);
    auto it = keyDownTime_.find(code);
    return it != keyDownTime_.end() ? it->second : std::chrono::steady_clock::time_point{};
}

void EvdevAdapter::ProcessEvent(Device &dev, const input_event &ev) {
    if (havel::debugging::debug_io)
        debug("[TRACE] evdev recv type={} code={} value={} dev={}", ev.type,
              ev.code, ev.value, dev.path);
    switch (ev.type) {
        case EV_KEY:
            if (dev.capabilities & CAP_MOUSE && ev.code >= BTN_MOUSE && ev.code < BTN_JOYSTICK) {
                ProcessMouseButtonEvent(dev, ev);
            } else if (dev.capabilities & CAP_KEYBOARD || ev.code < BTN_MOUSE) {
                ProcessKeyEvent(dev, ev);
            }
            break;
        case EV_REL:
            ProcessRelativeEvent(dev, ev);
            break;
        case EV_ABS:
            ProcessAbsoluteEvent(dev, ev);
            break;
        case EV_SYN:
            // SYN_DROPPED: the kernel's per-device evdev buffer (64
            // packets) overflowed because userspace didn't read fast
            // enough - exactly what happens when the EventListener
            // thread is starved under high system load. Everything
            // between the overflow and this marker was LOST, and every
            // tracked key/modifier state is now suspect. Without a
            // resync, a modifier stuck down (or missing) makes every
            // subsequent combo mismatch: hotkeys stop being detected
            // until a lucky press sequence repairs the state.
            // EVIOCGKEY rebuilds truth from the kernel and the
            // reconciliation below re-derives modifiers from it.
            if (ev.code == SYN_DROPPED) {
                warn("evdev SYN_DROPPED on {} - resyncing key state", dev.name);
                ResyncDeviceState(dev);
            }
            break;
    }
}

void EvdevAdapter::ResyncDeviceStateForTest(const std::string &path) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    for (auto &d : devices_) {
        if (d.path == path && d.fd >= 0) {
            ResyncDeviceState(d);
            return;
        }
    }
}

void EvdevAdapter::ResyncDeviceStateForTest(const std::string &path,
                                            bool (*kernelTruth)(uint32_t, void *),
                                            void *opaque) {
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    for (auto &d : devices_) {
        if (d.path == path && d.fd >= 0) {
            ResyncDeviceState(d, kernelTruth, opaque);
            return;
        }
    }
}

void EvdevAdapter::ResyncDeviceState(Device &dev) {
    ResyncDeviceState(dev, static_cast<bool (*)(uint32_t, void *)>(nullptr), nullptr);
}

void EvdevAdapter::ResyncDeviceState(Device &dev, bool (*kernelTruth)(uint32_t, void *),
                                     void *opaque) {
    if (dev.fd < 0)
        return;
    if (!kernelTruth) {
        // Default: EVIOCGKEY bitmap on the device fd.
        std::vector<unsigned char> keyBits((KEY_MAX + 7) / 8, 0);
        if (ioctl(dev.fd, EVIOCGKEY(keyBits.size()), keyBits.data()) < 0) {
            warn("evdev EVIOCGKEY failed on {} (fd={}): {}", dev.name, dev.fd,
                 strerror(errno));
            return;
        }
        std::vector<unsigned char> *bits = &keyBits;
        ResyncDeviceState(dev, [](uint32_t code, void *ctx) -> bool {
            auto *b = static_cast<std::vector<unsigned char> *>(ctx);
            return code <= KEY_MAX && ((*b)[code / 8] & (1 << (code % 8))) != 0;
        }, bits);
        return;
    }

    auto kernelDown = [&](uint32_t code) { return kernelTruth(code, opaque); };

    // Reconcile tracked state with kernel truth. Keys we hold that the
    // kernel released get synthetic releases (stale modifiers clear,
    // held combos unhook); keys the kernel holds that we never saw get
    // synthetic presses so their hotkey can still fire. Scan the KERNEL
    // bitmap for missed keys, not the tracked map: a key whose only
    // event was inside the dropped window was never tracked at all, and
    // a tracked-map scan would silently skip exactly those.
    std::vector<uint32_t> staleDown;
    std::vector<uint32_t> missedDown;
    {
        std::shared_lock<std::shared_mutex> slock(stateMutex_);
        for (const auto &[code, pressed] : keyStates_) {
            if (code > KEY_MAX)
                continue;
            if (pressed && !kernelDown(code))
                staleDown.push_back(code);
        }
    }
    for (uint32_t code = 0; code <= KEY_MAX; ++code) {
        bool trackedDown = false;
        {
            std::shared_lock<std::shared_mutex> slock(stateMutex_);
            auto it = keyStates_.find(code);
            trackedDown = it != keyStates_.end() && it->second;
        }
        if (kernelDown(code) && !trackedDown)
            missedDown.push_back(code);
    }
    for (uint32_t code : staleDown) {
        input_event rel{};
        rel.type = EV_KEY;
        rel.code = static_cast<uint16_t>(code);
        rel.value = 0; // release
        ProcessKeyEvent(dev, rel);
    }
    for (uint32_t code : missedDown) {
        input_event press{};
        press.type = EV_KEY;
        press.code = static_cast<uint16_t>(code);
        press.value = 1; // press
        ProcessKeyEvent(dev, press);
    }
    if (havel::debugging::debug_io)
        debug("[SYN_DROPPED resync] {} stale-down released, {} missed-down pressed",
              staleDown.size(), missedDown.size());
}

void EvdevAdapter::ProcessKeyEvent(Device &dev, const input_event &ev) {
    auto now = std::chrono::steady_clock::now();
    bool down = (ev.value == 1 || ev.value == 2);
    bool repeat = (ev.value == 2);
    uint32_t originalCode = ev.code;
    uint32_t mappedCode = RemapKey(originalCode, down);

    // Emergency shutdown check
    if (down && emergencyShutdownKey_ != 0 && originalCode == emergencyShutdownKey_) {
        error("EMERGENCY SHUTDOWN KEY TRIGGERED!");
        running_ = false;
        EmergencyReleaseAllKeys();
        return;
    }

    // Update state
    {
        std::unique_lock<std::shared_mutex> lock(stateMutex_);
        keyStates_[originalCode] = down;
        physicalKeyStates_[originalCode] = down;
        UpdateModifiers(mappedCode, down);
        UpdateModifierState(mappedCode, down);

        if (down) {
            keyDownTime_[originalCode] = now;
            activeInputs_[originalCode] = ActiveInput(modifiers_, now);
        } else {
            keyDownTime_.erase(originalCode);
            activeInputs_.erase(originalCode);
        }
    }

    // Fire callbacks - EventListener will handle hotkey logic
    if (keyDownCallback_ && down) {
        keyDownCallback_(originalCode);
    } else if (keyUpCallback_ && !down) {
        keyUpCallback_(originalCode);
    }

    if (anyKeyPressCallback_ && down && !repeat) {
        anyKeyPressCallback_(KeyMap::EvdevToString(originalCode));
    }

    // Build and emit input event for EventListener
    if (keyCallback_) {
        KeyEvent event;
        event.code = originalCode;
        event.down = down;
        event.repeat = repeat;
        event.modifiers = modifiers_;
        event.keyName = KeyMap::EvdevToString(originalCode);
        event.timestamp = now;
        keyCallback_(event);
    }

    // Build InputEvent for block checking
    InputEvent inputEvent;
    inputEvent.kind = InputEventKind::Key;
    inputEvent.code = originalCode;
    inputEvent.value = ev.value;
    inputEvent.down = down;
    inputEvent.repeat = repeat;
    inputEvent.originalCode = originalCode;
    inputEvent.mappedCode = mappedCode;
    inputEvent.keyName = KeyMap::EvdevToString(originalCode);
    inputEvent.modifiers = modifiers_;

    if (inputEventCallback_) {
        inputEventCallback_(inputEvent);
    }

    // When keyCallback_ is set, EventListener handles uinput forwarding and
    // hotkey evaluation via OnBackendKeyEvent -> ProcessKeyboardEvent.
    // Only handle uinput ourselves if there's no callback owner.
    if (!keyCallback_) {
        bool shouldBlock = blockInput_.load() ||
            (inputBlockCallback_ && inputBlockCallback_(inputEvent));

        if (!shouldBlock) {
            SendUinputEvent(EV_KEY, mappedCode, ev.value);
            SendSync();
        } else if (!down) {
            SendUinputEvent(EV_KEY, mappedCode, 0);
            SendSync();
        }
    }
}

void EvdevAdapter::ProcessRelativeEvent(Device &dev, const input_event &ev) {
    auto now = std::chrono::steady_clock::now();

    if (ev.code == REL_X || ev.code == REL_Y) {
        int32_t scaled = static_cast<int32_t>(ev.value * mouseSensitivity_);

        {
            std::unique_lock<std::shared_mutex> lock(stateMutex_);
            if (ev.code == REL_X) mouseX_ += scaled;
            else mouseY_ += scaled;
        }

        if (mouseMovementCallback_) {
            mouseMovementCallback_(
                ev.code == REL_X ? scaled : 0,
                ev.code == REL_Y ? scaled : 0
            );
        }

        if (mouseCallback_) {
            MouseEvent event;
            event.type = MouseEvent::Type::Move;
            event.modifiers = modifiers_;
            event.timestamp = now;
            if (ev.code == REL_X) event.dx = scaled;
            else event.dy = scaled;
            mouseCallback_(event);
        }

if (!mouseCallback_ && !blockInput_.load()) {
            debug("[MOVEMENT] EvdevAdapter fallback uinput: type={} code={} value={}", ev.type, ev.code, ev.value);
            SendUinputEvent(EV_REL, ev.code, ev.value);
            SendSync();
        }
    } else if (ev.code == REL_WHEEL || ev.code == REL_HWHEEL) {
        // EvdevAdapter applies scrollSpeed_ only when forwarding via uinput
        // directly (no mouseCallback). When mouseCallback is set, EventListener
        // handles scaling via IO::scrollSpeed - do not scale here to avoid
        // double-scaling.
        int32_t raw = ev.value;
        int32_t scaled = mouseCallback_ ? raw
            : static_cast<int32_t>(ev.value * scrollSpeed_);
        if (!mouseCallback_ && scaled == 0 && ev.value != 0)
            scaled = (ev.value > 0) ? 1 : -1;

        {
            std::unique_lock<std::shared_mutex> lock(stateMutex_);
            if (ev.value > 0) lastWheelUpTime_ = now;
            else lastWheelDownTime_ = now;
        }

        if (mouseCallback_) {
            MouseEvent event;
            event.type = MouseEvent::Type::Wheel;
            event.wheel = ev.value;
            event.code = ev.code;
            event.modifiers = modifiers_;
            event.timestamp = now;
#ifdef REL_WHEEL_HI_RES
            if (ev.code == REL_WHEEL) {
                if (dev.pending_wheel_hi_res != 0 &&
                    ((ev.value > 0 && dev.pending_wheel_hi_res < 0) ||
                     (ev.value < 0 && dev.pending_wheel_hi_res > 0))) {
                    dev.pending_wheel_hi_res = 0;
                }
                if (dev.pending_wheel_hi_res == 0) {
                    dev.pending_wheel_hi_res = ev.value * 120;
                }
                event.wheel_hi_res = dev.pending_wheel_hi_res;
                debug("[WHEEL] REL_WHEEL code={} value={} hi_res={}",
                      ev.code, ev.value, dev.pending_wheel_hi_res);
                dev.pending_wheel_hi_res = 0;
            } else if (ev.code == REL_HWHEEL) {
                if (dev.pending_hwheel_hi_res != 0 &&
                    ((ev.value > 0 && dev.pending_hwheel_hi_res < 0) ||
                     (ev.value < 0 && dev.pending_hwheel_hi_res > 0))) {
                    dev.pending_hwheel_hi_res = 0;
                }
                if (dev.pending_hwheel_hi_res == 0) {
                    dev.pending_hwheel_hi_res = ev.value * 120;
                }
                event.wheel_hi_res = dev.pending_hwheel_hi_res;
                debug("[WHEEL] REL_HWHEEL code={} value={} hi_res={}",
                      ev.code, ev.value, dev.pending_hwheel_hi_res);
                dev.pending_hwheel_hi_res = 0;
            }
#else
            debug("[WHEEL] code={} value={} (no hi-res)", ev.code, ev.value);
#endif
            mouseCallback_(event);
        }

        if (!mouseCallback_ && !blockInput_.load()) {
            SendUinputEvent(EV_REL, ev.code, scaled);
            SendSync();
        }
    }
#ifdef REL_WHEEL_HI_RES
    else if (ev.code == REL_WHEEL_HI_RES) {
        debug("[WHEEL] REL_WHEEL_HI_RES value={} pending={}", ev.value, dev.pending_wheel_hi_res);
        dev.pending_wheel_hi_res += ev.value;
        if (!mouseCallback_ && !blockInput_.load()) {
            debug("[WHEEL] EvdevAdapter fallback REL_WHEEL_HI_RES uinput: value={}", ev.value);
            SendUinputEvent(EV_REL, ev.code, ev.value);
            SendSync();
        }
    }
    else if (ev.code == REL_HWHEEL_HI_RES) {
        debug("[WHEEL] REL_HWHEEL_HI_RES value={} pending={}", ev.value, dev.pending_hwheel_hi_res);
        dev.pending_hwheel_hi_res += ev.value;
        if (!mouseCallback_ && !blockInput_.load()) {
            debug("[WHEEL] EvdevAdapter fallback REL_HWHEEL_HI_RES uinput: value={}", ev.value);
            SendUinputEvent(EV_REL, ev.code, ev.value);
            SendSync();
        }
    }
#endif
    else {
        if (!mouseCallback_ && !blockInput_.load()) {
            debug("[REL] EvdevAdapter fallback uinput: type={} code={} value={}", ev.type, ev.code, ev.value);
            SendUinputEvent(EV_REL, ev.code, ev.value);
            SendSync();
        }
    }
}

void EvdevAdapter::ProcessAbsoluteEvent(Device &dev, const input_event &ev) {
    auto now = std::chrono::steady_clock::now();

    if (ev.code == ABS_X || ev.code == ABS_Y) {
        {
            std::unique_lock<std::shared_mutex> lock(stateMutex_);
            if (ev.code == ABS_X) mouseX_ = ev.value;
            else mouseY_ = ev.value;
        }

        if (mouseCallback_) {
            MouseEvent event;
            event.type = MouseEvent::Type::Absolute;
            event.modifiers = modifiers_;
            event.timestamp = now;
            if (ev.code == ABS_X) event.absoluteX = ev.value;
            else event.absoluteY = ev.value;
            mouseCallback_(event);
        }

if (!mouseCallback_ && !blockInput_.load()) {
            SendUinputEvent(EV_ABS, ev.code, ev.value);
            SendSync();
        }
    }
}

void EvdevAdapter::ProcessMouseButtonEvent(Device &dev, const input_event &ev) {
    auto now = std::chrono::steady_clock::now();
    bool down = (ev.value == 1 || ev.value == 2);

    {
        std::unique_lock<std::shared_mutex> lock(stateMutex_);
        buttonStates_[ev.code] = down;
        physicalKeyStates_[ev.code] = down;

        if (down) {
            activeInputs_[ev.code] = ActiveInput(modifiers_, now);
        } else {
            activeInputs_.erase(ev.code);
        }
    }

    if (mouseCallback_) {
        MouseEvent event;
        event.type = MouseEvent::Type::Button;
        event.button = ev.code;
        event.down = down;
        event.modifiers = modifiers_;
        event.timestamp = now;
        mouseCallback_(event);
    }

    // When mouseCallback is set, EventListener handles uinput forwarding
    if (!mouseCallback_) {
        if (!blockInput_.load()) {
            SendUinputEvent(EV_KEY, ev.code, ev.value);
            SendSync();
        } else if (!down) {
            SendUinputEvent(EV_KEY, ev.code, 0);
            SendSync();
        }
    }
}

void EvdevAdapter::UpdateModifiers(uint32_t code, bool down) {
    // ModifierMasks layout - see IOBackend.hpp.
    uint32_t mask = 0;
    switch (code) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL: mask = ModifierMasks::CONTROL; break;
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT: mask = ModifierMasks::SHIFT; break;
        case KEY_LEFTALT:
        case KEY_RIGHTALT: mask = ModifierMasks::ALT; break;
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA: mask = ModifierMasks::META; break;
        default: return;
    }

    if (down) modifiers_ |= mask;
    else modifiers_ &= ~mask;
}

void EvdevAdapter::UpdateModifierState(uint32_t code, bool down) {
    switch (code) {
        case KEY_LEFTCTRL: modifierState_.leftCtrl = down; break;
        case KEY_RIGHTCTRL: modifierState_.rightCtrl = down; break;
        case KEY_LEFTSHIFT: modifierState_.leftShift = down; break;
        case KEY_RIGHTSHIFT: modifierState_.rightShift = down; break;
        case KEY_LEFTALT: modifierState_.leftAlt = down; break;
        case KEY_RIGHTALT: modifierState_.rightAlt = down; break;
        case KEY_LEFTMETA: modifierState_.leftMeta = down; break;
        case KEY_RIGHTMETA: modifierState_.rightMeta = down; break;
    }
}

uint32_t EvdevAdapter::RemapKey(uint32_t code, bool down) {
    std::lock_guard<std::mutex> lock(remapMutex_);
    if (down) {
        auto it = keyRemaps_.find(code);
        if (it != keyRemaps_.end()) {
            activeRemaps_[code] = it->second;
            return it->second;
        }
        activeRemaps_[code] = code;
    } else {
        auto it = activeRemaps_.find(code);
        if (it != activeRemaps_.end()) {
            uint32_t mapped = it->second;
            activeRemaps_.erase(it);
            return mapped;
        }
    }
    return code;
}

bool EvdevAdapter::QueryDeviceCapabilities(Device &dev) {
    unsigned long evBits[(EV_MAX + 31) / 32] = {};
    if (ioctl(dev.fd, EVIOCGBIT(0, sizeof(evBits)), evBits) < 0) return false;

    if (evBits[EV_KEY / 32] & (1 << (EV_KEY % 32))) {
        unsigned long keyBits[(KEY_MAX + 31) / 32] = {};
        if (ioctl(dev.fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) >= 0) {
            bool hasAlpha = false, hasMouse = false;
            for (int k = KEY_A; k <= KEY_Z; ++k) {
                if (keyBits[k / 32] & (1 << (k % 32))) hasAlpha = true;
            }
            if (keyBits[BTN_LEFT / 32] & (1 << (BTN_LEFT % 32))) hasMouse = true;

            if (hasAlpha) dev.capabilities |= CAP_KEYBOARD;
            if (hasMouse) dev.capabilities |= CAP_MOUSE;
        }
    }

    if (evBits[EV_REL / 32] & (1 << (EV_REL % 32))) {
        dev.capabilities |= CAP_MOUSE;
    }

    if (evBits[EV_ABS / 32] & (1 << (EV_ABS % 32))) {
        dev.capabilities |= CAP_JOYSTICK;
    }
    return true;
}

void EvdevAdapter::ReleasePressedKeys(Device &dev) {
    uint8_t keyBits[(KEY_MAX + 7) / 8] = {};
    if (ioctl(dev.fd, EVIOCGKEY(sizeof(keyBits)), keyBits) < 0) return;

    for (int key = 0; key < KEY_MAX; ++key) {
        if (keyBits[key / 8] & (1 << (key % 8))) {
            input_event ev = {};
            ev.type = EV_KEY;
            ev.code = key;
            ev.value = 0;
            write(dev.fd, &ev, sizeof(ev));
        }
    }

    input_event sync = {};
    sync.type = EV_SYN;
    sync.code = SYN_REPORT;
    write(dev.fd, &sync, sizeof(sync));
}

std::unordered_set<uint32_t> EvdevAdapter::GetPressedKeys() const {
    std::unordered_set<uint32_t> pressed;
    std::lock_guard<std::recursive_mutex> lock(devicesMutex_);
    for (const auto &dev : devices_) {
        if (dev.fd < 0) continue;
        if (!(dev.capabilities & CAP_KEYBOARD)) continue;

        uint8_t keyBits[(KEY_MAX + 7) / 8] = {};
        if (ioctl(dev.fd, EVIOCGKEY(sizeof(keyBits)), keyBits) < 0) continue;

        for (int key = 0; key < KEY_MAX; ++key) {
            if (keyBits[key / 8] & (1 << (key % 8))) {
                pressed.insert(key);
            }
        }
    }
    return pressed;
}

void EvdevAdapter::DrainDeviceEvents(Device &dev) {
    struct input_event buf[64];
    for (;;) {
        ssize_t n = read(dev.fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        if (static_cast<size_t>(n) < sizeof(buf))
            break;
    }
}

bool EvdevAdapter::SetupUinput() {
    uinput_ = std::make_unique<UinputDevice>();
    if (!uinput_->Setup()) {
        uinput_.reset();
        return false;
    }
    return true;
}

void EvdevAdapter::DestroyUinput() {
    if (uinput_) {
        uinput_->ReleaseAllKeys();
        uinput_.reset();
    }
}

void EvdevAdapter::SendUinputEvent(int type, int code, int value) {
    if (uinput_) {
        uinput_->SendEvent(type, code, value);
    }
}

void EvdevAdapter::SendSync() {
    if (uinput_) {
        uinput_->SendEvent(EV_SYN, SYN_REPORT, 0);
    }
}

std::unique_ptr<InputBackend> CreateEvdevAdapter() {
    return std::make_unique<EvdevAdapter>();
}

void EmergencyUngrabAllEvdev() {
    EvdevAdapter *adapter = g_active_adapter.load(std::memory_order_acquire);
    if (adapter) {
        adapter->UngrabAllDevices();
        adapter->ReleaseAllVirtualKeys();
    }
}

void EmergencyUngrabAllEvdevSignalSafe() {
    EvdevAdapter *adapter = g_active_adapter.load(std::memory_order_acquire);
    if (adapter) {
        adapter->SignalSafeUngrabAll();
    }
}

}
