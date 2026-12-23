#pragma once
#include "HotkeyExecutor.hpp"
#include "MouseGestureEngine.hpp"
#include "InputBackend.hpp"
// For ModifierMasks: the platform-neutral modifier bit layout.
#include "IOBackend.hpp"
#include "core/CallbackTypes.hpp"
#include "../MouseGestureTypes.hpp" // Include mouse gesture types
#include "core/hotkey/HotkeyManager.hpp"  // Include HotkeyManager
#include <atomic>
#include <chrono>
#include <csignal>
#include <functional>
#include <linux/input.h>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <string>
#include <sys/eventfd.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace havel {

// Forward declarations
class Modules;
namespace compiler {
class ExecutionEngine;
}

// Forward declarations
struct HotKey;
class SignalHandler;

// Event listener that handles all input devices with unified evdev logic
class EventListener {
public:
  // The modifier bits are the platform-neutral ModifierMasks layout
  // (see IOBackend.hpp). These used to be spelled out inline, which let
  // them drift apart from ModifierMasks - and the two disagreed on the
  // Ctrl/Shift bits, so the X11 path and the grab path disagreed about
  // which bit meant Ctrl.
  enum Modifier {
    Null = 0,
    Ctrl = ModifierMasks::CONTROL,
    Shift = ModifierMasks::SHIFT,
    Alt = ModifierMasks::ALT,
    Meta = ModifierMasks::META
  };
  EventListener();
  ~EventListener();

  bool Start(const std::vector<std::string> &devicePaths,
             bool grabDevices = false,
             bool startThread = true);
  void PumpOnce();

    void setModules(havel::Modules *modules);
  void setExecutionEngine(havel::compiler::ExecutionEngine *executionEngine);
  void setHotkeyManager(HotkeyManager *manager);
  void setDeferredSendFlush(std::function<void()> flushFn);

  std::map<int, bool> evdevKeyState;

  void Stop();
  // Engage/release a whole-input grab on the backend this listener reads and
  // keep the grabDevices forwarding flag in sync, so non-hotkey input is
  // re-injected via uinput while grabbed (instead of locking the desktop).
  // Returns false (and refuses the grab) when synthesis is unavailable.
  bool SetGrabDevices(bool grab);
  bool GetGrabDevices() const { return grabDevices; }
  bool IsRunning() const { return running.load(); }
  bool GetKeyState(int evdevCode) const;

  struct ModifierState {
    bool leftCtrl = false;
    bool rightCtrl = false;
    bool leftShift = false;
    bool rightShift = false;
    bool leftAlt = false;
    bool rightAlt = false;
    bool leftMeta = false;
    bool rightMeta = false;

    bool IsCtrlPressed() const { return leftCtrl || rightCtrl; }
    bool IsShiftPressed() const { return leftShift || rightShift; }
    bool IsAltPressed() const { return leftAlt || rightAlt; }
    bool IsMetaPressed() const { return leftMeta || rightMeta; }
  };

  // Pure modifier-match decision shared by the member matcher and by the unit
  // tests (tests/io_modifier_layout_ut.cpp). Exact match on all four
  // modifiers unless wildcard is set, in which case only the REQUIRED ones
  // must be held.
  //
  // The required == 0 case is the point of exposing it: an exact match with
  // nothing required is FALSE whenever any modifier is down, which is what
  // stops a plain-key hotkey (e.g. `Print`) from firing together with its own
  // modifier variant (`!Print`) when the modifier is held. Silencing the
  // check for required == 0, as the hotkey dispatch loops used to do,
  // produced exactly that double fire.
  //
  // Public on purpose: it is a pure function of (state, bits, wildcard) with
  // no access to EventListener internals, so exposing it costs nothing and
  // lets the regression test exercise the real matcher instead of a copy.
  static bool ModifiersMatch(const ModifierState &state, int requiredModifiers,
                             bool wildcard);

  const ModifierState &GetModifierState() const;

  std::string GetModifiersString() const;
  std::string GetActiveInputsString() const;
  int GetCurrentModifiersMask() const;

  struct ActiveInput {
    std::chrono::steady_clock::time_point timestamp;
    int modifiers;

