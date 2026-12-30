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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_X11_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_X11_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

//
// ====================================================================
//
// Puts browser windows into a window of our own using X11, including XWayland.
// Therefore we have full control over the window, and can show multiple browser
// windows inside of it.
//
// All browser windows are siblings. A browser window must not be the parent of
// another one because X11 sends key presses to the window below the pointer if
// that's inside of the window that has keyboard focus.
//
// XCB is used rather than Xlib because Xlib's error handler is shared by the
// whole process, and a browser window can disappear at any time.
//
// ====================================================================
//

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>
#include <xcb/shape.h>
#include <xcb/xcb.h>

namespace webview {
namespace detail {
namespace chromium {

/// Area in device pixels.
struct rectangle {
  int x;
  int y;
  int width;
  int height;
};

/// Area of a view where the main page is visible instead.
struct cutout {
  rectangle area;
  int corner_radius;
  /// Corners that aren't rounded, starting with 1 for the top left corner and
  /// continuing clockwise with 2, 4 and 8.
  int square_corners;
};

/// Shares its connection with all of the classes below.
class x11_connection {
public:
  template <typename T> struct free_reply {
    void operator()(T *reply) const {
      std::free(reply); // NOLINT(cppcoreguidelines-no-malloc)
    }
  };

  template <typename T>
  static std::unique_ptr<T, free_reply<T>> make_reply(T *reply) {
    return std::unique_ptr<T, free_reply<T>>{reply};
  }

  x11_connection() = default;
  ~x11_connection() { close(); }

  x11_connection(const x11_connection &) = delete;
  x11_connection &operator=(const x11_connection &) = delete;
  x11_connection(x11_connection &&) = delete;
  x11_connection &operator=(x11_connection &&) = delete;

  bool open() {
    close();
    int screen_index{};
    m_connection = xcb_connect(nullptr, &screen_index);
    if (xcb_connection_has_error(m_connection)) {
      close();
      return false;
    }
    auto it = xcb_setup_roots_iterator(xcb_get_setup(m_connection));
    for (; it.rem && screen_index > 0; --screen_index) {
      xcb_screen_next(&it);
    }
    m_root = it.data->root;
    return true;
  }

  void close() {
    m_queued_event.reset();
    if (m_connection) {
      xcb_disconnect(m_connection);
      m_connection = nullptr;
    }
    m_atoms.clear();
  }

  xcb_connection_t *get() const { return m_connection; }

  /// Checks whether there are events that have been read already.
  ///
  /// Not only waiting for a reply but also sending a request may cause events to
  /// be read. An event loop that only waits for incoming data doesn't notice
  /// those, so this must be checked each time before waiting.
  bool has_queued_event() {
    if (!m_queued_event) {
      m_queued_event = make_reply(xcb_poll_for_queued_event(m_connection));
    }
    return m_queued_event != nullptr;
  }

  /// Returns the next event, or a null pointer if there is none.
  std::unique_ptr<xcb_generic_event_t, free_reply<xcb_generic_event_t>>
  next_event() {
    if (has_queued_event()) {
      return std::move(m_queued_event);
    }
    return make_reply(xcb_poll_for_event(m_connection));
  }

  xcb_window_t root() const { return m_root; }
  bool is_open() const { return m_connection != nullptr; }
  void flush() const { xcb_flush(m_connection); }

  xcb_atom_t atom(const std::string &name) {
    auto found = m_atoms.find(name);
    if (found != m_atoms.end()) {
      return found->second;
    }
    auto reply = make_reply(xcb_intern_atom_reply(
        m_connection,
        xcb_intern_atom(m_connection, 0,
                        static_cast<std::uint16_t>(name.size()), name.c_str()),
        nullptr));
    auto value = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
    m_atoms[name] = value;
    return value;
  }

  std::vector<char> get_property(xcb_window_t window, const std::string &name) {
    constexpr const std::uint32_t max_size = 65536;
    auto reply = make_reply(xcb_get_property_reply(
        m_connection,
        xcb_get_property(m_connection, 0, window, atom(name), XCB_ATOM_ANY, 0,
                         max_size),
        nullptr));
    if (!reply) {
      return {};
    }
    const auto *data =
        static_cast<const char *>(xcb_get_property_value(reply.get()));
    return {data, data + xcb_get_property_value_length(reply.get())};
  }

  std::vector<std::uint32_t> get_property32(xcb_window_t window,
                                            const std::string &name) {
    auto data = get_property(window, name);
    std::vector<std::uint32_t> values(data.size() / sizeof(std::uint32_t));
    std::copy_n(data.data(), values.size() * sizeof(std::uint32_t),
                reinterpret_cast<char *>(values.data()));
    return values;
  }

  /// Finds a top-level window with a title that contains the text.
  xcb_window_t find_window(const std::string &text) {
    for (auto window : get_property32(m_root, "_NET_CLIENT_LIST")) {
      auto title = get_property(window, "_NET_WM_NAME");
      if (std::search(title.begin(), title.end(), text.begin(), text.end()) !=
          title.end()) {
        return window;
      }
    }
    return XCB_WINDOW_NONE;
  }

  /// Sends a request to the window manager.
  void send_to_window_manager(xcb_window_t window, const std::string &type,
                              const std::array<std::uint32_t, 5> &data) {
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE;
    event.format = 32;
    event.window = window;
    event.type = atom(type);
    std::copy(data.begin(), data.end(), event.data.data32);
    xcb_send_event(m_connection, 0, m_root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT,
                   reinterpret_cast<const char *>(&event));
    flush();
  }

  /// Hides a window in a way that makes the window manager forget about it.
  void withdraw(xcb_window_t window) const {
    xcb_unmap_window(m_connection, window);
    xcb_unmap_notify_event_t event{};
    event.response_type = XCB_UNMAP_NOTIFY;
    event.event = m_root;
    event.window = window;
    xcb_send_event(m_connection, 0, m_root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT,
                   reinterpret_cast<const char *>(&event));
    flush();
  }

  /// Checks whether the window manager controls a window.
  bool is_managed(xcb_window_t window) {
    auto state = get_property32(window, "WM_STATE");
    return !state.empty() && state[0] != 0;
  }

  void move_resize(xcb_window_t window, int x, int y, int width,
                   int height) const {
    // Windows can't be empty.
    const std::array<std::uint32_t, 4> values{
        {static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y),
         static_cast<std::uint32_t>(std::max(width, 1)),
         static_cast<std::uint32_t>(std::max(height, 1))}};
    xcb_configure_window(m_connection, window,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                             XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                         values.data());
  }

  void raise(xcb_window_t window) const {
    const std::uint32_t mode = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(m_connection, window, XCB_CONFIG_WINDOW_STACK_MODE,
                         &mode);
  }

