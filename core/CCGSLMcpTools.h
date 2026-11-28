#pragma once

// MCP tool name constants (single source of truth): registration,
// toolList declarations, kWriteTools and kMap share these names.

namespace ccgsl::mcptools {

constexpr const char* kAnalyzeServerLog = "ccgsl.analyze_server_log";
constexpr const char* kBackupServer = "ccgsl.backup_server";
constexpr const char* kBackupServerSaves = "ccgsl.backup_server_saves";
constexpr const char* kCheckJava = "ccgsl.check_java";
constexpr const char* kCheckUpdate = "ccgsl.check_update";
constexpr const char* kCreateServer = "ccgsl.create_server";
constexpr const char* kCreateSteamServer = "ccgsl.create_steam_server";
constexpr const char* kCurseforgeLookup = "ccgsl.curseforge_lookup";
constexpr const char* kDeleteServer = "ccgsl.delete_server";
constexpr const char* kDeleteServerFile = "ccgsl.delete_server_file";
constexpr const char* kDownloadCore = "ccgsl.download_core";
constexpr const char* kGetLauncherSettings = "ccgsl.get_launcher_settings";
constexpr const char* kGetServerPort = "ccgsl.get_server_port";
constexpr const char* kGetServerStatus = "ccgsl.get_server_status";
constexpr const char* kGetSteamDeployStatus = "ccgsl.get_steam_deploy_status";
constexpr const char* kInstallAddon = "ccgsl.install_addon";
constexpr const char* kInstallJava = "ccgsl.install_java";
constexpr const char* kListBedrockVersions = "ccgsl.list_bedrock_versions";
constexpr const char* kListCoreBuilds = "ccgsl.list_core_builds";
constexpr const char* kListCoreVersions = "ccgsl.list_core_versions";
constexpr const char* kListCores = "ccgsl.list_cores";
constexpr const char* kListInstalledAddons = "ccgsl.list_installed_addons";
constexpr const char* kListScheduledTasks = "ccgsl.list_scheduled_tasks";
constexpr const char* kListServerFiles = "ccgsl.list_server_files";
constexpr const char* kListServers = "ccgsl.list_servers";
constexpr const char* kListSkills = "ccgsl.list_skills";
constexpr const char* kListSteamGames = "ccgsl.list_steam_games";
constexpr const char* kMcSearch = "ccgsl.mc_search";
constexpr const char* kMoveServerFile = "ccgsl.move_server_file";
constexpr const char* kReadServerFile = "ccgsl.read_server_file";
constexpr const char* kReadServerLog = "ccgsl.read_server_log";
constexpr const char* kReadServerProperties = "ccgsl.read_server_properties";
constexpr const char* kReadSkill = "ccgsl.read_skill";
constexpr const char* kRecommendAddons = "ccgsl.recommend_addons";
constexpr const char* kRecommendCore = "ccgsl.recommend_core";
constexpr const char* kSearchAddons = "ccgsl.search_addons";
constexpr const char* kSendServerCommand = "ccgsl.send_server_command";
constexpr const char* kStartServer = "ccgsl.start_server";
constexpr const char* kStopServer = "ccgsl.stop_server";
constexpr const char* kUpdateLauncherSettings = "ccgsl.update_launcher_settings";
constexpr const char* kUpdateScheduledTasks = "ccgsl.update_scheduled_tasks";
constexpr const char* kUpdateServer = "ccgsl.update_server";
constexpr const char* kUpdateServerSettings = "ccgsl.update_server_settings";
constexpr const char* kWriteServerFile = "ccgsl.write_server_file";

} // namespace ccgsl::mcptools
