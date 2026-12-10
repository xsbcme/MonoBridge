#include <monobridge/hooks_native.hpp>
#include <monobridge/hooks/HookDiagnostics.hpp>
#include <monobridge/hooks/NativeHookProvider.hpp>
#include <monobridge/hooks/PatchChain.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <limits>
#include <new>

#if defined(_M_X64)

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// 审查 T3：测试专用分配探针。只在受控窗口内统计"线程已暂停"期间的
// new/delete，用来证明 ThreadFreeze 没有在暂停区间隐式释放局部容器。
static bool g_watch_allocations = false;
static volatile long g_paused_threads = 0;
static std::size_t g_alloc_while_paused = 0;
static std::size_t g_free_while_paused = 0;

void* operator new(std::size_t size) {
    void* memory = std::malloc(size ? size : 1);
    if (!memory) throw std::bad_alloc();
    if (g_watch_allocations && g_paused_threads > 0) ++g_alloc_while_paused;
    return memory;
}

void operator delete(void* memory) noexcept {
    if (memory && g_watch_allocations && g_paused_threads > 0) ++g_free_while_paused;
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    operator delete(memory);
}

void* operator new[](std::size_t size) { return operator new(size); }
void operator delete[](void* memory) noexcept { operator delete(memory); }
void operator delete[](void* memory, std::size_t) noexcept { operator delete(memory); }

namespace {

using namespace monobridge::hooks;

using Function = int(__cdecl*)();

int replacement_function() {
    return 100;
}

class ExecutableBytes final {
public:
    explicit ExecutableBytes(const std::vector<std::uint8_t>& bytes) {
        // 按实际字节数分配，不能固定 256；更大的解码夹具会越界写。
        size_ = bytes.size() > 256 ? bytes.size() : 256;
        memory_ = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, size_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!memory_) return;
        std::memcpy(memory_, bytes.data(), bytes.size());
        DWORD ignored = 0;
        VirtualProtect(memory_, size_, PAGE_EXECUTE_READWRITE, &ignored);
        FlushInstructionCache(GetCurrentProcess(), memory_, bytes.size());
    }

    ~ExecutableBytes() {
        if (memory_) VirtualFree(memory_, 0, MEM_RELEASE);
    }

    ExecutableBytes(const ExecutableBytes&) = delete;
    ExecutableBytes& operator=(const ExecutableBytes&) = delete;

    std::uint8_t* data() const { return memory_; }

private:
    std::uint8_t* memory_ = nullptr;
    std::size_t size_ = 0;
};

// mov eax, value; nops; mov rax,rax; nops; ret. The decoder must steal at
// least 14 bytes for the register-neutral jump.
std::vector<std::uint8_t> returning_body(std::uint8_t value) {
    return {0xB8, value, 0x00, 0x00, 0x00,
            0x90, 0x90, 0x90,
            0x48, 0x89, 0xC0,
            0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
            0xC3};
}

void write_external_chain(std::uint8_t* memory, const void* destination) {
    const auto source = reinterpret_cast<std::uintptr_t>(memory);
    const auto target = reinterpret_cast<std::uintptr_t>(destination);
    const auto relative = static_cast<std::int32_t>(target - (source + 5));
    memory[0] = 0xE9;
    std::memcpy(memory + 1, &relative, sizeof(relative));
    FlushInstructionCache(GetCurrentProcess(), memory, 5);
}

std::string pointer_key(void* value) {
    std::ostringstream stream;
    stream << "entry:0x" << std::hex << reinterpret_cast<std::uintptr_t>(value);
    return stream.str();
}

// ---- PatchChain 可注入后端：用合成地址测走链与归属，不依赖真实模块布局 ----
struct FakeJump {
    JumpShape shape = JumpShape::none;
    void* target = nullptr;
};

struct FakeModule {
    std::unordered_map<void*, FakeJump> jumps;   // address -> (shape, target)
    std::unordered_map<void*, PatchOwner> owners;
    bool in_module = true;
};

JumpDecodeStatus fake_decode(void* context, const void* address,
                             JumpShape* shape, void** target) {
    auto* module = static_cast<FakeModule*>(context);
    const auto it = module->jumps.find(const_cast<void*>(address));
    if (it == module->jumps.end()) return JumpDecodeStatus::clean;
    *shape = it->second.shape;
    *target = it->second.target;
    return JumpDecodeStatus::jump;
}

PatchOwner fake_owner(void* context, const void* address) {
    auto* module = static_cast<FakeModule*>(context);
    const auto it = module->owners.find(const_cast<void*>(address));
    return it == module->owners.end() ? PatchOwner::unknown : it->second;
}

bool fake_in_module(void* context, const void*, const char*) {
    return static_cast<FakeModule*>(context)->in_module;
}

PatchChainBackend make_fake_backend(FakeModule* module) {
    PatchChainBackend backend;
    backend.context = module;
    backend.decode_jump = &fake_decode;
    backend.resolve_owner = &fake_owner;
    backend.is_in_module = &fake_in_module;
    return backend;
}

#define CHECK(expression)                                                         \
    do {                                                                          \
        if (!(expression)) {                                                      \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expression);   \
            return 1;                                                             \
        }                                                                         \
    } while (false)

// ---- 审查报告 F1-F6 的失败夹具，纳入正式回归 ----

// F2/F3/F10：生产解码器真实字节 + 无效页 + 匿名页归属
int audit_parser_checks() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);

    // 匿名可执行页本身不能证明是 Mono 方法。
    const auto anonymous = walk_patch_chain(page.data(), replacement, 8, nullptr,
                                            nullptr, true);
    CHECK(anonymous.ok());
    CHECK(!anonymous.origin_is_method);

    // 未映射地址必须拒绝，不能返回 ok + origin_is_method=1。
    const auto unmapped = walk_patch_chain(reinterpret_cast<void*>(0x1000), replacement, 8);
    CHECK(unmapped.status == NativeHookStatus::unreadable_memory);
    CHECK(!unmapped.ok());

    // F3：lea rax,[rip+disp]; jmp rax 的目标就是计算出的地址。
    const std::uint8_t lea[] = {0x48, 0x8D, 0x05, 0, 0, 0, 0, 0xFF, 0xE0};
    std::memcpy(page.data(), lea, sizeof(lea));
    const std::int32_t offset = 64 - 7;
    std::memcpy(page.data() + 3, &offset, sizeof(offset));
    // 链尾由调用方声明为可信来源，否则匿名链尾一律 foreign_patch。
    const auto decoded = walk_patch_chain(page.data(), replacement, 8, nullptr,
                                          page.data() + 64);
    CHECK(decoded.ok());
    CHECK(decoded.hops.size() == 1);
    CHECK(decoded.hops[0].shape == JumpShape::lea_rip_jmp);
    CHECK(decoded.origin == page.data() + 64);

    // F10/R6：guard 页不能当作可读内存；分配前提必须成立。
    void* guarded = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                 PAGE_READWRITE | PAGE_GUARD);
    CHECK(guarded != nullptr);
    const auto guard_result = walk_patch_chain(guarded, replacement, 8);
    CHECK(guard_result.status == NativeHookStatus::unreadable_memory);
    CHECK(VirtualFree(guarded, 0, MEM_RELEASE));
    return 0;
}

// F4：允许策略下 reattach 必须真正推进，不能返回 already_owned。
int audit_reattach_checks(CoexistencePolicy policy, const char* label) {
    (void)label;
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    request.policy = policy;
    request.allow_third_party = true;
    // follow_origin 要求 origin_is_method；匿名页必须由调用方声明可信来源。
    request.trusted_origin = page.data();
    CHECK(hook.install(request).ok());

    std::uint8_t expected[14]{};
    std::memcpy(expected, page.data(), sizeof(expected));
    // 把入口恢复成干净 nop 序言，触发所有权丢失路径。不能只改首字节，
    // 否则残留的半截 jump 会被当作序言解码，结果依赖函数地址的随机字节。
    std::memset(page.data(), 0x90, sizeof(expected));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(expected));
    const auto result = hook.reattach();
    CHECK(result.status != NativeHookStatus::already_owned);
    CHECK(hook.installed());
    CHECK(hook.verify());

    std::memcpy(page.data(), expected, sizeof(expected));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(expected));
    CHECK(hook.remove().ok());
    return 0;
}

// F6：entry == replacement 必须在写内存前拒绝。
int audit_self_target_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = page.data();
    request.freeze_threads = false;
    const auto result = hook.install(request);
    CHECK(result.status == NativeHookStatus::invalid_argument);
    CHECK(!hook.installed());
    return 0;
}

// F1：相对分支目标落在搬迁区间内时，不得回到被覆盖的原始字节。
int audit_internal_branch_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    page.data()[0] = 0xE8;
    const std::int32_t rel = 10 - 5;
    std::memcpy(page.data() + 1, &rel, sizeof(rel));

    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    const auto result = hook.install(request);
    CHECK(result.ok());

    auto* trampoline = static_cast<std::uint8_t*>(result.trampoline);
    std::int32_t rewritten = 0;
    std::memcpy(&rewritten, trampoline + 1, sizeof(rewritten));
    auto destination = reinterpret_cast<std::uintptr_t>(trampoline) + 5 +
                       static_cast<std::int64_t>(rewritten);
    const auto start = reinterpret_cast<std::uintptr_t>(trampoline);
    if (destination >= start && destination < start + 256) {
        auto* stub = reinterpret_cast<std::uint8_t*>(destination);
        if (stub[0] == 0xFF && stub[1] == 0x25) {
            std::memcpy(&destination, stub + 6, sizeof(destination));
        }
    }
    const bool into_copy = destination >= start &&
                           destination < start + result.stolen_bytes;
    CHECK(into_copy);
    CHECK(destination == start + 10);  // 精确目标，不是"落在副本范围内"就算通过
    CHECK(hook.remove().ok());
    return 0;
}

