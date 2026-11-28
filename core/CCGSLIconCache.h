/*
 * CCGSL - CoreCreateGameServerLauncher
 * 图标字节内存缓存:第一次拉取后,后续卡片直接用字节同步解码,
 * 避免滚动重建卡片时的重复下载。
 * 拉取由常驻工作线程的队列执行。
 */
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace ccgsl {

class CCGSLIconCache
{
public:
    static CCGSLIconCache &instance();

    // 已缓存返回字节指针(缓存只增不减,指针稳定,调用方只读);
    // 未缓存返回 nullptr。
    const std::vector<uint8_t> *getBytes(const std::string &url);

    // 入队后台拉取(同 url 去重,支持多个等待者);完成后在 UI 线程回调 ok。
    // 失败后的冷却期内(默认 5 分钟)不再重试,直接回调失败。
    void prefetch(const std::string &url, std::function<void(bool)> done = nullptr);

    // 图片字节魔数校验(PNG/JPEG/GIF/WebP/ICO/BMP);用于过滤
    // 失败响应被误存的 HTML/空内容。
    static bool looksLikeImageData(const std::vector<uint8_t>& bytes);

private:
    CCGSLIconCache() = default;

    void workerLoop();

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::string> m_queue;
    bool m_workersStarted = false;
    std::map<std::string, std::vector<uint8_t>> m_cache;
    std::map<std::string, std::vector<std::function<void(bool)>>> m_pending;
    // 拉取失败时间戳(GetTickCount64):冷却期内不重试,避免每次渲染重复超时。
    std::map<std::string, uint64_t> m_failAt;
};

} // namespace ccgsl
