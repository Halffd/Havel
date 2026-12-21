#include "Launcher.hpp"
#include "core/util/Env.hpp"
#include "utils/Logger.hpp"
#include "utils/SafeExec.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <tlhelp32.h>
#include <windows.h>
#else
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <time.h>
#include <utility>

#ifdef _WIN32
#pragma comment(lib, "shell32.lib")
#endif

#ifndef _WIN32
// Make sure SIGPIPE can never terminate the process.
//
// SIGPIPE's default disposition is to kill the process. The runtime installs
// a flag-only handler for it in SignalHandler::InstallAsyncHandlers, but
// that only happens when an EventListener exists; in every other mode
// (headless scripts, the smoke runner) the disposition stays SIG_DFL and a
// write to a pipe whose reader is gone killed havel (observed: the smoke
// suite reported "test_process_pipe (exit=-13)", i.e. killed by signal 13).
// Ignore it once per process, but only when nothing else installed a
// handler - an existing handler stays in charge.
static void ensureSigpipeIgnored() {
  static std::once_flag once;
  std::call_once(once, [] {
    struct sigaction current;
    if (sigaction(SIGPIPE, nullptr, &current) != 0)
      return;
    if (current.sa_handler != SIG_DFL)
      return; // someone else already handles it
    struct sigaction sa;
    sa.sa_handler = SIG_IGN;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, nullptr);
  });
}

// Write to a pipe without dying on SIGPIPE.
//
// A pipeline stage that exits early (`... | head -1`) closes the read end
// while the parent is still feeding it; the next write() then raises
// SIGPIPE. Block SIGPIPE on the calling thread around the write and drain
// the pending signal: the write returns EPIPE and the caller treats it like
// any other short write, exactly as it already does.
static ssize_t writeNoSigpipe(int fd, const void *buf, size_t count) {
  ensureSigpipeIgnored();

  sigset_t blockSet, oldSet;
  sigemptyset(&blockSet);
  sigaddset(&blockSet, SIGPIPE);
  if (pthread_sigmask(SIG_BLOCK, &blockSet, &oldSet) != 0)
    return write(fd, buf, count);

  ssize_t written = write(fd, buf, count);

  // SIGPIPE raised while blocked is pending on this thread; consume it so
  // it cannot be delivered later, when the mask is restored. sigtimedwait
  // with a zero timeout returns immediately (EAGAIN when nothing pending).
  struct timespec zero = {0, 0};
  sigtimedwait(&blockSet, nullptr, &zero);
  pthread_sigmask(SIG_SETMASK, &oldSet, nullptr);
  return written;
}

// Outcome of pumpChildPipes().
struct PipePumpResult {
  std::string out;
  std::string err;
  int status = 0;      // raw waitpid() status of the child
  bool exited = false; // child was reaped
  std::string error;
};

