#include <monobridge/hooks/HookDiagnostics.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace monobridge::hooks {
namespace {

std::mutex& global_sink_mutex() {
    static std::mutex mutex;
    return mutex;
}

IHookDiagnosticSink*& global_sink() {
    static IHookDiagnosticSink* sink = nullptr;
    return sink;
}

std::uint64_t current_thread_id() {
#ifdef _WIN32
    return static_cast<std::uint64_t>(::GetCurrentThreadId());
#else
    return 0;
#endif
}

std::string pointer_hex(void* value) {
    if (!value) return "0x0";
    std::ostringstream stream;
    stream << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(value);
    return stream.str();
}

std::mutex& lifecycle_mutex() {
    static std::mutex mutex;
    return mutex;
}

bool (*g_can_reclaim)(void*) = nullptr;
void* g_lifecycle_context = nullptr;
// 审查 U4：查询接口是公开的，回调也可能来自任意宿主线程；统计必须是原子的。
std::atomic<std::uint64_t> g_lifecycle_exceptions{0};
// 审查 U4：一次性故障注入只供单线程回归使用；生产不得调用。
std::atomic<bool> g_inject_retire_failure{false};

} // namespace

void set_global_hook_lifecycle(bool (*can_reclaim)(void* context), void* context) noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex());
    g_can_reclaim = can_reclaim;
    g_lifecycle_context = context;
}

bool has_global_hook_lifecycle() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex());
    return g_can_reclaim != nullptr;
}

bool can_reclaim_hook_resources() noexcept {
    bool (*callback)(void*) = nullptr;
    void* context = nullptr;
    try {
        // 回调必须在锁外执行：宿主可能在回调内查询退休队列。
        std::lock_guard<std::mutex> lock(lifecycle_mutex());
        callback = g_can_reclaim;
        context = g_lifecycle_context;
    } catch (...) {
        ++g_lifecycle_exceptions;
        return false;  // 锁都拿不到时按"不安全"处理。
    }
    if (!callback) return true;
    try {
        // 审查 T4：宿主回调未声明 noexcept，异常不能穿越本 noexcept 边界。
        // 失败方向必须是保守的：保留资源，等下一次安全点再试。
        return callback(context) != false;
    } catch (...) {
        ++g_lifecycle_exceptions;
        return false;
    }
}

std::uint64_t hook_lifecycle_callback_exceptions() noexcept {
    return g_lifecycle_exceptions.load(std::memory_order_relaxed);
}

void set_retire_enqueue_failure_injection(bool inject) noexcept {
    g_inject_retire_failure.store(inject, std::memory_order_relaxed);
}

bool consume_retire_enqueue_failure_injection() noexcept {
    // 一次性：exchange 保证并发调用时只有一个消费者拿到 true。
    return g_inject_retire_failure.exchange(false, std::memory_order_relaxed);
}

const char* hook_diagnostic_stage_text(HookDiagnosticStage stage) noexcept {
    switch (stage) {
        case HookDiagnosticStage::install_begin: return "install_begin";
        case HookDiagnosticStage::resolve_entry: return "resolve_entry";
        case HookDiagnosticStage::patch_chain: return "patch_chain";
        case HookDiagnosticStage::claim_entry: return "claim_entry";
        case HookDiagnosticStage::decode_prologue: return "decode_prologue";
        case HookDiagnosticStage::build_trampoline: return "build_trampoline";
        case HookDiagnosticStage::patch_memory: return "patch_memory";
        case HookDiagnosticStage::install_ok: return "install_ok";
        case HookDiagnosticStage::install_failed: return "install_failed";
        case HookDiagnosticStage::remove_begin: return "remove_begin";
        case HookDiagnosticStage::remove_ok: return "remove_ok";
        case HookDiagnosticStage::remove_failed: return "remove_failed";
    }
    return "unknown";
}

MemoryHookDiagnosticSink::MemoryHookDiagnosticSink(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity) {}

void MemoryHookDiagnosticSink::write(const HookDiagnosticRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.push_back(record);
    while (records_.size() > capacity_) records_.erase(records_.begin());
}

std::vector<HookDiagnosticRecord> MemoryHookDiagnosticSink::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

void MemoryHookDiagnosticSink::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
}

FileHookDiagnosticSink::FileHookDiagnosticSink(std::string path)
    : path_(std::move(path)) {
    std::lock_guard<std::mutex> lock(mutex_);
    // "a" appends: repeated host restarts keep one evidence file. A missing
    // directory is reported through opened() instead of silently lost.
    FILE* file = nullptr;
    fopen_s(&file, path_.c_str(), "a");
    if (file) {
        opened_ = true;
        std::fclose(file);
    }
}

FileHookDiagnosticSink::~FileHookDiagnosticSink() = default;

void FileHookDiagnosticSink::write(const HookDiagnosticRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) return;
    FILE* file = nullptr;
    fopen_s(&file, path_.c_str(), "a");
    if (!file) return;
    const std::string line = format_hook_diagnostic_record(record);
    std::fwrite(line.data(), 1, line.size(), file);
    std::fwrite("\n", 1, 1, file);
    std::fclose(file);
}

std::string format_hook_diagnostic_record(const HookDiagnosticRecord& record) {
    std::ostringstream stream;
    stream << "stage=" << hook_diagnostic_stage_text(record.stage)
           << " status=" << native_hook_status_text(record.status)
           << " thread=" << record.thread_id
           << " entry=" << pointer_hex(record.entry)
           << " resolved=" << pointer_hex(record.resolved_entry)
           << " trampoline=" << pointer_hex(record.trampoline)
           << " hops=" << record.hops
           << " stolen=" << record.stolen_bytes
           << " relocated=" << record.relocated;
    if (!record.detail.empty()) {
        // Detail may contain spaces and pointer bytes; keep it last and quoted
        // so log scrapers can split on the fixed key=value prefix.
        stream << " detail=\"" << record.detail << '"';
    }
    return stream.str();
}

std::string format_hook_diagnostic_records(
    const std::vector<HookDiagnosticRecord>& records) {
    std::ostringstream stream;
    for (const auto& record : records) {
        stream << format_hook_diagnostic_record(record) << '\n';
    }
    return stream.str();
}

IHookDiagnosticSink* hook_diagnostic_sink() noexcept {
    std::lock_guard<std::mutex> lock(global_sink_mutex());
    return global_sink();
}

void set_hook_diagnostic_sink(IHookDiagnosticSink* sink) noexcept {
    std::lock_guard<std::mutex> lock(global_sink_mutex());
    global_sink() = sink;
}

void emit_hook_diagnostic(const HookDiagnosticRecord& record) noexcept {
    try {
    HookDiagnosticRecord copy = record;
    if (copy.thread_id == 0) copy.thread_id = current_thread_id();
    IHookDiagnosticSink* sink = hook_diagnostic_sink();
    // Diagnostics are observational: a host sink must not interrupt resource
    // commits, retries or destructors when it throws.
    if (sink) {
        try { sink->write(copy); } catch (...) {}
    }
    } catch (...) { /* Includes allocation while copying the diagnostic. */ }
}

} // namespace monobridge::hooks
