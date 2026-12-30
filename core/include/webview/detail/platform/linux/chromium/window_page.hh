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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_PAGE_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_PAGE_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

//
// ====================================================================
//
// What a page has to tell us because it fills a top-level window, and what we
// do for it in return.
//
// ====================================================================
//

#include "../../../json.hh"
#include "cdp.hh"
#include "x11.hh"

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glib.h>

namespace webview {
namespace detail {
namespace chromium {

class window_page {
public:
  /// Name of the function added by CDP that the scripts use for messages.
  static constexpr const char *message_function_name =
      "__webview_window_message__";

  explicit window_page(cdp_connection &cdp) : m_cdp(cdp) {}

  window_page(const window_page &) = delete;
  window_page &operator=(const window_page &) = delete;
  window_page(window_page &&) = delete;
  window_page &operator=(window_page &&) = delete;

  /// @param secret What messages must start with. The function for messages
  /// exists in all frames but only the scripts know the secret.
  void attach(const std::string &session_id, const std::string &secret) {
    m_session_id = session_id;
    m_secret = secret;
  }

  /// Must be called with a null pointer before the window is destroyed.
  void set_window(x11_main_window *window) { m_window = window; }

  /// Number of device pixels per CSS pixel, including zoom.
  double scale() const { return m_scale; }

  /// Scripts that must run in each new document, after @c window.__webview__
  /// was defined.
  ///
  /// @param fills_window Whether the page is in a window of our own.
  std::vector<std::string> scripts(bool fills_window) const {
    std::vector<std::string> scripts{create_files_script()};
    if (fills_window) {
      scripts.push_back(create_window_script());
    }
    return scripts;
  }

  /// Handles a message, without the secret.
  void handle_message(const std::string &message) {
    int request_id{};
    int count{};
    // NOLINTNEXTLINE(cert-err34-c)
    if (std::sscanf(message.c_str(), "files %d %d", &request_id, &count) == 2) {
      send_file_paths(request_id, count);
      return;
    }
    if (!m_window) {
      return;
    }
    rectangle area{};
    // NOLINTBEGIN(cert-err34-c)
    if (std::sscanf(message.c_str(), "drag %d %d %d %d", &area.x, &area.y,
                    &area.width, &area.height) == 4) {
      m_window->set_drag_area(area);
      return;
    }
    // NOLINTEND(cert-err34-c)
    int top{};
    int end{};
    // NOLINTNEXTLINE(cert-err34-c)
    if (std::sscanf(message.c_str(), "page %d %n", &top, &end) == 1 && end) {
      set_scale(message.substr(static_cast<size_t>(end)));
      m_window->set_page_top(top);
    }
  }

  /// Must be called when the page has logged something.
  void handle_console_entry() {
    // The browser keeps logged objects alive until we discard them.
    constexpr const int max_console_entries = 100;
    if (++m_console_entry_count >= max_console_entries) {
      m_console_entry_count = 0;
      m_cdp.send("Runtime.discardConsoleEntries", {}, m_session_id, {});
    }
  }

  void set_scale(const std::string &value) {
    // Not affected by the locale.
    auto scale = g_ascii_strtod(value.c_str(), nullptr);
    if (scale > 0) {
      m_scale = scale;
      if (m_window) {
        m_window->set_scale(scale);
      }
    }
  }

