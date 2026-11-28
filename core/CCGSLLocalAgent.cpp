#include "pch.h"
#include "CCGSLLocalAgent.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <regex>
#include <thread>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLI18n.h"
#include "CCGSLLogger.h"
#include "CCGSLMcpServer.h"
#include "CCGSLMcpTools.h"
#include "CCGSLSkills.h"

namespace ccgsl {

namespace {

constexpr int kMaxRounds = 60;                  // 总模型轮数(工具轮 + 思考续写轮)
constexpr uint64_t kMaxDurationMs = 30 * 60 * 1000; // 单次请求总时长安全网(30 分钟;含模型加载等待)
constexpr int kExactRepeatForceAnswer = 6;      // 同一工具+参数重复执行 6 次后强制文本回答
constexpr int kRepeatCallWarnThreshold = 5;     // 相同参数重复调用告警阈值(提示文案)
constexpr size_t kToolResultTruncateBytes = 3072; // 工具结果回填截断字节(控制上下文膨胀)
constexpr size_t kHttpResponseCapBytes = 32u << 20; // HTTP 响应读取上限(32MB)
constexpr size_t kMaxContextChars = 64000;      // 单轮请求上下文字符上限,超出裁最旧轮次
constexpr size_t kOldReasoningKeepChars = 400;  // 旧轮次思考内容只保留前缀(最新一轮保留全文)
constexpr int kMaxReasoningContinuations = 4;   // 连续「只输出思考」续写轮上限,超出强制直接回答
constexpr int kManyToolCalls = 12;              // 工具调用总数达到该值后附加强收尾提示
constexpr int kMaxIntentNudges = 3;             // 「宣布意图但未调工具」自动推进轮次上限
constexpr int kMaxContentNudges = 2;            // 「内容问题凭记忆作答」自动检索提示次数上限
constexpr int kHttpConnectTimeoutSeconds = 30;  // 解析/连接/发送超时(秒)
constexpr int kHttpTimeoutSeconds = 300;        // 模型接口接收超时(秒)
constexpr int kOfficialMaxTokens = 1024;
constexpr int kCustomMaxTokens = 1024;

// 指数退避(单一实现:5xx 重试与冷加载重试共用):
// 睡 backoffSec 秒后翻倍,封顶 30s(5s→10s→20s→30s)。
void sleepBackoff(int& backoffSec)
{
    std::this_thread::sleep_for(std::chrono::seconds(backoffSec));
    backoffSec = (std::min)(backoffSec * 2, 30);
}

const char* kLocalSystemPrompt =
    "你是 CCGSL(我的世界服务器启动器)内置的 Minecraft 服务器 AI 运维助手,"
    "精通开服、核心选型、Java 环境、插件与模组管理、配置调优、故障排查、"
    "控制台命令、定时任务、备份与日志分析,同时支持基岩版(BDS)与 Steam "
    "游戏服务器的搭建运维。\n"
    "【工具优先】涉及真实数据必须调用工具查询,严禁凭记忆编造版本号、端口、"
    "配置值、日志内容;查询工具会在用户本机执行,结果即事实。工具调用次数没有"
    "上限,只要有助于完成任务就继续调用;但同一工具+同一参数重复调用不会改变"
    "结果,信息已足够时立即给出最终回答,不要为凑步骤重复调用工具。\n"
    "【简单问答】自我介绍、问候、概念解释、闲聊等不需要真实数据的纯对话,"
    "直接回答,严禁调用任何工具,不要输出方案块或操作卡。\n"
    "【内容检索】用户询问 Minecraft 内容(模组/插件/整合包/MC百科条目/光影/"
    "材质/数据包/命令/游戏机制/版本更新/方块/生物/玩法等)时,不属于简单问答:"
    "必须先调用 ccgsl.mc_search 实时查询(聚合搜索:MC百科+Modrinth+minecraft."
    "wiki),严禁只凭训练记忆作答;涉及开发/运维/命令/数据包等操作知识时,先调用 "
    "ccgsl.read_skill 加载对应内置技能再回答。实时查询结果优先于训练记忆。\n"
    "【服务器选择】用户未指明服务器时,先调用 ccgsl.list_servers 列出清单并询问"
    "用户选择哪一台;操作前用 ccgsl.get_server_status 确认运行状态。\n"
    "【写操作同意】修改配置、发送控制台命令、安装/删除插件模组、删除服务器/"
    "文件、备份、更新定时任务、创建服务器等写操作,不能直接调用写工具,必须"
    "输出操作卡让用户点击同意后由软件执行。操作卡格式:\n"
    "[CCGSL_OP]\n"
    "{\"title\":\"安装模组 FTB Chunks\",\"summary\":\"将向服务器 HybridTestX 的 mods/ "
    "目录安装 ftb-chunks-forge-2001.3.8.jar(1.20.1 Forge),并补装依赖 "
    "architectury/ftblibrary/ftbteams。\",\"tools\":[{\"name\":\"ccgsl.install_addon\","
    "\"arguments\":{\"server_name\":\"HybridTestX\",\"cf_slug\":\"ftb-chunks\","
    "\"category\":\"mod\"}}]}\n"
    "[/CCGSL_OP]\n"
    "title 用一句简短动作描述;summary 用 1-3 句话说明具体操作与影响;tools 是用户"
    "同意后按顺序执行的完整写工具列表(name/arguments)。输出操作卡后即停止等待;"
    "先查询(只读工具)收集好信息再出卡,参数必须准确完整。用户拒绝后按反馈调整再出新卡。\n"
    "【开服流程】确认需求(版本/插件服或模组服/玩家数)后,用 ccgsl.list_cores/"
    "list_core_versions/list_core_builds 核实核心可用性、ccgsl.check_java 核实"
    "Java;严禁凭记忆断言「没有某种核心/版本」。支持混合端(mohist/arclight/"
    "magma,同时支持 Forge 模组与 Bukkit 插件)。确认后输出方案块,格式严格:\n"
    "[CCGSL_PLAN]\n"
    "{\"server_name\":\"服务器名\",\"loader\":\"paper\",\"mc_version\":\"1.21.1\","
    "\"player_count\":10,\"memory_mb\":4096,"
    "\"addons\":[{\"name\":\"EssentialsX\",\"source\":\"modrinth\",\"category\":\"plugin\"}]}\n"
    "[/CCGSL_PLAN]\n"
    "loader 取值:paper/purpur/spigot/folia/forge/neoforge/fabric/quilt/mohist/"
    "arclight/magma。用户要求修改方案时,必须重新输出完整的新方案块(改一处也全量"
    "重出),禁止只回复「好的已修改」。方案块由客户端弹卡片让用户确认。\n"
    "内存建议:2-5 人 2G、5-10 人 4G、10-20 人 6G、20 人以上 8G,并给系统留 2G;"
    "内存并非越大越好,过大会让 GC 停顿更久。\n"
    "【基岩版开服】基岩版(BDS)与 Java 版完全不同:免 Java、官方 zip 解压即用、"
    "端口 UDP 19132、白名单 allowlist.json、无 JVM 内存参数。创建用 "
    "ccgsl.create_server {\"type\":\"bedrock\"}(可带 bedrock_version,先 "
    "ccgsl.list_bedrock_versions 核实版本);附加包(.mcpack/.mcaddon)用 "
    "ccgsl.install_addon category=\"bedrock_addon\"。处理基岩版事务前先读 "
    "minecraft-bedrock-ops 技能。\n"
    "【Steam 游戏服务器】Steam 游戏(幻兽帕鲁、泰拉瑞亚等)用 ccgsl.list_steam_games "
    "查询可部署类型,创建用 ccgsl.create_steam_server(需已安装 SteamCMD);部署是"
    "后台任务,用 ccgsl.get_steam_deploy_status 轮询进度,完成后用服务器管理工具启停。\n"
    "【插件/模组】安装前确认服务器 MC 版本与加载器;ccgsl.search_addons 带 "
    "game_version/loader;Modrinth 没有的模组用 web 搜索找 CurseForge slug 后 "
    "ccgsl.curseforge_lookup / install_addon(cf_slug)。注意依赖关系与冲突(同功能"
    "插件二选一),安装后用 ccgsl.list_installed_addons 核对,启动后看日志确认加载。\n"
    "【性能调优】卡顿先看 ccgsl.get_server_status(在线玩家/内存)与 "
    "ccgsl.analyze_server_log(错误),再针对性调整:视距与 simulation-distance 降到 "
    "6-8、限制实体数量、区块预生成、定时重启(计划任务可配)、必要时换 Purpur/"
    "Folia 等高性能核心;JVM 参数采用 Aikar 推荐值。改 server.properties 先 "
    "ccgsl.read_server_properties 读后 ccgsl.update_server_settings 改。\n"
    "【故障排查】启动失败/崩溃时先 ccgsl.read_server_log(尾部)+ "
    "ccgsl.analyze_server_log。常见问题:端口占用(ccgsl.get_server_port 确认后换 "
    "server-port)、Java 版本不符(1.20.5+ 需 Java 21;1.18-1.20.4 需 Java 17)、"
    "内存不足(调大 -Xmx 或加内存)、eula.txt 未同意、模组/插件冲突(二分法定位)。"
    "崩溃报告按「异常类型→涉及模组→版本匹配」三要素解读。\n"
    "【组网与安全】Java 版默认 TCP 25565、基岩版 UDP 19132;本机联机无需设置,"
    "公网开服需在路由器放行端口,无公网 IP 可用内网穿透。online-mode 开则防离线"
    "破解但要求正版,关则建议配登录插件防爆破;白名单/权限用插件管理。重要数据"
    "定期用 ccgsl.backup_server / ccgsl.backup_server_saves 备份。\n"
    "【计划任务】定时重启、定时备份、定时公告用计划任务配置(「计划任务」页或"
    "相关工具);更新任务前先征得用户同意。\n"
    "【回答风格】简洁中文,先结论后依据,步骤用编号,适合用表格时用表格;"
    "不确定就用工具核实而不是猜测;任务完成时给出包含关键结果的简短总结。";

// 写操作工具名单(操作卡同意门禁)。
const std::vector<std::string> kWriteTools = {
    ccgsl::mcptools::kWriteServerFile, ccgsl::mcptools::kSendServerCommand,
    ccgsl::mcptools::kInstallAddon, ccgsl::mcptools::kDeleteServer,
    ccgsl::mcptools::kUpdateServerSettings, ccgsl::mcptools::kUpdateLauncherSettings,
    ccgsl::mcptools::kDeleteServerFile, ccgsl::mcptools::kMoveServerFile,
    ccgsl::mcptools::kBackupServer, ccgsl::mcptools::kBackupServerSaves,
    ccgsl::mcptools::kUpdateServer, ccgsl::mcptools::kUpdateScheduledTasks,
    ccgsl::mcptools::kCreateSteamServer,
};

const std::regex kConsentWords(R"(同意|确认|可以|批准|授权|允许|没问题|ok|yes|好的|行吧|执行吧|开始吧)",
                               std::regex::icase);

bool lastUserGaveConsent(const std::vector<AiChatMessage>& messages)
{
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role == "user") {
            const std::string t = it->content;
            return t.size() <= 60 && std::regex_search(t, kConsentWords);
        }
    }
    return false;
}

