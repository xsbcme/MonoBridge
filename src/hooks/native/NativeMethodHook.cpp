#include <monobridge/hooks/native/NativeMethodHook.hpp>
#include <monobridge/hooks/HookDiagnostics.hpp>
#include <monobridge/hooks/PatchChain.hpp>

#include "hde64.h"

#include <windows.h>
#include <tlhelp32.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>

#if !(defined(_M_X64) || defined(__x86_64__))
#error "NativeMethodHook currently supports x64 only"
#endif

namespace monobridge::hooks {
namespace {

constexpr std::size_t kJumpSize = 14;          // ff 25 00000000 + imm64, no GPR clobber
constexpr std::size_t kMaxStolenBytes = 50;    // stolen + jump-back must stay inside 64
constexpr std::size_t kTrampolineSize = 256;   // independent RX page; 128 头部保留 V2 布局
constexpr std::size_t kBackupOffset = 64;      // Harmony-style raw byte backup
constexpr std::size_t kLengthOffset = 124;     // 64 + 60, matches V2 layout convention
// 越界相对分支的 FF25 长跳 stub 区。放 128 之后，既不碰 V2 头部也不碰 backup。
constexpr std::size_t kStubBase = 176;
constexpr std::size_t kStubSize = kJumpSize;
constexpr std::size_t kStubCapacity = 3;       // 176/190/204，末端 218 < 256
constexpr std::uint32_t kMaxReasonableHops = 64;

std::atomic<void*>& protection_restore_failure_page() noexcept {
    static std::atomic<void*> page{nullptr};
    return page;
}

bool fail_protection_restore_once(void* page) noexcept {
    void* expected = page;
    return protection_restore_failure_page().compare_exchange_strong(
        expected, nullptr, std::memory_order_relaxed);
}

struct Instruction {
    std::uint32_t length = 0;
    std::uint32_t rip_disp_offset = 0;
    bool has_rip_disp = false;
    // E8/E9 rel32 分支：目标由原指令位置算出，搬进 trampoline 后必须重算。
    bool has_relative_branch = false;
    std::uint32_t branch_disp_offset = 0;      // E8/E9 固定为 1（opcode 之后）
    void* branch_target = nullptr;
};

struct Relocation {
    enum class Kind { rip_disp, relative_branch } kind = Kind::rip_disp;
    std::uint32_t source_offset = 0;
    std::uint32_t disp_offset = 0;
    std::uint32_t instruction_length = 0;      // 用于判断 RIP 目标是否落在搬迁区间内
    std::int32_t original_disp = 0;            // rip_disp 用
    void* branch_target = nullptr;             // relative_branch 用
};

// 失败关闭后的资源持有者。对象析构/重挂时若不能安全回收，资源转到这里，
// 仍保留 trampoline 内存与诊断信息，由 reclaim_retired_hooks 在安全点统一释放。
struct RetiredHook {
    void* target = nullptr;
    std::uint8_t* trampoline = nullptr;
    std::vector<std::uint8_t> original_bytes;
    DWORD old_protect = 0;
    NativeHookRequest request;
    std::string reason;
    void* replacement = nullptr;
    std::size_t stolen_length = 0;
    // 审查 R1/T1：入口是否确实断开。false 表示仍挂着己方补丁，队列必须继续
    // 持有恢复数据、入口登记和断开责任；普通回收不得把它当作清理完成。
    bool detached = false;
    // 审查 T1：读不到入口时不能当作 detached，否则会提前解除登记。
    bool indeterminate = false;
    bool registry_released = false;
};

std::mutex& registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_set<std::uintptr_t>& registry() {
    static std::unordered_set<std::uintptr_t> entries;
    return entries;
}

bool claim_entry(void* entry) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    return registry().insert(reinterpret_cast<std::uintptr_t>(entry)).second;
}

void release_entry(void* entry) {
    if (!entry) return;
    std::lock_guard<std::mutex> lock(registry_mutex());
    registry().erase(reinterpret_cast<std::uintptr_t>(entry));
}

bool is_claimed(void* entry) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    return registry().find(reinterpret_cast<std::uintptr_t>(entry)) != registry().end();
}

// 审查 F8：所有修改入口/卸载操作串行，避免两个线程互相暂停或交错打补丁。
// reattach 会调用 install，因此必须是 recursive_mutex。
std::recursive_mutex& modification_mutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

// recursive：orphan 提升路径会先持有队列锁再调用 enqueue_retired。
std::recursive_mutex& retired_mutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

std::vector<RetiredHook>& retired_hooks() {
    static std::vector<RetiredHook> hooks;
    return hooks;
}

// 审查 U1：活跃 owner 计数。计数只由 install/remove/retire/promote 的
// 提交终态修改；与 orphan 槽容量相等，保证交接失败时必有空槽。
std::atomic<std::size_t>& active_hook_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

void release_active_owner() noexcept {
    active_hook_count_ref().fetch_sub(1, std::memory_order_relaxed);
}

// 审查 V1：兜底槽 = orphan 固定槽 + 紧急链表。安装准入必须把两者都算进去。
std::atomic<std::size_t>& fallback_slot_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

bool can_reclaim_now() {
    // 状态在基础层共享，避免 Provider 反向依赖 native 库。
    // 未设置策略时保持本地夹具的确定性；生产可用 require_lifecycle_policy 拒绝缺省。
    return can_reclaim_hook_resources();
}

// HDE64 is used only as an instruction-length decoder. The policy layer below
// rejects anything whose bytes would not survive relocation into a trampoline.
bool decode_instruction(const std::uint8_t* code, std::size_t available, Instruction& out) {
    if (!code || available < 16) return false;
    hde64s decoded{};
    const unsigned int length = hde64_disasm(code, &decoded);
    if (length == 0 || length > available || (decoded.flags & F_ERROR)) return false;

    // 相对操作数按原指令位置编码，搬进 trampoline 必须重算。
    // 只接受 E8 call rel32 / E9 jmp rel32：它们编码固定（5 字节，disp 在 +1），
    // 其它相对形态（jcc/loop 等）长度和语义各异，一律 fail-closed。
    const bool relative_branch = (decoded.opcode == 0xE8 || decoded.opcode == 0xE9) &&
                                 length == 5 && (decoded.flags & F_IMM32);

    switch (decoded.opcode) {
        case 0xC2: case 0xC3: case 0xCA: case 0xCB: // ret family
        case 0xCC: case 0xCD: case 0xCE: case 0xF1: case 0xF4:
        case 0xEA:
            return false;
        default:
            break;
    }
    if (decoded.opcode == 0x0F) {
        switch (decoded.opcode2) {
            case 0x05: case 0x06: case 0x08: case 0x09: // syscall and friends
            case 0x30: case 0x31: case 0x32:
            case 0x34: case 0x35:
            case 0x80: case 0x81: case 0x82: case 0x83:
            case 0x84: case 0x85: case 0x86: case 0x87:
            case 0x88: case 0x89: case 0x8A: case 0x8B:
            case 0x8C: case 0x8D: case 0x8E: case 0x8F:
                return false;
            default:
                break;
        }
    }

    out = Instruction{};
    out.length = static_cast<std::uint32_t>(length);

    if (relative_branch) {
        std::int32_t rel = 0;
        std::memcpy(&rel, code + 1, sizeof(rel));
        // 分支目标 = 原指令末尾 + rel32，先记绝对地址，重建时按 trampoline 位置重算。
        out.has_relative_branch = true;
        out.branch_disp_offset = 1;
        out.branch_target = reinterpret_cast<void*>(
            reinterpret_cast<std::uintptr_t>(code) + length + static_cast<std::int64_t>(rel));
        return true;  // 分支指令没有 modrm，不可能同时是 rip_disp
    }
    // 其余相对指令（jcc/loop 等）既不是 E8/E9 也无法安全重定位，拒绝。
    if (decoded.flags & F_RELATIVE) return false;

    // Only mod=00 rm=101 is RIP-relative in long mode. mod=00 rm=100 with
    // SIB.base=101 is an absolute disp32 and does not need relocation.
    if ((decoded.flags & F_DISP32) && decoded.modrm_mod == 0 && decoded.modrm_rm == 5) {
        std::uint32_t immediate_bytes = 0;
        if (decoded.flags & F_IMM8) immediate_bytes += 1;
        if (decoded.flags & F_IMM16) immediate_bytes += 2;
        if (decoded.flags & F_IMM32) immediate_bytes += 4;
        if (decoded.flags & F_IMM64) immediate_bytes += 8;
        const std::uint32_t offset = length - immediate_bytes - 4;
        out.rip_disp_offset = offset;
        out.has_rip_disp = true;
    }
    return true;
}

void write_absolute_jump(std::uint8_t* at, const void* destination) {
    // jmp qword ptr [rip+0]; dq destination. The 12-byte mov-rax form clobbers
    // RAX, which breaks every managed method returning a value in RAX.
    at[0] = 0xFF;
    at[1] = 0x25;
    at[2] = 0x00;
    at[3] = 0x00;
    at[4] = 0x00;
    at[5] = 0x00;
    std::memcpy(at + 6, &destination, sizeof(destination));
}

// Near-page allocation keeps RIP-relative disp32 rewrites in range. Cost is
// at most three VirtualAlloc attempts plus a fallback.
std::uint8_t* allocate_trampoline(const std::uint8_t* preferred) {
    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    const auto grain = static_cast<std::uintptr_t>(system_info.dwAllocationGranularity);
    const auto base = reinterpret_cast<std::uintptr_t>(preferred);
    const std::uintptr_t candidates[] = {
        base & ~(grain - 1),
        (base - 0x40000000ULL) & ~(grain - 1),
        (base + 0x40000000ULL) & ~(grain - 1),
    };
    for (const auto candidate : candidates) {
        if (void* memory = VirtualAlloc(reinterpret_cast<void*>(candidate), kTrampolineSize,
                                        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
            return static_cast<std::uint8_t*>(memory);
        }
    }
    return static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kTrampolineSize,
                                                   MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
}

// ---- 可注入线程操作。生产用 Win32；故障注入用替身验证部分成功回滚。 ----
bool win32_enumerate_threads(void*, std::vector<std::uint32_t>* ids) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (!Thread32First(snapshot, &entry)) {
        CloseHandle(snapshot);
        return false;
    }
    const DWORD self = GetCurrentThreadId();
    const DWORD process = GetCurrentProcessId();
    do {
        if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self)
            ids->push_back(entry.th32ThreadID);
    } while (Thread32Next(snapshot, &entry));
    CloseHandle(snapshot);
    return true;
}

void* win32_open_thread(void*, std::uint32_t id, unsigned int access) {
    DWORD desired = 0;
    if (access & thread_access_suspend) desired |= THREAD_SUSPEND_RESUME;
    if (access & thread_access_get_context) desired |= THREAD_GET_CONTEXT;
    if (access & thread_access_set_context) desired |= THREAD_SET_CONTEXT;
    return OpenThread(desired, FALSE, id);
}

