#include <monobridge/hooks_native.hpp>

#include "fake_mono_backend.hpp"

#include <cstdio>
#include <cstring>

#if defined(_M_X64)

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using monobridge::hooks::NativeHookRequest;
using monobridge::hooks::NativeHookResult;
using monobridge::hooks::NativeHookStatus;
using monobridge::hooks::NativeMethodHook;
using monobridge::test::FakeMonoFixture;

namespace {

using Function = int(__cdecl*)();

int replacement_function() { return 100; }

class ExecutableBytes final {
public:
    explicit ExecutableBytes(const std::vector<std::uint8_t>& bytes) {
        memory_ = static_cast<std::uint8_t*>(
            ::VirtualAlloc(nullptr, 256, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!memory_) return;
        std::memcpy(memory_, bytes.data(), bytes.size());
        DWORD ignored = 0;
        ::VirtualProtect(memory_, 256, PAGE_EXECUTE_READWRITE, &ignored);
        ::FlushInstructionCache(::GetCurrentProcess(), memory_, bytes.size());
    }

    ~ExecutableBytes() {
        if (memory_) ::VirtualFree(memory_, 0, MEM_RELEASE);
    }

    ExecutableBytes(const ExecutableBytes&) = delete;
    ExecutableBytes& operator=(const ExecutableBytes&) = delete;

    std::uint8_t* data() const { return memory_; }

private:
    std::uint8_t* memory_ = nullptr;
};

// mov eax,value; nops; mov rax,rax; nops; ret. >= 14 stolen bytes so the
// register-neutral jump fits without touching any GPR.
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
    ::FlushInstructionCache(::GetCurrentProcess(), memory, 5);
}

monobridge::hooks::MonoMethodEntryRequest stamina_request() {
    monobridge::hooks::MonoMethodEntryRequest request;
    request.runtime_module = "fake-mono";
    request.binding.assembly = "Assembly-CSharp";
    request.binding.name_space = "";
    request.binding.type = "Stat";
    request.binding.method = "set_Value";
    request.binding.parameter_count = 1;
    request.force_no_inlining = true;
    return request;
}

int g_failures = 0;

#define CHECK(expression)                                                        \
    do {                                                                         \
        if (!(expression)) {                                                      \
            std::fprintf(stderr, "FAIL %s line %d: %s\n", __func__, __LINE__,     \
                         #expression);                                            \
            ++g_failures;                                                         \
        }                                                                         \
    } while (false)

// --- Resolution chain ----------------------------------------------------

void test_resolution_success() {
    FakeMonoFixture mono;
    ExecutableBytes jit(returning_body(42));
    mono.jit_entry = jit.data();

    const auto result = monobridge::hooks::resolve_mono_method_entry_with(
        stamina_request(), mono.backend());

    CHECK(result.ok());
    CHECK(result.status == NativeHookStatus::ok);
    CHECK(result.entry == jit.data());
    CHECK(result.method == mono.method_pointer());
    CHECK(result.no_inlining_changed);
    CHECK(mono.set_no_inlining_called);
    CHECK((mono.implementation_flags() & 0x0008u) != 0);
    CHECK(mono.attach_calls == 1);
    CHECK(mono.compile_calls == 1);
    CHECK(mono.last_assembly == "Assembly-CSharp");
    CHECK(mono.last_type == "Stat");
    CHECK(mono.last_method == "set_Value");
}

void test_resolution_no_inlining_already_set() {
    FakeMonoFixture mono;
    ExecutableBytes jit(returning_body(42));
    mono.jit_entry = jit.data();
    mono.inline_already_set = true;

    const auto result = monobridge::hooks::resolve_mono_method_entry_with(
        stamina_request(), mono.backend());
    CHECK(result.ok());
    CHECK(!result.no_inlining_changed);
}

void test_resolution_namespace_fallback() {
    FakeMonoFixture mono;
    ExecutableBytes jit(returning_body(42));
    mono.jit_entry = jit.data();
    mono.require_empty_namespace = true;
    auto request = stamina_request();
    request.binding.name_space = "SomeNamespace";

    const auto result = monobridge::hooks::resolve_mono_method_entry_with(request, mono.backend());
    CHECK(result.ok());
    CHECK(mono.last_type == "Stat");
}

void test_resolution_failures() {
    {
        FakeMonoFixture mono;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend_missing_symbol());
        CHECK(result.status == NativeHookStatus::mono_symbol_missing);
    }
    {
        FakeMonoFixture mono;
        mono.domain_available = false;
        mono.root_domain_available = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::mono_not_attached);
    }
    {
        FakeMonoFixture mono;
        mono.attach_succeeds = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::mono_not_attached);
    }
    {
        FakeMonoFixture mono;
        mono.assembly_loaded = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::mono_assembly_missing);
    }
    {
        FakeMonoFixture mono;
        mono.class_exists = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::mono_class_missing);
    }
    {
        FakeMonoFixture mono;
        mono.method_exists = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::mono_method_missing);
    }
    {
        FakeMonoFixture mono;
        mono.compiled = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::not_compiled);
    }
    {
        FakeMonoFixture mono;
        mono.inlining_write_allowed = false;
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            stamina_request(), mono.backend());
        CHECK(result.status == NativeHookStatus::protection_failed);
    }
    {
        FakeMonoFixture mono;
        auto request = stamina_request();
        request.binding.method.clear();
        const auto result = monobridge::hooks::resolve_mono_method_entry_with(
            request, mono.backend());
        CHECK(result.status == NativeHookStatus::invalid_argument);
    }
}

