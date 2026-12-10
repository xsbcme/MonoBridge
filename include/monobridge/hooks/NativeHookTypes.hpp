#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace monobridge::hooks {

// 审查 U1：活跃 owner 上限必须与应急持有槽容量相等。安装准入保证任意时刻
// 活跃实例数 <= 该值，析构入队失败时每个实例都能拿到独立 orphan 槽。
constexpr std::size_t kMaxActiveNativeHooks = 64;

enum class NativeHookStatus {
    ok,
    invalid_argument,
    unsupported_platform,
    chain_too_deep,
    decode_failed,
    allocation_failed,
    protection_failed,
    already_owned,
    not_installed,
    restore_failed,
    mono_module_missing,
    mono_symbol_missing,
    mono_not_attached,
    mono_assembly_missing,
    mono_class_missing,
    mono_method_missing,
    not_compiled,
    foreign_patch,      // 目标已被未知第三方接管；fail-closed，不覆盖
    unreadable_memory,  // 读取窗口无效/跨页/guard/no-access；与"干净序言"区分
    thread_freeze_failed, // 无法建立安全修改条件；取消写入，不半途打补丁
    lifecycle_policy_missing, // 宿主要求注册安全点策略但未提供
    failed
};

const char* native_hook_status_text(NativeHookStatus status) noexcept;

// 第三方补丁共存策略。默认 reject_unknown：判定不了归属就拒绝，绝不猜。
enum class CoexistencePolicy {
    reject_unknown,     // 只接受能识别且归属明确的干净入口
    follow_origin,      // 跟随已知跳板到原始代码，在原始代码处打补丁
    head_insert         // 抢占入口首跳，把第三方跳板搬进己方 trampoline
};

// 跳板形状。只收录"纯跳转"——任何带副作用的序列都不识别，fail-closed。
enum class JumpShape {
    none,
    rel32_jmp,          // E9 rel32
    rip_indirect_jmp,   // FF 25 rel32
    rax_abs_jmp,        // 48 B8 imm64 FF E0
    r10_abs_jmp,        // 49 BA imm64 41 FF E2
    short_jmp,          // EB rel8
    lea_rip_jmp         // 48 8D 05 rel32 FF E0
};

// 跳板解码三态。必须区分"确定不是跳板"和"读不到/判断不了"，
// 后者不可当作干净入口，否则无效页会被误认成可修改的原始方法。
enum class JumpDecodeStatus {
    clean,      // 可读、可执行、确定不是跳板：可作为链尾
    jump,       // 识别出跳板，shape/target 有效
    invalid     // 不可读/不可执行/未知内存：fail-closed
};

// 审查 T1：入口状态必须三态。verify() 的 bool 语义把"读不到"和"确认不是
// 己方补丁"混为一谈，会让不可读页被误判为已断开并提前解除所有权。
// 只有 detached 才能解除登记；indeterminate 必须保留恢复责任。
enum class HookEntryState {
    detached,       // 已确认入口不含己方补丁
    still_ours,     // 已确认入口仍挂着己方补丁
    indeterminate   // 读不到/无法判定：保留所有权，不执行失效地址
};

// 跳板终点归属。unknown 一律按 foreign_patch 拒绝。
enum class PatchOwner {
    self,               // 己方 replacement/trampoline
    mono_runtime,       // mono 模块内的代码
    third_party,        // 已识别的第三方模块
    unknown             // 判定不了，拒绝继续
};

struct ChainHop {
    void* address = nullptr;
    JumpShape shape = JumpShape::none;
    void* target = nullptr;
    PatchOwner owner = PatchOwner::unknown;
};

struct PatchChainResult {
    NativeHookStatus status = NativeHookStatus::failed;
    std::vector<ChainHop> hops;
    void* origin = nullptr;
    // origin 是原始方法代码（非跳板且与绑定同模块）才为 true；
    // 只有它成立，follow_origin 才允许在 origin 上打补丁。
    bool origin_is_method = false;
    std::string detail;

    bool ok() const noexcept { return status == NativeHookStatus::ok; }
};

// 线程操作替身接口。公共头不引入 windows.h；生产后端在 NativeMethodHook.cpp
// 内用 Toolhelp + OpenThread/GetThreadContext/SetThreadContext 实现。
// 替身用于故障注入：调用方保证它的 context 与函数指针在 hook 存活期间有效。
struct ThreadContextSnapshot {
    void* rip = nullptr;                 // x64 指令指针；其它寄存器由后端保留
};

