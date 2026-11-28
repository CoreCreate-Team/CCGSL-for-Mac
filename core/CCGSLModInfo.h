/*
 * CCGSL - CoreCreateGameServerLauncher
 * 服务器已安装资源(模组/插件)概览:枚举 mods/plugins 目录,
 * 从 jar 内元数据(plugin.yml / fabric.mod.json / mods.toml)读取名字与版本。
 */
#pragma once

#include <string>
#include <vector>

namespace ccgsl {

struct ModInfoEntry {
    std::wstring fileName; // jar 文件名(不含目录)
    std::wstring name;     // 资源名(元数据优先,否则文件名去 .jar)
    std::wstring version;  // 资源版本(元数据,可能为空)
    bool isMod = false;    // true=模组 false=插件
};

// 读取服务器 mods/plugins 目录中的资源概览(mods 在前,plugins 在后)。
std::vector<ModInfoEntry> enumerateServerResources(const std::string& serverDir);

} // namespace ccgsl