bool win32_suspend_thread(void*, void* handle) {
    return SuspendThread(handle) != static_cast<DWORD>(-1);
}

bool win32_resume_thread(void*, void* handle) {
    return ResumeThread(handle) != static_cast<DWORD>(-1);
}

bool win32_get_context(void*, void* handle, ThreadContextSnapshot* out) {
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (!GetThreadContext(handle, &context)) return false;
    out->rip = reinterpret_cast<void*>(context.Rip);
    return true;
}

bool win32_set_context(void*, void* handle, const ThreadContextSnapshot* in) {
    // 先读回完整控制上下文，只改 Rip。直接传只填 Rip 的 CONTEXT 会清掉
    // 标志位/段寄存器等字段，导致被暂停线程恢复后行为异常。
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (!GetThreadContext(handle, &context)) return false;
    context.Rip = reinterpret_cast<std::uint64_t>(in->rip);
    return SetThreadContext(handle, &context) != 0;
}

void win32_close_thread(void*, void* handle) {
    CloseHandle(handle);
}

const ThreadOperations& win32_thread_ops() noexcept {
    static const ThreadOperations operations{
        nullptr,
        &win32_enumerate_threads,
        &win32_open_thread,
        &win32_suspend_thread,
        &win32_resume_thread,
        &win32_get_context,
        &win32_set_context,
        &win32_close_thread
    };
    return operations;
}

// 审查 V3/W1：恢复失败的责任必须独立存活。记录用 malloc + placement new
// 在第一次 SuspendThread 之前分配；释放也必须推迟到"跨轮次没有任何暂停
// 线程"的安全点。malloc/free 都会被分配器同步路径占用，换成 C 接口不等于
// 可以在暂停区间调用。
struct ThreadResumeRecord {
    std::uint32_t thread_id = 0;
    void* handle = nullptr;
    // V3：按值保存操作表。ThreadFreeze 栈对象销毁后，责任记录仍需能重试。
    ThreadOperations ops{};
    ThreadResumeRecord* next = nullptr;
};

std::atomic_flag& pending_resume_lock() noexcept {
    static std::atomic_flag flag = ATOMIC_FLAG_INIT;
    return flag;
}

std::atomic<ThreadResumeRecord*>& pending_resume_head() noexcept {
    static std::atomic<ThreadResumeRecord*> head{nullptr};
    return head;
}

std::atomic<std::size_t>& pending_resume_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

// W1：暂停责任跨 ThreadFreeze 轮次存在。只有该计数归零，才能证明没有
// 被暂停线程持有分配器锁；单看某个 freeze 对象内部阶段不够。
std::atomic<std::size_t>& paused_thread_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

std::atomic<std::size_t>& active_freeze_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

std::atomic_flag& deferred_release_lock() noexcept {
    static std::atomic_flag flag = ATOMIC_FLAG_INIT;
    return flag;
}

std::atomic<ThreadResumeRecord*>& deferred_release_head() noexcept {
    static std::atomic<ThreadResumeRecord*> head{nullptr};
    return head;
}

std::atomic<std::size_t>& deferred_release_count_ref() noexcept {
    static std::atomic<std::size_t> count{0};
    return count;
}

void publish_pending_resume(ThreadResumeRecord* record) noexcept {
    if (!record) return;
    while (pending_resume_lock().test_and_set(std::memory_order_acquire)) {
        // 只在失败恢复路径出现，临界区只有数次指针写。
    }
    record->next = pending_resume_head().load(std::memory_order_relaxed);
    pending_resume_head().store(record, std::memory_order_release);
    pending_resume_count_ref().fetch_add(1, std::memory_order_relaxed);
    pending_resume_lock().clear(std::memory_order_release);
}

ThreadResumeRecord* detach_pending_resumes() noexcept {
    while (pending_resume_lock().test_and_set(std::memory_order_acquire)) {}
    ThreadResumeRecord* head = pending_resume_head().exchange(nullptr, std::memory_order_acquire);
    pending_resume_count_ref().store(0, std::memory_order_relaxed);
    pending_resume_lock().clear(std::memory_order_release);
    return head;
}

void close_resume_handle(ThreadResumeRecord* record) noexcept {
    if (!record || !record->handle) return;
    void* handle = record->handle;
    record->handle = nullptr;
    if (!record->ops.close) return;
    try {
        record->ops.close(record->ops.context, handle);
    } catch (...) {
        // W2：宿主 close 替身抛异常时不改变恢复责任结果，句柄交由宿主回收。
    }
}

// W1：成功恢复/暂停失败的记录先摘句柄，再把记录挂到延迟释放链表。
// 这里没有 std::free；真正释放只在 deferred_release 安全点执行。
void retire_resume_record(ThreadResumeRecord* record) noexcept {
    if (!record) return;
    close_resume_handle(record);
    while (deferred_release_lock().test_and_set(std::memory_order_acquire)) {}
    record->next = deferred_release_head().load(std::memory_order_relaxed);
    deferred_release_head().store(record, std::memory_order_release);
    deferred_release_count_ref().fetch_add(1, std::memory_order_relaxed);
    deferred_release_lock().clear(std::memory_order_release);
}

// 前置条件：调用者持有 modification_mutex。这个约定把"检查 -> 摘链 -> free"
// 与 ThreadFreeze 的构造/恢复放进同一个互斥阶段。
void release_deferred_resume_records_locked() noexcept {
    // W1：同时检查跨轮次暂停计数、未完成责任、仍处于冻结生命周期的对象。
    if (paused_thread_count_ref().load(std::memory_order_acquire) != 0 ||
        pending_resume_count_ref().load(std::memory_order_acquire) != 0 ||
        active_freeze_count_ref().load(std::memory_order_acquire) != 0) return;
    while (deferred_release_lock().test_and_set(std::memory_order_acquire)) {}
    ThreadResumeRecord* head = deferred_release_head().exchange(nullptr, std::memory_order_acquire);
    deferred_release_count_ref().store(0, std::memory_order_relaxed);
    deferred_release_lock().clear(std::memory_order_release);
    while (head) {
        ThreadResumeRecord* next = head->next;
        head->~ThreadResumeRecord();
        std::free(head);
        head = next;
    }
}

// X2：公开入口也必须取得同一把阶段锁；锁失败时保守跳过释放，不让 free
// 出现在没有阶段约束的路径上。
void release_deferred_resume_records() noexcept {
    try {
        std::lock_guard<std::recursive_mutex> phase(modification_mutex());
        release_deferred_resume_records_locked();
    } catch (...) {
    }
}

// 直接用 malloc + placement new：即使宿主替换了全局 operator new，
// 暂停窗口前后的审计也不会把这条受控分配算成"暂停期间隐式分配"。
ThreadResumeRecord* make_resume_record(std::uint32_t id, void* handle,
                                       const ThreadOperations& ops) noexcept {
    // W1：上一轮仍有暂停线程时，连分配也不能做。
    if (paused_thread_count_ref().load(std::memory_order_acquire) != 0 ||
        pending_resume_count_ref().load(std::memory_order_acquire) != 0) return nullptr;
    void* memory = std::malloc(sizeof(ThreadResumeRecord));
    if (!memory) return nullptr;
    return new (memory) ThreadResumeRecord{id, handle, ops, nullptr};
}

bool try_resume_resume_record(ThreadResumeRecord* record) noexcept {
    if (!record || !record->ops.resume) return false;
    try {
        return record->ops.resume(record->ops.context, record->handle);
    } catch (...) {
        // W2：回调抛异常时保守视为失败，线程继续计入暂停责任。
        return false;
    }
}

// 审查 V3/W1/X2：可重试的恢复责任表。成功恢复才关闭句柄并销账；失败的
// 重新挂回，不会被对象析构/句柄关闭误判为"已恢复"。锁内版本要求调用者
// 已经持有阶段锁，因此后续延迟释放也在同一互斥区间内完成。
std::size_t retry_pending_resume_records_locked() noexcept {
    ThreadResumeRecord* head = detach_pending_resumes();
    ThreadResumeRecord* keep = nullptr;
    std::size_t remaining = 0;
    while (head) {
        ThreadResumeRecord* current = head;
        head = current->next;
        if (try_resume_resume_record(current)) {
            if (paused_thread_count_ref().load(std::memory_order_relaxed) != 0)
                paused_thread_count_ref().fetch_sub(1, std::memory_order_relaxed);
            retire_resume_record(current);
            continue;
        }
        ++remaining;
        current->next = keep;
        keep = current;
    }
    while (keep) {
        ThreadResumeRecord* next = keep->next;
        publish_pending_resume(keep);
        keep = next;
    }
    if (remaining == 0 &&
        paused_thread_count_ref().load(std::memory_order_acquire) == 0 &&
        active_freeze_count_ref().load(std::memory_order_acquire) == 0)
        release_deferred_resume_records_locked();
    return remaining;
}

std::size_t retry_pending_resume_records() noexcept {
    try {
        // X2：公开重试也进入同一个修改阶段；它可能在成功销账后触发延迟释放。
        std::lock_guard<std::recursive_mutex> phase(modification_mutex());
        return retry_pending_resume_records_locked();
    } catch (...) {
        // 锁失败时保守报告责任仍在，绝不继续访问责任链。
        return pending_resume_count_ref().load(std::memory_order_relaxed);
    }
}

// 审查 F8/R2/V2/V3：freeze 报告成功与否，保存每个上下文的原 Rip。
// finish() 一旦开始恢复线程，就不再允许本对象直接写目标入口；
// 任何回滚写入必须由调用方建立新的冻结区间。
class ThreadFreeze final {
public:
    explicit ThreadFreeze(const ThreadOperations* ops)
        // X2：锁的生命周期覆盖构造、freeze、finish、析构兜底；它和延迟释放
        // 共用 modification_mutex，保证新冻结不会插入检查到 free 之间。
        // install/remove/reclaim 已持有同一把递归锁，这里是可重入获取。
        : phase_lock_(modification_mutex()),
          ops_(ops ? *ops : win32_thread_ops()) {
        active_freeze_count_ref().fetch_add(1, std::memory_order_relaxed);
    }
    ~ThreadFreeze() { finish(); }

    ThreadFreeze(const ThreadFreeze&) = delete;
    ThreadFreeze& operator=(const ThreadFreeze&) = delete;