// --- Local full chain: fake resolve -> hook -> call -> restore ------------

void test_full_chain() {
    FakeMonoFixture mono;
    ExecutableBytes jit(returning_body(42));
    mono.jit_entry = jit.data();

    const auto resolved = monobridge::hooks::resolve_mono_method_entry_with(
        stamina_request(), mono.backend());
    CHECK(resolved.ok());

    const auto replacement = reinterpret_cast<void*>(&replacement_function);
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = resolved.entry;
    request.replacement = replacement;
    request.binding = stamina_request().binding;
    request.freeze_threads = false;

    const auto installed = hook.install(request);
    CHECK(installed.ok());
    CHECK(installed.hops == 0);
    CHECK(installed.stolen_bytes >= 14);
    CHECK(reinterpret_cast<Function>(jit.data())() == 100);
    CHECK(reinterpret_cast<Function>(installed.trampoline)() == 42);

    const auto removed = hook.remove();
    CHECK(removed.ok());
    CHECK(reinterpret_cast<Function>(jit.data())() == 42);
}

void test_chain_follow_then_remove() {
    FakeMonoFixture mono;
    ExecutableBytes jit(returning_body(7));
    ExecutableBytes entry(std::vector<std::uint8_t>(256, 0x90));
    mono.jit_entry = jit.data();
    write_external_chain(entry.data(), jit.data());

    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = entry.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    // 入口有外部跳板：显式授权 follow_origin（默认 reject_unknown 会拒绝）。
    request.policy = monobridge::hooks::CoexistencePolicy::follow_origin;
    request.allow_third_party = true;
    // 匿名 JIT 链尾必须由调用方（Mono 解析层）声明为可信来源。
    request.trusted_origin = jit.data();

    const auto installed = hook.install(request);
    CHECK(installed.ok());
    CHECK(installed.hops == 1);
    CHECK(installed.resolved_entry == jit.data());
    CHECK(reinterpret_cast<Function>(entry.data())() == 100);
    CHECK(reinterpret_cast<Function>(installed.trampoline)() == 7);
    CHECK(hook.remove().ok());
}

void test_conflict_and_fail_closed() {
    ExecutableBytes target(returning_body(42));
    const auto replacement = reinterpret_cast<void*>(&replacement_function);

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

    std::vector<std::uint8_t> bad(256, 0x90);
    bad[0] = 0xC3;
    ExecutableBytes unsafe(bad);
    request.entry = unsafe.data();
    NativeMethodHook rejecting;
    const auto result = rejecting.install(request);
    CHECK(result.status == NativeHookStatus::decode_failed);
    CHECK(!rejecting.installed());
}

// --- Diagnostics ---------------------------------------------------------

void test_diagnostics() {
    monobridge::hooks::MemoryHookDiagnosticSink sink(512);
    monobridge::hooks::set_hook_diagnostic_sink(&sink);

    ExecutableBytes target(returning_body(42));
    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = target.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;

    CHECK(hook.install(request).ok());
    CHECK(hook.remove().ok());

    const auto records = sink.snapshot();
    bool saw_begin = false;
    bool saw_ok = false;
    bool saw_remove = false;
    for (const auto& record : records) {
        if (record.stage == monobridge::hooks::HookDiagnosticStage::install_begin) saw_begin = true;
        if (record.stage == monobridge::hooks::HookDiagnosticStage::install_ok) saw_ok = true;
        if (record.stage == monobridge::hooks::HookDiagnosticStage::remove_ok) saw_remove = true;
    }
    CHECK(saw_begin);
    CHECK(saw_ok);
    CHECK(saw_remove);

    const std::string report = monobridge::hooks::format_hook_diagnostic_records(records);
    CHECK(report.find("stage=install_begin") != std::string::npos);
    CHECK(report.find("status=ok") != std::string::npos);
    CHECK(report.find("stolen=") != std::string::npos);

    // A failed install must leave an install_failed record with the status.
    std::vector<std::uint8_t> bad(256, 0x90);
    bad[0] = 0xC3;
    ExecutableBytes unsafe(bad);
    request.entry = unsafe.data();
    NativeMethodHook rejecting;
    const auto failed = rejecting.install(request);
    CHECK(failed.status == NativeHookStatus::decode_failed);

    const auto after_failure = sink.snapshot();
    bool saw_failure = false;
    for (const auto& record : after_failure) {
        if (record.stage == monobridge::hooks::HookDiagnosticStage::install_failed &&
            record.status == NativeHookStatus::decode_failed) {
            saw_failure = true;
        }
    }
    CHECK(saw_failure);

    monobridge::hooks::set_hook_diagnostic_sink(nullptr);
}

