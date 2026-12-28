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

#ifndef WEBVIEW_BACKENDS_LINUX_CHROMIUM_HH
#define WEBVIEW_BACKENDS_LINUX_CHROMIUM_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

//
// ====================================================================
//
// This implementation uses a Chromium-based browser that is already installed
// on the user's system. The browser runs as a separate process with its own
// user data, shows a window without tabs and address bar ("--app"), and is
// controlled with the Chrome DevTools Protocol.
//
// Requires GLib for the event loop and XCB for controlling windows. Proper
// compiler flags can be retrieved via:
//
//   pkg-config --cflags --libs glib-2.0 xcb xcb-shape
//
// Environment variables:
//
//   WEBVIEW_CHROMIUM_EXECUTABLE     Browser to use (path or command name).
//   WEBVIEW_CHROMIUM_ARGUMENTS      Additional browser arguments.
//   WEBVIEW_CHROMIUM_USER_DATA_DIR  Where to store user data.
//
// ====================================================================
//

#include "../../errors.hh"
#include "../../types.hh"
#include "../engine_base.hh"
#include "../platform/linux/chromium/cdp.hh"
#include "../platform/linux/chromium/locate.hh"
#include "../platform/linux/chromium/process.hh"
#include "../platform/linux/chromium/user_data.hh"
#include "../platform/linux/chromium/view.hh"
#include "../platform/linux/chromium/x11.hh"
#include "../user_script.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <glib-unix.h>
#include <glib.h>

namespace webview {
namespace detail {

class user_script::impl {
public:
  impl(unsigned long id) : m_id{id} {}
  unsigned long get_id() const { return m_id; }

private:
  unsigned long m_id;
};

struct chromium_options {
  /// Ignore browsers with an older major version of Chromium. This should be
  /// what your page needs because distributions may have old browsers.
  int min_browser_version{};

  /// Called with each browser before trying it. Return false to skip it.
  std::function<bool(const chromium::installation &)> filter;

  /// Called when a browser is older than @c min_browser_version, with its
  /// version. It takes time to find that out so you may want to remember it.
  std::function<void(const chromium::installation &, const std::string &)>
      on_too_old;

  /// Additional arguments for the browser. Features in "--disable-features" are
  /// combined with those that we disable.
  std::vector<std::string> arguments;

  /// Ignore the browser's own keyboard shortcuts, such as Ctrl+W, unless the
  /// page handles them. Common shortcuts for editing text still work. Those for
  /// developer tools also do if debugging is enabled. Views have their own
  /// option.
  bool disable_browser_shortcuts{};

  /// Use X11 (XWayland in the case of Wayland) and put the browser into a window
  /// of our own. This is required by everything below, and by functions that say
  /// so. The browser's own window is used instead if there is no X server.
  bool use_x11{};

  /// Returns an existing X11 window to use instead of creating one, e.g. of a UI
  /// toolkit. Called once a browser was found. Zero means that there is none.
  ///
  /// The page fills the window. All functions that change the window itself have
  /// no effect, use the toolkit for that. The toolkit must
  ///  - not give keyboard focus to the window (see "globally active" in the
  ///    ICCCM), and
  ///  - pass on client messages to @ref chromium_engine::handle_client_message.
  ///
  /// Implies @c use_x11.
  std::function<xcb_window_t()> get_window;

  /// Remove the title bar and borders. The page can define areas for moving the
  /// window with the CSS property "app-region" (values "drag" and "no-drag").
  /// Implies @c use_x11.
  bool frameless{};
};

class chromium_engine : public engine_base {
public:
  using view_handler_t =
      std::function<void(const std::shared_ptr<chromium_view> &)>;
  using cdp_handler_t = chromium::cdp_connection::response_handler_t;

  chromium_engine(bool debug, void *window, chromium_options options = {})
      : engine_base{!window}, m_options{options} {
    if (window) {
      throw exception{WEBVIEW_ERROR_INVALID_ARGUMENT,
                      "Chromium can't be embedded into an existing window"};
    }
    if (m_options.use_x11 || m_options.frameless || m_options.get_window) {
      m_x11.open();
    }
    start_browser(debug);
    on_window_created();
    m_source = g_unix_fd_add(
        m_process.fd(),
        static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
        +[](gint, GIOCondition, gpointer arg) -> gboolean {
          return static_cast<chromium_engine *>(arg)->on_readable();
        },
        this);
    m_is_ready = true;
    if (m_window) {
      m_x11_source = add_x11_source();
      m_window_script = create_window_script();
      invalidate_user_scripts();
    }
    // The function added by CDP exists in all frames, but this script only runs
    // in the top-level document so others don't know the secret.
    add_init_script("function(message) {\n\
  return window." + std::string{message_function_name} +
                    "(" + json_escape(m_secret) + " + message);\n\
}");
    if (!m_options.get_window) {
      dispatch_size_default();
    }
  }

  chromium_engine(const chromium_engine &) = delete;
  chromium_engine &operator=(const chromium_engine &) = delete;
  chromium_engine(chromium_engine &&) = delete;
  chromium_engine &operator=(chromium_engine &&) = delete;

  virtual ~chromium_engine() {
    for (auto source : {m_source, m_x11_source, m_view_timer}) {
      if (source) {
        g_source_remove(source);
      }
    }
    if (!m_is_window_closed) {
      m_is_window_closed = true;
      on_window_destroyed(true);
    }
    m_pending_views.clear();
    detach_views();
    close_browser();
    m_window.reset();
    m_x11.close();
    // Functions that were dispatched may refer to this instance.
    deplete_run_loop_event_queue();
  }

  /// The browser that is being used.
  const chromium::installation &browser() const { return m_browser; }

  /// Product name and version, e.g. "Chrome/136.0.7103.59".
  const std::string &browser_version() const { return m_browser_version; }

  /// Directory that contains the profiles.
  const std::string &user_data_path() const { return m_user_data.path(); }

  /// Identifies the window in commands such as @c Browser.setWindowBounds.
  int browser_window_id() const { return m_window_id; }

