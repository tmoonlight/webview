/*
 * MIT License
 *
 * Copyright (c) 2017 Serge Zaitsev
 * Copyright (c) 2022 Steffen André Langnes
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_PROCESS_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_PROCESS_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

#include <cerrno>
#include <chrono>
#include <csignal>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace webview {
namespace detail {
namespace chromium {

/// A browser process that is controlled through "--remote-debugging-pipe".
///
/// Only this process can use the pipe, unlike "--remote-debugging-port" which
/// lets any local process control the browser.
class browser_process {
public:
  browser_process() = default;
  ~browser_process() { stop(std::chrono::milliseconds{0}); }

  browser_process(const browser_process &) = delete;
  browser_process &operator=(const browser_process &) = delete;
  browser_process(browser_process &&) = delete;
  browser_process &operator=(browser_process &&) = delete;

  bool start(const std::string &executable,
             const std::vector<std::string> &arguments, int lock_fd,
             bool show_output) {
    // A socket rather than a pipe since writing to a pipe that was closed by
    // the browser raises SIGPIPE.
    int sockets[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
      return false;
    }
    // Memory must not be allocated between fork() and execv().
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char *>(executable.c_str()));
    for (const auto &argument : arguments) {
      argv.push_back(const_cast<char *>(argument.c_str()));
    }
    argv.push_back(nullptr);

    auto pid = ::fork();
    if (pid == 0) {
      run_child(argv.data(), sockets[1], lock_fd, show_output);
    }
    ::close(sockets[1]);
    if (pid < 0) {
      ::close(sockets[0]);
      return false;
    }
    // Also done by the child process. Whichever comes first wins.
    ::setpgid(pid, pid);
    m_pid = pid;
    m_fd = sockets[0];
    return true;
  }

  /// Waits for the process to exit by itself, then stops it by force.
  void stop(std::chrono::milliseconds patience) {
    if (m_fd >= 0 && patience.count() == 0) {
      ::close(m_fd);
      m_fd = -1;
    }
    if (m_pid > 0 && !wait(patience)) {
      // The process may be a script that has started the actual browser so
      // signal the whole group.
      ::kill(-m_pid, SIGTERM);
      if (!wait(std::chrono::milliseconds{2000})) {
        ::kill(-m_pid, SIGKILL);
        wait(std::chrono::milliseconds{2000});
      }
    }
    m_pid = -1;
    if (m_fd >= 0) {
      ::close(m_fd);
      m_fd = -1;
    }
  }

  int fd() const { return m_fd; }
  ::pid_t pid() const { return m_pid; }

private:
  // Only async-signal-safe functions may be used here.
  [[noreturn]] static void run_child(char *const *argv, int socket_fd,
                                     int lock_fd, bool show_output) {
    ::setpgid(0, 0);
    ::signal(SIGPIPE, SIG_DFL); // NOLINT(cert-err33-c)
    ::sigset_t signals;
    ::sigemptyset(&signals);
    ::sigprocmask(SIG_SETMASK, &signals, nullptr);

    // Move descriptors out of the way before assigning the final numbers.
    constexpr const int first_unused_fd = 6;
    auto null_fd = ::open("/dev/null", O_RDWR);
    null_fd = ::fcntl(null_fd, F_DUPFD, first_unused_fd);
    socket_fd = ::fcntl(socket_fd, F_DUPFD, first_unused_fd);
    lock_fd = ::fcntl(lock_fd, F_DUPFD, first_unused_fd);
    ::dup2(null_fd, STDIN_FILENO);
    if (!show_output) {
      ::dup2(null_fd, STDOUT_FILENO);
      ::dup2(null_fd, STDERR_FILENO);
    }
    // The browser reads from descriptor 3 and writes to descriptor 4.
    ::dup2(socket_fd, 3);
    ::dup2(socket_fd, 4);
    ::dup2(lock_fd, first_unused_fd - 1);
    close_descriptors_from(first_unused_fd);

    ::execv(argv[0], argv);
    ::_exit(127);
  }

  // Our process may have files and sockets that the browser shouldn't keep open.
  static void close_descriptors_from(int first) {
#if defined(SYS_close_range)
    if (::syscall(SYS_close_range, static_cast<unsigned int>(first), ~0U, 0U) ==
        0) {
      return;
    }
#endif
    constexpr const int max_fd = 4096;
    for (int fd = first; fd < max_fd; ++fd) {
      ::close(fd);
    }
  }

  bool wait(std::chrono::milliseconds timeout) const {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      auto pid = ::waitpid(m_pid, nullptr, WNOHANG);
      if (pid == m_pid || (pid < 0 && errno == ECHILD)) {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
  }

  ::pid_t m_pid{-1};
  int m_fd{-1};
};

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_PROCESS_HH
