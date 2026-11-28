// 跨实例共用同一数据根的保护:实例登记 + 运行登记;判定与探测分离,判定是纯函数,探测结果由调用方注入。
#ifndef CCGSL_INSTANCE_LOCK_H
#define CCGSL_INSTANCE_LOCK_H

#ifdef __cplusplus
extern "C" {
#endif

/// 设置数据根(桥在 ccgsl_core_init 里调用一次);登记文件落在 <数据根>/CCGSL/ 下。
void ccgsl_instance_lock_set_root(const char *root);

/// 启动时登记本实例。返回 JSON:
///   {"status":"first"|"shared","mine":<pid>,"others":[{"pid":..,"startedAt":..,
///     "process":"..","executable":".."}],"pruned":N}
/// status=shared 表示**另一个活着的实例**也在用这份数据(界面据此提示,但不阻止启动)。
/// 只登记、不改动别人的条目;死掉/pid 被复用的旧条目在这一步顺手清掉。
const char *ccgsl_instance_lock_register(void);

/// 退出时移除自己的登记(尽力而为):没走到也不影响,下一次读会按 pid 清掉死条目。
void ccgsl_instance_lock_unregister(void);

/// 启动闸门 —— 空字符串 = 放行;非空 = 给用户看的拒绝原因(不出现内部名词)。
/// 放行时会在登记文件里写一条 state=starting 的认领;真的启动完必须调
/// ccgsl_run_gate_commit(成功)或 ccgsl_run_gate_abort(失败)收尾。
const char *ccgsl_run_gate_try(const char *serverName);
/// Read-only scheduler ownership check. Treat an unavailable registry as owned elsewhere.
int ccgsl_run_gate_owned_elsewhere(const char *serverName);
void ccgsl_run_gate_commit(const char *serverName, long long serverPid);
/// 撤销认领:只清 state=starting 的那条,正在运行的登记不动。
void ccgsl_run_gate_abort(const char *serverName);
void ccgsl_run_gate_clear(const char *serverName);
/// 只改状态、保留服务端 pid:"stopping"(已请它停,进程还没退干净)、
/// "restarting"(崩了、自动重启中)。这两种状态下 pid 还不能作数,靠它继续挡着别人。
void ccgsl_run_gate_mark(const char *serverName, const char *state);

// 纯判定函数(自检用):不碰文件、不碰进程表,探测结果全部由 probeJson 注入。

/// recordJson:该服务器的运行登记(空 / "null" = 没有登记)
/// probeJson :{"myPid":int,"serverAlive":bool,"sameProcess":bool,"ownerAlive":bool}
/// 返回:0 空闲(放行) 1 本实例已在运行(交给 core 原有的「服务器已在运行」)
///       2 另一实例在运行/正在启动/正在重启(拒绝) 3 陈旧登记(清理后放行)
/// 判据:服务端 pid 活着且**确实是当初那个进程**(创建时刻一致)→ 有人在跑;
/// pid 不存在、或那个 pid 已经被复用、或对方实例已经不在了 → 陈旧,接管。
int ccgsl_runlock_decide(const char *recordJson, const char *probeJson);

/// lockJson :实例登记文件内容(空 = 没有登记)
/// probeJson:{"myPid":int,"alive":{"<pid>":bool},"sameProcess":{"<pid>":bool}}
/// 返回 JSON:{"live":[pid...],"stale":[pid...],"reused":[pid...]}
///   live   = 活着的**另一个本应用实例**(要提示)
///   stale  = pid 已经不存在(上次崩溃残留,接管)
///   reused = pid 活着但已经不是本应用(pid 复用,当死条目处理,不提示)
const char *ccgsl_instancelock_decide(const char *lockJson, const char *probeJson);

const char *ccgsl_instance_lock_path(void);

#ifdef __cplusplus
}
#endif

#endif // CCGSL_INSTANCE_LOCK_H