  /// Sends a Chrome DevTools Protocol command, for features that aren't part
  /// of the webview API. Must be called from the main/GUI thread.
  ///
  /// @param method Name of the command.
  /// @param params JSON object, or empty if the command has no parameters.
  /// @param handler Receives the response, if any, on the main/GUI thread.
  noresult send_cdp_command(const std::string &method,
                            const std::string &params = {},
                            cdp_handler_t handler = {}) {
    if (m_is_window_closed) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "Window is closed"};
    }
    if (!m_cdp.send(method, params, m_session_id, std::move(handler))) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "Browser is gone"};
    }
    return {};
  }

  /// Whether functions that require X11 can be used.
  bool has_x11() const { return m_window != nullptr; }

  /// Identifies the window in X11. Zero if X11 isn't used.
  xcb_window_t x11_window() const { return m_window ? m_window->window() : 0; }

  noresult set_maximized(bool maximized) {
    if (m_window) {
      m_window->set_maximized(maximized);
      return {};
    }
    return set_browser_window_state(maximized ? "maximized" : "normal");
  }

  noresult minimize() {
    if (m_window) {
      m_window->minimize();
      return {};
    }
    return set_browser_window_state("minimized");
  }

  /// Requires X11.
  noresult set_fullscreen(bool fullscreen) {
    return with_window([&](chromium::x11_main_window &window) {
      window.set_fullscreen(fullscreen);
    });
  }

  /// Requires X11.
  bool is_maximized() const { return m_window && m_window->is_maximized(); }

  /// Requires X11.
  bool is_fullscreen() const { return m_window && m_window->is_fullscreen(); }

  /// Sets a function that is called when the window was maximized, restored or
  /// changed to/from full screen. Requires X11.
  void set_window_state_handler(std::function<void()> handler) {
    m_on_window_state_changed = std::move(handler);
  }

  /// Sets a function that is called when the user wants to close the window.
  /// The window stays open if it returns true. Requires X11.
  void set_close_handler(std::function<bool()> handler) {
    m_on_close = std::move(handler);
  }

  /// Shows the window and brings it to the front. Requires X11.
  noresult show() {
    return with_window([this](chromium::x11_main_window &window) {
      m_is_shown = true;
      window.show();
    });
  }

  /// Hides the window, also from the task bar. The window isn't shown initially
  /// if this is called before the size has been set. Requires X11.
  noresult hide() {
    return with_window([this](chromium::x11_main_window &window) {
      m_is_shown = true;
      window.hide();
    });
  }

  /// Sets the color, e.g. @c 0xffffff, that may be visible for a short time when
  /// the window is made larger. Requires X11.
  noresult set_background_color(unsigned int rgb) {
    return with_window(
        [&](chromium::x11_main_window &window) { window.set_background(rgb); });
  }

  /// Closes the window without calling the close handler.
  noresult close() {
    if (m_is_window_closed) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE};
    }
    on_window_closed();
    return {};
  }

  /// Handles messages that were sent to the window returned by
  /// @c chromium_options::get_window.
  void handle_client_message(const xcb_client_message_event_t &event) {
    if (m_window) {
      m_window->handle_client_message(event);
    }
  }

  /// Gives keyboard focus to the page. Requires X11.
  noresult focus() {
    return with_window(
        [](chromium::x11_main_window &window) { window.focus_page(); });
  }

  /// Sets a function that is called when the browser has crashed or was closed
  /// by something else, instead of stopping the run loop. This instance can't be
  /// used anymore after that.
  void set_browser_gone_handler(std::function<void()> handler) {
    m_on_browser_gone = std::move(handler);
  }

  /// Sets a function that is called with the URL when the page opens a new
  /// window, instead of opening one. Requires X11.
  void set_new_window_handler(std::function<void(const std::string &)> f) {
    m_on_new_window = std::move(f);
    if (m_on_new_window && m_catcher) {
      m_catcher->hide_browser_windows();
      m_catcher->hide_popups_of(m_window_name);
    }
  }

  /// Receives Chrome DevTools Protocol events from the page.
  void set_cdp_event_handler(chromium_view::event_handler_t handler) {
    m_on_cdp_event = std::move(handler);
  }

  /// Creates a browser view inside of the window. Requires X11.
  ///
  /// The view has no size until @ref chromium_view::set_bounds is called.
  ///
  /// @param handler Receives the view, or a null pointer if it failed.
  noresult create_view(const chromium_view_options &options,
                       view_handler_t handler) {
    if (!m_window || m_is_window_closed) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "Views require X11"};
    }
    pending_view pending{};
    pending.secret = create_secret();
    pending.options = options;
    pending.handler = std::move(handler);
    pending.view = std::make_shared<chromium_view>();
    pending.deadline = std::chrono::steady_clock::now() + startup_timeout();
    expect_window(pending.secret);
    // CDP can only create windows with tabs and address bar. However, if we
    // start another process with the same user data then that will tell the
    // first process to create a window, and exit.
    auto arguments = create_arguments(get_app_name(), pending.secret);
    auto profile = options.profile.empty() ? default_profile : options.profile;
    chromium::create_preferences(m_user_data.path(), profile);
    arguments.push_back("--profile-directory=" + profile);
    arguments.emplace_back("--window-size=1,1");
    if (!spawn(m_browser.executable, arguments)) {
      forget_window(pending.secret);
      return error_info{WEBVIEW_ERROR_UNSPECIFIED, "Unable to create process"};
    }
    m_pending_views.push_back(std::move(pending));
    if (!m_view_timer) {
      constexpr const guint interval_ms = 4;
      m_view_timer = g_timeout_add(
          interval_ms,
          +[](gpointer arg) -> gboolean {
            return static_cast<chromium_engine *>(arg)->on_view_timer();
          },
          this);
    }
    return {};
  }