    ActiveInput() : modifiers(0) {}
    explicit ActiveInput(int mods)
        : timestamp(std::chrono::steady_clock::now()), modifiers(mods) {}
    ActiveInput(int mods, std::chrono::steady_clock::time_point time)
        : timestamp(time), modifiers(mods) {}
  };

  bool SetupUinput();
  bool SupportsSynthesis() const;
  bool SendUinputEvent(int type, int code, int value);
  void BeginUinputBatch();
  void QueueUinputEvent(int type, int code, int value);
  void EndUinputBatch();
  void EmergencyReleaseAllKeys();
  void SetBlockInput(bool block);
  void AddKeyRemap(int fromCode, int toCode);
  void RemoveKeyRemap(int fromCode);
  void SetEmergencyShutdownKey(int evdevCode);
  void SetMouseSensitivity(double sensitivity);
  double GetMouseSensitivity() const { return mouseSensitivity; }
  void SetScrollSpeed(double speed);
  double GetScrollSpeed() const { return scrollSpeed; }

  using MouseMovementCallback = std::function<void(int dx, int dy)>;
  void SetMouseMovementCallback(MouseMovementCallback callback) {
    mouseMovementCallback = callback;
  }

  void SetAnyKeyPressCallback(AnyKeyPressCallback callback);
  void SetInputEventCallback(InputEventCallback callback) {
    inputEventCallback = std::move(callback);
  }
    void SetInputBlockCallback(std::function<bool(const InputEvent &)> callback) {
        inputBlockCallback = callback;
        if (backend_) backend_->SetInputBlockCallback(callback);
    }

  using KeyCallback = std::function<void(int keyCode)>;
  void SetKeyDownCallback(KeyCallback callback) {
    keyDownCallback = std::move(callback);
  }
  void SetKeyUpCallback(KeyCallback callback) {
    keyUpCallback = std::move(callback);
  }

  // Multi-listener registration
  void AddKeyDownListener(std::function<void(int keyCode)> cb) { keyDownListeners.push_back(std::move(cb)); }
  void AddKeyUpListener(std::function<void(int keyCode)> cb) { keyUpListeners.push_back(std::move(cb)); }
  void AddKeyListener(std::function<void(const std::string &key)> cb) { keyListeners.push_back(std::move(cb)); }
  void AddMouseButtonListener(std::function<void(uint32_t button, bool down)> cb) { mouseButtonListeners.push_back(std::move(cb)); }
  void AddMouseMoveListener(std::function<void(int dx, int dy)> cb) { mouseMoveListeners.push_back(std::move(cb)); }
  void AddEventListener(std::function<void(const InputEvent &)> cb) { eventListeners.push_back(std::move(cb)); }

  void SetHotkeyExecutor(HotkeyExecutor *executor) {
    hotkeyExecutor = executor;
  }
  void SetExecutorMode(ExecutorMode mode) {
    executorMode_ = mode;
  }

  std::pair<int, int> GetMousePosition() const {
    return {currentMouseX, currentMouseY};
  }

  std::function<void(const std::string &key)> anyKeyPressCallback = nullptr;
  KeyCallback keyDownCallback = nullptr;
  KeyCallback keyUpCallback = nullptr;
  InputEventCallback inputEventCallback = nullptr;
  std::function<bool(const InputEvent &)> inputBlockCallback = nullptr;
  std::function<void()> inputNotificationCallback = nullptr;
  std::function<void()> deferredSendFlush_ = nullptr;

  // Multi-listener support for Havel script callbacks
  std::vector<std::function<void(int keyCode)>> keyDownListeners;
  std::vector<std::function<void(int keyCode)>> keyUpListeners;
  std::vector<std::function<void(const std::string &key)>> keyListeners;
  std::vector<std::function<void(uint32_t button, bool down)>> mouseButtonListeners;
  std::vector<std::function<void(int dx, int dy)>> mouseMoveListeners;
  std::vector<std::function<void(const InputEvent &)>> eventListeners;

  void ReleaseAllVirtualKeys();
  void ForceUngrabAllDevices();
  void RequestGracefulShutdown();

  void SetupSignalHandling();
  void ProcessSignal();
  void RequestShutdownFromSignal(int sig);

