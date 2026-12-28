// Shows what the Chromium backend can do in addition to the webview API:
//
//  * A window without a system title bar. The page draws its own.
//  * Browser views inside of the window, each with its own cookies.
//  * Parts of the page on top of a browser view.
//  * Controlling the page in a browser view.
//
// Usage:
//   webview_example_chromium [URL]   Show the URL in the browser view.
//   webview_example_chromium --list  List the browsers that were found.

#include "webview/webview.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

constexpr const auto html = R"html(<!doctype html>
<html><head><meta charset="utf-8"><title>Chromium Example</title><style>
* { box-sizing: border-box; }
body { margin: 0; height: 100vh; display: grid; font: 14px system-ui, sans-serif;
  grid: 38px 1fr / minmax(200px, 1fr) minmax(320px, 1.4fr); color: #223;
  border: 1px solid #b9bdc7; background: #f6f5f2; overflow: hidden; }
header { grid-column: 1 / 3; display: flex; align-items: center; gap: 4px;
  padding-left: 14px; background: #e6e8ee; -webkit-app-region: drag; app-region: drag; user-select: none; }
header b { flex: 1; }
header button { -webkit-app-region: no-drag; app-region: no-drag; height: 100%; width: 44px; border-radius: 0; }
button { border: 0; background: none; border-radius: 6px; font: inherit;
  padding: 5px 10px; }
button:hover { background: #cfd4df; }
#close:hover { background: #d33; color: #fff; }
main { padding: 16px; overflow: auto; }
main button { background: #dfe3ec; margin: 0 4px 6px 0; }
textarea { width: 100%; height: 90px; font: inherit; }
pre { white-space: pre-wrap; background: #fff; padding: 8px; border-radius: 6px; }
aside { display: flex; flex-direction: column; border-left: 1px solid #ccd;
  position: relative; min-width: 0; }
nav { display: flex; gap: 2px; padding: 5px; align-items: center; }
nav input { flex: 1; min-width: 0; font: inherit; padding: 4px 8px; border-radius: 6px;
  border: 1px solid #ccd; }
.tab.active { background: #fff; }
#area { flex: 1; background: #fff; }
#menu { position: absolute; right: 8px; top: 80px; width: 200px; padding: 10px;
  background: #fff8dc; border: 1px solid #cb9; border-radius: 12px; }
</style></head><body>
<header><b id="title">Chromium Example</b>
  <button id="minimize">&#x2013;</button><button id="maximize">&#x25a1;</button>
  <button id="close">&#x2715;</button></header>
<main>
  <p>Drag the title bar or the window's borders. Double-click to maximize.</p>
  <button id="hide">Hide for 2 seconds</button>
  <button id="agent">Read and click the page</button>
  <textarea id="text" placeholder="Type here, then in the browser view"></textarea>
  <pre id="log"></pre>
</main>
<aside>
  <nav><button class="tab active" data-tab="a">Session A</button>
    <button class="tab" data-tab="b">Session B</button></nav>
  <nav><button id="back">&#x2190;</button><button id="forward">&#x2192;</button>
    <button id="reload">&#x21bb;</button><input id="address">
    <button id="more">&#x22ee;</button></nav>
  <div id="area"></div>
  <div id="menu" hidden>This menu belongs to the main page.</div>
</aside>
<script>
const $ = id => document.getElementById(id);
const area = $('area'), menu = $('menu');
let tab = 'a';
// Coordinates have to be sent as device pixels.
const px = n => Math.round(n * devicePixelRatio);
function layout() {
  const r = area.getBoundingClientRect(), m = menu.getBoundingClientRect();
  const cutout = menu.hidden ? [] :
    [px(m.left - r.left), px(m.top - r.top), px(m.width), px(m.height), px(12)];
  setLayout(tab, px(r.left), px(r.top), px(r.width), px(r.height), ...cutout);
}
new ResizeObserver(layout).observe(area);
addEventListener('resize', layout);
for (const name of ['minimize', 'maximize', 'close', 'hide'])
  $(name).onclick = () => windowCommand(name);
for (const name of ['back', 'forward', 'reload'])
  $(name).onclick = () => browserCommand(tab, name);
$('address').onkeydown = e => {
  if (e.key === 'Enter') browserCommand(tab, 'navigate', e.target.value);
};
$('more').onclick = () => { menu.hidden = !menu.hidden; layout(); };
document.addEventListener('mousedown', e => {
  if (!menu.hidden && !menu.contains(e.target) && e.target !== $('more')) {
    menu.hidden = true; layout();
  }
});
for (const button of document.querySelectorAll('.tab')) button.onclick = () => {
  document.querySelector('.tab.active').classList.remove('active');
  button.classList.add('active');
  tab = button.dataset.tab; layout();
};
$('agent').onclick = async () => log(await readPage(tab));
const log = text => $('log').textContent = text + '\n' + $('log').textContent;
const onAddress = (name, url) => { if (name === tab) $('address').value = url; };
const onWindowState = maximized =>
  $('maximize').textContent = maximized ? '\u2750' : '\u25a1';
</script></body></html>)html";

using webview::detail::json_escape;
using webview::detail::json_parse;

struct app {
  explicit app(const std::string &url) : w{true, nullptr, get_options()} {
    if (!w.has_x11()) {
      std::cerr << "This example requires X11 or XWayland\n";
    }
    std::cout << "Using " << w.browser().executable << " ("
              << w.browser_version() << ")\n";
    w.set_title("Chromium Example");
    w.set_size(1100, 700, WEBVIEW_HINT_NONE);
    w.set_window_state_handler([this] {
      w.eval("onWindowState(" + std::to_string(int{w.is_maximized()}) + ")");
    });

    w.bind("windowCommand", [this](const std::string &req) -> std::string {
      auto command = json_parse(req, "", 0);
      if (command == "minimize") {
        w.minimize();
      } else if (command == "maximize") {
        w.set_maximized(!w.is_maximized());
      } else if (command == "close") {
        w.close();
      } else if (command == "hide") {
        w.hide();
        g_timeout_add(2000, show_window, this);
      }
      return "";
    });

    w.bind("setLayout", [this](const std::string &req) -> std::string {
      set_layout(req);
      return "";
    });

    w.bind("browserCommand", [this](const std::string &req) -> std::string {
      auto view = views[json_parse(req, "", 0)];
      auto command = json_parse(req, "", 1);
      if (!view) {
        return "";
      }
      if (command == "navigate") {
        auto address = json_parse(req, "", 2);
        auto has_scheme = address.find("://") != std::string::npos;
        view->navigate(has_scheme ? address : "https://" + address);
      } else if (command == "reload") {
        view->send_cdp_command("Page.reload");
      } else {
        view->send_cdp_command("Runtime.evaluate",
                               "{\"expression\":\"history." + command +
                                   "()\"}");
      }
      return "";
    });

    // Lets the page wait for the result.
    w.bind(
        "readPage",
        [this](const std::string &id, const std::string &req, void * /*arg*/) {
          auto view = views[json_parse(req, "", 0)];
          if (!view) {
            w.resolve(id, 0, "\"No view\"");
            return;
          }
          const std::string script =
              "(() => { const b = document.querySelector('button, a');"
              "if (b) b.click(); return document.title + ' | ' + "
              "(b ? b.textContent.trim() : 'nothing to click'); })()";
          view->send_cdp_command(
              "Runtime.evaluate",
              "{\"expression\":" + json_escape(script) + "}",
              [this, id](const webview::detail::chromium::cdp_response &r) {
                auto text =
                    json_parse(json_parse(r.result, "result", 0), "value", 0);
                w.resolve(id, 0, json_escape(text));
              });
        },
        nullptr);

    w.set_html(html);
    create_view("a", url);
    create_view("b", url);
  }

  static webview::detail::chromium_options get_options() {
    webview::detail::chromium_options options;
    options.frameless = true;
    return options;
  }

  static gboolean show_window(gpointer arg) {
    static_cast<app *>(arg)->w.show();
    return G_SOURCE_REMOVE;
  }

  void create_view(const std::string &name, const std::string &url) {
    webview::detail::chromium_view_options options;
    options.url = url;
    options.profile = "session-" + name;
    w.create_view(
        options,
        [this,
         name](const std::shared_ptr<webview::detail::chromium_view> &view) {
          if (!view) {
            std::cerr << "Unable to create view\n";
            return;
          }
          views[name] = view;
          view->set_event_handler([this, name](const std::string &method,
                                               const std::string &params) {
            if (method != "Page.frameNavigated") {
              return;
            }
            auto frame = json_parse(params, "frame", 0);
            if (json_parse(frame, "parentId", 0).empty()) {
              addresses[name] = json_parse(frame, "url", 0);
              show_address(name);
            }
          });
          if (!last_layout.empty()) {
            set_layout(last_layout);
          }
        });
  }

  void show_address(const std::string &name) {
    w.eval("onAddress(" + json_escape(name) + "," +
           json_escape(addresses[name]) + ")");
  }

  void set_layout(const std::string &req) {
    last_layout = req;
    show_address(json_parse(req, "", 0));
    auto number = [&](int i) {
      return std::atoi(json_parse(req, "", i).c_str());
    };
    for (const auto &item : views) {
      if (!item.second) {
        continue;
      }
      auto is_active = item.first == json_parse(req, "", 0);
      if (is_active) {
        std::vector<webview::detail::chromium::cutout> cutouts;
        if (!json_parse(req, "", 5).empty()) {
          cutouts.push_back(
              {{number(5), number(6), number(7), number(8)}, number(9), 0});
        }
        item.second->set_bounds(number(1), number(2), number(3), number(4));
        item.second->set_cutouts(cutouts);
      }
      item.second->set_visible(is_active);
    }
  }

  webview::webview w;
  std::map<std::string, std::shared_ptr<webview::detail::chromium_view>> views;
  std::map<std::string, std::string> addresses;
  std::string last_layout;
};

int main(int argc, char **argv) {
  const std::string argument = argc > 1 ? argv[1] : "https://example.com";
  if (argument == "--list") {
    for (const auto &browser : webview::detail::chromium::locate()) {
      std::cout << browser.executable << '\n';
    }
    return 0;
  }
  try {
    app{argument}.w.run();
  } catch (const webview::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 0;
}