// F5：析构清理失败后资源必须有可追踪、可重试的持有者。
int audit_destructor_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;

    const std::size_t retired_before = NativeMethodHook::retired_hook_count();
    {
        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        page.data()[0] = 0x90;
        FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    }
    CHECK(NativeMethodHook::retired_hook_count() > retired_before);

    std::memcpy(page.data(), original, sizeof(original));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    NativeMethodHook retry;
    const auto result = retry.install(request);
    CHECK(result.status != NativeHookStatus::already_owned);
    CHECK(result.ok());
    CHECK(retry.remove().ok());

    // force 回收会清空整个退休队列（含前面 reattach 夹具留下的项）。
    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
    CHECK(NativeMethodHook::retired_hook_count() == 0);
    return 0;
}

// ---- R2/R3：线程操作替身，验证部分成功回滚、恢复后诊断与退休责任 ----
struct FakeThreadState {
    std::vector<std::uint32_t> ids{11, 12};
    std::unordered_map<void*, ThreadContextSnapshot> contexts;
    std::size_t suspend_calls = 0;
    std::size_t resume_calls = 0;
    int set_calls = 0;
    bool fail_enumerate = false;
    bool fail_second_open = false;
    bool fail_second_set = false;
    bool fail_rollback = false;
    bool fail_resume = false;         // U3：受控 resume 失败注入（全部线程）
    std::unordered_set<void*> resume_fail_handles; // V3：逐线程恢复失败
    std::unordered_set<void*> resume_fail_once_handles; // W2：首轮失败、重试成功
    std::unordered_map<void*, std::size_t> close_calls; // V3：失败句柄不得提前关闭
    bool fail_enumerate_throw = false;   // T4：受控异常注入，仅影响 enumerate
    std::size_t enumerate_calls = 0;     // W2：只让第二次冻结抛异常
    std::size_t throw_enumerate_on_call = 0;

    void* handle_for(std::uint32_t id) const {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(id));
    }
};

bool fake_enumerate_threads(void* context, std::vector<std::uint32_t>* ids) {
    auto* state = static_cast<FakeThreadState*>(context);
    ++state->enumerate_calls;
    if (state->fail_enumerate_throw ||
        (state->throw_enumerate_on_call != 0 &&
         state->enumerate_calls == state->throw_enumerate_on_call))
        throw std::runtime_error("enumerate failed");
    if (state->fail_enumerate) return false;
    *ids = state->ids;
    return true;
}

void* fake_open_thread(void* context, std::uint32_t id, unsigned int) {
    auto* state = static_cast<FakeThreadState*>(context);
    if (state->fail_second_open && state->ids.size() > 1 && id == state->ids[1]) return nullptr;
    return state->handle_for(id);
}

bool fake_suspend_thread(void* context, void*) {
    ++static_cast<FakeThreadState*>(context)->suspend_calls;
    return true;
}

bool fake_resume_thread(void* context, void* handle) {
    auto* state = static_cast<FakeThreadState*>(context);
    ++state->resume_calls;
    if (state->fail_resume) return false;
    if (state->resume_fail_once_handles.erase(handle) != 0) return false;
    return state->resume_fail_handles.find(handle) == state->resume_fail_handles.end();
}

// T3：暂停/恢复回调维护全局计数，使分配探针能判断当前是否在暂停区间。
bool counted_suspend(void* context, void* handle) {
    ++g_paused_threads;
    return fake_suspend_thread(context, handle);
}

bool counted_resume(void* context, void* handle) {
    const bool result = fake_resume_thread(context, handle);
    // V3：恢复失败时线程仍被暂停，不能减少计数。
    if (result) --g_paused_threads;
    return result;
}

bool fake_get_context(void* context, void* handle, ThreadContextSnapshot* out) {
    auto* state = static_cast<FakeThreadState*>(context);
    const auto found = state->contexts.find(handle);
    if (found == state->contexts.end()) return false;
    *out = found->second;
    return true;
}

bool fake_set_context(void* context, void* handle, const ThreadContextSnapshot* in) {
    auto* state = static_cast<FakeThreadState*>(context);
    ++state->set_calls;
    if (state->fail_second_set && state->set_calls == 2) return false;
    if (state->fail_rollback && state->set_calls >= 3) return false;
    state->contexts[handle] = *in;
    return true;
}

void fake_close_thread(void* context, void* handle) {
    auto* state = static_cast<FakeThreadState*>(context);
    // 测试替身不能在暂停区间因新增 key 触发 unordered_map 分配。
    const auto found = state->close_calls.find(handle);
    if (found != state->close_calls.end()) ++found->second;
    else state->close_calls.emplace(handle, 1);
}

ThreadOperations make_fake_thread_ops(FakeThreadState* state) {
    ThreadOperations ops;
    ops.context = state;
    ops.enumerate = &fake_enumerate_threads;
    ops.open = &fake_open_thread;
    ops.suspend = &fake_suspend_thread;
    ops.resume = &fake_resume_thread;
    ops.get_context = &fake_get_context;
    ops.set_context = &fake_set_context;
    ops.close = &fake_close_thread;
    return ops;
}

// R3：诊断 sink 记录每次写日志时是否所有已暂停线程都已恢复。
class ResumeAwareSink final : public IHookDiagnosticSink {
public:
    explicit ResumeAwareSink(FakeThreadState* state) : state_(state) {}
    void write(const HookDiagnosticRecord&) override {
        ++writes;
        if (state_->suspend_calls == state_->resume_calls) ++resumed_ok;
        else ++resumed_late;
    }
    FakeThreadState* state_ = nullptr;
    std::size_t writes = 0;
    std::size_t resumed_ok = 0;
    std::size_t resumed_late = 0;
};

// R2：上下文部分成功 + 回滚成功。失败后所有上下文恢复，入口未写补丁。
int audit_context_rollback_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.fail_second_set = true;
    state.contexts[state.handle_for(11)].rip = page.data() + 2;
    state.contexts[state.handle_for(12)].rip = page.data() + 4;
    const ThreadOperations ops = make_fake_thread_ops(&state);

    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = true;
    request.thread_ops = &ops;
    const auto result = hook.install(request);
    CHECK(result.status == NativeHookStatus::thread_freeze_failed);
    CHECK(!hook.installed());
    CHECK(state.set_calls == 3);  // 第一次改、第二次失败、第三次回滚
    CHECK(state.contexts[state.handle_for(11)].rip == page.data() + 2);
    CHECK(state.suspend_calls == 2);
    CHECK(state.resume_calls == 2);
    return 0;
}

// R2：回滚也失败时，仍有线程引用 trampoline，资源必须进退休队列而不是释放。
int audit_context_stray_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.fail_second_set = true;
    state.fail_rollback = true;
    state.contexts[state.handle_for(11)].rip = page.data() + 2;
    state.contexts[state.handle_for(12)].rip = page.data() + 4;
    const ThreadOperations ops = make_fake_thread_ops(&state);

    const std::size_t before = NativeMethodHook::retired_hook_count();
    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).status == NativeHookStatus::thread_freeze_failed);
    }
    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == before + 1);
    CHECK(snapshot.back().detached);
    CHECK(snapshot.back().trampoline != nullptr);
    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);
    return 0;
}

// R3：安装失败与卸载失败的诊断都在所有线程恢复之后分发。
int audit_diagnostic_after_resume_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.fail_second_set = true;
    state.contexts[state.handle_for(11)].rip = page.data() + 2;
    state.contexts[state.handle_for(12)].rip = page.data() + 4;
    const ThreadOperations ops = make_fake_thread_ops(&state);
    ResumeAwareSink sink(&state);
    IHookDiagnosticSink* previous = hook_diagnostic_sink();
    set_hook_diagnostic_sink(&sink);

    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).status == NativeHookStatus::thread_freeze_failed);
    }
    set_hook_diagnostic_sink(previous);
    CHECK(sink.writes > 0);
    CHECK(sink.resumed_late == 0);
    CHECK(sink.resumed_ok == sink.writes);

    // 公开选项 freeze_threads=false 在 remove 也生效，不再无条件暂停线程。
    FakeThreadState nofreeze;
    const ThreadOperations nofreeze_ops = make_fake_thread_ops(&nofreeze);
    ExecutableBytes other(std::vector<std::uint8_t>(256, 0x90));
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = other.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    request.thread_ops = &nofreeze_ops;
    CHECK(hook.install(request).ok());
    CHECK(hook.remove().ok());
    CHECK(nofreeze.suspend_calls == 0);
    return 0;
}

// R1/R4：卸载失败但入口仍挂着己方补丁时，登记、恢复数据和断开责任都保留；
// 普通回收先重试断开，不把未断开项当作清理完成。
int audit_retired_detach_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);
    const std::size_t before = NativeMethodHook::retired_hook_count();

    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).ok());

        // 让卸载阶段的线程打开失败：入口仍保留己方 jump。
        state.fail_second_open = true;
        const auto failed = hook.remove();
        CHECK(failed.status == NativeHookStatus::thread_freeze_failed);
        CHECK(hook.installed());
        CHECK(hook.verify());
    }

    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == before + 1);
    CHECK(!snapshot.back().detached);
    CHECK(snapshot.back().original_bytes_preserved);
    CHECK(!snapshot.back().registry_released);

    // 登记未释放：同地址不能建立第二个所有者。
    NativeMethodHook duplicate;
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    CHECK(duplicate.install(request).status == NativeHookStatus::already_owned);

    // 普通回收不把未断开项当作完成：先把目标页设为不可读，重试断开必然失败。
    DWORD page_protect = 0;
    CHECK(VirtualProtect(page.data(), 4096, PAGE_NOACCESS, &page_protect));
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hooks_snapshot().back().detached == false);
    CHECK(VirtualProtect(page.data(), 4096, PAGE_EXECUTE_READWRITE, &page_protect));

    // 故障撤除后，回收路径重试断开并恢复入口字节。
    state.fail_second_open = false;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);
    CHECK(page.data()[0] == 0x90);
    return 0;
}

// R5：宿主回调在队列锁外执行，回调里做只读查询不会自锁。
bool reentrant_reclaim_callback(void* context) {
    auto* calls = static_cast<int*>(context);
    ++*calls;
    const std::size_t observed = NativeMethodHook::retired_hook_count();
    (void)observed;  // 查询本身是关键：持锁回调会在此自锁
    return true;
}

