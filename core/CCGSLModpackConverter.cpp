/*
 * CCGSL - CoreCreateGameServerLauncher
 * 整合包转服务端引擎。
 */
#include "pch.h"
#include "CCGSLModpackConverter.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFabricInstaller.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLZipUtils.h"
#if !defined(_WIN32)
#include "core/CCGSLSyncHttp.h"   // [macOS] 同步 HTTP(libcurl 实现)
#endif

#include "nlohmann/json.hpp"

extern "C" {
#include "minizip/unzip.h"
}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace ccgsl {

using json = nlohmann::json;

CCGSLModpackConverter::~CCGSLModpackConverter()
{
    // 退出时绝不能留下 joinable 的线程:std::thread 的析构遇到 joinable 会直接
    // 调 std::terminate —— 实测"整合包导入失败后退出"就是在 __cxa_finalize_ranges
    // 里 terminated(Windows 端同一份代码也有这个隐患)。
    m_cancel = true;
    if (m_worker.joinable()) {
        if (m_worker.get_id() == std::this_thread::get_id()) {
            m_worker.detach();   // 在自己线程里销毁自己:只能 detach
        } else {
            m_worker.join();
        }
    }
}

CCGSLModpackConverter& CCGSLModpackConverter::instance()
{
    // 故意用"永不析构"的单例:进程退出阶段(静态析构)去 join 工作线程会带来
    // 不可控的等待与顺序问题;这里让对象活到进程结束,由操作系统回收。
    static CCGSLModpackConverter* converter = new CCGSLModpackConverter();
    return *converter;
}

void CCGSLModpackConverter::startConversion(const std::string& zipPath, const std::string& mode,
                                            const std::string& desiredName)
{
    (void)desiredName;
    if (m_active.exchange(true)) {
        return; // 重入时忽略
    }
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_cancel = false;
    m_success = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_percent = -1.0;
        m_status = "准备中…";
        m_log.clear();
        m_error.clear();
        m_installPath.clear();
        m_modpackName.clear();
        m_loader.clear();
        m_mcVersion.clear();
        m_mode = mode;
    }
    const std::string path = zipPath;
    const std::string m = mode;
    m_worker = std::thread([this, path, m]() {
#if defined(_WIN32)
        // winrt 单元初始化只在 Windows 上需要
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
#endif
        try {
            runPipeline(path, m);
        } catch (const std::exception& e) {
            finish(false, std::string("转换异常: ") + e.what());
        } catch (...) {
            finish(false, "转换异常(未知错误)");
        }
    });
}

void CCGSLModpackConverter::cancel()
{
    m_cancel = true;
}

bool CCGSLModpackConverter::active() const
{
    return m_active.load();
}

double CCGSLModpackConverter::percent() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_percent;
}

std::string CCGSLModpackConverter::statusText() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status;
}

std::string CCGSLModpackConverter::logBuffer() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_log;
}

bool CCGSLModpackConverter::succeeded() const
{
    return m_success.load();
}

std::string CCGSLModpackConverter::errorText() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_error;
}

std::string CCGSLModpackConverter::installPath() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_installPath;
}

std::string CCGSLModpackConverter::modpackName() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_modpackName;
}

std::string CCGSLModpackConverter::loaderType() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_loader;
}

std::string CCGSLModpackConverter::mcVersion() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_mcVersion;
}

std::string CCGSLModpackConverter::mode() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_mode;
}

void CCGSLModpackConverter::setFinishCallback(FinishCallback cb)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_finishCb = std::move(cb);
}

void CCGSLModpackConverter::log(const std::string& msg)
{
    CCGSL_LOG_INFO("[转换] " + msg);
    std::lock_guard<std::mutex> lk(m_mutex);
    m_log += "[转换] " + msg + "\n";
    if (m_log.size() > 64 * 1024) {
        m_log = m_log.substr(m_log.size() - 64 * 1024);
    }
}

void CCGSLModpackConverter::setStatus(double percent, const std::string& status)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_percent = percent;
    m_status = status;
}

void CCGSLModpackConverter::finish(bool ok, const std::string& error)
{
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_error = error;
        m_success = ok;
        if (ok) {
            m_percent = 100.0;
            m_status = "转换完成";
        } else {
            m_status = "转换失败";
        }
    }
    m_active = false;
    FinishCallback cb;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        cb = m_finishCb;
    }
    if (cb) {
        cb(ok, error);
    }
}



} // namespace ccgsl
