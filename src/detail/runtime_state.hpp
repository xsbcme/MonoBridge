#pragma once

#include <monobridge/runtime.hpp>
#include <monobridge/BindingRegistry.hpp>

#include <deque>
#include <mutex>
#include <string_view>

namespace monobridge::detail {

struct ScopeState {
    std::uint64_t id = 0;
    std::shared_ptr<ScopeState> parent;
    bool closed = false;
    std::size_t active = 0;
    std::size_t pending = 0;
    std::size_t normal_pending = 0;
    std::size_t capacity = 0;
};
struct LaneState {
    std::weak_ptr<RuntimeState> owner;
    std::string name;
    std::thread::id thread;
    LaneOptions options;
    bool closed = false;
    bool entered = false;
    std::size_t active = 0;
    std::size_t normal_pending = 0;
    std::size_t control_pending = 0;
    std::uint64_t last_normal_scope = 0;
    std::uint64_t last_control_scope = 0;
    std::size_t control_streak = 0;
    std::deque<std::shared_ptr<TaskState>> queue;
};
struct BindingState {
    std::weak_ptr<RuntimeState> owner;
    std::shared_ptr<ScopeState> scope;
    std::shared_ptr<LaneState> lane;
    MethodSpec spec;
    BindingGeneration generation;
    std::shared_ptr<const MethodToken> token;
};
struct FieldBindingState {
    std::weak_ptr<RuntimeState> owner;
    std::shared_ptr<ScopeState> scope;
    std::shared_ptr<LaneState> lane;
    FieldSpec spec;
    BindingGeneration generation;
    std::shared_ptr<const FieldToken> token;
};
struct TaskState {
    mutable std::mutex mutex;
    std::weak_ptr<RuntimeState> owner;
    std::uint64_t id = 0;
    std::shared_ptr<BindingState> binding;
    std::shared_ptr<ScopeState> scope;
    std::vector<Value> arguments;
    SubmitOptions options;
    Error failure_context;
    TaskStatus status = TaskStatus::Pending;
    std::optional<Result<Value>> result;
};
struct RuntimeState {
    mutable std::mutex mutex;
    // Diagnostic state has its own lock so object-operation failures can record an
    // event while holding only this lock. Lock order is always mutex -> diagnostic_mutex;
    // failure()/record() never take mutex and therefore never invert that order.
    mutable std::mutex diagnostic_mutex;
    std::uint64_t id = 0;
    RuntimePhase phase = RuntimePhase::Running;
    std::unique_ptr<Backend> backend;
    std::shared_ptr<BindingRegistry> bindings = std::make_shared<BindingRegistry>();
    std::uint64_t binding_generation = 0;
    Options options;
    std::shared_ptr<ScopeState> root = std::make_shared<ScopeState>();
    std::vector<std::shared_ptr<LaneState>> lanes;
    std::vector<std::shared_ptr<ShutdownParticipant>> shutdown_participants;
    std::size_t pending = 0;
    std::size_t normal_pending = 0;
    std::size_t control_pending = 0;
    std::size_t reserved_capacity = 0;
    std::size_t active = 0;
    std::size_t entries = 0;
    std::uint64_t next_scope = 1;
    std::uint64_t next_operation = 1;
    std::uint64_t next_event = 1;
    std::uint64_t lost = 0;
    std::deque<DiagnosticEvent> events;
    bool disconnecting = false;
    bool finalizing = false;
};

bool closed(const std::shared_ptr<ScopeState>& scope) noexcept;
bool descendant(const std::shared_ptr<ScopeState>& scope,
                const std::shared_ptr<ScopeState>& parent) noexcept;
void record(RuntimeState& state, Stage stage, std::uint64_t operation,
            std::uint64_t scope, std::optional<ErrorCode> error,
            std::string_view message, const BindingState* binding = nullptr) noexcept;
Error failure(RuntimeState& state, ErrorCode code, Stage stage, std::string message,
              std::uint64_t operation = 0, std::uint64_t scope = 0,
              const BindingState* binding = nullptr);
std::uint64_t next_operation_id(RuntimeState& state);
void add_active(RuntimeState& state, const std::shared_ptr<ScopeState>& scope,
                const std::shared_ptr<ScopeState>& dependency,
                const std::shared_ptr<LaneState>& lane) noexcept;
void finalize(const std::shared_ptr<RuntimeState>& state) noexcept;
struct Operation {
    std::shared_ptr<RuntimeState> owner;
    std::shared_ptr<ScopeState> scope;
    std::shared_ptr<ScopeState> dependency;
    std::shared_ptr<LaneState> lane;
    ~Operation();
};
// A minimal activity lease for object-lifecycle operations (retain/make_weak/promote_weak)
// that carry no scope or lane context. It participates in the global active-operation
// count so stop() drains object operations together with scoped calls, and it advances
// the stop state machine when the last lease is released.
struct ObjectOperation {
    std::shared_ptr<RuntimeState> owner;
    ~ObjectOperation();
};
struct EntryState {
    std::shared_ptr<RuntimeState> owner;
    std::shared_ptr<LaneState> lane;
    ~EntryState();
};
void account_pending(RuntimeState& state, const TaskState& task, bool added) noexcept;
void cancel_pending(RuntimeState& state, const std::shared_ptr<TaskState>& task,
                    ErrorCode code, Stage stage) noexcept;
void cancel_scope(RuntimeState& state, const std::shared_ptr<ScopeState>& scope) noexcept;
RuntimeSnapshot snapshot(const std::shared_ptr<RuntimeState>& state);
Result<Value> call_backend(RuntimeState& state, const BindingState& binding,
                           const std::vector<Value>& arguments, std::uint64_t operation);
void record_result(RuntimeState& state, const BindingState& binding,
                   std::uint64_t operation, std::uint64_t scope, const Result<Value>& result) noexcept;
void record_result(RuntimeState& state, const FieldBindingState& binding,
                   std::uint64_t operation, std::uint64_t scope, const Result<Value>& result) noexcept;

} // namespace monobridge::detail
