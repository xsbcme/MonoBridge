#pragma once

#include "backend.hpp"
#include "WritePolicy.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace monobridge {

namespace detail {
struct RuntimeState;
struct ScopeState;
struct LaneState;
struct BindingState;
struct FieldBindingState;
struct EntryState;
struct TaskState;
struct HookSessionState;
void finalize(const std::shared_ptr<RuntimeState>& state) noexcept;
Result<Value> invoke_shutdown(const std::shared_ptr<RuntimeState>& state,
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments);
Result<Value> invoke_context_erased(const EntryState* context,
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments);
}

class ScopeView;
class ShutdownContext;

// Running -> Stopping -> Releasing -> Stopped. CleanupFailed is a terminal-but-retryable
// state entered when the Releasing stage cannot complete (e.g. release scheduling failed);
// the host may retry cleanup, but the shutdown ticket must not report completion.
enum class RuntimePhase { Running, Stopping, Releasing, Stopped, CleanupFailed };
enum class TaskStatus { Pending, Running, Succeeded, Failed, Cancelled, DeadlineExceeded };
enum class CancelOutcome { Cancelled, AlreadyRunning, AlreadyFinished };

struct Options {
    std::size_t queue_capacity = 64;
    std::size_t diagnostic_capacity = 256;
    // The clock must be thread-safe, monotonic and nonthrowing.
    std::function<std::chrono::steady_clock::time_point()> clock =
        [] { return std::chrono::steady_clock::now(); };
    std::size_t control_queue_capacity = 16;
};

enum class TaskPriority { Normal, Control };

struct ScopeOptions {
    // Normal-priority quota including child scopes. Zero uses the runtime limit.
    std::size_t queue_capacity = 0;
};

struct LaneOptions {
    std::size_t queue_capacity = 0;
    std::size_t reserved_capacity = 0;
    std::size_t control_capacity = 8;
    // A named phase must be supplied by the host at every entry.
    std::string phase;
    // Called on the lane thread outside runtime locks before each entry.
    // Captured host state must remain valid until the lane and active entries are gone.
    std::function<Result<void>()> validate_entry;
};

struct PumpOptions {
    std::size_t max_tasks = 16;
    std::optional<std::chrono::steady_clock::duration> time_budget;
};

struct SubmitOptions {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    TaskPriority priority = TaskPriority::Normal;
};

struct DiagnosticEvent {
    std::uint64_t sequence = 0;
    std::uint64_t operation_id = 0;
    std::uint64_t scope_id = 0;
    Stage stage = Stage::Connect;
    std::optional<ErrorCode> error;
    std::string message;
    std::string target;
    std::string lane;
};

struct RuntimeSnapshot {
    std::uint64_t instance_id = 0;
    RuntimePhase phase = RuntimePhase::Stopped;
    std::size_t pending = 0;
    std::size_t active_operations = 0;
    std::size_t active_entries = 0;
    std::uint64_t lost_events = 0;
    std::vector<DiagnosticEvent> events;
};

struct ScopeSnapshot {
    std::uint64_t id = 0;
    bool closed = true;
    std::size_t active_operations = 0;
    std::size_t pending = 0;
};

struct LaneSnapshot {
    bool closed = true;
    std::size_t active_operations = 0;
    std::size_t active_entries = 0;
    std::size_t pending = 0;

    bool drained() const noexcept { return closed && active_operations == 0 && active_entries == 0; }
};

struct PumpResult {
    std::size_t executed = 0;
    std::size_t expired = 0;
    std::size_t remaining = 0;
    bool budget_exhausted = false;
};

class Scope {
public:
    Scope() = default;
    ~Scope();
    Scope(Scope&& other) noexcept;
    Scope& operator=(Scope&& other) noexcept;
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ScopeSnapshot close() noexcept;
    ScopeSnapshot snapshot() const noexcept;
    ScopeView view() const noexcept;

private:
    friend class Runtime;
    Scope(std::weak_ptr<detail::RuntimeState> owner,
          std::shared_ptr<detail::ScopeState> state);
    std::weak_ptr<detail::RuntimeState> owner_;
    std::shared_ptr<detail::ScopeState> state_;
};

class ScopeView {
public:
    ScopeSnapshot snapshot() const noexcept;
private:
    friend class Scope;
    std::weak_ptr<detail::RuntimeState> owner_;
    std::shared_ptr<detail::ScopeState> state_;
};

