/*
 * CCGSL - CoreCreateGameServerLauncher
 * 带重试 + sha1 校验的文件下载的唯一实现。
 */
#pragma once

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <wincrypt.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#else
// [macOS] 传输用 libcurl(SDK 自带),SHA1 用 CommonCrypto(系统框架)——
// 两者都是系统自带,不引入第三方依赖。
#include <CommonCrypto/CommonDigest.h>
#include <curl/curl.h>

#include <cstdio>
#include <mutex>
#endif

namespace ccgsl {

struct HttpFileSpec {
    std::string url;
    std::string target;      // 目标文件路径(父目录自动创建)
    std::string sha1;        // 可选:非空时下载后校验(失败重试)
    std::string displayName; // 进度日志显示名
    int retries = 3;
    std::chrono::milliseconds requestTimeout{ 30000 }; // 响应头超时
    std::chrono::milliseconds readTimeout{ 60000 };    // 单次 256KB 读取超时
    // 慢启动检测:slowStartSeconds 秒内收到不足 slowStartBytes 字节判定过慢。
    // 两个值任一 <=0 表示关闭检测。
    int slowStartSeconds = 0;
    int64_t slowStartBytes = 0;
    // 停滞检测(窗口内平均速率):见下面的 DownloadStallDetector。两个值任一 <=0
    // 关闭检测;默认开启(T=20s / R=16 KiB/s),因为"能不能下完"取决于平均速率,
    // 而不是"有没有字节在动"。
    int stallWindowSeconds = 20;
    int64_t stallMinBytesPerSec = 16 * 1024;
    int stallGraceWindows = 1;                         // 前 N 个窗口只观察(容忍慢启动)
    std::function<bool()> cancel;                      // 返回 true 取消(取消不重试)
    std::function<void(int64_t, int64_t)> progress;    // received, total(total<0 未知)
    std::function<void(const std::string&)> log;       // 可选:节流进度/重试日志
};

// ============ 下载停滞检测:窗口内平均速率 ============
//
// 旧实现只靠 CURLOPT_LOW_SPEED_LIMIT=1(字节/秒)+ CURLOPT_LOW_SPEED_TIME=readTimeout:
// 只要有 ~1 B/s 就永不触发,而 readTimeout 常被设成 15 分钟(JDK 下载)—— 实测
// NeoForge 的 server.jar 卡在 1.6–2.7 KB/s 一直爬:CURLOPT_LOW_SPEED_* 全程不响,
// 只能等外层 1800 秒超时(用户看到的就是"下载卡住不动")。
//
// 新判定:每 T 秒结算一个窗口,窗口内平均速率 < R 即判「连接过慢」→ 中止本次传输,
// 由上层删掉半成品并重试(重试是**新连接**,实测新连接可达 651 KB/s,而那条慢连接
// 只有 2.6 KB/s —— 早失败早重试才可能下完)。
//
// 取值理由:
//   · R = 16 KiB/s(128 kbit/s):比实测的卡死速率(1.6–2.7 KB/s)高 6~10 倍,
//     又远低于任何可用宽带的实际吞吐,不误杀"慢但健康"的连接;
//   · T = 20 s:足够长,单次抖动/GC 停顿不会误判;足够短,真卡死最多浪费 ~40 s;
//   · 前 graceWindows(默认 1)个窗口只观察不判定:容忍 DNS/TLS/服务端预热;
//   · 剩余量不足一个窗口的阈值字节时不判定:别为了最后一点数据反复重下。
// 判定逻辑不依赖 libcurl,便于单测(见 tests/http_stall_test.cpp 的速率序列断言)。
struct DownloadStallDetector {
    int windowSeconds = 0;
    int64_t minBytesPerSecond = 0;
    int graceWindows = 1;

    std::chrono::steady_clock::time_point windowStart{};
    int64_t windowBytes = 0;
    int windowsSeen = 0;
    bool started = false;
    int64_t lastWindowRate = -1;   // 最近一个窗口的实测平均速率(字节/秒;-1 = 还没结算)

    bool enabled() const { return windowSeconds > 0 && minBytesPerSecond > 0; }

    void reset()
    {
        started = false;
        windowsSeen = 0;
        windowBytes = 0;
        lastWindowRate = -1;
    }