    bool freeze() {
        // W1：上一轮遗留的暂停线程会让本轮任何 malloc/free 都可能等待它，
        // 因此新冻结直接失败，由调用方转入保守保留路径。
        if (paused_thread_count_ref().load(std::memory_order_acquire) != 0 ||
            pending_resume_count_ref().load(std::memory_order_acquire) != 0) return false;
        // 审查 T3：枚举用的 vector 必须在第一次 SuspendThread 之前析构。
        std::uint32_t ids[kCapacity]{};
        std::size_t id_count = 0;
        bool complete = true;
        try {
            std::vector<std::uint32_t> collected;
            if (!ops_.enumerate(ops_.context, &collected)) return false;
            if (collected.size() > kCapacity) complete = false;
            id_count = collected.size() > kCapacity ? kCapacity : collected.size();
            for (std::size_t i = 0; i < id_count; ++i) ids[i] = collected[i];
        } catch (...) {
            // W2：枚举异常等价于冻结失败，不退化为"没有线程"。
            return false;
        }  // collected 在此释放：还没有任何线程被暂停
        constexpr unsigned int access = thread_access_suspend |
                                        thread_access_get_context |
                                        thread_access_set_context;
        // 审查 T3/V3/W1：所有句柄和责任记录必须在第一次 SuspendThread 之前
        // 备好。暂停开始后既不能分配，也不能释放；释放统一推迟到安全点。
        std::size_t prepared = 0;
        for (std::size_t i = 0; i < id_count; ++i) {
            void* handle = nullptr;
            try {
                handle = ops_.open(ops_.context, ids[i], access);
            } catch (...) {
                complete = false;
                continue;
            }
            if (!handle) { complete = false; continue; }
            ThreadResumeRecord* record = make_resume_record(ids[i], handle, ops_);
            if (!record) {
                complete = false;
                if (ops_.close) {
                    try { ops_.close(ops_.context, handle); } catch (...) {}
                }
                continue;
            }
            records_[prepared] = record;
            handles_[prepared] = handle;
            ++prepared;
        }
        for (std::size_t i = 0; i < prepared; ++i) {
            void* handle = handles_[i];
            bool suspended = false;
            try {
                suspended = ops_.suspend(ops_.context, handle);
            } catch (...) {
                suspended = false;
            }
            if (!suspended) {
                complete = false;
                retire_resume_record(records_[i]);
                records_[i] = nullptr;
                handles_[i] = nullptr;
                continue;
            }
            paused_thread_count_ref().fetch_add(1, std::memory_order_relaxed);
            ThreadContextSnapshot snapshot{};
            bool context_ok = false;
            try {
                context_ok = ops_.get_context(ops_.context, handle, &snapshot);
            } catch (...) {
                context_ok = false;
            }
            if (!context_ok) {
                complete = false;
                // 这个恢复尝试也计入最终结果，不能静默丢弃。
                if (try_resume_resume_record(records_[i])) {
                    paused_thread_count_ref().fetch_sub(1, std::memory_order_relaxed);
                    retire_resume_record(records_[i]);
                } else {
                    publish_pending_resume(records_[i]);
                }
                records_[i] = nullptr;
                handles_[i] = nullptr;
                continue;
            }
            records_[count_] = records_[i];
            handles_[count_] = handle;
            originals_[count_] = snapshot;
            if (i != count_) {
                records_[i] = nullptr;
                handles_[i] = nullptr;
            }
            ++count_;
        }
        return complete;
    }

    bool redirect_ip_inside(const void* target, std::size_t stolen_length,
                            const void* trampoline) {
        struct Change { std::size_t index; void* rip; };
        Change changes[kCapacity]{};
        std::size_t changed = 0;
        bool complete = true;
        const auto start = reinterpret_cast<std::uintptr_t>(target);
        for (std::size_t i = 0; i < count_; ++i) {
            const void* rip = originals_[i].rip;
            if (reinterpret_cast<std::uintptr_t>(rip) < start ||
                reinterpret_cast<std::uintptr_t>(rip) >= start + kJumpSize) continue;
            const auto offset = reinterpret_cast<std::uintptr_t>(rip) - start;
            ThreadContextSnapshot next = originals_[i];
            next.rip = offset < stolen_length
                           ? const_cast<std::uint8_t*>(
                                 static_cast<const std::uint8_t*>(trampoline) + offset)
                           : const_cast<std::uint8_t*>(
                                 reinterpret_cast<const std::uint8_t*>(start + stolen_length));
            bool changed_ok = false;
            try {
                changed_ok = ops_.set_context(ops_.context, handles_[i], &next);
            } catch (...) {
                changed_ok = false;
            }
            if (!changed_ok) {
                complete = false;
                break;
            }
            changes[changed++] = Change{i, originals_[i].rip};
        }
        if (!complete) {
            while (changed > 0) {
                --changed;
                ThreadContextSnapshot restore{};
                restore.rip = changes[changed].rip;
                bool restored = false;
                try {
                    restored = ops_.set_context(ops_.context,
                                                handles_[changes[changed].index], &restore);
                } catch (...) {
                    restored = false;
                }
                if (!restored) ++stray_contexts_;
            }
        }
        return complete;
    }

    std::size_t stray_contexts() const noexcept { return stray_contexts_; }
    std::size_t resume_failures() const noexcept { return resume_failures_; }

    // 审查 V2/V3/W1：恢复尝试之后本对象不再写目标代码。失败记录交给进程级
    // 责任表；成功记录只进延迟释放链表，等所有暂停线程都销账后才 std::free。
    std::size_t finish() noexcept {
        if (finished_) return resume_failures_;
        finished_ = true;
        for (std::size_t i = 0; i < count_; ++i) {
            if (!try_resume_resume_record(records_[i])) {
                ++resume_failures_;
                publish_pending_resume(records_[i]);
            } else {
                if (paused_thread_count_ref().load(std::memory_order_relaxed) != 0)
                    paused_thread_count_ref().fetch_sub(1, std::memory_order_relaxed);
                retire_resume_record(records_[i]);
            }
            records_[i] = nullptr;
            handles_[i] = nullptr;
        }
        count_ = 0;
        active_freeze_count_ref().fetch_sub(1, std::memory_order_relaxed);
        release_deferred_resume_records();
        return resume_failures_;
    }

private:
    static constexpr std::size_t kCapacity = 256;
    std::unique_lock<std::recursive_mutex> phase_lock_;
    const ThreadOperations ops_;
    ThreadResumeRecord* records_[kCapacity]{};
    void* handles_[kCapacity]{};
    ThreadContextSnapshot originals_[kCapacity]{};
    std::size_t count_ = 0;
    std::size_t stray_contexts_ = 0;
    std::size_t resume_failures_ = 0;
    bool finished_ = false;
};

// 审查 V2/W2：恢复开始后再次写入口必须先建立新的冻结区间。
// 返回 false 表示无法证明隔离，调用方必须保持当前字节不变并保留所有权。
// noexcept 边界内部吞掉枚举、vector 分配与清理异常，不能让宿主替身把
// 进程直接终止在回滚辅助函数里。
bool write_entry_under_fresh_freeze(const ThreadOperations* ops, bool freeze_threads,
                                    std::uint8_t* target, const std::uint8_t* bytes,
                                    std::size_t length, const char*& reason) noexcept {
    try {
        // W1：先把上一轮遗留的可恢复责任销账。 retry 仍失败时不进入新一轮
        // freeze，避免在已有暂停线程时做枚举/vector/malloc/free。
        if (retry_pending_resume_records() != 0) {
            reason = "pending resume obligations block isolated rollback";
            return false;
        }
        if (paused_thread_count_ref().load(std::memory_order_acquire) != 0) {
            reason = "paused threads remain; isolated rollback refused";
            return false;
        }
        if (!freeze_threads) {
            std::memcpy(target, bytes, length);
            FlushInstructionCache(GetCurrentProcess(), target, length);
            return true;
        }
        ThreadFreeze isolated(ops);
        if (!isolated.freeze()) {
            reason = "isolated rollback freeze failed; entry left unchanged";
            isolated.finish();
            return false;
        }
        // 写入发生在隔离区间内。此后的 resume 失败只产生独立的 V3 责任，
        // 不再触发对代码字节的二次写入。
        std::memcpy(target, bytes, length);
        FlushInstructionCache(GetCurrentProcess(), target, length);
        isolated.finish();
        return true;
    } catch (...) {
        reason = "isolated rollback exception; entry left unchanged";
        return false;
    }
}

void retire_trampoline_only(std::uint8_t* trampoline, const char* reason) noexcept;

// 审查 F9/R4：登记与 trampoline 在提交前由作用域持有；任何异常/提前返回自动回滚。
struct InstallGuard {
    void* target = nullptr;
    std::uint8_t* trampoline = nullptr;
    bool target_claimed = false;
    bool trampoline_allocated = false;
    bool committed = false;
    // R2：仍有线程上下文引用 trampoline 时，不能 VirtualFree。
    bool retire_on_failure = false;
    const char* retire_reason = nullptr;

    ~InstallGuard() noexcept {
        if (committed) return;
        if (trampoline_allocated && trampoline) {
            if (retire_on_failure)
                retire_trampoline_only(trampoline, retire_reason);
            else
                VirtualFree(trampoline, 0, MEM_RELEASE);
        }
        if (target_claimed) release_entry(target);
    }
};

// 审查 F9/Y1：页保护恢复也必须由作用域保证。回写长度可能大于入口 jump，
// 而且区间可能跨页；按页记录原保护并逐页恢复，不能用首保护的 old_protect
// 覆盖整段。失败时保持 active，让析构再试一次，不能在失败分支提前失活。
struct ProtectGuard {
    static constexpr std::size_t kMaxPages = 4;  // 最长回写 50 字节，最多跨两页
    struct PageRecord {
        void* base = nullptr;
        std::size_t size = 0;
        DWORD original = 0;
    };
    PageRecord pages_[kMaxPages]{};
    std::size_t page_count_ = 0;
    bool active_ = false;

    ProtectGuard() = default;
    ProtectGuard(const ProtectGuard&) = delete;
    ProtectGuard& operator=(const ProtectGuard&) = delete;

    bool apply(void* address, std::size_t length, DWORD protection) noexcept {
        if (!address || length == 0) return false;
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        const auto page_size = static_cast<std::uintptr_t>(info.dwPageSize);
        const auto begin = reinterpret_cast<std::uintptr_t>(address);
        const auto end = begin + length;
        auto cursor = begin & ~(page_size - 1);
        // 先置 active，apply 中途失败时 restore() 必须能回滚已改的页面。
        page_count_ = 0;
        active_ = true;
        while (cursor < end && page_count_ < kMaxPages) {
            DWORD original = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(cursor), page_size, protection,
                                &original)) {
                restore();  // 部分改变也要回滚，不能留下半开 RW 区间
                return false;
            }
            pages_[page_count_++] = PageRecord{reinterpret_cast<void*>(cursor),
                                               static_cast<std::size_t>(page_size), original};
            cursor += page_size;
        }
        // 长度受控，超过容量说明调用方传了不可接受的区间。
        if (cursor < end) {
            restore();
            return false;
        }
        active_ = true;
        return true;
    }

    DWORD first_original() const noexcept { return page_count_ ? pages_[0].original : 0; }

    // 全部页面恢复成功才失活；否则保留 active，由析构继续重试。
    bool restore() noexcept {
        if (!active_) return true;
        bool all_ok = true;
        for (std::size_t i = 0; i < page_count_; ++i) {
            DWORD scratch = 0;
            if (fail_protection_restore_once(pages_[i].base) ||
                !VirtualProtect(pages_[i].base, pages_[i].size,
                                pages_[i].original, &scratch)) {
                all_ok = false;
            }
        }
        if (all_ok) active_ = false;
        return all_ok;
    }

    ~ProtectGuard() { restore(); }
};

