// [macOS] 平台实现 —— 分段下载与服务器能力探测(替代 core 里的 winrt 版本)。
// Windows 那份用 winrt HttpClient + HTTP Range;这里用 libcurl 等价实现,语义逐项对齐:
//   · Range: bytes=start-(end) → CURLOPT_RANGE    · 追加写 .part → fopen(partPath, "ab")(断点续传依赖它)
//   · 取消 / 暂停 → 进度回调里检查(暂停 = 阻塞等待,不中断连接) · 未知总长(end<0) → 不设 Range,流式下载
//   · 探测 probeServer → Range: bytes=0-0,206 即支持分段
#include "core/CCGSLDownloadTask.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <curl/curl.h>

#include <cctype>
#include <chrono>
#include <filesystem>
#include <cstdio>
#include <mutex>
#include <thread>

namespace ccgsl {

namespace {

struct SegmentState {
    const PlatformSegmentRequest* req = nullptr;
    FILE* file = nullptr;
    int64_t written = 0;
    std::string error;
};

size_t segmentWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* st = static_cast<SegmentState*>(userdata);
    const size_t n = size * nmemb;
    if (std::fwrite(ptr, 1, n, st->file) != n) {
        st->error = "写入失败";
        return 0;
    }
    st->written += static_cast<int64_t>(n);
    if (st->req->onBytes) {
        st->req->onBytes(static_cast<int64_t>(n));
    }
    return n;
}

int segmentProgressCb(char* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    auto* st = reinterpret_cast<SegmentState*>(clientp);
    if (st == nullptr || st->req == nullptr) {
        return 0;
    }
    if (st->req->cancelled != nullptr && st->req->cancelled->load()) {
        return 1;
    }
    // 暂停:不中断连接,原地等待(与 Windows 版的 paused 语义一致 ——
    // 中断再重连会浪费已建立的连接,慢速服务器上代价很大)。
    while (st->req->paused != nullptr && st->req->paused->load()) {
        if (st->req->cancelled != nullptr && st->req->cancelled->load()) {
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return 0;
}

}  // namespace

void platformDownloadSegment(const PlatformSegmentRequest& req, CCGSLDownloadTask& /*task*/)
{
    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    const auto isCancelled = [&req]() {
        return req.cancelled != nullptr && req.cancelled->load();
    };

// 本分段已就位的字节数:续传时由 core 从 .dlmeta 恢复后传进来。Range 起点 = start + placed ——
// 直接用 start 会把整段重新下一遍再追加到 .part 尾部,合并出的文件必然偏大、大小校验失败
// (实测:40 MB 限速流崩溃后续传 → "下载不完整(文件大小校验失败)")。
    int64_t placed = req.resumeFrom > 0 ? req.resumeFrom : 0;
    const int64_t segEnd = req.end;
    std::string lastError;

// 续传起点以 .part 的**实际大小**为准:元数据最多每秒落盘一次,崩溃点比起元数据可能多出接近 1 秒的数据量,
// 按元数据偏移续传会把这"多出来的"字节重复追加一次(合并后偏大 → 大小校验失败,实测)。
// 只有元数据确实有效(resumeFrom > 0,即地址与分段数都匹配)时才敢用文件大小当真相,否则从 0 重下。
    if (placed > 0) {
        std::error_code ec;
        const auto onDisk = std::filesystem::file_size(
            ccgsl_compat_normalizePath(req.partPath), ec);
        if (!ec && static_cast<int64_t>(onDisk) > placed) {
            placed = static_cast<int64_t>(onDisk);
        }
        if (segEnd >= 0) {
            placed = (std::min)(placed, segEnd - req.start + 1);
        }
        if (req.onBytes && placed != req.resumeFrom) {
            req.onBytes(placed - req.resumeFrom);   // 进度按真实起点修正
        }
    }

    for (int attempt = 0; attempt < 6; ++attempt) {
        if (isCancelled()) {
            return;
        }
        // 有续传进度 → 追加;没有 → 截断重写(残留的旧 .part 不能往后面接)
        FILE* out = std::fopen(ccgsl_compat_normalizePath(req.partPath).c_str(),
                               placed > 0 ? "ab" : "wb");
        if (out == nullptr) {
            CCGSL_LOG_ERROR("下载分段写入失败: " + req.partPath);
            if (req.onSegmentFailed) {
                req.onSegmentFailed();
            }
            return;
        }
        SegmentState st;
        st.req = &req;
        st.file = out;

        CURL* curl = curl_easy_init();
        if (curl == nullptr) {
            std::fclose(out);
            if (req.onSegmentFailed) {
                req.onSegmentFailed();
            }
            return;
        }

        const int64_t from = req.start + placed;
        std::string range;
        if (segEnd >= 0) {
            range = std::to_string(from) + "-" + std::to_string(segEnd);
        } else if (from > 0) {
            range = std::to_string(from) + "-";
        }

        curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 CCGSL/1.0");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, segmentWriteCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, segmentProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &st);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
        // 低速保护:10 秒内低于 1 字节/秒判定掉线(镜像站偶发挂死时能自动重试)
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        if (!range.empty()) {
            curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
        }

        const CURLcode rc = curl_easy_perform(curl);
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_cleanup(curl);
        std::fclose(out);

        if (isCancelled()) {
            return;
        }

        // 服务器忽略 Range 却发了 200(整文件):已写进去的数据位置是错的,
        // 必须把它从进度里扣掉并从 0 重来,否则合并结果必然损坏。
        if (httpCode == 200 && from > 0 && st.written > 0) {
            CCGSL_LOG_WARNING("分段 " + std::to_string(req.index)
                              + " 的续传请求被服务器忽略(HTTP 200),本段改为从头下载");
            if (req.onBytes) {
                req.onBytes(-st.written);
            }
            placed = 0;
            continue;
        }

        const bool clean = rc == CURLE_OK && (httpCode == 206 || httpCode == 200);
        placed += st.written;
        const bool complete = segEnd < 0 ? clean : (clean && req.start + placed > segEnd);
        if (complete) {
            return;
        }

        lastError = st.error.empty() ? curl_easy_strerror(rc) : st.error;
        CCGSL_LOG_WARNING("分段 " + std::to_string(req.index) + " 第 " + std::to_string(attempt + 1)
                          + " 次中断: " + lastError + "(HTTP " + std::to_string(httpCode)
                          + ",已就位 " + std::to_string(placed) + " 字节),退避重试");
        std::this_thread::sleep_for(std::chrono::milliseconds(400 * (attempt + 1)));
    }

    // 重试用尽:交给上层统一处理(退避重试 / 降级单段)
    if (req.onSegmentFailed) {
        req.onSegmentFailed();
    }
}

std::pair<int64_t, bool> platformProbeServer(const std::string& url)
{
// 用 Range: bytes=0-0 探测:206 + Content-Range: bytes 0-0/12345 → 支持分段,总长 12345;
// 200 → 服务器忽略 Range(只能单段下)。
// 注意:206 响应的 Content-Length 只是这一段的长度(1 字节),总长必须从 Content-Range 解析 ——
// 写错就会把 1 当成文件大小。
    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    struct ProbeState {
        std::string headers;
        int64_t total = -1;
        bool ranged = false;
    } st;

    const auto headerCb = [](char* buffer, size_t size, size_t nitems, void* ud) -> size_t {
        auto* s = static_cast<ProbeState*>(ud);
        const size_t n = size * nitems;
        s->headers.append(buffer, n);
        return n;
    };
    const auto writeCb = [](char*, size_t size, size_t nitems, void*) -> size_t {
        return size * nitems;   // 探测不要数据,直接丢弃
    };

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return { -1, false };
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 CCGSL/1.0");
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, +headerCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &st);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        return { -1, false };
    }

    st.ranged = httpCode == 206;
    // 解析 Content-Range: bytes 0-0/12345
    const std::string key = "content-range:";
    std::string lower = st.headers;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const size_t at = lower.find(key);
    if (at != std::string::npos) {
        const std::string line = st.headers.substr(at, st.headers.find('\n', at) - at);
        const size_t slash = line.find('/');
        if (slash != std::string::npos) {
            const std::string num = line.substr(slash + 1);
            try {
                st.total = std::stoll(num);
            } catch (...) {
                st.total = -1;
            }
        }
    }
    if (!st.ranged) {
        // 不支持分段:退回 Content-Length 当总长(200 响应的长度就是文件大小)
        const size_t clAt = lower.find("content-length:");
        if (clAt != std::string::npos) {
            const std::string line = st.headers.substr(clAt, st.headers.find('\n', clAt) - clAt);
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                try {
                    st.total = std::stoll(line.substr(colon + 1));
                } catch (...) {
                    st.total = -1;
                }
            }
        }
    }
    return { st.total, st.ranged };
}

}  // namespace ccgsl
