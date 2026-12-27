# chromium-demo (Linux x64)

`examples/chromium.cc` 的编译结果,来自 `chromium-backend` 分支的提交 `79ff2b6`。
用已安装的 Chromium 系浏览器显示一个无边框窗口,右侧是内嵌的浏览器。

```bash
tar xzf chromium-demo-linux-x64.tar.gz && ./chromium-demo/chromium-demo https://www.bing.com
```

- `--list` 只列出找到的浏览器。
- 环境变量 `WEBVIEW_CHROMIUM_EXECUTABLE` 指定要用的浏览器(路径或命令名)。
- 需要 GLIBC 2.17 以上、`libglib-2.0.so.0`、`libxcb.so.1`,以及 X11 或 XWayland。
- 在 Deepin 20 的编译环境(GCC 8.3、GLIBC 2.28)里编译。
