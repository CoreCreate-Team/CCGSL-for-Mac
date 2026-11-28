/*
 * CCGSL - CoreCreateGameServerLauncher
 * MCP (Model Context Protocol) 服务端:
 *  - JSON-RPC 2.0,协议版本 2024-11-05
 *  - 传输:本地 HTTP(127.0.0.1:<port>/mcp,POST JSON)+ stdio
 *    (CCGSL.exe --mcp-stdio,行分隔 JSON)
 *  - 工具:核心查询/下载、Java 检测/安装、服务器创建/启停、
 *    核心与插件推荐、插件搜索/安装
 */
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

// 单个 MCP 工具的实现:输入参数 json → 结果 json(直接作为 text 返回)。
using McpToolFn = std::function<json(const json& args)>;

class CCGSLMcpServer
{
public:
    static CCGSLMcpServer& instance();

    // 注册内置工具并(如配置启用)启动 HTTP 服务。
    // 配置:MCP.enabled / MCP.port(默认 8700)。
    void startFromConfig();
    void stop();
    bool running() const { return m_running.load(); }
    int port() const { return m_port; }

    // stdio 模式:阻塞运行 JSON-RPC 循环(命令行 --mcp-stdio 使用)。
    int runStdio();

    // 直接调用一个工具(供程序内部复用,如 AI 开服方案执行)。
    // 首次调用会注册内置工具;未知工具返回 {"error": ...}。
    json callTool(const std::string& name, const json& args);

    // 处理一次 JSON-RPC 请求(HTTP 与 stdio 共用);返回响应文本,
    // 通知类请求返回空串。
    std::string handleRequest(const std::string& body);

    // 内置工具清单(MCP tools/list 格式);AI 功能调用循环用其构造
    // OpenAI 兼容 tools 数组。
    static json toolList();

private:
    CCGSLMcpServer() = default;

    void registerTools();
    // 按域分组的工具注册(registerTools 拆分,单一职责便于定位)。
    void registerCoreTools();            // 核心查询/下载/Java
    void registerServerLifecycleTools(); // 服务器列表/创建/启停
    void registerAiHelperTools();        // 推荐/搜索/技能
    void registerAddonTools();           // 插件模组搜索/安装
    void registerServerInfoTools();      // 状态/日志/配置/命令/删除
    void registerLauncherTools();        // 定时任务/启动器设置/文件/备份
    void registerSteamTools();           // Steam 游戏部署
    json dispatchTool(const std::string& name, const json& args);

    // HTTP 服务线程。
    void httpLoop(int port);
    void handleHttpClient(uintptr_t client);

    std::atomic<bool> m_running{ false };
    std::thread m_thread;
    int m_port = 0;
    uintptr_t m_listen = 0;

    std::vector<std::pair<std::string, McpToolFn>> m_tools;
};

} // namespace ccgsl