  // Callback invoked when the event loop exits due to a shutdown signal
  // Used by embedders (e.g., Qt main loop) to unblock the main thread.
  // Receives the process exit code requested by the program (0 if none).
void SetShutdownCallback(std::function<void(int)> cb) {
        shutdownCallback_ = std::move(cb);
    }

 const std::map<int, bool> &GetMouseButtonState() const { return mouseButtonState; }
 int GetLastButtonCode() const { return lastButtonCode; }
 bool GetLastButtonWasDown() const { return lastButtonWasDown; }
 int GetLastKeyCode() const { return lastKeyCode_; }
 bool GetLastKeyWasDown() const { return lastKeyWasDown_; }
 const std::string &GetLastKeyDevice() const { return lastKeyDevice_; }
 int GetLastKeyModifiers() const { return lastKeyModifiers_; }
 int GetLastKeyLocks() const { return lastKeyLocks_; }
 const std::map<int, bool> &GetEvdevKeyState() const { return evdevKeyState; }

private:
  friend struct EventListenerRemapTestAccess;
  friend class IO;
  friend class SignalHandler;
  void HandleSignal(int sig);
  void SignalSafeShutdown(int sig, bool exitAfter = false);
  void InitInputBackend(const std::vector<std::string> &devicePaths, bool grab);
  void OnBackendKeyEvent(const KeyEvent &ke);
  void OnBackendMouseEvent(const MouseEvent &me);

  std::atomic<bool> signalReceived{false};
  int signalFd = -1;
  sigset_t signalMask{};
  std::sig_atomic_t asyncSignalRequested = 0;
  std::atomic<int> pendingSignal{0};

  int currentMouseX = 0;
  int currentMouseY = 0;

private:
  std::unique_ptr<SignalHandler> signalHandler;
  std::unique_ptr<InputBackend> backend_;

  std::function<void(int)> shutdownCallback_;
  std::atomic<int> pendingExitCode_{0};
  bool exitSignaled_ = false;

    havel::Modules *modules_ = nullptr;
  havel::compiler::ExecutionEngine *executionEngine = nullptr;
  HotkeyManager *hotkeyManager = nullptr;

  void EventLoop();
  // One poll() over input fds + shutdown/signal/scheduler wakeup fds.
  // timeoutMs=0 is a non-blocking drain. Ready input fds are handed to
  // backend_->OnFdsReady(); wakeup fds are drained here.
  void PollRound(int timeoutMs);
  void ProcessKeyboardEvent(const input_event &ev);
  void ProcessMouseEvent(const input_event &ev, int32_t hiResVal = 0);

  // Hotkey evaluation helpers (legacy; kept for compatibility)
  bool EvaluateCombo(const HotKey &hotkey);
  bool EvaluateWheelCombo(const HotKey &hotkey, int wheelDirection);
  void QueueMouseMovementHotkey(int virtualKey);
  void ProcessQueuedMouseMovementHotkeys();
  void EvaluateMouseMovementHotkeys(int virtualKey);

  // Dispatch a hotkey callback honoring executorMode_:
  // Scheduler/Sync run inline on the current (event-loop) thread to avoid the
  // worker-pool + deferToVM round trip; Executor submits to the pool; Thread
  // detaches a fresh thread per callback.
  void DispatchHotkeyCallback(std::function<void()> callback);

  // Mouse gesture helpers (legacy; kept for compatibility)
  void ProcessMouseGesture(int dx, int dy);
  MouseGestureDirection GetGestureDirection(int dx, int dy) const;
  bool
  MatchGesturePattern(const std::vector<MouseGestureDirection> &expected,
                      const std::vector<MouseGestureDirection> &actual) const;
  void ResetMouseGesture();
  void ResetInputState();
  void
  RegisterGestureHotkey(int id,
                        const std::vector<MouseGestureDirection> &directions);
  bool IsGestureValid(const std::vector<MouseGestureDirection> &pattern,
                      int minDistance) const;
  std::vector<MouseGestureDirection>
  ParseGesturePattern(const std::string &patternStr) const;
  std::vector<MouseGestureDirection>
  ParseGesturePattern(const HotKey &hotkey) const;

  // Check modifier match (exact logic from IO.cpp)
  bool CheckModifierMatch(int requiredModifiers, bool wildcard) const;

