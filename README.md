# WinkUp

**Look up for Windows & Linux**

轻量级跨平台全局划词翻译、离线查词与多引擎截图 OCR 工具：
- **Windows 版**：原生 C++20 + WebView2 + SQLite FTS5，深度兼容 OneNote / Word / PDF / Electron / 终端，极致低内存。
- **Linux 版**：原生 C++20 + GTK3 + WebKitGTK + SQLite FTS5 + libcurl，支持 X11（全局钩子与 PRIMARY 零污染取词）与 Wayland（`wl-paste` / `grim+slurp` / 快捷键 CLI 触发），提供 `.deb` 与通用 `.tar.gz` 安装包。

- **官方网站 / 双端直连下载**：https://winkup.funcdle.win
- **Windows 安装包（Cloudflare 国内直连）**：https://update.winkup.funcdle.win/WinkUp_Setup.exe
- **Linux `.deb` 安装包（Debian/Ubuntu）**：https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.deb
- **Linux `.tar.gz` 通用便携包**：https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.tar.gz
- **GitHub Releases 镜像**：https://github.com/HD-819/WinkUp/releases/latest
- **当前版本**：`v1.5.0`

## 核心功能（v1.5.0）
- **全场景取词兼容引擎（深度修复 OneNote / Office / PDF / Electron / 终端）**：
  - 彻底移除对系统默认 `IDC_IBEAM` 光标句柄的僵硬强依赖，兼容 OneNote（Desktop / UWP）、Word、Acrobat/Foxit/WPS 等自定义光标应用。
  - 长按触发采用「静默 UIA 优先 + 智能松手提交」策略，绝不在鼠标左键按下状态向 Office/OneNote 注入 `Ctrl+C`，避免触发 `Ctrl+Drag` 或未提交选区失效。
  - 剪贴板回退升级为带互斥锁、合法窗口所有权、280ms 自适应轮询（过滤 `EmptyClipboard` 瞬时竞态）与 12 MB 上限无损备份恢复；`Alt` 单击抑制 Office Ribbon 抢焦点，`Ctrl+D` / OCR 热键干净吞键；终端内自动切换 `Ctrl+Shift+C` 防止误发 `SIGINT`。
  - 多层 UIA（`IUIAutomation6` 超时保护 + 祖先节点遍历 + `TextPattern2`/`TextChildPattern` + 边界框校验）与 UIPI 提权窗口检测。
- **全量低内存架构（60%+ 常驻内存优化）**：
  - **Windows**：Popup 与 Console 共享单一 `ICoreWebView2Environment` + 精简 Chromium 启动参数 + `MemoryUsageTargetLevel::LOW` + 隐藏自动 `TrySuspend()` 与工作集回收；SQLite 词典取消 256 MB `mmap`，采用 `512 KB` 页缓存与空闲自动释放；截图蒙层复用离屏缓冲消除逐帧大位图分配。
  - **Linux**：共享 `WebKitWebContext` + `DOCUMENT_VIEWER` 极简缓存模型 + 关闭控制台即销毁 WebView 进程 + 空闲 `malloc_trim(0)` 与 SQLite 释放。
  - **前端 UI**：移除全文档常驻 `MutationObserver` + `TreeWalker`，改为标签页懒渲染、生词本分页、历史增量追加、下载进度原地更新，并彻底修复 TTS `Audio` 泄漏与 GPU `will-change` 常驻层。
- **多引擎截图 OCR 识别**：支持快捷键（`Alt+S` / `Ctrl+Shift+S` / `F2`）或左右键和弦触发全屏框选；Windows 支持 **WinRT（离线）** / **RapidOCR PP-OCRv4（离线）** / **OCR.space** / **AI Vision**；Linux 支持 **Tesseract（离线）** / **RapidOCR（离线）** / **OCR.space** / **AI Vision**。
- **多语种离线词典与双向翻译**：内置 77 万词 ECDICT、CC-CEDICT 汉英、Webster 及日、韩、德、法、西、意等 11 套离线词库一键下载与本地导入；集成国内直连、Google、有道、DeepSeek、通义千问、智谱、硅基流动、OpenAI、DeepL。
- **专注模式、生词本文件夹与自动更新**：自动识别已安装应用（Windows 注册表/进程、Linux `.desktop`/进程）一键加入黑名单；生词本支持自定义文件夹、备注检索与 CSV / Anki 导出；内置 SHA-256 校验自动更新。

## Linux 安装与使用指南

### Debian / Ubuntu（`.deb`）
```bash
sudo apt install ./WinkUp_Linux_x86_64.deb
# 可选：安装本地离线 Tesseract 中英 OCR 引擎与 Wayland 剪贴板/截图工具
sudo apt install tesseract-ocr tesseract-ocr-chi-sim tesseract-ocr-eng wl-clipboard grim slurp
```

### 其他发行版（Arch / Fedora / openSUSE 等 `.tar.gz`）
```bash
tar -xzf WinkUp_Linux_x86_64.tar.gz
cd WinkUp_Linux_x86_64
./install.sh
```

### Wayland 全局快捷键配置
在 Wayland（GNOME / KDE / Hyprland / Sway）下，协议限制应用监听全局输入；你可以在系统快捷键设置中绑定以下命令实现即时呼出：
- `winkup --lookup`：翻译当前选中文本（优先读取 PRIMARY 选区，零污染剪贴板）
- `winkup --ocr`：启动区域截图 OCR 翻译
- `winkup --console`：打开/唤起 WinkUp 控制台

## 从源码构建

### Windows x64（MSVC / C++20）
需要 Visual Studio 2022+（含 C++ 桌面开发工作负载）：
```bat
build.bat
installer\build_installer.bat
```

### Linux x64（GCC/Clang + CMake + GTK3 + WebKitGTK）
```bash
sudo apt install build-essential cmake pkg-config \
  libgtk-3-dev libwebkit2gtk-4.1-dev libcurl4-openssl-dev \
  libx11-dev libxtst-dev libayatana-appindicator3-dev

chmod +x linux/build_linux.sh
./linux/build_linux.sh
```
构建完成后会在 `dist/` 生成 `WinkUp_Linux_x86_64.deb` 与 `WinkUp_Linux_x86_64.tar.gz`，并自动运行 `ctest` 单元测试。

## 目录结构
- `src/` — Windows C++20 核心源码（全局钩子、多层 UIA 与剪贴板取词、多引擎截图 OCR、SQLite 存储、词典与翻译管理、WebView2 宿主、自动更新）
- `linux/` — Linux C++20 原生源码（GTK3 + WebKitGTK、X11/Wayland 取词与输入监听、Tesseract/RapidOCR/云端 OCR、CMake、单元测试与 `.deb`/`.tar.gz` 打包脚本）
- `ui/` — Windows 与 Linux 共用的划词弹窗与控制台前端界面
- `installer/` — Windows 单文件安装器源码与打包脚本
- `website/` — 官方介绍页源码与 Cloudflare Workers 配置（`https://winkup.funcdle.win`）
- `update_worker/` — Cloudflare Workers 更新与安装包直连分发服务（`https://update.winkup.funcdle.win`）
- `third_party/` — SQLite3、nlohmann/json 与 WebView2 静态库依赖

## License

[MIT](LICENSE)
