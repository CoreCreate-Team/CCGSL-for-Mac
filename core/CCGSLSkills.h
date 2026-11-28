#pragma once
#include <string>
#include "nlohmann/json.hpp"

namespace ccgsl {

// 内置技能索引(名称+一句话用途,编译期常量;完整内容运行时按需从
// skills/ 目录读取,避免把所有技能文本塞进每条请求)。
nlohmann::json skillIndex();

// 读取技能文件:dataPath("skills/<name>/<file>")。
// 只允许 SKILL.md 与 references/*.md;name/file 经白名单清洗(无路径穿越)。
// 失败时 *err 非空且返回空串。内容上限 192KB(单文件)。
std::string skillRead(const std::string& name, const std::string& file, std::string* err);

} // namespace ccgsl