int audit_lifecycle_callback_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));
    const std::size_t before = NativeMethodHook::retired_hook_count();
    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = false;
        CHECK(hook.install(request).ok());
        std::memset(page.data(), 0x90, sizeof(original));
        FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    }
    CHECK(NativeMethodHook::retired_hook_count() == before + 1);

    int calls = 0;
    HookLifecyclePolicy policy;
    policy.can_reclaim = &reentrant_reclaim_callback;
    policy.context = &calls;
    NativeMethodHook::set_lifecycle_policy(policy);
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    NativeMethodHook::set_lifecycle_policy({});
    CHECK(calls > 0);
    CHECK(NativeMethodHook::retired_hook_count() == before);
    return 0;
}

// 生产契约：require_lifecycle_policy 打开后，未注册策略的 install 直接失败。
bool always_reclaim(void*) { return true; }

int audit_provider_policy_check() {
    ExecutableBytes target(returning_body(42));
    CHECK(target.data() != nullptr);
    NativeHookProviderOptions options;
    options.freeze_threads = false;
    options.require_lifecycle_policy = true;
    NativeHookProvider provider(options);
    monobridge::ExecutionContext context;
    auto session = provider.create_session(context);
    CHECK(session.has_value());
    CHECK(!provider.install(context, session.value(), pointer_key(target.data()),
                            pointer_key(&replacement_function)).has_value());

    HookLifecyclePolicy policy;
    policy.can_reclaim = &always_reclaim;
    NativeMethodHook::set_lifecycle_policy(policy);
    auto installed = provider.install(context, session.value(), pointer_key(target.data()),
                                      pointer_key(&replacement_function));
    CHECK(installed.has_value());
    CHECK(provider.remove(context, session.value(), installed.value()).has_value());
    CHECK(provider.close_session(context, session.value()).has_value());
    NativeMethodHook::set_lifecycle_policy({});
    return 0;
}

// F1 精确目标与 RIP 取址语义：搬迁后必须指向副本的同偏移，不是近似范围。
int audit_relocation_precision_check() {
    {
        ExecutableBytes page(returning_body(42));
        CHECK(page.data() != nullptr);
        page.data()[0] = 0xE8;
        const std::int32_t rel = 10 - 5;
        std::memcpy(page.data() + 1, &rel, sizeof(rel));

        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = false;
        const auto installed = hook.install(request);
        CHECK(installed.ok());
        auto* trampoline = static_cast<std::uint8_t*>(installed.trampoline);
        std::int32_t rewritten = 0;
        std::memcpy(&rewritten, trampoline + 1, sizeof(rewritten));
        const auto destination = reinterpret_cast<std::uintptr_t>(trampoline) + 5 +
                                 static_cast<std::int64_t>(rewritten);
        CHECK(destination == reinterpret_cast<std::uintptr_t>(trampoline) + 10);
        CHECK(hook.remove().ok());
    }
    {
        std::vector<std::uint8_t> bytes(256, 0x90);
        bytes[0] = 0x8B;                        // mov eax, dword ptr [rip+disp32]
        bytes[1] = 0x05;
        // RIP 目标落在被搬迁的 14 字节序言内，必须改指向副本同偏移。
        const std::int32_t disp = 10 - 6;
        std::memcpy(bytes.data() + 2, &disp, sizeof(disp));
        ExecutableBytes page(bytes);
        CHECK(page.data() != nullptr);

        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = false;
        const auto installed = hook.install(request);
        CHECK(installed.ok());
        auto* trampoline = static_cast<std::uint8_t*>(installed.trampoline);
        std::int32_t rewritten = 0;
        std::memcpy(&rewritten, trampoline + 2, sizeof(rewritten));
        const auto destination = reinterpret_cast<std::uintptr_t>(trampoline) + 6 +
                                 static_cast<std::int64_t>(rewritten);
        CHECK(destination == reinterpret_cast<std::uintptr_t>(trampoline) + 10);
        CHECK(hook.remove().ok());
    }
    return 0;
}

// R6/F10：guard / no-access / 跨页指针槽 / 溢出 / 真实生产字节形态。
int audit_memory_and_decode_checks() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);

    // PAGE_GUARD 单独作为保护参数无效；必须叠加基础保护，并把分配成功作为必需断言。
    void* guarded = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                 PAGE_READWRITE | PAGE_GUARD);
    CHECK(guarded != nullptr);
    const auto guard_result = walk_patch_chain(guarded, replacement, 8);
    CHECK(guard_result.status == NativeHookStatus::unreadable_memory);
    CHECK(VirtualFree(guarded, 0, MEM_RELEASE));

    void* noaccess = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    CHECK(noaccess != nullptr);
    const auto noaccess_result = walk_patch_chain(noaccess, replacement, 8);
    CHECK(noaccess_result.status == NativeHookStatus::unreadable_memory);
    CHECK(VirtualFree(noaccess, 0, MEM_RELEASE));

    // 跨页指针槽：FF25 的 rel32 落在第一页末尾，8 字节指针跨到第二页。
    void* spread = VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(spread != nullptr);
    auto* bytes = static_cast<std::uint8_t*>(spread);
    DWORD original_protect = 0;
    const std::uint8_t indirect[] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(bytes + 4090, indirect, sizeof(indirect));
    void* slot_destination = bytes + 64;
    std::memcpy(bytes + 4096, &slot_destination, sizeof(slot_destination));
    // 两页都可执行才能满足 16 字节解码窗口；槽仍跨越页边界，
    // 验证的是区间遍历而非单页检查。
    CHECK(VirtualProtect(bytes, 8192, PAGE_EXECUTE_READWRITE, &original_protect));
    const auto spread_result = walk_patch_chain(bytes + 4090, replacement, 8, nullptr,
                                                bytes + 64);
    CHECK(spread_result.ok());
    CHECK(spread_result.hops.size() == 1);
    CHECK(spread_result.hops[0].shape == JumpShape::rip_indirect_jmp);
    CHECK(spread_result.origin == bytes + 64);
    CHECK(VirtualFree(spread, 0, MEM_RELEASE));

    // 地址范围溢出必须在读取前拒绝。
    const auto overflow = walk_patch_chain(
        reinterpret_cast<void*>((std::numeric_limits<std::uintptr_t>::max)() - 8),
        replacement, 8);
    CHECK(overflow.status == NativeHookStatus::unreadable_memory);

    // 六种生产字节形态全部由真实解码器识别，不再只靠 fake backend 循环。
    ExecutableBytes chain_page(std::vector<std::uint8_t>(512, 0x90));
    CHECK(chain_page.data() != nullptr);
    auto* origin = chain_page.data() + 256;
    const auto rel32 = static_cast<std::int32_t>(
        reinterpret_cast<std::uintptr_t>(origin) -
        (reinterpret_cast<std::uintptr_t>(chain_page.data()) + 5));
    chain_page.data()[0] = 0xE9;
    std::memcpy(chain_page.data() + 1, &rel32, sizeof(rel32));
    auto rel32_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr, origin);
    CHECK(rel32_result.ok());
    CHECK(rel32_result.hops[0].shape == JumpShape::rel32_jmp);

    std::memset(chain_page.data(), 0x90, 512);
    chain_page.data()[0] = 0xEB;
    chain_page.data()[1] = static_cast<std::int8_t>(64);
    auto short_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr,
                                         chain_page.data() + 66);
    CHECK(short_result.ok());
    CHECK(short_result.hops[0].shape == JumpShape::short_jmp);
    CHECK(short_result.origin == chain_page.data() + 66);

    std::memset(chain_page.data(), 0x90, 512);
    chain_page.data()[0] = 0xFF;
    chain_page.data()[1] = 0x25;
    // rel32 必须为 0：槽位紧跟指令。memset 留下的 0x90 会被当成巨大偏移。
    std::memset(chain_page.data() + 2, 0, 4);
    std::memcpy(chain_page.data() + 6, &origin, sizeof(origin));
    auto rip_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr, origin);
    CHECK(rip_result.ok());
    CHECK(rip_result.hops[0].shape == JumpShape::rip_indirect_jmp);

    std::memset(chain_page.data(), 0x90, 512);
    chain_page.data()[0] = 0x48;
    chain_page.data()[1] = 0xB8;
    std::memcpy(chain_page.data() + 2, &origin, sizeof(origin));
    chain_page.data()[10] = 0xFF;
    chain_page.data()[11] = 0xE0;
    auto rax_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr, origin);
    CHECK(rax_result.ok());
    CHECK(rax_result.hops[0].shape == JumpShape::rax_abs_jmp);

    std::memset(chain_page.data(), 0x90, 512);
    chain_page.data()[0] = 0x49;
    chain_page.data()[1] = 0xBA;
    std::memcpy(chain_page.data() + 2, &origin, sizeof(origin));
    chain_page.data()[10] = 0x41;
    chain_page.data()[11] = 0xFF;
    chain_page.data()[12] = 0xE2;
    auto r10_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr, origin);
    CHECK(r10_result.ok());
    CHECK(r10_result.hops[0].shape == JumpShape::r10_abs_jmp);

    std::memset(chain_page.data(), 0x90, 512);
    chain_page.data()[0] = 0x48;
    chain_page.data()[1] = 0x8D;
    chain_page.data()[2] = 0x05;
    const std::int32_t lea_rel = static_cast<std::int32_t>(
        reinterpret_cast<std::uintptr_t>(origin) -
        (reinterpret_cast<std::uintptr_t>(chain_page.data()) + 7));
    std::memcpy(chain_page.data() + 3, &lea_rel, sizeof(lea_rel));
    chain_page.data()[7] = 0xFF;
    chain_page.data()[8] = 0xE0;
    auto lea_result = walk_patch_chain(chain_page.data(), replacement, 8, nullptr, origin);
    CHECK(lea_result.ok());
    CHECK(lea_result.hops[0].shape == JumpShape::lea_rip_jmp);

    // 未知匿名入口默认拒绝；显式可信入口才放行。
    const auto unknown = walk_patch_chain(chain_page.data(), replacement, 8);
    CHECK(unknown.status == NativeHookStatus::foreign_patch);
    return 0;
}