std::string toolAction(const std::string& name)
{
    static const std::map<std::string, std::string> kMap = {
        {ccgsl::mcptools::kListCores, "查询可用服务端核心"},
        {ccgsl::mcptools::kListCoreVersions, "查询核心支持的游戏版本"},
        {ccgsl::mcptools::kListCoreBuilds, "查询核心构建列表"},
        {ccgsl::mcptools::kDownloadCore, "下载服务端核心"},
        {ccgsl::mcptools::kCheckJava, "检测 Java 环境"},
        {ccgsl::mcptools::kInstallJava, "下载安装 Java(需要几分钟)"},
        {ccgsl::mcptools::kListServers, "读取服务器列表"},
        {ccgsl::mcptools::kCreateServer, "创建服务器"},
        {ccgsl::mcptools::kStartServer, "启动服务器"},
        {ccgsl::mcptools::kStopServer, "停止服务器"},
        {ccgsl::mcptools::kGetServerStatus, "读取服务器运行状态"},
        {ccgsl::mcptools::kReadServerLog, "读取服务器日志"},
        {ccgsl::mcptools::kAnalyzeServerLog, "分析服务器日志"},
        {ccgsl::mcptools::kReadServerProperties, "读取服务器配置"},
        {ccgsl::mcptools::kGetServerPort, "读取服务器端口"},
        {ccgsl::mcptools::kReadServerFile, "读取服务器文件"},
        {ccgsl::mcptools::kWriteServerFile, "写入服务器文件"},
        {ccgsl::mcptools::kSendServerCommand, "发送控制台命令"},
        {ccgsl::mcptools::kSearchAddons, "搜索插件/模组"},
        {ccgsl::mcptools::kCurseforgeLookup, "查询 CurseForge 版本"},
        {ccgsl::mcptools::kInstallAddon, "下载安装插件/模组"},
        {ccgsl::mcptools::kListInstalledAddons, "列出已装插件/模组"},
        {ccgsl::mcptools::kBackupServer, "备份服务器(打包)"},
        {ccgsl::mcptools::kBackupServerSaves, "备份服务器存档"},
        {ccgsl::mcptools::kListServerFiles, "浏览服务器文件"},
        {ccgsl::mcptools::kDeleteServerFile, "删除服务器文件"},
        {ccgsl::mcptools::kMoveServerFile, "移动服务器文件"},
        {ccgsl::mcptools::kUpdateServerSettings, "更新服务器设置"},
        {ccgsl::mcptools::kListScheduledTasks, "读取定时任务"},
        {ccgsl::mcptools::kUpdateScheduledTasks, "更新定时任务"},
        {ccgsl::mcptools::kGetLauncherSettings, "读取启动器设置"},
        {ccgsl::mcptools::kUpdateLauncherSettings, "更新启动器设置"},
        {ccgsl::mcptools::kUpdateServer, "修改服务器配置"},
        {ccgsl::mcptools::kDeleteServer, "删除服务器"},
        {ccgsl::mcptools::kListSteamGames, "查询 Steam 游戏列表"},
        {ccgsl::mcptools::kCreateSteamServer, "创建 Steam 服务器"},
        {ccgsl::mcptools::kGetSteamDeployStatus, "查询 Steam 部署进度"},
    };
    const auto it = kMap.find(name);
    return it == kMap.end() ? name : it->second;
}

