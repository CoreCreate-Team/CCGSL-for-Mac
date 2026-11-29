/*
 * CCGSL for macOS —— C ABI 桥(Swift 侧只认这个头)。
 *
 * 为什么是 C ABI 而不是直接把 C++ 暴露给 Swift:Swift 能调 C,调 C++ 要靠
 * C++ 互操作(受限于 Swift 版本与编译器行为)。用一层纯 C 接口把核心包起来,
 * 桥那头怎么写 C++ 都行,Swift 侧永远只看见函数 + 字符串,最稳。
 */
#ifndef CCGSLCORE_BRIDGE_H
#define CCGSLCORE_BRIDGE_H

#include "CCGSLInstanceLock.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 核心版本号(直接来自仓库 core/CCGSLVersionGenerated.h,构建脚本自动递增的那份)
const char *ccgsl_core_version(void);

/// 版本比较:来自仓库 core/CCGSLVersion.h 的 compareVersion(更新功能用的同一份实现)
/// 返回 -1 / 0 / 1
int ccgsl_core_compare_versions(const char *a, const char *b);

const char *ccgsl_core_source_root(void);

long long ccgsl_core_uptime_ms(void);

/// UTF-8 ⇄ UTF-16 往返自测(返回 0 表示一致;wchar_t 2/4 字节差异的哨兵)
int ccgsl_core_utf_roundtrip_selftest(const char *utf8);

/// 初始化核心:切工作目录到数据根、建目录、读配置。数据根为空时用 ~/Library/Application Support/CCGSL。
/// 返回 0 成功,非 0 失败(调用 ccgsl_last_error 取原因)。
/// 注意:core 里大量路径是相对路径(与 Windows 端"工作目录=exe目录"一致),
/// 所以这一步必须最先做,且全进程只做一次。
int ccgsl_core_init(const char *dataRoot);
/// Start the server-task worker after normal application initialization and instance registration.
void ccgsl_scheduler_start(void);

/// **只读预检**(第 12 轮):下一次 `ccgsl_core_init(NULL)` 会不会往数据根写任何东西?
/// 0 = 一个字节都不会写;1 = 会写(或说不清)。判定与 core init 的写盘条件逐条对齐
/// (运行目录是否齐全 / 遗留迁移源 / 服务器列表 / 配置默认键 / 开发模式日志)。
/// 护栏用它给"预检档"那四条自检(`--dump-servers` / `--errcheck` / `--space-check-test` /
/// `--forge-progress-race-test`)开一条**有证明**的放行路:证不出不写就照旧拒绝。
/// 本函数只做 is_directory / fileExists / readFile / json::parse,**自己不写任何字节**。
int ccgsl_core_init_would_write(void);

/// 最近一次"配置不可解析、已在覆盖前备份原字节"的备份文件路径(空串 = 没发生过)。
/// 前端启动时读一次并如实报给用户(原来这种配置会被**静默**换成默认值,用户键全丢)。
const char *ccgsl_config_corrupt_backup_path(void);

const char *ccgsl_core_data_root(void);
const char *ccgsl_server_dir(const char *name);
const char *ccgsl_server_delete(const char *name);
const char *ccgsl_server_force_kill(const char *name);
const char *ccgsl_server_config_json(const char *name);
/// Returns an empty string on success, otherwise a recipe validation message.
const char *ccgsl_cloud_recipe_validate(const char *bytes, unsigned long length);
/// Derives a data-only recipe from local server configuration and verified artifact facts.
const char *ccgsl_cloud_recipe_capture(const char *configJSON, const char *entriesJSON,
                                      const char *mode, const char *coreSha256, const char *coreMD5,
                                      long long coreBytes, const char *javaVersion);

