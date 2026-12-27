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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_LOCATE_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_LOCATE_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

//
// ====================================================================
//
// Finds Chromium-based browsers that are already installed.
//
// This header doesn't depend on the rest of the backend.
//
// ====================================================================
//

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace webview {
namespace detail {
namespace chromium {

enum class package_format {
  /// Distribution package or vendor package. Can access any directory.
  native,
  /// Confined: can't access hidden directories in the user's home directory.
  snap,
  /// Confined: can only access its own directories in "~/.var/app".
  flatpak
};

struct installation {
  /// File to execute.
  std::string executable;
  /// Command name, or application ID in the case of Flatpak.
  std::string name;
  package_format format;
};

/// Everything that affects where we look, so that it can be tested.
struct locate_options {
  /// Use only this browser. File path or the name of a command in @c PATH.
  std::string override_executable;
  /// Value of the @c PATH environment variable.
  std::string path;
  /// User-specific data directory, e.g. "/home/user/.local/share".
  std::string data_home;
  /// Prefix for the well-known absolute paths.
  std::string root;
};

inline std::string get_env(const char *name) {
  const auto *value = std::getenv(name);
  return value ? std::string{value} : std::string{};
}

/// Returns the user-specific data directory (see XDG Base Directory).
inline std::string get_data_home() {
  auto dir = get_env("XDG_DATA_HOME");
  // The specification says that relative paths should be ignored.
  if (!dir.empty() && dir[0] == '/') {
    return dir;
  }
  auto home = get_env("HOME");
  return home.empty() ? std::string{} : home + "/.local/share";
}

inline locate_options get_default_locate_options() {
  locate_options options;
  options.override_executable = get_env("WEBVIEW_CHROMIUM_EXECUTABLE");
  options.path = get_env("PATH");
  options.data_home = get_data_home();
  return options;
}

inline bool is_executable_file(const std::string &path) {
  struct ::stat info {};
  return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
         ::access(path.c_str(), X_OK) == 0;
}

inline std::string get_real_path(const std::string &path) {
  char *resolved = ::realpath(path.c_str(), nullptr);
  if (!resolved) {
    return path;
  }
  std::string result{resolved};
  std::free(resolved); // NOLINT(cppcoreguidelines-no-malloc)
  return result;
}

inline std::string get_file_name(const std::string &path) {
  return path.substr(path.find_last_of('/') + 1);
}

/// All commands in "/snap/bin" are symbolic links to the "snap" command.
inline bool is_snap_command(const std::string &path) {
  return get_file_name(get_real_path(path)) == "snap";
}

/// Ubuntu's "chromium-browser" package only has a script that starts the snap,
/// or tells the user to install it.
inline bool is_snap_launcher_script(const std::string &path) {
  std::ifstream file{path, std::ios::binary};
  std::string content(4096, '\0');
  file.read(&content[0], static_cast<std::streamsize>(content.size()));
  content.resize(static_cast<size_t>(file.gcount()));
  return content.compare(0, 2, "#!") == 0 &&
         content.find("/snap/bin/") != std::string::npos;
}

inline std::vector<std::string> split_path_list(const std::string &list) {
  std::vector<std::string> result;
  size_t begin = 0;
  while (begin <= list.size()) {
    auto end = std::min(list.find(':', begin), list.size());
    // Skip relative paths because the result would depend on the current
    // working directory.
    if (end > begin && list[begin] == '/') {
      result.push_back(list.substr(begin, end - begin));
    }
    begin = end + 1;
  }
  return result;
}

/// Finds installed browsers, sorted from most to least preferred.
inline std::vector<installation> locate(const locate_options &options) {
  auto search_dirs = split_path_list(options.path);

  if (!options.override_executable.empty()) {
    const auto &wanted = options.override_executable;
    std::vector<std::string> paths;
    if (wanted.find('/') != std::string::npos) {
      paths.push_back(wanted);
    } else {
      for (const auto &dir : search_dirs) {
        paths.push_back(dir + "/" + wanted);
      }
    }
    for (const auto &path : paths) {
      if (is_executable_file(path)) {
        auto is_snap = is_snap_command(path);
        auto is_flatpak =
            path.find("/flatpak/exports/bin/") != std::string::npos;
        return {{path, get_file_name(path),
                 is_snap      ? package_format::snap
                 : is_flatpak ? package_format::flatpak
                              : package_format::native}};
      }
    }
    // Don't silently use a browser other than the requested one.
    return {};
  }

  // Applications started from a desktop environment might have a short PATH.
  for (const auto *dir :
       {"/usr/local/bin", "/usr/bin", "/snap/bin", "/var/lib/snapd/snap/bin"}) {
    search_dirs.push_back(options.root + dir);
  }

  // Stable releases come before pre-releases.
  const std::vector<std::string> command_names{
      "chromium",
      "chromium-browser",
      "google-chrome-stable",
      "google-chrome",
      "microsoft-edge-stable",
      "microsoft-edge",
      "brave-browser-stable",
      "brave-browser",
      "brave",
      "vivaldi-stable",
      "vivaldi",
      "google-chrome-beta",
      "google-chrome-unstable",
      "microsoft-edge-beta",
      "microsoft-edge-dev",
  };

  std::vector<installation> native;
  std::vector<installation> snap;
  std::vector<installation> flatpak;
  std::vector<std::string> seen;

  // Returns whether this is the first time we see the given identity.
  auto remember = [&seen](const std::string &identity) {
    if (std::find(seen.begin(), seen.end(), identity) != seen.end()) {
      return false;
    }
    seen.push_back(identity);
    return true;
  };

  auto add_command = [&](const std::string &path, const std::string &name) {
    if (!is_executable_file(path)) {
      return;
    }
    if (is_snap_command(path)) {
      // The real path is the same for all snaps.
      if (remember("snap:" + name)) {
        snap.push_back({path, name, package_format::snap});
      }
      return;
    }
    if (!is_snap_launcher_script(path) && remember(get_real_path(path))) {
      native.push_back({path, name, package_format::native});
    }
  };

  for (const auto &name : command_names) {
    for (const auto &dir : search_dirs) {
      add_command(dir + "/" + name, name);
    }
  }

  // Vendor packages that didn't create a command in any of the directories.
  add_command(options.root + "/opt/google/chrome/google-chrome",
              "google-chrome");
  add_command(options.root + "/opt/microsoft/msedge/microsoft-edge",
              "microsoft-edge");
  add_command(options.root + "/opt/brave.com/brave/brave-browser",
              "brave-browser");
  add_command(options.root + "/opt/vivaldi/vivaldi", "vivaldi");
  // The command is only called "browser" so don't search for that.
  add_command(options.root + "/usr/share/browser/browser", "deepin-browser");

  std::vector<std::string> flatpak_dirs;
  if (!options.data_home.empty()) {
    flatpak_dirs.push_back(options.data_home + "/flatpak/exports/bin");
  }
  flatpak_dirs.push_back(options.root + "/var/lib/flatpak/exports/bin");
  for (const auto *id :
       {"org.chromium.Chromium",
        "io.github.ungoogled_software.ungoogled_chromium", "com.google.Chrome",
        "com.microsoft.Edge", "com.brave.Browser", "com.vivaldi.Vivaldi"}) {
    for (const auto &dir : flatpak_dirs) {
      auto path = dir + "/" + id;
      if (is_executable_file(path) && remember(std::string{"flatpak:"} + id)) {
        flatpak.push_back({path, id, package_format::flatpak});
      }
    }
  }

  // Prefer browsers that aren't confined because those start faster and don't
  // restrict where we can store user data.
  auto result = native;
  result.insert(result.end(), snap.begin(), snap.end());
  result.insert(result.end(), flatpak.begin(), flatpak.end());
  return result;
}

inline std::vector<installation> locate() {
  return locate(get_default_locate_options());
}

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_LOCATE_HH
