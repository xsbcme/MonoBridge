// Strict unit tests for the managed-object lifecycle contract (design doc sections
// 4, 5 and 8.1). These exercise the Runtime-level state machine, the operation lease,
// runtime/domain ownership, the active handle registry, and the exactly-once release
// protocol, using a self-contained fake backend with no Mono dependency.
//
// Focus areas, mapped to the design doc acceptance table (section 11.1):
//   - stop state machine (Releasing observable, repeated stop, ticket completion)
//   - external references (copy/move, last-copy destructor, stopped access)
//   - runtime ownership (cross-runtime retain, null vs non-null after stop)
//   - operation exceptions (backend throw, handle allocation failure, counts to zero)
//   - exactly-once release (disconnect drains handles; late destructor skips second free)

#include <monobridge/runtime.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace monobridge;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template <class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result); CHECK(result.error().code == expected);
}

namespace {

// A fake object token whose "handle" is an integer in a shared registry. It models the
// Mono GCHandle lifecycle without Mono: the backend owns a live-handle set, and stop
// (disconnect) drains it exactly once. This is the Runtime-facing half of the contract;
// the Mono-specific GCHandle calls live in the real Mono backend.
struct RegistryToken final : ObjectToken {
    std::shared_ptr<const int> identity;
    std::shared_ptr<std::set<std::uint64_t>> live;
    std::shared_ptr<std::mutex> mutex;
    std::uint64_t handle = 0;
    bool weak = false;
    bool is_null() const override { return handle == 0; }
    ~RegistryToken() override {
        if (!handle || !live || !mutex) return;
        // Exactly-once release: erase-and-free under the registry lock. If stop already
        // drained the set, erase returns 0 and we skip the (already done) free.
        std::lock_guard<std::mutex> lock(*mutex);
        live->erase(handle);
    }
};

struct State {
    std::shared_ptr<const int> identity = std::make_shared<const int>(0);
    std::shared_ptr<std::set<std::uint64_t>> live = std::make_shared<std::set<std::uint64_t>>();
    std::shared_ptr<std::mutex> mutex = std::make_shared<std::mutex>();
    std::atomic<std::uint64_t> next{1};
    std::atomic<int> connections{0};
    std::atomic<int> disconnections{0};
    std::atomic<int> make_weak_calls{0};
    std::atomic<int> promote_calls{0};
    bool fail_connect = false;
    bool fail_handle = false;
    bool fail_disconnect = false;
    bool throw_on_retain = false;
    bool throw_on_make_weak = false;
    bool throw_on_promote = false;
    std::function<void()> on_retain;
    std::function<void()> on_disconnect;
};

MethodName name() { return {{"Fixture", "Tests", "Bridge"}, "Make"}; }

class RegistryBackend final : public Backend {
public:
    explicit RegistryBackend(std::shared_ptr<State> state) : state_(std::move(state)) {}
    Result<void> connect() override {
        ++state_->connections;
        if (state_->fail_connect) return Error{ErrorCode::BackendUnavailable, Stage::Connect, "unavailable"};
        return {};
    }
    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec&) override {
        // This fake only exercises object lifecycle; it never binds a method.
        return Error{ErrorCode::UnsupportedValueType, Stage::Bind, "no methods"};
    }
    Result<Value> invoke(const MethodToken&, const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no methods"};
    }
    Result<Value> invoke_instance(const MethodToken&, const ObjectToken&,
                                  const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no methods"};
    }
    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Bind, "no fields"};
    }
    Result<Value> read_field(const FieldToken&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no fields"};
    }
    Result<Value> read_field_instance(const FieldToken&, const ObjectToken&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no fields"};
    }
    Result<void> write_field(const FieldToken&, const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no fields"};
    }
    Result<void> write_field_instance(const FieldToken&, const ObjectToken&, const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "no fields"};
    }
    Result<ObjectRef> retain_object(const Value& value) override {
        if (state_->on_retain) state_->on_retain();
        if (state_->throw_on_retain) throw std::runtime_error("retain exploded");
        if (state_->fail_handle)
            return Error{ErrorCode::BackendFailure, Stage::Object, "handle allocation failed"};
        const auto* object = std::get_if<ObjectRef>(&value);
        if (!object) return Error{ErrorCode::SignatureMismatch, Stage::Object, "not an object"};
        if (!object->token()) return ObjectRef{};
        const auto* token = dynamic_cast<const RegistryToken*>(object->token().get());
        if (!token || token->identity != state_->identity)
            return Error{ErrorCode::WrongRuntime, Stage::Object, "foreign object reference"};
        return ObjectRef(object->token());
    }
    Result<WeakRef> make_weak(const ObjectRef& object) override {
        ++state_->make_weak_calls;
        if (state_->throw_on_make_weak) throw std::runtime_error("make_weak exploded");
        if (object.is_null()) return WeakRef{};
        const auto* token = dynamic_cast<const RegistryToken*>(object.token().get());
        if (!token || token->identity != state_->identity)
            return Error{ErrorCode::WrongRuntime, Stage::Object, "foreign object reference"};
        auto weak = std::make_shared<RegistryToken>();
        weak->identity = state_->identity;
        weak->live = state_->live;
        weak->mutex = state_->mutex;
        weak->handle = state_->next++;
        weak->weak = true;
        { std::lock_guard<std::mutex> lock(*state_->mutex); state_->live->insert(weak->handle); }
        return WeakRef(std::move(weak));
    }
    Result<ObjectRef> promote_weak(const WeakRef& weak) override {
        ++state_->promote_calls;
        if (state_->throw_on_promote) throw std::runtime_error("promote exploded");
        if (!weak.token()) return ObjectRef{};
        const auto* token = dynamic_cast<const RegistryToken*>(weak.token().get());
        if (!token || token->identity != state_->identity)
            return Error{ErrorCode::WrongRuntime, Stage::Object, "foreign weak reference"};
        auto strong = std::make_shared<RegistryToken>();
        strong->identity = state_->identity;
        strong->live = state_->live;
        strong->mutex = state_->mutex;
        strong->handle = state_->next++;
        { std::lock_guard<std::mutex> lock(*state_->mutex); state_->live->insert(strong->handle); }
        return ObjectRef(std::move(strong));
    }
    void disconnect() override {
        ++state_->disconnections;
        // Observe Releasing before taking the registry lock. The runtime has already
        // left Stopping but has not yet published Stopped at this point.
        if (state_->on_disconnect) state_->on_disconnect();
        if (state_->fail_disconnect)
            throw std::runtime_error("disconnect exploded");
        // Actively invalidate every live handle so the stop ticket proves an empty table.
        std::lock_guard<std::mutex> lock(*state_->mutex);
        state_->live->clear();
    }
