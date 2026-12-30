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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_VIEW_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_VIEW_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

#include "../../../../errors.hh"
#include "../../../../types.hh"
#include "cdp.hh"
#include "x11.hh"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace webview {
namespace detail {

class chromium_engine;
class chromium_window;

struct chromium_view_options {
  /// Page to show initially.
  std::string url{"about:blank"};
  /// Views with different profile names don't share cookies and other data.
  /// Uses the same profile as the main window if empty.
  std::string profile;
  /// See @ref chromium_options::disable_browser_shortcuts. Shortcuts for
  /// developer tools always work.
  bool disable_browser_shortcuts{};
};

/// A browser view inside of a top-level window, initially the main window. See
/// @ref chromium_engine::create_view and @ref chromium_window::adopt_view.
///
/// It's a separate native window so it always covers the page of the top-level
/// window, except where there are cutouts. Everything must be called from the
/// main/GUI thread. All coordinates are in device pixels.
class chromium_view : public std::enable_shared_from_this<chromium_view> {
public:
  using event_handler_t =
      std::function<void(const std::string &method, const std::string &params)>;

  noresult navigate(const std::string &url) {
    return send_cdp_command("Page.navigate",
                            "{\"url\":" + json_escape(url) + "}");
  }

  /// Sends a Chrome DevTools Protocol command to the page in this view.
  noresult
  send_cdp_command(const std::string &method, const std::string &params = {},
                   chromium::cdp_connection::response_handler_t handler = {}) {
    if (!m_cdp ||
        !m_cdp->send(method, params, m_session_id, std::move(handler))) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "View is closed"};
    }
    return {};
  }

  /// Sets the position relative to the top left corner of the main page.
  noresult set_bounds(int x, int y, int width, int height) {
    return with_container([&](chromium::x11_container &container) {
      container.set_bounds({x, y, width, height});
    });
  }

  noresult set_visible(bool visible) {
    return with_container([&](chromium::x11_container &container) {
      container.set_visible(visible);
    });
  }

  /// Lets the page draw even though it isn't visible, e.g. for a screenshot.
  noresult set_drawing_while_hidden(bool enabled) {
    return with_container([&](chromium::x11_container &container) {
      container.set_drawing_while_hidden(enabled);
    });
  }

  /// Sets areas where the main page should be visible, such as menus and
  /// dialogs. Relative to the top left corner of the view.
  noresult set_cutouts(const std::vector<chromium::cutout> &cutouts) {
    return with_container([&](chromium::x11_container &container) {
      container.set_cutouts(cutouts);
    });
  }

  /// Pointer input goes to the main page instead when disabled.
  noresult set_input_enabled(bool enabled) {
    return with_container([&](chromium::x11_container &container) {
      container.set_input_enabled(enabled);
    });
  }

  /// Gives keyboard focus to the view.
  noresult focus() {
    return with_container([this](chromium::x11_container &container) {
      m_window->set_focus(&container);
    });
  }

  /// Shows the developer tools for this page in a window of their own.
  noresult open_devtools() {
    if (!m_cdp) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "View is closed"};
    }
    std::weak_ptr<chromium_view> weak_view = shared_from_this();
    m_cdp->send("Target.openDevTools",
                "{\"targetId\":" + json_escape(m_target_id) + "}", {},
                [weak_view](const chromium::cdp_response &response) {
                  auto view = weak_view.lock();
                  if (!response.ok && view && view->m_container) {
                    // Older browsers don't have this command.
                    constexpr const xcb_keysym_t f12 = 0xffc9;
                    view->focus();
                    view->m_container->press_key(f12);
                  }
                });
    return {};
  }

  void close() {
    if (m_cdp) {
      m_cdp->send("Target.closeTarget",
                  "{\"targetId\":" + json_escape(m_target_id) + "}", {}, {});
    }
  }

  bool is_closed() const { return !m_cdp; }

  /// Identifies the page in commands such as @c Target.getTargetInfo.
  const std::string &target_id() const { return m_target_id; }

  /// Receives Chrome DevTools Protocol events from the page in this view. The
  /// @c Page domain is enabled by default. Also receives
  /// @c Target.targetCrashed.
  void set_event_handler(event_handler_t handler) {
    m_on_event = std::move(handler);
  }

  /// Called instead of opening a new window. By default, the view navigates to
  /// the URL.
  void set_new_window_handler(std::function<void(const std::string &)> f) {
    m_on_new_window = std::move(f);
  }

  void set_closed_handler(std::function<void()> f) {
    m_on_closed = std::move(f);
  }

private:
  friend class chromium_engine;
  friend class chromium_window;

  template <typename F> noresult with_container(F fn) {
    if (!m_container) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "View is closed"};
    }
    fn(*m_container);
    return {};
  }

  void handle_event(const std::string &method, const std::string &params) {
    if (method == "Page.windowOpen") {
      auto url = json_parse(params, "url", 0);
      if (m_on_new_window) {
        m_on_new_window(url);
      } else if (!url.empty()) {
        navigate(url);
      }
    }
    if (m_on_event) {
      m_on_event(method, params);
    }
  }

  chromium::cdp_connection *m_cdp{};
  chromium::x11_main_window *m_window{};
  std::string m_target_id;
  std::string m_session_id;
  bool m_is_checking{};
  bool m_is_ready{};
  std::unique_ptr<chromium::x11_container> m_container;
  event_handler_t m_on_event;
  std::function<void(const std::string &)> m_on_new_window;
  std::function<void()> m_on_closed;
};

} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_VIEW_HH
