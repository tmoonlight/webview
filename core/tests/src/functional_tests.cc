#include "webview/test_driver.hh"

#define WEBVIEW_VERSION_MAJOR 1
#define WEBVIEW_VERSION_MINOR 2
#define WEBVIEW_VERSION_PATCH 3
#define WEBVIEW_VERSION_PRE_RELEASE "-test"
#define WEBVIEW_VERSION_BUILD_METADATA "+gaabbccd"

#include "webview/webview.h"

#include <cassert>
#include <cstdint>

// This test should only run on Windows to enable us to perform a controlled
// "warm-up" of MS WebView2 in order to avoid the initial test from
// occationally timing out in CI.
#ifdef WEBVIEW_PLATFORM_WINDOWS
#include <iostream>

TEST_CASE("# Warm-up") {
  // Signal to the test runner that this may be a slow test.
  std::cerr << "[[slow]]" << std::endl; // NOLINT(performance-avoid-endl)
  webview::webview w(false, nullptr);
  w.dispatch([&]() { w.terminate(); });
  w.run();
}
#endif

TEST_CASE("Start app loop and terminate it") {
  webview::webview w(false, nullptr);
  w.dispatch([&]() { w.terminate(); });
  w.run();
}

void cb_assert_arg(webview_t w, void *arg) {
  REQUIRE(w != nullptr);
  REQUIRE(memcmp(arg, "arg", 3) == 0);
}

void cb_terminate(webview_t w, void *arg) {
  REQUIRE(arg == nullptr);
  webview_terminate(w);
}

TEST_CASE("Use C API to create a window, run app and terminate it") {
  webview_t w;
  w = webview_create(false, nullptr);
  webview_set_size(w, 480, 320, WEBVIEW_HINT_NONE);
  webview_set_title(w, "Test");
  webview_set_html(w, "set_html ok");
  webview_navigate(w, "data:text/plain,navigate%20ok");
  webview_dispatch(w, cb_assert_arg, (void *)"arg");
  webview_dispatch(w, cb_terminate, nullptr);
  webview_run(w);
  webview_destroy(w);
}

TEST_CASE("Use C API to test binding and unbinding") {
  struct context_t {
    webview_t w;
    unsigned int number;
  } context{};
  auto test = +[](const char *seq, const char *req, void *arg) {
    auto increment = +[](const char *seq, const char * /*req*/, void *arg) {
      auto *context = static_cast<context_t *>(arg);
      ++context->number;
      webview_return(context->w, seq, 0, "");
    };
    auto context = static_cast<context_t *>(arg);
    std::string req_(req);
    // Bind and increment number.
    if (req_ == "[0]") {
      REQUIRE(context->number == 0);
      webview_bind(context->w, "increment", increment, context);
      webview_eval(context->w,
                   "try{window.increment().then(r => window.test(1))"
                   ".catch(() => window.test(1,1))}"
                   "catch{window.test(1,1)}");
      webview_return(context->w, seq, 0, "");
      return;
    }
    // Unbind and make sure that we cannot increment even if we try.
    if (req_ == "[1]") {
      REQUIRE(context->number == 1);
      webview_unbind(context->w, "increment");
      webview_eval(context->w,
                   "try{window.increment().then(r => window.test(2))"
                   ".catch(() => window.test(2,1))}"
                   "catch{window.test(2,1)}");
      webview_return(context->w, seq, 0, "");
      return;
    }
    // Number should not have changed but we can bind again and change the number.
    if (req_ == "[2,1]") {
      REQUIRE(context->number == 1);
      webview_bind(context->w, "increment", increment, context);
      webview_eval(context->w,
                   "try{window.increment().then(r => window.test(3))"
                   ".catch(() => window.test(3,1))}"
                   "catch{window.test(3,1)}");
      webview_return(context->w, seq, 0, "");
      return;
    }
    // Finish test.
    if (req_ == "[3]") {
      REQUIRE(context->number == 2);
      webview_terminate(context->w);
      return;
    }
    REQUIRE(!"Should not reach here");
  };
  auto html = "<script>\n"
              "  window.test(0);\n"
              "</script>";
  auto w = webview_create(1, nullptr);
  context.w = w;
  // Attempting to remove non-existing binding is OK
  webview_unbind(w, "test");
  webview_bind(w, "test", test, &context);
  // Attempting to bind multiple times only binds once
  webview_bind(w, "test", test, &context);
  webview_set_html(w, html);
  webview_run(w);
}