// ---- 第三轮独立复核 T1-T6：入口三态、独立所有权、暂停分配、noexcept、登记交接、分阶段 remove ----

// T1：入口不可读判为 indeterminate，不解除登记；恢复后再回收。
int audit_entry_indeterminate_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));
    const std::size_t before = NativeMethodHook::retired_hook_count();
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;

    {
        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        DWORD protect = 0;
        CHECK(VirtualProtect(page.data(), 4096, PAGE_NOACCESS, &protect));
        const auto failed = hook.remove();
        CHECK(failed.status == NativeHookStatus::unreadable_memory);
        CHECK(hook.entry_state() == HookEntryState::indeterminate);
        // 不执行失效地址：析构也只做页保护校验，不做 memcmp。
    }

    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == before + 1);
    CHECK(!snapshot.back().detached);
    CHECK(snapshot.back().indeterminate);
    CHECK(!snapshot.back().registry_released);

    // 先恢复页保护，才能区分 already_owned 与 unreadable_memory。
    DWORD protect = 0;
    CHECK(VirtualProtect(page.data(), 4096, PAGE_EXECUTE_READWRITE, &protect));

    // 登记仍在：同地址不能直接建立第二个所有者。
    NativeMethodHook duplicate;
    CHECK(duplicate.install(request).status == NativeHookStatus::already_owned);

    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    CHECK(duplicate.install(request).ok());
    CHECK(duplicate.remove().ok());
    return 0;
}

// T2：析构时入队失败，整个 State 移入独立 orphan 槽，可查询、可推进。
int audit_orphan_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    const std::size_t before = NativeMethodHook::retired_hook_count();
    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;

    {
        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        std::memset(page.data(), 0x90, 14);  // 外部覆盖入口
        FlushInstructionCache(GetCurrentProcess(), page.data(), 14);
        // 析构路径：remove 返回 restore_failed → inspect=detached → 入队失败。
        set_retire_enqueue_failure_injection(true);
    }
    set_retire_enqueue_failure_injection(false);

    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == before + 1);
    CHECK(snapshot.back().detached);
    CHECK(snapshot.back().original_bytes_preserved);

    // orphan 提升为正式项后正常回收，登记在 promote 阶段释放。
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);

    NativeMethodHook retry;
    CHECK(retry.install(request).ok());
    CHECK(retry.remove().ok());
    return 0;
}

// T3：暂停区间内没有显式分配或隐式释放。
int audit_no_alloc_while_paused_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    state.close_calls[state.handle_for(11)] = 0;
    state.close_calls[state.handle_for(12)] = 0;
    ThreadOperations ops = make_fake_thread_ops(&state);
    ops.suspend = &counted_suspend;
    ops.resume = &counted_resume;

    g_alloc_while_paused = 0;
    g_free_while_paused = 0;
    g_watch_allocations = true;
    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).ok());
        CHECK(hook.remove().ok());
    }
    g_watch_allocations = false;
    CHECK(g_paused_threads == 0);
    CHECK(NativeMethodHook::paused_thread_count() == 0);
    CHECK(NativeMethodHook::deferred_resume_record_count() == 0);
    CHECK(g_alloc_while_paused == 0);
    CHECK(g_free_while_paused == 0);
    return 0;
}

bool throwing_reclaim(void*) { throw std::runtime_error("reclaim callback"); }
bool never_reclaim(void*) { return false; }

// T4：noexcept 边界吞掉宿主回调异常与枚举分配失败，资源保守保留。
int audit_noexcept_boundary_check() {
    const auto before_exceptions = hook_lifecycle_callback_exceptions();
    HookLifecyclePolicy policy;
    policy.can_reclaim = &throwing_reclaim;
    NativeMethodHook::set_lifecycle_policy(policy);
    CHECK(!can_reclaim_hook_resources());
    CHECK(hook_lifecycle_callback_exceptions() == before_exceptions + 1);
    NativeMethodHook::set_lifecycle_policy({});

    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);
    const std::size_t before = NativeMethodHook::retired_hook_count();
    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).ok());
        state.fail_second_open = true;
        CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
    }
    const auto pending = NativeMethodHook::retired_hooks_snapshot();
    CHECK(pending.size() == before + 1);
    CHECK(!pending.back().detached);

    // retry_detach 内部捕获枚举异常，不推进、不释放。
    state.fail_enumerate_throw = true;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before + 1);
    // 两个故障都撤除后，回收才能完成断开。
    state.fail_enumerate_throw = false;
    state.fail_second_open = false;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);
    return 0;
}

// T5：retry_detach 确认入口已恢复时同步解除登记，同地址可重新安装。
int audit_retry_detach_registry_check() {
    ExecutableBytes page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);
    const std::size_t before = NativeMethodHook::retired_hook_count();

    {
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = true;
        request.thread_ops = &ops;
        CHECK(hook.install(request).ok());
        state.fail_second_open = true;
        CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
    }
    const auto pending = NativeMethodHook::retired_hooks_snapshot();
    CHECK(pending.size() == before + 1);
    CHECK(!pending.back().detached);
    CHECK(!pending.back().registry_released);

    // 外部把入口恢复成原始字节（不再是己方 jump）。
    std::memcpy(page.data(), original, sizeof(original));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    NativeMethodHook retry;
    CHECK(retry.install(request).ok());   // 登记已释放，不再 already_owned
    CHECK(retry.remove().ok());
    return 0;
}

// T6：入口恢复成功后入队失败，再次 remove 从资源交接阶段继续。
int audit_remove_resume_check() {
    ExecutableBytes page(returning_body(42));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;

    HookLifecyclePolicy policy;
    policy.can_reclaim = &never_reclaim;  // 强制走退休入队分支
    NativeMethodHook::set_lifecycle_policy(policy);

    NativeMethodHook hook;
    CHECK(hook.install(request).ok());
    set_retire_enqueue_failure_injection(true);
    const auto first = hook.remove();
    CHECK(first.status == NativeHookStatus::failed);
    CHECK(hook.installed());
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);

    // 故障消失：第二次 remove 跳过阶段 1，直接进入资源交接。
    const auto second = hook.remove();
    CHECK(second.ok());
    CHECK(!hook.installed());
    NativeMethodHook::set_lifecycle_policy({});
    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());

    NativeMethodHook again;
    CHECK(again.install(request).ok());
    CHECK(again.remove().ok());
    return 0;
}

// R6 加强：可执行 guard 页、真正跨页的指针槽、带副作用的未知控制流。
int audit_guard_and_slot_checks() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);

    void* exec_guard = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                    PAGE_EXECUTE_READ | PAGE_GUARD);
    CHECK(exec_guard != nullptr);
    const auto guard_result = walk_patch_chain(exec_guard, replacement, 8);
    CHECK(guard_result.status == NativeHookStatus::unreadable_memory);
    CHECK(VirtualFree(exec_guard, 0, MEM_RELEASE));

    // 三页布局：入口窗口完全在页0，指针槽从页1末尾跨到页2。
    // 这样 no-access 只影响槽本身，不会先在入口窗口检查处失败。
    void* triple = VirtualAlloc(nullptr, 3 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(triple != nullptr);
    auto* bytes = static_cast<std::uint8_t*>(triple);
    DWORD old_protect = 0;
    CHECK(VirtualProtect(bytes, 4096, PAGE_EXECUTE_READWRITE, &old_protect));
    CHECK(VirtualProtect(bytes + 4096, 4096, PAGE_EXECUTE_READWRITE, &old_protect));
    const std::uint8_t indirect[] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(bytes, indirect, sizeof(indirect));
    std::uint8_t* slot = bytes + 4096 + 4092;
    void* destination = bytes + 64;
    const auto disp = static_cast<std::int32_t>(slot - (bytes + 6));
    std::memcpy(bytes + 2, &disp, sizeof(disp));
    std::memcpy(slot, &destination, sizeof(destination));
    CHECK(VirtualProtect(bytes + 8192, 4096, PAGE_NOACCESS, &old_protect));
    const auto bad_slot = walk_patch_chain(bytes, replacement, 8, nullptr, destination);
    CHECK(bad_slot.status == NativeHookStatus::unreadable_memory);
    CHECK(VirtualProtect(bytes + 8192, 4096, PAGE_EXECUTE_READWRITE, &old_protect));
    const auto good_slot = walk_patch_chain(bytes, replacement, 8, nullptr, destination);
    CHECK(good_slot.ok());
    CHECK(good_slot.hops[0].shape == JumpShape::rip_indirect_jmp);
    CHECK(VirtualFree(triple, 0, MEM_RELEASE));
    return 0;
}

// ---- 第四轮独立复核 U1-U5 ----