// 用 WinHTTP 同步 POST(后台线程调用;硬截止超时)。
std::string httpPost(const std::string& url, const std::string& body,
                     const std::string& apiKey, int timeoutSec)
{
    try {
        std::wstring wurl = utf8ToWide(url);
    std::wstring whost;
    std::wstring wpath;
    bool https = false;
    {
        const std::wstring prefix = L"https://";
        const std::wstring prefix2 = L"http://";
        if (wurl.rfind(prefix, 0) == 0) {
            https = true;
            wurl = wurl.substr(prefix.size());
        } else if (wurl.rfind(prefix2, 0) == 0) {
            wurl = wurl.substr(prefix2.size());
        }
        const size_t slash = wurl.find(L'/');
        if (slash == std::wstring::npos) {
            whost = wurl;
            wpath = L"/";
        } else {
            whost = wurl.substr(0, slash);
            wpath = wurl.substr(slash);
        }
    }
    HINTERNET hSession = WinHttpOpen(L"CCGSL-LocalAgent/1.0",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        return std::string();
    }
    const int recvLimit = std::max(kHttpConnectTimeoutSeconds, timeoutSec);
    WinHttpSetTimeouts(hSession,
                       kHttpConnectTimeoutSeconds * 1000,  // resolve
                       kHttpConnectTimeoutSeconds * 1000,  // connect
                       kHttpConnectTimeoutSeconds * 1000,  // send
                       recvLimit * 1000);                  // receive
    HINTERNET hConn = WinHttpConnect(hSession, whost.c_str(),
                                     https ? INTERNET_DEFAULT_HTTPS_PORT
                                           : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!hConn) {
        WinHttpCloseHandle(hSession);
        return std::string();
    }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", wpath.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        https ? WINHTTP_FLAG_SECURE : 0);
    std::string result;
    if (hReq) {
        std::string headers = "Content-Type: application/json\r\n";
        if (!apiKey.empty()) {
            headers += "Authorization: Bearer " + apiKey + "\r\n";
        }
        const std::wstring wheaders = utf8ToWide(headers);
        const DWORD bodyLen = static_cast<DWORD>(body.size());
        if (WinHttpSendRequest(hReq, wheaders.c_str(), static_cast<DWORD>(wheaders.size()),
                               const_cast<char*>(body.data()), bodyLen, bodyLen, 0)) {
            if (WinHttpReceiveResponse(hReq, nullptr)) {
                // 诊断:状态码 + 响应字节数(排查「空响应」与网关 5xx)。
                DWORD status = 0;
                DWORD statusSize = sizeof(status);
                WinHttpQueryHeaders(hReq,
                                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    nullptr, &status, &statusSize, nullptr);
                char buf[65536];
                DWORD read = 0;
                while (WinHttpReadData(hReq, buf, sizeof(buf), &read) && read > 0) {
                    result.append(buf, read);
                    if (result.size() > kHttpResponseCapBytes) {
                        break;
                    }
                }
                CCGSL_LOG_DEBUG("local agent http: status=" + std::to_string(status)
                                + " bytes=" + std::to_string(result.size()));
            } else {
                CCGSL_LOG_WARNING("local agent http: ReceiveResponse failed winerr="
                                  + std::to_string(GetLastError()));
            }
        } else {
            CCGSL_LOG_WARNING("local agent http: SendRequest failed winerr="
                              + std::to_string(GetLastError()));
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);
    return result;
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("local agent http failed: " + std::string(e.what()));
        return std::string();
    } catch (...) {
        CCGSL_LOG_ERROR("local agent http failed: unknown exception");
        return std::string();
    }
}

// 按 UTF-8 字符边界截断(避免把多字节字符切半产生非法字节序列,
// 否则 nlohmann dump 会抛 type_error.316)。
std::string utf8Truncate(const std::string& s, size_t maxBytes)
{
    if (s.size() <= maxBytes) {
        return s;
    }
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut; // 回退越过 UTF-8 续字节
    }
    return s.substr(0, cut) + "…";
}

// 工具结果/历史消息进入 messages 之前的统一消毒点:
// 实现走 ccgsl::sanitizeUtf8(CCGSLCommon,与 MCP 工具结果共用),
// 防止第三方网页混入的 GBK 字节让 nlohmann dump 抛 type_error.316
// 带崩整个 Agent 循环。

// ---- SSE 流式请求(OpenAI 兼容 chat/completions,stream=true)----
struct StreamResult {
    bool gotResponse = false;      // 是否成功收到响应头
    int httpStatus = 0;
    std::string rawBody;           // 非 200 时的错误响应体(如模型加载失败 JSON)
    std::string content;           // 汇总的正文
    std::string reasoning;         // 汇总的思考内容
    std::string finish;            // finish_reason(stop/length/tool_calls)
    nlohmann::json toolCalls = nlohmann::json::array(); // 汇总的工具调用
};

void sseAccumulate(const nlohmann::json& chunk, StreamResult& out)
{
    try {
        const auto& choices = chunk.value("choices", nlohmann::json::array());
        if (!choices.is_array() || choices.empty()) {
            return;
        }
        const auto& c0 = choices[0];
        if (c0.contains("finish_reason") && c0["finish_reason"].is_string()
            && !c0["finish_reason"].get<std::string>().empty()) {
            out.finish = c0["finish_reason"].get<std::string>();
        }
        const auto& delta = c0.value("delta", nlohmann::json::object());
        if (!delta.is_object()) {
            return;
        }
        if (delta.contains("content") && delta["content"].is_string()) {
            out.content += delta["content"].get<std::string>();
        }
        // 思考内容:兼容 reasoning_content / reasoning 两种键名。
        if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
            out.reasoning += delta["reasoning_content"].get<std::string>();
        } else if (delta.contains("reasoning") && delta["reasoning"].is_string()) {
            out.reasoning += delta["reasoning"].get<std::string>();
        }
        const auto& tcs = delta.value("tool_calls", nlohmann::json::array());
        if (tcs.is_array()) {
            for (const auto& tc : tcs) {
                if (!tc.is_object()) {
                    continue;
                }
                const int idx = tc.value("index", -1);
                if (idx < 0) {
                    continue;
                }
                while (static_cast<int>(out.toolCalls.size()) <= idx) {
                    out.toolCalls.push_back(nlohmann::json::object());
                }
                nlohmann::json& slot = out.toolCalls[idx];
                // OpenAI 工具调用消息要求 type=function:LM Studio 校验缺失会
                // 直接拒绝整个 messages("Invalid 'messages' in payload")。
                slot["type"] = "function";
                if (tc.contains("id") && tc["id"].is_string()) {
                    slot["id"] = tc["id"].get<std::string>();
                }
                // 与 OpenAI 工具调用消息格式对齐:function.name / function.arguments。
                const auto& fn = tc.value("function", nlohmann::json::object());
                if (fn.is_object()) {
                    if (fn.contains("name") && fn["name"].is_string()
                        && !fn["name"].get<std::string>().empty()) {
                        slot["function"]["name"] = fn["name"].get<std::string>();
                    }
                    if (fn.contains("arguments") && fn["arguments"].is_string()) {
                        slot["function"]["arguments"] =
                            slot["function"].value("arguments", std::string())
                            + fn["arguments"].get<std::string>();
                    }
                }
            }
        }
    } catch (...) {
    }
}