TEST_CASE("Test synchronous binding and unbinding") {
  auto make_call_js = [](unsigned int result) {
    std::string js;
    js += "try{window.increment().then(r => window.test(";
    js += std::to_string(result);
    js += "))";
    js += ".catch(() => window.test(";
    js += std::to_string(result);
    js += ",1))}catch{window.test(";
    js += std::to_string(result);
    js += ",1)}";
    return js;
  };
  unsigned int number = 0;
  webview::webview w(false, nullptr);
  auto test = [&](const std::string &req) -> std::string {
    auto increment = [&](const std::string & /*req*/) -> std::string {
      ++number;
      return "";
    };
    // Bind and increment number.
    if (req == "[0]") {
      REQUIRE(number == 0);
      w.bind("increment", increment);
      w.eval(make_call_js(1));
      return "";
    }
    // Unbind and make sure that we cannot increment even if we try.
    if (req == "[1]") {
      REQUIRE(number == 1);
      w.unbind("increment");
      w.eval(make_call_js(2));
      return "";
    }
    // We should have gotten an error on the JS side.
    // Number should not have changed but we can bind again and change the number.
    if (req == "[2,1]") {
      REQUIRE(number == 1);
      w.bind("increment", increment);
      w.eval(make_call_js(3));
      return "";
    }
    // Finish test.
    if (req == "[3]") {
      REQUIRE(number == 2);
      w.terminate();
      return "";
    }
    REQUIRE(!"Should not reach here");
    return "";
  };
  auto html = "<script>\n"
              "  window.test(0);\n"
              "</script>";
  // Attempting to remove non-existing binding is OK
  w.unbind("test");
  w.bind("test", test);
  // Attempting to bind multiple times only binds once
  w.bind("test", test);
  w.set_html(html);
  w.run();
}

TEST_CASE("The string returned from a binding call must be JSON") {
  constexpr auto html =
      R"html(<script>
  try {
    window.loadData()
      .then(() => window.endTest(0))
      .catch(() => window.endTest(1));
  } catch {
    window.endTest(2);
  }
</script>)html";

  webview::webview w(true, nullptr);

  w.bind("loadData", [](const std::string & /*req*/) -> std::string {
    return "\"hello\"";
  });

  w.bind("endTest", [&](const std::string &req) -> std::string {
    REQUIRE(req != "[2]");
    REQUIRE(req != "[1]");
    REQUIRE(req == "[0]");
    w.terminate();
    return "";
  });

  w.set_html(html);
  w.run();
}

TEST_CASE("The string returned of a binding call must not be JS") {
  constexpr const auto html =
      R"html(<script>
  try {
    window.loadData()
      .then(() => window.endTest(0))
      .catch(() => window.endTest(1));
  } catch {
    window.endTest(2);
  }
</script>)html";

  webview::webview w(true, nullptr);

  w.bind("loadData", [](const std::string & /*req*/) -> std::string {
    // Try to load malicious JS code
    return "(()=>{document.body.innerHTML='gotcha';return 'hello';})()";
  });

  w.bind("endTest", [&](const std::string &req) -> std::string {
    REQUIRE(req != "[0]");
    REQUIRE(req != "[2]");
    REQUIRE(req == "[1]");
    w.terminate();
    return "";
  });

  w.set_html(html);
  w.run();
}

