#pragma once
#include "core/window/WindowBackend.hpp"
#include "core/display/DisplayManager.hpp"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace havel {

class X11Backend : public WindowBackend {
public:
  X11Backend();
  ~X11Backend() override;

  DisplayServer getDisplayServer() const override;
  WindowManagerDetector::WMType getWMType() const override;
  std::string getWMName() const override;
  bool isWMSupported() const override;

  wID getActiveWindow() override;
  pID getActiveWindowPID() override;
  std::string getActiveWindowProcess() override;
  std::string getActiveWindowTitle() override;
  std::string getActiveWindowClass() override;

  pID getWindowPID(wID id) override;
  std::string getWindowTitle(wID id) override;
  std::string getWindowClass(wID id) override;
  Rect getWindowPosition(wID id) override;
  bool isWindowActive(wID id) override;
  bool isWindowExists(wID id) override;
  bool isWindowFullscreen(wID id) override;

  wID findWindowByPID(pID pid) override;
  wID findWindowByProcessName(const std::string &processName) override;
  wID findWindowByClass(const std::string &className) override;
  wID findWindowByTitle(const std::string &title) override;

  wID newWindow(const std::string &name, std::vector<int> *dimensions,
                bool hide) override;

  bool moveWindow(wID id, int x, int y) override;
  bool resizeWindow(wID id, int width, int height) override;
  bool moveResizeWindow(wID id, int x, int y, int width, int height) override;
  bool closeWindow(wID id) override;
  bool focusWindow(wID id) override;
  bool minimizeWindow(wID id) override;
  bool maximizeWindow(wID id) override;
  bool restoreWindow(wID id) override;
  bool hideWindow(wID id) override;
  bool showWindow(wID id) override;
  bool setWindowOpacity(wID id, float opacity) override;
  bool setWindowAlwaysOnTop(wID id, bool onTop) override;
  bool toggleWindowFullscreen(wID id) override;
  bool centerWindow(wID id) override;
  bool snapWindow(wID id, int position, int padding) override;
  bool setWindowFloating(wID id, bool floating) override;

  // EWMH _NET_WM_STATE ops
  bool setWindowSticky(wID id, bool sticky) override;
  bool isWindowSticky(wID id) override;
  bool setWindowShaded(wID id, bool shaded) override;
  bool isWindowShaded(wID id) override;
  bool setWindowSkipTaskbar(wID id, bool skip) override;
  bool isWindowSkipTaskbar(wID id) override;
  bool setWindowSkipPager(wID id, bool skip) override;
  bool isWindowSkipPager(wID id) override;
  bool setWindowDecorated(wID id, bool decorated) override;
  bool isWindowDecorated(wID id) override;
  bool getWindowOpacity(wID id, double &outOpacity) override;
  bool getWindowFrameExtents(wID id, int &l, int &r, int &t, int &b) override;
  std::string getWindowType(wID id) override;
  bool setWindowOnAllDesktops(wID id) override;
  int getWindowDesktop(wID id) override;
  bool terminateWindow(wID id) override;
  bool killWindowClient(wID id) override;
  bool raiseWindow(wID id) override;
  bool lowerWindow(wID id) override;

  int getCurrentWorkspace() override;
  std::vector<WorkspaceInfo> getWorkspaces() override;
  bool switchToWorkspace(int workspace) override;
  bool moveWindowToWorkspace(wID id, int workspace) override;

  bool moveWindowToMonitor(wID id, int monitor) override;

  void startAltTab() override;
  void continueAltTab() override;
  void finishAltTab() override;

  std::vector<WindowInfo> getAllWindows() override;
  WindowInfo getWindowInfo(wID id) override;
  WindowInfo getActiveWindowInfo() override;

  wID getWindowParent(wID id) override;
  std::vector<wID> getWindowChildren(wID id) override;
  std::vector<std::pair<std::string, std::string>>
  getWindowProperties(wID id) override;
  std::vector<uint8_t> getWindowIcon(wID id, int &width,
                                     int &height) override;
  std::vector<uint8_t> captureWindow(wID id, int &width,
                                     int &height) override;