void test_file_sink() {
    const std::string path = "monobridge-hook-local-diagnostic.log";
    ::DeleteFileA(path.c_str());
    monobridge::hooks::FileHookDiagnosticSink sink(path);
    CHECK(sink.opened());

    monobridge::hooks::HookDiagnosticRecord record;
    record.stage = monobridge::hooks::HookDiagnosticStage::install_failed;
    record.status = NativeHookStatus::decode_failed;
    record.entry = reinterpret_cast<void*>(0x1234);
    record.detail = "local fixture check";
    sink.write(record);

    FILE* file = nullptr;
    fopen_s(&file, path.c_str(), "rb");
    CHECK(file != nullptr);
    if (file) {
        char buffer[512]{};
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer) - 1, file);
        buffer[read] = '\0';
        std::fclose(file);
        const std::string content(buffer);
        CHECK(content.find("stage=install_failed") != std::string::npos);
        CHECK(content.find("status=decode_failed") != std::string::npos);
        CHECK(content.find("local fixture check") != std::string::npos);
    }
    ::DeleteFileA(path.c_str());
}

// --- Stress and concurrency ---------------------------------------------

void test_stress_cycles() {
    const auto replacement = reinterpret_cast<void*>(&replacement_function);
    for (int i = 0; i < 64; ++i) {
        ExecutableBytes target(returning_body(static_cast<std::uint8_t>(i & 0x7F)));
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;
        const auto installed = hook.install(request);
        CHECK(installed.ok());
        CHECK(reinterpret_cast<Function>(target.data())() == 100);
        CHECK(reinterpret_cast<Function>(installed.trampoline)() == (i & 0x7F));
        CHECK(hook.remove().ok());
        CHECK(reinterpret_cast<Function>(target.data())() == (i & 0x7F));
    }
}

void test_concurrent_distinct_entries() {
    constexpr int kThreads = 4;
    constexpr int kIterations = 24;
    const auto replacement = reinterpret_cast<void*>(&replacement_function);
    std::atomic<int> failures{0};

    auto worker = [&](int seed) {
        for (int i = 0; i < kIterations; ++i) {
            ExecutableBytes target(returning_body(static_cast<std::uint8_t>(seed * 16 + i)));
            NativeMethodHook hook;
            NativeHookRequest request;
            request.entry = target.data();
            request.replacement = replacement;
            request.freeze_threads = false;
            const auto installed = hook.install(request);
            if (!installed.ok()) { ++failures; continue; }
            if (reinterpret_cast<Function>(target.data())() != 100) ++failures;
            if (!hook.remove().ok()) ++failures;
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) threads.emplace_back(worker, i + 1);
    for (auto& thread : threads) thread.join();
    CHECK(failures.load() == 0);
}

// --- Provider session ----------------------------------------------------

void test_provider_session_chain() {
    ExecutableBytes target(returning_body(42));
    monobridge::hooks::NativeHookProviderOptions options;
    options.freeze_threads = false;
    monobridge::hooks::NativeHookProvider provider(options);
    monobridge::ExecutionContext context;

    auto session = provider.create_session(context);
    CHECK(session.has_value());

    char key[64]{};
    std::snprintf(key, sizeof(key), "entry:0x%llx",
                  static_cast<unsigned long long>(
                      reinterpret_cast<std::uintptr_t>(target.data())));
    char replacement_key[64]{};
    std::snprintf(replacement_key, sizeof(replacement_key), "ptr:0x%llx",
                  static_cast<unsigned long long>(
                      reinterpret_cast<std::uintptr_t>(replacement_function)));

    auto hook = provider.install(context, session.value(), key, replacement_key);
    CHECK(hook.has_value());
    CHECK(provider.active_hook_count() == 1);
    CHECK(reinterpret_cast<Function>(target.data())() == 100);
    CHECK(provider.remove(context, session.value(), hook.value()).has_value());
    CHECK(provider.active_hook_count() == 0);
    CHECK(reinterpret_cast<Function>(target.data())() == 42);
    CHECK(provider.close_session(context, session.value()).has_value());
}

// --- Retirement / in-flight call lifecycle -------------------------------

void test_retirement_policy() {
    using namespace monobridge::hooks;
    const auto replacement = reinterpret_cast<void*>(&replacement_function);
    const std::size_t before = NativeMethodHook::retired_hook_count();

    bool quiet = false;
    HookLifecyclePolicy policy;
    // 无捕获 lambda 可转为函数指针；布尔由 context 提供，避免全局可变状态。
    policy.can_reclaim = [](void* context) -> bool {
        return *static_cast<bool*>(context);
    };
    policy.context = &quiet;
    NativeMethodHook::set_lifecycle_policy(policy);

    {
        ExecutableBytes target(returning_body(42));
        NativeMethodHook hook;
        NativeHookRequest request;
        request.entry = target.data();
        request.replacement = replacement;
        request.freeze_threads = false;
        CHECK(hook.install(request).ok());
        // 宿主声明存在在途调用：入口恢复，但 trampoline 转退休队列不释放。
        CHECK(hook.remove().ok());
        CHECK(NativeMethodHook::retired_hook_count() == before + 1);
        CHECK(reinterpret_cast<Function>(target.data())() == 42);
    }

    // 安全点未到：回收请求推迟，资源仍可追踪。
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before + 1);
    // 安全点到达：统一回收。
    quiet = true;
    CHECK(NativeMethodHook::reclaim_retired_hooks(false).ok());
    CHECK(NativeMethodHook::retired_hook_count() == before);

    NativeMethodHook::set_lifecycle_policy(HookLifecyclePolicy{});
}

} // namespace