// 回写字节数可能超过 14 字节 jump；保护区间必须覆盖实际写入范围。
std::size_t protect_length_for(std::size_t write_length) noexcept {
    return write_length > kJumpSize + 4 ? write_length : kJumpSize + 4;
}

void emit_stage(HookDiagnosticStage stage, NativeHookStatus status,
                const NativeHookResult& result, const std::string& detail) noexcept;

// 审查 R4：先完成可能分配的所有步骤，再移交状态。reserve 在锁内但发生在
// move 之前；失败时调用方仍完整持有恢复数据、登记和 trampoline。
bool enqueue_retired(RetiredHook item) noexcept {
    // 审查 T2/T6：受控注入点。生产不设置时恒为 false，不改变任何正常路径。
    if (consume_retire_enqueue_failure_injection()) return false;
    try {
        std::lock_guard<std::recursive_mutex> lock(retired_mutex());
        auto& items = retired_hooks();
        items.reserve(items.size() + 1);
        items.push_back(std::move(item));
        return true;
    } catch (...) {
        return false;
    }
}

void retire_trampoline_only(std::uint8_t* trampoline, const char* reason) noexcept {
    if (!trampoline) return;
    try {
        RetiredHook item;
        item.trampoline = trampoline;
        item.reason = reason ? reason : "install rollback";
        // 入口没有写入补丁；只是内存还不能释放。
        item.detached = true;
        if (!enqueue_retired(std::move(item))) {
            // 入队失败时内存也不能释放：可能仍有线程上下文指向它。
            // 保留映射比销毁仍被引用的资源更可取，并由诊断记录该边界。
            emit_stage(HookDiagnosticStage::install_failed, NativeHookStatus::failed,
                       NativeHookResult{}, "retire queue allocation failed; trampoline retained");
        }
    } catch (...) {
        // 析构/回滚路径不能抛；内存保留，等待下一次 retire/reclaim 显式处理。
    }
}

// 审查 R1/T5：对未断开的退休项尝试重新恢复入口。成功才解除登记并允许回收。
// 审查 T4：本函数是 noexcept 边界，枚举/锁定/回调的任何异常都必须转为
// "保留资源"，不能让异常穿越边界终止进程。
bool retry_detach(RetiredHook& item) noexcept {
    if (item.detached) return true;
    try {
        if (!item.target || item.original_bytes.empty()) return false;
        // T1：读不到入口就是 indeterminate，不是 detached；保留所有权。
        // Y1：保护区间必须覆盖随后要写回的全部原始字节。
        const std::size_t protect_size = protect_length_for(item.original_bytes.size());
        if (!is_executable_memory(item.target, protect_size)) return false;
        std::uint8_t expected[kJumpSize]{};
        write_absolute_jump(expected, item.replacement);
        if (std::memcmp(item.target, expected, kJumpSize) != 0) {
            // 审查 T5：确认入口已不是己方补丁。两条终态分支必须一致地
            // 完成登记交接，否则后续同地址安装会永久 already_owned。
            item.detached = true;
            item.indeterminate = false;
            if (!item.registry_released) {
                release_entry(item.target);
                item.registry_released = true;
            }
            return true;
        }
        ProtectGuard guard;
        if (!guard.apply(item.target, protect_size, PAGE_EXECUTE_READWRITE)) return false;
        bool restored = false;
        {
            // 用安装时登记的线程操作替身，使回收路径也能受控注入失败。
            ThreadFreeze freeze(item.request.thread_ops);
            const bool frozen = !item.request.freeze_threads || freeze.freeze();
            if (frozen) {
                std::memcpy(item.target, item.original_bytes.data(), item.original_bytes.size());
                FlushInstructionCache(GetCurrentProcess(), item.target, item.original_bytes.size());
                restored = true;
            }
            // 审查 V2：finish() 后恢复已开始，不能再直接写入口。
            // 回滚写入必须重新冻结线程；无法隔离就保持入口现状并保留责任。
            const char* rollback_reason = nullptr;
            const std::size_t resume_failures = freeze.finish();
            if (resume_failures != 0 && restored) {
                const bool isolated = write_entry_under_fresh_freeze(
                    item.request.thread_ops, item.request.freeze_threads,
                    static_cast<std::uint8_t*>(item.target), expected, kJumpSize,
                    rollback_reason);
                (void)isolated;
                (void)rollback_reason;
                // V3：入口即使已隔离回滚，恢复责任仍未销账，退休项必须保留。
                restored = false;
            }
        }
        if (!restored) return false;
        // Y2：恢复失败时不失活，析构继续尝试，绝不把 RW 页留在进程里。
        (void)guard.restore();
        item.detached = true;
        item.indeterminate = false;
        if (!item.registry_released) {
            release_entry(item.target);
            item.registry_released = true;
        }
        return true;
    } catch (...) {
        // 异常路径不修改 item 的断开/登记状态，交给下一次回收重试。
        return false;
    }
}

std::string hex_prefix(const std::uint8_t* bytes, std::size_t length) {
    char buffer[192]{};
    std::size_t used = 0;
    for (std::size_t i = 0; i < length && used + 4 < sizeof(buffer); ++i) {
        used += static_cast<std::size_t>(std::snprintf(buffer + used, sizeof(buffer) - used,
                                                       "%02X ", bytes[i]));
    }
    return std::string(buffer);
}

// Every failure path funnels through here. The record carries the resolved
// target and byte counts, so a log line alone identifies the exact stage and
// the memory that caused it - no debugger replay required.
void emit_stage(HookDiagnosticStage stage, NativeHookStatus status,
                const NativeHookResult& result, const std::string& detail) noexcept {
    try {
    HookDiagnosticRecord record;
    record.stage = stage;
    record.status = status;
    record.entry = result.resolved_entry;
    record.resolved_entry = result.resolved_entry;
    record.hops = result.hops;
    record.stolen_bytes = result.stolen_bytes;
    record.relocated = result.relocated;
    record.detail = detail.empty() ? result.detail : detail;
    emit_hook_diagnostic(record);
    } catch (...) {}
}

} // namespace

void set_protection_restore_failure_injection(void* page) noexcept {
    protection_restore_failure_page().store(page, std::memory_order_relaxed);
}

struct NativeHookState final {
    std::uint8_t* target = nullptr;
    std::uint8_t* trampoline = nullptr;
    void* replacement = nullptr;
    std::vector<std::uint8_t> original_bytes;
    std::size_t stolen_length = 0;
    DWORD old_protect = 0;
    bool installed = false;
    NativeHookResult result;
    NativeHookRequest request;   // 最近一次成功安装的请求，reattach 复用
    // 审查 T6：入口断开与资源交接是两个可恢复阶段。entry_detached=true
    // 表示上次 remove 已恢复入口字节，只是资源还没交出去；再次 remove
    // 必须从资源阶段继续，不能重新要求入口仍含己方 jump。
    bool entry_detached = false;
    // X3：阶段 1 已把原字节写回入口，但线程恢复失败且未能建立新的隔离
    // 回滚；此时仍持有所有权和 trampoline，下一次 remove 必须能从资源阶段
    // 继续，而不是要求入口重新出现己方 jump。
    bool original_bytes_restored = false;
    HookEntryState handoff_state = HookEntryState::indeterminate;
    // 审查 T2：固定缓冲，交接记录不依赖临时分配。
    char reason[160]{};
    // 审查 V1：极端情况下 orphan 也满时，State 指针挂进无分配紧急链表。
    NativeHookState* emergency_next = nullptr;
};

