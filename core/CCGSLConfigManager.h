/*
 * CCGSL - CoreCreateGameServerLauncher
 * Global configuration manager. Stores CCGSL/CCGSL_Config.json as
 * group -> key -> value (nlohmann::json).
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLConfigManager
{
public:
    static CCGSLConfigManager& instance();

    // Write missing default keys (first run) and (re)load the file.
    void initialize();

    std::string value(const std::string& group, const std::string& key, const std::string& defaultValue = "") const;
    bool boolValue(const std::string& group, const std::string& key, bool defaultValue = false) const;
    int intValue(const std::string& group, const std::string& key, int defaultValue = 0) const;
    double doubleValue(const std::string& group, const std::string& key, double defaultValue = 0) const;

    // Stored JSON type of a key: "string" / "boolean" / "number" / "object" / "array" / "null",
    // or "" when the key (or group) does not exist. Read-only: needed to detect a value that was
    // persisted with the WRONG type — e.g. a bool written as the string "false" by a caller whose
    // setter only accepted text. boolValue()/intValue() deliberately return the default for such a
    // value, so without this accessor the type drift is invisible on one platform and silently
    // wrong on the other.
    std::string typeOf(const std::string& group, const std::string& key) const;

    // Sets and persists; fires the change callback.
    void setValue(const std::string& group, const std::string& key, const json& value);
    void setString(const std::string& group, const std::string& key, const std::string& value);
    void setBool(const std::string& group, const std::string& key, bool value);
    void setInt(const std::string& group, const std::string& key, int value);

    void sync();

    // ---- 第 12 轮(F2b,独立审计实测的数据丢失)------------------------------------------------
    // 盘上的配置**不可解析**(JSON 语法错 / 不是对象)时,`load()` 会把它读成空对象,
    // 于是 `initialize()` 补默认键 ⇒ `save()` 把用户那份配置**整份覆盖**掉:
    // 用户自建的组/键全部丢失,而且**不产生任何备份**(审计用真二进制在 decoy 上实测:
    // `MY_CUSTOM_GROUP` 消失、`AiDirect.apiKey` 被清空、无备份文件)。
    // 现在:检测到不可解析时先记下原字节,**第一次覆盖它之前**把原字节落成
    // `<配置>.corrupt-<yyyyMMdd-HHMMSS>`(同秒冲突再加 -1/-2…),再写默认值。
    // 可解析的配置不产生任何备份("每次都备份"是噪声)。两个平台共用同一份实现,
    // 行为只在"配置本来就要被覆盖"时多一个备份文件,Windows 侧同样无害。
    static std::string lastCorruptBackupPath();

    // **只读预检**(第 12 轮 F2a):读 `configPath`(绝对路径)判断下一次 `initialize()` 会不会写盘。
    // true = 会写(文件缺失 / 空 / 不可解析 / 不是对象 / 默认键缺失 / 需要旧键迁移);
    // false = 一个字节都不会写。与真实写盘共用**同一张默认键表与同一段迁移逻辑**
    // (`seedDefaultsInto`),所以"缺键"判定不会跟真实行为走偏。
    static bool initializeWouldWriteAt(const std::string& configPath);

    // ---- 第 13 轮(H1,独立审计实测的假"不会写")-----------------------------------------------
    // 只读:**从盘上那份配置**判定 `Software.devMode` 会不会让 core init 打开日志(⇒ 写数据根)。
    // 为什么必须从盘上读:第 12 轮的预检用 `instance().boolValue("Software","devMode",false)`,
    // 而护栏在 `ccgsl_core_init` **之前**调用它 —— 那时单例还没 `load()` 过,`m_root` 是空对象,
    // 于是这个判据是**死代码**、恒为 false。审计实测:seeded decoy + `Software.devMode = true`
    // ⇒ 预检返回"不会写"、护栏放行、随后 core init 真的写出 `CCGSL/Logs/CCGSL_<日期>.log`。
    // `devMode` 是**用户可见的设置开关**(设置页「开发者模式(记录详细日志)」),这是正常用户状态。
    //
    // 口径与运行时取值路径 `boolValue("Software","devMode",false)` **逐字一致**:
    // 只有 JSON 布尔 `true` 才算开;字符串 `"true"` / 数字 / 键缺失 ⇒ false(默认值)。
    // 返回 false = **判定不出来**(文件缺失 / 读不到 / 不可解析 / 不是对象)
    // ⇒ 调用方必须按"会写"处理(fail-closed)。
    static bool devModeAt(const std::string& configPath, bool& devMode);

    // Thread-safe change notification (group, key, new value).
    void setChangeCallback(std::function<void(const std::string&, const std::string&, const json&)> cb);

private:
    CCGSLConfigManager() = default;
    void load();
    void save();
    // 覆盖前落备份(只在"盘上那份不可解析"时做过一次)。
    void backupCorruptOnce();

    json m_root = json::object();
    /// 盘上那份配置不可解析 ⇒ 原字节先存这儿,第一次 save() 之前落成 .corrupt-<ts>。
    std::string m_corruptBytes;
    bool m_corruptPending = false;
    mutable std::mutex m_mutex;
    std::function<void(const std::string&, const std::string&, const json&)> m_changeCb;
};

} // namespace ccgsl
