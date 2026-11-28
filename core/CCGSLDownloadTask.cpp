#include "pch.h"
#include "CCGSLDownloadTask.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ccgsl {

using json = nlohmann::json;

CCGSLDownloadTask& CCGSLDownloadTask::instance()
{
    static CCGSLDownloadTask task;
    return task;
}

// [macOS] 静态对象析构时的收尾:必须 cancel + join,否则 m_worker 仍是 joinable,
// std::thread 的析构函数会直接调用 std::terminate —— 实测表现为"核心下载完成后
// 退出进程 = SIGABRT / libc++abi: terminating"。
// Windows 端因为退出走 ExitProcess(不做静态析构)没暴露这个问题,但隐患相同:
// 任何以正常 return / exit() 结束的路径都会踩到。
CCGSLDownloadTask::~CCGSLDownloadTask()
{
    m_cancelled = true;
    m_paused = false;
    if (m_worker.joinable()) {
        // 取消标志在分段循环与 libcurl 进度回调里都会被检查,所以这里能很快返回。
        m_worker.join();
    }
}

bool CCGSLDownloadTask::start(const std::string& url, const std::string& destPath, int segments,
                              const std::string& fallbackUrl)
{
    cancel();
    if (url.empty() || destPath.empty()) {
        return false;
    }
    if (segments <= 0) {
        // segments = cfg.downloadThreads (default 16).
        segments = CCGSLConfigManager::instance().intValue("Download", "downloadThreads", 16);
        if (segments <= 0) {
            segments = 16;
        }
    }
    m_cancelled = false;
    m_active = true;
    m_paused = false;
    m_total = -1;
    m_received = 0;
    m_segmentFailed = false;
    m_worker = std::thread([this, url, destPath, segments, fallbackUrl]() {
        try {
            workerMain(url, destPath, segments, fallbackUrl, false);
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("下载线程异常: " + std::string(e.what()));
            m_active = false;
            if (m_finishedCb) {
                m_finishedCb(false, e.what());
            }
        } catch (...) {
            CCGSL_LOG_ERROR("下载线程未知异常");
            m_active = false;
            if (m_finishedCb) {
                m_finishedCb(false, "unknown");
            }
        }
    });
    return true;
}

void CCGSLDownloadTask::pause()
{
    m_paused = true;
}

void CCGSLDownloadTask::resume()
{
    m_paused = false;
}

void CCGSLDownloadTask::cancel()
{
    if (!m_active && !m_worker.joinable()) {
        return;
    }
    // 分段循环实时检查 m_cancelled,设置后各分段在下一个 256KB 块边界
    // 立即退出,join 只需等待毫秒级的收尾(清理 .part 临时文件 + 回调)。
    m_cancelled = true;
    m_active = false; // signals the worker to abort
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

double CCGSLDownloadTask::progress() const
{
    const int64_t total = m_total.load();
    if (total <= 0) {
        return 0.0;
    }
    return static_cast<double>(m_received.load()) / static_cast<double>(total);
}

void CCGSLDownloadTask::emitProgress(int64_t received, int64_t total)
{
    m_received = received;
    m_total = total;
    if (m_progressCb) {
        m_progressCb(received, total);
    }
}

void CCGSLDownloadTask::saveMeta() const
{
    if (m_metaPath.empty()) {
        return;
    }
    json meta;
    meta["url"] = m_metaUrl;
    meta["total"] = m_metaTotal;
    json done = json::array();
    for (const auto& s : m_segments) {
        done.push_back(s->done.load());
    }
    meta["done"] = done;
    writeFile(m_metaPath, meta.dump());
}

void CCGSLDownloadTask::loadMeta(const std::string& destPath, int segments)
{
    m_metaPath = destPath + ".dlmeta";
    const std::string content = readFile(m_metaPath);
    if (content.empty()) {
        return;
    }
    try {
        const json meta = json::parse(content);
        if (!meta.is_object() || !meta.contains("done") || !meta["done"].is_array()) {
            return;
        }
        const std::string url = meta.value("url", "");
        if (!url.empty() && url != m_metaUrl) {
            // Different source: stale metadata must not be reused.
            removeMeta();
            return;
        }
        const int64_t metaTotal = meta.value("total", -1);
        if (metaTotal > 0 && metaTotal != m_metaTotal) {
            removeMeta();
            return;
        }
        const auto& done = meta["done"];
        if (static_cast<int>(done.size()) != static_cast<int>(m_segments.size())) {
            removeMeta();
            return;
        }
        for (size_t i = 0; i < m_segments.size(); ++i) {
            if (done[i].is_number_integer()) {
                const int64_t segLen = m_segments[i]->end < 0
                                           ? INT64_MAX
                                           : m_segments[i]->end - m_segments[i]->start + 1;
                const int64_t d = (std::min)(done[i].get<int64_t>(), segLen);
                if (d > 0) {
                    m_segments[i]->done = d;
                    CCGSL_LOG_INFO("下载续传: 分段 " + std::to_string(i) + " 已恢复 "
                                   + std::to_string(d) + " 字节");
                }
            }
        }
    } catch (...) {
    }
}

void CCGSLDownloadTask::removeMeta() const
{
    if (m_metaPath.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(m_metaPath)), ec);
}

