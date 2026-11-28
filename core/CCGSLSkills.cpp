#include "pch.h"
#include "CCGSLSkills.h"
#include "CCGSLFileUtils.h"

#include <regex>

namespace ccgsl {

using json = nlohmann::json;

namespace {
constexpr size_t kSkillFileCap = 192 * 1024;

// 内置技能索引。描述保持一句话,完整内容用 ccgsl.read_skill 按需加载。
// 来源(均 MIT 许可):
// - mc-search: https://github.com/mexiaosqwq/mc-search-skill
// - minecraft-*: https://github.com/Jahrome907/minecraft-agent-skills
struct SkillDef {
    const char* name;
    const char* description;
};
constexpr SkillDef kSkills[] = {
    {"mc-search",
     "Minecraft 内容聚合搜索(模组/整合包/光影/材质/MC百科/Modrinth/原版wiki);"
     "用户询问 Minecraft 内容时用 ccgsl.mc_search 工具,不要用通用 web 搜索。"},
    {"minecraft-bedrock-ops",
     "基岩版(BDS)服务器运维:与 Java 版差异(免 Java/UDP 19132/allowlist/行为包)、"
     "创建参数、附加包安装、常用命令;处理基岩版服务器前先读此技能。"},
    {"minecraft-server-admin",
     "搭建、运维、调优与排障 Minecraft Java 服务器(Paper/Purpur/Fabric/Forge 等);"
     "涉及启动参数、性能、权限、备份、迁移时先读此技能。"},
    {"minecraft-plugin-dev",
     "开发与调试 Paper/Bukkit 服务端插件(Java):项目结构、API 用法、构建与发布。"},
    {"minecraft-modding",
     "开发、修改、调试与迁移 NeoForge/Fabric/Forge 模组(Java):Gradle、注册表、"
     "数据生成、常见坑。"},
    {"minecraft-multiloader",
     "用 Architectury 构建同时支持 NeoForge/Fabric 的多加载器模组(单一代码库)。"},
    {"minecraft-datapack",
     "创建、编辑与调试原版数据包:函数/进度/配方/战利品表/谓词/标签等 JSON 结构。"},
    {"minecraft-commands-scripting",
     "编写与调试 Minecraft 命令/execute 链/选择器/记分板/NBT 与 RCON 指令。"},
    {"minecraft-resource-pack",
     "创建与调试资源包:pack.mcmeta、纹理、模型、方块状态、字体、音效等。"},
    {"minecraft-world-generation",
     "创建与调试世界生成:数据包维度/生物群系,或 NeoForge/Fabric 的生成 API。"},
    {"minecraft-worldedit-ops",
     "安全操作 WorldEdit:选区、区域编辑、蒙版、示意图、笔刷与常用指令。"},
    {"minecraft-essentials-ops",
     "运维 EssentialsX:配置、权限、经济、kit、传送、聊天格式等。"},
    {"minecraft-testing",
     "为模组/插件设计自动化测试:JUnit、MockBukkit、GameTest 与测试布局。"},
    {"minecraft-imagegen",
     "生成/编辑 Minecraft 位图资产:包图标、宣传图、概念纹理、缩略图、横幅。"},
    {"minecraft-ci-release",
     "配置 CI、产物发布、版本管理与发布治理(Minecraft 模组/插件项目)。"},
};
} // namespace

nlohmann::json skillIndex()
{
    nlohmann::json out = nlohmann::json::array();
    for (const auto& s : kSkills) {
        out.push_back({{"name", s.name}, {"description", s.description}});
    }
    return out;
}

std::string skillRead(const std::string& name, const std::string& file, std::string* err)
{
    const auto fail = [err](const std::string& msg) {
        if (err) {
            *err = msg;
        }
        return std::string();
    };
    static const std::regex kName(R"(^[a-z0-9][a-z0-9-]{0,63}$)");
    if (!std::regex_match(name, kName)) {
        return fail("技能名不合法: " + name);
    }
    std::string rel = file.empty() ? "SKILL.md" : file;
    // 只允许 SKILL.md 与 references/*.md,禁止 .. 穿越/绝对路径。
    const bool okFile = rel == "SKILL.md"
        || (rel.size() > 11 && rel.rfind("references/", 0) == 0
            && rel.size() >= 3 && rel.substr(rel.size() - 3) == ".md");
    if (!okFile || rel.find("..") != std::string::npos
        || rel.find('\\') != std::string::npos || rel.find('/') == 0) {
        return fail("技能文件路径不合法: " + rel);
    }
    const std::string content = readFile(dataPath("skills/" + name + "/" + rel));
    if (content.empty()) {
        return fail("技能文件不存在或为空: " + name + "/" + rel);
    }
    if (content.size() > kSkillFileCap) {
        // 按 UTF-8 字符边界截断,避免切半多字节字符产生非法字节序列。
        size_t cut = kSkillFileCap;
        while (cut > 0 && (static_cast<unsigned char>(content[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        return content.substr(0, cut) + "\n…(内容过长,已截断)";
    }
    return content;
}

} // namespace ccgsl
