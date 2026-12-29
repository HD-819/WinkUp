# WinkUp

轻量级 Windows 全局划词翻译、离线查词与截图 OCR 工具（原生 C++20 + WebView2 + SQLite FTS5，单文件安装包 1.43 MB，托盘常驻约 30 MB 内存）。

- **官方网站 / 下载**：https://winkup.funcdle.win
- **安装包下载（GitHub Release）**：https://github.com/HD-819/WinkUp/releases/latest

## 核心功能（v1.1.0）
- **低内存原生架构**：C++20 实现，关闭控制台即释放 WebView 界面内存；查询历史默认加载前 20 条，向下滚动动态懒加载且不影响全量检索。
- **本地离线截图 OCR 识别**：支持快捷键（`Alt+S` / `Ctrl+Shift+S` / `F2`）或左右鼠标键同时按下触发，全屏变暗框选后调用本地轻量 OCR 模型识别文本并自动走翻译流程（零云端上传）；作为可选拓展包收录在下载中心「可选功能」分区。
- **多语种离线词典 + 全球多源翻译**：下载中心分为「可选功能」与「离线词典」两类并支持目录跳转；内置 77 万词 ECDICT、Webster 及中日韩德法西意 8 语种离线词库一键下载与本地导入，支持词形还原、PDF 断行与扫描空格修复，以及国内直连、Google、DeepSeek、通义千问、智谱、OpenAI、DeepL。
- **隐私模式与高效输入翻译**：输入翻译窗口支持 `Enter` 翻译 / `Ctrl+Enter` 换行并可一键切换；内置「无痕模式」与「隐私模式」（本地未命中时先询问用户确认，点击后才联网发送文本）。
- **弹窗深度个性化与实时预览**：支持自定义弹窗各区域配色、字体、字号、排版、尺寸、透明度与展示模块，右侧提供实时预览窗口。
- **5 路发音容灾与生词本**：支持有道美音/英音、百度语音、Google TTS 与系统离线语音热切换，支持生词本 CSV / Anki 导出。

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
