#pragma once

#include <monobridge/hooks/NativeHookTypes.hpp>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace monobridge::hooks {

// 实现状态的前向声明。定义在 .cpp，避免把内部字段暴露给调用方；
// 同时让进程级退休/孤儿辅助函数能访问它而不破坏封装边界。
struct NativeHookState;

// One-shot local fault injection: fail the next ProtectGuard restoration of
// this page. A null page clears the injection. Do not use concurrently with
// hook installation or removal from other threads.
void set_protection_restore_failure_injection(void* page) noexcept;

// 在途调用生命周期协议。remove/reattach 释放 trampoline 前调用 can_reclaim；
// 返回 false 时资源转入退休队列，不释放内存。
//
// 契约（生产宿主必须满足）：
// 1. 返回 true 表示从调用瞬间起，到本次 remove/reattach 与内存释放全部结束，
//    目标入口既无在途调用也不会有新的调用进入。瞬时 true 不能代替全程排空。
// 2. 回调在队列锁外执行，允许回调内调用 retired_hook_count() /
//    retired_hooks_snapshot() 等只读查询。宿主不得在回调期间更换策略对象。
// 3. context 的存活期覆盖策略注册到取消注册（或进程退出）的全部时间。
// 4. 未设置策略时引擎按"无在途调用"处理，这是本地夹具默认值，不是生产证明；
//    生产可用 NativeHookProviderOptions::require_lifecycle_policy 强制拒绝缺省。
struct HookLifecyclePolicy {
    bool (*can_reclaim)(void* context) = nullptr;
    void* context = nullptr;
};

// 退休队列的只读视图。detached=false 表示入口仍挂着己方补丁，资源持有者
// 仍负有断开责任；普通回收不会释放它，也不会解除入口登记。
// indeterminate=true 表示当时无法读取入口，同等保留所有权（审查 T1）。
struct RetiredHookInfo {
    void* target = nullptr;
    void* trampoline = nullptr;
    bool detached = false;
    bool indeterminate = false;
    bool original_bytes_preserved = false;
    bool registry_released = false;
    std::string reason;
};

// One instance owns one native code entry. The implementation keeps a
// process-wide registry so two instances never patch the same resolved entry.
class NativeMethodHook final {
public:
    NativeMethodHook() noexcept;
    ~NativeMethodHook() noexcept;

    NativeMethodHook(const NativeMethodHook&) = delete;
    NativeMethodHook& operator=(const NativeMethodHook&) = delete;
    NativeMethodHook(NativeMethodHook&&) noexcept;
    // Replacing a live owner would require fallible cleanup. Close explicitly
    // and construct a new owner instead of losing a failed resource in assignment.
    NativeMethodHook& operator=(NativeMethodHook&&) = delete;

    NativeHookResult install(const NativeHookRequest& request);
    NativeHookResult remove();

    // 检测入口是否仍是己方 jump。第三方覆盖/重 JIT 后返回 false。
    // 不修改内存；失败只报告，不做恢复。
    // 审查 T1：bool 版本保留兼容语义，但"读不到"也返回 false；
    // 需要区分时使用 entry_state()，不要用 verify() 推断所有权。
    bool verify() const noexcept;
    HookEntryState entry_state() const noexcept;

    // verify() 失败后重新走链并安装。若新入口被未知第三方接管，
    // 按 foreign_patch 上报，绝不覆盖。
    NativeHookResult reattach();

    bool installed() const noexcept;
    const NativeHookResult& last_result() const noexcept;

    // 返回最近一次用于安装的请求副本，reattach 复用同一策略与绑定。
    const NativeHookRequest& request() const noexcept;

    // 失败关闭/卸载失败后的资源不随对象消失：它们进入进程级退休队列，
    // 持有 trampoline、原始字节、请求和失败原因，可诊断、可重试回收。
    // detached=false 的项保留入口登记和完整恢复数据；reclaim 会先尝试重新断开，
    // 失败则继续保留，不计入清理成功。
    // 审查 V1：当前仍由实例持有的活跃 hook 数，以及已被 orphan/紧急交接
    // 占用的兜底槽数。安装准入检查 active + fallback <= kMaxActiveNativeHooks，
    // 保证每个活跃实例析构时都有独立槽接走恢复数据。
    static std::size_t active_hook_count();
    static std::size_t fallback_slot_count() noexcept;
    static std::size_t retired_hook_count();
    static std::vector<RetiredHookInfo> retired_hooks_snapshot();
    static NativeHookResult reclaim_retired_hooks(bool force = false);

    // 审查 V3/W1：resume 失败的线程不会因句柄关闭或对象销毁而消失。
    // 未完成恢复进入进程级责任表，可查询、可重试；成功才关闭句柄并销账。
    static std::size_t pending_resume_count() noexcept;
    static NativeHookResult retry_pending_resumes() noexcept;
    // W1：当前仍被暂停的线程数，以及等到安全点才释放的恢复记录数。
    // 两者都归零才允许发生下一轮 malloc/free。
    static std::size_t paused_thread_count() noexcept;
    static std::size_t deferred_resume_record_count() noexcept;

    static void set_lifecycle_policy(const HookLifecyclePolicy& policy);
    static bool has_lifecycle_policy();

private:
    void retire_current(const char* reason, HookEntryState state) noexcept;

    std::unique_ptr<NativeHookState> state_;
};

} // namespace monobridge::hooks
