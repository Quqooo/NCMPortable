# 第三方开源与组件声明 (Third-Party Notices)

本项目的发行产物 `NCMPortableManager.exe` 内嵌或使用了以下第三方组件，其版权与许可归各自原作者所有：

## 1. 7-Zip (`7z.exe` / `7z.dll`)

- **作者**：Igor Pavlov
- **版本与源码**：26.06 x64，[对应源码](https://github.com/ip7z/7zip/releases/download/26.06/7z2606-src.7z)，[原始许可文本](7zip-License.txt)
- **许可协议**：GNU LGPL v2.1 or later（部分代码为 BSD-3-Clause / BSD-2-Clause），另含 unRAR 专有使用条款（允许免费分发，但禁止将 unRAR 解码代码用于逆向实现 RAR 压缩算法）。
- **使用方式**：`NCMPortableManager.exe` 仅以独立外部进程方式调用未修改的 `7z.exe` / `7z.dll` 解包官方安装包，不与其进行静态或动态代码链接。每次安装前，管理器将组件与 License.txt 一并释放至 `<安装目录>\tools\7z\`。

## 2. MinGW-w64 & GCC Runtime Libraries (`libgcc` / `libstdc++`)

- **许可协议**：MinGW-w64 CRT 采用 ZPL 2.1 / Public Domain / MIT；GCC 运行时库采用 GPLv3 with GCC Runtime Library Exception 3.1。
- **说明**：依据 GCC Runtime Library Exception，使用未修改的 GCC/MinGW-w64 工具链静态编译的独立可执行文件不受 GPL 传染限制。

## 3. 在线按需获取的外部软件（不随本项目分发）

本项目源码与发行包**不包含、不内嵌、不二次分发**以下软件，仅在用户主动操作时由管理器从对应官方源直接下载：

- **网易云音乐 Windows 客户端 (3.x x64)**：版权归网易公司所有，直接从网易云官方 CDN 下载。
- **BetterNCM (`BetterNCMII.dll`)**：由 MicroBlock 开发维护（<https://github.com/std-microblock/chromatic>），按需从其官方 GitHub Release（或用户所选加速镜像）下载。