// U1：活跃 owner 数受限于 orphan 容量，满员时新安装被拒；满员 owner 析构
// 入队失败必有独立槽接管，不会出现"登记在、所有者消失"。
int audit_capacity_bound_check() {
    const std::size_t capacity = kMaxActiveNativeHooks;
    const std::size_t active_before = NativeMethodHook::active_hook_count();
    const std::size_t retired_before = NativeMethodHook::retired_hook_count();
    CHECK(active_before <= capacity);

    std::vector<std::unique_ptr<ExecutableBytes>> pages;
    std::vector<std::unique_ptr<NativeMethodHook>> owners;
    for (std::size_t i = active_before; i < capacity; ++i) {
        pages.emplace_back(new ExecutableBytes(returning_body(42)));
        NativeHookRequest request;
        request.entry = pages.back()->data();
        request.replacement = reinterpret_cast<void*>(&replacement_function);
        request.freeze_threads = false;
        owners.emplace_back(new NativeMethodHook());
        CHECK(owners.back()->install(request).ok());
    }
    CHECK(NativeMethodHook::active_hook_count() == capacity);

    ExecutableBytes overflow_page(returning_body(42));
    NativeMethodHook overflow;
    NativeHookRequest overflow_request;
    overflow_request.entry = overflow_page.data();
    overflow_request.replacement = reinterpret_cast<void*>(&replacement_function);
    overflow_request.freeze_threads = false;
    const auto denied = overflow.install(overflow_request);
    CHECK(denied.status == NativeHookStatus::failed);
    CHECK(denied.detail.find("capacity exhausted") != std::string::npos);

    // 满员时让最后一个 owner 的 remove 失败（外部覆盖入口），随后
    // 析构交接再遇入队失败：必须落到 orphan 槽。
    std::memset(pages.back()->data(), 0x90, 14);
    FlushInstructionCache(GetCurrentProcess(), pages.back()->data(), 14);
    set_retire_enqueue_failure_injection(true);
    owners.back().reset();
    set_retire_enqueue_failure_injection(false);
    CHECK(NativeMethodHook::active_hook_count() == capacity - 1);
    // V1：活跃实例 + 已占用兜底槽仍占满总容量，不能再放行新安装。
    CHECK(NativeMethodHook::fallback_slot_count() == 1);
    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == retired_before + 1);
    CHECK(snapshot.back().original_bytes_preserved);
    CHECK(!snapshot.back().registry_released);  // orphan 未执行 release_entry
    // W3：只读查询不改变所有权计数。
    CHECK(NativeMethodHook::retired_hook_count() == retired_before + 1);
    CHECK(NativeMethodHook::retired_hooks_snapshot().size() == retired_before + 1);
    CHECK(NativeMethodHook::fallback_slot_count() == 1);

    NativeMethodHook blocked;
    NativeHookRequest retry_request;
    retry_request.entry = pages.back()->data();
    retry_request.replacement = reinterpret_cast<void*>(&replacement_function);
    retry_request.freeze_threads = false;
    CHECK(blocked.install(retry_request).status == NativeHookStatus::already_owned);

    // V1：换一个入口也必须因统一容量不变量被拒，而不是占用刚释放的活跃额度。
    ExecutableBytes extra_page(returning_body(42));
    NativeHookRequest extra_request;
    extra_request.entry = extra_page.data();
    extra_request.replacement = reinterpret_cast<void*>(&replacement_function);
    extra_request.freeze_threads = false;
    NativeMethodHook extra;
    const auto extra_result = extra.install(extra_request);
    CHECK(extra_result.status == NativeHookStatus::failed);
    CHECK(extra_result.detail.find("handoff reserves a free slot") != std::string::npos);

    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
    CHECK(NativeMethodHook::retired_hook_count() == retired_before);
    CHECK(NativeMethodHook::fallback_slot_count() == 0);
    owners.clear();
    pages.clear();
    CHECK(NativeMethodHook::active_hook_count() == active_before);
    return 0;
}

// U2：析构第一次 remove 直接抛异常时，catch 也必须交接完整 State。
int audit_destructor_throw_check() {
    ExecutableBytes page(returning_body(42));
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);
    const std::size_t retired_before = NativeMethodHook::retired_hook_count();
    const std::size_t active_before = NativeMethodHook::active_hook_count();

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = true;
    request.thread_ops = &ops;
    {
        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        // 安装成功后才打开故障：析构的 remove 在 enumerate 处抛出。
        state.fail_enumerate_throw = true;
        set_retire_enqueue_failure_injection(true);
    }
    state.fail_enumerate_throw = false;
    set_retire_enqueue_failure_injection(false);

    CHECK(NativeMethodHook::active_hook_count() == active_before);
    const auto snapshot = NativeMethodHook::retired_hooks_snapshot();
    CHECK(snapshot.size() == retired_before + 1);
    CHECK(snapshot.back().original_bytes_preserved);
    CHECK(!snapshot.back().detached);  // 入口仍挂着己方 jump，责任保留

    NativeMethodHook duplicate;
    CHECK(duplicate.install(request).status == NativeHookStatus::already_owned);
    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
    CHECK(NativeMethodHook::retired_hook_count() == retired_before);
    NativeMethodHook retry;
    CHECK(retry.install(request).ok());
    CHECK(retry.remove().ok());
    return 0;
}

// U3：resume 返回 false 必须在 install/remove/retry_detach 三条路径传播。
int audit_resume_failure_check() {
    ExecutableBytes page(returning_body(42));
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));
    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);
    const std::size_t retired_before = NativeMethodHook::retired_hook_count();

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = true;
    request.thread_ops = &ops;

    // install：恢复失败后不进入第二轮冻结。W1 要求先把上一轮可恢复责任
    // 销账；仍失败时隔离回滚返回 false，补丁与所有权一起保守保留。
    state.fail_resume = true;
    const std::size_t pending_before = NativeMethodHook::pending_resume_count();
    {
        NativeMethodHook hook;
        CHECK(hook.install(request).status == NativeHookStatus::thread_freeze_failed);
        CHECK(hook.installed());
        CHECK(std::memcmp(page.data(), original, sizeof(original)) != 0);
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
        CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);

        state.fail_resume = false;
        CHECK(NativeMethodHook::retry_pending_resumes().ok());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before);
        CHECK(hook.remove().ok());
    }
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    CHECK(NativeMethodHook::retired_hook_count() == retired_before);

    // remove：第一次冻结已经恢复原字节；恢复失败时不能建立第二轮冻结，
    // 入口保持已恢复状态，State 保留所有权等待重试。
    NativeMethodHook hook;
    CHECK(hook.install(request).ok());
    state.fail_resume = true;
    CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
    CHECK(hook.installed());
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
    // X3：只通过公开 API 清除故障并重试；入口保持库写回的原字节。
    state.fail_resume = false;
    CHECK(NativeMethodHook::retry_pending_resumes().ok());
    CHECK(NativeMethodHook::pending_resume_count() == pending_before);
    CHECK(hook.remove().ok());
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);

    // X3 负例：同样是原字节已恢复的状态，如果后续被真正外部改写，
    // 公开重试仍必须拒绝覆盖外部补丁。
    CHECK(hook.install(request).ok());
    state.fail_resume = true;
    CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
    state.fail_resume = false;
    CHECK(NativeMethodHook::retry_pending_resumes().ok());
    std::memset(page.data(), 0xCC, sizeof(original));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    CHECK(hook.remove().status == NativeHookStatus::restore_failed);
    CHECK(hook.installed());
    // 撤除模拟外部补丁后，API 自然收敛。
    std::memcpy(page.data(), original, sizeof(original));
    FlushInstructionCache(GetCurrentProcess(), page.data(), sizeof(original));
    CHECK(hook.remove().ok());

    // retry_detach：恢复失败时保留退休项与登记，撤除故障后完成断开。
    const std::size_t before_retry = NativeMethodHook::retired_hook_count();
    {
        NativeMethodHook pending;
        CHECK(pending.install(request).ok());
        state.fail_second_open = true;
        CHECK(pending.remove().status == NativeHookStatus::thread_freeze_failed);
    }
    state.fail_second_open = false;
    state.fail_resume = true;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before_retry + 1);
    // 第一次冻结已经恢复原字节；第二轮冻结被暂停责任挡住，入口保持原状。
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    state.fail_resume = false;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before_retry);
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    return 0;
}

// U4：公开异常计数在并发回调抛出与并发查询下仍准确。
int audit_concurrent_exception_count_check() {
    const auto before = hook_lifecycle_callback_exceptions();
    HookLifecyclePolicy policy;
    policy.can_reclaim = &throwing_reclaim;
    NativeMethodHook::set_lifecycle_policy(policy);

    std::vector<std::thread> callers;
    for (int t = 0; t < 4; ++t) {
        callers.emplace_back([] {
            for (int i = 0; i < 200; ++i) (void)can_reclaim_hook_resources();
        });
    }
    std::vector<std::thread> readers;
    for (int t = 0; t < 2; ++t) {
        readers.emplace_back([] {
            for (int i = 0; i < 200; ++i) (void)hook_lifecycle_callback_exceptions();
        });
    }
    for (auto& thread : callers) thread.join();
    for (auto& thread : readers) thread.join();
    CHECK(hook_lifecycle_callback_exceptions() == before + 800);
    NativeMethodHook::set_lifecycle_policy({});
    return 0;
}

// U5：未知归属与不支持控制流分列；准入条件与 install 实际调用一致。
int audit_chain_admission_checks() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);

    ExecutableBytes clean(std::vector<std::uint8_t>(256, 0x90));
    CHECK(clean.data() != nullptr);
    const auto allowed = walk_patch_chain(clean.data(), replacement, 8,
                                          nullptr, nullptr, true);
    CHECK(allowed.ok());
    CHECK(allowed.hops.empty());

    // 带副作用的序列不是纯跳板：被识别为 clean 链尾，而不是被身份检查拒绝。
    ExecutableBytes odd(std::vector<std::uint8_t>(256, 0x90));
    CHECK(odd.data() != nullptr);
    odd.data()[0] = 0x50;  // push rax
    odd.data()[1] = 0xFF;
    odd.data()[2] = 0xE0;  // jmp rax
    const auto odd_result = walk_patch_chain(odd.data(), replacement, 8,
                                             nullptr, nullptr, true);
    CHECK(odd_result.ok());
    CHECK(odd_result.hops.empty());

    // 真正的未知归属：跳板指向另一匿名页的干净代码，链尾没有身份证据。
    ExecutableBytes landing(std::vector<std::uint8_t>(256, 0x90));
    ExecutableBytes jumper(std::vector<std::uint8_t>(256, 0x90));
    CHECK(landing.data() != nullptr && jumper.data() != nullptr);
    const std::uint8_t indirect[] = {0xFF, 0x25, 0, 0, 0, 0};
    void* landing_ptr = landing.data();
    std::memcpy(jumper.data(), indirect, sizeof(indirect));
    std::memcpy(jumper.data() + 6, &landing_ptr, sizeof(landing_ptr));
    const auto unknown = walk_patch_chain(jumper.data(), replacement, 8,
                                          nullptr, nullptr, true);
    CHECK(unknown.status == NativeHookStatus::foreign_patch);

    // 真正不支持的序言由 install 的解码策略拒绝，与 walker 的身份判定无关。
    ExecutableBytes ret_page(std::vector<std::uint8_t>(256, 0x90));
    CHECK(ret_page.data() != nullptr);
    ret_page.data()[0] = 0xC3;
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = ret_page.data();
    request.replacement = replacement;
    request.freeze_threads = false;
    CHECK(hook.install(request).status == NativeHookStatus::decode_failed);
    return 0;
}