    // 每个进度回调调用一次;返回 true 表示"窗口内平均速率过低"→ 应中止本次传输。
    // received = 已接收总字节,total = 总大小(<0 未知)。
    bool observe(std::chrono::steady_clock::time_point now, int64_t received, int64_t total)
    {
        if (!enabled()) {
            return false;
        }
        if (!started) {
            // 传输刚开始:记下起点,别拿"还没开始收数据"的这段时间算速率。
            started = true;
            windowStart = now;
            windowBytes = received;
            return false;
        }
        const auto elapsed = now - windowStart;
        if (elapsed < std::chrono::seconds(windowSeconds)) {
            return false;
        }
        const int64_t delta = received - windowBytes;   // 本窗口收到的字节
        const double secs = std::chrono::duration<double>(elapsed).count();
        lastWindowRate = secs > 0 ? static_cast<int64_t>(static_cast<double>(delta) / secs) : 0;
        windowStart = now;
        windowBytes = received;
        ++windowsSeen;

        if (delta >= minBytesPerSecond * windowSeconds) {
            return false;               // 速率达标(用整数比较,避免浮点边界)
        }
        if (windowsSeen <= graceWindows) {
            return false;               // 慢启动宽限:前几个窗口只观察
        }
        if (total > 0 && total - received <= minBytesPerSecond * windowSeconds) {
            return false;               // 只剩不到一个窗口的量,让它跑完
        }
        return true;
    }
};

// 速率转人话日志(整数 KB/s,避免 %.1f 的浮点格式化)。
inline std::string rateText(int64_t bytesPerSec)
{
    if (bytesPerSec < 0) {
        return "未知";
    }
    if (bytesPerSec >= 1024 * 1024) {
        return std::to_string(bytesPerSec / 1024 / 1024) + " MB/s";
    }
    return std::to_string((bytesPerSec + 512) / 1024) + " KB/s";
}

#if !defined(_WIN32)
// [macOS] 用 CommonCrypto 算 SHA-1(与 Windows 的 wincrypt 结果一致)
inline std::string sha1HexMac(const unsigned char* digest, size_t len)
{
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 0x0F]);
    }
    return out;
}
#endif

inline std::string sha1Hex(const std::string& data)
{
#if defined(_WIN32)
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        return std::string();
    }
    if (!CryptCreateHash(prov, CALG_SHA1, 0, 0, &hash)) {
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    if (!CryptHashData(hash, reinterpret_cast<const BYTE*>(data.data()),
                       static_cast<DWORD>(data.size()), 0)) {
        CryptDestroyHash(hash);
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    DWORD len = 0;
    DWORD sizeLen = sizeof(len);
    CryptGetHashParam(hash, HP_HASHVAL, nullptr, &len, 0);
    std::vector<BYTE> buf(len);
    std::string hex;
    if (CryptGetHashParam(hash, HP_HASHVAL, buf.data(), &len, 0)) {
        static const char* kHex = "0123456789abcdef";
        hex.reserve(len * 2);
        for (DWORD i = 0; i < len; ++i) {
            hex.push_back(kHex[buf[i] >> 4]);
            hex.push_back(kHex[buf[i] & 0xF]);
        }
    }
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);
    (void)sizeLen;
    return hex;
}

// 宽路径安全的文件写/关(见 CCGSLFileUtils.h 的 file_write/file_close)。
#else
    // [macOS] CommonCrypto:一次算完(数据已在内存里;大文件走 fileSha1 的分块版本)
    unsigned char digest[CC_SHA1_DIGEST_LENGTH] = {};
    CC_SHA1(data.data(), static_cast<CC_LONG>(data.size()), digest);
    return sha1HexMac(digest, CC_SHA1_DIGEST_LENGTH);
#endif
}

inline std::string fileSha1(const std::string& path)
{
#if defined(_WIN32)
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8ToWide(path).c_str(), L"rb") != 0 || f == nullptr) {
        return std::string();
    }
    std::string data;
    char buf[256 * 1024];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        data.append(buf, n);
    }
    file_close(f);
    return sha1Hex(data);
}
#else
    // [macOS] 分块计算:服务端核心/整合包动辄数百 MB,整体读进内存会直接吃掉几 GB。
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return std::string();
    }
    CC_SHA1_CTX ctx;
    CC_SHA1_Init(&ctx);
    std::vector<char> buf(256 * 1024);
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
        CC_SHA1_Update(&ctx, buf.data(), static_cast<CC_LONG>(n));
    }
    std::fclose(f);
    unsigned char digest[CC_SHA1_DIGEST_LENGTH] = {};
    CC_SHA1_Final(digest, &ctx);
    return sha1HexMac(digest, CC_SHA1_DIGEST_LENGTH);
