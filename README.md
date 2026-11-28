# CCGSL for macOS

Minecraft 服务端启动器(macOS 原生版)。与 Windows 桌面端是**兄弟版本**:同一份
`core/` C++ 核心,界面用 SwiftUI 重写,功能按桌面端对齐。
不使用 CCGSL-for-Linux 的 Go/Vue 代码 —— 那是另一条独立路线。

- 平台:**arm64(Apple Silicon)**;Rosetta 2 仅在 SteamCMD 场景下需要
- 数据目录:`~/Library/Application Support/CCGSL`(布局与 Windows 端一致,可直接搬过来)
- 应用版本与核心版本分开:`App/version.txt` 是应用版本,`core/CCGSLVersionGenerated.h` 是核心版本

## 功能现状

| 页面 | 状态 |
|---|---|
| 主页 | 服务器概览、快捷入口、AI 输入行 |
| 服务器管理 | 卡片网格、启动/停止(含**强制关闭**)、删除(带确认)、打开服务器窗口 |
| 服务器窗口 | 概览(实时 CPU/内存/网络 + 走势)、控制台(ANSI 着色、发送方式自动/RCON/传统、↑↓ 历史、快捷指令卡)、配置文件(白名单后缀 + 预览上限)、计划任务、错误分析、设置(内存/JVM 参数/编码/Java/改名) |
| 新建服务器 | **三级引导**(类型 → 开服方式 → 表单):新手/老手/整合包(zip)/自定义脚本/**导入服务端文件夹**/**基岩版服务器**(BDS,Apple 原生容器里的 amd64);Forge/NeoForge/Fabric 安装器自动安装 |
| 下载中心 | 镜像源 / 核心分类筛选、核心卡片(图标+描述)、版本选择弹窗、已下载核心、下载队列 |
| 任务中心 | 下载队列(暂停/继续/取消)、下载记录(MD5) |
| 模组与插件 | **纯搜索浏览页**(对齐桌面端结构):Modrinth / CurseForge、**MCIM 镜像与中文翻译**、**只看服务端**过滤、分页;点「安装」弹**安装选项**(选服务器 + 版本 + 加载器) |
| Java 环境 | 本机 JDK 探测/登记/指定、**Adoptium 一键下载安装**(sha256 校验 + 解包 + 登记) |
| Steam 游戏 | SteamCMD 安装、部署服务端文件(自动强制 linux/windows 平台)、可执行文件格式判定 |
| 资源监控 | 全部服务器 10 分钟多色折线(CPU/内存/网络)+ 图例开关 + 每台实时卡片 |
| 设置 | 外观/语言(写 `Software.language`,与 Windows 同键)、下载(镜像源/线程数/同名策略)、AI、更新清单、反馈 |
| AI 开服 | OpenAI 兼容远程 API + **43 个工具**(与桌面端同名)+ 写操作审批 + MC 内容搜索 + 技能库 |

服务端支持:Paper / Purpur / Folia / Spigot / Velocity / Waterfall / Fabric /
**Forge / NeoForge**(镜像预装包解包 + 官方安装器两条路径)/ 整合包导入后的服务端。

## 构建与发行

本机开发需要 Xcode 和本地 `build.sh`。运行脚本可生成 `build/CCGSL.app`。
项目的本地构建、验证和签名配置由开发者维护。

