# WinkUp

轻量级 Windows 全局划词翻译与离线查词工具（原生 C++20 + WebView2 + SQLite FTS5，单文件安装包 1.39 MB，托盘常驻约 28 MB 内存）。

- **官方网站 / 下载**：https://winkup.funcdle.win
- **安装包下载（GitHub Release）**：https://github.com/HD-819/WinkUp/releases/latest

## 核心功能
- **低内存原生架构**：C++20 实现，关闭控制台即释放 WebView 界面内存，支持 Windows 10/11 高 DPI 与原生 Acrylic 毛玻璃动效。
- **三种触发方式**：选中后轻按快捷键（`Alt` / `Shift` / `Ctrl+D`）、划词末尾停顿 350ms、鼠标中键或悬停触发。
- **离线词典 + 多源长句翻译**：内置 77 万词 ECDICT 与 Webster 离线词库一键下载、支持 `.csv` / `.json` / `.sqlite` 本地导入；自动合并 PDF 断行，支持国内直连、Google、DeepSeek、通义千问、智谱、OpenAI 与 DeepL。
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
- `src/` — WinkUp C++20 核心源码（全局钩子、取词、SQLite 存储、词典与翻译管理、WebView2 宿主）
- `ui/` — 划词弹窗与控制台前端界面
- `installer/` — 单文件安装器源码与打包脚本
- `assets/` — 应用图标资源
- `third_party/` — SQLite3、nlohmann/json 与 WebView2 静态库依赖
- `website/` — 官方介绍页静态源码（部署于 `https://winkup.funcdle.win`）

## License

[MIT](LICENSE)