private:
    std::shared_ptr<State> state_;
};

std::unique_ptr<Backend> backend(std::shared_ptr<State> state = std::make_shared<State>()) {
    return std::make_unique<RegistryBackend>(std::move(state));
}

// A strong reference manufactured directly against a backend's registry, bypassing the
// method/invoke path so the test can plant a foreign-identity reference.
ObjectRef make_ref(const std::shared_ptr<State>& state, std::uint64_t handle) {
    auto token = std::make_shared<RegistryToken>();
    token->identity = state->identity;
    token->live = state->live;
    token->mutex = state->mutex;
    token->handle = handle;
    { std::lock_guard<std::mutex> lock(*state->mutex); state->live->insert(handle); }
    return ObjectRef(std::move(token));
}

struct Fixture {
    std::shared_ptr<State> state = std::make_shared<State>();
    Runtime runtime;
    Scope scope;
    Lane lane;
    Fixture() : runtime(take(Runtime::connect(backend(state)))),
        scope(take(runtime.create_scope())), lane(take(runtime.create_lane("lifecycle"))) {}
    ObjectRef ref(std::uint64_t handle = 0) {
        if (handle == 0) handle = state->next++;
        return make_ref(state, handle);
    }
};

// --- 1. Stop state machine: Releasing is observable and the ticket only completes at
//        Stopped; a CleanupFailed backend keeps the ticket incomplete. ---

void stop_transitions_through_releasing() {
    Fixture f;
    auto object = f.ref();
    RuntimePhase phase_during_disconnect = RuntimePhase::Running;
    f.state->on_disconnect = [&] { phase_during_disconnect = f.runtime.snapshot().phase; };
    auto ticket = f.runtime.stop();
    CHECK(phase_during_disconnect == RuntimePhase::Releasing);
    CHECK(ticket.completed());
    CHECK(f.state->disconnections == 1);
    {
        // Drop the registry lock before resetting ObjectRef: the token destructor takes
        // the same mutex, and std::mutex is not recursive.
        std::lock_guard<std::mutex> lock(*f.state->mutex);
        CHECK(f.state->live->empty());
    }
    object = ObjectRef{};
    CHECK(f.runtime.snapshot().phase == RuntimePhase::Stopped);
}

void repeated_stop_returns_same_ticket_state() {
    Fixture f;
    auto first = f.runtime.stop();
    CHECK(first.completed());
    const auto disconnections = f.state->disconnections.load();
    auto second = f.runtime.stop();
    CHECK(second.completed());
    CHECK(f.state->disconnections == disconnections);   // disconnect runs exactly once
    CHECK(f.runtime.snapshot().phase == RuntimePhase::Stopped);
}