const char *ccgsl_core_logo_path(const char *coreName, const char *serverType);
const char *ccgsl_core_logo_key(const char *coreName, const char *serverType);
const char *ccgsl_detect_server_folder(const char *dir);
int ccgsl_is_mc_server(const char *detJson);
const char *ccgsl_zip_root_jars(const char *zipPath);
const char *ccgsl_detect_core_type(const char *corePath);
const char *ccgsl_server_validate(const char *inputJson);
const char *ccgsl_extract_zip(const char *zipPath, const char *destDir);
const char *ccgsl_import_server_folder(const char *srcDir, const char *name, const char *inputJson);
const char *ccgsl_folder_import_gate(const char *detJson, const char *scriptFile);
const char *ccgsl_mc_search(const char *argsJson);
const char *ccgsl_skills_json(void);
const char *ccgsl_skill_read(const char *name, const char *file);
int ccgsl_seed_skills(const char *bundleSkillsDir);
const char *ccgsl_modpack_start(const char *zipPath, const char *desiredName);
void ccgsl_modpack_cancel(void);
int ccgsl_modpack_active(void);
int ccgsl_modpack_succeeded(void);
double ccgsl_modpack_percent(void);
const char *ccgsl_modpack_status(void);
const char *ccgsl_modpack_log(void);
const char *ccgsl_modpack_error(void);
const char *ccgsl_modpack_install_path(void);
const char *ccgsl_modpack_name(void);
const char *ccgsl_modpack_loader(void);
const char *ccgsl_forge_inspect(const char *installerPath);
// 预装包(镜像给的 zip,含 server.jar + libraries + unix/win args)
const char *ccgsl_forge_inspect_pack(const char *zipPath);
const char *ccgsl_quilt_inspect_pack(const char *zipPath);
const char *ccgsl_quilt_prepare_pack(const char *zipPath, const char *downloadsDirectory,
                                   int (*cancelled)(void *), void *context);
const char *ccgsl_forge_extract_pack(const char *zipPath, const char *destDir);
int ccgsl_forge_running(void);
void ccgsl_forge_cancel(void);
const char *ccgsl_forge_install(const char *installer, const char *targetDir, const char *javaPath);
const char *ccgsl_forge_take_log(void);
int ccgsl_forge_finished(void);
const char *ccgsl_forge_message(void);
// 随包 Logo(CoreLogos/CCGSL.png)的绝对路径;包里没有这张图时返回空串,界面退回首字母占位。
const char *ccgsl_app_logo_path(void);
// 压缩包条目名清单(JSON 数组,UTF-8;失败返回 []);整合包按内容识别,不看扩展名。
const char *ccgsl_zip_entries(const char *zipPath);
const char *ccgsl_zip_read_text(const char *zipPath, const char *entryName);
const char *ccgsl_addon_manifest(const char *jarPath, const char *entryName);
// 安装器当前的下载进度 {"file","received","total"}
const char *ccgsl_forge_progress(void);
// 并发自检接缝:驱动「安装器进度回调那段生产写入」/ 读回同一字段本身(两者都持 g_forgeMutex)。
// 仅自检调用;产品路径不读这两个函数。
int ccgsl_forge_progress_callback_probe(const char *fileName, long long received, long long total);
const char *ccgsl_forge_progress_file_probe(void);
const char *ccgsl_forge_result(void);
const char *ccgsl_forge_status_for_target(const char *targetDir, int requestCancel);
const char *ccgsl_server_write_config(const char *name, const char *cfgJson);
const char *ccgsl_server_update(const char *oldName, const char *cfgJson,
                                const char *newCorePath, int deleteOldCore);
const char *ccgsl_steam_games_json(void);

/// AppID → 定义里 variables 数组的 JSON(空串=没找到),取自 core 的 CCGSLSteamEgg::games()。
const char *ccgsl_steam_egg_variables_json(const char *appid);