  /// Presses and releases a key in a window, even if the window doesn't have
  /// keyboard focus.
  void press_key(xcb_window_t window, xcb_keysym_t key) {
    const auto *setup = xcb_get_setup(m_connection);
    auto first = setup->min_keycode;
    auto count = static_cast<std::uint8_t>(setup->max_keycode - first + 1);
    auto mapping = make_reply(xcb_get_keyboard_mapping_reply(
        m_connection, xcb_get_keyboard_mapping(m_connection, first, count),
        nullptr));
    if (!mapping || !mapping->keysyms_per_keycode) {
      return;
    }
    const auto *begin = xcb_get_keyboard_mapping_keysyms(mapping.get());
    const auto *end =
        begin + xcb_get_keyboard_mapping_keysyms_length(mapping.get());
    const auto *found = std::find(begin, end, key);
    if (found == end) {
      return;
    }
    xcb_key_press_event_t event{};
    event.detail = static_cast<xcb_keycode_t>(
        first + (found - begin) / mapping->keysyms_per_keycode);
    event.root = m_root;
    event.event = window;
    event.same_screen = 1;
    for (auto type : {XCB_KEY_PRESS, XCB_KEY_RELEASE}) {
      event.response_type = static_cast<std::uint8_t>(type);
      xcb_send_event(m_connection, 0, window, XCB_EVENT_MASK_NO_EVENT,
                     reinterpret_cast<const char *>(&event));
    }
    flush();
  }

private:
  xcb_connection_t *m_connection{};
  xcb_window_t m_root{};
  std::map<std::string, xcb_atom_t> m_atoms;
  std::unique_ptr<xcb_generic_event_t, free_reply<xcb_generic_event_t>>
      m_queued_event;
};

/// Gets hold of browser windows after they were created but before they are
/// shown, so that the window manager never gets to know them.
///
/// Taking a window away from the window manager later is possible (see
/// @ref x11_takeover) but it would be visible for a moment. Compositing window
/// managers may also end up redirecting the output of the window, and then
/// nothing is visible anymore.
///
/// Also makes sure that windows opened by pages are never seen. The browser
/// always creates them, so we can only close them afterwards. They would
/// otherwise appear for a moment and take away the keyboard focus.
class x11_catcher {
public:
  /// @param app_name Second part of the browser's WM_CLASS.
  x11_catcher(x11_connection &x11, std::string app_name)
      : m_x11(x11), m_app_name(std::move(app_name)) {}

  x11_catcher(const x11_catcher &) = delete;
  x11_catcher &operator=(const x11_catcher &) = delete;
  x11_catcher(x11_catcher &&) = delete;
  x11_catcher &operator=(x11_catcher &&) = delete;

  /// Starts looking for a window with a WM_CLASS that contains the text.
  void add(const std::string &text) {
    if (!m_holder) {
      m_holder = xcb_generate_id(m_x11.get());
      const std::uint32_t override_redirect = 1;
      xcb_create_window(m_x11.get(), XCB_COPY_FROM_PARENT, m_holder,
                        m_x11.root(), 0, 0, 1, 1, 0,
                        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                        XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    }
    m_windows[text] = XCB_WINDOW_NONE;
    // Not undone because containers need these events, too.
    select(m_x11.root(), XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY);
  }

  /// Returns the window, or zero if there is none (yet).
  xcb_window_t find(const std::string &text) const {
    auto found = m_windows.find(text);
    return found == m_windows.end() ? 0 : found->second;
  }

  /// Must be called when the window was taken or isn't needed anymore.
  void remove(const std::string &text) { m_windows.erase(text); }

  /// Must be called for our own windows. There is only one set of events that
  /// we can receive from a window, and it's used by @ref x11_main_window.
  void ignore(xcb_window_t window) { m_ignored.insert(window); }

  /// Keeps windows hidden that are opened by the page in a window that was found
  /// with the text. Those have the same WM_CLASS.
  void hide_popups_of(const std::string &text) { m_openers.insert(text); }

  /// Keeps normal browser windows hidden, i.e. those that aren't popups. There
  /// is no way to tell who has opened them.
  void hide_browser_windows() { m_is_hiding_browser_windows = true; }

  void handle_event(const xcb_generic_event_t &event) {
    switch (event.response_type & 0x7f) {
    case XCB_CREATE_NOTIFY: {
      const auto &e =
          reinterpret_cast<const xcb_create_notify_event_t &>(event);
      if (e.parent == m_x11.root() && !e.override_redirect &&
          !m_ignored.count(e.window)) {
        // WM_CLASS isn't necessarily set yet.
        select(e.window, XCB_EVENT_MASK_PROPERTY_CHANGE);
        check(e.window);
      }
      break;
    }
    case XCB_PROPERTY_NOTIFY: {
      const auto &e =
          reinterpret_cast<const xcb_property_notify_event_t &>(event);
      if (!m_ignored.count(e.window) &&
          (e.atom == XCB_ATOM_WM_CLASS ||
           e.atom == m_x11.atom("WM_WINDOW_ROLE"))) {
        check(e.window);
      }
      break;
    }
    default:
      break;
    }
  }

private:
  void check(xcb_window_t window) {
    auto name = m_x11.get_property(window, "WM_CLASS");
    if (name.empty()) {
      return;
    }
    auto contains = [&](const std::string &text) {
      return std::search(name.begin(), name.end(), text.begin(), text.end()) !=
             name.end();
    };
    for (auto &entry : m_windows) {
      if (!entry.second && contains(entry.first)) {
        entry.second = window;
        hold(window);
        return;
      }
    }
    if (std::any_of(m_openers.begin(), m_openers.end(), contains)) {
      hold(window);
      return;
    }
    if (m_is_hiding_browser_windows &&
        contains(std::string(1, '\0') + m_app_name)) {
      auto role = m_x11.get_property(window, "WM_WINDOW_ROLE");
      if (role.empty()) {
        return; // It's set after WM_CLASS.
      }
      if (std::string(role.data(), role.size()) == "browser") {
        hold(window);
        return;
      }
    }
    select(window, XCB_EVENT_MASK_NO_EVENT);
  }

  void hold(xcb_window_t window) const {
    xcb_reparent_window(m_x11.get(), window, m_holder, 0, 0);
    select(window, XCB_EVENT_MASK_NO_EVENT);
  }

  void select(xcb_window_t window, std::uint32_t events) const {
    xcb_change_window_attributes(m_x11.get(), window, XCB_CW_EVENT_MASK,
                                 &events);
    m_x11.flush();
  }

  x11_connection &m_x11;
  // Windows stay in here, invisibly, until they are put into a container.
  xcb_window_t m_holder{};
  std::map<std::string, xcb_window_t> m_windows;
  std::set<xcb_window_t> m_ignored;
  std::string m_app_name;
  std::set<std::string> m_openers;
  bool m_is_hiding_browser_windows{};
};

/// Makes the window manager forget about a browser window. That has to be done
/// before we can put the window inside of another one.
class x11_takeover {
public:
  /// @param is_managed Whether the window manager knows the window.
  x11_takeover(xcb_window_t window, bool is_managed)
      : m_window{window}, m_is_done{!is_managed} {}

  xcb_window_t window() const { return m_window; }