  /// The page doesn't get clicks in the area for moving the window, but may
  /// need them e.g. for closing a menu.
  void click(int x, int y, int button) {
    const char *name = button == 1 ? "left" : button == 2 ? "middle" : "right";
    for (const auto *type : {"mousePressed", "mouseReleased"}) {
      m_cdp.send("Input.dispatchMouseEvent",
                 std::string{"{\"type\":\""} + type +
                     "\",\"x\":" + std::to_string(std::lround(x / m_scale)) +
                     ",\"y\":" + std::to_string(std::lround(y / m_scale)) +
                     ",\"button\":\"" + name + "\",\"clickCount\":1}",
                 m_session_id, {});
    }
  }

private:
  // Tells us where the window can be moved, before the user presses a button.
  std::string create_window_script() const {
    return "if (window === window.top) (function() {\n\
  'use strict';\n\
  var post = window." +
           std::string{message_function_name} + ";\n\
  var last = {};\n\
  function send(type, values) {\n\
    var message = [type].concat(values).join(' ');\n\
    if (last[type] !== message) {\n\
      last[type] = message;\n\
      post(" +
           json_escape(m_secret) + " + message);\n\
    }\n\
  }\n\
  function getDragArea(event) {\n\
    var r = null;\n\
    // The page can decide by itself. It returns a rectangle or null.\n\
    if (typeof window.__webview__.getDragArea === 'function') {\n\
      r = window.__webview__.getDragArea(event);\n\
    } else {\n\
      var element = findDragElement(event);\n\
      r = element && element.getBoundingClientRect();\n\
    }\n\
    if (!r) { return [0, 0, 0, 0]; }\n\
    return [r.left, r.top, r.width, r.height].map(function(n) {\n\
      return Math.round(n * devicePixelRatio);\n\
    });\n\
  }\n\
  function findDragElement(event) {\n\
    var path = event.composedPath();\n\
    var element = null;\n\
    for (var i = 0; i < path.length; ++i) {\n\
      if (path[i].nodeType !== Node.ELEMENT_NODE) { continue; }\n\
      var style = getComputedStyle(path[i]);\n\
      var region = style.getPropertyValue('app-region') ||\n\
        style.getPropertyValue('-webkit-app-region');\n\
      if (region === 'drag') { element = path[i]; }\n\
      else if (region === 'no-drag' || element) { break; }\n\
    }\n\
    return element;\n\
  }\n\
  window.addEventListener('mousemove', function(event) {\n\
    if (!event.buttons) { send('drag', getDragArea(event)); }\n\
  }, { capture: true, passive: true });\n\
  // Returns the size of everything between the top of the window and the page,\n\
  // such as messages from the browser.\n\
  function getPageTop() {\n\
    // The size of the window isn't affected by zooming.\n\
    var scale = innerWidth * devicePixelRatio / outerWidth;\n\
    return Math.max(Math.round(outerHeight * scale -\n\
      innerHeight * devicePixelRatio), 0);\n\
  }\n\
  // The browser doesn't update all sizes at the same time, and doesn't always\n\
  // tell us, so only trust values that stay the same.\n\
  var timer = 0, top = -1, count = 0;\n\
  function checkPosition() {\n\
    var value = getPageTop();\n\
    count = value === top ? count + 1 : 0;\n\
    top = value;\n\
    if (count === 2) { send('page', [top, devicePixelRatio]); }\n\
    if (count < 10) { timer = setTimeout(checkPosition, count < 2 ? 50 : 250); }\n\
  }\n\
  function updatePosition() {\n\
    clearTimeout(timer);\n\
    top = -1;\n\
    checkPosition();\n\
  }\n\
  window.addEventListener('resize', updatePosition);\n\
  window.addEventListener('DOMContentLoaded', updatePosition);\n\
  window.addEventListener('mouseover', function(event) {\n\
    if (!event.relatedTarget) { updatePosition(); }\n\
  });\n\
})()";
  }

  // Adds window.__webview__.getFilePaths(), which returns a promise. Pages can't
  // normally get the path of a file that was dropped or selected.
  std::string create_files_script() const {
    return "if (window === window.top) (function() {\n\
  'use strict';\n\
  var post = window." +
           std::string{message_function_name} + ";\n\
  var requests = {};\n\
  var lastId = 0;\n\
  window.__webview__.getFilePaths = function(files) {\n\
    files = Array.prototype.slice.call(files);\n\
    return new Promise(function(resolve) {\n\
      if (!files.length) { resolve([]); return; }\n\
      requests[++lastId] = { files: files, resolve: resolve };\n\
      post(" +
           json_escape(m_secret) +
           " + ['files', lastId, files.length].join(' '));\n\
    });\n\
  };\n\
  window.__webview__.getRequestedFile = function(id, index) {\n\
    return requests[id].files[index];\n\
  };\n\
  window.__webview__.onFilePaths = function(id, paths) {\n\
    requests[id].resolve(paths);\n\
    delete requests[id];\n\
  };\n\
})()";
  }

  // This instance may be gone when the browser responds.
  void send_file_paths(int request_id, int count) {
    struct request {
      std::vector<std::string> paths;
      int remaining;
    };
    auto &cdp = m_cdp;
    auto session_id = m_session_id;
    auto state = std::make_shared<request>();
    state->paths.resize(static_cast<size_t>(count));
    state->remaining = count;
    auto on_path = [&cdp, session_id, state,
                    request_id](size_t index, const std::string &path) {
      state->paths[index] = path;
      if (--state->remaining > 0) {
        return;
      }
      std::string paths;
      for (const auto &value : state->paths) {
        paths += (paths.empty() ? "" : ",") + json_escape(value);
      }
      cdp.send("Runtime.evaluate",
               "{\"expression\":" +
                   json_escape("window.__webview__.onFilePaths(" +
                               std::to_string(request_id) + ",[" + paths +
                               "]);void 0") +
                   "}",
               session_id, {});
      cdp.send("Runtime.releaseObjectGroup",
               "{\"objectGroup\":\"webview_files\"}", session_id, {});
    };
    for (size_t i = 0; i < state->paths.size(); ++i) {
      auto expression = "window.__webview__.getRequestedFile(" +
                        std::to_string(request_id) + "," + std::to_string(i) +
                        ")";
      cdp.send("Runtime.evaluate",
               "{\"expression\":" + json_escape(expression) +
                   ",\"objectGroup\":\"webview_files\"}",
               session_id,
               [&cdp, session_id, on_path, i](const cdp_response &response) {
                 auto object = json_parse(response.result, "result", 0);
                 cdp.send(
                     "DOM.getFileInfo",
                     "{\"objectId\":" +
                         json_escape(json_parse(object, "objectId", 0)) + "}",
                     session_id, [on_path, i](const cdp_response &info) {
                       on_path(i, info.ok ? json_parse(info.result, "path", 0)
                                          : std::string{});
                     });
               });
    }
  }

  cdp_connection &m_cdp;
  std::string m_session_id;
  std::string m_secret;
  x11_main_window *m_window{};
  double m_scale{1};
  int m_console_entry_count{};
};

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_PAGE_HH