// Feed the child's stdin, drain its stdout/stderr and reap it, all in one
// poll loop.
//
// Two deadlocks are avoided by doing this concurrently:
//  * Waiting for the child before draining stdout deadlocks as soon as the
//    child writes more than the pipe buffer (64 KiB on Linux) - it blocks
//    in write() while the parent blocks in waitpid().
//  * Feeding stdin before draining stdout deadlocks when the child writes
//    output before consuming all of its input (e.g. `cat` with a large
//    input): the parent blocks in write(stdin) while the child blocks in
//    write(stdout).
//
// The caller owns the fds; they are closed here. stdinFd is the write end
// (it is closed as soon as all input was written, so the child sees EOF);
// stdoutFd/stderrFd are the read ends.
static PipePumpResult pumpChildPipes(pid_t pid, int stdinFd, int stdoutFd,
                                     int stderrFd, const std::string &input,
                                     uint32_t timeoutMs) {
  PipePumpResult res;

  for (int fd : {stdinFd, stdoutFd, stderrFd}) {
    if (fd >= 0) {
      int flags = fcntl(fd, F_GETFL, 0);
      if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
  }

  // The child sees EOF on stdin when the input is empty: close the write
  // end right away instead of leaving it open for the whole run.
  bool stdinOpen = stdinFd >= 0;
  size_t written = 0;
  if (stdinOpen && input.empty()) {
    close(stdinFd);
    stdinOpen = false;
  }

  bool stdoutOpen = stdoutFd >= 0;
  bool stderrOpen = stderrFd >= 0;
  auto start = std::chrono::steady_clock::now();

  while (true) {
    // Reap the child first: once it is gone the remaining pipe content is
    // still ours to read, but no new data can arrive.
    pid_t w = waitpid(pid, &res.status, WNOHANG);
    if (w == -1) {
      res.error = "waitpid failed: " + std::string(strerror(errno));
      break;
    }
    if (w > 0) {
      res.exited = true;
      break;
    }

    if (timeoutMs > 0) {
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
      if (elapsed >= timeoutMs) {
        // Kill the child's whole process group (children get
        // POSIX_SPAWN_SETPGROUP, so -pid is the group) so shell pipelines
        // leave no orphans, then escalate to SIGKILL.
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        res.status = status;
        res.exited = true;
        res.error = "Process timed out";
        break;
      }
    }

    struct pollfd fds[3];
    int nfds = 0;
    int stdinIdx = -1, stdoutIdx = -1, stderrIdx = -1;
    if (stdinOpen) {
      fds[nfds] = {stdinFd, POLLOUT, 0};
      stdinIdx = nfds++;
    }
    if (stdoutOpen) {
      fds[nfds] = {stdoutFd, POLLIN, 0};
      stdoutIdx = nfds++;
    }
    if (stderrOpen) {
      fds[nfds] = {stderrFd, POLLIN, 0};
      stderrIdx = nfds++;
    }

    if (nfds == 0) {
      // Nothing left to read or write: wait for the child, honouring the
      // timeout.
      while (true) {
        pid_t r = waitpid(pid, &res.status, WNOHANG);
        if (r == -1) {
          res.error = "waitpid failed: " + std::string(strerror(errno));
          break;
        }
        if (r > 0) {
          res.exited = true;
          break;
        }
        if (timeoutMs > 0) {
          auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
          if (elapsed >= timeoutMs) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            int status = 0;
            waitpid(pid, &status, 0);
            res.status = status;
            res.exited = true;
            res.error = "Process timed out";
            break;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      break;
    }

    // Short timeout so the timeout check and the reap stay responsive even
    // when the child produces no output at all.
    int n = poll(fds, nfds, 50);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      res.error = "poll failed: " + std::string(strerror(errno));
      break;
    }

    if (stdinIdx >= 0 && (fds[stdinIdx].revents & (POLLOUT | POLLERR | POLLHUP))) {
      ssize_t w = writeNoSigpipe(stdinFd, input.data() + written,
                                 input.size() - written);
      if (w > 0) {
        written += static_cast<size_t>(w);
      } else if (w < 0 && errno != EINTR && errno != EAGAIN &&
                 errno != EWOULDBLOCK) {
        // EPIPE: the child closed stdin (or exited). Stop feeding it.
        close(stdinFd);
        stdinOpen = false;
      }
      if (stdinOpen && written >= input.size()) {
        close(stdinFd);
        stdinOpen = false;
      }
    }

    char buffer[4096];
    if (stdoutIdx >= 0 &&
        (fds[stdoutIdx].revents & (POLLIN | POLLHUP | POLLERR))) {
      ssize_t r = read(stdoutFd, buffer, sizeof(buffer));
      if (r > 0) {
        res.out.append(buffer, static_cast<size_t>(r));
      } else if (r == 0) {
        stdoutOpen = false; // EOF
      } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
        stdoutOpen = false;
      }
    }
    if (stderrIdx >= 0 &&
        (fds[stderrIdx].revents & (POLLIN | POLLHUP | POLLERR))) {
      ssize_t r = read(stderrFd, buffer, sizeof(buffer));
      if (r > 0) {
        res.err.append(buffer, static_cast<size_t>(r));
      } else if (r == 0) {
        stderrOpen = false; // EOF
      } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
        stderrOpen = false;
      }
    }
  }

  // Drain whatever is left in the pipes after the child exited.
  char buffer[4096];
  while (stdoutOpen) {
    ssize_t r = read(stdoutFd, buffer, sizeof(buffer));
    if (r > 0) {
      res.out.append(buffer, static_cast<size_t>(r));
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
    break;
  }
  while (stderrOpen) {
    ssize_t r = read(stderrFd, buffer, sizeof(buffer));
    if (r > 0) {
      res.err.append(buffer, static_cast<size_t>(r));
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
    break;
  }

  if (stdinOpen)
    close(stdinFd);
  // stdoutFd/stderrFd are closed unconditionally: the loop above only
  // clears the "still has data" flag on EOF, it never closes them.
  if (stdoutFd >= 0)
    close(stdoutFd);
  if (stderrFd >= 0)
    close(stderrFd);
  return res;
}
#endif

namespace havel {

ProcessResult Launcher::run(const std::string &executableIn,
                            const std::vector<std::string> &argsIn,
                            const LaunchParams &params) {
  if (executableIn.empty()) {
    return {-1, -1, false, "Empty executable path"};
  }

  // Direct exec (argv vector) has no shell to perform tilde/`~user`
  // expansion, so `run(["cat", "~/f"])` used to exec a literal "~/f" and
  // exit non-zero. Expand the argv elements ourselves; the argv/executable
  // copies are local, so this is cheap. The shell form (`Method::Shell`)
  // runs under /bin/sh -c, which expands on its own and is left untouched.
  std::string executable = expandPath(executableIn);
  std::vector<std::string> args;
  args.reserve(argsIn.size());
  for (const auto &a : argsIn) {
    if (!a.empty() && a[0] == '~') {
      args.push_back(expandPath(a));
    } else {
      args.push_back(a);
    }
  }

  auto start = std::chrono::steady_clock::now();
  ProcessResult result;
  try {
    if (params.method == Method::Shell) {
      debug("Running shell command: " + executable);
      result = executeShell(buildCommandLine(executable, args), params);
    } else {
      debug("Running command: " + executable);
#ifdef _WIN32
      result = executeWindows(executable, args, params);
#else
      result = executeUnix(executable, args, params);
#endif
    }
  } catch (const std::exception &e) {
    result.error = e.what();
    result.success = false;
  }

  auto end = std::chrono::steady_clock::now();
  result.executionTimeMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(end - start)
          .count();
  debug("Execution time: " + std::to_string(result.executionTimeMs) + " ms");
  return result;
}

ProcessResult Launcher::run(const std::string &commandLine,
                            const LaunchParams &params) {
  if (params.method == Method::Shell || isShellCommand(commandLine)) {
    LaunchParams shellParams = params;
    shellParams.method = Method::Shell;
    debug("Running command as shell: " + commandLine);
    return executeShell(commandLine, shellParams);
  }

  auto args = parseCommandLine(commandLine);
  if (args.empty()) {
    return {-1, -1, false, "Invalid command line"};
  }

  std::string executable = args[0];
  args.erase(args.begin());
  std::string argsString = "";
  for (const auto &arg : args) {
    argsString += arg + " ";
  }
  debug("Running command: " + executable + " " + argsString);
  return run(executable, args, params);
}

ProcessResult Launcher::runSync(const std::string &cmd) {
  LaunchParams params;
  params.method = Method::Shell; // Use shell method to capture output properly
  return run(cmd, params);
}

ProcessResult Launcher::runAsync(const std::string &cmd) {
  return run(cmd, {Method::Async});
}

ProcessResult Launcher::runHidden(const std::string &cmd) {
  return run(cmd, {Method::Sync, WindowState::Hidden});
}

ProcessResult Launcher::runShell(const std::string &cmd) {
  LaunchParams params;
  params.method = Method::Shell;
  debug("Running shell command: " + cmd);
  return executeShell(cmd, params);
}

ProcessResult Launcher::runShellDetached(const std::string &cmd) {
  LaunchParams params;
  params.method = Method::Shell;
  params.detachFromParent = true; // This makes it survive parent death
  params.windowState = WindowState::Hidden; // Optional: run hidden

  debug("Running detached shell command: " + cmd);
  return executeShell(cmd, params);
}

ProcessResult Launcher::runDetached(const std::string &cmd) {
  LaunchParams params;
  params.method = Method::Async;
  params.windowState = WindowState::Normal;
  params.priority = Priority::Normal;
  params.detachFromParent = true;

  // Use shell execution to preserve shell features
  debug("Running detached command with shell: " + cmd);
  return executeShell(cmd, params);
}

ProcessResult Launcher::runDetached(const std::string &executable,
                                    const std::vector<std::string> &args) {
  if (executable.empty()) {
    return {-1, -1, false, "Empty executable path"};
  }
  LaunchParams params;
  params.method = Method::Async;
  params.windowState = WindowState::Normal;
  params.priority = Priority::Normal;
  params.detachFromParent = true;

  debug("Running detached command: " + executable);
  return run(executable, args, params);
}

// Wait for an externally spawned child while draining its pipes.
//
// The wait and the drain MUST happen at the same time: waiting first
// deadlocks every child that writes more than the pipe buffer (64 KiB on
// Linux), because the child blocks in write() while the parent blocks in
// waitpid(). pumpChildPipes() already implements the concurrent
// feed/drain/reap loop used by the synchronous launch paths; this reuses it
// instead of duplicating the logic.
ProcessResult Launcher::waitAndDrain(int64_t pid, int stdoutFd, int stderrFd) {
  ProcessResult result;
  result.pid = pid;
#ifdef _WIN32
  (void)stdoutFd;
  (void)stderrFd;
  result.error = "process.wait() is not supported on Windows";
  result.success = false;
  return result;
#else
  if (pid <= 0) {
    result.error = "process not started";
    result.success = false;
    return result;
  }

  pid_t childPid = static_cast<pid_t>(pid);
  PipePumpResult pump =
      pumpChildPipes(childPid, -1, stdoutFd, stderrFd, "", 0);

  result.out = std::move(pump.out);
  result.err = std::move(pump.err);
  if (!pump.error.empty()) {
    result.error = pump.error;
  }
  if (pump.exited) {
    if (WIFEXITED(pump.status)) {
      result.exitCode = WEXITSTATUS(pump.status);
    } else if (WIFSIGNALED(pump.status)) {
      // Negative exit code for a signalled child: the spawn/wait contract
      // reports "killed by signal N" as -N.
      result.exitCode = -WTERMSIG(pump.status);
    }
  }
  result.success = result.error.empty() && result.exitCode == 0;
  return result;
#endif
}

ProcessResult Launcher::terminal(const std::string &command,
                                 const std::string &terminalType) {
#ifdef _WIN32
  std::string term = terminalType.empty() ? "cmd" : terminalType;
  std::string fullCmd;

  if (term == "powershell" || term == "pwsh") {
    fullCmd = "powershell.exe";
    return run(fullCmd, {"-Command", command}, {Method::Sync});
  } else {
    fullCmd = "cmd.exe";
    return run(fullCmd, {"/c", command}, {Method::Sync});
  }
#else
  std::string term = terminalType;
  if (term.empty()) {
    // Auto-detect available terminal
    const std::vector<std::string> terminals = {
        "gnome-terminal", "konsole", "xfce4-terminal", "xterm", "lxterminal"};

    for (const auto &t : terminals) {
      if (Launcher::runShell(("which " + t + " > /dev/null 2>&1")).exitCode ==
          0) {
        term = t;
        break;
      }
    }

    if (term.empty()) {
      return {-1, -1, false, "No terminal found"};
    }
  }

  if (term == "gnome-terminal") {
    return run(term, {"--", "sh", "-c", command});
  } else if (term == "konsole") {
    return run(term, {"-e", "sh", "-c", command});
  } else {
    return run(term, {"-e", "sh", "-c", command});
  }
#endif
}

#ifdef _WIN32
ProcessResult Launcher::executeWindows(const std::string &executable,
                                       const std::vector<std::string> &args,
                                       const LaunchParams &params) {
  // Resolve the executable path and working directory
  std::string resolvedExe = resolveExecutable(executable);
  std::string workingDir = params.workingDir.empty()
                               ? Env::current()
                               : Env::expand(params.workingDir);

  STARTUPINFOA si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};

  applyWindowsStartupInfo(si, params.windowState);
  DWORD creationFlags = getWindowsCreationFlags(params);

  std::string cmdLine = buildCommandLine(executable, args);
  std::string workDir =
      params.workingDir.empty() ? std::string() : params.workingDir;

  BOOL success = CreateProcessA(
      executable.c_str(), cmdLine.empty() ? nullptr : &cmdLine[0], nullptr,
      nullptr, params.inheritHandles, creationFlags, nullptr,
      workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);

  if (!success) {
    DWORD error = GetLastError();
    return {-1, -1, false, "CreateProcess failed: " + std::to_string(error)};
  }

  ProcessResult result;
  result.pid = pi.dwProcessId;
  result.success = true;

  // Set priority if specified
  if (params.priority != Priority::Normal) {
    SetPriorityClass(pi.hProcess, getWindowsPriorityClass(params.priority));
  }

  if (params.method == Method::Sync) {
    if (params.timeoutMs > 0) {
      DWORD waitResult = WaitForSingleObject(pi.hProcess, params.timeoutMs);
      if (waitResult == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, -1);
        result.error = "Process timed out";
        result.success = false;
      }
    } else {
      WaitForSingleObject(pi.hProcess, INFINITE);
    }

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = exitCode;
  }

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  return result;
}

void Launcher::applyWindowsStartupInfo(STARTUPINFOA &si, WindowState state) {
  si.dwFlags = STARTF_USESHOWWINDOW;

  switch (state) {
  case WindowState::Hidden:
    si.wShowWindow = SW_HIDE;
    break;
  case WindowState::Minimized:
    si.wShowWindow = SW_SHOWMINIMIZED;
    break;
  case WindowState::Maximized:
    si.wShowWindow = SW_SHOWMAXIMIZED;
    break;
  case WindowState::Unfocused:
    si.wShowWindow = SW_SHOWNOACTIVATE;
    break;
  default:
    si.wShowWindow = SW_SHOWNORMAL;
    break;
  }
}

DWORD Launcher::getWindowsCreationFlags(const LaunchParams &params) {
  DWORD flags = 0;

  if (params.windowState == WindowState::Hidden) {
    flags |= CREATE_NO_WINDOW;
  } else {
    flags |= CREATE_NEW_CONSOLE;
  }

  // Add process group and detach flags if requested
  if (params.detachFromParent) {
    flags |= CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS;
  }

  return flags;
}

DWORD Launcher::getWindowsPriorityClass(Priority priority) {
  switch (priority) {
  case Priority::Idle:
    return IDLE_PRIORITY_CLASS;
  case Priority::BelowNormal:
    return BELOW_NORMAL_PRIORITY_CLASS;
  case Priority::Normal:
    return NORMAL_PRIORITY_CLASS;
  case Priority::AboveNormal:
    return ABOVE_NORMAL_PRIORITY_CLASS;
  case Priority::High:
    return HIGH_PRIORITY_CLASS;
  case Priority::Realtime:
    return REALTIME_PRIORITY_CLASS;
  default:
    return NORMAL_PRIORITY_CLASS;
  }
}

#else // Unix implementation

ProcessResult Launcher::executeUnix(const std::string &executable,
                                    const std::vector<std::string> &args,
                                    const LaunchParams &params) {
  // Create pipes for output capture when not detaching
  int pipe_stdout[2] = {-1, -1};
  int pipe_stderr[2] = {-1, -1};
  int pipe_stdin[2] = {-1, -1};

  // Create pipes for output capture unless detaching
  if (!params.detachFromParent && params.method == Method::Sync) {
    if (pipe(pipe_stdout) == -1 || pipe(pipe_stderr) == -1 ||
        pipe(pipe_stdin) == -1) {
      return {-1, -1, false,
              "Failed to create pipes: " + std::string(strerror(errno))};
    }
  }

  // Use posix_spawn instead of fork to avoid deadlock in multi-threaded process
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);

  // Redirect stdin/stdout/stderr if needed
  if (!params.detachFromParent && params.method == Method::Sync) {
    // Child reads stdin from the pipe (LaunchParams.input / pipeline stage)
    posix_spawn_file_actions_addclose(&actions, pipe_stdin[1]);
    posix_spawn_file_actions_adddup2(&actions, pipe_stdin[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipe_stdin[0]);

    // Close read ends of output pipes in child (we only need write ends)
    posix_spawn_file_actions_addclose(&actions, pipe_stdout[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_stderr[0]);
    
    // Duplicate write ends to stdout/stderr
    posix_spawn_file_actions_adddup2(&actions, pipe_stdout[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipe_stderr[1], STDERR_FILENO);
    
    // Close the original write fds after dup2 (they're duplicated now)
    posix_spawn_file_actions_addclose(&actions, pipe_stdout[1]);
    posix_spawn_file_actions_addclose(&actions, pipe_stderr[1]);
  } else if (params.detachFromParent) {
    // Detached: close inherited fds (grabbed devices, X11 sockets, eventfds)
    // so the child cannot hold device grabs open or receive our wakeup reads.
    // Same hygiene as the detached shell path.
    for (int fd = 3; fd < 256; ++fd) {
      posix_spawn_file_actions_addclose(&actions, fd);
    }
    if (params.windowState == WindowState::Hidden) {
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                       O_RDWR, 0);
      posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null",
                                       O_RDWR, 0);
      posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                       O_RDWR, 0);
    }
  }

  // Prepare argv - must include executable as argv[0]
  std::vector<char *> argv;
  argv.reserve(args.size() + 2);
  argv.push_back(const_cast<char *>(executable.c_str()));  // argv[0] = executable
  for (const auto &arg : args) {
    argv.push_back(const_cast<char *>(arg.c_str()));
  }
  argv.push_back(nullptr);

  pid_t pid;
  // Own process group + clean signal mask: the child must not share havel's
  // process group (group-directed SIGTERM from wrappers/scripts killed the
  // whole havel process) and must not inherit our blocked-signal mask
  // (SIGTERM/SIGHUP are blocked on the main thread for signalfd).
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  sigset_t emptyMask;
  sigemptyset(&emptyMask);
  (void)posix_spawnattr_setsigmask(&attr, &emptyMask);
  if (params.detachFromParent) {
    // A detached child must survive the parent's session ending, so it gets
    // its OWN session (POSIX_SPAWN_SETSID) - a new process group alone would
    // still leave it in the parent's session.
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                             POSIX_SPAWN_SETSID);
  } else {
    // Own process group + clean signal mask: the child must not share havel's
    // process group (group-directed SIGTERM from wrappers/scripts killed the
    // whole havel process) and must not inherit our blocked-signal mask
    // (SIGTERM/SIGHUP are blocked on the main thread for signalfd).
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                             POSIX_SPAWN_SETPGROUP);
    (void)posix_spawnattr_setpgroup(&attr, 0);
  }

  int spawn_result = posix_spawnp(&pid, executable.c_str(), &actions, &attr,
                                  argv.data(), environ);
  posix_spawnattr_destroy(&attr);

  // Clean up file actions
  posix_spawn_file_actions_destroy(&actions);

  if (spawn_result != 0) {
    if (!params.detachFromParent && params.method == Method::Sync) {
      close(pipe_stdin[0]);
      close(pipe_stdin[1]);
      close(pipe_stdout[0]);
      close(pipe_stdout[1]);
      close(pipe_stderr[0]);
      close(pipe_stderr[1]);
    }
    return {-1, -1, false,
            "posix_spawn failed: " + std::string(strerror(spawn_result))};
  }

  // Parent process continues here - posix_spawn handles fork/exec internally
  ProcessResult result;
  result.pid = pid;
  result.success = true;

  // Close write ends of pipes in parent
  if (!params.detachFromParent && params.method == Method::Sync) {
    close(pipe_stdout[1]);
    close(pipe_stderr[1]);
    close(pipe_stdin[0]);
    pipe_stdin[0] = -1;
  }

  if (params.method == Method::Sync) {
    int status = 0;
    pid_t waitResult;

    if (!params.detachFromParent) {
      // Feed stdin, drain stdout/stderr and reap the child in one poll
      // loop. Doing the wait before the drain deadlocked every child that
      // wrote more than the pipe buffer (64 KiB on Linux); feeding stdin
      // before the drain deadlocked children that write before they
      // consume their input.
      PipePumpResult pump = pumpChildPipes(pid, pipe_stdin[1], pipe_stdout[0],
                                           pipe_stderr[0], params.input,
                                           params.timeoutMs);
      pipe_stdin[1] = -1;
      pipe_stdout[0] = -1;
      pipe_stderr[0] = -1;

      result.out = std::move(pump.out);
      result.err = std::move(pump.err);
      if (!pump.error.empty()) {
        result.error = pump.error;
        result.success = false;
      }
      if (pump.exited) {
        if (WIFEXITED(pump.status)) {
          result.exitCode = WEXITSTATUS(pump.status);
        } else if (WIFSIGNALED(pump.status)) {
          result.exitCode = -WTERMSIG(pump.status);
        }
      }
    } else {
      // For detached processes, just wait normally
      if (params.timeoutMs > 0) {
        // Implement timeout using signals (simplified)
        waitResult = waitpid(pid, &status, WNOHANG);
        if (waitResult == 0) {
          // Still running, kill after timeout (group + escalation)
          std::this_thread::sleep_for(
              std::chrono::milliseconds(params.timeoutMs));
          kill(-pid, SIGTERM);
          kill(pid, SIGTERM);
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          kill(-pid, SIGKILL);
          waitpid(pid, &status, 0);
          result.error = "Process timed out";
        }
      } else {
        waitResult = waitpid(pid, &status, 0);
      }

      if (waitResult > 0) {
        if (WIFEXITED(status)) {
          result.exitCode = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
          result.exitCode = -WTERMSIG(status);
        }
      }
    }
  }

  // Clean up pipes (the read ends were closed by the pump; the write ends
  // were closed right after spawn).
  if (!params.detachFromParent && params.method == Method::Sync) {
    if (pipe_stdout[0] >= 0)
      close(pipe_stdout[0]);
    if (pipe_stderr[0] >= 0)
      close(pipe_stderr[0]);
    if (pipe_stdin[1] >= 0)
      close(pipe_stdin[1]);
  }

  return result;
}