protected:
  // The window belongs to another process so there are no usable handles.
  result<void *> window_impl() override {
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  result<void *> widget_impl() override {
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  result<void *> browser_controller_impl() override {
    return error_info{WEBVIEW_ERROR_INVALID_STATE};
  }

  noresult run_impl() override {
    m_stop_run_loop = false;
    while (!m_stop_run_loop) {
      g_main_context_iteration(nullptr, TRUE);
    }
    return {};
  }

  noresult terminate_impl() override {
    return dispatch_impl([&] { m_stop_run_loop = true; });
  }

  noresult dispatch_impl(std::function<void()> f) override {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, (GSourceFunc)([](void *fn) -> int {
                      (*static_cast<dispatch_fn_t *>(fn))();
                      return G_SOURCE_REMOVE;
                    }),
                    new std::function<void()>(f),
                    [](void *fn) { delete static_cast<dispatch_fn_t *>(fn); });
    return {};
  }

  // The browser's own window always shows the title of the page, so this only
  // has an effect on pages that don't have their own.
  noresult set_title_impl(const std::string &title) override {
    if (m_window) {
      if (!m_options.get_window) {
        m_window->set_title(title);
      }
      return {};
    }
    auto set_title = "document.title = " + json_escape(title) + ";";
    m_title_script = "if (window === window.top) {\n\
  document.addEventListener('DOMContentLoaded', function() {\n\
    if (!document.title) { " +
                     set_title + " }\n\
  });\n\
}";
    invalidate_user_scripts();
    return eval_impl(set_title);
  }

  noresult set_size_impl(int width, int height, webview_hint_t hints) override {
    if (m_window) {
      return m_options.get_window ? noresult{}
                                  : set_x11_window_size(width, height, hints);
    }
    // CDP has no command for restricting the size.
    if (hints == WEBVIEW_HINT_MIN || hints == WEBVIEW_HINT_MAX) {
      return error_info{WEBVIEW_ERROR_UNSPECIFIED,
                        "Size limits aren't supported by this backend"};
    }
    if (hints != WEBVIEW_HINT_NONE && hints != WEBVIEW_HINT_FIXED) {
      return error_info{WEBVIEW_ERROR_INVALID_ARGUMENT, "Invalid hint"};
    }
    // The bounds include the title bar if it's drawn by the browser.
    return send_cdp_command(
        "Runtime.evaluate",
        "{\"expression\":\"[outerWidth - innerWidth, outerHeight - "
        "innerHeight].map(n => Math.max(n, 0)).join()\"}",
        [this, width, height](const chromium::cdp_response &response) {
          auto value =
              json_parse(json_parse(response.result, "result", 0), "value", 0);
          int frame_width{};
          int frame_height{};
          // NOLINTNEXTLINE(cert-err34-c): Zero is a good fallback
          std::sscanf(value.c_str(), "%d,%d", &frame_width, &frame_height);
          send_cdp_command("Browser.setWindowBounds",
                           "{\"windowId\":" + std::to_string(m_window_id) +
                               ",\"bounds\":{\"width\":" +
                               std::to_string(width + frame_width) +
                               ",\"height\":" +
                               std::to_string(height + frame_height) + "}}");
        });
  }

  noresult navigate_impl(const std::string &url) override {
    // Scripts must be in place before there is a new document. The page would
    // otherwise miss them if the server is fast, because it may be loaded by
    // another process than the one that is still busy with adding the scripts.
    sync_user_scripts();
    m_cdp.wait_until([this] { return m_pending_script_count == 0; },
                     command_timeout());
    return send_cdp_command("Page.navigate",
                            "{\"url\":" + json_escape(url) + "}");
  }

  noresult set_html_impl(const std::string &html) override {
    auto *encoded = g_base64_encode(
        reinterpret_cast<const guchar *>(html.data()), html.size());
    auto url = std::string{"data:text/html;charset=utf-8;base64,"} + encoded;
    g_free(encoded);
    // Chromium shows an empty page instead if the URL is longer than this.
    constexpr const size_t max_url_size = 2 * 1024 * 1024;
    if (url.size() > max_url_size) {
      return error_info{WEBVIEW_ERROR_INVALID_ARGUMENT, "HTML is too large"};
    }
    return navigate_impl(url);
  }

  noresult eval_impl(const std::string &js) override {
    // The browser would keep the resulting object alive if there was one.
    return send_cdp_command("Runtime.evaluate",
                            "{\"expression\":" + json_escape(js + "\n;void 0") +
                                ",\"objectGroup\":\"webview\"}",
                            [this](const chromium::cdp_response &response) {
                              on_evaluated(response);
                            });
  }

  user_script add_user_script_impl(const std::string &js) override {
    auto id = ++m_last_user_script_id;
    // Has to be a statement, rather than a block around the code, because
    // variables declared by the code should be visible to the page.
    m_user_scripts.emplace_back("if (window !== window.top) throw null;\n" +
                                js);
    invalidate_user_scripts();
    return {js, user_script::impl_ptr{new user_script::impl{id},
                                      [](user_script::impl *p) { delete p; }}};
  }

  void remove_all_user_scripts_impl(
      const std::list<user_script> & /*scripts*/) override {
    m_user_scripts.clear();
    invalidate_user_scripts();
  }

  bool are_user_scripts_equal_impl(const user_script &first,
                                   const user_script &second) override {
    return first.get_impl().get_id() == second.get_impl().get_id();
  }

  void run_event_loop_while(std::function<bool()> fn) override {
    while (fn()) {
      g_main_context_iteration(nullptr, TRUE);
    }
  }

private:
  struct pending_view {
    std::string secret;
    chromium_view_options options;
    view_handler_t handler;
    std::shared_ptr<chromium_view> view;
    std::chrono::steady_clock::time_point deadline;
    std::unique_ptr<chromium::x11_takeover> takeover;
  };

  // Time limit for commands that we have to wait for.
  static std::chrono::milliseconds command_timeout() {
    return std::chrono::milliseconds{5000};
  }

  // The first start can take long, e.g. when the browser has to be read from a
  // slow disk or when a snap or flatpak has to set up its sandbox.
  static std::chrono::milliseconds startup_timeout() {
    return std::chrono::milliseconds{30000};
  }

  static std::string get_app_name() {
    // This is also what GTK uses to identify windows.
    if (const auto *name = g_get_prgname()) {
      return chromium::get_file_name(name);
    }
    auto path = chromium::get_real_path("/proc/self/exe");
    auto name = chromium::get_file_name(path);
    return name.empty() ? "webview" : name;
  }

  static std::string create_secret() {
    std::random_device random;
    std::string secret;
    constexpr const int word_count = 4;
    for (int i = 0; i < word_count; ++i) {
      std::array<char, 9> hex{};
      std::snprintf(hex.data(), hex.size(), "%08x",
                    static_cast<unsigned int>(random()));
      secret += hex.data();
    }
    return secret;
  }

  void start_browser(bool debug) {
    auto browsers = chromium::locate();
    if (browsers.empty()) {
      throw exception{WEBVIEW_ERROR_MISSING_DEPENDENCY,
                      "No Chromium-based browser was found"};
    }
    // An installed browser doesn't necessarily work, e.g. because of missing
    // permissions, so try the others before giving up.
    std::string errors;
    for (const auto &browser : browsers) {
      if (m_options.filter && !m_options.filter(browser)) {
        errors += "\n  " + browser.executable + ": Skipped";
        continue;
      }
      if (m_x11.is_open()) {
        m_cdp.set_other_source(xcb_get_file_descriptor(m_x11.get()),
                               [this] { handle_x11_events(); });
      }
      auto error = try_start_browser(browser, debug);
      m_cdp.set_other_source(-1, nullptr);
      if (error.empty()) {
        m_browser = browser;
        return;
      }
      errors += "\n  " + browser.executable + ": " + error;
      m_process.stop(std::chrono::milliseconds{0});
      m_user_data.release();
    }
    throw exception{WEBVIEW_ERROR_MISSING_DEPENDENCY,
                    "No installed browser could be used:" + errors};
  }

  /// Returns an error message, or an empty string if successful.
  std::string try_start_browser(const chromium::installation &browser,
                                bool debug) {
    // The title is how we find the window. The process ID doesn't work because
    // it's different inside of a sandbox (snap, flatpak).
    auto title = create_secret();
    expect_window(title);
    auto error = try_start_browser(browser, debug, title);
    forget_window(title);
    return error;
  }

  std::string try_start_browser(const chromium::installation &browser,
                                bool debug, const std::string &title) {
    m_target_id.clear();
    m_session_id.clear();
    auto app_name = get_app_name();
    if (!m_user_data.acquire(chromium::get_user_data_root(browser, app_name))) {
      return "Unable to create user data directory";
    }
    // The browser works without these, too.
    chromium::create_preferences(m_user_data.path(), default_profile);
    auto arguments = create_arguments(app_name, title);
    // The browser would otherwise continue with the one that was used last,
    // which may be that of a view.
    arguments.emplace_back(std::string{"--profile-directory="} +
                           default_profile);
    arguments.emplace_back("--remote-debugging-pipe");
    if (!m_process.start(browser.executable, arguments, m_user_data.lock_fd(),
                         debug)) {
      return "Unable to create process";
    }
    m_cdp.open(m_process.fd(),
               [this](const std::string &method, const std::string &params,
                      const std::string &session_id) {
                 on_event(method, params, session_id);
               });
    auto deadline = std::chrono::steady_clock::now() + startup_timeout();
    auto version = m_cdp.call("Browser.getVersion", {}, {}, startup_timeout());
    if (!version.ok) {
      return m_cdp.is_open() ? "Timed out" : "Exited unexpectedly";
    }
    m_browser_version = json_parse(version.result, "product", 0);
    // The product is e.g. "Chrome/136.0.7103.59", also for other brands.
    auto major_version = std::atoi(
        m_browser_version.substr(m_browser_version.find('/') + 1).c_str());
    if (major_version < m_options.min_browser_version) {
      if (m_options.on_too_old) {
        m_options.on_too_old(browser, m_browser_version);
      }
      return "Too old (" + m_browser_version + ")";
    }
    while (m_target_id.empty()) {
      m_target_id = find_page_target();
      if (m_target_id.empty()) {
        if (!m_cdp.is_open() || std::chrono::steady_clock::now() > deadline) {
          return "No window was created";
        }
        g_usleep(5000);
      }
    }
    auto error = attach_to_page(debug);
    if (error.empty() && m_x11.is_open()) {
      error = find_window(title);
    }
    m_cdp.send("Runtime.evaluate",
               "{\"expression\":" +
                   json_escape("document.title = " + json_escape(app_name) +
                               ";void 0") +
                   "}",
               m_session_id, {});
    return error;
  }

  std::vector<std::string> create_arguments(const std::string &app_name,
                                            const std::string &title) const {
    std::vector<std::string> arguments{
        // Chromium ignores "about:blank" here and shows a normal window.
        "--app=data:text/html,<title>" + title + "</title>",
        "--user-data-dir=" + m_user_data.path(),
        "--class=" + app_name,
        "--no-first-run",
        "--no-default-browser-check",
        // Avoid asking the user to unlock the keyring.
        "--password-store=basic",
        // Avoid offering to restore pages if we crashed the last time.
        "--hide-crash-restore-bubble",
    };
    if (m_x11.is_open()) {
      arguments.emplace_back("--ozone-platform=x11");
    }
    // The browser only uses the last one if there is more than one.
    const std::string disable_features_prefix{"--disable-features="};
    std::string disabled_features{"Translate"};
    auto add = [&](const std::string &argument) {
      if (argument.compare(0, disable_features_prefix.size(),
                           disable_features_prefix) == 0) {
        disabled_features +=
            "," + argument.substr(disable_features_prefix.size());
      } else {
        arguments.push_back(argument);
      }
    };
    std::for_each(m_options.arguments.begin(), m_options.arguments.end(), add);
    auto additional = chromium::get_env("WEBVIEW_CHROMIUM_ARGUMENTS");
    gchar **values{};
    if (!additional.empty() &&
        g_shell_parse_argv(additional.c_str(), nullptr, &values, nullptr)) {
      for (auto **value = values; *value; ++value) {
        add(*value);
      }
      g_strfreev(values);
    }
    arguments.push_back(disable_features_prefix + disabled_features);
    return arguments;
  }

  std::string find_page_target() {
    auto response = m_cdp.call("Target.getTargets", {}, {}, command_timeout());
    auto targets = json_parse(response.result, "targetInfos", 0);
    for (int i = 0;; ++i) {
      auto target = json_parse(targets, {}, i);
      if (target.empty()) {
        return {};
      }
      if (json_parse(target, "type", 0) == "page") {
        return json_parse(target, "targetId", 0);
      }
    }
  }

  std::string attach_to_page(bool debug) {
    auto target = "\"targetId\":" + json_escape(m_target_id);
    auto attached =
        m_cdp.call("Target.attachToTarget", "{" + target + ",\"flatten\":true}",
                   {}, command_timeout());
    m_session_id = json_parse(attached.result, "sessionId", 0);
    if (!attached.ok || m_session_id.empty()) {
      return "Unable to control the page: " + attached.result;
    }
    m_cdp.send("Page.enable", {}, m_session_id, {});
    // Bindings only work while this is enabled.
    m_cdp.send("Runtime.enable", {}, m_session_id, {});
    if (m_options.disable_browser_shortcuts) {
      add_frame_script(m_session_id, create_shortcuts_script(debug));
    }
    m_secret = create_secret();
    for (const auto *name :
         {message_function_name, window_message_function_name}) {
      auto binding = m_cdp.call("Runtime.addBinding",
                                "{\"name\":" + json_escape(name) + "}",
                                m_session_id, command_timeout());
      if (!binding.ok) {
        return "Unable to communicate with the page: " + binding.result;
      }
    }
    auto window = m_cdp.call("Browser.getWindowForTarget", "{" + target + "}",
                             {}, command_timeout());
    m_window_id = std::atoi(json_parse(window.result, "windowId", 0).c_str());
    auto deadline = std::chrono::steady_clock::now() + command_timeout();
    while (!is_ready_response(m_cdp.call("Runtime.evaluate", get_ready_params(),
                                         m_session_id, command_timeout()))) {
      if (!m_cdp.is_open() || std::chrono::steady_clock::now() > deadline) {
        return "Unable to load the initial page";
      }
      g_usleep(2000);
    }
    return {};
  }

  // Unlike user scripts, this script runs in all frames, but can't be seen by
  // pages because it runs in its own world. Browsers may put a frame into a
  // separate process, and that then counts as a separate target.
  void add_frame_script(const std::string &session_id,
                        const std::string &script) {
    m_frame_scripts[session_id] = script;
    m_cdp.send("Page.addScriptToEvaluateOnNewDocument",
               "{\"source\":" + json_escape(script) +
                   ",\"worldName\":\"webview\",\"runImmediately\":true}",
               session_id, {});
    m_cdp.send("Target.setAutoAttach",
               "{\"autoAttach\":true,\"waitForDebuggerOnStart\":false,"
               "\"flatten\":true}",
               session_id, {});
  }

  // Must be called before the browser can create the window.
  void expect_window(const std::string &title) {
    if (m_x11.is_open()) {
      if (!m_catcher) {
        m_catcher.reset(new chromium::x11_catcher{m_x11, get_app_name()});
      }
      m_catcher->add(title);
    }
  }

  void forget_window(const std::string &title) {
    if (m_catcher) {
      m_catcher->remove(title);
    }
  }

  std::unique_ptr<chromium::x11_takeover>
  take_window(const std::string &title) {
    auto is_managed = false;
    auto window = m_catcher->find(title);
    if (!window) {
      // We may have been too slow.
      window = m_x11.find_window(title);
      is_managed = true;
    }
    if (!window) {
      return nullptr;
    }
    forget_window(title);
    return std::unique_ptr<chromium::x11_takeover>{
        new chromium::x11_takeover{window, is_managed}};
  }

  std::string find_window(const std::string &title) {
    auto deadline = std::chrono::steady_clock::now() + command_timeout();
    auto takeover = take_window(title);
    while (!takeover) {
      if (std::chrono::steady_clock::now() > deadline) {
        return "Unable to find the window";
      }
      g_usleep(2000);
      handle_x11_events();
      takeover = take_window(title);
    }
    while (!takeover->advance(m_x11)) {
      g_usleep(2000);
    }
    auto window = takeover->window();
    m_window_name = title;
    xcb_window_t existing_window{};
    if (m_options.get_window) {
      existing_window = m_options.get_window();
      if (!existing_window) {
        return "There is no window to use";
      }
    }
    m_window.reset(new chromium::x11_main_window{
        m_x11,
        existing_window,
        get_app_name(),
        m_options.frameless,
        {[this] {
           if (!m_on_close || !m_on_close()) {
             on_window_closed();
           }
         },
         [this] {
           if (m_on_window_state_changed) {
             m_on_window_state_changed();
           }
         },
         [this](int x, int y, int button) { click_page(x, y, button); }}});
    m_catcher->ignore(m_window->window());
    m_window->set_page(window);
    auto scale = m_cdp.call("Runtime.evaluate",
                            "{\"expression\":\"String(devicePixelRatio)\"}",
                            m_session_id, command_timeout());
    on_scale_changed(
        json_parse(json_parse(scale.result, "result", 0), "value", 0));
    // Receive events about windows opened by pages.
    m_cdp.send("Target.setDiscoverTargets", "{\"discover\":true}", {}, {});
    return {};
  }

  noresult set_x11_window_size(int width, int height, webview_hint_t hints) {
    auto w = static_cast<int>(std::lround(width * m_scale));
    auto h = static_cast<int>(std::lround(height * m_scale));
    switch (hints) {
    case WEBVIEW_HINT_MIN:
      m_window->set_min_size(w, h);
      break;
    case WEBVIEW_HINT_MAX:
      m_window->set_max_size(w, h);
      break;
    case WEBVIEW_HINT_NONE:
    case WEBVIEW_HINT_FIXED:
      if (hints == WEBVIEW_HINT_FIXED || m_is_size_fixed) {
        m_is_size_fixed = hints == WEBVIEW_HINT_FIXED;
        m_window->set_min_size(m_is_size_fixed ? w : 0,
                               m_is_size_fixed ? h : 0);
        m_window->set_max_size(m_is_size_fixed ? w : 0,
                               m_is_size_fixed ? h : 0);
      }
      m_window->set_size(w, h);
      break;
    default:
      return error_info{WEBVIEW_ERROR_INVALID_ARGUMENT, "Invalid hint"};
    }
    if (!m_is_shown) {
      show();
    }
    return {};
  }

  void on_scale_changed(const std::string &value) {
    // Not affected by the locale.
    auto scale = g_ascii_strtod(value.c_str(), nullptr);
    if (scale > 0) {
      m_scale = scale;
      m_window->set_scale(scale);
    }
  }

  template <typename F> noresult with_window(F fn) {
    if (!m_window || m_is_window_closed) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE};
    }
    fn(*m_window);
    return {};
  }

  noresult send_browser_command(const std::string &method,
                                const std::string &params) {
    if (m_is_window_closed || !m_cdp.send(method, params, {}, {})) {
      return error_info{WEBVIEW_ERROR_INVALID_STATE, "Window is closed"};
    }
    return {};
  }

  noresult set_browser_window_state(const std::string &state) {
    return send_browser_command(
        "Browser.setWindowBounds",
        "{\"windowId\":" + std::to_string(m_window_id) +
            ",\"bounds\":{\"windowState\":" + json_escape(state) + "}}");
  }

  static bool spawn(const std::string &executable,
                    const std::vector<std::string> &arguments) {
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(executable.c_str()));
    for (const auto &argument : arguments) {
      argv.push_back(const_cast<char *>(argument.c_str()));
    }
    argv.push_back(nullptr);
    return g_spawn_async(nullptr, argv.data(), nullptr,
                         static_cast<GSpawnFlags>(G_SPAWN_STDOUT_TO_DEV_NULL |
                                                  G_SPAWN_STDERR_TO_DEV_NULL),
                         nullptr, nullptr, nullptr, nullptr);
  }

  // Tells us where the window can be moved, before the user presses a button.
  std::string create_window_script() const {
    return "if (window === window.top) (function() {\n\
  'use strict';\n\
  var post = window." +
           std::string{window_message_function_name} + ";\n\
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

  // The browser only acts on a key if the page doesn't prevent that.
  static std::string create_shortcuts_script(bool allow_devtools) {
    return std::string{"(function() {\n\
  'use strict';\n\
  var allowDevtools = "} +
           (allow_devtools ? "true" : "false") + ";\n\
  function isBrowserShortcut(event) {\n\
    var key = event.key;\n\
    var ctrl = event.ctrlKey;\n\
    var shift = event.shiftKey;\n\
    if (event.isComposing || event.metaKey ||\n\
        /^(Control|Shift|Alt|AltGraph)$/.test(key)) {\n\
      return false;\n\
    }\n\
    // Same as the browser: this is the Latin letter in the case of other\n\
    // keyboard layouts.\n\
    var code = event.keyCode;\n\
    var letter = code >= 65 && code <= 90 ? String.fromCharCode(code) : '';\n\
    if (allowDevtools && (key === 'F12' ||\n\
        (ctrl && shift && letter && 'CIJ'.indexOf(letter) >= 0))) {\n\
      return false;\n\
    }\n\
    if (/^F\\d+$/.test(key)) { return !(shift && key === 'F10'); }\n\
    if (/^Browser/.test(key)) { return true; }\n\
    if (key === 'Escape') { return shift; }\n\
    if (event.altKey) { return true; }\n\
    if (!ctrl) { return false; }\n\
    if (letter) {\n\
      var node = event.composedPath()[0];\n\
      var editing = node && node.isContentEditable ? 'ACVXYZBIU' : 'ACVXYZ';\n\
      return editing.indexOf(letter) < 0;\n\
    }\n\
    if (key === 'Delete') { return shift; }\n\
    return !/^(Arrow.*|Home|End|Insert|Backspace|Enter)$/.test(key);\n\
  }\n\
  function onKeyDown(event) {\n\
    if (!event.defaultPrevented && isBrowserShortcut(event)) {\n\
      event.preventDefault();\n\
    }\n\
  }\n\
  // Add the listener each time so that it's the last one, after the page had\n\
  // the opportunity to handle the key.\n\
  window.addEventListener('keydown', function() {\n\
    window.removeEventListener('keydown', onKeyDown);\n\
    window.addEventListener('keydown', onKeyDown);\n\
  }, true);\n\
})()";
  }

  // Adds window.__webview__.getFilePaths(), which returns a promise. Pages can't
  // normally get the path of a file that was dropped or selected.
  std::string create_files_script() const {
    return "if (window === window.top) (function() {\n\
  'use strict';\n\
  var post = window." +
           std::string{window_message_function_name} + ";\n\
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

  void get_file_paths(int request_id, int count) {
    struct request {
      std::vector<std::string> paths;
      int remaining;
    };
    auto state = std::make_shared<request>();
    state->paths.resize(static_cast<size_t>(count));
    state->remaining = count;
    auto on_path = [this, state, request_id](size_t index,
                                             const std::string &path) {
      state->paths[index] = path;
      if (--state->remaining > 0) {
        return;
      }
      std::string paths;
      for (const auto &value : state->paths) {
        paths += (paths.empty() ? "" : ",") + json_escape(value);
      }
      eval_impl("window.__webview__.onFilePaths(" + std::to_string(request_id) +
                ",[" + paths + "])");
      send_cdp_command("Runtime.releaseObjectGroup",
                       "{\"objectGroup\":\"webview_files\"}");
    };
    for (size_t i = 0; i < state->paths.size(); ++i) {
      auto expression = "window.__webview__.getRequestedFile(" +
                        std::to_string(request_id) + "," + std::to_string(i) +
                        ")";
      send_cdp_command(
          "Runtime.evaluate",
          "{\"expression\":" + json_escape(expression) +
              ",\"objectGroup\":\"webview_files\"}",
          [this, on_path, i](const chromium::cdp_response &response) {
            auto object = json_parse(response.result, "result", 0);
            send_cdp_command(
                "DOM.getFileInfo",
                "{\"objectId\":" +
                    json_escape(json_parse(object, "objectId", 0)) + "}",
                [on_path, i](const chromium::cdp_response &info) {
                  on_path(i, info.ok ? json_parse(info.result, "path", 0)
                                     : std::string{});
                });
          });
    }
  }

  void on_window_message(const std::string &message) {
    int request_id{};
    int count{};
    // NOLINTNEXTLINE(cert-err34-c)
    if (std::sscanf(message.c_str(), "files %d %d", &request_id, &count) == 2) {
      get_file_paths(request_id, count);
      return;
    }
    if (!m_window) {
      return;
    }
    chromium::rectangle area{};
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
      on_scale_changed(message.substr(static_cast<size_t>(end)));
      m_window->set_page_top(top);
      for (const auto &view : m_views) {
        view->m_container->set_page_top(top);
      }
    }
  }

  // The page doesn't get clicks in the area for moving the window, but may need
  // them e.g. for closing a menu.
  void click_page(int x, int y, int button) {
    const char *name = button == 1 ? "left" : button == 2 ? "middle" : "right";
    auto scale = m_scale > 0 ? m_scale : 1;
    for (const auto *type : {"mousePressed", "mouseReleased"}) {
      send_cdp_command("Input.dispatchMouseEvent",
                       std::string{"{\"type\":\""} + type + "\",\"x\":" +
                           std::to_string(std::lround(x / scale)) +
                           ",\"y\":" + std::to_string(std::lround(y / scale)) +
                           ",\"button\":\"" + name + "\",\"clickCount\":1}");
    }
  }

  struct x11_source {
    GSource base;
    chromium_engine *engine;
    gpointer fd_tag;
  };

  guint add_x11_source() {
    static GSourceFuncs functions{
        +[](GSource *source, gint *timeout) -> gboolean {
          *timeout = -1;
          return reinterpret_cast<x11_source *>(source)
              ->engine->m_x11.has_queued_event();
        },
        +[](GSource *source) -> gboolean {
          auto *self = reinterpret_cast<x11_source *>(source);
          return g_source_query_unix_fd(source, self->fd_tag) != 0 ||
                 self->engine->m_x11.has_queued_event();
        },
        +[](GSource *source, GSourceFunc, gpointer) -> gboolean {
          return reinterpret_cast<x11_source *>(source)
              ->engine->on_x11_readable();
        },
        nullptr,
        nullptr,
        nullptr};
    auto *source = g_source_new(&functions, sizeof(x11_source));
    auto *self = reinterpret_cast<x11_source *>(source);
    self->engine = this;
    self->fd_tag = g_source_add_unix_fd(
        source, xcb_get_file_descriptor(m_x11.get()),
        static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR));
    auto id = g_source_attach(source, nullptr);
    g_source_unref(source);
    return id;
  }

  gboolean on_x11_readable() {
    handle_x11_events();
    if (xcb_connection_has_error(m_x11.get())) {
      m_x11_source = 0;
      return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
  }

  void handle_x11_events() {
    while (auto event = m_x11.next_event()) {
      if (m_catcher) {
        m_catcher->handle_event(*event);
      }
      if (m_window) {
        m_window->handle_event(*event);
      }
      for (const auto &view : m_views) {
        if (view->m_container) {
          view->m_container->handle_event(*event);
        }
      }
    }
  }

  gboolean on_view_timer() {
    // Handlers may create more views.
    std::vector<pending_view> finished;
    for (auto it = m_pending_views.begin(); it != m_pending_views.end();) {
      auto is_late = std::chrono::steady_clock::now() > it->deadline;
      if (is_late || advance(*it)) {
        finished.push_back(std::move(*it));
        it = m_pending_views.erase(it);
      } else {
        ++it;
      }
    }
    for (auto &pending : finished) {
      if (pending.view->m_container) {
        pending.view->navigate(pending.options.url);
        pending.handler(pending.view);
      } else {
        forget_window(pending.secret);
        pending.view->close();
        pending.handler(nullptr);
      }
    }
    if (m_pending_views.empty()) {
      m_view_timer = 0;
      return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
  }

  /// Returns true when the view is ready.
  bool advance(pending_view &pending) {
    auto &view = *pending.view;
    if (!pending.takeover) {
      pending.takeover = take_window(pending.secret);
      return false;
    }
    if (!view.m_is_ready) {
      check_ready(pending.view);
      return false;
    }
    if (!pending.takeover->advance(m_x11)) {
      return false;
    }
    view.m_container.reset(new chromium::x11_container{
        m_x11, m_window->window(), pending.takeover->window()});
    view.m_container->set_page_top(m_window->page_top());
    view.m_window = m_window.get();
    m_window->add_view(view.m_container.get());
    m_views.push_back(pending.view);
    m_catcher->hide_popups_of(pending.secret);
    return true;
  }

  void on_target_changed(const std::string &params, bool is_new) {
    auto target = json_parse(params, "targetInfo", 0);
    if (json_parse(target, "type", 0) != "page") {
      return;
    }
    auto id = json_parse(target, "targetId", 0);
    auto url = json_parse(target, "url", 0);
    for (auto &pending : m_pending_views) {
      if (pending.view->m_target_id.empty() &&
          url.find(pending.secret) != std::string::npos) {
        attach_view(pending, id);
        return;
      }
    }
    auto opener = json_parse(target, "openerId", 0);
    if (is_new && (has_view_target(opener) ||
                   (m_on_new_window && opener == m_target_id))) {
      // We get the URL from another event.
      m_cdp.send("Target.closeTarget", "{\"targetId\":" + json_escape(id) + "}",
                 {}, {});
    }
  }

  bool has_view_target(const std::string &id) const {
    return !id.empty() &&
           std::any_of(m_views.begin(), m_views.end(),
                       [&](const std::shared_ptr<chromium_view> &view) {
                         return view->m_target_id == id;
                       });
  }

  void attach_view(const pending_view &pending, const std::string &target_id) {
    auto view = pending.view;
    view->m_cdp = &m_cdp;
    view->m_target_id = target_id;
    auto disable_shortcuts = pending.options.disable_browser_shortcuts;
    std::weak_ptr<chromium_view> weak_view = view;
    m_cdp.send(
        "Target.attachToTarget",
        "{\"targetId\":" + json_escape(target_id) + ",\"flatten\":true}", {},
        [this, weak_view,
         disable_shortcuts](const chromium::cdp_response &response) {
          if (auto view = weak_view.lock()) {
            view->m_session_id = json_parse(response.result, "sessionId", 0);
            view->send_cdp_command("Page.enable");
            if (disable_shortcuts) {
              add_frame_script(view->m_session_id,
                               create_shortcuts_script(true));
            }
          }
        });
  }

  // The browser may ignore us if we navigate while it's still loading the
  // initial page.
  static void check_ready(const std::shared_ptr<chromium_view> &view) {
    if (view->m_session_id.empty() || view->m_is_checking) {
      return;
    }
    view->m_is_checking = true;
    std::weak_ptr<chromium_view> weak_view = view;
    view->send_cdp_command("Runtime.evaluate", get_ready_params(),
                           [weak_view](const chromium::cdp_response &response) {
                             if (auto view = weak_view.lock()) {
                               view->m_is_checking = false;
                               view->m_is_ready = is_ready_response(response);
                             }
                           });
  }

  static std::string get_ready_params() {
    // There's an empty document before the initial page.
    return "{\"expression\":\"location.protocol + document.readyState\"}";
  }

  static bool is_ready_response(const chromium::cdp_response &response) {
    auto result = json_parse(response.result, "result", 0);
    return json_parse(result, "value", 0) == "data:complete";
  }

  void close_view(const std::shared_ptr<chromium_view> &view) {
    if (view->m_container && m_window) {
      m_window->remove_view(view->m_container.get());
    }
    view->m_container.reset();
    view->m_cdp = nullptr;
    m_views.erase(std::remove(m_views.begin(), m_views.end(), view),
                  m_views.end());
    if (view->m_on_closed) {
      view->m_on_closed();
    }
  }

  // Views may be used for longer than this instance exists.
  void detach_views() {
    auto views = m_views;
    for (const auto &view : views) {
      view->m_on_closed = nullptr;
      close_view(view);
    }
  }

  void close_browser() {
    if (m_cdp.is_open()) {
      m_cdp.send("Browser.close", {}, {}, {});
      m_cdp.wait_until([] { return false; }, command_timeout());
    }
    m_process.stop(command_timeout());
    m_user_data.release();
  }

  gboolean on_readable() {
    if (m_cdp.receive()) {
      return G_SOURCE_CONTINUE;
    }
    m_source = 0;
    on_window_closed();
    return G_SOURCE_REMOVE;
  }

  void on_event(const std::string &method, const std::string &params,
                const std::string &session_id) {
    if (method == "Target.attachedToTarget") {
      auto target = json_parse(params, "targetInfo", 0);
      auto script = m_frame_scripts.find(session_id);
      if (script != m_frame_scripts.end() &&
          json_parse(target, "type", 0) == "iframe") {
        auto frame_session_id = json_parse(params, "sessionId", 0);
        m_cdp.send("Page.enable", {}, frame_session_id, {});
        add_frame_script(frame_session_id, script->second);
      }
      return;
    }
    if (method == "Target.detachedFromTarget") {
      m_frame_scripts.erase(json_parse(params, "sessionId", 0));
    }
    if (!session_id.empty() && session_id != m_session_id) {
      auto views = m_views;
      for (const auto &view : views) {
        if (view->m_session_id == session_id) {
          view->handle_event(method, params);
        }
      }
      return;
    }
    if (m_on_cdp_event && !session_id.empty()) {
      m_on_cdp_event(method, params);
    }
    if (method == "Page.windowOpen") {
      if (m_on_new_window) {
        m_on_new_window(json_parse(params, "url", 0));
      }
    } else if (method == "Runtime.bindingCalled") {
      auto payload = json_parse(params, "payload", 0);
      if (payload.compare(0, m_secret.size(), m_secret) != 0) {
        return;
      }
      auto message = payload.substr(m_secret.size());
      if (json_parse(params, "name", 0) == window_message_function_name) {
        on_window_message(message);
      } else {
        on_message(message);
      }
    } else if (method == "Target.targetCreated" ||
               method == "Target.targetInfoChanged") {
      on_target_changed(params, method == "Target.targetCreated");
    } else if (method == "Target.targetCrashed") {
      auto id = json_parse(params, "targetId", 0);
      auto views = m_views;
      for (const auto &view : views) {
        if (view->m_target_id == id) {
          view->handle_event(method, params);
        }
      }
    } else if (method == "Runtime.consoleAPICalled") {
      // The browser keeps logged objects alive until we discard them.
      constexpr const int max_console_entries = 100;
      if (++m_console_entry_count >= max_console_entries) {
        m_console_entry_count = 0;
        send_cdp_command("Runtime.discardConsoleEntries");
      }
    } else if (method == "Target.detachedFromTarget") {
      auto detached_id = json_parse(params, "sessionId", 0);
      if (detached_id == m_session_id) {
        on_window_closed();
        return;
      }
      auto views = m_views;
      for (const auto &view : views) {
        if (view->m_session_id == detached_id) {
          close_view(view);
        }
      }
    }
  }

  void on_window_closed() {
    // Failure to start is reported in another way.
    if (!m_is_ready || m_is_window_closed) {
      return;
    }
    m_is_window_closed = true;
    if (m_window && !m_options.get_window) {
      m_window->hide();
    }
    // The browser would keep running if the page has opened other windows.
    m_cdp.send("Browser.close", {}, {}, {});
    if (m_on_browser_gone) {
      on_window_destroyed(true);
      m_on_browser_gone();
    } else {
      on_window_destroyed();
    }
  }

  void on_evaluated(const chromium::cdp_response &response) {
    if (json_parse(response.result, "exceptionDetails", 0).empty()) {
      return;
    }
    // Let go of the exception object.
    send_cdp_command("Runtime.releaseObjectGroup",
                     "{\"objectGroup\":\"webview\"}");
  }

  // Adding a binding replaces all scripts, so wait until it's needed before
  // telling the browser about it.
  void invalidate_user_scripts() {
    if (!m_are_user_scripts_dirty) {
      m_are_user_scripts_dirty = true;
      dispatch_impl([this] { sync_user_scripts(); });
    }
  }

  void sync_user_scripts() {
    if (!m_are_user_scripts_dirty) {
      return;
    }
    // We can't remove a script until we know the ID that the browser gave it.
    m_cdp.wait_until([this] { return m_pending_script_count == 0; },
                     command_timeout());
    m_are_user_scripts_dirty = false;
    for (const auto &id : m_registered_scripts) {
      send_cdp_command("Page.removeScriptToEvaluateOnNewDocument",
                       "{\"identifier\":" + json_escape(id) + "}");
    }
    m_registered_scripts.clear();
    auto scripts = m_user_scripts;
    for (const auto &script :
         {m_title_script, create_files_script(), m_window_script}) {
      if (!script.empty()) {
        scripts.push_back(script);
      }
    }
    for (const auto &script : scripts) {
      auto sent =
          send_cdp_command("Page.addScriptToEvaluateOnNewDocument",
                           "{\"source\":" + json_escape(script) + "}",
                           [this](const chromium::cdp_response &response) {
                             --m_pending_script_count;
                             m_registered_scripts.push_back(
                                 json_parse(response.result, "identifier", 0));
                           });
      if (sent.ok()) {
        ++m_pending_script_count;
      }
    }
  }

  static constexpr const char *default_profile = "Default";
  static constexpr const char *message_function_name = "__webview_message__";
  static constexpr const char *window_message_function_name =
      "__webview_window_message__";

  chromium_options m_options;
  chromium::user_data_directory m_user_data;
  chromium::browser_process m_process;
  chromium::cdp_connection m_cdp;
  chromium::installation m_browser{};
  std::string m_browser_version;
  std::string m_target_id;
  std::string m_session_id;
  std::string m_window_name;
  std::string m_secret;
  int m_window_id{};
  guint m_source{};

  chromium::x11_connection m_x11;
  std::unique_ptr<chromium::x11_catcher> m_catcher;
  std::unique_ptr<chromium::x11_main_window> m_window;
  std::function<void()> m_on_window_state_changed;
  guint m_x11_source{};
  std::function<bool()> m_on_close;
  std::function<void()> m_on_browser_gone;
  std::function<void(const std::string &)> m_on_new_window;
  chromium_view::event_handler_t m_on_cdp_event;
  double m_scale{1};
  bool m_is_shown{};
  bool m_is_size_fixed{};

  std::vector<std::shared_ptr<chromium_view>> m_views;
  std::list<pending_view> m_pending_views;
  guint m_view_timer{};

  std::list<std::string> m_user_scripts;
  std::string m_title_script;
  std::string m_window_script;
  std::map<std::string, std::string> m_frame_scripts;
  std::vector<std::string> m_registered_scripts;
  unsigned long m_last_user_script_id{};
  int m_pending_script_count{};
  int m_console_entry_count{};
  bool m_are_user_scripts_dirty{};

  bool m_stop_run_loop{};
  bool m_is_ready{};
  bool m_is_window_closed{};
};

} // namespace detail

using browser_engine = detail::chromium_engine;

} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_BACKENDS_LINUX_CHROMIUM_HH