/// 资源仓库(eggs)是否已就绪 / 强制重拉。数据源是 Gitee 的 ccgsl-egg 仓库:首次要拉目录清单 + 全部 egg,
/// 之后走本地缓存(数据根/CCGSL/eggcache)。等它就绪再读 ccgsl_steam_games_json() 才能拿到全部 egg
/// —— 否则是内置的 14 款兜底列表。
int ccgsl_asset_repo_ready(void);
/// 同步等到就绪(仅自检入口用,不要放在界面线程上)。返回 1=就绪 / 0=超时。
int ccgsl_asset_repo_wait(int timeoutMs);
/// 同步等图标(清单 + 93 张图片)抓完:返回 1=抓完 / 0=超时(自检统计张数用)。
int ccgsl_asset_repo_wait_icons(int timeoutMs);
/// 同步等**这一次网络抓取**跑完(自检用:ready 在磁盘缓存装载完那一刻就为真,
/// 不代表网络抓完了)。返回 1=已结束 / 0=超时仍在抓。
int ccgsl_asset_repo_wait_fetch(int timeoutMs);
void ccgsl_asset_repo_reload(void);

/// **进入 Steam 页时**从仓库抓一次(异步、不阻塞界面,且**不清空现有列表**:抓到就换上来,抓不到就保留旧的
/// 并如实报状态)。返回 1 = 真的发起了抓取;0 = 被去抖/合并挡掉(已有一次在飞,或距上次成功不足
/// ccgsl_asset_repo_status_json() 里的 debounce_ms)。
int ccgsl_asset_repo_refresh(void);

/// 资源仓库状态(JSON,UTF-8,桥持有;下一次 ccgsl_* 调用后失效,调用方立即拷贝):
///   {"ready","fetching","from_cache","last_ok","last_error","last_fetch_at",
///    "cache_age_sec","ms_since_fetch","egg_count","mac_egg_count","platform",
///    "source","platform_list_found","debounce_ms"}
/// last_ok:-1=还没抓过 / 1=上次抓成功 / 0=上次抓失败 —— 失败时列表是磁盘缓存或内置兜底,
/// 界面必须**明确提示「当前显示缓存内容」**,不许静默用旧数据。
const char *ccgsl_asset_repo_status_json(void);

/// 平台过滤后的 Steam 列表(JSON 对象,桥持有):
///   {"games":[…],"total":N,"platform_ok":M,"platform":"macos","repo":"eggs/macos/…"}
/// platformOnly=1 → 只返回适用于本平台(macOS)的款;0 → 全平台(每条带 platform_ok)。
/// 两个视图来自同一份去重后的集合,不会把两套仓库结构重复计数。
const char *ccgsl_steam_games_json_platform(int platformOnly);

/// egg 图标地址:有 SteamIcons/<key>.jpg 就返回 raw 地址,没有则返回空串(界面回退占位图)。
const char *ccgsl_steam_icon_url(const char *key);

/// 图标本地缓存 <数据根>/CCGSL/eggcache/images/<file>;抓 egg 时已一并抓图,无缓存返回空串。
const char *ccgsl_steam_icon_local(const char *key);

/// 服务器列表(JSON 数组字符串,UTF-8)。
/// 所有权:返回值由桥持有,下一次调用本函数或任何 ccgsl_* 调用后失效 ——
/// 调用方需立即拷贝(桥的 C ABI 规范)。
const char *ccgsl_core_servers_json(void);

/// 最近一次错误文本(UTF-8);内存由桥持有,调用方不要释放。
const char *ccgsl_last_error(void);

const char *ccgsl_core_status(void);


/// 启动服务器;返回 UTF-8 错误文本(空串 = 成功)。错误文本由桥持有。
/// 内部走 core 的 CCGSLServerProcess(命令行拼装、EULA 校验、状态机全复用),
/// macOS 与 Windows 的差别只在底层:ConPTY → forkpty。
const char *ccgsl_server_start(const char *name);
/// Start and capture the local child PID before the reaper can remove it.
const char *ccgsl_server_start_tracked(const char *name, long long *pid);
/// Request stop only for the tracked child with this PID.
const char *ccgsl_server_stop_tracked(const char *name, long long pid);
/// 0: this child is still tracked as running; 1: it has been reaped; -1: unknown child.
int ccgsl_server_tracked_exit(const char *name, long long pid, unsigned int *code,
                              int *stop_requested, int *force_attempted);