int Launcher::getUnixNiceValue(Priority priority) {
  switch (priority) {
  case Priority::Idle:
    return 19;
  case Priority::BelowNormal:
    return 10;
  case Priority::Normal:
    return 0;
  case Priority::AboveNormal:
    return -10;
  case Priority::High:
    return -20;
  case Priority::Realtime:
    return -20; // Best we can do without real-time scheduling
  default:
    return 0;
  }
}

void Launcher::setupUnixEnvironment(const LaunchParams &params) {
  for (const auto &env : params.environment) {
    size_t pos = env.find('=');
    if (pos != std::string::npos) {
      std::string name = env.substr(0, pos);
      std::string value = env.substr(pos + 1);
      setenv(name.c_str(), value.c_str(), 1);
    }
  }
}

#endif

namespace {
std::mutex g_processMutex;
std::unordered_map<int64_t, std::thread> g_activeProcesses;

void cleanupProcess(int64_t pid) {
  std::lock_guard<std::mutex> lock(g_processMutex);
  auto it = g_activeProcesses.find(pid);
  if (it != g_activeProcesses.end()) {
    if (it->second.joinable()) {
      it->second.detach();
    }
    g_activeProcesses.erase(it);
  }
}

    [[maybe_unused]] void waitForProcess(int64_t pid, std::function<void(int)> callback) {
  std::thread([pid, callback]() {
    int status = 0;
#ifdef _WIN32
    HANDLE hProcess =
        OpenProcess(PROCESS_ALL_ACCESS, FALSE, static_cast<DWORD>(pid));
    if (hProcess) {
      WaitForSingleObject(hProcess, INFINITE);
      DWORD exitCode = 0;
      GetExitCodeProcess(hProcess, &exitCode);
      CloseHandle(hProcess);
      status = static_cast<int>(exitCode);
    }
#else
    waitpid(static_cast<pid_t>(pid), &status, 0);
#endif
    callback(status);
    cleanupProcess(pid);
  }).detach();
}
} // namespace