void cleanup_failure_keeps_ticket_incomplete_and_retries() {
    Fixture f;
    auto object = f.ref();
    f.state->fail_disconnect = true;
    int observed = 0;
    RuntimePhase first_phase = RuntimePhase::Running;
    RuntimePhase retry_phase = RuntimePhase::Running;
    f.state->on_disconnect = [&] {
        ++observed;
        const auto phase = f.runtime.snapshot().phase;
        if (observed == 1) first_phase = phase; else retry_phase = phase;
    };

    auto failed = f.runtime.stop();
    CHECK(!failed.completed());
    CHECK(f.runtime.snapshot().phase == RuntimePhase::CleanupFailed);
    CHECK(first_phase == RuntimePhase::Releasing);
    CHECK(observed == 1);
    CHECK(f.state->disconnections == 1);

    f.state->fail_disconnect = false;
    auto retried = f.runtime.stop();
    CHECK(retried.completed());
    CHECK(f.runtime.snapshot().phase == RuntimePhase::Stopped);
    CHECK(retry_phase == RuntimePhase::Releasing);
    CHECK(observed == 2);
    CHECK(f.state->disconnections == 2);
    object = ObjectRef{};
    { std::lock_guard<std::mutex> lock(*f.state->mutex); CHECK(f.state->live->empty()); }
}

// --- 2. Null-reference validation order: a stopped runtime rejects a null retain with
//        NotRunning, not an empty reference (design doc 8.1). ---

void stopped_runtime_rejects_null_retain() {
    Fixture f;
    auto ticket = f.runtime.stop();
    CHECK(ticket.completed());
    code(f.runtime.retain_object(ObjectRef{}), ErrorCode::NotRunning);
    code(f.runtime.make_weak(ObjectRef{}), ErrorCode::NotRunning);
    code(f.runtime.promote_weak(WeakRef{}), ErrorCode::NotRunning);
}

void running_null_retain_is_valid() {
    Fixture f;
    // While running, a null retain is a valid no-op returning an empty reference.
    auto retained = take(f.runtime.retain_object(ObjectRef{}));
    CHECK(retained.is_null());
}

// --- 3. Runtime ownership: a reference from another runtime is rejected at the boundary. ---

void foreign_runtime_retain_is_rejected() {
    Fixture a;
    Fixture b;
    auto object = a.ref();
    code(b.runtime.retain_object(object), ErrorCode::WrongRuntime);
    code(b.runtime.make_weak(object), ErrorCode::WrongRuntime);
    // b's own null reference is still fine (not foreign).
    CHECK(take(b.runtime.retain_object(ObjectRef{})).is_null());
}

// --- 4. Object operations participate in the active-operation count: a stop issued
//        while retain is in flight blocks until the operation returns. ---

void stop_waits_for_inflight_retain() {
    Fixture f;
    auto object = f.ref();
    std::optional<ShutdownTicket> ticket;
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    f.state->on_retain = [&] { entered.set_value(); released.wait(); };
    auto worker = std::async(std::launch::async, [&] {
        return f.runtime.retain_object(object);
    });
    const bool did_enter = entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    ticket = f.runtime.stop();
    const bool waiting = !ticket->completed();
    CHECK(did_enter && waiting);
    CHECK(f.runtime.snapshot().active_operations == 1);
    release.set_value();
    CHECK(worker.get());                    // retain succeeded
    CHECK(ticket->completed());
    CHECK(f.state->disconnections == 1);
}

// --- 5. Exactly-once release: a token destroyed after stop does not double-free, and a
//        backend that throws during retain still returns activity counts to zero. ---

void late_destructor_after_stop_does_not_double_free() {
    Fixture f;
    auto object = f.ref();
    auto weak = take(f.runtime.make_weak(object));
    auto ticket = f.runtime.stop();
    CHECK(ticket.completed());
    // stop already drained the registry; destroying the references now only drops the
    // local control blocks and must not touch a freed handle again.
    object = ObjectRef{};
    weak = WeakRef{};
    std::lock_guard<std::mutex> lock(*f.state->mutex);
    CHECK(f.state->live->empty());
}

void retain_exception_returns_counts_to_zero() {
    Fixture f;
    auto object = f.ref();
    f.state->throw_on_retain = true;
    code(f.runtime.retain_object(object), ErrorCode::BackendFailure);
    CHECK(f.runtime.snapshot().active_operations == 0);
    // The runtime is still usable after the backend exception.
    f.state->throw_on_retain = false;
    CHECK(take(f.runtime.retain_object(object)));
}