  std::string getProcessName(pid_t pid) override;
  std::string getProcessCmdline(pid_t pid) override;

  bool initialize() override;

  // Drop the active-window snapshot so the next getActiveWindow*() call
  // re-queries X11 instead of serving the stale pre-transition
  // id/title/class. Called on focus transitions before conditional-hotkey
  // conditions are (re-)evaluated: a condition's window.title() read must
  // observe the CURRENT focus, not the cached pre-alt-tab one.
  void shutdown() override;
  void invalidateActiveWindowCache() override;

  // Nonblocking active-window refresh. requestActiveWindowRefresh()
  // coalesces requests onto a worker thread so NO caller (notably the
  // conditional-hotkey gate on the input thread) ever blocks on an X11
  // round trip; getters serve last-known values while a refresh is in
  // flight. activeWindowGateFresh() is false from the moment a refresh is
  // requested until the worker has published it, which lets the gate fail
  // CLOSED (not stale-open) for window-dependent conditions.
  void requestActiveWindowRefresh() override;
  bool activeWindowGateFresh() const override;
  void simulateFocusEventForTest() {
    std::lock_guard lock(refreshMutex_);
    ++focusSerial_;
  }
  // Test seams (x11_gate_nonblocking_test): the hook replaces the X11
  // read on the worker; the cache setter primes last-known state.
  void setActiveWindowRefreshHookForTest(std::function<void()> fn);
  void setActiveWindowCacheForTest(wID id, const std::string &title,
                                   const std::string &className);
private:
  void refreshWorkerMain();
  wID getActiveWindowSync();
  std::string getActiveWindowTitleSync();
  std::string getActiveWindowClassSync();
  mutable std::mutex refreshMutex_;
  std::condition_variable refreshCv_;
  std::thread refreshThread_;
  bool refreshStop_ = false;
  // First-ever read is synchronous (no last-known state exists yet);
  // flips true after the first fetch/worker publication, then all reads
  // are nonblocking.
  bool initialFetchDone_ = false;
  bool refreshRequested_ = false;
  bool refreshInFlight_ = false;
  std::function<void()> refreshHookForTest_;
  // Focus-event serial: bumped on every _NET_ACTIVE_WINDOW PropertyNotify
  // observed by the worker (and by simulateFocusEventForTest). The gate is
  // fresh only when the cache was published after the latest focus event.
  uint64_t focusSerial_ = 0;
  uint64_t cacheSerial_ = 0;
  // Private X connection for the focus-event watch: XSelectInput masks are
  // per-connection, so the watch cannot clobber X11Adapter's root mask.
  Display *eventDisplay_ = nullptr;
  ::Window eventRoot_ = 0;
  bool eventWatchReady_ = false;
  void setupEventWatchLocked();
  bool drainFocusEventsLocked();
  WindowManagerDetector detector;
  std::string wmName;
  bool wmSupported{false};
  WindowManagerDetector::WMType wmType{};

  struct ActiveWindowCache {
    wID id{0};
    std::string title;
    std::string className;
    std::chrono::steady_clock::time_point lastUpdate;
  };
  ActiveWindowCache activeCache_;
  static constexpr auto CACHE_TTL = std::chrono::milliseconds(50);

  bool cacheValid() const {
    return std::chrono::steady_clock::now() - activeCache_.lastUpdate < CACHE_TTL;
  }

  struct WindowInfoCache {
    std::string title;
    std::string className;
    std::chrono::steady_clock::time_point lastUpdate;
  };
  std::unordered_map<wID, WindowInfoCache> windowInfoCache_;
  static constexpr auto WINDOW_CACHE_TTL = std::chrono::milliseconds(200);

  struct ActiveWindowContext {
    Display *display;
    ::Window root;
    wID activeWindowId;
  };
  std::optional<ActiveWindowContext> GetActiveWindowContext();
  std::string ReadProcFile(const std::string &path) const;
  bool InitializeX11();
  void ManageVirtualDesktops(int action);
};

} // namespace havel