#endif
}

#if !defined(_WIN32)
// ============ [macOS] libcurl 传输实现 ============
//
// 与 Windows 分支逐项对齐的语义:
//   · 取消(spec.cancel)在进度回调里检查 → 返回非 0 让 curl 中止
//   · 慢启动检测:slowStartSeconds 内没收到 slowStartBytes 判"速度过慢"
//   · 停滞检测:窗口内平均速率低于 stallMinBytesPerSec 判"速度过慢"(可重试)
//   · 读取停滞兜底:CURLOPT_LOW_SPEED_*(完全不动时的最后一道闸)
//   · 进度节流 100ms、日志每 10MB(与 Windows 相同)
//   · 失败不留半成品(由调用方统一 removeTarget)
struct MacTransferState {
    const HttpFileSpec* spec = nullptr;
    FILE* file = nullptr;
    int64_t received = 0;
    int64_t total = -1;
    int64_t lastReport = 0;
    std::chrono::steady_clock::time_point started;
    std::chrono::steady_clock::time_point lastProgress;
    DownloadStallDetector stall;
    bool cancelled = false;
    bool slow = false;
    bool writeFailed = false;
};

inline size_t macCurlWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* st = static_cast<MacTransferState*>(userdata);
    const size_t n = size * nmemb;
    if (std::fwrite(ptr, 1, n, st->file) != n) {
        st->writeFailed = true;
        return 0;   // 返回 0 = 让 curl 报错中止
    }
    st->received += static_cast<int64_t>(n);
    if (st->spec->log && st->received - st->lastReport >= 10 * 1024 * 1024) {
        st->lastReport = st->received;
        st->spec->log("下载中: " + std::to_string(st->received / 1048576) + " MB"
                      + (st->total > 0 ? " / " + std::to_string(st->total / 1048576) + " MB" : ""));
    }
    return n;
}

inline int macCurlProgressCb(char* clientp, curl_off_t dltotal, curl_off_t dlnow,
                             curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
{
    auto* st = reinterpret_cast<MacTransferState*>(clientp);
    if (st == nullptr) {
        return 0;
    }
    if (st->spec->cancel && st->spec->cancel()) {
        st->cancelled = true;
        return 1;   // 中止
    }
    if (dltotal > 0) {
        st->total = static_cast<int64_t>(dltotal);
    } else if (dlnow > 0) {
        st->received = static_cast<int64_t>(dlnow);
    }
    const auto now = std::chrono::steady_clock::now();
    if (st->spec->slowStartSeconds > 0 && st->spec->slowStartBytes > 0
        && st->received < st->spec->slowStartBytes
        && now - st->started > std::chrono::seconds(st->spec->slowStartSeconds)) {
        st->slow = true;
        return 1;   // 慢启动判定:中止
    }
    // 停滞检测:窗口内平均速率过低 → 中止并可重试。放在进度回调里(而不是只靠
    // CURLOPT_LOW_SPEED_*)才能表达"窗口平均 + 慢启动宽限 + 剩余量不足就不杀"。
    if (st->stall.observe(now, st->received, st->total)) {
        st->slow = true;
        return 1;
    }
    // curl 在传输开始时会先回调几次 0/-1(还不知道总大小),跳过以免刷空进度
    if (st->received == 0 && st->total <= 0) {
        return 0;
    }
    if (st->spec->progress && now - st->lastProgress >= std::chrono::milliseconds(100)) {
        st->lastProgress = now;
        st->spec->progress(st->received, st->total);
    }
    return 0;
}

/// 单次传输(不含重试与校验,那些由 httpDownloadFile 统一处理)。
inline bool httpTransferOnceMac(const HttpFileSpec& spec, std::string& err)
{
    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    FILE* file = std::fopen(spec.target.c_str(), "wb");
    if (file == nullptr) {
        err = "无法写入文件: " + spec.target;
        return false;
    }
    MacTransferState st;
    st.spec = &spec;
    st.file = file;
    st.started = std::chrono::steady_clock::now();
    st.lastProgress = st.started;
    st.stall.windowSeconds = spec.stallWindowSeconds;
    st.stall.minBytesPerSecond = spec.stallMinBytesPerSec;
    st.stall.graceWindows = spec.stallGraceWindows;

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        std::fclose(file);
        err = "curl 初始化失败";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, spec.url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(spec.requestTimeout.count()));
    // 读取停滞兜底:慢速爬行由上面的窗口检测负责(它能表达平均速率/宽限/剩余量),
    // 这里只兜底"完全不动"—— 此时进度回调可能压根不再触发,窗口检测也就无从结算。
    // 阈值 1 B/s + 上限 60 秒(原来直接把 readTimeout 当 LOW_SPEED_TIME,JDK 下载
    // 就是 15 分钟,配合 1 B/s 等于永不触发)。
    const int64_t stallSeconds = std::max<int64_t>(
        1, std::min<int64_t>(spec.readTimeout.count() / 1000, 60));
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(stallSeconds));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 CCGSL/1.0");
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, macCurlProgressCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &st);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, macCurlWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    // 证书校验保持开启 —— 下载的是要执行的 jar,关掉校验等于给中间人开门。
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    std::fclose(file);

    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        if (st.cancelled) {
            err = "用户取消";
        } else if (st.slow) {
            // 把实测速率写进错误里:重试日志(以及 AI 分析)才有据可查 ——
            // "下载速度过慢(窗口 20 秒内平均 3 KB/s,低于 16 KB/s)"。
            err = "下载速度过慢";
            if (st.stall.lastWindowRate >= 0 && st.stall.enabled()) {
                err += "(窗口 " + std::to_string(st.stall.windowSeconds) + " 秒内平均 "
                     + rateText(st.stall.lastWindowRate) + ",低于 "
                     + rateText(st.stall.minBytesPerSecond) + ")";
            }
        } else {
            err = "已中止";
        }
        return false;
    }
    if (rc == CURLE_OPERATION_TIMEDOUT) {
        err = "下载超时";
        return false;
    }
    if (rc != CURLE_OK) {
        err = st.writeFailed ? ("无法写入文件: " + spec.target)
                             : (std::string("网络错误: ") + curl_easy_strerror(rc));
        return false;
    }
    if (httpCode >= 400) {
        err = "HTTP " + std::to_string(httpCode);
        return false;
    }
    if (spec.progress) {
        spec.progress(st.received, st.total > 0 ? st.total : st.received);
    }
    return true;
}
#endif

