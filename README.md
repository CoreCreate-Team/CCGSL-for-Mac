# CCGSL for macOS

CCGSL 是面向 Apple 芯片 Mac 的游戏服务器管理工具。你可以创建 Minecraft 服务器、导入整合包，或部署受支持的 Steam 专用服务器，并在同一应用里管理控制台、定时任务和存档。

[Gitee 下载](https://gitee.com/shanghai-xinchuang-and-network/ccgsl-for-macos/releases) · [GitHub 下载](https://github.com/CoreCreate-Team/CCGSL-for-Mac/releases) · [问题反馈](https://github.com/CoreCreate-Team/CCGSL-for-Mac/issues)

## 安装与开服

当前构建面向 Apple 芯片（arm64），需要 macOS 26 或更新版本。

1. 安装包发布后，从发行页下载 DMG 或 ZIP。打开 DMG 或解压 ZIP，把 `CCGSL.app` 拖入「应用程序」。
2. 打开 CCGSL，选择「新建服务器」。可以按向导下载服务端、导入整合包，或接管已有的服务端目录。
3. 创建后，从「服务器管理」启动服务器。打开对应的服务器窗口查看日志、发送命令和编辑配置。

**额外运行环境**

- Minecraft Java 版使用与服务端版本匹配的 JDK。可在「Java 环境」中检测或安装。
- Steam 游戏通过 SteamCMD 安装服务端。SteamCMD 和仅提供 Intel 版的 macOS 服务端需要 Rosetta 2。
- Minecraft 基岩版和部分受支持的 Linux 专用服务器需要 Apple 的 `container`。安装后运行 `container system start`。在创建 Minecraft 服务器时选择「基岩版开服」。 [Apple container 安装指南](https://github.com/apple/container#initial-install)

## 主要功能

| 功能 | 可以做什么 |
| --- | --- |
| Minecraft 开服 | 按版本安装 Vanilla、Paper、Fabric、Forge、NeoForge 等服务端。支持整合包导入和现有服务端目录管理。 |
| 服务端管理 | 启动和停止服务器，使用控制台及 RCON，编辑配置，设置定时任务，查看资源用量和错误诊断。 |
| 模组与插件 | 从 Modrinth 或 CurseForge 搜索，选择版本和目标服务器后安装。CurseForge 需要配置 API Key。 |
| Steam 专服 | 安装 SteamCMD，下载并部署专用服务器。能否在 Mac 上启动取决于游戏提供的服务端及容器兼容性，以应用显示为准。 |
| 云存档 | 使用 CCGSL 通行证登录，按智能、全量或自定义模式上传，可设置定时备份，并恢复到新建或已有服务器。 |
| AI 服务器助手 | 使用 CCGSL 通行证接入官方 AI 服务，或在设置中配置自己的 OpenAI 兼容服务。助手可协助安装、配置和排查服务器问题，写入操作会请求确认。 |

## 数据与更新

默认数据目录是 `~/Library/Application Support/CCGSL`。其中 `CCGSL/` 保存启动器配置、服务器列表和日志，`Servers/` 保存由应用管理的服务端。导入的外部服务器数据留在原目录。迁移时请一并备份外部目录，并在目标 Mac 上重新核对 Java 和启动路径。

在「设置 → 反馈与关于」可以检查更新。默认从 Gitee Releases 检查和下载。发行版附带签名更新清单时，可点击「下载并更新」。安装前会验证下载内容、签名、公证状态和版本号。

要使用 GitHub，在同一页的「更新地址」填写 GitHub 的更新清单地址。清空地址可恢复默认来源。 [GitHub 更新清单](https://github.com/CoreCreate-Team/CCGSL-for-Mac/releases/latest/download/update.json)

## 源码开发

界面使用 SwiftUI，服务端管理逻辑使用 C++。本机构建需要 Xcode 和本地构建工具，运行 `./build.sh` 可生成 `build/CCGSL.app`。构建、测试和签名工具及环境配置由开发者在本机维护。

- `App/` 包含 SwiftUI 界面、云存档和应用内更新。
- `bridge/` 提供 Swift 调用 C++ 核心的接口。
- `core/` 和 `platform/mac/` 包含服务端管理逻辑及 macOS 平台实现。
- `Resources/` 包含应用随包分发的图标和技能库。

应用版本见 [`App/version.txt`](App/version.txt)，核心来源见 [`CORE_UPSTREAM.txt`](CORE_UPSTREAM.txt)。源码开发和问题反馈使用 GitHub，Gitee 自动同步源码。安装包在两端发布。 [Gitee 镜像](https://gitee.com/shanghai-xinchuang-and-network/ccgsl-for-macos)

## 许可证

本项目采用 GNU GPL v3。详见 [LICENSE](LICENSE)。
