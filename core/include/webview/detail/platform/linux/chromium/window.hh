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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

#include "../../../../errors.hh"
#include "../../../../types.hh"
#include "cdp.hh"
#include "view.hh"
#include "window_page.hh"
#include "x11.hh"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace webview {
namespace detail {

struct chromium_window_options {
  /// Page to show initially.
  std::string url{"about:blank"};
  /// Existing X11 window to use. The same requirements apply as in the case of
  /// @ref chromium_options::get_window. A window is created if this is zero,
  /// and isn't shown until @ref chromium_window::show is called.
  xcb_window_t window{};
  /// See @ref chromium_options::frameless.
  bool frameless{};
  /// See @ref chromium_options::disable_browser_shortcuts.
  bool disable_browser_shortcuts{};
  /// Whether files etc. can be dropped onto the page.
  bool accepts_drops{true};
  /// Run at the beginning of each new document, but not in frames. They can use
  /// @c window.__webview__.postMessage(text).
  std::vector<std::string> scripts;
};

/// Another top-level window with its own page. The page shares cookies and other
/// data with that of the main window but runs in a separate process. See
/// @ref chromium_engine::create_window.
///
/// Everything must be called from the main/GUI thread. It's not possible to use
/// it anymore after the engine was destroyed or after the page was closed.
class chromium_window {
public:
  explicit chromium_window(chromium::cdp_connection &cdp)
      : m_view(std::make_shared<chromium_view>()), m_page(cdp) {}

  chromium_window(const chromium_window &) = delete;
  chromium_window &operator=(const chromium_window &) = delete;
  chromium_window(chromium_window &&) = delete;
  chromium_window &operator=(chromium_window &&) = delete;

  ~chromium_window() { release_window(); }

  noresult navigate(const std::string &url) { return m_view->navigate(url); }

  noresult eval(const std::string &js) {
    return send_cdp_command("Runtime.evaluate",
                            "{\"expression\":" + json_escape(js + "\n;void 0") +
                                "}");
  }

  /// Sends a Chrome DevTools Protocol command to the page.
  noresult
  send_cdp_command(const std::string &method, const std::string &params = {},
                   chromium::cdp_connection::response_handler_t handler = {}) {
    return m_view->send_cdp_command(method, params, std::move(handler));
  }

  /// Receives what the page passes to @c window.__webview__.postMessage.
  void set_message_handler(std::function<void(const std::string &)> handler) {
    m_on_message = std::move(handler);
  }

  /// See @ref chromium_view::set_event_handler.
  void set_event_handler(chromium_view::event_handler_t handler) {
    m_view->set_event_handler(std::move(handler));
  }

  /// See @ref chromium_view::set_new_window_handler.
  void set_new_window_handler(std::function<void(const std::string &)> f) {
    m_view->set_new_window_handler(std::move(f));
  }

  /// Sets a function that is called when the page was closed, no matter why. An
  /// existing window must not be destroyed before that. Views are hidden and
  /// moved back into the main window.
  void set_closed_handler(std::function<void()> f) {
    m_on_closed = std::move(f);
  }

  /// Sets a function that is called when the user wants to close the window.
  /// The page is closed by default.
  void set_close_handler(std::function<void()> handler) {
    m_on_close = std::move(handler);
  }

  /// See @ref chromium_engine::set_window_state_handler.
  void set_window_state_handler(std::function<void()> handler) {
    m_on_window_state_changed = std::move(handler);
  }

  noresult set_title(const std::string &title) {
    return with_window(
        [&](chromium::x11_main_window &window) { window.set_title(title); });
  }

  noresult set_size(int width, int height) {
    return with_window([&](chromium::x11_main_window &window) {
      window.set_size(width, height);
    });
  }

  noresult set_maximized(bool maximized) {
    return with_window([&](chromium::x11_main_window &window) {
      window.set_maximized(maximized);
    });
  }

  noresult set_fullscreen(bool fullscreen) {
    return with_window([&](chromium::x11_main_window &window) {
      window.set_fullscreen(fullscreen);
    });
  }

  noresult minimize() {
    return with_window(
        [](chromium::x11_main_window &window) { window.minimize(); });
  }

  bool is_maximized() const { return m_window && m_window->is_maximized(); }
  bool is_fullscreen() const { return m_window && m_window->is_fullscreen(); }

  /// Shows the window and brings it to the front.
  noresult show() {
    return with_window(
        [](chromium::x11_main_window &window) { window.show(); });
  }

  noresult hide() {
    return with_window(
        [](chromium::x11_main_window &window) { window.hide(); });
  }

  /// Gives keyboard focus to the page.
  noresult focus() {
    return with_window(
        [](chromium::x11_main_window &window) { window.focus_page(); });
  }

  /// See @ref chromium_engine::set_background_color.
  noresult set_background_color(unsigned int rgb) {
    return with_window(
        [&](chromium::x11_main_window &window) { window.set_background(rgb); });
  }

  /// Moves a view into this window. Its position stays the same.
  noresult adopt_view(chromium_view &view) {
    return with_window(
        [&](chromium::x11_main_window &window) { move_view(view, window); });
  }

  /// Handles messages that were sent to an existing window.
  void handle_client_message(const xcb_client_message_event_t &event) {
    if (m_window) {
      m_window->handle_client_message(event);
    }
  }

  /// Identifies the window in X11. Zero after it was closed.
  xcb_window_t x11_window() const { return m_window ? m_window->window() : 0; }

  void close() { m_view->close(); }
  bool is_closed() const { return m_view->is_closed(); }

private:
  friend class chromium_engine;

  template <typename F> noresult with_window(F fn) {
    if (!m_window) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "Window is closed"};
    }
    fn(*m_window);
    return {};
  }

  static void move_view(chromium_view &view,
                        chromium::x11_main_window &window) {
    if (view.m_container && view.m_window != &window) {
      window.adopt_view(view.m_container.get(), *view.m_window);
      view.m_window = &window;
    }
  }

  void release_window() {
    m_page.set_window(nullptr);
    m_window.reset();
  }

  /// @param function Name of the function that was used by the page.
  void handle_message(const std::string &function, const std::string &message) {
    if (function == chromium::window_page::message_function_name) {
      m_page.handle_message(message);
    } else if (m_on_message) {
      m_on_message(message);
    }
  }

  std::shared_ptr<chromium_view> m_view;
  chromium::window_page m_page;
  std::unique_ptr<chromium::x11_main_window> m_window;
  std::string m_secret;
  int m_pending_command_count{};
  std::function<void(const std::string &)> m_on_message;
  std::function<void()> m_on_closed;
  std::function<void()> m_on_close;
  std::function<void()> m_on_window_state_changed;
};

} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_WINDOW_HH