  /// Must be called repeatedly until it returns true.
  bool advance(x11_connection &x11) {
    if (m_is_done) {
      return true;
    }
    auto is_late = std::chrono::steady_clock::now() >= m_deadline;
    auto is_managed = x11.is_managed(m_window);
    if (m_is_withdrawing) {
      return !is_managed || is_late;
    }
    // The window manager may know about the window but not be done with setting
    // it up. If we interfered then both of us would fight over the window.
    if (is_managed || is_late) {
      const std::uint32_t override_redirect = 1;
      xcb_change_window_attributes(
          x11.get(), m_window, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
      x11.withdraw(m_window);
      m_is_withdrawing = true;
      m_deadline = std::chrono::steady_clock::now() + patience();
    }
    return false;
  }

private:
  static std::chrono::milliseconds patience() {
    return std::chrono::milliseconds{1000};
  }

  xcb_window_t m_window;
  bool m_is_done;
  bool m_is_withdrawing{};
  std::chrono::steady_clock::time_point m_deadline{
      std::chrono::steady_clock::now() + patience()};
};

/// Shows a browser window inside of a top-level window.
class x11_container {
public:
  x11_container(x11_connection &x11, xcb_window_t parent, xcb_window_t content)
      : m_x11(x11), m_window(xcb_generate_id(x11.get())), m_content(content) {
    const std::uint32_t background = 0xffffff;
    xcb_create_window(x11.get(), XCB_COPY_FROM_PARENT, m_window, parent, 0, 0,
                      1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      XCB_COPY_FROM_PARENT, XCB_CW_BACK_PIXEL, &background);
    const std::uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(x11.get(), content, XCB_CW_EVENT_MASK,
                                 &events);
    // Lets us know about clicks before the browser does.
    xcb_grab_button(x11.get(), 0, m_window, XCB_EVENT_MASK_BUTTON_PRESS,
                    XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE,
                    XCB_CURSOR_NONE, XCB_BUTTON_INDEX_ANY, XCB_MOD_MASK_ANY);
    adopt_content();
  }

  ~x11_container() {
    if (m_x11.is_open()) {
      xcb_destroy_window(m_x11.get(), m_window);
      m_x11.flush();
    }
  }

  x11_container(const x11_container &) = delete;
  x11_container &operator=(const x11_container &) = delete;
  x11_container(x11_container &&) = delete;
  x11_container &operator=(x11_container &&) = delete;

  xcb_window_t window() const { return m_window; }
  xcb_window_t content() const { return m_content; }

  /// Moves the container into another top-level window.
  void set_parent(xcb_window_t parent) const {
    xcb_reparent_window(m_x11.get(), m_window, parent, 0, 0);
  }

  /// Sets the position relative to the page in the main window.
  void set_bounds(const rectangle &bounds) {
    m_bounds = bounds;
    m_x11.move_resize(m_window, bounds.x, m_page_top + bounds.y, bounds.width,
                      bounds.height);
    m_x11.move_resize(m_content, 0, 0, bounds.width, bounds.height);
    update_shape();
    update_visibility();
  }

  /// Sets the position of the page in the main window.
  void set_page_top(int top) {
    if (top != m_page_top) {
      m_page_top = top;
      set_bounds(m_bounds);
    }
  }

  /// Checks whether the content is visible at the position in the main window.
  bool contains(int x, int y) const {
    auto is_inside = [&](const rectangle &r) {
      return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height;
    };
    y -= m_page_top;
    if (!m_is_visible || !m_is_input_enabled || !is_inside(m_bounds)) {
      return false;
    }
    x -= m_bounds.x;
    y -= m_bounds.y;
    return std::none_of(m_cutouts.begin(), m_cutouts.end(),
                        [&](const cutout &c) { return is_inside(c.area); });
  }

  void set_visible(bool visible) {
    m_is_visible = visible;
    update_visibility();
  }

  /// Lets the page draw even though the user can't see it.
  void set_drawing_while_hidden(bool enabled) {
    m_is_drawing_while_hidden = enabled;
    update_browser_state();
    m_x11.flush();
  }

  /// Tells the browser whether the main window is hidden or minimized. Pages can
  /// then stop drawing.
  void set_main_window_hidden(bool hidden) {
    m_is_main_window_hidden = hidden;
    update_browser_state();
    m_x11.flush();
  }

  /// Areas where the windows below should be visible instead of the content,
  /// relative to the container.
  void set_cutouts(const std::vector<cutout> &cutouts) {
    m_cutouts = cutouts;
    update_shape();
    m_x11.flush();
  }

  /// The window below receives input instead when disabled.
  void set_input_enabled(bool enabled) {
    m_is_input_enabled = enabled;
    update_shape();
    m_x11.flush();
  }

  void focus() const {
    xcb_set_input_focus(m_x11.get(), XCB_INPUT_FOCUS_PARENT, m_content,
                        XCB_CURRENT_TIME);
    m_x11.flush();
  }

  void press_key(xcb_keysym_t key) { m_x11.press_key(m_content, key); }

  bool is_fullscreen() const { return m_is_fullscreen; }

  /// Tells the browser whether its window fills the screen. A page that asked
  /// for that then fills the container instead of its normal place.
  void set_fullscreen(bool fullscreen) {
    m_is_fullscreen = fullscreen;
    update_browser_state();
    // The browser has already assumed that its window is as large as the screen.
    send_geometry();
    m_x11.flush();
  }

  /// Sets a function that is called before that when the page asks for it.
  void set_fullscreen_handler(std::function<void(bool)> handler) {
    m_on_fullscreen = std::move(handler);
  }

  void handle_event(const xcb_generic_event_t &event) {
    switch (event.response_type & 0x7f) {
    case XCB_REPARENT_NOTIFY: {
      const auto &e =
          reinterpret_cast<const xcb_reparent_notify_event_t &>(event);
      // The window manager may still have been busy with giving up the window.
      if (e.window == m_content && e.parent != m_window) {
        adopt_content();
      }
      break;
    }
    case XCB_CLIENT_MESSAGE: {
      const auto &e =
          reinterpret_cast<const xcb_client_message_event_t &>(event);
      if (e.window == m_content && e.type == m_x11.atom("_NET_WM_STATE")) {
        on_state_request(e.data.data32);
      }
      break;
    }
    default:
      break;
    }
  }

private:
  void adopt_content() const {
    xcb_reparent_window(m_x11.get(), m_content, m_window, 0, 0);
    m_x11.move_resize(m_content, 0, 0, m_bounds.width, m_bounds.height);
    xcb_map_window(m_x11.get(), m_content);
    m_x11.flush();
  }

  void update_visibility() const {
    if (m_is_visible && m_bounds.width > 0 && m_bounds.height > 0) {
      xcb_map_window(m_x11.get(), m_window);
    } else {
      xcb_unmap_window(m_x11.get(), m_window);
    }
    update_browser_state();
    m_x11.flush();
  }

