/*
 * CCGSL - CoreCreateGameServerLauncher
 * egg/SteamIcons 资源仓库服务:Gitee 远程拉取 + 内存缓存,不进行本地存储。
 *   raw 地址:   https://gitee.com/shanghai-xinchuang-and-network/ccgsl-egg/raw/master/<path>
 *   目录清单:   https://gitee.com/api/v5/repos/.../contents/<dir>(公开仓库免鉴权)
 */
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace ccgsl {

class CCGSLAssetRepo
{
public:
    friend bool assetRepoWaitReady(int timeoutMs);
    friend bool assetRepoWaitIcons(int timeoutMs);

    static CCGSLAssetRepo& instance();

    static std::string rawBase();
    static std::string rawUrl(const std::string& path);
    static std::string apiContentsUrl(const std::string& dir);

    // 幂等后台加载(eggs + SteamIcons 清单 + 全部 egg JSON);失败 60s 后可重试。
    void ensureLoaded();
    bool ready() const;
    // 强制重新拉取:丢弃内存缓存并立即后台重载(「刷新」按钮)。
    // 加载中调用会被忽略;加载完成后 ready 回调照常触发。
    void reload();

    // ---- 进入页面时从仓库抓取 ----
    //
    // 与 reload() 的区别:**不清空现有数据**。抓到新的就整体换上来,抓不到(断网 /
    // 仓库改结构 / 被墙)就原样保留现有列表 —— 页面因此永远不会因为一次失败的刷新
    // 变成空白,而「当前显示的是缓存」这件事由 status() 如实报给界面(不静默用旧数据)。
    //
    // 返回 true = 这次真的发起了网络抓取;false = 被**合并或去抖**挡掉了
    // (已经有一次抓取在飞,或距上次抓取不足 refreshDebounceMs())—— 界面据此
    // 避免"每次进页面都并发发一堆请求"。
    bool refreshAsync();
    /// 去抖窗口(毫秒)。同一窗口内重复进页面只发一次请求。
    static long long refreshDebounceMs();

    /// 资源仓库的**可显示状态**(界面横幅 / 自检断言都用它,与内部字段同源)。
    struct Status {
        bool ready = false;            // 内存里有没有可用的 egg 集合
        bool fetching = false;         // 后台正在抓
        bool fromCache = false;        // 当前这份是磁盘缓存(不是刚从网络拉的)
        int lastFetchOk = -1;          // 1=上次抓成功 / 0=上次抓失败 / -1=还没抓过
        std::string lastError;         // 上次失败原因(给用户看的原始信息)
        std::string lastFetchAt;       // 上次抓取完成时间(ISO8601,本地时区)
        long long cacheAgeSeconds = 0; // 当前这份缓存的年龄(秒)
        long long msSinceFetch = -1;   // 距上次抓取完成的毫秒(-1 = 从没抓过)
        size_t eggCount = 0;           // 去重后的 egg 总数(全平台并集)
        size_t macEggCount = 0;        // 其中**适用于 macOS** 的数量(平台列表里的)
        std::string platform;          // 平台目录名(默认 macos)
        std::string source;            // 实际读到的清单路径(证据)
        bool platformListFound = false;// 是否真的读到了平台列表(eggs/<平台>/ 那份)
    };
    Status status() const;

    /// 这个 egg 文件名是否在**平台列表**(eggs/<平台>/)里 —— 决定 Steam 页
    /// 是否把它当作"适用于 macOS 的款"。
    /// 平台列表没读到(上游删了 macos/ 目录、退回旧扁平结构)时返回 true:
    /// 退化成"不做平台过滤",与旧行为一致(不会把列表清空)。
    bool isPlatformApplicable(const std::string& fileName) const;

    /// 平台目录名(默认 "macos";可用 CCGSL_EGG_PLATFORM 覆盖,自检用)。
    static std::string platformName();

    // egg 文本(内存缓存);未加载/不存在返回空。
    std::string eggText(const std::string& fileName) const;
    // egg 文件名清单(已排序)。
    std::vector<std::string> eggNames() const;
    // 候选图标文件名里第一个存在于仓库的 → raw URL;否则空。
    std::string iconUrl(const std::vector<std::string>& candidates) const;
    // 图标清单不可用(API 目录接口被限流/403、清单文件拉取失败)时,
    // 按固定命名规则猜测 raw 地址:SteamIcons/<key>.jpg(key 为 egg
    // 文件名 stem)。文件可能不存在(404),由图标缓存拉取失败容错。
    std::string guessIconUrl(const std::string& key) const;
    /// 图标清单文件名(SteamIcons/ 下的真实文件,如 egg-102.jpg)
    std::vector<std::string> iconNames() const;
    /// 图标的**本地缓存路径**(<数据根>/CCGSL/eggcache/images/<file>);
    /// 文件不存在时返回空串。界面读本地文件即可,不用再联网。
    std::string iconLocalPath(const std::string& fileName) const;
    /// [macOS] 非 Steam 款(MC 服务端核心)的图标本地路径:入参是 egg 文件 stem
    /// (如 egg-paper),映射与图片都在 fetchIcons 里准备。没有对应图时返回空串。
    std::string coreIconLocalPath(const std::string& eggStem) const;
    /// 按规则取图标:key = egg 文件 stem(如 egg-102)或内置款 key(如 valheim)。
    /// 返回本地缓存路径(有)或远端 raw 地址(没有)。
    std::string iconLocalOrRemote(const std::string& key) const;

    using ReadyCallback = std::function<void()>;
    void setReadyCallback(ReadyCallback cb);
    // 加载失败回调(UI 层据此回退到内置列表,避免骨架屏永久停留)。
    void setFailedCallback(ReadyCallback cb);

private:
    CCGSLAssetRepo() = default;

    void load();

    // 平台实现(macOS:platform/mac/CCGSLAssetRepo_mac.cpp)需要用到这几样:
    // 本地缓存装载 / 网络抓取 / 缓存年龄判断。
    size_t loadFromCache();
    void fetchFromNetwork();
    void fetchEggsLegacy(const std::vector<std::string>& files);
    void fetchIcons();
    /// 平台标记落盘 / 读回(缓存目录里一个**非 .json** 的旁文件,不会被当 egg 读回来)
    void savePlatformMarks() const;
    size_t loadPlatformMarks();

    mutable std::mutex m_mutex;
    std::atomic<bool> m_loaded{ false };
    std::atomic<bool> m_loading{ false };
    std::map<std::string, std::string> m_eggs;  // fileName → json 文本
    std::map<std::string, std::string> m_icons; // fileName → raw URL
    /// 平台列表(eggs/<平台>/)里的 egg 文件名集合。**与 m_eggs 同源同批抓取**:
    /// 抓的时候先按文件名去重合并成 m_eggs(同一份文件只留一条,绝不重复计数),
    /// 再用这个集合记录"哪些适用于 macOS"。
    std::set<std::string> m_platformEggs;
    bool m_platformListFound = false; // 平台列表这一份是否真的读到了
    std::string m_source;             // 实际读到的清单路径(证据,界面/自检都显示它)
    std::string m_legacyDir = "eggs"; // 逐文件回退路径的目录(优先 eggs/<平台>/)
    long long m_cacheAgeSeconds = 0;  // 缓存年龄(秒);用于"过期就顺手刷新"
    // 抓取状态(界面横幅与自检断言读它)
    int m_lastFetchOk = -1;           // 1=成功 / 0=失败 / -1=还没抓过
    std::string m_lastError;
    std::string m_lastFetchAt;
    long long m_lastFetchMs = 0;      // steady_clock 毫秒(完成时刻)
    std::atomic<bool> m_fetching{ false };
    /// [macOS] 非 Steam 款(MC 服务端核心)的图标:egg 文件 stem → 图片缓存文件名
    /// (如 egg-paper → core-PAPER.png)。来源是创云镜像 /api/v1/types 的 icon 字段,
    /// 由 platform/mac 的 fetchIcons() 抓取并落盘到 images/ 下 —— 仓库 SteamIcons/
    /// 里只有 Steam 款的头图,非 Steam egg 的图只能从镜像补。
    /// 注意:Steam 页现在按桌面端规则把非 Steam egg 整个过滤掉了(core 的规则 1),
    /// 所以这些图标**当前不在任何页面上显示**;保留是因为它属于"资源仓库能拿到哪些图"
    /// 的一部分(题目要求把能拿到的图都抓下来),也便于将来做"全部 egg"的视图。
    std::map<std::string, std::string> m_coreIconsByEgg;
    ReadyCallback m_readyCb;
    ReadyCallback m_failedCb;
    long long m_lastAttemptMs = 0; // 上次加载尝试(节流重试)
    std::atomic<bool> m_iconsFetched{ false }; // 图标清单与图片是否已抓完
    bool m_fromCache = false;      // 这一份是本地缓存装进来的还是刚拉的
};

} // namespace ccgsl