已发布的 DMG、ZIP 和签名更新清单见 [GitHub Releases](https://github.com/CoreCreate-Team/CCGSL-for-Mac/releases)。
打开 DMG 后，将 `CCGSL.app` 拖入「应用程序」。

## 应用内自动更新(下载 → 校验 → 替换 → 重启)

「设置 → 反馈与关于 → 更新」里点【下载并更新】,应用会把新版本下下来、验完、替换自己并重启;
失败会自动回滚到替换前的版本。与 Windows 端同一件事,执行方式按 macOS 的形状来。

### 密钥与信任链(方案 A = Sparkle 的密钥体系)

发布方用 [Sparkle](https://github.com/sparkle-project/Sparkle) 的 `generate_keys` 生成一对
**Ed25519** 密钥:私钥留在发布机(登录钥匙串 + 离线备份),每个更新包用 `sign_update` 签名。
公钥内嵌在 `Info.plist` 的 `SUPublicEDKey`(Sparkle 的标准键名),清单里的签名键叫 `edSignature`
(与 appcast 的 `sparkle:edSignature` 同一套语义)。**私钥不在仓库、不进包**;钥匙串丢了私钥
= 老用户再也收不到你签的更新(只能换公钥重发一次安装包),所以务必备份。

### 清单格式(update.json)

```json
{ "version": "1.0.0.141-mac.189",
  "url": "https://…/CCGSL-1.0.0.141-mac.189.zip",
  "sha256": "<64 位十六进制>",
  "edSignature": "<Ed25519 签名,base64>",
  "length": 7506678,
  "notes": "本次改动说明" }
```

`sha256` 与 `edSignature` 是**必需**的:缺任何一个,应用就如实拒绝自动更新(只能手动下 DMG)。
清单地址留空时使用 [GitHub Releases](https://github.com/CoreCreate-Team/CCGSL-for-Mac/releases)。应用会去找该发行版里的 `update.json` 附件(名字含 `update` /
`manifest` 的 `.json`),没有就说明「这个版本没有发布校验清单」,不猜、不降级。

### 下载后的五道闸(全过才动硬盘)

1. `sha256` 与清单一致;2. Ed25519 签名用包内公钥验得过;3. 新包 `codesign` 链有效且
发布方与当前应用一致;4. `spctl` 认可(Notarized Developer ID);5. 新包版本号与清单一致。
任一道不过 → 中止 + 一句人话原因 +「技术详情」里给原文(HTTP / curl / codesign / spctl)。

### 替换与回滚

下载与校验在当前进程里做,校验通过后写一份一次性 shell 替换脚本(在目标同卷的
`.CCGSLUpdate-<版本>-<pid>/` 里)并交给它:等主进程退出 → 备份成 `CCGSL.app.bak` → 换上新包 →
向 LaunchServices 登记一次 → 重启 → 等新版本写回「自检完成」心跳;心跳没来(或进程根本没起来)
就把备份换回去、重启旧版,并把结论写进 `<数据根>/CCGSL/Update/last-update.json`,下次启动时
如实告诉用户「已更新到 X」或「上次更新启动失败,已自动回滚」+ 日志位置。

替换前会先拦两种情况,不会静默失败:① 有服务器在跑(先让用户全停);② 应用是从
只读随机路径跑的(App Translocation,提示「请先把 CCGSL 拖进『应用程序』」,并给一个「把 CCGSL
移到『应用程序』」的按钮)。「自动检查更新」开关默认开,但**只检查**:下载/替换必须由用户点。

### 发布流程(打包脚本会一起产出更新包与清单)

`package.sh` 末尾会额外产出 `dist/CCGSL-<版本>.zip`(已装订公证票据的 .app)与 `dist/update.json`
(`sha256` + Sparkle EdDSA 签名)。签名工具取 `SPARKLE_SIGN_TOOL`(默认找 `local/sparkle/bin/sign_update`),
私钥取 `SPARKLE_KEY_FILE`(不给则走登录钥匙串);`UPDATE_BASE_URL` 给了就把清单里的 `url` 写成绝对地址。
发布时把 zip 与 update.json 一起传成发行版附件即可。

## 数据与迁移

```
~/Library/Application Support/CCGSL/
├── CCGSL/CCGSL_ServerList.json        # 服务器列表(与 Windows 端同一份格式)
├── CCGSL/serverconfig/<名>/…json      # 每台服务器的设置
├── CCGSL/CCGSL_Config.json            # 启动器配置(Download/Software/AiDirect/Update…)
├── CCGSL/Downloads/                   # 核心与模组下载、download_entries.json(含 MD5)
├── CCGSL/crash/ · CCGSL/Logs/         # 探针报告与日志
├── CCGSL/SteamCMD/ · CCGSL/Java/      # SteamCMD 与自装 JDK
├── skills/                            # 技能库(首次运行从包内播种,不覆盖已有)
└── Servers/<名>/                      # 服务端本体(存档、模组、配置)
```

从 Windows 迁移:把 Windows 的 `CCGSL/` 与 `Servers/` 两个目录整个拷过来即可
(启动器会 `chdir` 到数据根,相对路径全部一致)。注意 Windows 配置里的
`java_path` 是 `C:\…`,首次启动会自动重新探测本机 JDK。

## 与 Windows 端仍存的差异

| 项 | 说明 |
|---|---|
| 官方 AI 服务器 | 未接入(桌面端可用 `ccgsl-ai.coreyun.net` + 服务条款);macOS 走用户自备的 OpenAI 兼容端点 |
| 基岩版服务端 | 官方没有 macOS 版 → 走 `--platform linux/amd64` 容器(宿主解开官方 BDS zip,依赖 .so 随服务器目录带去,用 `LD_LIBRARY_PATH` 指过去),端口 19132/udp;入口在「新建服务器」向导(顶层「基岩版服务器」,或「我的世界服务器 → 基岩版开服」),需要 **Apple 原生容器**(macOS 26+)并已 `container system start` |
| Steam 游戏运行 | 只能下载服务端文件(强制 linux/windows 平台);多数游戏没有 macOS 服务端,本机跑不了 —— 页面按可执行文件格式(Mach-O/ELF/PE)如实判定 |

## 仓库结构与改动纪律

```
├── App/             SwiftUI 应用(含崩溃/卡死/闪退探针)
├── bridge/          C ABI 桥(Swift 只认这个头;Obj-C++ 直接 include 本仓库的 core/)
├── core/            核心副本(来源提交见 CORE_UPSTREAM.txt),按 macOS 需要独立演进
├── platform/mac/    平台实现(ConPTY→forkpty、下载→libcurl、系统信息→sysctl、Java 探测、资源监控)
├── compat/          Win32 最小兼容壳(不含进程 API)
├── Resources/       运行时资源(核心图标、技能库),构建时装进 Contents/Resources
└── third-party/     nlohmann/json + zlib
```

三端**互不引用对方的文件**:每个仓库可独立检出，构建使用各平台自己的工具。本仓库的 `core/` 是
从 Windows 端复制来的副本,之后独立演进;与上游的差异只应出现在三处:
`compat/`、`platform/mac/`、以及被移植改写的 `core/` 文件(文件里带 `[macOS]` 注释说明改了什么)。

同步上游时逐项审查 macOS 移植差异，并更新 `CORE_UPSTREAM.txt` 中的来源提交。

## 关键坑(已踩,别再踩)

1. **`wchar_t` 语义不同**:Windows 2 字节(UTF-16)/ macOS 4 字节(UTF-32)。
   兼容层一律用 `char16_t` 做中转。**特别注意** `SetEnvironmentVariableW` 这类
   环境变量 API:按 UTF-16 解 UTF-32 会把 `"PATH"` 解成 `"P"`,`setenv` 静默成功
   但环境没变 —— 表现为脚本启动的服务端找不到 java。
2. **核心的 JavaDetector 在 macOS 返回的是 `java` 可执行文件路径**(不是 JDK 家目录):
   任何"拼 `/bin/java`"或"塞进 PATH"的地方都要按这个前提写。
3. **增量编译必须算上头文件**:只看 `.cpp` 比 `.o` 新会漏掉改 header 的情况,
   二进制里还是旧逻辑。本地构建使用源文件和头文件的内容哈希。
4. **`std::thread` 成员必须有析构/join**:退出时 joinable 线程析构会直接
   `std::terminate`(`CCGSLDownloadTask`、`CCGSLModpackConverter` 都踩过)。
5. **系统窗口恢复会让主窗口不出现**:macOS 记住"上次退出时有哪些窗口",没有主窗口时
   SwiftUI 不再补开 —— 表现为"进程活着、没有界面"。已在 AppDelegate 里关掉恢复,
   并把主窗口改成单例 `Window` + 重开处理。
6. **别用 `Host.current().name` / `ProcessInfo.hostName`**:二者都会做阻塞式反向 DNS,
   网络不通时把启动路径卡死;用 POSIX `gethostname()`。
7. Swift 链接 C++ 目标文件必须显式 `-lc++`;Swift 不能把捕获上下文的闭包当 C 函数指针。

## 界面截图(自动化验收)

在有「屏幕录制」权限的前提下,可以只截应用自己的窗口(不截桌面):

```bash
screencapture -x -o -l <窗口号> out.png     # 窗口号用 CGWindowList 按 pid 查
```

`System Events` 数窗口在缺辅助功能权限时对**任何**应用都返回 0 个窗口,会把结论带沟里;
用 `CGWindowList` 或应用自己写的日志才可靠。