// 含 E8 call rel32 的目标序言：call helper(eax=7;ret) + 9 nop 到 14 字节 + ret。
// 用于验证重定位后 trampoline 里的 call 落到正确目标。
void test_relative_branch_relocation() {
    ExecutableBytes helper(std::vector<std::uint8_t>{0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    CHECK(helper.data() != nullptr);

    std::vector<std::uint8_t> body(64, 0x90);
    // 先放占位，分配后按实际地址回填 rel32。
    body[0] = 0xE8;
    std::memset(body.data() + 1, 0, 4);
    for (std::size_t i = 5; i < 14; ++i) body[i] = 0x90;
    body[14] = 0xC3;
    ExecutableBytes jit(body);
    CHECK(jit.data() != nullptr);

    const auto real_rel = static_cast<std::int32_t>(
        reinterpret_cast<std::uintptr_t>(helper.data()) -
        (reinterpret_cast<std::uintptr_t>(jit.data()) + 5));
    std::memcpy(jit.data() + 1, &real_rel, sizeof(real_rel));
    FlushInstructionCache(GetCurrentProcess(), jit.data(), 15);

    // 原始序言可正常执行并拿到 helper 设置的 eax=7。
    CHECK(reinterpret_cast<Function>(jit.data())() == 7);

    NativeMethodHook hook;
    NativeHookRequest request;
    request.entry = jit.data();
    request.replacement = reinterpret_cast<void*>(&replacement_function);
    request.freeze_threads = false;
    const auto installed = hook.install(request);
    CHECK(installed.ok());
    CHECK(installed.relocated >= 1);          // E8 分支必须被登记为重定位
    CHECK(reinterpret_cast<Function>(jit.data())() == 100);
    // trampoline 重放序言：call 必须落到 helper（eax=7），随后 ret。
    CHECK(reinterpret_cast<Function>(installed.trampoline)() == 7);
    CHECK(hook.remove().ok());
}

int main() {
    test_relative_branch_relocation();
    test_resolution_success();
    test_resolution_no_inlining_already_set();
    test_resolution_namespace_fallback();
    test_resolution_failures();
    test_full_chain();
    test_chain_follow_then_remove();
    test_conflict_and_fail_closed();
    test_diagnostics();
    test_file_sink();
    test_stress_cycles();
    test_concurrent_distinct_entries();
    test_provider_session_chain();
    test_retirement_policy();

    if (g_failures != 0) {
        std::fprintf(stderr, "MonoBridge local hook tests failed: %d check(s)\n", g_failures);
        return 1;
    }
    std::puts("MonoBridge local hook tests passed");
    return 0;
}

#else

int main() {
    std::fputs("MonoBridge local hook tests require x64\n", stderr);
    return 2;
}

#endif