// V2/V3/W1：逐线程恢复结果。仍有暂停线程时不再建立第二轮冻结；失败线程
// 的句柄在重试成功前保持打开，成功线程的记录延迟到安全点释放。
int audit_partial_resume_responsibility_check() {
    ExecutableBytes page(returning_body(42));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));

    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    state.close_calls[state.handle_for(11)] = 0;
    state.close_calls[state.handle_for(12)] = 0;
    void* const failing_handle = state.handle_for(11);
    state.resume_fail_handles.insert(failing_handle);
    const ThreadOperations ops = make_fake_thread_ops(&state);

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = true;
    request.thread_ops = &ops;

    const std::size_t retired_before = NativeMethodHook::retired_hook_count();
    const std::size_t pending_before = NativeMethodHook::pending_resume_count();
    const std::size_t deferred_before = NativeMethodHook::deferred_resume_record_count();
    NativeMethodHook hook;
    CHECK(hook.install(request).status == NativeHookStatus::thread_freeze_failed);
    CHECK(hook.installed());  // 回滚无法证明隔离，补丁与所有权一起保留
    CHECK(std::memcmp(page.data(), original, sizeof(original)) != 0);
    CHECK(NativeMethodHook::retired_hook_count() == retired_before);
    // W1：失败线程仍暂停时，成功线程的记录只进入延迟释放链表，不能 std::free。
    CHECK(NativeMethodHook::pending_resume_count() == pending_before + 1);
    CHECK(NativeMethodHook::paused_thread_count() == 1);
    CHECK(NativeMethodHook::deferred_resume_record_count() == deferred_before + 1);
    CHECK(state.close_calls[failing_handle] == 0);  // 恢复失败不等于已收尾
    CHECK(state.close_calls[state.handle_for(12)] >= 1);

    // 故障仍在时，回收重试不会销账，也不会关闭失败句柄。
    CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
    CHECK(NativeMethodHook::pending_resume_count() == pending_before + 1);
    CHECK(NativeMethodHook::deferred_resume_record_count() == deferred_before + 1);
    CHECK(state.close_calls[failing_handle] == 0);

    state.resume_fail_handles.clear();
    CHECK(NativeMethodHook::retry_pending_resumes().ok());
    CHECK(NativeMethodHook::pending_resume_count() == pending_before);
    CHECK(NativeMethodHook::paused_thread_count() == 0);
    CHECK(NativeMethodHook::deferred_resume_record_count() == deferred_before);
    // 失败句柄重试成功后关闭一次；成功线程的记录在安全点释放。
    CHECK(state.close_calls[failing_handle] == 1);
    CHECK(hook.remove().ok());
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    CHECK(NativeMethodHook::retired_hook_count() == retired_before);
    return 0;
}

// W2：第二次冻结的枚举替身抛异常时，noexcept 包装必须返回 false，
// 不能终止进程，也不能把入口写进未证明隔离的区间。
int audit_fresh_freeze_exception_check() {
    ExecutableBytes page(returning_body(42));
    CHECK(page.data() != nullptr);
    std::uint8_t original[14]{};
    std::memcpy(original, page.data(), sizeof(original));

    FakeThreadState state;
    state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
    state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
    const ThreadOperations ops = make_fake_thread_ops(&state);

    NativeHookRequest request;
    request.entry = page.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = true;
    request.thread_ops = &ops;

    NativeMethodHook hook;
    CHECK(hook.install(request).ok());

    void* const failing_handle = state.handle_for(11);
    state.resume_fail_once_handles.insert(failing_handle);
    const std::size_t throw_on = state.enumerate_calls + 2;
    state.throw_enumerate_on_call = throw_on;

    const auto failed = hook.remove();
    CHECK(failed.status == NativeHookStatus::thread_freeze_failed);
    CHECK(hook.installed());
    CHECK(state.enumerate_calls >= throw_on);
    CHECK(NativeMethodHook::pending_resume_count() == 0);
    CHECK(NativeMethodHook::paused_thread_count() == 0);
    CHECK(NativeMethodHook::deferred_resume_record_count() == 0);
    // 第一次冻结已经恢复原字节；第二次冻结失败后不能继续写入。
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);

    // X3：第二次冻结异常后入口仍保留库写回的原字节，不再手工写回己方 jump。
    state.throw_enumerate_on_call = 0;
    CHECK(hook.remove().ok());
    CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    return 0;
}

// W3：紧急兜底的五类所有权事件计数模型。只读遍历、摘取、失败重挂
// 都不改变 fallback；只有首次接管 +1，最终离开兜底 -1。
int audit_emergency_accounting_model_check() {
    struct EmergencyModel {
        std::size_t fallback = 0;
        std::vector<int> nodes;

        void take(int value) { nodes.push_back(value); ++fallback; }
        std::vector<int> detach() {
            std::vector<int> held = nodes;
            nodes.clear();
            return held;
        }
        void relink(const std::vector<int>& held) {
            nodes.insert(nodes.end(), held.begin(), held.end());
        }
        std::size_t read_only_count() {
            const std::vector<int> held = detach();
            relink(held);
            return nodes.size();
        }
        bool promote(int value) {
            for (auto it = nodes.begin(); it != nodes.end(); ++it) {
                if (*it != value) continue;
                nodes.erase(it);
                --fallback;
                return true;
            }
            return false;
        }
    };

    EmergencyModel model;
    model.take(11);
    model.take(12);
    model.take(13);
    CHECK(model.fallback == 3);
    CHECK(model.read_only_count() == 3);
    CHECK(model.read_only_count() == 3);
    CHECK(model.fallback == 3);

    const std::vector<int> held = model.detach();
    CHECK(model.fallback == 3);
    model.relink(held);  // 模拟入队失败后的重挂，不能重加。
    CHECK(model.fallback == 3);

    CHECK(model.promote(11));
    CHECK(model.fallback == 2);
    CHECK(model.read_only_count() == 2);
    CHECK(model.promote(12));
    CHECK(model.promote(13));
    CHECK(model.fallback == 0);
    CHECK(model.nodes.empty());
    return 0;
}

// X1：保留真实 next 关系的紧急链表逐节点所有权模型。失败节点只重挂自己，
// 已处理成功节点和未处理后缀不得与公开链共享任何节点或形成环。
int audit_emergency_chain_ownership_check() {
    struct Node {
        int value = 0;
        Node* next = nullptr;
    };

    Node n11{11, nullptr};
    Node n12{12, nullptr};
    Node n13{13, nullptr};
    n11.next = &n12;
    n12.next = &n13;
    Node* published = &n11;
    std::size_t fallback = 3;

    auto collect = [&]() {
        std::vector<int> values;
        for (Node* item = published; item != nullptr; item = item->next)
            values.push_back(item->value);
        return values;
    };
    auto valid = [&]() -> bool {
        std::unordered_set<Node*> seen;
        std::size_t count = 0;
        for (Node* item = published; item != nullptr; item = item->next) {
            if (!seen.insert(item).second) return false;
            if (++count > 3) return false;
        }
        return count == fallback;
    };
    auto relink = [&](Node* node) {
        node->next = published;
        published = node;
    };
    auto promote_pass = [&](const std::unordered_set<int>& failing) -> bool {
        Node* pending = published;
        published = nullptr;
        while (pending != nullptr) {
            Node* current = pending;
            Node* next = current->next;
            // 与生产 promote_orphans 一致：先断开当前节点再决定是否重挂。
            current->next = nullptr;
            pending = next;
            if (failing.find(current->value) != failing.end()) {
                relink(current);
            } else {
                --fallback;
            }
        }
        return valid();
    };

    CHECK(valid());
    const std::unordered_set<int> first_failures{11, 13};
    CHECK(promote_pass(first_failures));
    const std::vector<int> published_after_first = collect();
    CHECK(fallback == 2);
    CHECK(published_after_first == (std::vector<int>{13, 11}));
    CHECK(n11.next == nullptr);
    CHECK(n12.next == nullptr);
    CHECK(n13.next == &n11);  // 失败节点按重挂顺序形成公开链，不共享已成功节点
    CHECK(std::find(published_after_first.begin(), published_after_first.end(), 12) ==
          published_after_first.end());

    CHECK(promote_pass({}));
    CHECK(fallback == 0);
    CHECK(published == nullptr);
    CHECK(collect().empty());
    return 0;
}

