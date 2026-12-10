#include <monobridge/AccessDiagnostics.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdio>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace monobridge {
namespace {

std::mutex& global_sink_mutex() {
    static std::mutex mutex;
    return mutex;
}

IAccessDiagnosticSink*& global_sink() {
    static IAccessDiagnosticSink* sink = nullptr;
    return sink;
}

std::uint64_t current_thread_id() {
#ifdef _WIN32
    return static_cast<std::uint64_t>(::GetCurrentThreadId());
#else
    return 0;
#endif
}

} // namespace

const char* access_diagnostic_stage_text(AccessDiagnosticStage stage) noexcept {
    switch (stage) {
        case AccessDiagnosticStage::bind_begin: return "bind_begin";
        case AccessDiagnosticStage::bind_cache_hit: return "bind_cache_hit";
        case AccessDiagnosticStage::bind_cache_miss: return "bind_cache_miss";
        case AccessDiagnosticStage::bind_commit: return "bind_commit";
        case AccessDiagnosticStage::bind_failed: return "bind_failed";
        case AccessDiagnosticStage::generation_stale: return "generation_stale";
        case AccessDiagnosticStage::read_begin: return "read_begin";
        case AccessDiagnosticStage::read_ok: return "read_ok";
        case AccessDiagnosticStage::read_failed: return "read_failed";
        case AccessDiagnosticStage::write_begin: return "write_begin";
        case AccessDiagnosticStage::write_verify: return "write_verify";
        case AccessDiagnosticStage::write_ok: return "write_ok";
        case AccessDiagnosticStage::write_failed: return "write_failed";
    }
    return "unknown";
}

MemoryAccessDiagnosticSink::MemoryAccessDiagnosticSink(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity) {}

void MemoryAccessDiagnosticSink::write(const AccessDiagnosticRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.push_back(record);
    while (records_.size() > capacity_) records_.erase(records_.begin());
}

std::vector<AccessDiagnosticRecord> MemoryAccessDiagnosticSink::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

void MemoryAccessDiagnosticSink::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    records_.clear();
}

FileAccessDiagnosticSink::FileAccessDiagnosticSink(std::string path)
    : path_(std::move(path)) {
    std::lock_guard<std::mutex> lock(mutex_);
    FILE* file = nullptr;
    fopen_s(&file, path_.c_str(), "a");
    if (file) {
        opened_ = true;
        std::fclose(file);
    }
}

FileAccessDiagnosticSink::~FileAccessDiagnosticSink() = default;

void FileAccessDiagnosticSink::write(const AccessDiagnosticRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) return;
    FILE* file = nullptr;
    fopen_s(&file, path_.c_str(), "a");
    if (!file) return;
    const std::string line = format_access_diagnostic_record(record);
    std::fwrite(line.data(), 1, line.size(), file);
    std::fwrite("\n", 1, 1, file);
    std::fclose(file);
}

std::string format_access_diagnostic_record(const AccessDiagnosticRecord& record) {
    std::ostringstream stream;
    stream << "stage=" << access_diagnostic_stage_text(record.stage)
           << " ok=" << (record.ok ? "1" : "0")
           << " code=" << error_code_name(record.code)
           << " trace=" << record.trace_id
           << " operation=" << record.operation_id
           << " runtime=" << record.runtime_id
           << " generation=" << record.generation
           << " thread=" << record.thread_id;
    if (!record.target.empty()) stream << " target=\"" << record.target << '"';
    if (!record.detail.empty()) stream << " detail=\"" << record.detail << '"';
    return stream.str();
}

std::string format_access_diagnostic_records(
    const std::vector<AccessDiagnosticRecord>& records) {
    std::ostringstream stream;
    for (const auto& record : records) {
        stream << format_access_diagnostic_record(record) << '\n';
    }
    return stream.str();
}

IAccessDiagnosticSink* access_diagnostic_sink() noexcept {
    std::lock_guard<std::mutex> lock(global_sink_mutex());
    return global_sink();
}

void set_access_diagnostic_sink(IAccessDiagnosticSink* sink) noexcept {
    std::lock_guard<std::mutex> lock(global_sink_mutex());
    global_sink() = sink;
}

void emit_access_diagnostic(const AccessDiagnosticRecord& record) noexcept {
    try {
    AccessDiagnosticRecord copy = record;
    if (copy.thread_id == 0) copy.thread_id = current_thread_id();
    IAccessDiagnosticSink* sink = access_diagnostic_sink();
    if (sink) sink->write(copy);
    } catch (...) { /* Diagnostics must not change operation results. */ }
}

} // namespace monobridge
