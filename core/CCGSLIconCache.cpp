#include "pch.h"
#include "CCGSLIconCache.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"
#include "ui/AppBus.h"

#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

namespace ccgsl {

namespace {

// 磁盘缓存(应用数据目录,随交付排除):再次打开页面时图标秒出。
std::string iconCacheDir()
{
    return "CCGSL/Cache/icons";
}

// 拉取失败冷却:5 分钟内不再重试同一 URL(网络不通/镜像无此图标时,
// 避免每次页面渲染都排队 + 打超时告警)。
constexpr uint64_t kFailCooldownMs = 5 * 60 * 1000;

uint64_t fnv1a64(const std::string& s)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string cachePathFor(const std::string& url)
{
    std::ostringstream oss;
    oss << iconCacheDir() << "/" << std::hex << fnv1a64(url) << ".bin";
    return oss.str();
}

} // namespace

bool CCGSLIconCache::looksLikeImageData(const std::vector<uint8_t>& bytes)
{
    const auto* p = bytes.data();
    const size_t n = bytes.size();
    if (n < 8 || p == nullptr) {
        return false;
    }
    // PNG
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
        return true;
    }
    // JPEG
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) {
        return true;
    }
    // GIF
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8') {
        return true;
    }
    // WebP (RIFF....WEBP)
    if (p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F'
        && n >= 12 && p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') {
        return true;
    }
    // ICO
    if (p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01 && p[3] == 0x00) {
        return true;
    }
    // BMP
    if (p[0] == 'B' && p[1] == 'M') {
        return true;
    }
    return false;
}

CCGSLIconCache &CCGSLIconCache::instance()
{
    static CCGSLIconCache inst;
    return inst;
}

const std::vector<uint8_t> *CCGSLIconCache::getBytes(const std::string &url)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_cache.find(url);
    return it == m_cache.end() ? nullptr : &it->second;
}

void CCGSLIconCache::prefetch(const std::string &url, std::function<void(bool)> done)
{
    if (url.empty()) {
        if (done) {
            AppBus::instance().dispatch([done]() { done(false); });
        }
        return;
    }
    bool startWorkers = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cache.count(url)) {
            if (done) {
                AppBus::instance().dispatch([done]() { done(true); });
            }
            return;
        }
        // 失败冷却:短时间内的重复渲染不再重试同一 URL。
        const auto failIt = m_failAt.find(url);
        if (failIt != m_failAt.end()
            && GetTickCount64() - failIt->second < kFailCooldownMs) {
            if (done) {
                AppBus::instance().dispatch([done]() { done(false); });
            }
            return;
        }
        const bool inflight = m_pending.count(url) != 0;
        if (done) {
            m_pending[url].push_back(done);
        }
        if (inflight) {
            return; // 已有同 url 拉取在进行,加入等待队列即可。
        }
        m_queue.push_back(url);
        if (!m_workersStarted) {
            m_workersStarted = true;
            startWorkers = true;
        }
    }
    if (startWorkers) {
        for (int i = 0; i < 8; ++i) {
            std::thread([this]() { workerLoop(); }).detach();
        }
    }
    m_cv.notify_one();
}

void CCGSLIconCache::workerLoop()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    winrt::Windows::Web::Http::HttpClient client;
    try {
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL/1.0");
    } catch (...) {
    }
    for (;;) {
        std::string url;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return !m_queue.empty(); });
            url = m_queue.front();
            m_queue.pop_front();
        }
        std::vector<uint8_t> bytes;
        bool networkOk = false;
        try {
            // 单请求超时(10s):挂死的请求不得占住工作线程,
            // 否则整个图标队列被卡住(表现为图标很慢/骨架不消失)。
            const auto op = client.GetBufferAsync(
                winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            if (op.wait_for(std::chrono::seconds(10)) == winrt::Windows::Foundation::AsyncStatus::Completed) {
                const auto buf = op.GetResults();
                if (buf && buf.Length() > 0 && buf.Length() <= 8 * 1024 * 1024) {
                    bytes.assign(buf.data(), buf.data() + buf.Length());
                    // 校验图片魔数:镜像对不存在的图标可能返回 HTML 错误页,
                    // 不能把这类内容当图标缓存/解码。
                    networkOk = looksLikeImageData(bytes);
                    if (!networkOk) {
                        bytes.clear();
                        CCGSL_LOG_WARNING("iconcache: not an image (skipped) " + url);
                    }
                }
            } else {
                try {
                    op.Cancel();
                } catch (...) {
                }
                CCGSL_LOG_WARNING("iconcache: fetch timeout " + url);
            }
        } catch (...) {
        }
        if (!networkOk) {
            // 网络失败/超时:回退磁盘缓存(上次成功拉取的内容)。
            // 缓存同样验魔数:旧版本可能把 HTML 错误页当图标存盘,
            // 这类字节不能进内存缓存,否则又会走 WIC 解码告警。
            try {
                const std::string cached = readFile(cachePathFor(url));
                if (!cached.empty()) {
                    std::vector<uint8_t> tmp(cached.begin(), cached.end());
                    if (looksLikeImageData(tmp)) {
                        bytes = std::move(tmp);
                    } else {
                        CCGSL_LOG_WARNING("iconcache: disk cache not an image (skipped) " + url);
                    }
                }
            } catch (...) {
            }
        } else {
            // 写入磁盘缓存(限量,失败静默)。
            try {
                std::error_code ec;
                // 缓存目录是 UTF-8:转宽 path 再建/遍历(直接传 std::string
                // 会按 CP_ACP 解释,中文安装目录下缓存永远写不进去)。
                std::filesystem::create_directories(fsPath(iconCacheDir()), ec);
                size_t count = 0;
                for (const auto& e : std::filesystem::directory_iterator(fsPath(iconCacheDir()), ec)) {
                    if (ec) {
                        break;
                    }
                    ++count;
                    if (count > 400) {
                        break;
                    }
                }
                if (!ec && count <= 400) {
                    writeFile(cachePathFor(url), std::string(bytes.begin(), bytes.end()));
                }
            } catch (...) {
            }
        }
        std::vector<std::function<void(bool)>> pending;
        const bool ok = !bytes.empty();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (ok) {
                m_cache[url] = std::move(bytes);
                m_failAt.erase(url);
            } else {
                // 记录失败时间:冷却期内不再重试(渲染重入也不会刷屏)。
                m_failAt[url] = GetTickCount64();
            }
            auto it = m_pending.find(url);
            if (it != m_pending.end()) {
                pending = std::move(it->second);
                m_pending.erase(it);
            }
        }
        if (!ok) {
            CCGSL_LOG_WARNING("iconcache: fetch failed " + url);
        }
        for (auto &cb : pending) {
            AppBus::instance().dispatch([cb = std::move(cb), ok]() { cb(ok); });
        }
    }
}

} // namespace ccgsl
