/*
 * CCGSL - CoreCreateGameServerLauncher
 * Java detector.
 */
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLJavaDetector
{
public:
    // Returns [{path, version}] with the version probed via `java -version`.
    static json detect();

    // 渐进式检测:阶段1(快速源:JAVA_HOME/注册表 64+32 位/HKCU/常见
    // 安装目录/上次持久化结果,秒级)→ 阶段2(限时约 8 秒的 A-Z 固定
    // 磁盘关键词扫描,补漏启动器自带 JRE 等非常规位置)。每阶段结束
    // 回调一次合并结果(final 标记是否最终)。在工作线程调用,回调也在
    // 工作线程发生;UI 侧需自行切线程。
    static void detectProgressive(const std::function<void(const json&, bool finalUpdate)>& onUpdate);

    // Candidate JAVA_HOME-style directories (with bin/java.exe).
    static std::vector<std::string> candidates();

    // Version guess from the path name only (fallback when probing fails).
    static std::string guessVersion(const std::string& path);

    // Run `<java> -version`, parse stderr (quote/info/version/temurin patterns).
    static std::string probeVersion(const std::string& javaExe);

    // 把新安装的 JDK 注册进持久化检测列表(下次 detect 自动包含)。
    static void registerJava(const std::string& javaExePath, const std::string& version);

    // Java 版本字符串("21.0.11"/"1.8.0_402")→ 大版本号;解析失败返回 0。
    static int majorOfVersion(const std::string& version);

    // MC 版本 → 最低 Java 大版本:26.x 年号版本需要 Java 25;
    // 1.21+ / 1.20.5+ → 21;1.18+ → 17;1.17 → 16;其余 → 8。
    static int minJavaMajorForMcVersion(const std::string& mcVersion);
    static int minJavaMajorForCoreJar(const std::string& mcVersion, const std::string& corePath);

    // 从检测到的 Java 中挑选满足 minMajor 的 java.exe 路径:首选
    // preferredJavaExe(若其版本满足);否则取满足要求的最小版本。
    // 全部不满足时返回空,outMaxMajor 回填当前检测到的最高版本号
    // (供错误提示使用)。
    static std::string pickJavaExeForMajor(int minMajor, const std::string& preferredJavaExe,
                                           int& outMaxMajor);
};

} // namespace ccgsl
