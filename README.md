# NCMPortable

轻量、零依赖的 **网易云音乐 3.x (x64)** 便携版一键安装与多版本切换管理器，支持与本机正式版网易云双开共存，面向日常便携使用与插件多版本调试。

## 核心特性

- **单文件开箱即用**：只需下载单个 `NCMPortableManager.exe`（静态编译、零运行库依赖，内置启动器、隔离 Hook 与绿色 7-Zip 解包组件），双击即可完成安装，安装过程不写系统注册表。
- **多版本管理与秒级切换**：
  - 自动拉取网易云官方最新 3.x (x64) 版本，内置多个里程碑版本，并支持从 `winget-pkgs` 拉取全部 3.x 历史版本。
  - 支持手动粘贴官方 HTTPS `.exe` 链接或导入本地安装包（`.exe` / `.7z`）。
  - 各版本独立存放在 `versions\<版本号>\`，切换默认版本只需更新配置；也支持「临时启动选中」而不修改默认配置。
- **完整双开与数据隔离**：
  - `NCMPortableHook.dll` 通过 IAT Hook 隔离 `LocalAppData` / `RoamingAppData`、单实例互斥体/事件与窗口查重，可与系统已安装的正式版网易云（如 2.x 或 3.x）同时运行互不干扰。
  - 接管 BetterNCM「重启并重载插件」行为，确保重启后仍回到便携隔离环境。
  - **原生开机自启适配**：拦截网易云对 `HKCU\...\CurrentVersion\Run` 自启注册表项的读写，将键名隔离为 `NCMPortable` 并自动改写为通过 `NCMPortable.exe` 启动（保留原自启参数）；在网易云设置中直接开关「开机自动运行」即可以便携隔离模式生效，不与系统版冲突，切换版本后依然有效。
  - **自动更新拦截**：拦截网易云内置的版本检查请求（`/pc/upgrade/` 等）及官方更新安装程序拉起，避免误覆盖系统目录或破坏多版本目录结构（更新版本统一由 `NCMPortableManager.exe` 管理；如需放行可设环境变量 `NCM_PORTABLE_ALLOW_UPDATE=1`）。
- **无 `msimg32.dll` 主动注入 BetterNCM**：
  - 可选自动下载官方原版 BetterNCM 1.3.4 (x64) 至 `BetterNCM\BetterNCMII.dll`，由启动器与 Hook 在进程挂起阶段主动注入主进程与子进程，版本目录保持纯净原版文件，规避 `msimg32.dll` 文件名检测。
- **共享数据与插件**：多个网易云 3.x 版本共享同一份 `Data\`（登录态、缓存、设置）与 `BetterNCM\`（插件与配置），方便多版本对比调试。

## 快速开始

1. 前往 [Releases](../../releases) 下载最新的 `NCMPortableManager.exe`。
2. 双击运行 `NCMPortableManager.exe`：
   - 选择便携版根目录（默认 `D:\NCMPortable`）；
   - 在下拉列表选择网易云 3.x (x64) 版本（或点击「全部历史 (67+)」/ 导入本地安装包）；
   - 请先退出目标目录中的网易云，再按需勾选「自动安装 BetterNCM 1.3.4 (x64)」并点击 **「一键安装此版本」**。
3. 安装完成后，直接点击 **「启动当前版本」** 或运行目标目录下的 `NCMPortable.exe` 即可启动。

## 目录结构

```text
<安装目录>\
├── NCMPortable.exe            # 便携启动器
├── NCMPortableManager.exe     # 图形化安装与多版本管理器
├── NCMPortableHook.dll        # x64 路径/双开隔离与子进程注入 Hook
├── portable.json              # 当前激活版本、CDP 调试端口等配置
├── versions\
│   ├── 3.1.45.205680\         # 独立版本目录（纯净原版文件，无 msimg32.dll）
│   └── 3.1.44.205670\
├── Data\                      # 隔离的 Local / Roaming 数据（多版本共享）
├── BetterNCM\                 # BetterNCMII.dll 与插件数据（多版本共享）
└── tools\7z\                  # 内置释放的绿色 7-Zip（不写注册表）
```

## 命令行参数

### 启动器 `NCMPortable.exe`
- `NCMPortable.exe`：启动 `portable.json` 中配置的当前激活版本。新安装默认关闭 CDP，调试时将 `portable.json` 的 `cdpPort` 设为 1024–65535，设为 0 关闭，重启应用后生效。
- `NCMPortable.exe --version 3.1.44.205670`：不改默认配置，临时启动指定版本。
- `NCMPortable.exe --manage`：直接打开多版本管理器。

### 管理器 `NCMPortableManager.exe`
- 无参数：启动 Win32 现代扁平图形界面。
- `--install-local "<安装包路径>" --dir "<目标目录>" [--no-bncm] [--mirror ghproxy|github]`：命令行静默安装本地安装包。
- `--switch "<版本号>" --dir "<目标目录>"`：切换当前激活版本。
- `--list --dir "<目标目录>"`：列出已安装版本与当前激活版本。

## 从源码构建

需要 Windows x64 + [MSYS2 UCRT64](https://www.msys2.org/)（安装 `mingw-w64-ucrt-x86_64-gcc`）以及本机 7-Zip（`C:\Program Files\7-Zip\7z.exe` + `7z.dll`，首次构建下载并核验 7-Zip 26.06，离线可预置上级目录 `_downloads\7z2606\` 下的官方 7z.exe 与 7z.dll）：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -SkipDeploy
```

构建产物输出在 `bin\` 目录，包含：
- `bin\NCMPortableManager.exe`（单文件发行版，已内嵌启动器、Hook 与 7z）
- `bin\NCMPortable.exe`
- `bin\NCMPortableHook.dll`

## 关于安全软件误报

- 由于 `NCMPortable.exe` 与 `NCMPortableHook.dll` 使用了挂起启动注入和 IAT Hook 实现路径/双开隔离，且发行二进制不含商业代码签名证书，部分安全软件或 Windows SmartScreen 可能会触发误报。
- 所有发行包均由 GitHub Actions 从本仓库公开源码自动构建并附带 `SHA256SUMS.txt`；如遇拦截，请核对文件来源和哈希，或从源码自行构建。

## 免责声明

- 本工具仅用于便捷的便携化管理与插件多版本调试，不包含或分发任何网易云音乐官方安装包与 BetterNCM 二进制文件，所有第三方软件均由用户在本地按需从官方源获取。
- 请遵守网易云音乐用户协议与相关法律法规。

## AI 使用披露

本项目基于人工需求规划，由 Gemini Neon 负责编写源码与文档，并由 GPT 6.3 Astra 进行代码审查与测试。

## 许可协议

本项目采用 [MIT License](LICENSE) 开源（Copyright (c) 2026 Quqooo）。

第三方组件（如内嵌的 7-Zip）许可信息详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
