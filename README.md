# WinkUp

**Look up for Windows**

轻量级 Windows 全局划词翻译、离线查词与截图 OCR 工具（原生 C++20 + WebView2 + SQLite FTS5，单文件安装包 1.44 MB，托盘常驻约 30 MB 内存）。

- **官方网站 / 下载**：https://winkup.funcdle.win
- **安装包下载（GitHub Release）**：https://github.com/HD-819/WinkUp/releases/latest

## 核心功能（v1.2.0）
- **低内存原生架构**：C++20 实现，关闭控制台即释放 WebView 界面内存；查询历史默认懒加载前 20 条，向下滚动动态分页且不影响全量检索，自动过滤无意义标点与符号记录。
- **本地离线截图 OCR 识别**：支持全局快捷键（`Alt+S` / `Ctrl+Shift+S` / `F2`）或左右鼠标键同时按下触发全屏暗幕框选；内置双三次放大、白边填充、暗黑自动反色与 `zh-Hans` 中英混排优先识别，作为可选拓展包按需安装（零云端上传）。
- **多语种离线词典与双向翻译**：下载中心分为「可选功能」与按语种分类的「离线词典」两大分区并支持目录跳转；内置 77 万词 ECDICT、CC-CEDICT 汉英（中译英）、Webster 及日、韩、德、法、西、意等离线词库一键下载，离线命中支持一键在线补充查询；全面打通中译英双向翻译，支持词形还原与扫描 PDF 隐形字符/断词修复，集成国内直连、Google、DeepSeek、通义千问、智谱、OpenAI、DeepL。
- **隐私模式与高效输入翻译**：输入翻译窗口支持 `Enter` 翻译 / `Ctrl+Enter` 换行一键切换并实时联动提示词；内置「无痕模式」与「隐私模式」（本地未命中时绝不自动外发文本，需手动点击「请求在线查询」后才联网）。
- **弹窗深度个性化与实时预览**：支持自定义颜色、透明度、中英文字体、排版密度、弹窗宽高与圆角以及 8 项内容模块显隐，右侧提供实时预览窗口。
- **9 组自然语音下拉选择与文件夹生词本**：弹窗内置 2 列紧凑下拉直选 9 组自然 TTS 语音（自动按语种路由、关窗立即停播）；生词本支持自定义文件夹分类管理、弹窗/行内备注编辑与检索、删除防误触二次确认，以及 CSV / Anki 含备注导出。

## 从源码构建（Windows x64 / MSVC）

需要 Visual Studio（含 C++ 桌面开发工作负载，支持 C++20）：

```bat
:: 编译主程序 WinkUp.exe
build.bat

:: 打包单文件安装器 dist\WinkUp_Setup.exe
installer\build_installer.bat
```

## 目录结构
- `src/` — WinkUp C++20 核心源码（全局钩子、取词、离线截图 OCR、SQLite 存储、词典与翻译管理、WebView2 宿主）
- `ui/` — 划词弹窗与控制台前端界面
- `installer/` — 单文件安装器源码与打包脚本
- `assets/` — 应用图标资源
- `third_party/` — SQLite3、nlohmann/json 与 WebView2 静态库依赖
- `website/` — 官方介绍页静态源码（部署于 `https://winkup.funcdle.win`）

## License

[MIT](LICENSE)