// 阻塞下载(在调用方的工作线程上运行)。成功返回 true;
// 失败时 err 给出原因,并已删除半成品目标文件。
inline bool httpDownloadFile(const HttpFileSpec& spec, std::string* err)
{
    const auto fail = [err](const std::string& m) {
        if (err) {
            *err = m;
        }
    };
    const auto urlBasename = [](const std::string& u) {
        std::string p = u;
        const size_t q = p.find('?');
        if (q != std::string::npos) {
            p = p.substr(0, q);
        }
        const size_t s = p.find_last_of('/');
        return s == std::string::npos ? p : p.substr(s + 1);
    };
    const auto removeTarget = [&spec]() {
        std::error_code e2;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(spec.target)), e2);
    };
    const auto note = [&spec](const std::string& line) {
        if (spec.log) {
            spec.log(line);
        }
    };

    for (int attempt = 0; attempt < spec.retries; ++attempt) {
        if (spec.cancel && spec.cancel()) {
            fail("用户取消");
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(utf8ToWide(spec.target)).parent_path(), ec);

        bool ok = false;
        std::string eMsg;
#if defined(_WIN32)
        try {
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL/1.0");
            // 必须用 ResponseHeadersRead:默认完成语义会等整个响应体
            // 下载完才返回,大文件必然触发超时。
            winrt::Windows::Web::Http::HttpRequestMessage msg;
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
            msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(spec.url)));
            auto async = client.SendRequestAsync(
                msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
            if (async.wait_for(spec.requestTimeout)
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                async.Cancel();
                eMsg = "请求超时";
            } else {
                const auto response = async.GetResults();
                if (!response.IsSuccessStatusCode()) {
                    eMsg = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
                } else {
                    // 宽路径直开(不能用 std::ofstream:MSVC 会把宽路径按 ANSI
                    // 代码页转窄,路径含 emoji 等字符时抛 "No mapping for the
                    // Unicode character exists in the target multi-byte code page")。
                    FILE* file = nullptr;
                    errno_t foErr = _wfopen_s(&file, utf8ToWide(spec.target).c_str(), L"wb");
                    if (foErr != 0 || file == nullptr) {
                        eMsg = "无法写入文件: " + spec.target;
                    } else {
                        auto streamAsync = response.Content().ReadAsInputStreamAsync();
                        if (streamAsync.wait_for(std::chrono::seconds(30))
                            != winrt::Windows::Foundation::AsyncStatus::Completed) {
                            streamAsync.Cancel();
                            eMsg = "读取超时";
                        } else {
                            const auto stream = streamAsync.GetResults();
                            int64_t total = -1;
                            if (const auto len = response.Content().Headers().ContentLength()) {
                                total = len.Value();
                            }
                            int64_t received = 0;
                            int64_t lastReport = 0;
                            const auto streamStart = std::chrono::steady_clock::now();
                            auto lastProgress = std::chrono::steady_clock::now();
                            winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
                            winrt::Windows::Foundation::IAsyncOperationWithProgress<
                                winrt::Windows::Storage::Streams::IBuffer, uint32_t> read{ nullptr };
                            bool readTimeout = false;
                            bool slow = false;
                            for (;;) {
                                if (spec.cancel && spec.cancel()) {
                                    if (read) {
                                        read.Cancel();
                                    }
                                    eMsg = "用户取消";
                                    break;
                                }
                                // 慢启动检测(按调用方配置)。
                                if (spec.slowStartSeconds > 0 && spec.slowStartBytes > 0
                                    && received < spec.slowStartBytes
                                    && std::chrono::steady_clock::now() - streamStart
                                           > std::chrono::seconds(spec.slowStartSeconds)) {
                                    slow = true;
                                    if (read) {
                                        read.Cancel();
                                    }
                                    break;
                                }
                                read = stream.ReadAsync(
                                    buffer, buffer.Capacity(),
                                    winrt::Windows::Storage::Streams::InputStreamOptions::None);
                                if (read.wait_for(spec.readTimeout)
                                    != winrt::Windows::Foundation::AsyncStatus::Completed) {
                                    read.Cancel();
                                    readTimeout = true;
                                    break;
                                }
                                const auto buf = read.GetResults();
                                read = nullptr;
                                if (buf.Length() == 0) {
                                    break;
                                }
                                file_write(file, reinterpret_cast<const char*>(buf.data()), buf.Length());
                                received += buf.Length();
                                // 进度回报节流(~100ms 一次),避免密集刷 UI。
                                if (spec.progress
                                    && (std::chrono::steady_clock::now() - lastProgress
                                            >= std::chrono::milliseconds(100)
                                        || (total > 0 && received == total))) {
                                    lastProgress = std::chrono::steady_clock::now();
                                    spec.progress(received, total);
                                }
                                if (spec.log && received - lastReport >= 10 * 1024 * 1024) {
                                    lastReport = received;
                                    spec.log("下载 " + urlBasename(spec.url) + ": "
                                             + std::to_string(received / 1048576) + " MB"
                                             + (total > 0
                                                    ? " / " + std::to_string(total / 1048576) + " MB"
                                                    : ""));
                                }
                            }
                            file_close(file);
                            file = nullptr;
                            const bool cancelled = spec.cancel && spec.cancel();
                            ok = !readTimeout && !slow && !cancelled;
                            if (readTimeout) {
                                eMsg = "下载超时";
                            } else if (slow) {
                                eMsg = "下载速度过慢";
                            } else if (cancelled) {
                                eMsg = "用户取消";
                            } else if (spec.progress) {
                                spec.progress(received, total);
                            }
                        }
                    }
                }
            }
        } catch (const std::exception& e) {
            eMsg = e.what();
        }
#else
        // [macOS] libcurl 传输(取消/超时/慢启动/进度语义见 httpTransferOnceMac)
        ok = httpTransferOnceMac(spec, eMsg);
#endif

        if (!ok) {
            fail(eMsg);
            removeTarget();
            if (spec.cancel && spec.cancel()) {
                return false; // 取消不重试
            }
            if (attempt < spec.retries - 1) {
                note(std::string("下载失败(第 ") + std::to_string(attempt + 1) + "/"
                     + std::to_string(spec.retries) + " 次): " + eMsg + ";2 秒后重试…");
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }
            return false;
        }
        if (!spec.sha1.empty() && fileSha1(spec.target) != spec.sha1) {
            fail("校验和不匹配");
            removeTarget();
            if (attempt < spec.retries - 1) {
                note("校验和不匹配,2 秒后重试…");
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }
            return false;
        }
        return true;
    }
    return false;
}

} // namespace ccgsl