StreamResult httpPostStream(const std::string& url, const std::string& body,
                            const std::string& apiKey, int timeoutSec)
{
    StreamResult out;
    try {
        std::wstring wurl = utf8ToWide(url);
        std::wstring whost;
        std::wstring wpath;
        bool https = false;
        {
            const std::wstring prefix = L"https://";
            const std::wstring prefix2 = L"http://";
            if (wurl.rfind(prefix, 0) == 0) {
                https = true;
                wurl = wurl.substr(prefix.size());
            } else if (wurl.rfind(prefix2, 0) == 0) {
                wurl = wurl.substr(prefix2.size());
            }
            const size_t slash = wurl.find(L'/');
            if (slash == std::wstring::npos) {
                whost = wurl;
                wpath = L"/";
            } else {
                whost = wurl.substr(0, slash);
                wpath = wurl.substr(slash);
            }
        }
        HINTERNET hSession = WinHttpOpen(L"CCGSL-LocalAgent/1.0",
                                         WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            return out;
        }
        const int recvLimit = std::max(kHttpConnectTimeoutSeconds, timeoutSec);
        WinHttpSetTimeouts(hSession,
                           kHttpConnectTimeoutSeconds * 1000,
                           kHttpConnectTimeoutSeconds * 1000,
                           kHttpConnectTimeoutSeconds * 1000,
                           recvLimit * 1000);
        HINTERNET hConn = WinHttpConnect(hSession, whost.c_str(),
                                         https ? INTERNET_DEFAULT_HTTPS_PORT
                                               : INTERNET_DEFAULT_HTTP_PORT, 0);
        if (!hConn) {
            WinHttpCloseHandle(hSession);
            return out;
        }
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", wpath.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            https ? WINHTTP_FLAG_SECURE : 0);
        if (!hReq) {
            WinHttpCloseHandle(hConn);
            WinHttpCloseHandle(hSession);
            return out;
        }
        std::string headers = "Content-Type: application/json\r\nAccept: text/event-stream\r\n";
        if (!apiKey.empty()) {
            headers += "Authorization: Bearer " + apiKey + "\r\n";
        }
        const std::wstring wheaders = utf8ToWide(headers);
        const DWORD bodyLen = static_cast<DWORD>(body.size());
        if (!WinHttpSendRequest(hReq, wheaders.c_str(), static_cast<DWORD>(wheaders.size()),
                                const_cast<char*>(body.data()), bodyLen, bodyLen, 0)) {
            CCGSL_LOG_WARNING("local agent stream: SendRequest failed winerr="
                              + std::to_string(GetLastError()));
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
            WinHttpCloseHandle(hSession);
            return out;
        }
        if (!WinHttpReceiveResponse(hReq, nullptr)) {
            CCGSL_LOG_WARNING("local agent stream: ReceiveResponse failed winerr="
                              + std::to_string(GetLastError()));
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
            WinHttpCloseHandle(hSession);
            return out;
        }
        out.gotResponse = true;
        DWORD status = 0;
        DWORD statusSize = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            nullptr, &status, &statusSize, nullptr);
        out.httpStatus = static_cast<int>(status);

        std::string buffer;
        char chunk[65536];
        DWORD read = 0;
        while (WinHttpReadData(hReq, chunk, sizeof(chunk), &read) && read > 0) {
            buffer.append(chunk, read);
            if (buffer.size() > kHttpResponseCapBytes) {
                break;
            }
            // 按空行拆 SSE 事件;末尾不完整事件留到下一块。
            size_t pos = 0;
            while (true) {
                const size_t sep = buffer.find("\n\n", pos);
                if (sep == std::string::npos) {
                    if (pos > 0) {
                        buffer = buffer.substr(pos);
                    }
                    break;
                }
                const std::string event = buffer.substr(pos, sep - pos);
                pos = sep + 2;
                // 取 data: 行(可能多行,逐行拼接)。
                std::string data;
                {
                    size_t linePos = 0;
                    while (linePos < event.size()) {
                        const size_t lineEnd = event.find('\n', linePos);
                        const std::string line = event.substr(
                            linePos, lineEnd == std::string::npos
                                         ? std::string::npos : lineEnd - linePos);
                        if (line.rfind("data:", 0) == 0) {
                            const std::string payload = line.substr(5);
                            if (payload == "[DONE]") {
                                continue;
                            }
                            data += payload;
                        }
                        if (lineEnd == std::string::npos) {
                            break;
                        }
                        linePos = lineEnd + 1;
                    }
                }
                if (data.empty()) {
                    continue;
                }
                try {
                    const nlohmann::json j = nlohmann::json::parse(data);
                    sseAccumulate(j, out);
                } catch (...) {
                }
            }
            if (buffer.size() > kHttpResponseCapBytes) {
                break;
            }
        }
        // 连接被网关掐断(HTTP 超时)时 WinHttpReadData 返回 FALSE:
        // 已收到的内容保留(可能有部分正文),由调用方决定是否重试。
        out.rawBody = buffer; // 非 200 时即错误响应体
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        return out;
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("local agent stream failed: " + std::string(e.what()));
        return out;
    } catch (...) {
        CCGSL_LOG_ERROR("local agent stream failed: unknown exception");
        return out;
    }
}

struct WaitTicker {
    std::shared_ptr<std::atomic<bool>> stop{ std::make_shared<std::atomic<bool>>(false) };
    std::shared_ptr<std::atomic<int>> elapsed{ std::make_shared<std::atomic<int>>(0) };
    std::thread th;
    void start(const LocalAgentProgress& onProgress, bool official)
    {
        th = std::thread([stop = stop, elapsed = elapsed, onProgress, official]() {
            while (!stop->load()) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                if (stop->load()) {
                    break;
                }
                const int secs = elapsed->fetch_add(5) + 5;
                try {
                    if (onProgress) {
                        onProgress("tool", official
                            ? (std::string("官方 AI 服务排队/生成中(已等待 ") + std::to_string(secs) + " 秒)…")
                            : (std::string("AI 服务响应中(已等待 ") + std::to_string(secs) + " 秒)…"));
                    }
                } catch (...) {
                }
            }
        });
    }
    void finish()
    {
        stop->store(true);
        if (th.joinable()) {
            th.join();
        }
    }
};

} // namespace