// [macOS] 分段下载:Windows 版用 winrt HttpClient + Range 头;macOS 版走
// platform/mac 的 libcurl 实现(platformDownloadSegment),语义一致:
// 从 start 起写 partPath、支持暂停/取消、支持未知总长的流式下载。
#if defined(_WIN32)
void CCGSLDownloadTask::runSegment(const SegmentRequest& req)
{
    const std::string& url = req.url;
    const std::string& partPath = req.partPath;
    const int64_t start = req.start;
    const int64_t end = req.end;
    std::atomic<bool>& cancelled = req.cancelled;
    std::atomic<bool>& paused = req.paused;
    Segment* seg = req.seg;
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL/1.0");

        FILE* out = nullptr;
        // 宽路径直开(路径含 emoji 等字符时窄路径按 ANSI 代码页会写错文件)。
        if (_wfopen_s(&out, utf8ToWide(partPath).c_str(), L"ab") != 0 || out == nullptr) {
            CCGSL_LOG_ERROR("下载分段写入失败: " + partPath);
            m_segmentFailed = true;
            return;
        }
        int64_t current = start + seg->done.load();
        // 元数据落盘节流:最多每秒一次(避免每 256KB 都写盘)。
        auto lastMetaSave = std::chrono::steady_clock::now();

        while (!cancelled && (end < 0 || current <= end)) {
            if (paused) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            winrt::Windows::Web::Http::HttpRequestMessage msg;
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
            msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            const std::wstring range = L"bytes=" + std::to_wstring(current) + L"-"
                                       + (end < 0 ? L"" : std::to_wstring(end));
            msg.Headers().Append(L"Range", range);

            const auto op = client.SendRequestAsync(msg);
            if (m_cancelled) {
                break;
            }
            // 请求带超时:取消/网络挂死不得无限阻塞本分段。
            if (op.wait_for(std::chrono::seconds(8))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                try { op.Cancel(); }
                catch (const std::exception& e) {
                    // 取消失败不能静默:调用方会以为已取消,而任务其实还在跑。只记录,不抛出去(语义与原 catch(...){} 一致)。
                    CCGSL_LOG_WARNING(std::string("下载取消失败(请求超时): ") + e.what());
                }
                catch (...) {
                    CCGSL_LOG_WARNING("下载取消失败(请求超时): 未知异常");
                }
                if (m_cancelled) {
                    break;
                }
                m_segmentFailed = true; // hard failure: the whole download must fail
                return;
            }
            const auto response = op.GetResults();
            if (response.StatusCode() != winrt::Windows::Web::Http::HttpStatusCode::PartialContent
                && response.StatusCode() != winrt::Windows::Web::Http::HttpStatusCode::Ok) {
                CCGSL_LOG_ERROR("下载分段 HTTP 错误: " + std::to_string(static_cast<int>(response.StatusCode())));
                m_segmentFailed = true; // hard failure: the whole download must fail
                return;
            }
            // A 200 at a non-zero offset means the server ignored Range and is
            // sending the whole file: writing it at the segment offset would
            // corrupt the output, so abort this segment.
            if (response.StatusCode() == winrt::Windows::Web::Http::HttpStatusCode::Ok && current > 0) {
                CCGSL_LOG_ERROR("服务器忽略了 Range 请求，分段下载中止");
                m_segmentFailed = true;
                return;
            }
            const auto streamOp = response.Content().ReadAsInputStreamAsync();
            if (m_cancelled) {
                break;
            }
            if (streamOp.wait_for(std::chrono::seconds(8))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                try { streamOp.Cancel(); }
                catch (const std::exception& e) {
                    // 同上:流取消失败也要留痕,否则只看到"下载停了"看不出原因。
                    CCGSL_LOG_WARNING(std::string("下载取消失败(响应流超时): ") + e.what());
                }
                catch (...) {
                    CCGSL_LOG_WARNING("下载取消失败(响应流超时): 未知异常");
                }
                break;
            }
            auto stream = streamOp.GetResults();
            winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
            for (;;) {
                if (m_cancelled) {
                    break;
                }
                while (m_paused && !m_cancelled) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (m_cancelled) {
                    break;
                }
                const auto rop = stream.ReadAsync(buffer, buffer.Capacity(),
                                                  winrt::Windows::Storage::Streams::InputStreamOptions::None);
                // 读取带超时:取消后阻塞读也必须尽快返回。
                if (m_cancelled) {
                    break;
                }
                if (rop.wait_for(std::chrono::seconds(8))
                    != winrt::Windows::Foundation::AsyncStatus::Completed) {
                    try { rop.Cancel(); }
                    catch (const std::exception& e) {
                        CCGSL_LOG_WARNING(std::string("下载取消失败(读取超时): ") + e.what());
                    }
                    catch (...) {
                        CCGSL_LOG_WARNING("下载取消失败(读取超时): 未知异常");
                    }
                    break;
                }
                const auto read = rop.GetResults();
                if (read.Length() == 0) {
                    break;
                }
                file_write(out, reinterpret_cast<const char*>(read.data()), read.Length());
                current += read.Length();
                seg->done += read.Length();
                const auto nowSave = std::chrono::steady_clock::now();
                if (nowSave - lastMetaSave > std::chrono::seconds(1)) {
                    lastMetaSave = nowSave;
                    saveMeta(); // crash-safe resume metadata
                }
                int64_t received = 0;
                int64_t agg = 0;
                for (const auto& s : m_segments) {
                    agg += s->done.load();
                }
                received = agg;
                const int64_t total = m_total.load();
                if (m_progressCb) {
                    m_progressCb(received, total);
                }
            }
            break; // single pass per segment
        }
        file_close(out);
    } catch (const winrt::hresult_error& e) {
        CCGSL_LOG_ERROR("下载分段失败 (hr=0x" + [&]() {
            char buf[16];
            snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(e.code()));
            return std::string(buf);
        }() + "): " + winrt::to_string(e.message()));
        m_segmentFailed = true;
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR(std::string("下载分段失败: ") + e.what());
        m_segmentFailed = true;
    } catch (...) {
        CCGSL_LOG_ERROR("下载分段失败: 未知异常");
        m_segmentFailed = true;
    }
}