/// 停止服务器:向整个进程组发信号,等宽限期后仍未退则强杀。
const char *ccgsl_server_stop(const char *name);

int ccgsl_server_running(const char *name);


const char *ccgsl_scheduler_tasks(const char *server);
/// 保存任务列表:整体覆盖(不是增量);返回错误文本,空串表示成功。
const char *ccgsl_scheduler_save(const char *server, const char *tasksJson);
/// 编辑器用读到的快照核对并保存，避免覆盖同一时刻写入的运行状态。
const char *ccgsl_scheduler_save_if_current(const char *server, const char *tasksJson,
                                            const char *snapshot);
const char *ccgsl_scheduler_validate(const char *taskJson);
/// 下一次执行时间,格式 "yyyy-MM-dd HH:mm";无法计算时返回空串。
const char *ccgsl_scheduler_next_run(const char *taskJson);
const char *ccgsl_scheduler_cron_next(const char *expr);


const char *ccgsl_error_detect(const char *logText);

/// 实时资源:CPU 百分比 / 常驻内存 MB / 内存占用百分比 / 网络速率(字节每秒)。
/// 服务器未运行或采样过期(>5s)时全部填 0;任一指针可为 NULL。
void ccgsl_server_stats(const char *name, double *cpu, double *memMb, double *memPercent,
                        double *netDown, double *netUp);

const char *ccgsl_server_take_output(const char *name);

/// 向服务器控制台写入一行:自动补行尾 \n。
const char *ccgsl_server_send(const char *name, const char *line);
// 带发送方式的发送:mode 0=自动 1=RCON 2=传统(对应桌面端的「发送方式」)。
const char *ccgsl_server_send_mode(const char *name, const char *line, int mode);

long long ccgsl_server_pid(const char *name);

int ccgsl_server_exit_code(const char *name);

/// 给定 Java 路径在本机是否可用(1/0)。
/// 用途:从 Windows 拷过来的配置里 java_path 是 `C:\Users\...\java.exe`,
/// 在 macOS 上必须重新探测 —— 不能静默当成"已配置"。
int ccgsl_java_path_usable(const char *path);


/// 核心类型清单(CoreYun)。回调在后台线程触发,传入 UTF-8 JSON 文本。
void ccgsl_coreyun_fetch_cores(void (*cb)(const char *json));
void ccgsl_coreyun_fetch_versions(const char *coreType, void (*cb)(const char *json));
void ccgsl_coreyun_fetch_builds(const char *coreType, const char *mcVersion,
                                void (*cb)(const char *json));

/// 诊断用:安装 terminate 处理器,把未捕获异常的调用栈打到 stderr(定位"下载完成后进程 abort"这类问题);生产路径不需要调用。
void ccgsl_install_terminate_diagnostic(void);


/// 启动分段下载:返回 1=成功派发(不等于下载完成);0=派发失败。
int ccgsl_download_start(const char *url, const char *destPath, int segments,
                         const char *fallbackUrl);
/// 已接收字节 / 总字节;总长 -1 表示未知。
long long ccgsl_download_received(void);
long long ccgsl_download_total(void);
int ccgsl_download_finished(void);
const char *ccgsl_download_message(void);
int ccgsl_download_started(void);
void ccgsl_download_pause(void);
void ccgsl_download_resume(void);
void ccgsl_download_cancel(void);
int ccgsl_download_active(void);
int ccgsl_download_paused(void);
int ccgsl_download_register_entry(const char *fileName, const char *coreType,
                                  const char *mcVersion, const char *buildLabel);
const char *ccgsl_download_entries_json(void);
const char *ccgsl_config_value(const char *group, const char *key, const char *fallback);
const char *ccgsl_http_get_headers(const char *url, const char *headersJson);
const char *ccgsl_http_post_json(const char *url, const char *bearer,
                                 const char *bodyJson, int timeoutSec);