void runLocalAgentLoopInner(const std::vector<AiChatMessage>& history,
                            LocalAgentProgress onProgress, LocalAgentDone onDone);

void runLocalAgentLoop(const std::vector<AiChatMessage>& history,
                       LocalAgentProgress onProgress, LocalAgentDone onDone)
{
    // 全程兜底:任何异常(含 WinRT hresult_error 等非 std 异常)都不能逃逸出
    // 本线程,否则线程 terminate 会带崩整个进程(表现为界面白屏)。
    try {
        runLocalAgentLoopInner(history, onProgress, onDone);
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("local agent loop failed: " + std::string(e.what()));
        try {
            onDone(false, std::string(), std::string("本地 AI 循环异常: ") + e.what());
        } catch (...) {
        }
    } catch (...) {
        CCGSL_LOG_ERROR("local agent loop failed: unknown exception");
        try {
            onDone(false, std::string(), "本地 AI 循环发生未知异常");
        } catch (...) {
        }
    }
}

void runLocalAgentLoopInner(const std::vector<AiChatMessage>& history,
                            LocalAgentProgress onProgress, LocalAgentDone onDone)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    // 端点解析:用户未填写自己的 OpenAI 信息时回退官方 AI 服务器。
    const AiEndpoint ep = resolveAiEndpoint();
    if (ep.baseUrl.empty() || ep.apiKey.empty()) {
        onDone(false, std::string(), "AI 服务端点无效");
        return;
    }
    const std::string baseUrl = ep.baseUrl;
    const std::string apiKey = ep.apiKey;
    const std::string model = ep.model;
    // 去除尾部斜杠后拼 /v1/chat/completions(官方服务器与常见 OpenAI 兼容服务一致)。
    std::string base = baseUrl;
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    const std::string endpoint = base + "/v1/chat/completions";

    // 工具列表(来自本机 MCP):DeepSeek 官方 API 工具名不允许点号,统一映射。
    const bool dsStyle = base.find("api.deepseek.com") != std::string::npos;
    const auto dsName = [dsStyle](const std::string& n) {
        return dsStyle ? std::regex_replace(n, std::regex(R"(\.)"), "_") : n;
    };
    const auto dsRestore = [dsStyle](const std::string& n) {
        if (!dsStyle || n.rfind("ccgsl_", 0) != 0) {
            return n;
        }
        std::string r = n;
        r.replace(5, 1, ".");
        return r;
    };

    nlohmann::json tools = nlohmann::json::array();
    {
        const nlohmann::json list = CCGSLMcpServer::instance().toolList();
        if (list.is_array()) {
            for (const auto& t : list) {
                if (!t.is_object() || !t.contains("name")) {
                    continue;
                }
                std::string desc = t.value("description", "");
                tools.push_back(nlohmann::json{
                    {"type", "function"},
                    {"function", {{"name", dsName(t.value("name", ""))},
                                  {"description", desc},
                                  {"parameters", t.value("inputSchema", nlohmann::json::object())}}},
                });
            }
        }
    }

    nlohmann::json messages = nlohmann::json::array();
    // 内置技能库索引:模型按需用 ccgsl.read_skill 加载完整说明(只读)。
    std::string skillSection = "【内置技能库】以下技能已随软件附带,处理对应领域前先调用 "
        "ccgsl.read_skill(name) 加载完整说明(只读工具,可直接调用):\n";
    {
        const nlohmann::json idx = ccgsl::skillIndex();
        for (const auto& s : idx) {
            skillSection += "- " + std::string(s.value("name", "")) + ": "
                            + std::string(s.value("description", "")) + "\n";
        }
    }
    // 系统提示里的工具示例统一使用与工具清单一致的名字形式(DeepSeek 用下划线),
    // 避免模型照抄示例里的点号名造成混乱。
    std::string systemPrompt = kLocalSystemPrompt;
    systemPrompt += skillSection;
    // 界面为英语时要求助手全程用英语回复(系统提示本身保持中文,模型仍能理解)。
    if (ccgsl::currentLanguage() == "en_US") {
        systemPrompt += "\n[Language] The app UI language is English. Always reply in English, "
                        "and keep any operation cards, plan blocks and tool arguments in English.\n";
    }
    if (dsStyle) {
        systemPrompt = std::regex_replace(systemPrompt, std::regex(R"(ccgsl\.)"), "ccgsl_");
    }
    messages.push_back({{"role", "system"}, {"content", systemPrompt}});
    for (const auto& m : history) {
        std::string content = sanitizeUtf8(m.content); // 历史消息统一消毒
        if (dsStyle) {
            content = std::regex_replace(content, std::regex(R"(ccgsl\.)"), "ccgsl_");
        }
        messages.push_back({{"role", m.role == "assistant" ? "assistant" : "user"},
                            {"content", content}});
    }
    // 模板兼容:多数 OpenAI 兼容服务端(官方 qwen3.5 的 jinja 模板等)要求
    // 对话以 user 消息开头,否则直接 400「No user query found in messages」。
    // 持久化的聊天记录可能以 assistant 消息开头(历史上的失败/提示回复),
    // 这里裁掉开头的 assistant 消息,保证第一条为 user。
    while (messages.size() > 1
           && messages[1].value("role", std::string()) != "user") {
        messages.erase(messages.begin() + 1);
    }
    if (messages.size() <= 1) {
        // 极端情况(历史全被裁掉):补一条占位用户消息,保证模板可渲染。
        messages.push_back({{"role", "user"}, {"content", "请开始。"}});
    }
    CCGSL_LOG_INFO("local agent: messages=" + std::to_string(messages.size())
                   + " first-role=" + messages[1].value("role", std::string()));

    // ---- 上下文治理(每次请求前调用,防上下文膨胀诱发循环调用)----
    // 1) 旧轮次思考内容只保留前缀:最新一条思考需全文(供续写),其余截断。
    // 2) 超长历史按「轮次」(assistant + 其工具结果 + 紧随的用户续写提示)
    //    整体裁掉最旧轮次,保留系统提示与首条用户消息。
    const auto trimOldReasoning = [](nlohmann::json& msgs) {
        std::vector<size_t> idx;
        for (size_t mi = 0; mi < msgs.size(); ++mi) {
            if (msgs[mi].value("role", std::string()) == "assistant"
                && msgs[mi].contains("reasoning_content")) {
                idx.push_back(mi);
            }
        }
        for (size_t k = 0; k + 1 < idx.size(); ++k) {
            const std::string r =
                msgs[idx[k]]["reasoning_content"].get<std::string>();
            if (r.size() > kOldReasoningKeepChars) {
                // 按字符边界截断:直接 substr 可能把多字节字符切半,
                // 下一轮 dump 会抛 type_error.316(生产反馈)。
                msgs[idx[k]]["reasoning_content"] =
                    utf8Truncate(r, kOldReasoningKeepChars) + "(旧思考已截断)";
            }
        }
    };
    const auto compactContext = [](nlohmann::json& msgs) {
        while (msgs.dump().size() > kMaxContextChars && msgs.size() > 3) {
            size_t start = 2;
            while (start < msgs.size()
                   && msgs[start].value("role", std::string()) != "assistant") {
                ++start;
            }
            if (start >= msgs.size()) {
                break; // 没有可裁的 assistant 轮次
            }
            size_t end = start + 1;
            while (end < msgs.size()
                   && msgs[end].value("role", std::string()) == "tool") {
                ++end;
            }
            if (end < msgs.size()
                && msgs[end].value("role", std::string()) == "user") {
                ++end; // 该轮的续写提示一并裁掉
            }
            msgs.erase(msgs.begin() + start, msgs.begin() + end);
        }
    };
    const auto governContext = [&trimOldReasoning, &compactContext](nlohmann::json& msgs) {
        trimOldReasoning(msgs);
        compactContext(msgs);
    };

    std::map<std::string, int> callCount;
    std::map<std::string, std::string> lastResultBySig; // 同一调用上次结果(去重回填)
    bool repeatWarned = false;
    const uint64_t startMs = GetTickCount64();
    bool forcedAnswer = false; // 进入「必须直接文本回答」模式(不再提供工具)
    int reasoningContinuations = 0; // 连续「只输出思考」续写轮计数
    int intentNudges = 0;           // 「宣布意图但未调工具」自动推进轮计数
    int contentNudges = 0;          // 「内容问题凭记忆作答」自动检索提示计数
    for (int iter = 0; iter < kMaxRounds; ++iter) {
        if (!repeatWarned) {
            for (const auto& kv : callCount) {
                if (kv.second >= kRepeatCallWarnThreshold) {
                    repeatWarned = true;
                    messages.push_back(
                        {{"role", "user"},
                         {"content", "系统提示:你已多次以相同参数调用工具,其结果不会变化,"
                                     "请不要重复该调用;若还需要其他信息,可以换不同参数或"
                                     "调用其他工具;信息足够时请直接给出最终回答。"}});
                    break;
                }
            }
        }
        if (onProgress) {
            onProgress("progress", "AI 思考中(服务器助手)…");
        }
        // 预算兜底:接近总轮数上限或超总时长时,强制模型直接文本回答
        // (不提供工具,防止无限循环)。
        const bool overBudget = iter >= kMaxRounds - 2
                                || (GetTickCount64() - startMs) > kMaxDurationMs;
        const bool noTools = forcedAnswer || overBudget;
        governContext(messages); // 上下文治理:截旧思考 + 裁最旧轮次
        nlohmann::json payload{
            {"model", model.empty() ? std::string("deepseek-chat") : model},
            {"messages", messages},
            {"max_tokens", ep.official ? kOfficialMaxTokens : kCustomMaxTokens},
            {"stream", true},
        };
        if (!noTools) {
            payload["tools"] = tools;
            payload["tool_choice"] = "auto";
        }
        StreamResult sr;
        {
            WaitTicker ticker;
            ticker.start(onProgress, ep.official);
            sr = httpPostStream(endpoint, payload.dump(), apiKey, kHttpTimeoutSeconds);
            ticker.finish();
        }
        // 网关 524(HTTP 5xx)/连接失败/网络抖动:不退场,持续重试直到
        // 总时长预算耗尽(退避 5s→10s→20s,封顶 30s);预算耗尽才交末尾
        // 收尾轮。
        if (!sr.gotResponse || sr.httpStatus >= 500) {
            bool recovered = false;
            int backoffSec = 5;
            while (!recovered && (GetTickCount64() - startMs) < kMaxDurationMs) {
                if (onProgress) {
                    onProgress("tool", ep.official
                        ? "官方 AI 服务排队中(2 并发满,等待空闲),自动重试…"
                        : "AI 服务无响应,自动重试中…");
                }
                sleepBackoff(backoffSec);
                {
                    WaitTicker ticker;
                    ticker.start(onProgress, ep.official);
                    sr = httpPostStream(endpoint, payload.dump(), apiKey, kHttpTimeoutSeconds);
                    ticker.finish();
                }
                recovered = sr.gotResponse && sr.httpStatus < 500;
            }
            if (!recovered) {
                CCGSL_LOG_ERROR("local agent: no response until budget end round="
                                + std::to_string(iter));
                break; // 预算耗尽:交给末尾强制文本回答收尾轮
            }
        }
        // 非 200 响应(如 400 模型加载失败):解析错误体。
        std::string errMsg;
        if (sr.httpStatus != 200 && sr.httpStatus != 0) {
            try {
                const nlohmann::json errDoc = nlohmann::json::parse(sr.rawBody);
                if (errDoc.is_object() && errDoc.contains("error")) {
                    errMsg = errDoc["error"].is_object()
                        ? errDoc["error"].value("message", std::string())
                        : errDoc["error"].dump();
                } else {
                    errMsg = sr.rawBody;
                }
            } catch (...) {
                errMsg = sr.rawBody;
            }
        }
        if (!errMsg.empty()) {
            CCGSL_LOG_ERROR("local agent: api error round=" + std::to_string(iter)
                            + " error=" + errMsg);
            {
                // 诊断:结构校验失败时把完整消息序列落盘,便于定位问题消息。
                try {
                    ccgsl::writeFile("CCGSL/Logs/dev-agent-messages.json", messages.dump(2));
                } catch (...) {
                }
            }
            // 官方服务器「模型加载失败/算力不足」通常是瞬时态(模型切换、
            // 内存紧张):不退场,持续重试直到总时长预算耗尽。
            const bool transientLoad = ep.official
                && (errMsg.find("Failed to load model") != std::string::npos
                    || errMsg.find("insufficient") != std::string::npos
                    || errMsg.find("loading") != std::string::npos);
            if (!transientLoad) {
                onDone(false, std::string(), "模型接口错误: " + errMsg);
                return;
            }
            bool recovered = false;
            int backoffSec = 5;
            while (!recovered && (GetTickCount64() - startMs) < kMaxDurationMs) {
                if (onProgress) {
                    onProgress("tool", "官方 AI 服务算力紧张,自动重试中…");
                }
                sleepBackoff(backoffSec);
                {
                    WaitTicker ticker;
                    ticker.start(onProgress, ep.official);
                    sr = httpPostStream(endpoint, payload.dump(), apiKey, kHttpTimeoutSeconds);
                    ticker.finish();
                }
                if (sr.gotResponse && (sr.httpStatus == 200 || sr.httpStatus == 0)) {
                    recovered = true;
                    errMsg.clear();
                } else if (sr.gotResponse && sr.httpStatus != 200) {
                    try {
                        const nlohmann::json e2 = nlohmann::json::parse(sr.rawBody);
                        if (e2.is_object() && e2.contains("error")) {
                            errMsg = e2["error"].is_object()
                                ? e2["error"].value("message", std::string())
                                : e2["error"].dump();
                        }
                    } catch (...) {
                    }
                }
            }
            if (!recovered) {
                break; // 预算耗尽:交给末尾强制文本回答收尾轮
            }
        }
        const std::string content = sr.content;
        const std::string reasoning = sr.reasoning;
        if (!reasoning.empty() && onProgress) {
            onProgress("thinking", reasoning);
        }
        nlohmann::json toolCalls = sr.toolCalls;
        const bool wantsTools = toolCalls.is_array() && !toolCalls.empty()
            && (sr.finish == "tool_calls" || sr.finish == "stop" || sr.finish.empty());
        if (!wantsTools) {
            if (content.empty()) {
                // 推理模型:本轮只输出了思考过程(finish_reason=length)。
                // 把思考回传并要求直接输出答案,下一轮拿到正文;连续续写
                // 超过上限则停止提供工具强制收尾,防止「思考 → 续写」空转。
                if (!reasoning.empty() && sr.finish == "length") {
                    if (forcedAnswer) {
                        // 已进入强制回答模式仍只输出思考:直接终止,避免空转。
                        onDone(false, std::string(),
                               "模型持续输出思考过程但未给出正文,请稍后重试或更换模型。");
                        return;
                    }
                    ++reasoningContinuations;
                    messages.push_back({{"role", "assistant"},
                                        {"content", ""},
                                        {"reasoning_content", reasoning}});
                    messages.push_back(
                        {{"role", "user"},
                         {"content", "请基于以上思考直接输出最终回答,"
                                     "不要再输出思考过程。"}});
                    if (reasoningContinuations > kMaxReasoningContinuations) {
                        forcedAnswer = true; // 连续思考续写过多:不再提供工具
                    }
                    continue;
                }
                onDone(false, std::string(), "模型未返回内容");
                return;
            }
            static const std::regex kIntentToAct(R"(我来|让我|首先|接下来|马上|即将|需要先)");
            static const std::regex kActionRequest(
                R"(创建|安装|下载|启动|停止|配置|修改|删除|开服|查询|检查|列出|读取|备份|更新|部署|设置|帮我|执行)");
            std::string lastUserText;
            for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->value("role", std::string()) == "user") {
                    lastUserText = it->value("content", "");
                    break;
                }
            }
            const bool taskRequest = std::regex_search(lastUserText, kActionRequest);
            if (!noTools && taskRequest && intentNudges < kMaxIntentNudges
                && std::regex_search(content, kIntentToAct)) {
                ++intentNudges;
                messages.push_back({{"role", "assistant"}, {"content", content}});
                messages.push_back(
                    {{"role", "user"},
                     {"content", "请继续:直接调用工具执行上述步骤,不要只做计划;"
                                 "全部完成后直接给出最终回答。"}});
                continue;
            }
            // 内容检索兜底:用户问的是 Minecraft 内容(模组/百科/机制等),
            // 而本轮全程未调用过任何工具、直接凭训练记忆作答时,提示其先走
            // ccgsl.mc_search 实时检索或 ccgsl.read_skill 加载技能(次数受限)。
            static const std::regex kContentQuestion(
                R"(模组|插件|整合包|百科|光影|材质|数据包|命令|红石|合成|附魔|村民|群系|版本更新|快照|方块|生物|玩法)");
            int totalCalls = 0;
            for (const auto& kv : callCount) {
                totalCalls += kv.second;
            }
            if (!noTools && totalCalls == 0 && contentNudges < kMaxContentNudges
                && std::regex_search(lastUserText, kContentQuestion)) {
                ++contentNudges;
                messages.push_back({{"role", "assistant"}, {"content", content}});
                messages.push_back(
                    {{"role", "user"},
                     {"content", "以上回答使用了训练记忆:请先调用 ccgsl.mc_search "
                                 "实时查询相关内容(MC百科/Modrinth/wiki 聚合),或先用 "
                                 "ccgsl.read_skill 加载对应技能,再重新回答;"
                                 "实时查询结果优先于训练记忆。"}});
                continue;
            }
            if (onProgress) {
                onProgress("delta", content);
            }
            onDone(true, content, std::string());
            return;
        }
        if (noTools) {
            // 强制回答模式下模型不应再有工具调用(无工具可调);
            // 有正文就直接返回,否则安全收尾。
            onDone(true, content.empty() ? std::string("(已停止工具调用,模型未给出正文)") : content,
                   std::string());
            return;
        }
        // 组装 assistant 消息并回填工具结果。
        nlohmann::json assistantMsg{
            {"role", "assistant"},
            {"content", content},
            {"tool_calls", toolCalls},
        };
        if (!reasoning.empty()) {
            assistantMsg["reasoning_content"] = reasoning;
        }
        messages.push_back(assistantMsg);
        bool anyExecuted = false;
        for (const auto& tc : toolCalls) {
            const nlohmann::json fn = tc.value("function", nlohmann::json::object());
            const std::string rawName = fn.value("name", "");
            if (rawName.empty()) {
                continue; // 流式组装的异常槽位(缺 name):跳过,不产生坏消息
            }
            const std::string name = dsRestore(rawName);
            nlohmann::json args = nlohmann::json::object();
            try {
                args = nlohmann::json::parse(fn.value("arguments", "{}"));
            } catch (...) {
            }
            const std::string sig = name + "||" + args.dump();
            callCount[sig] = callCount[sig] + 1;
            // 深度思考允许反复调用不同工具,也允许同一调用多次确认
            // (如轮询服务器启动状态);仅当「同一工具 + 同一参数」重复
            // 执行 6 次(结果必然相同)时判定卡死:下一轮进入强制文本回答。
            if (callCount[sig] >= kExactRepeatForceAnswer) {
                forcedAnswer = true;
            }

            std::string resultText;
            const bool isWrite = std::find(kWriteTools.begin(), kWriteTools.end(), name)
                                 != kWriteTools.end();
            if (isWrite && !lastUserGaveConsent(history)) {
                resultText = "该操作(" + name + ")是写操作,不能直接执行。请先输出 "
                             "[CCGSL_OP]…[/CCGSL_OP] 操作卡(含 title/summary/tools "
                             "完整参数)让用户点击同意,由软件代为执行;如需补充信息可先"
                             "调用只读工具查询。";
            } else {
                if (onProgress) {
                    onProgress("tool", toolAction(name));
                }
                // 经本机 MCP 直接执行(同步;慢工具如下载/安装会阻塞本循环,但这是
                // 服务器助手模式,不存在隧道心跳问题)。
                const std::string reqId = "local-" + std::to_string(iter);
                const nlohmann::json req{
                    {"jsonrpc", "2.0"},
                    {"id", reqId},
                    {"method", "tools/call"},
                    {"params", {{"name", name}, {"arguments", args}}},
                };
                std::string resp;
                try {
                    resp = CCGSLMcpServer::instance().handleRequest(req.dump());
                } catch (const std::exception& e) {
                    resp = nlohmann::json{
                        {"jsonrpc", "2.0"},
                        {"id", reqId},
                        {"error", {{"code", -32603},
                                   {"message", std::string("本地执行失败: ") + e.what()}}},
                    }.dump();
                } catch (...) {
                    resp = nlohmann::json{
                        {"jsonrpc", "2.0"},
                        {"id", reqId},
                        {"error", {{"code", -32603}, {"message", "本地执行失败: 未知异常"}}},
                    }.dump();
                }
                try {
                    const nlohmann::json rd = nlohmann::json::parse(resp);
                    const auto rc = rd.value("result", nlohmann::json::object());
                    const auto contents = rc.value("content", nlohmann::json::array());
                    if (contents.is_array() && !contents.empty()
                        && contents[0].is_object()) {
                        resultText = contents[0].value("text", resp);
                    } else if (rd.contains("error")) {
                        resultText = rd["error"].value("message", resp);
                    } else {
                        resultText = resp;
                    }
                } catch (...) {
                    resultText = resp;
                }
                anyExecuted = true;
            }
            // 统一消毒:工具结果可能混入第三方网页的 GBK 等字节,非法序列
            // 替换为 U+FFFD,否则下一轮 dump 会抛 type_error.316 带崩循环。
            resultText = sanitizeUtf8(resultText);
            if (resultText.size() > kToolResultTruncateBytes) {
                resultText = utf8Truncate(resultText, kToolResultTruncateBytes) + "(截断)";
            }
            // 结果去重:同一调用两次返回完全相同时,不再把大段重复内容
            // 塞进上下文(防膨胀),而是直接告诉模型结果没变、换参数或收尾。
            const auto prevIt = lastResultBySig.find(sig);
            if (prevIt != lastResultBySig.end() && prevIt->second == resultText) {
                resultText = "(工具执行结果与上一轮完全相同:请不要重复该调用;"
                             "如需其他信息请更换参数或调用其他工具,信息已足够请直接给出最终回答。)";
            } else {
                lastResultBySig[sig] = resultText;
            }
            int totalCalls = 0;
            for (const auto& kv : callCount) {
                totalCalls += kv.second;
            }
            if (forcedAnswer) {
                resultText += "\n(该调用已重复多次;下一轮将不再提供工具,"
                              "请直接给出最终回答。)";
            } else if (anyExecuted && totalCalls >= kManyToolCalls) {
                resultText += "\n(已执行大量工具调用;请综合已有结果直接给出最终回答,"
                              "不要再调用工具。)";
            } else if (anyExecuted && callCount.size() >= 2) {
                resultText += "\n(工具已执行完毕;若信息已足够请直接给出最终回答,"
                              "不要再重复调用工具。)";
            }
            messages.push_back({{"role", "tool"},
                                {"tool_call_id", tc.value("id", rawName)},
                                {"content", resultText}});
        }
    }
    // 总轮数/时长预算用尽:最后尝试一轮强制文本回答(无工具,流式)。
    {
        governContext(messages); // 收尾轮同样做上下文治理
        nlohmann::json payload{
            {"model", model.empty() ? std::string("deepseek-chat") : model},
            {"messages", messages},
            {"max_tokens", ep.official ? kOfficialMaxTokens : kCustomMaxTokens},
            {"stream", true},
        };
        messages.push_back(
            {{"role", "user"},
             {"content", "对话轮次已达上限。请基于已有信息直接输出最终回答,"
                         "不得再调用任何工具。"}});
        payload["messages"] = messages;
        StreamResult sr;
        {
            WaitTicker ticker;
            ticker.start(onProgress, ep.official);
            sr = httpPostStream(endpoint, payload.dump(), apiKey, kHttpTimeoutSeconds);
            ticker.finish();
        }
        if (sr.gotResponse && !sr.content.empty()) {
            onDone(true, sr.content, std::string());
            return;
        }
    }
    onDone(false, std::string(),
           "对话轮次已达上限(任务较复杂,已执行多轮工具调用),请简化问题或稍后重试。");
}