ProcessResult Launcher::executeShell(const std::string &command,
                                     const LaunchParams &params) {
  ProcessResult result;

#ifdef _WIN32
  // For Windows, we'll create a simple process without stdout capture for now
  // Windows stdout capture would require more complex pipe handling
  STARTUPINFOA si = {sizeof(STARTUPINFOA)};
  PROCESS_INFORMATION pi = {0};

  // Prepare command line
  std::string cmd = "cmd.exe /c " + command;

  // Set up process creation flags
  DWORD creationFlags = 0;
  if (params.windowState == WindowState::Hidden) {
    creationFlags |= CREATE_NO_WINDOW;
  }

  // Add process group and detach flags if requested
  if (params.detachFromParent) {
    creationFlags |= CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS;
  }

  // Create the process
  if (!CreateProcessA(NULL, // No module name (use command line)
                      const_cast<char *>(cmd.c_str()), // Command line
                      NULL,          // Process handle not inheritable
                      NULL,          // Thread handle not inheritable
                      FALSE,         // Set handle inheritance to FALSE
                      creationFlags, // Creation flags
                      NULL,          // Use parent's environment block
                      params.workingDir.empty() ? NULL
                                                : params.workingDir.c_str(),
                      &si, // Pointer to STARTUPINFO structure
                      &pi  // Pointer to PROCESS_INFORMATION structure
                      )) {
    result.error = "CreateProcess failed: " + std::to_string(GetLastError());
    result.success = false;
    return result;
  }

  result.pid = static_cast<int64_t>(pi.dwProcessId);

  if (params.method == Method::Async) {
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    result.success = true;
    return result;
  }

  // Wait for the process to complete or timeout
  DWORD waitResult = WaitForSingleObject(
      pi.hProcess, params.timeoutMs > 0 ? params.timeoutMs : INFINITE);

  if (waitResult == WAIT_TIMEOUT) {
    // Process timed out, terminate it
    TerminateProcess(pi.hProcess, 1);
    result.error = "Process timed out";
    result.success = false;
  } else if (waitResult == WAIT_OBJECT_0) {
    // Process completed
    DWORD exitCode;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);
    result.success = true;
  } else {
    // Some other error
    result.error =
        "WaitForSingleObject failed: " + std::to_string(GetLastError());
    result.success = false;
  }

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  // For Windows, we currently don't capture stdout/stderr
  // Future implementation would need to use CreatePipe and redirect handles
  result.out = "";
  result.err = "";

