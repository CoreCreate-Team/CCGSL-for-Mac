# CCGSL 内置技能库

本目录存放随 CCGSL 软件分发的 Minecraft 技能知识库,供内置 AI 通过
`ccgsl.list_skills` / `ccgsl.read_skill` 只读工具按需加载。
所有技能均为只读知识(完整说明 + 参考文档),不含可执行脚本;
AI 依据技能内容执行任何写操作时,仍必须走操作卡让用户同意。

## 技能来源

| 技能 | 来源仓库 | 许可 |
|------|---------|------|
| mc-search | https://github.com/mexiaosqwq/mc-search-skill | MIT |
| minecraft-ci-release, minecraft-commands-scripting, minecraft-datapack, minecraft-essentials-ops, minecraft-imagegen, minecraft-modding, minecraft-multiloader, minecraft-plugin-dev, minecraft-resource-pack, minecraft-server-admin, minecraft-testing, minecraft-world-generation, minecraft-worldedit-ops | https://github.com/Jahrome907/minecraft-agent-skills | MIT |

## 说明

- 每个技能目录保留 `SKILL.md`(技能定义)与 `references/`(参考文档);
  原仓库中的 Python/JS 脚本与测试文件未随附。
- `mc-search` 的搜索能力由 CCGSL 内置 MCP 工具 `ccgsl.mc_search`
  以原生 C++ 实现(MC百科 + Modrinth + minecraft.wiki EN/ZH),不依赖 Python。
- 上游技能更新时,按上述结构同步 SKILL.md 与 references 即可。