TEST_CASE("webview_version()") {
  auto vi = webview_version();
  REQUIRE(vi);
  REQUIRE(vi->version.major == 1);
  REQUIRE(vi->version.minor == 2);
  REQUIRE(vi->version.patch == 3);
  REQUIRE(std::string(vi->version_number) == "1.2.3");
  REQUIRE(std::string(vi->pre_release) == "-test");
  REQUIRE(std::string(vi->build_metadata) == "+gaabbccd");
  // The function should return the same pointer when called again.
  REQUIRE(webview_version() == vi);
}

struct test_webview : webview::browser_engine {
  using cb_t = std::function<void(test_webview *, int, const std::string &)>;
  test_webview(cb_t cb) : webview::browser_engine(true, nullptr), m_cb(cb) {}
  void on_message(const std::string &msg) override { m_cb(this, i++, msg); }
  int i = 0;
  cb_t m_cb;
};

TEST_CASE("Ensure that JS code can call native code and vice versa") {
  test_webview browser([](test_webview *w, int i, const std::string &msg) {
    switch (i) {
    case 0:
      REQUIRE(msg == "loaded");
      w->eval("window.__webview__.post('exiting ' + window.x)");
      break;
    case 1:
      REQUIRE(msg == "exiting 42");
      w->terminate();
      break;
    default:
      REQUIRE(0);
    }
  });
  browser.init(R"(
    window.x = 42;
    window.onload = () => {
      window.__webview__.post('loaded');
    };
  )");
  browser.navigate("data:text/html,%3Chtml%3Ehello%3C%2Fhtml%3E");
  browser.run();
}

#define ASSERT_WEBVIEW_FAILED(expr) REQUIRE(WEBVIEW_FAILED(expr))