#else
  // Unix implementation with proper shell support
  int pipe_stdin[2] = {-1, -1};
  int pipe_stdout[2] = {-1, -1};
  int pipe_stderr[2] = {-1, -1};

  // Create pipes for IPC (skip if detached)
  if (!params.detachFromParent) {
    if (pipe(pipe_stdin) == -1 || pipe(pipe_stdout) == -1 ||
        pipe(pipe_stderr) == -1) {
      result.error = "Failed to create pipes: " + std::string(strerror(errno));
      result.success = false;
      return result;
    }
  }

  // posix_spawn instead of fork(): fork() in this multithreaded process is
  // unsafe (the child can inherit held mutexes and deadlock pre-exec) and
  // it leaked every grabbed evdev/X11 fd into the child while keeping the
  // child in havel's process group. Children in our process group receive
  // group-directed SIGTERM (timeout wrappers, `kill 0` in scripts), which
  // was the "havel randomly gets SIGTERM" root cause. POSIX_SPAWN_SETSID
  // puts the child in its own session.
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);

  if (!params.detachFromParent) {
    posix_spawn_file_actions_addclose(&actions, pipe_stdin[1]);
    posix_spawn_file_actions_addclose(&actions, pipe_stdout[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_stderr[0]);
    posix_spawn_file_actions_adddup2(&actions, pipe_stdin[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipe_stdout[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipe_stderr[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipe_stdin[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_stdout[1]);
    posix_spawn_file_actions_addclose(&actions, pipe_stderr[1]);
  } else {
    // Detached: close inherited fds (grabbed devices, X11 sockets, eventfds)
    // so the child cannot hold device grabs open or receive our wakeup reads.
    for (int fd = 3; fd < 256; ++fd) {
      posix_spawn_file_actions_addclose(&actions, fd);
    }
    // A detached child must not share the parent's stdio. Inheriting
    // stdout/stderr meant every write the child made landed in havel's own
    // output: in the REPL it interleaved with the prompt ("clutter repl"),
    // and in `havel run` it corrupted the script's result stream. The
    // redirect is keyed on detachFromParent, not on windowState: the old
    // `windowState == Hidden` condition only covered runShellDetached,
    // while runDetached passed WindowState::Normal and kept the parent's
    // terminal.
    //
    // stdin is /dev/null too: a detached child that reads stdin would
    // otherwise consume the REPL's input.
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                     O_RDWR, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null",
                                     O_RDWR, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                     O_RDWR, 0);
  }

  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  sigset_t emptyMask;
  sigemptyset(&emptyMask);
  (void)posix_spawnattr_setsigmask(&attr, &emptyMask);
  if (params.detachFromParent) {
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                             POSIX_SPAWN_SETSID);
  } else {
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                             POSIX_SPAWN_SETPGROUP);
    (void)posix_spawnattr_setpgroup(&attr, 0);
  }

  std::vector<char *> argv;
  // chdir() equivalent for the shell child: prefix the command.
  // (posix_spawn has no cwd attribute; workingDir in shell mode was
  // previously handled by chdir() in the forked child.)
  std::string effectiveCommand = command;
  if (!params.workingDir.empty()) {
    effectiveCommand = "cd " + params.workingDir + " && " + command;
  }
  argv.push_back(const_cast<char *>("sh"));
  argv.push_back(const_cast<char *>("-c"));
  argv.push_back(const_cast<char *>(effectiveCommand.c_str()));
  argv.push_back(nullptr);

  pid_t pid = -1;
  // Always inherit the parent environment. An earlier version passed an
  // empty envp for detached children, which stripped PATH/HOME/DISPLAY/
  // DBUS_SESSION_BUS_ADDRESS and made every session-dependent command
  // (notify-send, media players, …) silently fail - "runDetached does
  // nothing".
  int spawn_result = posix_spawnp(&pid, "/bin/sh", &actions, &attr,
                                  argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);

  if (spawn_result != 0) {
    if (!params.detachFromParent) {
      close(pipe_stdin[0]);
      close(pipe_stdin[1]);
      close(pipe_stdout[0]);
      close(pipe_stdout[1]);
      close(pipe_stderr[0]);
      close(pipe_stderr[1]);
    }
    result.error =
        "posix_spawn failed: " + std::string(strerror(spawn_result));
    result.success = false;
    return result;
  }

  // Parent process
  if (!params.detachFromParent) {
    close(pipe_stdin[0]);
    close(pipe_stdout[1]);
    close(pipe_stderr[1]);
  }

    result.pid = static_cast<int64_t>(pid);
    result.success = true;

    if (params.method == Method::Async || params.detachFromParent) {
      // For async or detached, we don't wait for the process
      if (!params.detachFromParent) {
        close(pipe_stdin[1]);
        close(pipe_stdout[0]);
        close(pipe_stderr[0]);
      }
      return result;
    }

    // Feed stdin, drain stdout/stderr and reap the child in one poll
    // loop. Feeding stdin completely before draining stdout deadlocked
    // children that write output before consuming their input.
    PipePumpResult pump =
        pumpChildPipes(pid, pipe_stdin[1], pipe_stdout[0], pipe_stderr[0],
                       params.input, params.timeoutMs);
    pipe_stdin[1] = -1;
    pipe_stdout[0] = -1;
    pipe_stderr[0] = -1;

    result.out = std::move(pump.out);
    result.err = std::move(pump.err);
    if (!pump.error.empty()) {
      result.error = pump.error;
      result.success = false;
    }
    if (pump.exited) {
      if (WIFEXITED(pump.status)) {
        result.exitCode = WEXITSTATUS(pump.status);
      } else if (WIFSIGNALED(pump.status)) {
        result.exitCode = 128 + WTERMSIG(pump.status);
      }
    }
#endif

  return result;
}

bool Launcher::kill(int64_t pid, bool force) {
  if (pid <= 0)
    return false;
#ifndef _WIN32
  // Never signal havel itself: SIGKILL is not catchable, so the host
  // disappears with no cleanup and no diagnostic.
  if (pid == static_cast<int64_t>(getpid()))
    return false;
#endif

#ifdef _WIN32
  HANDLE hProcess =
      OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (!hProcess)
    return false;

  BOOL result = TerminateProcess(hProcess, force ? 1 : 0);
  CloseHandle(hProcess);
  return result != FALSE;
#else
  int signal = force ? SIGKILL : SIGTERM;
  return ::kill(static_cast<pid_t>(pid), signal) == 0;
#endif
}

bool Launcher::isRunning(int64_t pid) {
  if (pid <= 0)
    return false;

#ifdef _WIN32
  HANDLE hProcess =
      OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!hProcess)
    return false;

  DWORD exitCode;
  BOOL result = GetExitCodeProcess(hProcess, &exitCode);
  CloseHandle(hProcess);

  return result && exitCode == STILL_ACTIVE;
#else
  return ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool Launcher::setPriority(int64_t pid, Priority priority) {
  if (pid <= 0)
    return false;

#ifdef _WIN32
  HANDLE hProcess =
      OpenProcess(PROCESS_SET_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!hProcess)
    return false;

  BOOL result = SetPriorityClass(hProcess, getWindowsPriorityClass(priority));
  CloseHandle(hProcess);
  return result != FALSE;
#else
  return setpriority(PRIO_PROCESS, static_cast<pid_t>(pid),
                     getUnixNiceValue(priority)) == 0;
#endif
}

std::vector<int64_t> Launcher::findByName(const std::string &name) {
  std::vector<int64_t> pids;

#ifdef _WIN32
  HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (hSnapshot == INVALID_HANDLE_VALUE)
    return pids;

  PROCESSENTRY32 pe32;
  pe32.dwSize = sizeof(PROCESSENTRY32);

  if (Process32First(hSnapshot, &pe32)) {
    do {
      std::string processName = pe32.szExeFile;
      if (processName.find(name) != std::string::npos) {
        pids.push_back(pe32.th32ProcessID);
      }
    } while (Process32Next(hSnapshot, &pe32));
  }

  CloseHandle(hSnapshot);
#else
        auto found = havel::utils::findProcessesByName(name);
        for (pid_t pid : found) {
            pids.push_back(static_cast<int64_t>(pid));
        }
#endif

  return pids;
}

std::string Launcher::getLastError() {
#ifdef _WIN32
  DWORD error = GetLastError();
  if (error == 0)
    return "";

  LPSTR messageBuffer = nullptr;
  size_t size = FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      (LPSTR)&messageBuffer, 0, nullptr);

  std::string message(messageBuffer, size);
  LocalFree(messageBuffer);
  return message;
#else
  return std::string(strerror(errno));
#endif
}