  // The browser sends this to the window manager, which doesn't know the window.
  void on_state_request(const std::uint32_t *data) {
    auto fullscreen = m_x11.atom("_NET_WM_STATE_FULLSCREEN");
    if (data[1] != fullscreen && data[2] != fullscreen) {
      return;
    }
    constexpr const std::uint32_t toggle = 2;
    auto value = data[0] == toggle ? !m_is_fullscreen : data[0] != 0;
    if (m_on_fullscreen) {
      m_on_fullscreen(value);
    }
    set_fullscreen(value);
  }

  // Same as what a window manager sends when it doesn't change the size.
  void send_geometry() {
    auto position = x11_connection::make_reply(xcb_translate_coordinates_reply(
        m_x11.get(),
        xcb_translate_coordinates(m_x11.get(), m_window, m_x11.root(), 0, 0),
        nullptr));
    if (!position) {
      return;
    }
    xcb_configure_notify_event_t event{};
    event.response_type = XCB_CONFIGURE_NOTIFY;
    event.event = m_content;
    event.window = m_content;
    event.x = position->dst_x;
    event.y = position->dst_y;
    event.width = static_cast<std::uint16_t>(std::max(m_bounds.width, 1));
    event.height = static_cast<std::uint16_t>(std::max(m_bounds.height, 1));
    xcb_send_event(m_x11.get(), 0, m_content, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                   reinterpret_cast<const char *>(&event));
  }

  // Browsers don't notice that they are inside of a window that isn't visible.
  // Normally the window manager would tell them, but that's our role here.
  void update_browser_state() const {
    std::vector<std::uint32_t> state;
    if (!m_is_drawing_while_hidden &&
        (m_is_main_window_hidden || !m_is_visible)) {
      state.push_back(m_x11.atom("_NET_WM_STATE_HIDDEN"));
    }
    if (m_is_fullscreen) {
      state.push_back(m_x11.atom("_NET_WM_STATE_FULLSCREEN"));
    }
    xcb_change_property(m_x11.get(), XCB_PROP_MODE_REPLACE, m_content,
                        m_x11.atom("_NET_WM_STATE"), XCB_ATOM_ATOM, 32,
                        static_cast<std::uint32_t>(state.size()), state.data());
  }

  void update_shape() const {
    set_shape(XCB_SHAPE_SK_BOUNDING, true);
    set_shape(XCB_SHAPE_SK_INPUT, m_is_input_enabled);
  }

  void set_shape(xcb_shape_sk_t kind, bool has_area) const {
    std::vector<xcb_rectangle_t> full;
    if (has_area) {
      full.push_back(make_rectangle(0, 0, m_bounds.width, m_bounds.height));
    }
    combine_shape(XCB_SHAPE_SO_SET, kind, full);
    std::vector<xcb_rectangle_t> removed;
    for (const auto &item : m_cutouts) {
      add_cutout(item, removed);
    }
    combine_shape(XCB_SHAPE_SO_SUBTRACT, kind, removed);
  }

  void combine_shape(xcb_shape_so_t operation, xcb_shape_sk_t kind,
                     const std::vector<xcb_rectangle_t> &rectangles) const {
    xcb_shape_rectangles(
        m_x11.get(), static_cast<std::uint8_t>(operation),
        static_cast<std::uint8_t>(kind), XCB_CLIP_ORDERING_UNSORTED, m_window,
        0, 0, static_cast<std::uint32_t>(rectangles.size()), rectangles.data());
  }

  static xcb_rectangle_t make_rectangle(int x, int y, int width, int height) {
    return {static_cast<std::int16_t>(x), static_cast<std::int16_t>(y),
            static_cast<std::uint16_t>(std::max(width, 0)),
            static_cast<std::uint16_t>(std::max(height, 0))};
  }

  static void add_cutout(const cutout &c,
                         std::vector<xcb_rectangle_t> &result) {
    const auto &r = c.area;
    auto radius =
        std::max(std::min(c.corner_radius, std::min(r.width, r.height) / 2), 0);
    for (int row = 0; row < radius; ++row) {
      auto distance = radius - row - 0.5;
      auto inset = static_cast<int>(std::lround(
          radius - std::sqrt(radius * radius - distance * distance)));
      auto add_row = [&](int y, int left_corner, int right_corner) {
        auto left = c.square_corners & left_corner ? 0 : inset;
        auto right = c.square_corners & right_corner ? 0 : inset;
        result.push_back(
            make_rectangle(r.x + left, y, r.width - left - right, 1));
      };
      add_row(r.y + row, 1, 2);
      add_row(r.y + r.height - 1 - row, 8, 4);
    }
    result.push_back(
        make_rectangle(r.x, r.y + radius, r.width, r.height - 2 * radius));
  }

  x11_connection &m_x11;
  xcb_window_t m_window;
  xcb_window_t m_content;
  rectangle m_bounds{};
  int m_page_top{};
  std::vector<cutout> m_cutouts;
  bool m_is_visible{true};
  bool m_is_main_window_hidden{};
  bool m_is_drawing_while_hidden{};
  bool m_is_fullscreen{};
  bool m_is_input_enabled{true};
  std::function<void(bool)> m_on_fullscreen;
};

/// Lets users drop files and other things into browser windows.
///
/// Other applications only talk to top-level windows (see the XDND protocol),
/// so we have to pass their messages on to the browser window below the pointer
/// and pass on the replies. Each side believes that it's talking to us. The
/// data itself is transferred directly.
class x11_drop_relay {
public:
  /// Returns the browser window at the position relative to the screen.
  using find_target_t = std::function<xcb_window_t(int x, int y)>;

  x11_drop_relay(x11_connection &x11, xcb_window_t window,
                 find_target_t find_target)
      : m_x11(x11), m_window(window), m_find_target(std::move(find_target)) {
    // Tell other applications that they can use the window.
    const std::uint32_t version = 5;
    xcb_change_property(m_x11.get(), XCB_PROP_MODE_REPLACE, m_window,
                        m_x11.atom("XdndAware"), XCB_ATOM_ATOM, 32, 1,
                        &version);
  }

  void handle_message(const xcb_client_message_event_t &event) {
    message data{};
    std::copy_n(event.data.data32, data.size(), data.begin());
    auto is = [&](const char *name) { return event.type == m_x11.atom(name); };
    if (is("XdndEnter")) {
      on_enter(data);
    } else if (is("XdndPosition")) {
      on_position(data);
    } else if (is("XdndLeave")) {
      send_to_target("XdndLeave", data);
      m_target = XCB_WINDOW_NONE;
    } else if (is("XdndDrop")) {
      if (m_target) {
        send_to_target("XdndDrop", data);
      } else {
        send_to_source("XdndFinished", {{m_window, 0, 0, 0, 0}});
      }
    } else if (m_target && data[0] == m_target) {
      if (is("XdndStatus")) {
        // Always ask for more messages because the target may change.
        send_to_source("XdndStatus", {{m_window, data[1] | 2U, 0, 0, data[4]}});
      } else if (is("XdndFinished")) {
        send_to_source("XdndFinished", {{m_window, data[1], data[2], 0, 0}});
        m_target = XCB_WINDOW_NONE;
      }
    }
  }

private:
  using message = std::array<std::uint32_t, 5>;

