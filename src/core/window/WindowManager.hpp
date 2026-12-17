#include "havel-lang/common/Export.hpp"
#pragma once
#include "../../utils/Logger.hpp"
#include "WindowBackend.hpp"
#include "WindowBackendFactory.hpp"
#include "WindowQuery.hpp"
#include "core/config/ConfigManager.hpp"
#include "core/display/DisplayManager.hpp"
#include "types.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <vector>

namespace havel {

class CompositorBridge;

struct WindowStats {
  wID id;
  std::string className;
  std::string title;
  bool isFullscreen;
  int x, y, width, height;
};

class HAVEL_EXPORT WindowManager {
public:
  WindowManager();
  ~WindowManager() = default;
  static WindowManager &get() {
    static WindowManager instance;
    return instance;
  }
  static str defaultTerminal;
  static WindowStats activeWindow;

  static wID GetActiveWindow();
  static pID GetActiveWindowPID();
  static std::string GetActiveWindowProcess();
  static std::string GetActiveWindowTitle();
  static pID GetWindowPID(wID id);
  static std::string GetWindowTitle(wID id);
  static std::string GetWindowClass(wID id);
  static wID GetWindowParent(wID id);
  static std::vector<wID> GetWindowChildren(wID id);
  static std::vector<std::pair<std::string, std::string>>
  GetWindowProperties(wID id);
  static std::vector<uint8_t> GetWindowIcon(wID id, int &width, int &height);
  static std::vector<uint8_t> CaptureWindow(wID id, int &width, int &height);
  static wID GetwIDByPID(pID pid);
  static wID GetwIDByProcessName(cstr processName);
  static wID FindByClass(cstr className);
  static wID FindByTitle(cstr title);
  static wID Find(cstr identifier);
  static wID FindWindowInGroup(cstr groupName);
  static wID NewWindow(cstr name, std::vector<int> *dimensions = nullptr,
                       bool hide = false);

  std::string GetCurrentWMName() const;
  bool IsWMSupported() const;
  static bool IsX11();
  static bool IsWayland();
  void All();

  static void AddGroup(cstr groupName, cstr identifier);
  static void LoadGroupsFromConfig();
  static std::vector<std::string> GetGroupNames();
  static std::vector<std::string> GetGroupWindows(cstr groupName);
  static bool IsWindowInGroup(cstr windowTitle, cstr groupName);

  static void AltTab();
  static void UpdatePreviousActiveWindow();

  static str GetIdentifierType(cstr identifier);
  static str GetIdentifierValue(cstr identifier);
  static str getProcessName(pid_t windowPID);
  static str getProcessCmdline(pid_t windowPID);

  static void MoveToCorners(int direction, int distance = 10);
  static bool Resize(wID windowId, int width, int height,
                     bool fullscreen = false);
  static bool SetResolution(wID windowId, const std::string &resolution);
  static bool Resize(const std::string &windowTitle, int width, int height,
                     bool fullscreen = false);
  static bool Move(wID windowId, int x, int y, bool centerOnScreen = false);
  static bool Move(const std::string &windowTitle, int x, int y,
                   bool centerOnScreen = false);
  static bool Center(const std::string &windowTitle);
  static bool Center(wID windowId);
  static bool MoveToCorner(wID windowId, const std::string &corner);
  static bool MoveToMonitor(wID windowId, int monitorIndex);
  static bool MoveResize(wID windowId, int x, int y, int width, int height);
  static void ResizeToCorner(int direction, int distance = 10);
  static void ToggleAlwaysOnTop();
  static void SendToMonitor(int monitorIndex);
  static void SnapWindow(wID windowId, int position);
  static void RotateWindow();
  static void ManageVirtualDesktops(int action);
  static void WindowSpy();
  static void MouseDrag();
  static void ClickThrough();
  static void ToggleClickLock();
  static void AltTabMenu();
  static void WinClose();
  static void WinMinimize();
  static void WinMaximize();
  static void WinRestore();
  static void WinHide(wID win);
  static void WinShow(wID win);
  static void WinTransparent();
  static void WinMoveResize();
  static void WinSetAlwaysOnTop(bool onTop);
  static void SnapWindowWithPadding(int position, int padding);

  static std::string GetActiveWindowClass();
  static void MoveWindowToNextMonitor();
  static void ToggleFullscreen(wID windowId);
  static bool IsWindowFullscreen(wID windowId);

  static CompositorBridge *GetCompositorBridge();
  static void InitializeCompositorBridge();
  static void ShutdownCompositorBridge();

  static WindowInfo getActiveWindowInfo();
  static std::vector<WindowInfo> getAllWindows();
  static WindowInfo getWindowInfo(wID id);
  static void InvalidateActiveWindowCache();
  // Gate-facing freshness (conditional hotkeys): RequestActiveWindowRefresh
  // never blocks; ActiveWindowGateFresh is false until the worker has
  // published the latest focus state.
  static void RequestActiveWindowRefresh();
  static bool ActiveWindowGateFresh();
  static uint64_t getActiveWindow();
  static bool focusWindow(uint64_t id);
  static bool closeWindow(uint64_t id);
  static bool moveWindow(uint64_t id, int x, int y);
  static bool resizeWindow(uint64_t id, int width, int height);
  static bool moveResizeWindow(uint64_t id, int x, int y, int width,
                               int height);
  static bool maximizeWindow(uint64_t id);
  static bool minimizeWindow(uint64_t id);
  static bool restoreWindow(uint64_t id);
  static bool hideWindow(uint64_t id);
  static bool showWindow(uint64_t id);
  static bool toggleFullscreen(uint64_t id);
  static bool setFloating(uint64_t id, bool floating);
  static bool centerWindow(uint64_t id);
  static bool snapWindow(uint64_t id, int position);
  static bool moveWindowToWorkspace(uint64_t id, int workspace);
  static bool setAlwaysOnTop(uint64_t id, bool onTop);
  static bool moveWindowToMonitor(uint64_t id, int monitor);

  static std::vector<WorkspaceInfo> getWorkspaces();
  static bool switchToWorkspace(int workspace);
  static int getCurrentWorkspace();

  static std::vector<std::string> getGroupNames();
  static std::vector<WindowInfo> getGroupWindows(const std::string &groupName);
  static bool addWindowToGroup(uint64_t id, const std::string &groupName);
  static bool removeWindowFromGroup(uint64_t id, const std::string &groupName);

  WindowBackend &getBackend() { ensureBackend(); return *backend_; }
  const WindowBackend &getBackend() const { return *backend_; }

private:
  bool InitializeX11();
  void ensureBackend();

  std::string DetectWindowManager() const;
  bool CheckWMProtocols() const;

  std::string wmName;
  bool wmSupported{false};
  WindowManagerDetector::WMType wmType{};

  static wID previousActiveWindow;
  std::unique_ptr<WindowBackend> backend_;
  std::once_flag backendInitFlag_;
};

} // namespace havel
