/*
 * CCGSL - CoreCreateGameServerLauncher
 * 整合包转服务端引擎。
 */
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

// 整合包清单元信息(manifest.json / modrinth.index.json 解析结果)。
struct ModpackMeta {
    std::string kind;         // "curseforge" | "modrinth"
    std::string packName;
    std::string mcVersion;
    std::string loaderType;   // forge | neoforge | fabric
    std::string loaderVersion;
    std::string overridesDir;
};

class CCGSLModpackConverter {
public:
    static CCGSLModpackConverter& instance();

    // 退出前必须把工作线程收干净(见 .cpp 里的注释):否则 std::thread 析构
    // 会因为 joinable 而 std::terminate。
    ~CCGSLModpackConverter();

    void startConversion(const std::string& zipPath, const std::string& mode,
                         const std::string& desiredName); // mode 固定 "server";重入时忽略
    void cancel();                                        // 取消当前任务
    bool active() const;
    double percent() const;            // -1 = 不确定
    std::string statusText() const;
    std::string logBuffer() const;
    bool succeeded() const;
    std::string errorText() const;
    std::string installPath() const;   // 完成后 = CCGSL/ConvertTemp/<packName>
    std::string modpackName() const;
    std::string loaderType() const;    // forge|neoforge|fabric
    std::string mcVersion() const;
    std::string mode() const;

    using FinishCallback = std::function<void(bool ok, const std::string& error)>;
    void setFinishCallback(FinishCallback cb); // 工作线程回调

private:
    CCGSLModpackConverter() = default;

    void runPipeline(const std::string& zipPath, const std::string& mode);
    // runPipeline 阶段拆分(每阶段失败时已调用 finish 并返回 false)
    bool phaseValidate(const std::string& zipPath, std::string& sourceZip, std::string& stagingZip);
    bool phaseManifest(std::string& sourceZip, std::string& manifestText, std::string& kind,
                       std::string& tmpMrpack);
    bool phaseParse(const std::string& kind, const std::string& manifestText,
                    const std::string& sourceZip, ModpackMeta& meta, json& cfFiles, json& mrFiles);
    void phaseWorkDir(const std::string& workDir);
    bool phaseOverrides(const std::string& sourceZip, const std::string& workDir,
                        const std::string& overridesDir);
    bool phaseDownloadMods(const ModpackMeta& meta, const json& cfFiles, const json& mrFiles,
                           const std::string& workDir);
    bool phaseFilterMods(const std::string& workDir);
    bool phaseCoreAndLoader(const ModpackMeta& meta, const std::string& workDir);
    bool installFabricLoader(const ModpackMeta& meta, const std::string& workDir,
                             const std::string& javaExe);
    bool installForgeLoader(const ModpackMeta& meta, const std::string& workDir,
                            const std::string& javaExe);
    void finish(bool ok, const std::string& error);
    void log(const std::string& msg);
    void setStatus(double percent, const std::string& status);

    std::thread m_worker;
    std::atomic<bool> m_active{ false };
    std::atomic<bool> m_cancel{ false };
    std::atomic<bool> m_success{ false };
    mutable std::mutex m_mutex;
    std::string m_log, m_status, m_error, m_installPath, m_modpackName, m_loader,
        m_mcVersion, m_mode;
    double m_percent = -1.0;
    FinishCallback m_finishCb;
};

} // namespace ccgsl
