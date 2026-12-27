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

#ifndef WEBVIEW_PLATFORM_LINUX_CHROMIUM_CDP_HH
#define WEBVIEW_PLATFORM_LINUX_CHROMIUM_CDP_HH

#if defined(__cplusplus) && !defined(WEBVIEW_HEADER)

#include "../../../../macros.h"

#if defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)

#include "../../../json.hh"

#include <array>
#include <cerrno>
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <utility>

#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>

namespace webview {
namespace detail {
namespace chromium {

/// Response to a Chrome DevTools Protocol (CDP) command.
struct cdp_response {
  bool ok;
  /// JSON object with the result if successful, otherwise an error message.
  std::string result;
};

/// Exchanges Chrome DevTools Protocol (CDP) messages with a browser.
/// Must only be used by a single thread.
///
/// See https://chromedevtools.github.io/devtools-protocol/
class cdp_connection {
public:
  using response_handler_t = std::function<void(const cdp_response &)>;
  using event_handler_t =
      std::function<void(const std::string &method, const std::string &params,
                         const std::string &session_id)>;

  cdp_connection() = default;

  cdp_connection(const cdp_connection &) = delete;
  cdp_connection &operator=(const cdp_connection &) = delete;
  cdp_connection(cdp_connection &&) = delete;
  cdp_connection &operator=(cdp_connection &&) = delete;

  void open(int fd, event_handler_t on_event) {
    m_fd = fd;
    m_on_event = std::move(on_event);
    m_received.clear();
    m_scanned_size = 0;
    m_response_handlers.clear();
  }

  bool is_open() const { return m_fd >= 0; }

  /// Sends a command. The browser executes commands in the order we send them.
  /// The handler isn't called if the connection is lost.
  bool send(const std::string &method, const std::string &params,
            const std::string &session_id, response_handler_t handler) {
    if (!is_open()) {
      return false;
    }
    auto id = ++m_last_id;
    auto message = "{\"id\":" + std::to_string(id) +
                   ",\"method\":" + json_escape(method) +
                   ",\"params\":" + (params.empty() ? "{}" : params);
    if (!session_id.empty()) {
      message += ",\"sessionId\":" + json_escape(session_id);
    }
    message += "}";
    // Messages are terminated by a null character.
    if (!write(message.c_str(), message.size() + 1)) {
      return false;
    }
    if (handler) {
      m_response_handlers[id] = std::move(handler);
    }
    return true;
  }

  /// Handles everything we have received without waiting for more.
  /// Returns false when the browser has closed the connection.
  bool receive() {
    std::array<char, 65536> chunk;
    while (is_open()) {
      auto size = ::recv(m_fd, chunk.data(), chunk.size(), MSG_DONTWAIT);
      if (size > 0) {
        m_received.append(chunk.data(), static_cast<size_t>(size));
        handle_received();
        continue;
      }
      if (size < 0 && errno == EINTR) {
        continue;
      }
      if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return true;
      }
      m_fd = -1;
    }
    return false;
  }

  /// Sets something else that needs attention while we wait. The function must
  /// handle everything that is available. Pass a null pointer to remove it.
  void set_other_source(int fd, std::function<void()> handler) {
    m_other_fd = fd;
    m_other_handler = std::move(handler);
  }

  /// Handles messages until the predicate returns true.
  /// Returns false on timeout or when the connection is lost.
  bool wait_until(const std::function<bool()> &predicate,
                  std::chrono::milliseconds timeout) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
      auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (!is_open() || remaining.count() <= 0) {
        return false;
      }
      std::array<::pollfd, 2> descriptors{
          {{m_fd, POLLIN, 0}, {m_other_fd, POLLIN, 0}}};
      if (m_other_handler) {
        m_other_handler();
      }
      ::poll(descriptors.data(), m_other_handler ? 2 : 1,
             static_cast<int>(remaining.count()));
      receive();
    }
    return true;
  }

  /// Sends a command and waits for the response.
  cdp_response call(const std::string &method, const std::string &params,
                    const std::string &session_id,
                    std::chrono::milliseconds timeout) {
    cdp_response response{false, "No response"};
    bool done{};
    auto sent = send(method, params, session_id, [&](const cdp_response &r) {
      response = r;
      done = true;
    });
    auto id = m_last_id;
    if (!sent || !wait_until([&] { return done; }, timeout)) {
      // The handler refers to local variables.
      m_response_handlers.erase(id);
    }
    return response;
  }

private:
  bool write(const char *data, size_t size) const {
    while (size > 0) {
      auto written = ::send(m_fd, data, size, MSG_NOSIGNAL);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      data += written;
      size -= static_cast<size_t>(written);
    }
    return true;
  }

  void handle_received() {
    while (true) {
      auto end = m_received.find('\0', m_scanned_size);
      if (end == std::string::npos) {
        m_scanned_size = m_received.size();
        return;
      }
      // Leave our state consistent before handling the message because handlers
      // may call us again.
      auto message = m_received.substr(0, end);
      m_received.erase(0, end + 1);
      m_scanned_size = 0;
      handle_message(message);
    }
  }

  void handle_message(const std::string &message) {
    auto session_id = json_parse(message, "sessionId", 0);
    auto method = json_parse(message, "method", 0);
    if (!method.empty()) {
      if (m_on_event) {
        m_on_event(method, json_parse(message, "params", 0), session_id);
      }
      return;
    }
    auto id = std::strtoul(json_parse(message, "id", 0).c_str(), nullptr, 10);
    auto found = m_response_handlers.find(id);
    if (found == m_response_handlers.end()) {
      return;
    }
    auto handler = std::move(found->second);
    m_response_handlers.erase(found);
    auto error = json_parse(message, "error", 0);
    if (error.empty()) {
      handler({true, json_parse(message, "result", 0)});
    } else {
      handler({false, json_parse(error, "message", 0)});
    }
  }

  int m_fd{-1};
  int m_other_fd{-1};
  std::function<void()> m_other_handler;
  unsigned long m_last_id{};
  std::string m_received;
  size_t m_scanned_size{};
  event_handler_t m_on_event;
  std::map<unsigned long, response_handler_t> m_response_handlers;
};

} // namespace chromium
} // namespace detail
} // namespace webview

#endif // defined(WEBVIEW_PLATFORM_LINUX) && defined(WEBVIEW_CHROMIUM)
#endif // defined(__cplusplus) && !defined(WEBVIEW_HEADER)
#endif // WEBVIEW_PLATFORM_LINUX_CHROMIUM_CDP_HH