std::string Launcher::escapeArgument(const std::string &arg) {
    if (arg.empty()) return "''";

#ifdef _WIN32
    std::string escaped = "\"";
    for (size_t i = 0; i < arg.length(); ++i) {
        if (arg[i] == '"') {
            escaped += "\\\"";
        } else if (arg[i] == '\\' && i + 1 < arg.length() && arg[i + 1] == '"') {
            escaped += "\\\\";
        } else {
            escaped += arg[i];
        }
    }
    escaped += "\"";
    return escaped;
#else
    std::string escaped = "'";
    for (char c : arg) {
        if (c == '\'') {
            escaped += "'\"'\"'";
        } else {
            escaped += c;
        }
    }
    escaped += "'";
    return escaped;
#endif
}
std::string Launcher::expandPath(const std::string &path) {
  return Env::expand(path);
}
std::string Launcher::resolveExecutable(const std::string &executable) {
  // If it's a path with directory, expand it
  if (executable.find('/') != std::string::npos ||
      executable.find('\\') != std::string::npos || executable.find('~') == 0) {
    return expandPath(executable);
  }

  // Otherwise, try to find it in PATH
  std::string resolved = Env::which(executable);
  return resolved.empty() ? executable : resolved;
}
std::vector<std::string>
Launcher::parseCommandLine(const std::string &cmdLine) {
  std::vector<std::string> args;
  std::string current;
  bool inQuotes = false;
  bool escapeNext = false;

  for (size_t i = 0; i < cmdLine.length(); ++i) {
    char c = cmdLine[i];

    if (escapeNext) {
      current += c;
      escapeNext = false;
      continue;
    }

    switch (c) {
    case '\\':
      escapeNext = true;
      break;
    case '"':
      inQuotes = !inQuotes;
      break;
    case ' ':
    case '\t':
      if (inQuotes) {
        current += c;
      } else if (!current.empty()) {
        args.push_back(current);
        current.clear();
      }
      break;
    default:
      current += c;
      break;
    }
  }

  if (!current.empty()) {
    args.push_back(current);
  }

  return args;
}

bool Launcher::isShellCommand(const std::string& cmd) {
    return cmd.find_first_of("|><&();") != std::string::npos;
}

std::string Launcher::buildCommandLine(const std::string &executable,
                                        const std::vector<std::string> &args) {
  // Resolve the executable path
  std::string resolvedExe = resolveExecutable(executable);
  std::string command = escapeArgument(resolvedExe);

  // Add arguments
  for (const auto &arg : args) {
    command += " " + escapeArgument(arg);
  }
  return command;
}

} // namespace havel