/// 带诊断的同步 JSON POST:返回 {"curl":<错误码>,"curlText":"…","http":<状态码>,"body":"…"}。
/// 原 ccgsl_http_post_json 只回响应体,「连不上」与「对方返回 401/500/HTML 错误页」
/// 在上层分不开(都被归到"响应解析失败"这句空话里);AI 接口那条路径用这个,报错才说得清原因。
const char *ccgsl_http_post_json_status(const char *url, const char *bearer,
                                        const char *bodyJson, int timeoutSec);

/// 同上,但**连接超时**由调用方显式给定(秒;<=0 取默认 20)。
/// 为什么另开一个入口而不是给上面那个加参数:连接超时原本是写死的 20s,而桌面端
/// `kHttpConnectTimeoutSeconds = 30`(core/CCGSLLocalAgent.cpp:47)。直接把 20 改成 30
/// 会连带改掉**所有**调用者(下载/更新/配置上报共用这一个函数),所以:
///   · `ccgsl_http_post_json_status` 行为**逐字节不变**(内部委托本函数,connectSec=20);
///   · 只有明确要 30s 的那个调用点(官方 AI 一次性路径)用本函数。
const char *ccgsl_http_post_json_status_to(const char *url, const char *bearer,
                                           const char *bodyJson, int timeoutSec,
                                           int connectSec);

// MARK: - 云存档:带状态码的通用 HTTP(纯新增;上面所有入口的行为一个字都没动)
//
// 为什么需要这一组:账号层那套入口只覆盖两种形状 ——
//   · `ccgsl_http_get_headers` 成功时**只回响应体**,`/api/v1/me` 拿到 401/404 时上层
//     分不出"没登录 / 配额接口不存在 / 网络不通"(round2a 报告里记的就是这条欠账);
//   · `ccgsl_http_post_json_status_to` 只发 POST + JSON,而云存档的字节路径是
//     `PUT …/content`(要 `Content-Range` / `X-Chunk-Sha256` 两个自定义头)与
//     `GET …/content`(要 `Range` 续传 + 落盘)。
// 这一组四个入口共用同一套 libcurl 设置(与 `ccgsl_http_post_json_status_to` 同源),
// 统一返回 `{"curl":<错误码>,"curlText":"…","http":<状态码>,"body":"…"}`;
// 落盘/上传那两个多一个 `"bytes":<本次写入/读取字节数>`。
//
// 头集合一律由调用方以 JSON 对象给出(`{"Authorization":"Bearer …","Content-Range":"bytes 0-9/100"}`),
// 桥**只做转发**,不猜、不加、不改(桌面端 1.0.0.334 的事故就是"头在类型化集合里被静默丢掉")。
// 返回值指向 static thread_local 缓冲:**必须立刻深拷贝走**(与既有入口同一条纪律)。

/// 任意方法 + 任意头 + 可选 JSON body。method 为 NULL/空 ⇒ GET。
/// bodyJson 为 NULL/空 ⇒ 不带请求体(也**不**加 Content-Type)。
const char *ccgsl_http_request_status(const char *method, const char *url,
                                      const char *headersJson, const char *bodyJson,
                                      int timeoutSec, int connectSec);

/// GET + 自定义头 + **状态码**(云存档的 /health、/me、/backups 都用它)。
const char *ccgsl_http_get_headers_status(const char *url, const char *headersJson,
                                          int timeoutSec, int connectSec);

/// `PUT` 本地文件的**一段**作为 body(分片上传):只读 [offset, offset+length) 这一段,
/// Content-Type 由调用方在 headersJson 里给。length <= 0 ⇒ 读到文件尾。
const char *ccgsl_http_put_file_slice_status(const char *url, const char *headersJson,
                                             const char *filePath, long long offset,
                                             long long length, int timeoutSec, int connectSec);

