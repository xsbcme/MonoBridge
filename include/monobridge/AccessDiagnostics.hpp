#pragma once

#include <monobridge/error.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace monobridge {

// One record per metadata/read/write transition. Stages are ordered by the
// logical access chain so the first non-ok record identifies the failing layer.
enum class AccessDiagnosticStage {
    bind_begin,
    bind_cache_hit,
    bind_cache_miss,
    bind_commit,
    bind_failed,
    generation_stale,
    read_begin,
    read_ok,
    read_failed,
    write_begin,
    write_verify,
    write_ok,
    write_failed
};

const char* access_diagnostic_stage_text(AccessDiagnosticStage stage) noexcept;

struct AccessDiagnosticRecord {
    AccessDiagnosticStage stage = AccessDiagnosticStage::bind_begin;
    bool ok = true;
    ErrorCode code = ErrorCode::BackendFailure;
    std::uint64_t trace_id = 0;
    std::uint64_t operation_id = 0;
    std::uint64_t runtime_id = 0;
    std::uint64_t generation = 0;
    std::uint64_t thread_id = 0;
    std::string target;
    std::string detail;
};

class IAccessDiagnosticSink {
public:
    virtual ~IAccessDiagnosticSink() = default;
    virtual void write(const AccessDiagnosticRecord& record) = 0;
};

// Bounded ring. A long-lived host cannot grow this without limit.
class MemoryAccessDiagnosticSink final : public IAccessDiagnosticSink {
public:
    explicit MemoryAccessDiagnosticSink(std::size_t capacity = 256);

    void write(const AccessDiagnosticRecord& record) override;
    std::vector<AccessDiagnosticRecord> snapshot() const;
    void clear();
    std::size_t capacity() const noexcept { return capacity_; }

private:
    mutable std::mutex mutex_;
    std::size_t capacity_ = 256;
    std::vector<AccessDiagnosticRecord> records_;
};

// Appends self-contained lines. A truncated log still leaves parseable records.
class FileAccessDiagnosticSink final : public IAccessDiagnosticSink {
public:
    explicit FileAccessDiagnosticSink(std::string path);
    ~FileAccessDiagnosticSink() override;

    void write(const AccessDiagnosticRecord& record) override;
    const std::string& path() const noexcept { return path_; }
    bool opened() const noexcept { return opened_; }

private:
    mutable std::mutex mutex_;
    std::string path_;
    bool opened_ = false;
};

std::string format_access_diagnostic_record(const AccessDiagnosticRecord& record);
std::string format_access_diagnostic_records(
    const std::vector<AccessDiagnosticRecord>& records);

IAccessDiagnosticSink* access_diagnostic_sink() noexcept;
void set_access_diagnostic_sink(IAccessDiagnosticSink* sink) noexcept;
void emit_access_diagnostic(const AccessDiagnosticRecord& record) noexcept;

} // namespace monobridge