void handle_allocation_failure_is_typed() {
    Fixture f;
    auto object = f.ref();
    f.state->fail_handle = true;
    code(f.runtime.retain_object(object), ErrorCode::BackendFailure);
    CHECK(f.runtime.snapshot().active_operations == 0);
    f.state->fail_handle = false;
    CHECK(take(f.runtime.retain_object(object)));
}

void weak_operation_exceptions_are_typed() {
    Fixture f;
    auto object = f.ref();
    f.state->throw_on_make_weak = true;
    code(f.runtime.make_weak(object), ErrorCode::BackendFailure);
    CHECK(f.runtime.snapshot().active_operations == 0);

    f.state->throw_on_make_weak = false;
    auto weak = take(f.runtime.make_weak(object));
    f.state->throw_on_promote = true;
    code(f.runtime.promote_weak(weak), ErrorCode::BackendFailure);
    CHECK(f.runtime.snapshot().active_operations == 0);

    f.state->throw_on_promote = false;
    CHECK(take(f.runtime.promote_weak(weak)));
}

void concurrent_object_exceptions_are_diagnosed() {
    Fixture f;
    auto object = f.ref();
    constexpr int workers = 8;
    std::atomic<int> arrived{0};
    std::promise<void> release;
    auto gate = release.get_future().share();
    f.state->on_retain = [&] {
        if (++arrived == workers) release.set_value();
        gate.wait();
    };
    f.state->throw_on_retain = true;

    std::atomic<int> typed{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (int index = 0; index < workers; ++index) {
        threads.emplace_back([&] {
            auto result = f.runtime.retain_object(object);
            if (!result && result.error().code == ErrorCode::BackendFailure) ++typed;
        });
    }
    for (auto& thread : threads) thread.join();

    CHECK(typed == workers);
    CHECK(f.runtime.snapshot().active_operations == 0);
    const auto snapshot = f.runtime.snapshot();
    std::size_t object_failures = 0;
    for (const auto& event : snapshot.events)
        if (event.stage == Stage::Object && event.error &&
            *event.error == ErrorCode::BackendFailure)
            ++object_failures;
    CHECK(object_failures >= static_cast<std::size_t>(workers));
}

// --- 6. Copy/move semantics: copying an ObjectRef shares the control block and does not
//        allocate a second handle; the last copy releases exactly once. ---

void copy_shares_control_block() {
    Fixture f;
    auto object = f.ref();
    const auto live_before = [&] { std::lock_guard<std::mutex> lock(*f.state->mutex); return f.state->live->size(); };
    CHECK(live_before() == 1);
    auto copy = object;
    CHECK(live_before() == 1);              // no new handle on copy
    CHECK(!copy.is_null());
    copy = ObjectRef{};
    CHECK(live_before() == 1);              // one copy still alive
    object = ObjectRef{};
    CHECK(live_before() == 0);              // last copy released
}

// --- 7. Error-code name mapping for the newly added codes. ---

void error_code_names() {
    CHECK(std::string(error_code_name(ErrorCode::ObjectExpired)) == "ObjectExpired");
    CHECK(std::string(error_code_name(ErrorCode::CapabilityUnavailable)) == "CapabilityUnavailable");
    CHECK(std::string(stage_name(Stage::Releasing)) == "releasing");
}

} // namespace

int main() {
    const std::pair<const char*, void(*)()> tests[] = {
        {"stop_transitions_through_releasing", stop_transitions_through_releasing},
        {"repeated_stop_returns_same_ticket_state", repeated_stop_returns_same_ticket_state},
        {"cleanup_failure_keeps_ticket_incomplete_and_retries", cleanup_failure_keeps_ticket_incomplete_and_retries},
        {"stopped_runtime_rejects_null_retain", stopped_runtime_rejects_null_retain},
        {"running_null_retain_is_valid", running_null_retain_is_valid},
        {"foreign_runtime_retain_is_rejected", foreign_runtime_retain_is_rejected},
        {"stop_waits_for_inflight_retain", stop_waits_for_inflight_retain},
        {"late_destructor_after_stop_does_not_double_free", late_destructor_after_stop_does_not_double_free},
        {"retain_exception_returns_counts_to_zero", retain_exception_returns_counts_to_zero},
        {"handle_allocation_failure_is_typed", handle_allocation_failure_is_typed},
        {"weak_operation_exceptions_are_typed", weak_operation_exceptions_are_typed},
        {"concurrent_object_exceptions_are_diagnosed", concurrent_object_exceptions_are_diagnosed},
        {"copy_shares_control_block", copy_shares_control_block},
        {"error_code_names", error_code_names},
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& exception) {
            ++failures; std::cerr << "FAIL " << test.first << " - " << exception.what() << '\n';
        }
    }
    std::cout << "object_lifecycle=" << std::size(tests) << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