/// GET **直接落盘**(大包不整体缓冲)。resumeFrom > 0 时:先带 `Range: bytes=<resumeFrom>-`,
/// 服务端回 206 ⇒ 从该偏移续写(不截断);服务端回 200(不支持 Range)⇒ **截断重写**,
/// 绝不把整包追加在半个文件后面。落盘路径以 `wb`/`r+b` 打开,不建目录。
const char *ccgsl_http_get_to_file_status(const char *url, const char *headersJson,
                                          const char *filePath, long long resumeFrom,
                                          int timeoutSec, int connectSec);

// MARK: - 流式 POST(AI 逐字输出的唯一通路)
// 需要 size_t(分片回调的长度参数):本头文件会被 Swift 的 -import-objc-header 直接引入,
// 所以自己把这个标准头带上,别指望调用方先包含它。
#include <stddef.h>

/// 收到响应头时回调一次(此时还没读 body):httpCode(HTTP 状态码,0 = 还没拿到)、
/// contentType(原文,可能为空)、userData(原样回传 ccgsl_http_post_stream 的第 9 个参数)。
/// 用途:上层据此知道"对方是不是真的按 text/event-stream 回",从而决定走流式还是回退一次性解析。
typedef void (*ccgsl_stream_meta_fn)(int httpCode, const char *contentType, void *userData);

/// 每收到一段响应体字节就回调一次(可能任意切分:tokens 会跨包,也常有半行)。
///   ptr/len —— **仅在本次回调内有效**的字节区间;不保证 NUL 结尾,也不保证是完整 UTF-8 字符
///              (UTF-8 字符同样可能被切在两个分片里,拼接交给上层)。
///   userData —— 原样回传。
/// 返回 0 = 立即中止这次请求(curl 会以 CURLE_WRITE_ERROR 收尾);返回 len = 继续。
typedef size_t (*ccgsl_stream_chunk_fn)(const char *ptr, size_t len, void *userData);

/// 请求结束时回调一次(无论成功/失败/取消都恰好一次):
///   curlCode(CURLcode 原值,0 = OK;23/42 = 被中止)、curlText(curl_easy_strerror 原文)、
///   httpCode(HTTP 状态码,0 = 没拿到)、cancelled(1 = 因 *cancelFlag 被置位而中止,不是网络故障)。
typedef void (*ccgsl_stream_done_fn)(int curlCode, const char *curlText, int httpCode,
                                     int cancelled, void *userData);

/// 异步流式 POST:立刻返回,不等响应体。
///
/// 参数:url —— 目标地址;headersJson —— 额外请求头 {"Name":"Value"}(Content-Type 默认 application/json);
/// bodyJson —— 请求体(UTF-8);firstByteSec —— 首字节超时(秒),从发起到**第一个 body 字节**都没等到就中止,
/// <=0 取 30;totalSec —— 总超时(秒),硬上限,<=0 取 600;onChunk / onDone —— 回调,必须非空;
/// userData —— 透传给三个回调的指针(调用方负责它的生命周期覆盖整个请求);
/// cancelFlag —— 取消标志地址(可为 NULL),非 0 时立即中止,只读/只写 0 与 1 的对齐 int,
/// 写侧建议 ccgsl_http_stream_cancel()。
///
/// 线程语义:本函数**不阻塞调用线程**,内部起一条自己的后台线程(每请求一条,结束即退出),
/// meta / chunk / done 三个回调**全部在这条后台线程上触发**,绝不在调用者线程、也绝不在主线程;
/// 回调严格串行(meta → chunk* → done);因此回调里**不得**直接碰 UI(Swift 侧必须
/// DispatchQueue.main.async 切回主线程);done 之后线程退出,userData 不再被触碰。
///
/// 返回值:1 = 已派发(回调一定会到);0 = 参数非法或线程起不来(回调**不会**被调用)。
int ccgsl_http_post_stream(const char *url, const char *headersJson, const char *bodyJson,
                           int firstByteSec, int totalSec,
                           ccgsl_stream_meta_fn onMeta,
                           ccgsl_stream_chunk_fn onChunk,
                           ccgsl_stream_done_fn onDone,
                           void *userData,
                           volatile int *cancelFlag);