  // Check modifier match while excluding a specific modifier (for remapped
  // keys)
  bool CheckModifierMatchExcludingModifier(int requiredModifiers, bool wildcard,
                                           int excludeModifier) const;

  // Update modifier state from the effective code returned by RemapKey().
  void UpdateModifierState(int effectiveCode, bool down);

  // Handle key remap
  int RemapKey(int evdevCode, bool down);

  // Helper function to check if specific physical keys are pressed
  bool ArePhysicalKeysPressed(const std::vector<int> &requiredKeys) const;

  std::atomic<bool> running{false};
  std::atomic<bool> shutdown{false};
  std::atomic<bool> blockInput{false};
  std::atomic<int> pendingCallbacks{0};
  std::thread eventThread;

  int shutdownFd = -1;
  int emergencyShutdownKey = 0;

  // State tracking
  mutable std::shared_mutex stateMutex;
  std::map<int, std::chrono::steady_clock::time_point> keyDownTime;
  std::unordered_map<int, ActiveInput> activeInputs;
  ModifierState modifierState;
  std::unordered_map<int, bool> physicalKeyStates;

    // Track pressed virtual keys sent to uinput to release on shutdown
    std::unordered_set<int> pressedVirtualKeys;
    // Track synthetic key events we sent via uinput to filter feedback loop
    struct SyntheticKey {
        int code;
        std::chrono::steady_clock::time_point time;
        bool down;
    };
    std::vector<SyntheticKey> syntheticKeys;
    std::mutex syntheticKeysMutex;
    std::mutex sendInputMutex;
    bool pendingRelBatch_ = false;

  // Key remapping (exact from IO.cpp)
  std::mutex remapMutex;
  std::map<int, int> keyRemaps;
  std::map<int, int> activeRemaps;

  // Mouse and scroll sensitivity
  double mouseSensitivity = 1.0;
  double scrollSpeed = 1.0;

  // Hotkey management (legacy)
  mutable std::shared_mutex hotkeyMutex;
  std::unordered_map<int, std::vector<int>> combosByKey;
  std::unordered_map<int, int> comboPressedCount;
  int comboTimeWindow = 0; // milliseconds (0 = infinite)
 std::map<int, bool> mouseButtonState;
 int lastButtonCode = 0;
 bool lastButtonWasDown = false;
 std::chrono::steady_clock::time_point lastButtonTime{};

 int lastKeyCode_ = 0;
 bool lastKeyWasDown_ = false;
 std::string lastKeyDevice_;
 int lastKeyModifiers_ = 0;
 int lastKeyLocks_ = 0;
  bool isProcessingWheelEvent = false;
  int currentWheelDirection = 0;
  std::chrono::steady_clock::time_point lastWheelUpTime{};
std::chrono::steady_clock::time_point lastWheelDownTime{};
  MouseGestureEngine mouseGestureEngine;
  std::chrono::steady_clock::time_point lastMovementHotkeyTime{};
  mutable std::shared_mutex movementHotkeyMutex;
  std::queue<int> queuedMovementHotkeys;
  std::atomic<bool> movementHotkeyProcessing{false};

  // Device grabbing
  bool grabDevices = false;
  MouseMovementCallback mouseMovementCallback;

  // Event loop synchronization
  std::atomic<bool> eventLoopReady_{false};

  // Stall watchdog: the event thread heartbeats each iteration and tags the
  // phase it is in. A watchdog thread (Start/Stop lifecycle) logs when the
  // heartbeat stops, so a hotkey stall under load names its wedge instead
  // of being guessed at. Milliseconds since steady_clock epoch.
  std::atomic<int64_t> loopHeartbeatMs_{0};
  std::atomic<int> loopPhase_{0}; // 1=input-drain 2=executeFrame 3=poll 4=recheck
  std::thread watchdogThread_;
  void WatchdogLoop();

  // HotkeyExecutor for thread-safe callback execution
HotkeyExecutor *hotkeyExecutor = nullptr;
ExecutorMode executorMode_ = ExecutorMode::Scheduler;
std::mutex hotkeyExecMutex;
  std::unordered_set<std::string> executingHotkeys;
};

} // namespace havel