class Lane {
public:
    Lane() = default;
    LaneSnapshot snapshot() const noexcept;
private:
    friend class Runtime;
    std::shared_ptr<detail::LaneState> state_;
};

class ExecutionContext {
public:
    ExecutionContext();
    ~ExecutionContext();
    ExecutionContext(ExecutionContext&& other) noexcept;
    ExecutionContext& operator=(ExecutionContext&& other) noexcept;
    ExecutionContext(const ExecutionContext&) = delete;
    ExecutionContext& operator=(const ExecutionContext&) = delete;
private:
    friend class Runtime;
    friend class HookSession;
    friend struct detail::HookSessionState;
    std::unique_ptr<detail::EntryState> state_;
};

class ShutdownTicket {
public:
    RuntimeSnapshot snapshot() const;
    bool completed() const noexcept;
    // Retry a failed/draining release even after the Runtime wrapper is destroyed.
    // Does not restart a running runtime or wait for active operations.
    void retry() const noexcept;
private:
    friend class Runtime;
    std::shared_ptr<detail::RuntimeState> state_;
};

class RuntimeActivity {
public:
    RuntimeActivity() = default;
    ~RuntimeActivity();
    RuntimeActivity(RuntimeActivity&&) noexcept;
    RuntimeActivity& operator=(RuntimeActivity&&) noexcept;
    RuntimeActivity(const RuntimeActivity&) = delete;
    RuntimeActivity& operator=(const RuntimeActivity&) = delete;
private:
    friend class Runtime;
    explicit RuntimeActivity(std::shared_ptr<detail::RuntimeState> state)
        : state_(std::move(state)) {}
    std::shared_ptr<detail::RuntimeState> state_;
};

class ShutdownParticipant {
public:
    virtual ~ShutdownParticipant() = default;
    // false means cleanup is still draining; the participant remains registered for
    // Runtime::stop() or ShutdownTicket::retry(). Implementations must not wait for
    // in-flight work.
    virtual Result<bool> shutdown(ShutdownContext& context) = 0;
};

namespace detail {
TaskStatus task_status(const std::shared_ptr<TaskState>& task);
std::optional<Result<Value>> task_result(const std::shared_ptr<TaskState>& task);
CancelOutcome cancel_task(const std::shared_ptr<TaskState>& task) noexcept;
std::uint64_t task_id(const std::shared_ptr<TaskState>& task) noexcept;
}

template <class T>
class Task {
public:
    std::uint64_t operation_id() const noexcept { return detail::task_id(state_); }
    TaskStatus status() const { return detail::task_status(state_); }
    CancelOutcome cancel() noexcept { return detail::cancel_task(state_); }
    std::optional<Result<T>> poll() const {
        auto result = detail::task_result(state_);
        if (!result) return std::nullopt;
        return detail::decode<T>(std::move(*result));
    }
private:
    friend class Runtime;
    explicit Task(std::shared_ptr<detail::TaskState> state) : state_(std::move(state)) {}
    std::shared_ptr<detail::TaskState> state_;
};

template <class Signature>
class Method {
private:
    friend class Runtime;
    friend class ShutdownContext;
    explicit Method(std::shared_ptr<detail::BindingState> state) : state_(std::move(state)) {}
    std::shared_ptr<detail::BindingState> state_;
};

class ShutdownContext {
public:
    template <class R, class... Args>
    Result<R> invoke(const Method<R(Args...)>& method,
                     typename detail::Identity<Args>::type... arguments) const {
        return detail::decode<R>(detail::invoke_shutdown(state_, method.state_,
            {Value(std::move(arguments))...}));
    }
private:
    friend class Runtime;
    friend void detail::finalize(const std::shared_ptr<detail::RuntimeState>&) noexcept;
    explicit ShutdownContext(std::shared_ptr<detail::RuntimeState> state)
        : state_(std::move(state)) {}
    std::shared_ptr<detail::RuntimeState> state_;
};

template <class T>
class Field {
private:
    friend class Runtime;
    explicit Field(std::shared_ptr<detail::FieldBindingState> state) : state_(std::move(state)) {}
    std::shared_ptr<detail::FieldBindingState> state_;
};

