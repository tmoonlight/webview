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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_USER_DATA_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_USER_DATA_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

#include "locate.hh"

#include <cerrno>
#include <fstream>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace webview {
namespace detail {
namespace chromium {

inline bool create_directories(const std::string &path) {
  for (size_t pos = 1; pos != std::string::npos;) {
    pos = path.find('/', pos + 1);
    auto part = path.substr(0, pos);
    if (::mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) {
      // Existing directories on read-only file systems are fine.
      struct ::stat info {};
      if (::stat(part.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return false;
      }
    }
  }
  return true;
}

/// Returns the directory where we store user data for the given browser.
///
/// Browsers don't share user data because a browser refuses to use data
/// created by a newer version. The browser's own default directory can't be
/// used because Chrome 136 and newer ignores the remote debugging switches in
/// that case (see https://developer.chrome.com/blog/remote-debugging-port).
inline std::string get_user_data_root(const installation &browser,
                                      const std::string &app_name) {
  auto dir = get_env("WEBVIEW_CHROMIUM_USER_DATA_DIR");
  if (!dir.empty()) {
    return dir;
  }
  auto home = get_env("HOME");
  if (browser.format == package_format::snap && !home.empty()) {
    return home + "/snap/" + browser.name + "/common/webview/" + app_name;
  }
  if (browser.format == package_format::flatpak && !home.empty()) {
    return home + "/.var/app/" + browser.name + "/data/webview/" + app_name;
  }
  auto data_home = get_data_home();
  if (data_home.empty()) {
    return {};
  }
  return data_home + "/" + app_name + "/webview/" + browser.name;
}

/// Turns off features that would show messages on top of the page: offers to
/// translate it, to save passwords, and to fill in addresses and cards.
///
/// Also makes developer tools open in a window of their own because there may not
/// be enough space next to the page.
///
/// There are no reliable browser arguments for that. Settings that exist already
/// aren't changed.
inline bool create_preferences(const std::string &user_data_dir,
                               const std::string &profile_name) {
  auto profile = user_data_dir + "/" + profile_name;
  auto path = profile + "/Preferences";
  if (::access(path.c_str(), F_OK) == 0) {
    return true;
  }
  if (!create_directories(profile)) {
    return false;
  }
  std::ofstream file{path, std::ios::binary};
  file << "{\"translate\":{\"enabled\":false},"
          "\"credentials_enable_service\":false,"
          "\"credentials_enable_autosignin\":false,"
          "\"profile\":{\"password_manager_enabled\":false},"
          "\"autofill\":{\"profile_enabled\":false,"
          "\"credit_card_enabled\":false},"
          "\"devtools\":{\"preferences\":{"
          "\"currentDockState\":\"\\\"undocked\\\"\"}}}";
  return static_cast<bool>(file.flush());
}

/// A user data directory that is reserved for one browser process.
///
/// When two browser processes use the same directory then the second process
/// only tells the first one to open a window, and exits. That must not happen
/// because we can't control such a window, so each webview instance uses the
/// first directory that isn't already in use.
class user_data_directory {
public:
  user_data_directory() = default;
  ~user_data_directory() { release(); }

  user_data_directory(const user_data_directory &) = delete;
  user_data_directory &operator=(const user_data_directory &) = delete;
  user_data_directory(user_data_directory &&) = delete;
  user_data_directory &operator=(user_data_directory &&) = delete;

  bool acquire(const std::string &root) {
    release();
    if (root.empty() || root[0] != '/' || !create_directories(root)) {
      return false;
    }
    constexpr const int max_count = 64;
    for (int i = 1; i <= max_count; ++i) {
      auto path = root + "/" + std::to_string(i);
      auto lock_path = path + ".lock";
      auto fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (fd < 0) {
        return false;
      }
      if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
        m_lock_fd = fd;
        m_path = path;
        return true;
      }
      ::close(fd);
    }
    return false;
  }

  /// Must not be called before the browser process has exited.
  void release() {
    if (m_lock_fd >= 0) {
      // The browser has inherited the descriptor so closing it isn't enough if
      // one of the browser's subprocesses is still running.
      ::flock(m_lock_fd, LOCK_UN);
      ::close(m_lock_fd);
      m_lock_fd = -1;
    }
    m_path.clear();
  }

  const std::string &path() const { return m_path; }

  /// The browser process should inherit this descriptor. The directory then
  /// stays reserved while a browser is exiting after our process has crashed.
  int lock_fd() const { return m_lock_fd; }

private:
  std::string m_path;
  int m_lock_fd{-1};
};

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_USER_DATA_HH