namespace {

// 审查 U1：容量不是"够大就行"，而是与安装准入上限严格相等。
constexpr std::size_t kOrphanCapacity = kMaxActiveNativeHooks;

// 审查 T2：析构入队失败时的独立持有者。移动 unique_ptr 不分配内存，
// 所以这条转移路径不会因为 OOM 再次失败，也不依赖即将销毁的实例。
std::array<std::unique_ptr<NativeHookState>, kOrphanCapacity>& orphan_slots() {
    static std::array<std::unique_ptr<NativeHookState>, kOrphanCapacity> slots;
    return slots;
}

// 审查 T1：返回三态。读不到内存时返回 indeterminate，绝不因为读失败
// 就推断"补丁已不在"，否则会提前解除唯一所有权。
HookEntryState inspect_entry(const NativeHookState& state) noexcept {
    if (!state.target || !state.replacement || !state.installed)
        return HookEntryState::indeterminate;
    if (!is_executable_memory(state.target, kJumpSize))
        return HookEntryState::indeterminate;
    std::uint8_t expected[kJumpSize]{};
    write_absolute_jump(expected, state.replacement);
    return std::memcmp(state.target, expected, kJumpSize) == 0
               ? HookEntryState::still_ours
               : HookEntryState::detached;
}

std::atomic_flag& emergency_state_lock() noexcept {
    static std::atomic_flag flag = ATOMIC_FLAG_INIT;
    return flag;
}

std::atomic<NativeHookState*>& emergency_state_head() noexcept {
    static std::atomic<NativeHookState*> head{nullptr};
    return head;
}

// V1/W3：最后一道无分配兜底。只有"首次接管"才增加 fallback 计数；
// 摘取、只读遍历、失败重挂都只是链表操作，不能改变容量占用。
void push_emergency_state(NativeHookState* state) noexcept {
    if (!state) return;
    while (emergency_state_lock().test_and_set(std::memory_order_acquire)) {}
    state->emergency_next = emergency_state_head().load(std::memory_order_relaxed);
    emergency_state_head().store(state, std::memory_order_release);
    fallback_slot_count_ref().fetch_add(1, std::memory_order_relaxed);
    emergency_state_lock().clear(std::memory_order_release);
}

// W3/X1：把单个已计入 fallback 的节点重新挂回，不再次计数。
// 调用方必须先断开该节点与后继的 next；公开链与局部待处理链不得共享后缀。
void relink_emergency_state(NativeHookState* state) noexcept {
    if (!state) return;
    while (emergency_state_lock().test_and_set(std::memory_order_acquire)) {}
    state->emergency_next = emergency_state_head().load(std::memory_order_relaxed);
    emergency_state_head().store(state, std::memory_order_release);
    emergency_state_lock().clear(std::memory_order_release);
}

NativeHookState* detach_emergency_states() noexcept {
    while (emergency_state_lock().test_and_set(std::memory_order_acquire)) {}
    NativeHookState* head = emergency_state_head().exchange(nullptr, std::memory_order_acquire);
    emergency_state_lock().clear(std::memory_order_release);
    return head;
}

std::size_t orphan_count() noexcept {
    std::lock_guard<std::recursive_mutex> lock(retired_mutex());
    std::size_t count = 0;
    for (const auto& slot : orphan_slots()) {
        if (slot) ++count;
    }
    return count;
}

bool stash_orphan(std::unique_ptr<NativeHookState>& state) noexcept {
    if (!state || !state->target) return false;
    std::lock_guard<std::recursive_mutex> lock(retired_mutex());
    for (auto& slot : orphan_slots()) {
        if (!slot) {
            slot = std::move(state);  // noexcept：仅指针移动
            fallback_slot_count_ref().fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

RetiredHookInfo orphan_info(const NativeHookState& state) {
    RetiredHookInfo info;
    info.target = state.target;
    info.trampoline = state.trampoline;
    info.detached = state.handoff_state == HookEntryState::detached;
    info.indeterminate = state.handoff_state == HookEntryState::indeterminate;
    info.original_bytes_preserved = !state.original_bytes.empty();
    // 审查 U1/#3：orphan 没有执行过 release_entry，快照不能报告已释放。
    info.registry_released = false;
    info.reason = state.reason;
    return info;
}

// orphan/紧急交接项提升为正式退休项，复用既有 retry_detach / 回收逻辑。
// 此处允许分配：调用点是显式 reclaim，不是析构。
bool promote_state_to_retired(NativeHookState& slot, RetiredHookInfo* info) noexcept {
    const bool detached = slot.handoff_state == HookEntryState::detached;
    void* const target = slot.target;
    RetiredHook item;
    item.target = slot.target;
    item.trampoline = slot.trampoline;
    try {
        item.original_bytes = slot.original_bytes;
        item.request = slot.request;
        item.reason = slot.reason;
    } catch (...) {
        return false;  // 保持原样，下一次再试。
    }
    if (info) *info = orphan_info(slot);
    item.old_protect = slot.old_protect;
    item.replacement = slot.replacement;
    item.stolen_length = slot.stolen_length;
    item.detached = detached;
    item.indeterminate = slot.handoff_state == HookEntryState::indeterminate;
    item.registry_released = detached;
    if (!enqueue_retired(std::move(item))) return false;
    if (detached) release_entry(target);
    // 计数在 stash_orphan/push_emergency_state 交接时已加，这里减掉。
    fallback_slot_count_ref().fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void promote_orphans() noexcept {
    std::lock_guard<std::recursive_mutex> lock(retired_mutex());
    for (auto& slot : orphan_slots()) {
        if (!slot) continue;
        if (promote_state_to_retired(*slot, nullptr)) slot.reset();
    }
    // V1：紧急链表里的 State 与 orphan 等价，统一提升。
    NativeHookState* head = detach_emergency_states();
    while (head) {
        NativeHookState* current = head;
        // X1：先把当前节点从待处理链中断开。后续节点只由局部 head 持有；
        // 当前节点提升失败时只能重挂这一个节点，不能把未处理后缀一起发布。
        head = current->emergency_next;
        current->emergency_next = nullptr;
        std::unique_ptr<NativeHookState> owner(current);
        if (!promote_state_to_retired(*owner, nullptr)) {
            // 入队失败：原样挂回紧急链表，不丢所有权；计数没有离场，不能重加。
            owner.release();
            relink_emergency_state(current);
            continue;
        }
    }
}

std::size_t emergency_state_count() noexcept {
    // W3：只读查询不能改变所有权，也不能触碰 fallback 计数。
    while (emergency_state_lock().test_and_set(std::memory_order_acquire)) {}
    std::size_t count = 0;
    for (NativeHookState* item = emergency_state_head().load(std::memory_order_relaxed);
         item != nullptr; item = item->emergency_next) ++count;
    emergency_state_lock().clear(std::memory_order_release);
    return count;
}


} // namespace

const char* native_hook_status_text(NativeHookStatus status) noexcept {
    switch (status) {
        case NativeHookStatus::ok: return "ok";
        case NativeHookStatus::invalid_argument: return "invalid_argument";
        case NativeHookStatus::unsupported_platform: return "unsupported_platform";
        case NativeHookStatus::chain_too_deep: return "chain_too_deep";
        case NativeHookStatus::decode_failed: return "decode_failed";
        case NativeHookStatus::allocation_failed: return "allocation_failed";
        case NativeHookStatus::protection_failed: return "protection_failed";
        case NativeHookStatus::already_owned: return "already_owned";
        case NativeHookStatus::not_installed: return "not_installed";
        case NativeHookStatus::restore_failed: return "restore_failed";
        case NativeHookStatus::mono_module_missing: return "mono_module_missing";
        case NativeHookStatus::mono_symbol_missing: return "mono_symbol_missing";
        case NativeHookStatus::mono_not_attached: return "mono_not_attached";
        case NativeHookStatus::mono_assembly_missing: return "mono_assembly_missing";
        case NativeHookStatus::mono_class_missing: return "mono_class_missing";
        case NativeHookStatus::mono_method_missing: return "mono_method_missing";
        case NativeHookStatus::not_compiled: return "not_compiled";
        case NativeHookStatus::foreign_patch: return "foreign_patch";
        case NativeHookStatus::unreadable_memory: return "unreadable_memory";
        case NativeHookStatus::thread_freeze_failed: return "thread_freeze_failed";
        case NativeHookStatus::lifecycle_policy_missing: return "lifecycle_policy_missing";
        case NativeHookStatus::failed: return "failed";
    }
    return "failed";
}

NativeMethodHook::NativeMethodHook() noexcept : state_(std::make_unique<NativeHookState>()) {}

NativeMethodHook::~NativeMethodHook() noexcept {
    // 审查 R4/U2：析构不抛，但吞异常不等于放弃所有权。
    try {
        if (!state_ || !state_->installed) return;
        const NativeHookResult result = remove();
        if (result.ok()) return;
        // 审查 T1：三态判定。读不到入口不等于已断开，不能一律解除登记。
        if (state_ && state_->target)
            retire_current(result.detail.c_str(), inspect_entry(*state_));
    } catch (...) {
        // 审查 U2：remove 在枚举/字符串等路径抛出时同样要交接。
        // 不再调用可能抛的 remove；按实测入口三态把 State 移入退休/orphan。
        if (state_ && state_->installed && state_->target)
            retire_current("destructor: remove threw", inspect_entry(*state_));
    }
}

NativeMethodHook::NativeMethodHook(NativeMethodHook&& other) noexcept
    : state_(std::move(other.state_)) {}

bool NativeMethodHook::installed() const noexcept {
    return state_ && state_->installed;
}

const NativeHookResult& NativeMethodHook::last_result() const noexcept {
    // Y4：moved-from/已交接实例仍可安全查询。
    static const NativeHookResult empty_result;
    return state_ ? state_->result : empty_result;
}

const NativeHookRequest& NativeMethodHook::request() const noexcept {
    static const NativeHookRequest empty_request;
    return state_ ? state_->request : empty_request;
}

bool NativeMethodHook::verify() const noexcept {
    // 保留 bool 语义：读不到也算 false。所有权判断必须用 entry_state()。
    return state_ && inspect_entry(*state_) == HookEntryState::still_ours;
}

HookEntryState NativeMethodHook::entry_state() const noexcept {
    if (!state_ || !state_->installed) return HookEntryState::detached;
    return inspect_entry(*state_);
}

void NativeMethodHook::retire_current(const char* reason, HookEntryState state) noexcept {
    if (!state_ || !state_->target) return;
    const bool detached = state == HookEntryState::detached;
    try {
        RetiredHook item;
        item.target = state_->target;
        item.trampoline = state_->trampoline;
        // 先复制再入队：入队失败时原状态仍完整。
        item.original_bytes = state_->original_bytes;
        item.old_protect = state_->old_protect;
        item.request = state_->request;
        item.reason = reason ? reason : "";
        item.replacement = state_->replacement;
        item.stolen_length = state_->stolen_length;
        item.detached = detached;
        item.indeterminate = state == HookEntryState::indeterminate;
        // 入队成功后紧接着执行 release_entry；快照字段反映该实际动作。
        item.registry_released = detached;
        if (!enqueue_retired(std::move(item))) {
            // 审查 T2：入队失败时实例马上就要销毁，复制保护不够。
            // 把整个 State 移入固定容量 orphan 槽：移动 unique_ptr 不分配，
            // 该转移路径不会因为 OOM 再次失败。
            state_->handoff_state = state;
            std::snprintf(state_->reason, sizeof(state_->reason), "%s",
                          reason ? reason : "retire");
            bool handed_off = stash_orphan(state_);
            if (!handed_off) {
                // 审查 V1：固定槽满也不能让唯一状态随实例析构消失。
                // 交出指针所有权，挂进无分配紧急链表；登记保持 fail-closed。
                NativeHookState* raw = state_.release();
                push_emergency_state(raw);
                handed_off = raw != nullptr;
            }
            if (handed_off) {
                // State 已移交给独立持有者，实例不再计入活跃 owner。
                release_active_owner();
            } else {
                emit_stage(HookDiagnosticStage::remove_failed, NativeHookStatus::failed,
                           {}, "retire queue and emergency handoff exhausted");
            }
            return;
        }
        // 只有入口被确认断开才释放登记；读不到/仍挂着己方 jump 都保留。
        if (detached) release_entry(state_->target);
        release_active_owner();
        *state_ = NativeHookState{};
    } catch (...) {
        // 异常同样不能让恢复数据随实例消失。
        if (!state_) return;
        state_->handoff_state = state;
        bool handed_off = stash_orphan(state_);
        if (!handed_off) {
            NativeHookState* raw = state_.release();
            push_emergency_state(raw);
            handed_off = raw != nullptr;
        }
        if (handed_off) {
            release_active_owner();
        } else {
            emit_stage(HookDiagnosticStage::remove_failed, NativeHookStatus::failed,
                       {}, "retire exception and emergency handoff exhausted");
        }
    }
}

std::size_t NativeMethodHook::active_hook_count() {
    return active_hook_count_ref().load(std::memory_order_relaxed);
}

std::size_t NativeMethodHook::fallback_slot_count() noexcept {
    return fallback_slot_count_ref().load(std::memory_order_relaxed);
}

std::size_t NativeMethodHook::pending_resume_count() noexcept {
    return pending_resume_count_ref().load(std::memory_order_relaxed);
}

std::size_t NativeMethodHook::paused_thread_count() noexcept {
    return paused_thread_count_ref().load(std::memory_order_relaxed);
}

std::size_t NativeMethodHook::deferred_resume_record_count() noexcept {
    return deferred_release_count_ref().load(std::memory_order_relaxed);
}

NativeHookResult NativeMethodHook::retry_pending_resumes() noexcept {
    NativeHookResult result;
    const std::size_t remaining = retry_pending_resume_records();
    result.status = remaining == 0 ? NativeHookStatus::ok : NativeHookStatus::thread_freeze_failed;
    char detail[64]{};
    std::snprintf(detail, sizeof(detail), "pending_resume=%zu", remaining);
    try { result.detail = detail; } catch (...) {}
    return result;
}

std::size_t NativeMethodHook::retired_hook_count() {
    const std::size_t orphans = orphan_count();
    const std::size_t emergency = emergency_state_count();
    std::lock_guard<std::recursive_mutex> lock(retired_mutex());
    return retired_hooks().size() + orphans + emergency;
}

std::vector<RetiredHookInfo> NativeMethodHook::retired_hooks_snapshot() {
    std::vector<RetiredHookInfo> result;
    {
        std::lock_guard<std::recursive_mutex> lock(retired_mutex());
        result.reserve(retired_hooks().size() + orphan_slots().size());
        for (const RetiredHook& item : retired_hooks()) {
            RetiredHookInfo info;
            info.target = item.target;
            info.trampoline = item.trampoline;
            info.detached = item.detached;
            info.indeterminate = item.indeterminate;
            info.original_bytes_preserved = !item.original_bytes.empty();
            info.registry_released = item.registry_released;
            info.reason = item.reason;
            result.push_back(std::move(info));
        }
        // 审查 T2：入队失败接管的 orphan 也必须可查询、可推进。
        for (const auto& slot : orphan_slots()) {
            if (slot) result.push_back(orphan_info(*slot));
        }
        // 审查 V1/W3：紧急交接项与 orphan 同样可观察；只读遍历不重挂、不计数。
        while (emergency_state_lock().test_and_set(std::memory_order_acquire)) {}
        for (NativeHookState* item = emergency_state_head().load(std::memory_order_relaxed);
             item != nullptr; item = item->emergency_next) {
            try { result.push_back(orphan_info(*item)); } catch (...) {}
        }
        emergency_state_lock().clear(std::memory_order_release);
    }
    return result;
}

void NativeMethodHook::set_lifecycle_policy(const HookLifecyclePolicy& policy) {
    set_global_hook_lifecycle(policy.can_reclaim, policy.context);
}

bool NativeMethodHook::has_lifecycle_policy() {
    return has_global_hook_lifecycle();
}

NativeHookResult NativeMethodHook::reclaim_retired_hooks(bool force) {
    NativeHookResult result;
    result.status = NativeHookStatus::ok;
    std::lock_guard<std::recursive_mutex> modification(modification_mutex());
    // 恢复责任未销账时既不能修改入口，也不能释放已断开入口的 trampoline。
    const std::size_t pending = retry_pending_resume_records_locked();
    const bool resume_obligations_remain =
        pending != 0 || paused_thread_count_ref().load(std::memory_order_acquire) != 0;
    // 审查 T2：先把析构失败接管的 orphan 提升为正式退休项，再走统一回收。
    promote_orphans();
    // 审查 R5：宿主回调在 retired_mutex 外执行，允许回调内只读查询队列。
    const bool safe = force || can_reclaim_now();
    std::size_t reclaimed = 0;
    std::size_t deferred = 0;
    std::size_t retried = 0;
    std::size_t undetached = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(retired_mutex());
        auto& items = retired_hooks();
        for (auto it = items.begin(); it != items.end();) {
            if (resume_obligations_remain) {
                ++deferred;
                ++it;
                continue;
            }
            if (!it->detached) {
                // R1：未断开的项先尝试恢复入口；失败则继续持有，不当作完成。
                if (!retry_detach(*it)) {
                    ++undetached;
                    ++deferred;
                    ++it;
                    continue;
                }
                ++retried;
            }
            if (!safe) { ++deferred; ++it; continue; }
            if (it->trampoline) VirtualFree(it->trampoline, 0, MEM_RELEASE);
            ++reclaimed;
            it = items.erase(it);
        }
    }
    result.detail = "reclaimed=" + std::to_string(reclaimed) +
                    " deferred=" + std::to_string(deferred) +
                    " retried=" + std::to_string(retried) +
                    " undetached_kept=" + std::to_string(undetached);
    return result;
}

NativeHookResult NativeMethodHook::reattach() {
    std::lock_guard<std::recursive_mutex> modification(modification_mutex());
    if (!state_ || !state_->installed) {
        NativeHookResult result;
        result.status = NativeHookStatus::not_installed;
        result.detail = "no active hook to reattach";
        if (state_) state_->result = result;
        return result;
    }
    // 己方 jump 还在：无需重挂，直接返回当前结果。
    if (verify()) return state_->result;

    // 审查 F4：不再调用会失败的 remove()（它会保留 installed=true，
    // 随后 install() 必然 already_owned）。先重新走链判断能否接管，
    // 允许时才把旧资源转退休并清空状态，再走完整 install。
    const NativeHookRequest request = state_->request;
    auto chain = walk_patch_chain(request.entry, request.replacement, request.max_hops,
                                  request.origin_module_hint.c_str(), request.trusted_origin,
                                  true);
    if (!chain.ok()) {
        NativeHookResult result;
        result.status = chain.status;
        result.resolved_entry = chain.origin;
        result.detail = "reattach chain resolution failed: " + chain.detail;
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }
    const bool has_external_jump = !chain.hops.empty() &&
                                   chain.hops.front().shape != JumpShape::none;
    if (has_external_jump &&
        (request.policy == CoexistencePolicy::reject_unknown || !request.allow_third_party)) {
        NativeHookResult result;
        result.status = NativeHookStatus::foreign_patch;
        result.resolved_entry = chain.origin;
        result.detail = "entry was modified externally; refuse reattach under current policy";
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }

    // verify() 失败后按实测三态交接：读不到入口时保留登记，不冒充已断开。
    retire_current("reattach: stale ownership released", entry_state());
    return install(request);
}

NativeHookResult NativeMethodHook::install(const NativeHookRequest& request) {
    std::lock_guard<std::recursive_mutex> modification(modification_mutex());
    // 审查 T2：入队失败时 state_ 可能已被整体移入 orphan 槽。
    if (!state_) state_ = std::make_unique<NativeHookState>();
    NativeHookResult result;
    result.status = NativeHookStatus::failed;
    emit_stage(HookDiagnosticStage::install_begin, NativeHookStatus::ok, result,
               "request entry=" + hex_prefix(reinterpret_cast<const std::uint8_t*>(&request.entry),
                                             sizeof(request.entry)) +
                   " max_hops=" + std::to_string(request.max_hops) +
                   " freeze=" + (request.freeze_threads ? "1" : "0"));

    if (state_->installed) {
        result.status = NativeHookStatus::already_owned;
        result.resolved_entry = state_->target;
        result.trampoline = state_->trampoline;
        result.stolen_bytes = static_cast<std::uint32_t>(state_->stolen_length);
        result.detail = "this instance already owns a hook; call remove() first";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, {});
        return result;
    }

    *state_ = NativeHookState{};
    // 审查 F6：entry 与 replacement 相同会形成自跳转，必须在写内存前拒绝。
    if (!request.entry || !request.replacement || request.entry == request.replacement) {
        result.status = NativeHookStatus::invalid_argument;
        result.detail = "entry and replacement must be non-null and distinct";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, {});
        return result;
    }
    if (request.max_hops == 0 || request.max_hops > kMaxReasonableHops) {
        result.status = NativeHookStatus::invalid_argument;
        result.detail = "max_hops must be in [1, 64]";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, {});
        return result;
    }
    // Y5：自定义替身缺函数指针会在 ThreadFreeze 内直接空调用。安装前拒绝，
    // 不用异常或崩溃暴露配置错误。
    if (request.freeze_threads && request.thread_ops) {
        const ThreadOperations& ops = *request.thread_ops;
        if (!ops.enumerate || !ops.open || !ops.suspend || !ops.resume ||
            !ops.get_context || !ops.set_context || !ops.close) {
            result.status = NativeHookStatus::invalid_argument;
            result.detail = "incomplete thread_ops for frozen install";
            state_->result = result;
            emit_stage(HookDiagnosticStage::install_failed, result.status, result, {});
            return result;
        }
    }
    if (!is_executable_memory(request.entry, kJumpSize) ||
        !is_executable_memory(request.replacement, 1)) {
        result.status = NativeHookStatus::invalid_argument;
        result.detail = "entry or replacement is not executable mapped memory";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, {});
        return result;
    }

    // 重复安装快路径：入口已被本库占用时直接报 already_owned，
    // 避免 PatchChain 把己方 jump 误判为外部补丁而报 foreign_patch。
    if (is_claimed(request.entry)) {
        result.status = NativeHookStatus::already_owned;
        result.resolved_entry = request.entry;
        result.detail = "entry is already claimed by another NativeMethodHook";
        state_->result = result;
        emit_stage(HookDiagnosticStage::claim_entry, result.status, result, result.detail);
        return result;
    }

    // 审查 V1：活跃实例 + 已占用兜底槽必须给每个活跃实例留一个独立槽。
    // 放在 claim 快路径之后，保持 already_owned 的既有诊断语义。
    const std::size_t reserved = active_hook_count_ref().load(std::memory_order_relaxed) +
                                 fallback_slot_count_ref().load(std::memory_order_relaxed);
    if (reserved >= kMaxActiveNativeHooks) {
        result.status = NativeHookStatus::failed;
        result.detail = "active hook capacity exhausted; handoff reserves a free slot";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, result.detail);
        return result;
    }

    // 走统一 PatchChain：识别 6 种跳板并判定归属，未知一律 foreign_patch。
    auto chain = walk_patch_chain(request.entry, request.replacement, request.max_hops,
                                  request.origin_module_hint.c_str(), request.trusted_origin,
                                  true);
    if (!chain.ok()) {
        result.status = chain.status;
        result.hops = static_cast<std::uint32_t>(chain.hops.size());
        result.detail = "patch chain: " + chain.detail;
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }

    const bool has_external_jump = !chain.hops.empty() &&
                                   chain.hops.front().shape != JumpShape::none;
    if (has_external_jump && request.policy == CoexistencePolicy::reject_unknown) {
        result.status = NativeHookStatus::foreign_patch;
        result.hops = static_cast<std::uint32_t>(chain.hops.size());
        result.detail = "entry carries external jump under reject_unknown policy";
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }
    if (has_external_jump && !request.allow_third_party) {
        result.status = NativeHookStatus::foreign_patch;
        result.hops = static_cast<std::uint32_t>(chain.hops.size());
        result.detail = "external jump requires allow_third_party=true";
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }

    std::uint8_t* target = nullptr;
    if (request.policy == CoexistencePolicy::head_insert) {
        // 抢占入口：patch 原始 entry，第三方跳板随 stolen bytes 搬进 trampoline；
        // 后续 replacement 调 trampoline 时会原样重放第三方链。
        target = static_cast<std::uint8_t*>(request.entry);
    } else {
        // reject_unknown / follow_origin 都 patch 链尾原始代码。
        // follow_origin 要求 origin 确认为目标代码（原生模块证据或可信来源）。
        if (request.policy == CoexistencePolicy::follow_origin && !chain.origin_is_method) {
            result.status = NativeHookStatus::foreign_patch;
            result.detail = "follow_origin requires origin_is_method; " + chain.detail;
            state_->result = result;
            emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
            return result;
        }
        target = static_cast<std::uint8_t*>(chain.origin);
    }
    if (!target) {
        result.status = NativeHookStatus::decode_failed;
        result.detail = "patch chain produced null origin";
        state_->result = result;
        emit_stage(HookDiagnosticStage::patch_chain, result.status, result, result.detail);
        return result;
    }

    result.resolved_entry = target;
    result.hops = static_cast<std::uint32_t>(chain.hops.size());
    result.detail = "policy=" + std::to_string(static_cast<int>(request.policy)) +
                    " " + chain.detail;
    emit_stage(HookDiagnosticStage::resolve_entry, NativeHookStatus::ok, result, {});

    if (!claim_entry(target)) {
        result.status = NativeHookStatus::already_owned;
        result.detail = "resolved entry is already owned by NativeMethodHook";
        state_->result = result;
        emit_stage(HookDiagnosticStage::claim_entry, result.status, result, {});
        return result;
    }

    InstallGuard guard;
    guard.target = target;
    guard.target_claimed = true;

    auto fail = [&](NativeHookStatus status, const std::string& detail) {
        result.status = status;
        result.detail = detail;
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, status, result, detail);
        return result;
    };

    if (!is_executable_memory(target, kMaxStolenBytes + kJumpSize + 16)) {
        return fail(NativeHookStatus::decode_failed,
                    "not enough contiguous executable bytes after resolved entry");
    }

    std::vector<std::uint8_t> stolen;
    std::vector<Relocation> relocations;
    while (stolen.size() < kJumpSize) {
        Instruction instruction;
        const std::size_t available = kMaxStolenBytes - stolen.size();
        if (!decode_instruction(target + stolen.size(), available, instruction) ||
            stolen.size() + instruction.length > kMaxStolenBytes) {
            std::ostringstream message;
            message << "unsafe prologue at offset " << stolen.size()
                    << ": " << hex_prefix(target + stolen.size(), 16);
            return fail(NativeHookStatus::decode_failed, message.str());
        }
        if (instruction.has_rip_disp) {
            Relocation relocation;
            relocation.kind = Relocation::Kind::rip_disp;
            relocation.source_offset = static_cast<std::uint32_t>(stolen.size());
            relocation.disp_offset = instruction.rip_disp_offset;
            relocation.instruction_length = instruction.length;
            std::memcpy(&relocation.original_disp,
                        target + stolen.size() + instruction.rip_disp_offset,
                        sizeof(relocation.original_disp));
            relocations.push_back(relocation);
        }
        if (instruction.has_relative_branch) {
            Relocation relocation;
            relocation.kind = Relocation::Kind::relative_branch;
            relocation.source_offset = static_cast<std::uint32_t>(stolen.size());
            relocation.disp_offset = instruction.branch_disp_offset;
            relocation.instruction_length = instruction.length;
            relocation.branch_target = instruction.branch_target;
            relocations.push_back(relocation);
        }
        const std::uint8_t* source = target + stolen.size();
        stolen.insert(stolen.end(), source, source + instruction.length);
    }

    std::uint8_t* trampoline = allocate_trampoline(target);
    if (!trampoline) {
        return fail(NativeHookStatus::allocation_failed, "trampoline allocation failed");
    }
    guard.trampoline = trampoline;
    guard.trampoline_allocated = true;

    std::memset(trampoline, 0x90, kTrampolineSize);
    std::memcpy(trampoline, stolen.data(), stolen.size());
    const auto origin_begin = reinterpret_cast<std::uintptr_t>(target);
    const auto origin_end = origin_begin + stolen.size();
    std::size_t stub_used = 0;
    for (const Relocation& relocation : relocations) {
        const auto instruction_address = reinterpret_cast<std::int64_t>(
            trampoline + relocation.source_offset);
        if (relocation.kind == Relocation::Kind::relative_branch) {
            // 审查 F1：分支目标若落在被搬迁的原序言里，那几个字节已被入口 jump
            // 覆盖；必须改指向 trampoline 中的同偏移副本，不能保留原绝对地址。
            void* effective = relocation.branch_target;
            const auto branch_addr = reinterpret_cast<std::uintptr_t>(effective);
            if (branch_addr >= origin_begin && branch_addr < origin_end) {
                effective = trampoline + (branch_addr - origin_begin);
            }
            // E8/E9 的 rel32 从下一条指令算起。先直算到目标；
            // 越界则改用页内 FF25 stub 做长跳，保持偷取字节长度不变。
            const auto instruction_end = instruction_address + 5;
            std::int64_t rewritten = reinterpret_cast<std::int64_t>(effective) - instruction_end;
            if (rewritten > 0x7FFFFFFFLL || rewritten < -0x80000000LL) {
                if (stub_used >= kStubCapacity) {
                    return fail(NativeHookStatus::decode_failed,
                                "relative branch out of int32 range and stubs exhausted");
                }
                std::uint8_t* stub = trampoline + kStubBase + stub_used * kStubSize;
                write_absolute_jump(stub, effective);
                ++stub_used;
                rewritten = reinterpret_cast<std::int64_t>(stub) - instruction_end;
                if (rewritten > 0x7FFFFFFFLL || rewritten < -0x80000000LL) {
                    return fail(NativeHookStatus::decode_failed,
                                "stub address out of rel32 range from trampoline");
                }
            }
            const auto value = static_cast<std::int32_t>(rewritten);
            std::memcpy(trampoline + relocation.source_offset + relocation.disp_offset,
                        &value, sizeof(value));
            continue;
        }
        const auto source = reinterpret_cast<std::int64_t>(target + relocation.source_offset);
        std::int64_t rewritten =
            static_cast<std::int64_t>(relocation.original_disp) + (source - instruction_address);
        // 同样处理 RIP 相对数据引用指向被搬迁区间的情况。
        const auto rip_target = source + relocation.instruction_length + relocation.original_disp;
        if (static_cast<std::uintptr_t>(rip_target) >= origin_begin &&
            static_cast<std::uintptr_t>(rip_target) < origin_end) {
            rewritten = reinterpret_cast<std::int64_t>(
                            trampoline + (static_cast<std::uintptr_t>(rip_target) - origin_begin)) -
                        (instruction_address + relocation.instruction_length);
        }
        if (rewritten > 0x7FFFFFFFLL || rewritten < -0x80000000LL) {
            return fail(NativeHookStatus::decode_failed, "RIP displacement is out of int32 range");
        }
        const auto value = static_cast<std::int32_t>(rewritten);
        std::memcpy(trampoline + relocation.source_offset + relocation.disp_offset,
                    &value, sizeof(value));
    }
    write_absolute_jump(trampoline + stolen.size(), target + stolen.size());

    // Keep a raw backup on the trampoline page. remove() restores from the
    // owning State, but the page copy preserves Harmony's fail-safe layout.
    std::memcpy(trampoline + kBackupOffset, stolen.data(), stolen.size());
    const auto stolen_length32 = static_cast<std::uint32_t>(stolen.size());
    std::memcpy(trampoline + kLengthOffset, &stolen_length32, sizeof(stolen_length32));
    FlushInstructionCache(GetCurrentProcess(), trampoline, stolen.size() + kJumpSize);
    result.stolen_bytes = static_cast<std::uint32_t>(stolen.size());
    result.relocated = static_cast<std::uint32_t>(relocations.size());
    emit_stage(HookDiagnosticStage::build_trampoline, NativeHookStatus::ok, result, {});
    DWORD scratch = 0;
    if (!VirtualProtect(trampoline, kTrampolineSize, PAGE_EXECUTE_READ, &scratch)) {
        return fail(NativeHookStatus::protection_failed, "could not make trampoline executable");
    }

    // Y1：保护范围必须覆盖实际写入的 stolen 字节，而不只是 14 字节 jump。
    ProtectGuard protect_guard;
    if (!protect_guard.apply(target, protect_length_for(stolen.size()),
                             PAGE_EXECUTE_READWRITE)) {
        return fail(NativeHookStatus::protection_failed, "could not make target writable");
    }

    // 审查 F9：所有可能抛异常的准备（请求复制、字符串构造）都放在写补丁之前。
    NativeHookState pending;
    pending.target = target;
    pending.trampoline = trampoline;
    pending.replacement = request.replacement;
    pending.original_bytes = std::move(stolen);
    pending.stolen_length = pending.original_bytes.size();
    pending.old_protect = protect_guard.first_original();
    pending.request = request;
    const std::string success_detail = "installed; stolen=" +
        hex_prefix(pending.original_bytes.data(), pending.original_bytes.size());

    NativeHookStatus freeze_status = NativeHookStatus::ok;
    const char* freeze_reason = nullptr;
    bool written = false;
    bool keep_patch_ownership = false;
    {
        ThreadFreeze freeze(request.thread_ops);
        if (request.freeze_threads) {
            // 审查 F8/R3：暂停区间内只记录状态码和字面串，不构造字符串、不分发诊断。
            if (!freeze.freeze()) {
                freeze_status = NativeHookStatus::thread_freeze_failed;
                freeze_reason = "thread snapshot/suspend failed; no patch written";
            } else if (!freeze.redirect_ip_inside(target, pending.stolen_length, trampoline)) {
                freeze_status = NativeHookStatus::thread_freeze_failed;
                freeze_reason = "thread context redirection failed; no patch written";
                // R2：回滚失败的线程仍可能执行 trampoline，内存不能释放。
                if (freeze.stray_contexts() != 0) {
                    guard.retire_on_failure = true;
                    guard.retire_reason = "thread context rollback incomplete";
                }
            }
        }
        if (freeze_status == NativeHookStatus::ok) {
            write_absolute_jump(target, request.replacement);
            FlushInstructionCache(GetCurrentProcess(), target, kJumpSize);
            written = true;
        }
        // 审查 V2/V3：finish() 之后不再直接写目标字节。恢复失败时，
        // 回滚入口必须重新建立冻结区间；失败的恢复责任进入独立责任表。
        const std::size_t resume_failures = freeze.finish();
        if (resume_failures != 0) {
            freeze_status = NativeHookStatus::thread_freeze_failed;
            freeze_reason = "thread resume failed; resume obligations retained";
            if (written) {
                const char* rollback_reason = nullptr;
                const bool rolled_back = write_entry_under_fresh_freeze(
                    request.thread_ops, request.freeze_threads, target,
                    pending.original_bytes.data(), pending.original_bytes.size(),
                    rollback_reason);
                if (rolled_back) {
                    written = false;
                    freeze_reason = "thread resume failed; isolated patch rollback, trampoline retained";
                    guard.retire_on_failure = true;
                    guard.retire_reason = "thread resume failed";
                } else {
                    // 无法证明隔离：补丁留在入口，State 必须继续持有 trampoline。
                    freeze_reason = rollback_reason;
                    keep_patch_ownership = true;
                }
            } else {
                guard.retire_on_failure = true;
                guard.retire_reason = "thread resume failed";
            }
        }
    }
    // 到这里之后不再有抛异常的操作，提交只是无异常的状态移交。
    // Y2：失败时保持 active，析构继续逐页恢复。
    const bool restore_ok = protect_guard.restore();

    if (keep_patch_ownership) {
        // V2：补丁已经写入但回滚无法安全执行。不能释放 trampoline/登记；
        // 以失败状态返回，实例保持 installed，交给 remove/析构继续收尾。
        guard.committed = true;
        *state_ = std::move(pending);
        state_->installed = true;
        active_hook_count_ref().fetch_add(1, std::memory_order_relaxed);
        result.status = NativeHookStatus::thread_freeze_failed;
        result.detail = freeze_reason ? freeze_reason : "thread resume failed; ownership retained";
        state_->result = result;
        emit_stage(HookDiagnosticStage::install_failed, result.status, result, result.detail);
        return result;
    }

    // 所有线程已恢复，现在才构造详情并调用宿主 sink。
    if (freeze_status != NativeHookStatus::ok) return fail(freeze_status, freeze_reason);
    guard.committed = true;
    *state_ = std::move(pending);
    state_->installed = true;
    active_hook_count_ref().fetch_add(1, std::memory_order_relaxed);

    result.status = NativeHookStatus::ok;
    result.trampoline = trampoline;
    result.stolen_bytes = static_cast<std::uint32_t>(state_->stolen_length);
    result.relocated = static_cast<std::uint32_t>(relocations.size());
    result.detail = success_detail;
    if (!restore_ok) {
        // 补丁已生效但页保护没能恢复：保留状态让 remove 能清理，
        // 同时把异常写进诊断，绝不谎报完全成功。
        result.detail += "; warning=target protection restore failed";
        emit_stage(HookDiagnosticStage::patch_memory, NativeHookStatus::protection_failed,
                   result, "target protection restore failed after patch");
    }
    state_->result = result;
    emit_stage(HookDiagnosticStage::install_ok, NativeHookStatus::ok, result, {});
    return result;
}