  void on_enter(const message &data) {
    m_source = data[0];
    m_enter = data;
    m_target = XCB_WINDOW_NONE;
    // Only the first three types are part of the message.
    auto types = m_x11.get_property32(m_source, "XdndTypeList");
    xcb_change_property(m_x11.get(), XCB_PROP_MODE_REPLACE, m_window,
                        m_x11.atom("XdndTypeList"), XCB_ATOM_ATOM, 32,
                        static_cast<std::uint32_t>(types.size()), types.data());
  }

  void on_position(const message &data) {
    auto target = m_find_target(static_cast<int>(data[2] >> 16U),
                                static_cast<int>(data[2] & 0xffffU));
    if (target != m_target) {
      send_to_target("XdndLeave", {});
      m_target = target;
      send_to_target("XdndEnter", m_enter);
    }
    if (target) {
      send_to_target("XdndPosition", data);
    } else {
      send_to_source("XdndStatus", {{m_window, 2, 0, 0, 0}});
    }
  }

  void send_to_target(const char *type, message data) {
    data[0] = m_window;
    send(m_target, type, data);
  }

  void send_to_source(const char *type, const message &data) {
    send(m_source, type, data);
  }

  void send(xcb_window_t window, const char *type, const message &data) {
    if (!window) {
      return;
    }
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE;
    event.format = 32;
    event.window = window;
    event.type = m_x11.atom(type);
    std::copy(data.begin(), data.end(), event.data.data32);
    xcb_send_event(m_x11.get(), 0, window, XCB_EVENT_MASK_NO_EVENT,
                   reinterpret_cast<const char *>(&event));
    m_x11.flush();
  }

  x11_connection &m_x11;
  xcb_window_t m_window;
  find_target_t m_find_target;
  xcb_window_t m_source{};
  xcb_window_t m_target{};
  message m_enter{};
};

/// The application's top-level window.
///
/// The browser owns the pointer while a mouse button is pressed inside of its
/// window, so it's too late to start moving the window when the page tells us
/// about the press. Therefore we put transparent windows on top where the
/// window can be moved or resized, and we get the press instead of the browser.
///
/// The window for moving is inside of the browser's window. X11 passes pointer
/// movement on to the browser because we don't ask for that, so the page can
/// tell us when the pointer has left the area.
class x11_main_window {
public:
  struct handlers {
    /// The user wants to close the window.
    std::function<void()> on_close;
    /// The window was maximized, restored, etc.
    std::function<void()> on_state_changed;
    /// Position relative to the page, and X11 button number of a click in the
    /// area for moving the window.
    std::function<void(int x, int y, int button)> on_click;
  };

  /// Creates a new window, or uses an existing one if @p window isn't zero. The
  /// owner of an existing window has to set all of its properties, and has to
  /// pass messages on to @ref handle_client_message.
  ///
  /// @param page_accepts_drops Whether files etc. can be dropped onto the page.
  /// It's always possible in the case of views.
  x11_main_window(x11_connection &x11, xcb_window_t window,
                  const std::string &app_name, bool frameless,
                  bool page_accepts_drops, handlers callbacks)
      : m_x11(x11),
        m_window(window),
        m_is_frameless(frameless),
        m_page_accepts_drops(page_accepts_drops),
        m_handlers(std::move(callbacks)) {
    if (window) {
      attach();
    } else {
      create(app_name);
    }
    m_drop_relay.reset(new x11_drop_relay{
        x11, m_window, [this](int x, int y) { return find_content_at(x, y); }});
    if (m_is_frameless) {
      create_edges();
    }
    x11.flush();
  }

  ~x11_main_window() {
    m_page.reset();
    if (!m_x11.is_open()) {
      return;
    }
    if (m_is_owner) {
      xcb_destroy_window(m_x11.get(), m_window);
    } else {
      for (auto edge : m_edges) {
        if (edge) {
          xcb_destroy_window(m_x11.get(), edge);
        }
      }
    }
    m_x11.flush();
  }

  x11_main_window(const x11_main_window &) = delete;
  x11_main_window &operator=(const x11_main_window &) = delete;
  x11_main_window(x11_main_window &&) = delete;
  x11_main_window &operator=(x11_main_window &&) = delete;

  xcb_window_t window() const { return m_window; }
  bool is_maximized() const { return m_is_maximized; }
  bool is_fullscreen() const { return m_is_fullscreen; }

  /// Sets the browser window that fills this window.
  void set_page(xcb_window_t content) {
    m_page.reset(new x11_container{m_x11, m_window, content});
    m_page->set_main_window_hidden(is_hidden());
    m_page->set_fullscreen_handler(
        [this](bool fullscreen) { set_fullscreen(fullscreen); });
    m_focused = m_page.get();
    if (m_is_frameless) {
      m_drag_window = create_input_window(content, XCB_CURSOR_NONE,
                                          XCB_EVENT_MASK_BUTTON_PRESS |
                                              XCB_EVENT_MASK_BUTTON_RELEASE |
                                              XCB_EVENT_MASK_BUTTON_MOTION);
      const std::uint32_t events =
          XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
      xcb_change_window_attributes(m_x11.get(), content, XCB_CW_EVENT_MASK,
                                   &events);
      raise_edges();
    }
    layout();
  }

  void set_title(const std::string &title) {
    set_text("_NET_WM_NAME", title, m_x11.atom("UTF8_STRING"));
    set_text("WM_NAME", title, m_x11.atom("UTF8_STRING"));
    m_x11.flush();
  }

  /// Sets the color that is visible where the browser hasn't drawn yet.
  void set_background(std::uint32_t rgb) {
    xcb_change_window_attributes(m_x11.get(), m_window, XCB_CW_BACK_PIXEL,
                                 &rgb);
    if (m_page) {
      xcb_change_window_attributes(m_x11.get(), m_page->window(),
                                   XCB_CW_BACK_PIXEL, &rgb);
    }
    m_x11.flush();
  }

  void set_size(int width, int height) {
    const std::array<std::uint32_t, 2> values{
        {static_cast<std::uint32_t>(std::max(width, 1)),
         static_cast<std::uint32_t>(std::max(height, 1))}};
    xcb_configure_window(m_x11.get(), m_window,
                         XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
                         values.data());
    m_x11.flush();
  }

  void set_min_size(int width, int height) {
    m_min_size = {{width, height}};
    update_size_hints();
  }

  /// There is no limit if both are zero.
  void set_max_size(int width, int height) {
    m_max_size = {{width, height}};
    update_size_hints();
  }

  void set_maximized(bool maximized) {
    m_x11.send_to_window_manager(
        m_window, "_NET_WM_STATE",
        {{maximized ? 1U : 0U, m_x11.atom("_NET_WM_STATE_MAXIMIZED_HORZ"),
          m_x11.atom("_NET_WM_STATE_MAXIMIZED_VERT"), 1, 0}});
  }