TEST_CASE("Bad C API usage without crash") {
  webview_t w{};
  REQUIRE(webview_get_window(w) == nullptr);
  REQUIRE(webview_get_native_handle(w, WEBVIEW_NATIVE_HANDLE_KIND_UI_WINDOW) ==
          nullptr);
  ASSERT_WEBVIEW_FAILED(webview_set_size(w, 0, 0, WEBVIEW_HINT_NONE));
  ASSERT_WEBVIEW_FAILED(webview_navigate(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_set_title(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_set_html(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_init(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_eval(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_bind(w, nullptr, nullptr, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_unbind(w, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_return(w, nullptr, 0, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_dispatch(w, nullptr, nullptr));
  ASSERT_WEBVIEW_FAILED(webview_terminate(w));
  ASSERT_WEBVIEW_FAILED(webview_run(w));
  ASSERT_WEBVIEW_FAILED(webview_destroy(w));
}

TEST_CASE("Text isn't changed by bindings") {
  // Includes characters outside of the BMP, control characters and DEL.
  const std::string text = "\"a\\\\b \\\"q\\\" æ バズ 😀 \x7f \\n\"";
  webview::webview w(false, nullptr);
  std::string received;
  w.bind("getText", [&](const std::string & /*req*/) { return text; });
  w.bind("done", [&](const std::string &req) -> std::string {
    received = req;
    w.terminate();
    return "";
  });
  w.set_html("<script>getText().then(t => done(t))</script>");
  w.run();
  REQUIRE(received == "[" + text + "]");
}

#ifdef WEBVIEW_CHROMIUM
#include <cstdlib>
#include <fstream>
#include <memory>

using chromium_view_ptr = std::shared_ptr<webview::detail::chromium_view>;

TEST_CASE("Frames can't use bindings") {
  webview::webview w(false, nullptr);
  int call_count{};
  std::string result;
  w.init("window.isTop = true");
  w.bind("test", [&](const std::string & /*req*/) -> std::string {
    ++call_count;
    return "";
  });
  w.bind("done", [&](const std::string &req) -> std::string {
    result = req;
    w.terminate();
    return "";
  });
  // Frames with the same origin are in the same process so the function added
  // by CDP exists there.
  w.set_html(R"html(<iframe id="f" srcdoc="<script>
    const message = JSON.stringify({id: '1', method: 'test', params: []});
    if (window.__webview_message__) __webview_message__(message);
    parent.found = [typeof isTop, typeof test, typeof __webview__];
  </script>"></iframe><script>
    f.onload = () => done(found.join());
  </script>)html");
  w.run();
  REQUIRE(result == R"(["undefined,undefined,undefined"])");
  REQUIRE(call_count == 0);
}

TEST_CASE("Browser shortcuts are disabled unless used by the page") {
  webview::detail::chromium_options options;
  options.disable_browser_shortcuts = true;
  webview::webview w(false, nullptr, options);
  std::string result;
  auto press = [&](char letter) {
    auto code = std::to_string(static_cast<int>(letter));
    w.send_cdp_command("Input.dispatchKeyEvent",
                       "{\"type\":\"rawKeyDown\",\"modifiers\":2,"
                       "\"windowsVirtualKeyCode\":" +
                           code + ",\"key\":\"" +
                           static_cast<char>(std::tolower(letter)) + "\"}");
  };
  w.bind("ready", [&](const std::string & /*req*/) -> std::string {
    // Closes the window, is used by the page, copies text
    for (auto letter : {'W', 'K', 'C'}) {
      press(letter);
    }
    return "";
  });
  w.bind("done", [&](const std::string &req) -> std::string {
    result = req;
    w.terminate();
    return "";
  });
  w.set_html(R"html(<script>
    const log = [];
    addEventListener('keydown', e => {
      const before = e.defaultPrevented;
      setTimeout(() => {
        log.push(e.key, before, e.defaultPrevented);
        if (log.length === 9) { done(...log); }
      });
    });
    ready();
  </script>)html");
  w.run();
  REQUIRE(result == R"(["w",false,true,"k",false,true,"c",false,false])");
}

TEST_CASE("The page can get the path of a file") {
  std::string file_name{"/tmp/webview_test_XXXXXX"};
  REQUIRE(mkstemp(&file_name[0]) >= 0);
  webview::webview w(false, nullptr);
  std::string result;
  w.bind("ready", [&](const std::string & /*req*/) -> std::string {
    // The same as when the user selects a file
    w.send_cdp_command(
        "Runtime.evaluate", "{\"expression\":\"f\"}",
        [&](const webview::detail::chromium::cdp_response &response) {
          using webview::detail::json_escape;
          using webview::detail::json_parse;
          auto input = json_parse(response.result, "result", 0);
          w.send_cdp_command(
              "DOM.setFileInputFiles",
              "{\"files\":[" + json_escape(file_name) + "],\"objectId\":" +
                  json_escape(json_parse(input, "objectId", 0)) + "}");
          w.eval("__webview__.getFilePaths([f.files[0], new File([], 'x')])"
                 ".then(paths => done(...paths))");
        });
    return "";
  });
  w.bind("done", [&](const std::string &req) -> std::string {
    result = req;
    w.terminate();
    return "";
  });
  w.set_html("<input type=file id=f><script>ready()</script>");
  w.run();
  REQUIRE(result == "[\"" + file_name + "\",\"\"]");
  std::remove(file_name.c_str());
}

TEST_CASE("Unsuitable browsers are rejected") {
  webview::detail::chromium_options options;
  options.min_browser_version = 9999;
  std::string message;
  try {
    webview::webview w(false, nullptr, options);
  } catch (const webview::exception &e) {
    REQUIRE(e.error().code() == WEBVIEW_ERROR_MISSING_DEPENDENCY);
    message = e.what();
  }
  REQUIRE(message.find("Too old (Chrome/") != std::string::npos);
}

TEST_CASE("Existing windows can't be used") {
  int window{};
  auto create = [&] { webview::webview w(false, &window); };
  REQUIRE_THROW(webview::exception, create);
}

TEST_CASE("HTML that doesn't fit into a URL is rejected") {
  webview::webview w(false, nullptr);
  ASSERT_WEBVIEW_FAILED(
      w.set_html(std::string(2 * 1024 * 1024, 'x')).error().code());
  REQUIRE(w.set_html(std::string(1024 * 1024, 'x')).ok());
}

TEST_CASE("Closing the window can be prevented") {
  webview::detail::chromium_options options;
  options.use_x11 = true;
  webview::webview w(false, nullptr, options);
  REQUIRE(w.has_x11());
  auto close_window = [&] {
    // The same as what the window manager does
    webview::detail::chromium::x11_connection x11;
    REQUIRE(x11.open());
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE;
    event.format = 32;
    event.window = w.x11_window();
    event.type = x11.atom("WM_PROTOCOLS");
    event.data.data32[0] = x11.atom("WM_DELETE_WINDOW");
    xcb_send_event(x11.get(), 0, event.window, 0,
                   reinterpret_cast<const char *>(&event));
    // Wait until the server has processed the request before disconnecting.
    x11.get_property(x11.root(), "_NET_SUPPORTED");
  };
  int count{};
  w.set_close_handler([&] {
    ++count;
    w.dispatch(close_window);
    return count < 3;
  });
  w.dispatch(close_window);
  w.run();
  REQUIRE(count == 3);
  ASSERT_WEBVIEW_FAILED(w.navigate("about:blank").error().code());
}

static void test_views(const std::string &directory) {
  setenv("WEBVIEW_CHROMIUM_USER_DATA_DIR", (directory + "/data").c_str(), 1);
  std::ofstream{directory + "/test.html"} << "<title>view</title>";

  webview::detail::chromium_options options;
  options.frameless = true;
  webview::webview w(false, nullptr, options);

  using handler_t = std::function<void(const std::string &)>;
  auto evaluate = [](const chromium_view_ptr &view, const std::string &js,
                     const handler_t &handler) {
    view->send_cdp_command(
        "Runtime.evaluate",
        "{\"expression\":" + webview::detail::json_escape(js) + "}",
        [handler](const webview::detail::chromium::cdp_response &response) {
          auto result =
              webview::detail::json_parse(response.result, "result", 0);
          handler(webview::detail::json_parse(result, "value", 0));
        });
  };

  std::vector<chromium_view_ptr> views;
  std::string other_name;
  handler_t check_size = [&](const std::string &size) {
    // It takes some time until the page knows its size.
    if (size != "300,200") {
      evaluate(views[1],
               "[outerWidth * devicePixelRatio, "
               "outerHeight * devicePixelRatio].join()",
               check_size);
      return;
    }
    // Views may be used by the application after they were closed.
    views[1]->set_closed_handler([&] {
      REQUIRE(views[1]->is_closed());
      ASSERT_WEBVIEW_FAILED(views[1]->navigate("about:blank").error().code());
      ASSERT_WEBVIEW_FAILED(views[1]->set_visible(true).error().code());
      w.terminate();
    });
    views[1]->close();
  };
  auto on_loaded = [&] {
    evaluate(views[0], "localStorage.name = 'first'", [&](const std::string &) {
      evaluate(views[1], "'' + localStorage.name", [&](const std::string &r) {
        other_name = r;
        check_size("");
      });
    });
  };
  int loaded_count{};
  for (const auto *profile : {"first", "second"}) {
    webview::detail::chromium_view_options view_options;
    view_options.profile = profile;
    view_options.url = "file://" + directory + "/test.html";
    auto created =
        w.create_view(view_options, [&](const chromium_view_ptr &view) {
          REQUIRE(view != nullptr);
          views.push_back(view);
          view->set_bounds(10, 20, 300, 200);
          view->set_cutouts({{{0, 0, 50, 50}, 8, 0}});
          view->set_event_handler(
              [&](const std::string &method, const std::string & /*params*/) {
                if (method == "Page.loadEventFired" && ++loaded_count == 2) {
                  on_loaded();
                }
              });
        });
    REQUIRE(created.ok());
  }
  w.run();
  REQUIRE(other_name == "undefined");
}

static void test_windows(const std::string &directory) {
  setenv("WEBVIEW_CHROMIUM_USER_DATA_DIR", (directory + "/data").c_str(), 1);
  // Data URLs can't be used because their pages have nothing in common.
  std::ofstream{directory + "/main.html"} << "<script>\n\
    const channel = new BroadcastChannel('test');\n\
    channel.onmessage = () => channel.postMessage('shared');\n\
    ready();\n\
  </script>";
  std::ofstream{directory + "/other.html"} << "<script>\n\
    const channel = new BroadcastChannel('test');\n\
    channel.onmessage = event => {\n\
      __webview__.postMessage([event.data, first, typeof ready,\n\
        Math.round(innerWidth * devicePixelRatio)].join());\n\
    };\n\
    setInterval(() => channel.postMessage(''), 50);\n\
  </script>";

  webview::detail::chromium_options options;
  options.frameless = true;
  webview::webview w(false, nullptr, options);
  std::shared_ptr<webview::detail::chromium_window> window;
  chromium_view_ptr view;
  bool is_done{};
  int close_count{};
  // There is one container for the page and one for each view. The server may
  // not have processed the requests of the other connection yet.
  auto has_view = [&] {
    webview::detail::chromium::x11_connection x11;
    REQUIRE(x11.open());
    for (int i = 0; i < 500; ++i) {
      auto tree = x11.make_reply(xcb_query_tree_reply(
          x11.get(), xcb_query_tree(x11.get(), window->x11_window()), nullptr));
      if (tree && xcb_query_tree_children_length(tree.get()) == 2) {
        return true;
      }
      g_usleep(10000);
    }
    return false;
  };
  w.bind("ready", [&](const std::string & /*req*/) -> std::string {
    webview::detail::chromium_window_options window_options;
    window_options.url = "file://" + directory + "/other.html";
    window_options.scripts = {"window.first = 'first'"};
    auto created = w.create_window(
        window_options,
        [&](const std::shared_ptr<webview::detail::chromium_window> &result) {
          REQUIRE(result != nullptr);
          window = result;
          window->set_size(500, 300);
          window->show();
          window->set_message_handler([&](const std::string &message) {
            if (message != "shared,first,undefined,500" || is_done) {
              return;
            }
            is_done = true;
            w.create_view({}, [&](const chromium_view_ptr &created_view) {
              REQUIRE(created_view != nullptr);
              view = created_view;
              view->set_bounds(10, 20, 100, 50);
              REQUIRE(window->adopt_view(*view).ok());
              REQUIRE(has_view());
              window->close();
            });
          });
          window->set_closed_handler([&] {
            ++close_count;
            REQUIRE(window->is_closed());
            ASSERT_WEBVIEW_FAILED(window->show().error().code());
            // The view is still usable.
            REQUIRE(view->set_visible(true).ok());
            w.terminate();
          });
        });
    REQUIRE(created.ok());
    return "";
  });
  w.navigate("file://" + directory + "/main.html");
  w.run();
  REQUIRE(close_count == 1);
}

TEST_CASE("Other windows share data and can show views") {
  std::string directory{"/tmp/webview_test_XXXXXX"};
  REQUIRE(mkdtemp(&directory[0]) != nullptr);
  test_windows(directory);
  REQUIRE(std::system(("rm -r " + directory).c_str()) == 0);
}

TEST_CASE("Views have their own size and storage") {
  std::string directory{"/tmp/webview_test_XXXXXX"};
  REQUIRE(mkdtemp(&directory[0]) != nullptr);
  test_views(directory);
  REQUIRE(std::system(("rm -r " + directory).c_str()) == 0);
}
#endif