NativeHookResult NativeMethodHook::remove() {
    std::lock_guard<std::recursive_mutex> modification(modification_mutex());
    if (!state_) {
        NativeHookResult result;
        result.status = NativeHookStatus::not_installed;
        result.detail = "no hook state (moved-from or handed off)";
        return result;
    }
    NativeHookResult result;
    result.resolved_entry = state_->target;
    result.trampoline = state_->trampoline;
    result.stolen_bytes = static_cast<std::uint32_t>(state_->stolen_length);
    emit_stage(HookDiagnosticStage::remove_begin, NativeHookStatus::ok, result, {});

    if (!state_->installed || !state_->target || !state_->trampoline) {
        result.status = NativeHookStatus::not_installed;
        result.detail = "no active hook";
        state_->result = result;
        emit_stage(HookDiagnosticStage::remove_failed, result.status, result, {});
        return result;
    }

    // Y3：恢复责任未销账时不能继续修改入口或释放 trampoline。先尝试公开重试，
    // 仍失败就保持所有权，让调用方在线程恢复后再调用 remove。
    if (retry_pending_resume_records() != 0 ||
        paused_thread_count_ref().load(std::memory_order_acquire) != 0) {
        result.status = NativeHookStatus::thread_freeze_failed;
        result.detail = "pending thread resume obligations; retry before remove";
        state_->result = result;
        emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
        return result;
    }

    // 审查 T6：remove 拆成两个可恢复阶段。
    // 阶段 1 断开入口；阶段 2 交接 trampoline。上一次若卡在阶段 2，
    // entry_detached 已置位，本次必须直接从阶段 2 继续。
    bool restore_ok = true;
    if (!state_->entry_detached) {
        // 审查 F10/Y1：代码页可能已被回收，且回写长度大于 jump；按实际写入范围校验。
        const std::size_t restore_size = protect_length_for(state_->original_bytes.size());
        if (!is_executable_memory(state_->target, restore_size)) {
            result.status = NativeHookStatus::unreadable_memory;
            result.detail = "target code page is no longer readable";
            state_->result = result;
            emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
            return result;
        }
        std::uint8_t expected[kJumpSize]{};
        write_absolute_jump(expected, state_->replacement);
        if (state_->original_bytes_restored) {
            // X3：上一轮已经把库自己的原字节写回入口，但线程恢复未完成。
            // 只有仍匹配原字节才允许进入资源阶段；外部改动仍按拒绝处理。
            const std::size_t original_size = state_->original_bytes.size();
            if (original_size < kJumpSize ||
                !is_executable_memory(state_->target, original_size) ||
                std::memcmp(state_->target, state_->original_bytes.data(), original_size) != 0) {
                result.status = NativeHookStatus::restore_failed;
                result.detail = "target no longer contains restored original bytes; refusing to overwrite another patch";
                state_->result = result;
                emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
                return result;
            }
            state_->entry_detached = true;
            state_->original_bytes_restored = false;
        } else {
            if (std::memcmp(state_->target, expected, kJumpSize) != 0) {
                result.status = NativeHookStatus::restore_failed;
                result.detail = "target no longer contains our jump; refusing to overwrite another patch";
                state_->result = result;
                emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
                return result;
            }

            ProtectGuard protect_guard;
            if (!protect_guard.apply(state_->target, restore_size, PAGE_EXECUTE_READWRITE)) {
                result.status = NativeHookStatus::protection_failed;
                result.detail = "could not make target writable for restore";
                state_->result = result;
                emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
                return result;
            }

            // Restore every stolen byte, not just the 12 bytes we wrote.
            // 审查 R3/T3：暂停区间内不做可阻塞的诊断/宿主回调，恢复后才分发。
            bool freeze_ok = true;
            bool resume_failed = false;
            {
                ThreadFreeze freeze(state_->request.thread_ops);
                if (state_->request.freeze_threads) freeze_ok = freeze.freeze();
                if (freeze_ok) {
                    std::memcpy(state_->target, state_->original_bytes.data(),
                                state_->original_bytes.size());
                    FlushInstructionCache(GetCurrentProcess(), state_->target,
                                          state_->original_bytes.size());
                }
                // 审查 V2/V3：finish() 后不再直接写入口。恢复失败若要写回
                // 己方 jump，必须先建立新的冻结区间；失败的恢复责任独立保留。
                resume_failed = freeze.finish() != 0;
                if (resume_failed && freeze_ok) {
                    const char* rollback_reason = nullptr;
                    if (write_entry_under_fresh_freeze(state_->request.thread_ops,
                                                       state_->request.freeze_threads,
                                                       state_->target, expected, kJumpSize,
                                                       rollback_reason)) {
                        result.detail = "thread resume failed; isolated entry rollback, retry required";
                    } else {
                        // X3：隔离回滚未建立，入口保留库刚写回的原字节。
                        // 记录该终态，下一次 remove 只经公开 API 即可收尾。
                        state_->original_bytes_restored = true;
                        result.detail = rollback_reason
                                            ? rollback_reason
                                            : "thread resume failed; original bytes retained, retry required";
                    }
                }
            }
            if (!freeze_ok || resume_failed) {
                result.status = NativeHookStatus::thread_freeze_failed;
                if (result.detail.empty()) {
                    result.detail = resume_failed
                                        ? "thread resume failed; entry left as restored, retry required"
                                        : "thread suspend failed; entry left patched, trampoline retained";
                }
                state_->result = result;
                emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
                // 状态保持 installed=true；入口已恢复时由 original_bytes_restored
                // 标记保证下一次 remove 能继续阶段 2。
                return result;
            }
            restore_ok = protect_guard.restore();  // 失败时 guard 仍 active，析构重试
            state_->entry_detached = true;   // 阶段 1 完成，与资源交接结果无关
        }
    }

    // 阶段 2：入口已确认断开，但宿主声明的安全点才允许释放 trampoline。
    // Y3：即使入口已断开，恢复责任未销账时也不能 VirtualFree；entry_detached
    // 保持 true，下一次 remove 直接回到这里继续。
    if (retry_pending_resume_records() != 0 ||
        paused_thread_count_ref().load(std::memory_order_acquire) != 0) {
        result.status = NativeHookStatus::thread_freeze_failed;
        result.detail = "entry detached but resume obligations remain; retry required";
        state_->result = result;
        emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
        return result;
    }
    bool resource_handled = false;
    if (can_reclaim_now()) {
        VirtualFree(state_->trampoline, 0, MEM_RELEASE);
        resource_handled = true;
    } else {
        try {
            RetiredHook item;
            item.target = state_->target;
            item.trampoline = state_->trampoline;
            item.original_bytes = state_->original_bytes;
            item.old_protect = state_->old_protect;
            item.request = state_->request;
            item.reason = "remove: caller reported in-flight calls";
            item.replacement = state_->replacement;
            item.stolen_length = state_->stolen_length;
            item.detached = true;              // 阶段 1 已恢复入口
            item.indeterminate = false;
            item.registry_released = true;     // 入队成功后立即释放登记
            resource_handled = enqueue_retired(std::move(item));
        } catch (...) {
            resource_handled = false;
        }
    }
    if (!resource_handled) {
        // 审查 T6：入口已断开但交接失败，保留 entry_detached=true。
        // 下一次 remove 跳过阶段 1，直接从这里继续。
        result.status = NativeHookStatus::failed;
        result.detail = "entry detached but resource handoff failed; retry remove";
        state_->result = result;
        emit_stage(HookDiagnosticStage::remove_failed, result.status, result, result.detail);
        return result;
    }
    release_entry(state_->target);
    release_active_owner();

    result.status = NativeHookStatus::ok;
    result.resolved_entry = state_->target;
    result.stolen_bytes = static_cast<std::uint32_t>(state_->stolen_length);
    result.detail = restore_ok ? "removed" : "removed; warning=protection restore failed";
    emit_stage(HookDiagnosticStage::remove_ok, result.status, result, {});
    *state_ = NativeHookState{};
    state_->result = result;
    return result;
}

} // namespace monobridge::hooks