/// 线程安全地置位取消标志(任意线程可调,内部用原子写)。
/// 中止是"立即"的:写回调与传输进度回调都会看到标志并让 curl 收尾,
/// 不会等当前分片、也不会等首字节超时。
void ccgsl_http_stream_cancel(volatile int *cancelFlag);

/// 复位取消标志(发起下一次请求前调;同样走原子写)。
void ccgsl_http_stream_cancel_reset(volatile int *cancelFlag);

int ccgsl_config_set_value(const char *group, const char *key, const char *value);

/// 按**真实 JSON 类型**落盘(与 Windows 端 `CCGSLConfigManager::setBool/setInt` 完全同型)。
/// 为什么必须新增:上面那个入口只收文本,写出来的是 JSON **字符串**("false"),而两端共用的
/// 核心 `boolValue()` 对字符串**返回默认值** —— 同一个键 mac 端读得对、Windows 端读的是默认值。
/// 布尔键与整数键一律走这两个入口,文本键仍走 `ccgsl_config_set_value`。
int ccgsl_config_set_bool(const char *group, const char *key, int value);
int ccgsl_config_set_int(const char *group, const char *key, int value);

/// 核心的**类型化读取**(即 Windows 端读到的语义;字符串值 ⇒ 返回 fallback)。
/// 自检拿它当"跨端一致"的判据:写完必须能用 `boolValue/intValue` 读回同一个值。
int ccgsl_config_bool_value(const char *group, const char *key, int fallback);
int ccgsl_config_int_value(const char *group, const char *key, int fallback);

/// 落盘值的 JSON 类型("string"/"boolean"/"number"/"object"/"array";键不存在 ⇒ 空串)。
const char *ccgsl_config_value_type(const char *group, const char *key);
void ccgsl_core_reload_language(void);

const char *ccgsl_server_get_java(const char *name);

/// 建服务器记录:cfgJson 是配置 JSON,corePath 指定的核心文件会被复制进服务器目录。
const char *ccgsl_server_create(const char *cfgJson, const char *corePath, int acceptEula);

/// 本机 JDK 列表,JSON 数组 [{path, version}];走 core 的 Java 探测。
const char *ccgsl_java_detect_json(void);
const char *ccgsl_http_get_text(const char *url);
/// 带诊断的同步 GET:返回 {"curl":<错误码>,"http":<状态码>,"curlText":"…","body":"…","truncated":bool}。
/// 原 ccgsl_http_get_text(失败返回空串)保持原样,别的调用点不受影响。
const char *ccgsl_http_get_text_status(const char *url, int timeoutSec);
const char *ccgsl_java_probe(const char *path);
const char *ccgsl_java_register(const char *javaExePath);
int ccgsl_java_min_major(const char *mcVersion);
int ccgsl_java_min_major_for_core(const char *mcVersion, const char *corePath);
/// 按主版本直接问系统(`/usr/libexec/java_home -v <major>`),返回 **java 可执行文件**全路径;
/// 系统表里没有就回落到本机 JDK 列表里主版本匹配的那一个;都没有 ⇒ 空串。
/// 用途:已经知道要哪个主版本的路径(「装 Java N」的复用判定)不必走一遍全量探测。
const char *ccgsl_java_home_for_major(int major);
void ccfgsInstallTerminateHook(void (*hook)(const char *));
// 独立进程弹窗(异步信号安全);title/message/url 为 UTF-8
void ccfgsSpawnDialog(const char *title, const char *message, const char *url);
void ccfgsThrowUncaughtForTest(void);

const char *ccgsl_server_set_java(const char *name, const char *javaPath);

#ifdef __cplusplus
}
#endif
#endif /* CCGSLCORE_BRIDGE_H */