class Runtime {
public:
    static Result<Runtime> connect(std::unique_ptr<Backend> backend, Options options = {});
    ~Runtime();
    Runtime(Runtime&& other) noexcept;
    Runtime& operator=(Runtime&& other) noexcept;
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    Result<Scope> create_scope(ScopeOptions options = {});
    Result<Scope> create_scope(const Scope& parent, ScopeOptions options = {});
    Result<Lane> create_lane(std::string name,
                             std::thread::id thread = std::this_thread::get_id());
    Result<Lane> create_lane(std::string name, LaneOptions options,
                             std::thread::id thread = std::this_thread::get_id());
    Result<void> close_lane(const Lane& lane);
    Result<ExecutionContext> enter(const Lane& lane, std::string_view phase = {});
    Result<void> check_context(const ExecutionContext& context, const Lane& lane) const;
    Result<PumpResult> pump(const Lane& lane, std::size_t max_tasks = 16);
    Result<PumpResult> pump(const Lane& lane, PumpOptions options,
                            std::string_view phase = {});
    ShutdownTicket stop() noexcept;
    RuntimeSnapshot snapshot() const;
    Result<void> register_shutdown_participant(
        const std::shared_ptr<ShutdownParticipant>& participant);
    // Callback accesses participate in stop admission and draining. A returned
    // adapter does not keep a destroyed Runtime running.
    Result<std::shared_ptr<HookSafeAccessBackend>> hook_safe_backend();

    template <class Signature>
    Result<Method<Signature>> bind(const Scope& scope, const Lane& lane, MethodName name) {
        auto binding = bind_erased(scope, lane,
            detail::SignatureTraits<Signature>::specification(std::move(name)));
        if (!binding) return std::move(binding).error();
        return Method<Signature>(std::move(binding).value());
    }

    // Bind an instance method. The bound signature excludes the implicit target; pass
    // the target object as the first argument of the instance invoke overload.
    template <class Signature>
    Result<Method<Signature>> bind_instance(const Scope& scope, const Lane& lane, MethodName name) {
        auto spec = detail::SignatureTraits<Signature>::specification(std::move(name));
        spec.kind = MethodKind::Instance;
        auto binding = bind_erased(scope, lane, std::move(spec));
        if (!binding) return std::move(binding).error();
        return Method<Signature>(std::move(binding).value());
    }

    template <class R, class... Args>
    Result<R> invoke(const ExecutionContext& context, const Method<R(Args...)>& method,
                     typename detail::Identity<Args>::type... arguments) {
        return detail::decode<R>(invoke_erased(context, method.state_,
            {Value(std::move(arguments))...}, nullptr));
    }

    // Invoke a previously bound method through the runtime that owns the supplied
    // context. This form is useful to providers that must not retain a Runtime wrapper.
    template <class R, class... Args>
    static Result<R> invoke_context(const ExecutionContext& context,
                                    const Method<R(Args...)>& method,
                                    typename detail::Identity<Args>::type... arguments) {
        return detail::decode<R>(detail::invoke_context_erased(context.state_.get(),
            method.state_, {Value(std::move(arguments))...}));
    }

    // Instance method invocation: the target object must originate from this runtime
    // and be compatible with the method's declaring type. Object parameters flow
    // through the same Value path as scalars.
    template <class R, class... Args>
    Result<R> invoke(const ExecutionContext& context, const Method<R(Args...)>& method,
                     const ObjectRef& target,
                     typename detail::Identity<Args>::type... arguments) {
        if (!target.token()) return Error{ErrorCode::NullObject, Stage::Invoke, "invoke target is empty"};
        return detail::decode<R>(invoke_instance_erased(context, method.state_, *target.token(),
            {Value(std::move(arguments))...}));
    }

    // Bind a field by assembly, type and name. The template parameter is the field's
    // value type (ObjectRef for reference-typed fields).
    template <class T>
    Result<Field<T>> bind_field(const Scope& scope, const Lane& lane, FieldName name,
                                FieldKind kind = FieldKind::Instance) {
        FieldSpec spec{std::move(name), detail::ValueTraits<T>::type, kind};
        auto binding = bind_field_erased(scope, lane, std::move(spec));
        if (!binding) return std::move(binding).error();
        return Field<T>(std::move(binding).value());
    }