enum ThreadAccess : unsigned int {
    thread_access_suspend = 1u,
    thread_access_get_context = 2u,
    thread_access_set_context = 4u
};

struct ThreadOperations {
    void* context = nullptr;
    // 枚举除调用线程外的目标进程线程 id。
    bool (*enumerate)(void* context, std::vector<std::uint32_t>* thread_ids) = nullptr;
    void* (*open)(void* context, std::uint32_t thread_id, unsigned int access) = nullptr;
    bool (*suspend)(void* context, void* handle) = nullptr;
    bool (*resume)(void* context, void* handle) = nullptr;
    bool (*get_context)(void* context, void* handle, ThreadContextSnapshot* out) = nullptr;
    bool (*set_context)(void* context, void* handle, const ThreadContextSnapshot* in) = nullptr;
    void (*close)(void* context, void* handle) = nullptr;
};

struct MethodHookBinding {
    std::string assembly;
    std::string name_space;
    std::string type;
    std::string method;
    // -1 asks Mono to return the first overload with this name.
    std::int32_t parameter_count = -1;
};

struct NativeHookRequest {
    // Raw JIT entry. Binding is carried for diagnostics and resolver output.
    void* entry = nullptr;
    void* replacement = nullptr;
    MethodHookBinding binding;
    std::uint32_t max_hops = 8;
    bool freeze_threads = true;
    // 默认最保守：入口有无法归属的补丁就拒绝，不覆盖别人。
    CoexistencePolicy policy = CoexistencePolicy::reject_unknown;
    // follow_origin/head_insert 必须显式开启，避免隐式接管第三方补丁。
    bool allow_third_party = false;
    // follow_origin 校验：origin 必须落在该模块才认作原始代码。
    // 空串跳过模块校验（本地合成夹具用），生产由调用方填 mono-2.0-bdwgc.dll 等原生模块名。
    std::string origin_module_hint;
    // 由 Mono 解析层（mono_compile_method 等）返回的原始方法入口。
    // 匿名 JIT 代码页反查不到原生模块，只有调用方能证明其身份；
    // 不提供时，匿名链尾一律不被认作 Mono 方法，follow_origin 会拒绝。
    void* trusted_origin = nullptr;
    // 非 null 时替代 Win32 线程操作。生产传 nullptr；故障注入传替身。
    // 生命周期：指针指向的存储必须存活到 install/remove/reattach 全部结束。
    const ThreadOperations* thread_ops = nullptr;
};

struct NativeHookResult {
    NativeHookStatus status = NativeHookStatus::failed;
    void* resolved_entry = nullptr;
    void* trampoline = nullptr;
    std::uint32_t hops = 0;
    std::uint32_t stolen_bytes = 0;
    std::uint32_t relocated = 0;
    std::string detail;

    bool ok() const noexcept { return status == NativeHookStatus::ok; }
};

// 进程级安全点声明。放在基础层，使高层 Provider 与低层 NativeMethodHook
// 共享同一份状态而不产生库依赖倒置。宿主回调在锁外执行。
//
// 审查 T4：can_reclaim 是 noexcept 边界。宿主回调抛出的异常在此处被吞掉，
// 返回 false（保守保留资源），异常次数可由 hook_lifecycle_callback_exceptions 查询。
void set_global_hook_lifecycle(bool (*can_reclaim)(void* context), void* context) noexcept;
bool has_global_hook_lifecycle() noexcept;
bool can_reclaim_hook_resources() noexcept;
std::uint64_t hook_lifecycle_callback_exceptions() noexcept;

// 审查 T2/T6/U4：退休队列入队失败注入。仅用于单线程受控回归：set 与
// consume 之间没有同步语义，测试必须在同一线程按 set->触发->consume 顺序使用。
// consume 为一次性原子 exchange；生产不调用时恒为 false，不影响正常路径。
void set_retire_enqueue_failure_injection(bool inject) noexcept;
bool consume_retire_enqueue_failure_injection() noexcept;

struct MonoMethodEntryRequest {
    std::string runtime_module = "mono-2.0-bdwgc.dll";
    MethodHookBinding binding;
    // HarmonyX sets MethodImplAttributes.NoInlining before detouring. The
    // flag stays explicit here; callers that already forced JIT stability can
    // turn it off.
    bool force_no_inlining = true;
};

struct MonoMethodEntryResult {
    NativeHookStatus status = NativeHookStatus::failed;
    void* method = nullptr;
    void* entry = nullptr;
    bool no_inlining_changed = false;
    std::string detail;

    bool ok() const noexcept { return status == NativeHookStatus::ok; }
};

} // namespace monobridge::hooks
