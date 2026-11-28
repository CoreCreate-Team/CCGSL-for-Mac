/*
 * CCGSL - CoreCreateGameServerLauncher
 * 导入服务端文件夹:自动识别核心/模组/插件/Java 版本/配置文件。
 * 导入后不复制文件、不写入用户文件夹,CCGSL 只记录目录并代为管理
 * 启动/关闭/快捷终端。检测结果返回 JSON,供 UI 与无头自测
 * (--dev-import-folder)共用。
 */
#pragma once

#include "nlohmann/json.hpp"

#include <string>

namespace ccgsl {

// 检测一个已存在的服务端文件夹。返回
// { ok, exists, error?, folder_name, core_file, core_type, mc_version,
//   mods, plugins, has_properties, java_need, java_path, scripts:[...], bats:[...] }
//
// ok / exists 是两件事,调用方必须分开看:
//   * exists=false —— 文件夹本身不存在,无解,只能报错;
//   * ok=false 且 exists=true —— 文件夹在,但根目录没有可识别的核心 jar。
//     它可能就是"非 MC 的服务端/程序",只能用文件夹内的脚本启动,因此这里
//     仍然返回 folder_name / scripts / has_properties,让 UI 与无头自测能够按
//     精简功能(概览 + 快捷终端)导入 —— 与 Linux 版同一口径。
nlohmann::json detectServerFolder(const std::string& dir);

// 判定 detectServerFolder 的返回是否指向一个 Minecraft 服务端。
//
// 规则与 Linux 版 server.IsMcServerFolder 保持一致:不看"文件夹里有没有 jar"
// (任何 Java 程序都有 jar),而看 MC 专有的痕迹 ——
//   * 识别得出的核心类型(paper/purpur/fabric/forge/...)
//   * 从核心文件名解析出的 MC 版本号
//   * server.properties
//   * mods/ 或 plugins/ 目录里有内容
// 命中任意一条即为 MC 服务端。
bool isMcServerDetect(const nlohmann::json& det);

// 这台服务器是否应当提供完整的 MC 功能页
// (编辑配置文件 / 计划任务 / 错误分析 / 服务器设置)。
//
// 非 custom 类型(paper/forge/基岩/Steam 等)天然按各自规则给全;
// custom(脚本启动方式)看导入时落下的 extra_data.mc_server —— 脚本方式并不等于
// "不是 MC",整合包与服主自带的 start.sh 后面往往就是 MC 服务端,应当保留完整功能。
// 旧记录没有该标记时,按外部目录里的 MC 痕迹兜底判断(只做少量 stat/列目录,
// 不调用 detectServerFolder:那个会顺带全盘探测 Java,放在窗口构造里太贵)。
bool serverConfigHasMcFeatures(const nlohmann::json& cfg);

// 导入闸门:判断一份识别结果能不能按指定的启动方式导入。
// UI 的「创建并导入」按钮(AppSelfTest.cpp)与无头自测共用这一个函数,
// 避免两边判据各写一份、日后漂移(桌面版与 Linux 版的导入口径必须一致)。
//
// batFile 非空 = 「使用文件夹内的 .bat 脚本」启动方式;为空 = 「CCGSL 启动命令」。
//
// 返回**机器可读标记**(不是给用户看的文案 —— 文案由调用方翻译后回显,
// 无头自测直接断言标记,也就不会因为中文在 GBK 控制台里乱码而无法判读):
//   ""         允许导入
//   "no-folder" 文件夹不存在 / 识别没跑过 —— 无解,必须报错
//   "no-core"   命令模式但没有可用的核心 jar —— 应改用脚本启动方式
std::string folderImportGate(const nlohmann::json& det, const std::string& batFile);

// 导入服务端文件夹(外部控制器模式,不复制、不写入用户文件夹):
// - input.core_file_name 为 bat 时:custom_kind=bat 托管,启动走脚本;
// - 否则为 CCGSL 启动命令模式:CCGSL 直接按检测出的核心/Java/内存启动。
// 两种模式都把 external_dir 记录进 CCGSL 配置,启动/停止/终端全部
// 指向用户原目录;CCGSL 只保存自己的元数据(serverconfig/<name>/)。
// 返回空串表示成功,否则为中文错误信息。
std::string importServerFolder(const std::string& srcDir, const std::string& name,
                               const nlohmann::json& input);

} // namespace ccgsl
