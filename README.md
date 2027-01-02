# WinkUp

**Look up for Windows & Linux**

轻量级跨平台全局划词翻译、离线查词与多引擎截图 OCR 工具：
- **Windows**：原生 C++20 + WebView2 + SQLite FTS5
- **Linux**：原生 C++20 + GTK3 + WebKitGTK + SQLite FTS5 + libcurl（支持 X11 与 Wayland）

- **官方网站**：https://winkup.funcdle.win
- **Windows 安装包（Cloudflare 直连）**：https://update.winkup.funcdle.win/WinkUp_Setup.exe
- **Linux `.deb`（Debian / Ubuntu）**：https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.deb
- **Linux `.tar.gz`（通用便携包）**：https://update.winkup.funcdle.win/WinkUp_Linux_x86_64.tar.gz
- **GitHub Releases**：https://github.com/HD-819/WinkUp/releases/latest
- **当前版本**：`v1.5.0`

## 核心特性
- **多模全局取词**：支持划词停顿、`Ctrl + 左键` 点词即译、快捷键（`Alt` / `Shift` / `Ctrl+D`）与鼠标中键触发；自动兼容各类文档、笔记、浏览器、PDF、Electron 与终端应用，取词全程无损备份并恢复剪贴板（Linux X11 优先读取 `PRIMARY` 选区零污染剪贴板）。
- **低内存原生架构与极客模式**：C++20 原生实现、共享单 WebView 实例、轻量 SQLite 缓存与前端懒渲染；支持一键切换「极客模式」，保留完整释义并关闭毛玻璃与动画以进一步降低资源占用。
- **多引擎截图 OCR**：支持快捷键（`Alt+S` / `Ctrl+Shift+S` / `F2`）或左右键和弦框选识别；Windows 内置 WinRT（离线）/ RapidOCR PP-OCRv4（离线）/ OCR.space / AI Vision，Linux 支持 Tesseract（离线）/ RapidOCR / OCR.space / AI Vision。
- **多语种离线词典与多源在线翻译**：内置 77 万词 ECDICT、CC-CEDICT 汉英、Webster 及日、韩、德、法、西、意等 11 套离线词库一键下载，支持导入本地 `.csv` / `.json` / `.sqlite` / `.db`；集成国内直连、Google、有道、DeepSeek、通义千问、智谱、硅基流动、OpenAI、DeepL。
- **生词本、专注模式与个性化**：支持自定义文件夹分类、备注检索与 CSV / Anki 导出；专注模式一键屏蔽指定应用；支持弹窗颜色、字体、圆角、透明度与模块显隐实时预览；内置 9 组自然 TTS 发音与自动检查更新。

## Linux 安装与使用

### Debian / Ubuntu（`.deb`）
```bash
sudo apt install ./WinkUp_Linux_x86_64.deb
# 可选：安装本地离线 Tesseract 中英 OCR 及 Wayland 辅助工具
sudo apt install tesseract-ocr tesseract-ocr-chi-sim tesseract-ocr-eng wl-clipboard grim slurp
```

### 其他发行版（`.tar.gz`）
```bash
tar -xzf WinkUp_Linux_x86_64.tar.gz
cd WinkUp_Linux_x86_64
./install.sh
```

### Wayland 快捷键
在 Wayland（GNOME / KDE / Hyprland / Sway）下，可在系统快捷键中绑定以下 CLI 命令：
- `winkup --lookup`：翻译当前选中文本
- `winkup --ocr`：启动区域截图 OCR 翻译
- `winkup --console`：打开控制台

## 从源码构建

### Windows x64（MSVC / C++20）
需要 Visual Studio 2022+（含 C++ 桌面开发工作负载）：
```bat
build.bat
installer\build_installer.bat
```

### Linux x64（CMake + GTK3 + WebKitGTK）
```bash
sudo apt install build-essential cmake pkg-config \
  libgtk-3-dev libwebkit2gtk-4.1-dev libcurl4-openssl-dev \
  libx11-dev libxtst-dev libayatana-appindicator3-dev

chmod +x linux/build_linux.sh
./linux/build_linux.sh
```

## 目录结构
- `src/` — Windows C++20 核心源码
- `linux/` — Linux C++20 原生源码、单元测试与打包脚本
- `ui/` — Windows 与 Linux 共用的弹窗与控制台界面
- `installer/` — Windows 单文件安装器源码与打包脚本
- `website/` — 官方介绍页（https://winkup.funcdle.win）
- `update_worker/` — Cloudflare 更新与直连分发配置
- `third_party/` — SQLite3、nlohmann/json 与 WebView2 依赖

## License

[MIT](LICENSE)