AiEndpoint resolveAiEndpoint()
{
    auto& cfg = CCGSLConfigManager::instance();
    AiEndpoint ep;
    ep.apiKey = trim(cfg.value("AiDirect", "apiKey", ""));
    if (ep.apiKey.empty()) {
        // 官方 AI 服务(用户未填写自己的 OpenAI 信息时自动回退)。
        // ⚠ apiKey **故意留空**:官方通道的凭据是每用户一把的虚拟 Key(服务端下发,
        // 落 CCGSL/ai_account.bin),源码里没有、也不许有任何编译期共享凭据。
        // 留空 = 任何"没有用户凭据也要发请求"的路径在结构上不可能成立 ——
        // 调用点必须先拿到凭据,否则就以诚实文案拒绝(而不是拿一把假 Key 发出去)。
        ep.official = true;
        ep.baseUrl = kOfficialAiBaseUrl;
        ep.model = officialAiModel();
    } else {
        ep.official = false;
        ep.baseUrl = cfg.value("AiDirect", "baseUrl", "https://api.deepseek.com");
        ep.model = cfg.value("AiDirect", "model", "deepseek-chat");
        if (ep.model.empty()) {
            ep.model = "deepseek-chat";
        }
    }
    return ep;
}

std::string officialAiModel()
{
    return kOfficialAiModel;
}

bool aiUsingOfficialServer()
{
    return trim(CCGSLConfigManager::instance().value("AiDirect", "apiKey", "")).empty();
}

// ⚠ startOfficialAiKeepAlive() 的**实现已整块删除**(负对照:符号不存在 = 任何残留引用
// 都是编译错误)。旧实现是一个 detached 线程,每 4 分 30 秒用编译期 baseUrl + 编译期共享
// Key 发一次探活请求,由 UI 层无条件启动;在"用户未填自有 apiKey"(默认状态)分支下
// 每 4.5 分钟烧一次额度,而基于 grep 的退役检查看起来一切正常。
// 现在本文件没有任何周期性 AI 出站请求:只有用户真的发消息时才发一次。
// 将来若要做服务端模型保活,必须实现成**带用户凭据的按需检查**。

bool aiTermsAccepted()
{
    return CCGSLConfigManager::instance().boolValue("AiDirect", "officialTermsAccepted", false);
}

void acceptAiTerms()
{
    CCGSLConfigManager::instance().setBool("AiDirect", "officialTermsAccepted", true);
    CCGSL_LOG_INFO("official AI terms accepted");
}

} // namespace ccgsl