#else
void CCGSLDownloadTask::runSegment(const SegmentRequest& req)
{
    PlatformSegmentRequest preq;
    preq.url = req.url;
    preq.partPath = req.partPath;
    preq.index = req.index;
    preq.start = req.start;
    preq.end = req.end;
    preq.cancelled = &req.cancelled;
    preq.paused = &req.paused;
    preq.seg = req.seg;
    preq.resumeFrom = req.seg != nullptr ? req.seg->done.load() : 0;
    // [macOS] 分段进度累计 + 上报。Windows 分支在读取循环里自己算聚合值再回调;
    // 非 Windows 分支的读取循环在 platform/mac 里,拿不到 m_segments,所以把
    // "累加 + 聚合 + 回调" 放在这里 —— 否则进度回调永不触发,界面进度条不动
    // (实测:43 MB 下载全程收到 0 / -1)。
    preq.onBytes = [this, seg = req.seg](int64_t n) {
        if (seg != nullptr) {
            seg->done.fetch_add(n);
        }
        int64_t agg = 0;
        for (const auto& s : m_segments) {
            agg += s->done.load();
        }
        emitProgress(agg, m_total.load());
        // [macOS] 崩溃可续传:分段进度定期落盘。Windows 分支在读取循环里
        // saveMeta();非 Windows 分支的循环在 platform/mac,所以在这里做,
        // 否则 .dlmeta 永不生成 —— 崩溃后 .part 还在也没人知道下到哪儿了。
        const auto now = std::chrono::steady_clock::now();
        static std::mutex metaMutex;
        static std::chrono::steady_clock::time_point lastSave{};
        std::lock_guard<std::mutex> lock(metaMutex);
        if (lastSave.time_since_epoch().count() == 0
            || now - lastSave > std::chrono::seconds(1)) {
            lastSave = now;
            saveMeta();
        }
    };
    preq.onSegmentFailed = [this]() {
        m_segmentFailed = true;
        return true;
    };
    platformDownloadSegment(preq, *this);
}
#endif

void CCGSLDownloadTask::workerMain(std::string url, std::string destPath, int segments,
                                   std::string fallbackUrl, bool retried)
{
    std::atomic<bool> paused{ false };
    m_metaUrl = url;
    m_metaTotal = -1;
    const RetrySpec retry{ destPath, segments, fallbackUrl, retried };
    std::thread pauseMirror = startPauseMirror(paused);

    try {
        const auto [total, ranged] = probeServer(url);
        if (m_cancelled) {
            // 探测期间被取消:尚未创建任何 .part 文件,直接收尾。
            stopPauseMirror(pauseMirror);
            finishDownload(false, "cancelled");
            return;
        }
        runSegments(url, destPath, segments, total, ranged, paused);
        // Release the pause mirror BEFORE joining: it only exits once
        // m_active is false (the normal completion path would otherwise
        // deadlock here forever — "stuck at 100%").
        const bool wasActive = m_active.load();
        stopPauseMirror(pauseMirror);
        if (!wasActive) {
            cleanupParts(destPath);
            finishDownload(false, "cancelled");
            return;
        }
        if (m_segmentFailed.load()) {
            cleanupParts(destPath);
            if (!handleSegmentFailure(retry)) {
                finishDownload(false, "下载失败：服务器返回错误或连接中断，请重试或更换下载源");
            }
            return;
        }
        mergeParts(destPath);
        if (!verifyCompleteness(destPath)) return;
        removeMeta();
        finishDownload(true, "");
    } catch (const std::exception& e) {
        handleExceptionRetry(retry, e.what(), pauseMirror);
    }
    m_active = false;
}


} // namespace ccgsl