// X2：阶段锁确定性交错模型。释放侧在"归零检查 -> free"期间持锁，
// 冻结侧尝试进入必须等待释放结束；断言没有重叠进入。
int audit_lifecycle_phase_gate_model_check() {
    struct PhaseGate {
        std::recursive_mutex gate;
        std::atomic<bool> release_entered{false};
        std::atomic<bool> zero_observed{false};
        std::atomic<bool> freeze_attempted{false};
        std::atomic<bool> freeze_entered{false};
        std::atomic<bool> release_exited{false};
        std::atomic<bool> overlap{false};

        void release() {
            std::lock_guard<std::recursive_mutex> lock(gate);
            release_entered.store(true, std::memory_order_release);
            zero_observed.store(true, std::memory_order_release);
            // 把冻结线程放到"已经尝试、尚未获得阶段锁"的位置。
            while (!freeze_attempted.load(std::memory_order_acquire))
                std::this_thread::yield();
            if (freeze_entered.load(std::memory_order_acquire))
                overlap.store(true, std::memory_order_release);
            release_exited.store(true, std::memory_order_release);
        }

        void freeze() {
            freeze_attempted.store(true, std::memory_order_release);
            std::lock_guard<std::recursive_mutex> lock(gate);
            freeze_entered.store(true, std::memory_order_release);
            if (!release_exited.load(std::memory_order_acquire))
                overlap.store(true, std::memory_order_release);
        }
    };

    PhaseGate model;
    std::thread releaser([&] { model.release(); });
    while (!model.zero_observed.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::thread freezer([&] { model.freeze(); });
    releaser.join();
    freezer.join();

    CHECK(model.release_entered.load(std::memory_order_acquire));
    CHECK(model.freeze_attempted.load(std::memory_order_acquire));
    CHECK(model.freeze_entered.load(std::memory_order_acquire));
    CHECK(model.release_exited.load(std::memory_order_acquire));
    CHECK(!model.overlap.load(std::memory_order_acquire));
    return 0;
}

// 自行复检 Y1-Y5：保护区间、保护恢复失活、恢复责任门槛、moved-from 查询、替身完整性。
int audit_self_recheck_stability_check() {
    void* replacement = reinterpret_cast<void*>(&replacement_function);

    // Y1：回写长度大于 14+4 时仍要完整保护并逐字节恢复。
    {
        std::vector<std::uint8_t> body = {
            0xB8, 0x2A, 0x00, 0x00, 0x00,
            0x90, 0x90, 0x90, 0x90,
            0x48, 0x89, 0xC0,
            0x48, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x90, 0x90,
            0xC3
        };
        ExecutableBytes page(body);
        CHECK(page.data() != nullptr);
        const std::vector<std::uint8_t> original(page.data(), page.data() + 22);
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = replacement;
        request.freeze_threads = false;
        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        CHECK(hook.last_result().stolen_bytes > 18);
        CHECK(hook.remove().ok());
        CHECK(std::memcmp(page.data(), original.data(), original.size()) == 0);
    }

    // 入口补丁保护范围跨页，且两个页面的原权限不同；安装/移除后均须逐页恢复。
    {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        const auto page_size = static_cast<std::size_t>(info.dwPageSize);
        auto* base = static_cast<std::uint8_t*>(VirtualAlloc(
            nullptr, page_size * 2, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        CHECK(base != nullptr);
        struct PageOwner {
            void* base;
            ~PageOwner() { VirtualFree(base, 0, MEM_RELEASE); }
        } owner{base};
        auto* entry = base + page_size - 16;
        const auto body = returning_body(42);
        std::memcpy(entry, body.data(), body.size());
        DWORD old = 0;
        CHECK(VirtualProtect(base, page_size, PAGE_EXECUTE_READWRITE, &old));
        CHECK(VirtualProtect(base + page_size, page_size, PAGE_EXECUTE_READ, &old));
        FlushInstructionCache(GetCurrentProcess(), entry, body.size());
        auto protection_is = [](const void* address, DWORD expected) {
            MEMORY_BASIC_INFORMATION region{};
            return VirtualQuery(address, &region, sizeof(region)) == sizeof(region) &&
                   region.State == MEM_COMMIT && region.Protect == expected;
        };
        CHECK(protection_is(base, PAGE_EXECUTE_READWRITE));
        CHECK(protection_is(base + page_size, PAGE_EXECUTE_READ));
        CHECK(reinterpret_cast<Function>(entry)() == 42);
        NativeHookRequest request;
        request.entry = entry;
        request.replacement = replacement;
        request.freeze_threads = false;
        NativeMethodHook hook;
        const auto installed = hook.install(request);
        CHECK(installed.ok());
        CHECK(installed.stolen_bytes >= 14);
        CHECK(reinterpret_cast<Function>(entry)() == 100);
        CHECK(reinterpret_cast<Function>(installed.trampoline)() == 42);
        CHECK(protection_is(base, PAGE_EXECUTE_READWRITE));
        CHECK(protection_is(base + page_size, PAGE_EXECUTE_READ));
        CHECK(hook.remove().ok());
        CHECK(std::memcmp(entry, body.data(), installed.stolen_bytes) == 0);
        CHECK(reinterpret_cast<Function>(entry)() == 42);
        CHECK(protection_is(base, PAGE_EXECUTE_READWRITE));
        CHECK(protection_is(base + page_size, PAGE_EXECUTE_READ));

        // 安装恢复第二页时注入一次失败；显式恢复报错，析构必须重试成功。
        set_protection_restore_failure_injection(base + page_size);
        const auto installed_with_failure = hook.install(request);
        set_protection_restore_failure_injection(nullptr);
        CHECK(installed_with_failure.ok());
        CHECK(installed_with_failure.detail.find("warning=target protection restore failed") !=
              std::string::npos);
        CHECK(hook.installed());
        CHECK(reinterpret_cast<Function>(entry)() == 100);
        CHECK(protection_is(base, PAGE_EXECUTE_READWRITE));
        CHECK(protection_is(base + page_size, PAGE_EXECUTE_READ));
        CHECK(hook.remove().ok());
        CHECK(reinterpret_cast<Function>(entry)() == 42);

        // 移除恢复第一页时同样注入一次失败，确认字节与两页原权限均恢复。
        CHECK(hook.install(request).ok());
        set_protection_restore_failure_injection(base);
        const auto removed_with_failure = hook.remove();
        set_protection_restore_failure_injection(nullptr);
        CHECK(removed_with_failure.ok());
        CHECK(removed_with_failure.detail.find("warning=protection restore failed") !=
              std::string::npos);
        CHECK(!hook.installed());
        CHECK(std::memcmp(entry, body.data(), installed.stolen_bytes) == 0);
        CHECK(reinterpret_cast<Function>(entry)() == 42);
        CHECK(protection_is(base, PAGE_EXECUTE_READWRITE));
        CHECK(protection_is(base + page_size, PAGE_EXECUTE_READ));
    }

    // Y3：入口已恢复但恢复责任未销账时，第二次 remove 不得释放 trampoline。
    {
        ExecutableBytes page(returning_body(42));
        CHECK(page.data() != nullptr);
        std::uint8_t original[14]{};
        std::memcpy(original, page.data(), sizeof(original));
        FakeThreadState state;
        state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
        state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
        const ThreadOperations ops = make_fake_thread_ops(&state);
        const std::size_t pending_before = NativeMethodHook::pending_resume_count();
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = replacement;
        request.freeze_threads = true;
        request.thread_ops = &ops;

        NativeMethodHook hook;
        CHECK(hook.install(request).ok());
        state.fail_resume = true;
        CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
        CHECK(hook.installed());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
        CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);

        const auto blocked = hook.remove();
        CHECK(blocked.status == NativeHookStatus::thread_freeze_failed);
        CHECK(hook.installed());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
        CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);

        state.fail_resume = false;
        CHECK(NativeMethodHook::retry_pending_resumes().ok());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before);
        CHECK(hook.remove().ok());
        CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
    }

    // 析构交接后，即使 force=true，也不得越过未完成的线程恢复责任。
    {
        ExecutableBytes page(returning_body(42));
        CHECK(page.data() != nullptr);
        std::uint8_t original[14]{};
        std::memcpy(original, page.data(), sizeof(original));
        FakeThreadState state;
        state.contexts[state.handle_for(11)].rip = reinterpret_cast<void*>(0x1000);
        state.contexts[state.handle_for(12)].rip = reinterpret_cast<void*>(0x2000);
        const ThreadOperations ops = make_fake_thread_ops(&state);
        const std::size_t pending_before = NativeMethodHook::pending_resume_count();
        const std::size_t retired_before = NativeMethodHook::retired_hook_count();
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = replacement;
        request.freeze_threads = true;
        request.thread_ops = &ops;

        {
            NativeMethodHook hook;
            CHECK(hook.install(request).ok());
            state.fail_resume = true;
            CHECK(hook.remove().status == NativeHookStatus::thread_freeze_failed);
            CHECK(std::memcmp(page.data(), original, sizeof(original)) == 0);
        }
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
        CHECK(NativeMethodHook::retired_hook_count() == retired_before + 1);
        const auto queued = NativeMethodHook::retired_hooks_snapshot();
        CHECK(queued.back().detached);
        const void* const trampoline = queued.back().trampoline;
        CHECK(trampoline != nullptr);

        CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before + 2);
        CHECK(NativeMethodHook::retired_hook_count() == retired_before + 1);
        const auto kept = NativeMethodHook::retired_hooks_snapshot();
        CHECK(kept.back().trampoline == trampoline);
        MEMORY_BASIC_INFORMATION region{};
        CHECK(VirtualQuery(trampoline, &region, sizeof(region)) != 0);
        CHECK(region.State == MEM_COMMIT);

        state.fail_resume = false;
        CHECK(NativeMethodHook::retry_pending_resumes().ok());
        CHECK(NativeMethodHook::pending_resume_count() == pending_before);
        CHECK(NativeMethodHook::reclaim_retired_hooks(true).ok());
        CHECK(NativeMethodHook::retired_hook_count() == retired_before);
    }

    // Y4：moved-from 实例的查询与显式卸载必须安全返回。
    {
        ExecutableBytes page(returning_body(7));
        CHECK(page.data() != nullptr);
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = replacement;
        request.freeze_threads = false;
        NativeMethodHook owner;
        CHECK(owner.install(request).ok());
        NativeMethodHook moved(std::move(owner));
        CHECK(!owner.installed());
        CHECK(!owner.verify());
        CHECK(owner.entry_state() == HookEntryState::detached);
        CHECK(owner.remove().status == NativeHookStatus::not_installed);
        CHECK(owner.reattach().status == NativeHookStatus::not_installed);
        CHECK(owner.last_result().status == NativeHookStatus::failed);
        CHECK(owner.request().entry == nullptr);
        CHECK(moved.remove().ok());
    }

    // Y5：缺函数指针的线程替身在写补丁前被拒绝。
    {
        ExecutableBytes page(returning_body(42));
        CHECK(page.data() != nullptr);
        FakeThreadState state;
        ThreadOperations partial = make_fake_thread_ops(&state);
        partial.close = nullptr;
        NativeHookRequest request;
        request.entry = page.data();
        request.replacement = replacement;
        request.freeze_threads = true;
        request.thread_ops = &partial;
        NativeMethodHook hook;
        CHECK(hook.install(request).status == NativeHookStatus::invalid_argument);
        CHECK(!hook.installed());
        CHECK(state.suspend_calls == 0);
    }
    return 0;
}

} // namespace

