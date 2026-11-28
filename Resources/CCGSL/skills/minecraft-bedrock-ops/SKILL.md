# minecraft-bedrock-ops — 基岩版(BDS)服务器运维

CCGSL 基岩版服务器 = Mojang 官方 Bedrock Dedicated Server(bedrock_server.exe),
与 Java 版完全不同:免 Java、免核心 jar、官方 zip 解压即用。

## 与 Java 版的关键差异(必须先记牢)

| 项 | Java 版 | 基岩版(BDS) |
|----|--------|------------|
| 程序 | java -jar core.jar | bedrock_server.exe(原生程序) |
| 端口 | TCP 25565 | **UDP** 19132(IPv6 19133) |
| EULA | 需要 eula.txt | 不需要(下载即接受) |
| 白名单 | whitelist.json | **allowlist.json** |
| 管理员 | ops.json | **permissions.json** |
| 插件/模组 | plugins/mods 目录 | **行为包/资源包**(.mcpack/.mcaddon) |
| 内存设置 | JVM -Xms/-Xmx | 无 JVM,内存自动管理(不要给内存参数) |
| 世界目录 | 直接是 level-name 目录 | **worlds/<level-name>/** |

## 创建(CCGSL 工具)

1. `ccgsl.list_bedrock_versions` 查版本(只读)。
2. 创建是写操作:先收集需求(版本/名称/镜像源),输出操作卡:
   - 工具 `ccgsl.create_server`,参数 `{"name":"服务器名","type":"bedrock","bedrock_version":"1.26.45.1"}`
   - 不传 bedrock_version 时自动用最新版。
   - 镜像源:可选参数 `"bedrock_download_source":"coreyun"`(创云镜像,默认,国内高速直链
     `https://www.coremirrors.com/dl/Bedrock/<版本>/Windows%E7%89%88/bedrock-server-<版本>.zip`)
     或 `"official"`(Minecraft 官方);不传时按用户配置(默认 coreyun),所选源失败自动回退另一源。
   - **不要传** mc_version/core_file/min_memory_mb(那些是 Java 版参数)。
3. 用户同意后软件自动下载 BDS zip(约 95MB,走所选镜像源)并解压、写默认配置。

## 常用配置(server.properties)

- `server-port` 19132(UDP)、`server-portv6` 19133;联机要放行 UDP。
- `online-mode=true` 正版验证;关闭后任何人都能进(需用户明确同意才改)。
- `allow-list` + `allowlist.json`(每行玩家名,不含 Xbox 后缀)。
- `gamemode`/`difficulty`/`max-players`/`view-distance`/`level-name`。
- 玩家名是 Gamertag(用户名),不是 UUID。

## 附加包(行为包/资源包)安装

- 工具 `ccgsl.install_addon`,参数:
  `{"server_name":"…","category":"bedrock_addon","url":"<.mcpack/.mcaddon 直链>","file_name":"xx.mcaddon"}`
- 软件自动按 manifest.json 分流:行为包 → `behavior_packs/`,资源包 → `resource_packs/`,
  并写入 `worlds/<level>/world_behavior_packs.json` / `world_resource_packs.json` 启用清单。
- 只支持直链下载;MCPEDL 等站点无直链时,先让用户下载到本地并告知路径。

## 运行与排障

- 启动/停止/状态/日志/命令与 Java 版工具一致(start_server/stop_server/
  get_server_status/read_server_log/send_server_command)。
- 控制台命令示例:`list`(在线玩家)、`say <msg>`、`op <玩家名>`、
  `kick <玩家名> <原因>`、`stop`。
- BDS 首次启动在 `worlds/<level-name>` 生成世界;服务器不运行时该目录
  可能不存在(正常)。
- 版本号四段式(1.26.45.1),更新时用 list_bedrock_versions 核实,严禁凭空编造。
