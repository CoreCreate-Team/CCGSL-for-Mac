/*
 * CCGSL - CoreCreateGameServerLauncher
 * 严重问题探针(崩溃 / 卡死 / 闪退)—— 只在本机留证据 + 弹窗引导用户反馈,
 * **不自动上传任何东西**(用户点弹窗里的按钮自行到仓库提交)。
 *
 * 三类问题的检测方式:
 *   1) 崩溃(未处理异常 / std::terminate / 硬故障):现场落盘报告与 minidump,
 *      然后弹窗(报告内容 + 打开反馈页面/复制报告的按钮)。硬故障走 VEH ——
 *      它会被 XAML 的 __except 拦下,到不了未处理异常过滤器。
 *   2) 卡死(UI 线程被同步阻塞):UI 心跳发现 >5s 空档时只记日志(此时多半会
 *      自己恢复,弹窗反而打扰);后台看门狗每 2s 查心跳,>15s 仍未更新说明
 *      界面真的卡住了 → 抓 minidump 并弹窗(由看门狗线程弹,UI 线程卡着不影响)。
 *   3) 闪退(进程直接消失,绕过所有钩子):启动写会话标记、正常退出删除;下次
 *      启动发现标记还在 = 上次异常退出 → 同一套弹窗提示并附上报告。
 *
 * 用户看到的报告已脱敏(家目录/用户名/机器名/IP/邮箱/UNC 路径),复制或提交
 * 都不会带出隐私;原件(含完整日志尾部)留在 CCGSL\crash\。
 */
#pragma once

#include <functional>
#include <string>

namespace ccgsl {
namespace crashreport {

// 报告内容(给弹窗/剪贴板用):标题 + 正文。正文已脱敏,可直接粘贴到 issue。
struct Report {
    std::string kind;  // crash / terminate / hang / abnormal-exit
    std::string title;
    std::string body;
    std::string file;  // 本机保存路径(可能为空)
};

// 弹窗回调:由 UI 层(AppCrashDetail)注册,收到后显示带"打开反馈页面 /
// 复制报告"按钮的窗口。回调里的一切都不能抛异常。
using DialogHook = std::function<void(const Report&)>;

// 启动早期调用:闪退检测 + 启动看门狗 + 注册正常退出清理。
// 弹窗回调用 setDialogHook 注册(install 之前或之后都行;为空时只落盘)。
void install();
void setDialogHook(DialogHook hook);

// 正常退出路径调用(也通过 atexit 兜底):清除会话标记。
void markCleanExit();

// 窗口就绪后调用一次:如果上次是异常退出,此时再弹反馈窗口
// (启动路径上弹模态窗会让软件看着像卡死)。
void showStartupReportIfAny();

// ---- 崩溃现场(只落盘,绝不发网络)----

// 未处理异常过滤器里调用(code 为 SEH 异常码)。
void onCrash(unsigned long code, const std::string& detail);

// 硬故障(第一机会异常)由 VEH 调用;与 onCrash 共用"同码 3 秒去重"。
void onFatalFault(unsigned long code, const std::string& detail);

// std::terminate 里调用。
void onTerminate(const std::string& detail);

// ---- UI 线程探针 ----

// UI 心跳(主窗口 DispatcherQueueTimer 每 250ms 调用)。
void onUiHeartbeat();

// UI 心跳发现一次 >5s 的阻塞且此刻已恢复:只记日志与本地报告,不弹窗
// (界面已恢复,弹窗只会打扰)。
void onUiStall(long long stallMs);

// 测试开关用:在 UI 线程上故意阻塞指定毫秒(--dev-hang)。
void devBlockUi(long long ms);

// ---- 报告与反馈入口 ----

// 本机待反馈的问题记录条数。
int pendingCount();

// 反馈页面(设置页按钮与弹窗按钮共用一处)。
extern const char* const kIssueUrl;

// 复制到剪贴板 / 打开反馈页面(弹窗与设置页共用)。
bool copyToClipboard(const std::string& utf8Text);
void openIssuePage();

// 脱敏(报告正文与复制共用同一实现)。
std::string redactText(const std::string& text);

} // namespace crashreport
} // namespace ccgsl