  void set_fullscreen(bool fullscreen) {
    m_x11.send_to_window_manager(
        m_window, "_NET_WM_STATE",
        {{fullscreen ? 1U : 0U, m_x11.atom("_NET_WM_STATE_FULLSCREEN"), 0, 1,
          0}});
  }

  void minimize() {
    constexpr const std::uint32_t iconic_state = 3;
    m_x11.send_to_window_manager(m_window, "WM_CHANGE_STATE",
                                 {{iconic_state, 0, 0, 0, 0}});
  }

  void show() {
    xcb_map_window(m_x11.get(), m_window);
    // Act on behalf of the user. The window manager would otherwise be allowed
    // to only highlight the window in the task bar.
    constexpr const std::uint32_t source_pager = 2;
    m_x11.send_to_window_manager(m_window, "_NET_ACTIVE_WINDOW",
                                 {{source_pager, XCB_CURRENT_TIME, 0, 0, 0}});
  }

  void hide() const { m_x11.withdraw(m_window); }

  /// Sets the position of the page in the window.
  void set_page_top(int top) {
    m_page_top = top;
    for (auto *view : m_views) {
      view->set_page_top(top);
    }
  }
  int page_top() const { return m_page_top; }

  /// Sets the area where the window can be moved, relative to the page.
  void set_drag_area(const rectangle &area) {
    if (!m_is_frameless) {
      return;
    }
    if (area.width > 0 && area.height > 0) {
      m_drag_area = area;
      m_x11.move_resize(m_drag_window, area.x, m_page_top + area.y, area.width,
                        area.height);
      xcb_map_window(m_x11.get(), m_drag_window);
    } else {
      xcb_unmap_window(m_x11.get(), m_drag_window);
    }
    m_x11.flush();
  }

  /// Sets the number of device pixels per CSS pixel.
  void set_scale(double scale) {
    if (scale > 0 && scale != m_scale) {
      m_scale = scale;
      layout();
    }
  }

  void add_view(x11_container *view) {
    m_views.push_back(view);
    view->set_page_top(m_page_top);
    view->set_main_window_hidden(is_hidden());
    if (m_is_frameless) {
      raise_edges();
    }
    m_x11.flush();
  }

  void remove_view(x11_container *view) {
    if (forget_view(view)) {
      set_focus(m_page.get());
    }
  }

  /// Moves a view from another window into this one.
  void adopt_view(x11_container *view, x11_main_window &previous) {
    // The other window may not be the active one so it must not take focus.
    previous.forget_view(view);
    view->set_parent(m_window);
    add_view(view);
  }

  void focus_page() { set_focus(m_page.get()); }

  /// Decides which browser window gets keyboard input.
  void set_focus(x11_container *container) {
    m_focused = container;
    if (container) {
      container->focus();
    }
  }

  /// Handles messages from the window manager and from drag sources. X11 only
  /// delivers those to the connection that has created the window.
  void handle_client_message(const xcb_client_message_event_t &event) {
    if (event.window != m_window) {
      return;
    }
    if (event.type != m_x11.atom("WM_PROTOCOLS")) {
      m_drop_relay->handle_message(event);
      return;
    }
    auto protocol = event.data.data32[0];
    if (protocol == m_x11.atom("WM_DELETE_WINDOW")) {
      m_handlers.on_close();
    } else if (protocol == m_x11.atom("WM_TAKE_FOCUS")) {
      set_focus(m_focused);
    }
  }

  void handle_event(const xcb_generic_event_t &event) {
    if (m_page) {
      m_page->handle_event(event);
    }
    switch (event.response_type & 0x7f) {
    case XCB_CONFIGURE_NOTIFY: {
      const auto &e =
          reinterpret_cast<const xcb_configure_notify_event_t &>(event);
      if (e.window == m_window &&
          (e.width != m_width || e.height != m_height)) {
        m_width = e.width;
        m_height = e.height;
        layout();
      }
      break;
    }
    case XCB_UNMAP_NOTIFY: {
      const auto &e = reinterpret_cast<const xcb_unmap_notify_event_t &>(event);
      if (e.window == m_window) {
        m_is_mapped = false;
        update_hidden();
      }
      break;
    }
    case XCB_MAP_NOTIFY: {
      const auto &e = reinterpret_cast<const xcb_map_notify_event_t &>(event);
      if (e.window == m_window) {
        m_is_mapped = true;
        update_hidden();
      }
      // The browser may create a window for its graphics output at any time.
      if (m_drag_window && e.event == m_page->content() &&
          e.window != e.event && e.window != m_drag_window) {
        m_x11.raise(m_drag_window);
        m_x11.flush();
      }
      break;
    }
    case XCB_PROPERTY_NOTIFY: {
      const auto &e =
          reinterpret_cast<const xcb_property_notify_event_t &>(event);
      if (e.window == m_window && e.atom == m_x11.atom("_NET_WM_STATE")) {
        auto has_changed = read_state();
        update_hidden();
        if (has_changed) {
          layout();
          if (!m_is_fullscreen && m_page && m_page->is_fullscreen()) {
            m_page->set_fullscreen(false);
          }
          m_handlers.on_state_changed();
        }
      }
      break;
    }
    case XCB_FOCUS_IN: {
      const auto &e = reinterpret_cast<const xcb_focus_in_event_t &>(event);
      // Other values mean that a window inside of ours got focus, or that only
      // the pointer matters.
      if (e.event == m_window && (e.detail == XCB_NOTIFY_DETAIL_ANCESTOR ||
                                  e.detail == XCB_NOTIFY_DETAIL_INFERIOR ||
                                  e.detail == XCB_NOTIFY_DETAIL_NONLINEAR)) {
        set_focus(m_focused);
      }
      break;
    }
    case XCB_CLIENT_MESSAGE:
      handle_client_message(
          reinterpret_cast<const xcb_client_message_event_t &>(event));
      break;
    case XCB_BUTTON_PRESS:
      on_press(reinterpret_cast<const xcb_button_press_event_t &>(event));
      break;
    case XCB_MOTION_NOTIFY:
      on_motion(reinterpret_cast<const xcb_motion_notify_event_t &>(event));
      break;
    case XCB_BUTTON_RELEASE:
      on_release(reinterpret_cast<const xcb_button_release_event_t &>(event));
      break;
    default:
      break;
    }
  }

private:
  // Values used by _NET_WM_MOVERESIZE. Those for resizing start at the top left
  // corner and continue clockwise.
  enum : std::uint32_t { move_action = 8 };
  static constexpr const int edge_count = 8;

  static constexpr const std::uint32_t window_events =
      XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE |
      XCB_EVENT_MASK_FOCUS_CHANGE;

  void attach() {
    const std::uint32_t events = window_events;
    xcb_change_window_attributes(m_x11.get(), m_window, XCB_CW_EVENT_MASK,
                                 &events);
    auto geometry = x11_connection::make_reply(xcb_get_geometry_reply(
        m_x11.get(), xcb_get_geometry(m_x11.get(), m_window), nullptr));
    if (geometry) {
      m_width = geometry->width;
      m_height = geometry->height;
    }
    auto attributes =
        x11_connection::make_reply(xcb_get_window_attributes_reply(
            m_x11.get(), xcb_get_window_attributes(m_x11.get(), m_window),
            nullptr));
    m_is_mapped = attributes && attributes->map_state != XCB_MAP_STATE_UNMAPPED;
    read_state();
    m_was_hidden = is_hidden();
  }

