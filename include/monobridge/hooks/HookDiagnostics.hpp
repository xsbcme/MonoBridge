#pragma once

#include <monobridge/hooks/NativeHookTypes.hpp>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace monobridge::hooks {

// One record per state transition of a native hook. Stages are ordered so a
// reader can find the first non-ok record and stop there.
enum class HookDiagnosticStage {
    install_begin,
    resolve_entry,
    patch_chain,
    claim_entry,
    decode_prologue,
    build_trampoline,
    patch_memory,
    install_ok,
    install_failed,
    remove_begin,
    remove_ok,
    remove_failed
};

const char* hook_diagnostic_stage_text(HookDiagnosticStage stage) noexcept;

struct HookDiagnosticRecord {
    HookDiagnosticStage stage = HookDiagnosticStage::install_begin;
    NativeHookStatus status = NativeHookStatus::failed;
    void* entry = nullptr;
    void* resolved_entry = nullptr;
    void* trampoline = nullptr;
    std::uint32_t hops = 0;
    std::uint32_t stolen_bytes = 0;
    std::uint32_t relocated = 0;
    std::uint64_t thread_id = 0;
    std::string detail;
};

// Sink interface kept trivial so a host can forward records into its own
// logger. No allocation policy is imposed by the hook engine.
class IHookDiagnosticSink {
public:
    virtual ~IHookDiagnosticSink() = default;
    virtual void write(const HookDiagnosticRecord& record) = 0;
};

// In-memory ring buffer. Bounded so a long-lived game process cannot grow it
// without limit; iteration order is insertion order with oldest age first.
class MemoryHookDiagnosticSink final : public IHookDiagnosticSink {
public:
    explicit MemoryHookDiagnosticSink(std::size_t capacity = 256);

    void write(const HookDiagnosticRecord& record) override;
    std::vector<HookDiagnosticRecord> snapshot() const;
    void clear();
    std::size_t capacity() const noexcept { return capacity_; }

private:
    mutable std::mutex mutex_;
    std::size_t capacity_ = 256;
    std::vector<HookDiagnosticRecord> records_;
};

// Appends one line per record. Each line is self-contained so a truncated log
// still leaves parseable evidence; no tail pointer or shared state is needed.
class FileHookDiagnosticSink final : public IHookDiagnosticSink {
public:
    explicit FileHookDiagnosticSink(std::string path);
    ~FileHookDiagnosticSink() override;

    void write(const HookDiagnosticRecord& record) override;
    const std::string& path() const noexcept { return path_; }
    bool opened() const noexcept { return opened_; }

private:
    std::mutex mutex_;
    std::string path_;
    bool opened_ = false;
};

// Stable, machine-parsable text: stage=... status=... entry=0x... detail=...
std::string format_hook_diagnostic_record(const HookDiagnosticRecord& record);
std::string format_hook_diagnostic_records(const std::vector<HookDiagnosticRecord>& records);

// Process-wide default sink. Null means diagnostics are discarded; setting it
// is a host-level decision and is never done by the library itself.
IHookDiagnosticSink* hook_diagnostic_sink() noexcept;
void set_hook_diagnostic_sink(IHookDiagnosticSink* sink) noexcept;

// Convenience for hosts that want one call covering stage, status and detail.
void emit_hook_diagnostic(const HookDiagnosticRecord& record) noexcept;

} // namespace monobridge::hooks