    template <class T>
    Result<T> read_field(const ExecutionContext& context, const Field<T>& field) {
        return detail::decode<T>(read_field_erased(context, field.state_, nullptr));
    }
    template <class T>
    Result<T> read_field(const ExecutionContext& context, const Field<T>& field, const ObjectRef& target) {
        if (!target.token()) return Error{ErrorCode::NullObject, Stage::Invoke, "read target is empty"};
        return detail::decode<T>(read_field_erased(context, field.state_, target.token().get()));
    }
    template <class T>
    Result<void> write_field(const ExecutionContext& context, const Field<T>& field, T value,
                             WritePolicy policy = WritePolicy{false}) {
        return write_field_erased(context, field.state_, nullptr, Value(std::move(value)), std::move(policy));
    }
    template <class T>
    Result<void> write_field(const ExecutionContext& context, const Field<T>& field,
                             const ObjectRef& target, T value,
                             WritePolicy policy = WritePolicy{false}) {
        if (!target.token()) return Error{ErrorCode::NullObject, Stage::Invoke, "write target is empty"};
        return write_field_erased(context, field.state_, target.token().get(), Value(std::move(value)), std::move(policy));
    }

    // Object lifecycle. retain_object wraps a managed object value produced by a call
    // or read into an explicit strong reference; make_weak downgrades it; promote_weak
    // upgrades a weak reference back to a strong one, failing with ObjectCollected.
    Result<ObjectRef> retain_object(const ObjectRef& object);
    Result<WeakRef> make_weak(const ObjectRef& object);
    Result<ObjectRef> promote_weak(const WeakRef& weak);

    template <class R, class... Args>
    Result<Task<R>> submit(const Method<R(Args...)>& method,
                            typename detail::Identity<Args>::type... arguments) {
        return submit_with({}, method, std::move(arguments)...);
    }

    template <class R, class... Args>
    Result<Task<R>> submit_with(SubmitOptions options, const Method<R(Args...)>& method,
                                 typename detail::Identity<Args>::type... arguments) {
        auto task = submit_erased(method.state_, {Value(std::move(arguments))...}, options, nullptr);
        if (!task) return std::move(task).error();
        return Task<R>(std::move(task).value());
    }

    template <class R, class... Args>
    Result<R> invoke_in(const ExecutionContext& context, const Scope& scope,
                        const Method<R(Args...)>& method,
                        typename detail::Identity<Args>::type... arguments) {
        return detail::decode<R>(invoke_erased(context, method.state_,
            {Value(std::move(arguments))...}, &scope));
    }

    template <class R, class... Args>
    Result<Task<R>> submit_in(const Scope& scope, const Method<R(Args...)>& method,
                              typename detail::Identity<Args>::type... arguments) {
        return submit_in_with(scope, {}, method, std::move(arguments)...);
    }

    template <class R, class... Args>
    Result<Task<R>> submit_in_with(const Scope& scope, SubmitOptions options,
                                   const Method<R(Args...)>& method,
                                   typename detail::Identity<Args>::type... arguments) {
        auto task = submit_erased(method.state_,
            {Value(std::move(arguments))...}, options, &scope);
        if (!task) return std::move(task).error();
        return Task<R>(std::move(task).value());
    }

private:
    friend class HookSession;
    friend class HookHandle;
    explicit Runtime(std::shared_ptr<detail::RuntimeState> state);
    static Result<RuntimeActivity> acquire_activity(const ExecutionContext& context);
    Result<Scope> create_scope_with(std::shared_ptr<detail::ScopeState> parent, ScopeOptions options);
    Result<std::shared_ptr<detail::BindingState>> bind_erased(
        const Scope& scope, const Lane& lane, MethodSpec spec);
    Result<Value> invoke_erased(const ExecutionContext& context,
        const std::shared_ptr<detail::BindingState>& method, std::vector<Value> arguments, const Scope* scope);
    Result<Value> invoke_instance_erased(const ExecutionContext& context,
        const std::shared_ptr<detail::BindingState>& method, const ObjectToken& target,
        std::vector<Value> arguments);
    Result<std::shared_ptr<detail::FieldBindingState>> bind_field_erased(
        const Scope& scope, const Lane& lane, FieldSpec spec);
    Result<Value> read_field_erased(const ExecutionContext& context,
        const std::shared_ptr<detail::FieldBindingState>& field, const ObjectToken* target);
    Result<void> write_field_erased(const ExecutionContext& context,
        const std::shared_ptr<detail::FieldBindingState>& field, const ObjectToken* target,
        Value value, WritePolicy policy);
    Result<std::shared_ptr<detail::TaskState>> submit_erased(
        const std::shared_ptr<detail::BindingState>& method,
        std::vector<Value> arguments, SubmitOptions options, const Scope* scope);
    std::shared_ptr<detail::RuntimeState> state_;
};

} // namespace monobridge