  void create(const std::string &app_name) {
    m_window = xcb_generate_id(m_x11.get());
    m_is_owner = true;
    const std::array<std::uint32_t, 2> values{{0xffffff, window_events}};
    xcb_create_window(m_x11.get(), XCB_COPY_FROM_PARENT, m_window, m_x11.root(),
                      0, 0, static_cast<std::uint16_t>(m_width),
                      static_cast<std::uint16_t>(m_height), 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values.data());
    // Instance and class, both with null terminator
    auto null = std::string(1, '\0');
    set_text("WM_CLASS", app_name + null + app_name + null, XCB_ATOM_STRING);
    set_values("_NET_WM_PID", XCB_ATOM_CARDINAL,
               {static_cast<std::uint32_t>(::getpid())});
    set_values("WM_PROTOCOLS", XCB_ATOM_ATOM,
               {m_x11.atom("WM_DELETE_WINDOW"), m_x11.atom("WM_TAKE_FOCUS")});
    // Tell the window manager to not give keyboard focus to the window itself,
    // only to notify us ("globally active" in the ICCCM). Otherwise the browser
    // would lose focus for a moment with every click, and close its menus.
    constexpr const std::uint32_t has_input_hint = 1;
    set_values("WM_HINTS", XCB_ATOM_WM_HINTS,
               {has_input_hint, 0, 0, 0, 0, 0, 0, 0, 0});
    set_title(app_name);
    if (m_is_frameless) {
      // Only the "decorations" field is valid, and it's 0.
      set_values("_MOTIF_WM_HINTS", m_x11.atom("_MOTIF_WM_HINTS"),
                 {2, 0, 0, 0, 0});
    }
  }

  void set_text(const std::string &name, const std::string &value,
                xcb_atom_t type) {
    xcb_change_property(m_x11.get(), XCB_PROP_MODE_REPLACE, m_window,
                        m_x11.atom(name), type, 8,
                        static_cast<std::uint32_t>(value.size()), value.data());
  }

  void set_values(const std::string &name, xcb_atom_t type,
                  const std::vector<std::uint32_t> &values) {
    xcb_change_property(
        m_x11.get(), XCB_PROP_MODE_REPLACE, m_window, m_x11.atom(name), type,
        32, static_cast<std::uint32_t>(values.size()), values.data());
  }

  // See WM_NORMAL_HINTS in the ICCCM.
  void update_size_hints() {
    constexpr const std::uint32_t has_min_size = 1U << 4U;
    constexpr const std::uint32_t has_max_size = 1U << 5U;
    std::vector<std::uint32_t> hints(18);
    hints[0] = has_min_size;
    hints[5] = static_cast<std::uint32_t>(m_min_size[0]);
    hints[6] = static_cast<std::uint32_t>(m_min_size[1]);
    if (m_max_size[0] > 0 || m_max_size[1] > 0) {
      hints[0] |= has_max_size;
      hints[7] = static_cast<std::uint32_t>(m_max_size[0]);
      hints[8] = static_cast<std::uint32_t>(m_max_size[1]);
    }
    set_values("WM_NORMAL_HINTS", XCB_ATOM_WM_SIZE_HINTS, hints);
    m_x11.flush();
  }

  void create_edges() {
    // Glyphs in the standard cursor font, in the same order as the actions.
    const std::array<std::uint16_t, edge_count> glyphs{
        {134, 138, 136, 96, 14, 16, 12, 70}};
    const std::string font_name = "cursor";
    auto font = xcb_generate_id(m_x11.get());
    xcb_open_font(m_x11.get(), font,
                  static_cast<std::uint16_t>(font_name.size()),
                  font_name.c_str());
    for (size_t i = 0; i < glyphs.size(); ++i) {
      auto cursor = xcb_generate_id(m_x11.get());
      xcb_create_glyph_cursor(m_x11.get(), cursor, font, font, glyphs.at(i),
                              glyphs.at(i) + 1, 0, 0, 0, 0xffff, 0xffff,
                              0xffff);
      m_edges.at(i) =
          create_input_window(m_window, cursor, XCB_EVENT_MASK_BUTTON_PRESS);
      xcb_free_cursor(m_x11.get(), cursor);
    }
    xcb_close_font(m_x11.get(), font);
  }

  xcb_window_t create_input_window(xcb_window_t parent, xcb_cursor_t cursor,
                                   std::uint32_t events) const {
    auto window = xcb_generate_id(m_x11.get());
    const std::array<std::uint32_t, 2> values{{events, cursor}};
    xcb_create_window(m_x11.get(), 0, window, parent, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_EVENT_MASK | XCB_CW_CURSOR, values.data());
    return window;
  }

  void raise_edges() const {
    for (auto edge : m_edges) {
      m_x11.raise(edge);
    }
  }

  void layout() {
    if (m_page) {
      m_page->set_bounds({0, 0, m_width, m_height});
    }
    if (m_is_frameless) {
      layout_edges();
    }
    m_x11.flush();
  }

  void layout_edges() const {
    if (m_is_maximized || m_is_fullscreen) {
      for (auto edge : m_edges) {
        xcb_unmap_window(m_x11.get(), edge);
      }
      return;
    }
    auto w = m_width;
    auto h = m_height;
    auto t = static_cast<int>(std::lround(5 * m_scale));  // Thickness
    auto c = static_cast<int>(std::lround(12 * m_scale)); // Corner
    const std::array<rectangle, edge_count> areas{{{0, 0, c, c},
                                                   {c, 0, w - 2 * c, t},
                                                   {w - c, 0, c, c},
                                                   {w - t, c, t, h - 2 * c},
                                                   {w - c, h - c, c, c},
                                                   {c, h - t, w - 2 * c, t},
                                                   {0, h - c, c, c},
                                                   {0, c, t, h - 2 * c}}};
    for (size_t i = 0; i < areas.size(); ++i) {
      const auto &area = areas.at(i);
      m_x11.move_resize(m_edges.at(i), area.x, area.y, area.width, area.height);
      // Corners would otherwise cover buttons in the corners of the window.
      if (i % 2 == 0) {
        shape_corner(m_edges.at(i), i, c, t);
      }
      xcb_map_window(m_x11.get(), m_edges.at(i));
    }
  }

