/*
 * CCGSL - CoreCreateGameServerLauncher
 * Bedrock 专用服务器(BDS)支持:版本列表、下载、模板配置、行为包安装。
 * 与 Java 版差异:BDS 是 Mojang 原生可执行程序(bedrock_server.exe),
 * 不需要 Java、不需要核心 jar;zip 由 minecraft.net 提供,解压即用。
 */
#pragma once

#include <string>
#include "nlohmann/json.hpp"

namespace ccgsl {

// 版本列表(优先 24h 内缓存,否则抓 minecraft.wiki 的 BDS 页面并缓存)。
// 返回 {"versions": ["1.26.45.1", ...], "latest": "...", "source": "cache|wiki|fallback"}。
nlohmann::json bedrockVersionList();

// 下载 BDS zip 到 CCGSL/Downloads/bedrock-server-<ver>.zip。
// source: "coreyun"(创云镜像,默认)/"official"(Minecraft 官方)/""(按配置
// Bedrock.downloadSource);所选源失败自动回退另一源,结果含 source_used。
// 返回 {"ok": true, "file": ..., "path": ..., "source_used": ...}
// 或 {"ok": false, "error": ...}。
nlohmann::json bedrockDownload(const std::string& version, const std::string& source = "");

// 生成 BDS 的 server.properties 模板(用户可后续修改)。
std::string bedrockDefaultProperties();

// 在服务器目录内安装行为包/资源包(.mcpack/.mcaddon,已下载的本地文件)。
// world 为空时使用 server.properties 的 level-name。返回 ok/error 与安装去向。
nlohmann::json bedrockInstallPack(const std::string& serverName, const std::string& packPath,
                                  const std::string& world, bool& okOut);

} // namespace ccgsl
