/*
 * CCGSL - CoreCreateGameServerLauncher
 * Segmented parallel file downloader.
 */
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ccgsl {

class CCGSLDownloadTask
{
public:
    static CCGSLDownloadTask& instance();

    // Starts a download (cancels any active one first). Returns false on invalid args.
    // segments <= 0 reads Download.downloadThreads from the config.
    // Progress survives process restarts via <dest>.dlmeta.
    // fallbackUrl: 主源失败时自动换源重试一次(如官方源 → 加速镜像)。
    bool start(const std::string& url, const std::string& destPath, int segments = 0,
               const std::string& fallbackUrl = std::string());

    void pause();
    void resume();
    void cancel();
    bool isDownloading() const { return m_active; }
    bool isPaused() const { return m_paused; }
    double progress() const; // 0..1 (only when total is known)
    int64_t receivedBytes() const { return m_received.load(); }
    int64_t totalBytes() const { return m_total.load(); }

    using ProgressCallback = std::function<void(int64_t received, int64_t total)>;
    using FinishedCallback = std::function<void(bool ok, const std::string& error)>;
    void setProgressCallback(ProgressCallback cb) { m_progressCb = std::move(cb); }
    void setFinishedCallback(FinishedCallback cb) { m_finishedCb = std::move(cb); }
    // 其他下载方(模组/插件页)保存/还原回调用。
    ProgressCallback progressCallback() const { return m_progressCb; }
    FinishedCallback finishedCallback() const { return m_finishedCb; }

private:
    CCGSLDownloadTask() = default;
    ~CCGSLDownloadTask();

    struct Segment {
        int64_t start = 0;
        int64_t end = 0;      // inclusive; -1 = to EOF
        std::atomic<int64_t> done{ 0 };
    };

    struct SegmentRequest {
        std::string url;
        std::string partPath;
        int index = 0;
        int64_t start = 0;
        int64_t end = -1;
        std::atomic<bool>& cancelled;
        std::atomic<bool>& paused;
        Segment* seg = nullptr;
    };

    void workerMain(std::string url, std::string destPath, int segments,
                    std::string fallbackUrl, bool retried);
    void runSegment(const SegmentRequest& req);
    void emitProgress(int64_t received, int64_t total);
    // Persist / load / remove the resume metadata (<dest>.dlmeta).
    void saveMeta() const;
    void loadMeta(const std::string& destPath, int segments);
    void removeMeta() const;

    // workerMain 阶段拆分(探测/分派/合并/校验/收尾)
    // 回退源重试上下文(主源失败或异常时换源重试一次)。
    struct RetrySpec {
        std::string destPath;
        int segments = 0;
        std::string fallbackUrl;
        bool retried = false;
    };
    std::pair<int64_t, bool> probeServer(const std::string& url);
    void runSegments(const std::string& url, const std::string& destPath, int segments,
                     int64_t total, bool ranged, std::atomic<bool>& paused);
    void runSingleSegment(const std::string& url, const std::string& destPath, int64_t start,
                          int64_t end, std::atomic<bool>& paused);
    std::thread startPauseMirror(std::atomic<bool>& paused);
    void stopPauseMirror(std::thread& pauseMirror);
    void cleanupParts(const std::string& destPath);
    bool handleSegmentFailure(const RetrySpec& retry);
    void handleExceptionRetry(const RetrySpec& retry, const std::string& message,
                              std::thread& pauseMirror);
    void mergeParts(const std::string& destPath);
    bool verifyCompleteness(const std::string& destPath);
    void finishDownload(bool ok, const std::string& message);

    std::atomic<bool> m_active{ false };
    std::atomic<bool> m_paused{ false };
    std::atomic<bool> m_cancelled{ false }; // 用户取消信号(分段循环实时响应)
    std::atomic<bool> m_segmentFailed{ false };
    std::atomic<int64_t> m_total{ -1 };
    std::atomic<int64_t> m_received{ 0 };
    std::vector<std::shared_ptr<Segment>> m_segments;
    std::thread m_worker;

    // Resume metadata state (only touched by the worker thread).
    std::string m_metaPath;
    std::string m_metaUrl;
    int m_metaTotal = -1;

    ProgressCallback m_progressCb;
    FinishedCallback m_finishedCb;
};

} // namespace ccgsl

#if !defined(_WIN32)
// [macOS] 平台实现声明(实现见 platform/mac/CCGSLDownloadTask_mac.cpp)。
// 放在类外、以类引用为参数,避免平台实现动到类的私有成员布局。
namespace ccgsl {
class CCGSLDownloadTask;

/// [macOS] 平台层的分段请求:字段与类的 SegmentRequest 一一对应,但定义在
/// 类外,让平台实现不需要访问类的私有嵌套类型。
struct PlatformSegmentRequest {
    std::string url;
    std::string partPath;
    int index = 0;
    int64_t start = 0;
    int64_t end = -1;
    std::atomic<bool>* cancelled = nullptr;
    std::atomic<bool>* paused = nullptr;
    void* seg = nullptr;                  // CCGSLDownloadTask::Segment*
    int64_t resumeFrom = 0;               // 本分段已就位字节数(续传起点偏移)
    std::function<void(int64_t)> onBytes; // 每写入一块回调(累计字节)
    std::function<bool()> onSegmentFailed; // 写失败时置位(返回 true 表示已处理)
};
void platformDownloadSegment(const PlatformSegmentRequest& req, CCGSLDownloadTask& task);
std::pair<int64_t, bool> platformProbeServer(const std::string& url);
}  // namespace ccgsl
#endif
