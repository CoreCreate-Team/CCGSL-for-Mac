#pragma once
#include "nlohmann/json.hpp"

namespace ccgsl {

// Minecraft 内容聚合搜索(mc-search 技能的原生实现):
// MC百科 + Modrinth + minecraft.wiki(EN/ZH),只读,无需用户同意。
// args: query(必填), content_type(mod/item/modpack/shader/resourcepack/
// vanilla/entity/biome/dimension,默认 mod), max_per_source(1..20,默认 5)。
nlohmann::json mcSearch(const nlohmann::json& args);

} // namespace ccgsl