  // Makes the corner L-shaped.
  void shape_corner(xcb_window_t window, size_t index, int size,
                    int thickness) const {
    auto is_right = index == 2 || index == 4;
    auto is_bottom = index == 4 || index == 6;
    auto length = static_cast<std::uint16_t>(size);
    auto width = static_cast<std::uint16_t>(thickness);
    auto offset = static_cast<std::int16_t>(size - thickness);
    const std::int16_t start = 0;
    const std::array<xcb_rectangle_t, 2> parts{
        {{start, is_bottom ? offset : start, length, width},
         {is_right ? offset : start, start, width, length}}};
    for (auto kind : {XCB_SHAPE_SK_BOUNDING, XCB_SHAPE_SK_INPUT}) {
      xcb_shape_rectangles(
          m_x11.get(), XCB_SHAPE_SO_SET, static_cast<std::uint8_t>(kind),
          XCB_CLIP_ORDERING_UNSORTED, window, 0, 0,
          static_cast<std::uint32_t>(parts.size()), parts.data());
    }
  }

  // Returns whether the state has changed.
  bool read_state() {
    auto states = m_x11.get_property32(m_window, "_NET_WM_STATE");
    auto has = [&](const std::string &name) {
      return std::find(states.begin(), states.end(), m_x11.atom(name)) !=
             states.end();
    };
    auto is_maximized = has("_NET_WM_STATE_MAXIMIZED_HORZ") &&
                        has("_NET_WM_STATE_MAXIMIZED_VERT");
    auto is_fullscreen = has("_NET_WM_STATE_FULLSCREEN");
    auto changed =
        is_maximized != m_is_maximized || is_fullscreen != m_is_fullscreen;
    m_is_maximized = is_maximized;
    m_is_fullscreen = is_fullscreen;
    m_is_minimized = has("_NET_WM_STATE_HIDDEN");
    return changed;
  }

  /// Returns whether the view had focus. The page has it after that.
  bool forget_view(x11_container *view) {
    m_views.erase(std::remove(m_views.begin(), m_views.end(), view),
                  m_views.end());
    if (m_focused != view) {
      return false;
    }
    m_focused = m_page.get();
    return true;
  }

  bool is_hidden() const { return !m_is_mapped || m_is_minimized; }

  void update_hidden() {
    if (is_hidden() == m_was_hidden) {
      return;
    }
    m_was_hidden = is_hidden();
    if (m_page) {
      m_page->set_main_window_hidden(m_was_hidden);
    }
    for (auto *view : m_views) {
      view->set_main_window_hidden(m_was_hidden);
    }
  }

  x11_container *find_container(xcb_window_t window) const {
    if (m_page && m_page->window() == window) {
      return m_page.get();
    }
    for (auto *view : m_views) {
      if (view->window() == window) {
        return view;
      }
    }
    return nullptr;
  }

  xcb_window_t find_content_at(int root_x, int root_y) const {
    auto position = x11_connection::make_reply(xcb_translate_coordinates_reply(
        m_x11.get(),
        xcb_translate_coordinates(m_x11.get(), m_x11.root(), m_window,
                                  static_cast<std::int16_t>(root_x),
                                  static_cast<std::int16_t>(root_y)),
        nullptr));
    if (!position || !m_page) {
      return XCB_WINDOW_NONE;
    }
    for (const auto *view : m_views) {
      if (view->contains(position->dst_x, position->dst_y)) {
        return view->content();
      }
    }
    return m_page_accepts_drops ? m_page->content()
                                : static_cast<xcb_window_t>(XCB_WINDOW_NONE);
  }

  void on_press(const xcb_button_press_event_t &event) {
    if (auto *container = find_container(event.event)) {
      // The browser asks the window manager for keyboard focus, but that only
      // works for windows that the window manager knows about.
      set_focus(container);
      // Let the browser have the event. Don't use the time of the event because
      // the window manager may have held it back for a while. The server would
      // then ignore this request, and the pointer would be stuck.
      xcb_allow_events(m_x11.get(), XCB_ALLOW_REPLAY_POINTER, XCB_CURRENT_TIME);
      m_x11.flush();
      return;
    }
    if (event.detail != XCB_BUTTON_INDEX_1) {
      return;
    }
    auto edge = std::find(m_edges.begin(), m_edges.end(), event.event);
    if (edge != m_edges.end()) {
      start_action(static_cast<std::uint32_t>(edge - m_edges.begin()),
                   event.root_x, event.root_y);
      return;
    }
    if (event.event != m_drag_window) {
      return;
    }
    constexpr const xcb_timestamp_t double_click_time = 400;
    if (m_has_clicked && event.time - m_press.time <= double_click_time &&
        is_near_press(event.root_x, event.root_y)) {
      m_has_clicked = false;
      set_maximized(!m_is_maximized);
      return;
    }
    m_press = event;
    m_is_pressed = true;
    m_has_clicked = false;
  }

  void on_motion(const xcb_motion_notify_event_t &event) {
    // Don't move the window when the user only wants to click.
    if (m_is_pressed && !is_near_press(event.root_x, event.root_y)) {
      m_is_pressed = false;
      start_action(move_action, m_press.root_x, m_press.root_y);
    }
  }

  void on_release(const xcb_button_release_event_t &event) {
    if (event.event != m_drag_window) {
      return;
    }
    if (event.detail == XCB_BUTTON_INDEX_1) {
      if (!m_is_pressed) {
        return;
      }
      m_is_pressed = false;
      m_has_clicked = true;
    }
    // Buttons above 3 are for scrolling.
    if (event.detail <= XCB_BUTTON_INDEX_3) {
      set_focus(m_page.get());
      m_handlers.on_click(m_drag_area.x + event.event_x,
                          m_drag_area.y + event.event_y, event.detail);
    }
  }

  bool is_near_press(int root_x, int root_y) const {
    auto distance = 4 * m_scale;
    return std::abs(root_x - m_press.root_x) <= distance &&
           std::abs(root_y - m_press.root_y) <= distance;
  }

  // Lets the window manager take over until the button is released.
  void start_action(std::uint32_t action, int root_x, int root_y) {
    xcb_ungrab_pointer(m_x11.get(), XCB_CURRENT_TIME);
    m_x11.send_to_window_manager(
        m_window, "_NET_WM_MOVERESIZE",
        {{static_cast<std::uint32_t>(root_x),
          static_cast<std::uint32_t>(root_y), action, XCB_BUTTON_INDEX_1, 1}});
  }

  x11_connection &m_x11;
  xcb_window_t m_window;
  bool m_is_owner{};
  bool m_is_frameless;
  bool m_page_accepts_drops;
  handlers m_handlers;
  std::unique_ptr<x11_drop_relay> m_drop_relay;
  int m_width{640};
  int m_height{480};
  std::array<int, 2> m_min_size{};
  std::array<int, 2> m_max_size{};
  double m_scale{1};
  int m_page_top{};
  bool m_is_maximized{};
  bool m_is_fullscreen{};
  bool m_is_minimized{};
  bool m_is_mapped{};
  bool m_was_hidden{true};
  std::unique_ptr<x11_container> m_page;
  std::vector<x11_container *> m_views;
  x11_container *m_focused{};
  xcb_window_t m_drag_window{};
  rectangle m_drag_area{};
  std::array<xcb_window_t, edge_count> m_edges{};
  xcb_button_press_event_t m_press{};
  bool m_is_pressed{};
  bool m_has_clicked{};
};

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_X11_HH