int main() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);

    {
        ExecutableBytes target(returning_body(42));
        CHECK(target.data() != nullptr);
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;

        const auto installed = hook.install(request);
        CHECK(installed.ok());
        CHECK(installed.hops == 0);
        CHECK(installed.stolen_bytes >= 14);
        CHECK(installed.resolved_entry == target.data());
        CHECK(reinterpret_cast<Function>(target.data())() == 100);
        CHECK(reinterpret_cast<Function>(installed.trampoline)() == 42);

        const auto removed = hook.remove();
        CHECK(removed.ok());
        CHECK(!hook.installed());
        CHECK(reinterpret_cast<Function>(target.data())() == 42);
    }

    {
        ExecutableBytes mod_body(returning_body(7));
        ExecutableBytes target(std::vector<std::uint8_t>(256, 0x90));
        CHECK(mod_body.data() != nullptr);
        CHECK(target.data() != nullptr);
        write_external_chain(target.data(), mod_body.data());

        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;

        // 入口带外部跳板：默认 reject_unknown 必须拒绝，且不留下已安装状态。
        const auto rejected = hook.install(request);
        CHECK(rejected.status == NativeHookStatus::foreign_patch);
        CHECK(!hook.installed());

        // 显式授权 follow_origin，且把链尾声明为可信来源。
        request.policy = CoexistencePolicy::follow_origin;
        request.allow_third_party = true;
        request.trusted_origin = mod_body.data();
        const auto installed = hook.install(request);
        CHECK(installed.ok());
        CHECK(installed.hops == 1);
        CHECK(installed.resolved_entry == mod_body.data());
        CHECK(reinterpret_cast<Function>(target.data())() == 100);
        CHECK(reinterpret_cast<Function>(installed.trampoline)() == 7);

        const auto removed = hook.remove();
        CHECK(removed.ok());
        CHECK(reinterpret_cast<Function>(target.data())() == 7);
    }

    {
        ExecutableBytes target(returning_body(42));
        NativeMethodHook first;
        NativeMethodHook second;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;

        CHECK(first.install(request).ok());
        const auto duplicate = second.install(request);
        CHECK(duplicate.status == NativeHookStatus::already_owned);
        CHECK(first.remove().ok());
        CHECK(second.install(request).ok());
        CHECK(second.remove().ok());
    }

    {
        std::vector<std::uint8_t> bad_bytes(256, 0x90);
        bad_bytes[0] = 0xC3;
        ExecutableBytes target(bad_bytes);
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;

        const auto result = hook.install(request);
        CHECK(result.status == NativeHookStatus::decode_failed);
        CHECK(!hook.installed());
    }

    {
        ExecutableBytes target(returning_body(42));
        NativeHookProviderOptions options;
        options.freeze_threads = false;
        NativeHookProvider provider(options);
        monobridge::ExecutionContext context;

        auto session = provider.create_session(context);
        CHECK(session.has_value());
        auto hook = provider.install(context, session.value(),
                                     pointer_key(target.data()),
                                     pointer_key(replacement));
        CHECK(hook.has_value());
        CHECK(provider.active_hook_count() == 1);
        CHECK(reinterpret_cast<Function>(target.data())() == 100);
        CHECK(provider.remove(context, session.value(), hook.value()).has_value());
        CHECK(provider.active_hook_count() == 0);
        CHECK(reinterpret_cast<Function>(target.data())() == 42);
        CHECK(provider.close_session(context, session.value()).has_value());
    }

    // ---- PatchChain：干净入口走链成功 ----
    {
        FakeModule module;
        void* entry = reinterpret_cast<void*>(0x1000);
        module.owners[entry] = PatchOwner::mono_runtime;
        const auto result = walk_patch_chain_with(entry, replacement, 8, "",
                                                  make_fake_backend(&module));
        CHECK(result.ok());
        CHECK(result.hops.size() == 0);
        CHECK(result.origin == entry);
        CHECK(result.origin_is_method);
    }

    // ---- PatchChain：6 种跳板形状全部识别（生产解码见 audit_parser_checks） ----
    {
        const JumpShape shapes[] = {
            JumpShape::rel32_jmp, JumpShape::rip_indirect_jmp, JumpShape::rax_abs_jmp,
            JumpShape::r10_abs_jmp, JumpShape::short_jmp, JumpShape::lea_rip_jmp
        };
        for (const JumpShape shape : shapes) {
            FakeModule module;
            void* entry = reinterpret_cast<void*>(0x2000);
            void* origin = reinterpret_cast<void*>(0x3000);
            module.jumps[entry] = FakeJump{shape, origin};
            module.owners[origin] = PatchOwner::mono_runtime;
            const auto result = walk_patch_chain_with(entry, replacement, 8, "",
                                                      make_fake_backend(&module));
            CHECK(result.ok());
            CHECK(result.hops.size() == 1);
            CHECK(result.hops[0].shape == shape);
            CHECK(result.origin == origin);
            CHECK(result.origin_is_method);
        }
    }

    // ---- PatchChain：链尾归属 unknown / self 拒绝 ----
    {
        for (const PatchOwner owner : {PatchOwner::unknown, PatchOwner::self}) {
            FakeModule module;
            void* entry = reinterpret_cast<void*>(0x4000);
            module.owners[entry] = owner;
            const auto result = walk_patch_chain_with(entry, replacement, 8, "",
                                                      make_fake_backend(&module));
            CHECK(result.status == NativeHookStatus::foreign_patch);
        }
        // third_party 干净入口返回 ok，但 origin_is_method=false。
        FakeModule third;
        void* entry = reinterpret_cast<void*>(0x4100);
        third.owners[entry] = PatchOwner::third_party;
        const auto third_result = walk_patch_chain_with(entry, replacement, 8, "",
                                                        make_fake_backend(&third));
        CHECK(third_result.ok());
        CHECK(!third_result.origin_is_method);
    }

    // ---- PatchChain：指向己方 replacement 拒绝，深链拒绝 ----
    {
        FakeModule self_module;
        void* entry = reinterpret_cast<void*>(0x5000);
        self_module.jumps[entry] = FakeJump{JumpShape::rel32_jmp, replacement};
        const auto self_result = walk_patch_chain_with(entry, replacement, 8, "",
                                                       make_fake_backend(&self_module));
        CHECK(self_result.status == NativeHookStatus::foreign_patch);

        FakeModule loop_module;
        void* a = reinterpret_cast<void*>(0x6000);
        void* b = reinterpret_cast<void*>(0x6100);
        loop_module.jumps[a] = FakeJump{JumpShape::rel32_jmp, b};
        loop_module.jumps[b] = FakeJump{JumpShape::rel32_jmp, a};
        loop_module.owners[a] = PatchOwner::mono_runtime;
        loop_module.owners[b] = PatchOwner::mono_runtime;
        const auto loop_result = walk_patch_chain_with(a, replacement, 8, "",
                                                       make_fake_backend(&loop_module));
        CHECK(loop_result.status == NativeHookStatus::chain_too_deep);
    }

    // ---- verify / reattach：己方 jump 被覆盖后 verify 失败，默认策略拒绝 ----
    {
        ExecutableBytes target(returning_body(42));
        ExecutableBytes third_party(returning_body(9));
        CHECK(target.data() != nullptr);
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;
        CHECK(hook.install(request).ok());
        std::uint8_t expected[14]{};
        std::memcpy(expected, target.data(), sizeof(expected));
        CHECK(hook.verify());

        // 用完整 E9 跳板模拟第三方覆盖，不能只改首字节留下半截 jump。
        write_external_chain(target.data(), third_party.data());
        FlushInstructionCache(GetCurrentProcess(), target.data(), 5);
        CHECK(!hook.verify());

        const auto reattached = hook.reattach();
        // 默认策略拒绝接管外部跳板，且保留原所有权供后续清理。
        CHECK(reattached.status == NativeHookStatus::foreign_patch);
        CHECK(hook.installed());

        // 恢复安装时的 jump 字节，remove 可正常校验所有权并清理。
        std::memcpy(target.data(), expected, sizeof(expected));
        FlushInstructionCache(GetCurrentProcess(), target.data(), sizeof(expected));
        CHECK(hook.remove().ok());
    }

    // ---- 审查报告失败夹具 ----
    CHECK(audit_parser_checks() == 0);
    CHECK(audit_reattach_checks(CoexistencePolicy::follow_origin, "follow_origin") == 0);
    CHECK(audit_reattach_checks(CoexistencePolicy::head_insert, "head_insert") == 0);
    CHECK(audit_self_target_check() == 0);
    CHECK(audit_internal_branch_check() == 0);
    CHECK(audit_destructor_check() == 0);
    CHECK(audit_context_rollback_check() == 0);
    CHECK(audit_context_stray_check() == 0);
    CHECK(audit_diagnostic_after_resume_check() == 0);
    CHECK(audit_retired_detach_check() == 0);
    CHECK(audit_lifecycle_callback_check() == 0);
    CHECK(audit_provider_policy_check() == 0);
    CHECK(audit_relocation_precision_check() == 0);
    CHECK(audit_memory_and_decode_checks() == 0);
    CHECK(audit_entry_indeterminate_check() == 0);
    CHECK(audit_orphan_check() == 0);
    CHECK(audit_no_alloc_while_paused_check() == 0);
    CHECK(audit_noexcept_boundary_check() == 0);
    CHECK(audit_retry_detach_registry_check() == 0);
    CHECK(audit_remove_resume_check() == 0);
    CHECK(audit_guard_and_slot_checks() == 0);
    CHECK(audit_capacity_bound_check() == 0);
    CHECK(audit_destructor_throw_check() == 0);
    CHECK(audit_resume_failure_check() == 0);
    CHECK(audit_partial_resume_responsibility_check() == 0);
    CHECK(audit_fresh_freeze_exception_check() == 0);
    CHECK(audit_emergency_accounting_model_check() == 0);
    CHECK(audit_emergency_chain_ownership_check() == 0);
    CHECK(audit_lifecycle_phase_gate_model_check() == 0);
    CHECK(audit_concurrent_exception_count_check() == 0);
    CHECK(audit_chain_admission_checks() == 0);
    CHECK(audit_self_recheck_stability_check() == 0);

    std::puts("MonoBridge native hook tests passed");
    return 0;
}

#else

int main() {
    std::fputs("MonoBridge native hook tests require x64\n", stderr);
    return 2;
}

#endif
