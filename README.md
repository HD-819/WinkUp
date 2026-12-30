# WinkUp

**Look up for Windows & macOS**

轻量级跨平台全局划词翻译、离线查词与多引擎截图 OCR 工具（Windows 原生 C++20 + WebView2 + SQLite FTS5；macOS 原生 Swift + AppKit + WKWebView + Apple Vision 离线 OCR，Universal 通用版支持 Apple Silicon 与 Intel）。

- **官方网站 / 双端直连下载**：https://winkup.funcdle.win
- **Windows 安装包（Cloudflare 国内直连）**：https://update.winkup.funcdle.win/WinkUp_Setup.exe
- **macOS 通用安装包（Cloudflare 国内直连）**：https://update.winkup.funcdle.win/WinkUp_macOS.dmg
- **GitHub Releases 镜像**：https://github.com/HD-819/WinkUp/releases/latest
- **当前版本**：`v1.4.3`

## 核心功能（v1.4.3）
- **极客模式（界面极简 · 完整释义 · 更低占用）**：一键切换（控制台首页底栏或系统托盘右键），完整保留全部词典释义、英英解释、词形变化与双语例句，仅去除底部工具栏/发音下拉/固定按钮/装饰标签等冗余控件，并关闭 DWM 毛玻璃合成与展开动画，兼顾无损翻译内容与更低 GPU/内存占用。
- **多模划词与零干扰取词**：支持长按左键、`Ctrl + 左键` 点词即译、快捷键（`Alt` / `Shift` / `Ctrl+D`）与中键触发；长按与点词自动识别文本光标与控件类型，在剪映等视频剪辑、设计软件或游戏的时间轴/画布/滑块等非文本区域静默零干扰，不误触 `Ctrl+C` 等快捷键；取词全程自动执行全格式剪贴板无损备份与恢复（完整保留原文字、截图图片、复制文件、富文本及空剪贴板状态，避免污染 `Win+V` 历史）。
- **低内存原生架构与极速响应**：C++20 原生实现，SQLite 内存映射（mmap）常驻连接池 + WinHTTP HTTP/2 长连接预热，关闭控制台即释放界面内存；查询历史默认懒加载前 20 条，滚动动态分页且不影响全量检索，自动过滤无意义标点与符号；内置自愈钩子守护机制，系统休眠唤醒后自动恢复。
- **多引擎截图 OCR 识别**：支持快捷键（`Alt+S` / `Ctrl+Shift+S` / `F2`）或左右键同时按下触发全屏框选，提供 **RapidOCR PP-OCRv4（离线）**、**Windows WinRT（离线）**、**OCR.space（云端）** 与 **AI Vision** 多引擎自由切换，按需安装拓展包。
- **多语种离线词典与双向翻译**：下载中心分为「可选功能」与按语种分类的「离线词典」两大分区并支持目录跳转；内置 77 万词 ECDICT、CC-CEDICT 汉英（中译英）、Webster 及日、韩、德、法、西、意等离线词库一键下载，离线命中支持一键在线补充查询；支持词形还原与扫描 PDF 断词/隐形字符修复，集成国内直连、Google、DeepSeek、通义千问、智谱、OpenAI、DeepL。
- **专注模式、双语界面与便捷设置**：专注模式自动读取已安装应用列表与图标一键勾选（支持手动添加进程名）；支持中/英文界面实时切换；触发方式采用分页收纳，修改任意设置后右下角浮现「保存并应用」栏。
- **隐私模式与高效输入翻译**：输入翻译窗口支持 `Enter` 翻译 / `Ctrl+Enter` 换行一键切换并实时联动提示词；内置「无痕模式」与「隐私模式」（本地未命中时绝不自动外发文本，需手动点击「请求在线查询」后才联网）。
- **弹窗深度个性化与实时预览**：支持自定义颜色、透明度、中英文字体、排版密度、弹窗宽高与圆角以及 8 项内容模块显隐，右侧提供实时预览窗口。
- **9 组自然语音下拉选择、文件夹生词本与自动更新**：弹窗内置 2 列紧凑下拉直选 9 组自然 TTS 语音（自动按语种路由、关窗立即停播）；生词本支持自定义文件夹分类管理、弹窗/行内备注编辑与检索、删除二次确认及 CSV / Anki 含备注导出；内置静默与手动一键检查更新（SHA-256 校验）。

## 最近更新（v1.4.3）
- 修复 `Ctrl + 左键` 单击取词因双击时间窗叠加导致误触三击（整句/整段选中）的问题，默认精准自动框选单个单词（并针对 Word 等软件补充 UIA 词级回退），同时在「触发与偏好设置 → Ctrl + 左键」中新增「自动框选单词 / 自动选取整句」自由切换选项。
- 全面升级双端下载通道：Windows 安装包与 macOS Universal DMG 均已托管至 Cloudflare 直连分发，中国大陆免梯子高速下载。
- 修复极客模式及关闭控制台仅托盘常驻时截图 OCR 无法弹出或无法框选的问题，全面加固 OCR 与弹窗生命周期健壮性：
  - 弹出前立即唤醒 WebView2 渲染器并消除无动画模式下的隐藏竞态（避免控制台关闭后 WebView2 被系统休眠挂起）。
  - 截图蒙层新增 `AttachThreadInput` 前台置顶与自愈状态检测，关闭控制台后快捷键与左右键和弦触发依旧可靠。
  - 修复左右键和弦触发后鼠标状态残留导致蒙层点击被吞的问题，并防止异步 OCR 结果在窗口状态切换时被静默丢弃。
- 优化 **极客模式（Geek Mode）**：完整保留所有翻译释义、词典详述、词形变化与双语例句（释义零缩水），仅精简非必要交互控件与装饰元素，并关闭毛玻璃与展开动画以降低 GPU 与内存占用。
- 修复在剪映等非文本界面长按或拖拽鼠标误触发 `Ctrl+C` 等快捷键干扰的问题，并升级全格式剪贴板无损备份与恢复。

## 从源码构建（Windows x64 / MSVC）

需要 Visual Studio（含 C++ 桌面开发工作负载，支持 C++20）：

```bat
:: 编译主程序 WinkUp.exe
build.bat

:: 打包单文件安装器 dist\WinkUp_Setup.exe
installer\build_installer.bat
```

## 目录结构
- `src/` — WinkUp C++20 核心源码（全局钩子、取词、多引擎截图 OCR、SQLite 存储、词典与翻译管理、WebView2 宿主、自动更新）
- `ui/` — 划词弹窗与控制台前端界面
- `installer/` — 单文件安装器源码与打包脚本
- `assets/` — 应用图标资源
- `third_party/` — SQLite3、nlohmann/json 与 WebView2 静态库依赖
- `macos/` — macOS 原生 Swift 源码（AppKit / WKWebView / Apple Vision 离线 OCR / SQLite3）
- `website/` — 官方介绍页静态源码（部署于 `https://winkup.funcdle.win`）

## License

[MIT](LICENSE)
