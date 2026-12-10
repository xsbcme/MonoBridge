#include "detail/runtime_state.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

namespace monobridge {
using namespace detail;

namespace {
// Object operations are admitted under an activity lease. A backend exception must be
// converted into a Result before the lease is destroyed, otherwise the operation exits
// by C++ unwinding and the caller never receives a typed error.
template <class T, class Call>
Result<T> guarded_object_call(RuntimeState& state, Call&& call) {
    try {
        return std::forward<Call>(call)();
    } catch (const std::exception& exception) {
        return failure(state, ErrorCode::BackendFailure, Stage::Object, exception.what());
    } catch (...) {
        return failure(state, ErrorCode::BackendFailure, Stage::Object,
                       "backend object operation threw a C++ exception");
    }
}
}

Runtime::Runtime(std::shared_ptr<RuntimeState> state) : state_(std::move(state)) {}
Runtime::~Runtime() { stop(); }
Runtime::Runtime(Runtime&& other) noexcept = default;
Runtime& Runtime::operator=(Runtime&& other) noexcept {
    if (this != &other) {
        stop();
        state_ = std::move(other.state_);
    }
    return *this;
}
Result<Runtime> Runtime::connect(std::unique_ptr<Backend> backend, Options options) {
    if (!backend || !options.clock || options.queue_capacity == 0) {
        return Error{ErrorCode::InvalidArgument, Stage::Connect, "backend, clock and positive queue capacity required"};
    }
    auto state = std::make_shared<RuntimeState>();
    static std::atomic<std::uint64_t> next_instance{1};
    state->id = next_instance.fetch_add(1, std::memory_order_relaxed);
    state->backend = std::move(backend);
    state->options = std::move(options);
    Result<void> result;
    try {
        result = state->backend->connect();
    } catch (const std::exception& exception) {
        result = Error{ErrorCode::BackendFailure, Stage::Connect, exception.what()};
    } catch (...) {
        result = Error{ErrorCode::BackendFailure, Stage::Connect, "backend connect threw a C++ exception"};
    }
    if (!result) {
        // connect failed; cleanup must not replace the original connect error.
        try { state->backend->disconnect(); } catch (...) {}
        auto error = std::move(result).error();
        error.stage = Stage::Connect;
        return error;
    }
    state->binding_generation = state->backend->binding_generation();
    record(*state, Stage::Connect, 0, 0, {}, "runtime connected");
    return Runtime(std::move(state));
}
Result<Scope> Runtime::create_scope(ScopeOptions options) {
    return create_scope_with(state_ ? state_->root : nullptr, options);
}
Result<Scope> Runtime::create_scope(const Scope& parent, ScopeOptions options) {
    if (!state_ || parent.owner_.lock() != state_ || !parent.state_) {
        return Error{ErrorCode::WrongRuntime, Stage::Bind, "parent scope belongs to another runtime"};
    }
    return create_scope_with(parent.state_, options);
}
Result<Scope> Runtime::create_scope_with(std::shared_ptr<ScopeState> parent, ScopeOptions options) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Bind, "runtime is empty"};
    auto scope = std::make_shared<ScopeState>();
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->phase != RuntimePhase::Running)
        return failure(*state_, ErrorCode::NotRunning, Stage::Bind, "runtime is stopping");
    if (!parent || closed(parent))
        return failure(*state_, ErrorCode::ScopeClosed, Stage::Bind, "parent scope is closed");
    scope->id = state_->next_scope++;
    scope->parent = std::move(parent);
    scope->capacity = options.queue_capacity;
    return Scope(state_, std::move(scope));
}
Result<Lane> Runtime::create_lane(std::string name, std::thread::id thread) {
    return create_lane(std::move(name), LaneOptions{}, thread);
}
Result<Lane> Runtime::create_lane(std::string name, LaneOptions options, std::thread::id thread) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Enter, "runtime is empty"};
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->phase != RuntimePhase::Running)
        return failure(*state_, ErrorCode::NotRunning, Stage::Enter, "runtime is stopping");
    if (name.empty() || thread == std::thread::id{})
        return failure(*state_, ErrorCode::InvalidArgument, Stage::Enter, "lane needs a name and nonempty thread identity");
    const auto capacity = options.queue_capacity == 0 ? state_->options.queue_capacity : options.queue_capacity;
    if (options.reserved_capacity > capacity ||
        options.reserved_capacity > state_->options.queue_capacity - state_->reserved_capacity)
        return failure(*state_, ErrorCode::InvalidArgument, Stage::Enter, "lane reservation exceeds available queue capacity");
    std::size_t unused_reservations = 0;
    for (const auto& existing : state_->lanes) {
        if (existing->normal_pending < existing->options.reserved_capacity)
            unused_reservations += existing->options.reserved_capacity - existing->normal_pending;
    }
    const auto free_capacity = state_->options.queue_capacity - state_->normal_pending - unused_reservations;
    if (options.reserved_capacity > free_capacity)
        return failure(*state_, ErrorCode::QueueFull, Stage::Enter, "pending work prevents this lane reservation");
    Lane lane;
    lane.state_ = std::make_shared<LaneState>();
    lane.state_->owner = state_;
    lane.state_->name = std::move(name);
    lane.state_->thread = thread;
    lane.state_->options = std::move(options);
    state_->lanes.push_back(lane.state_);
    state_->reserved_capacity += lane.state_->options.reserved_capacity;
    return lane;
}
Result<void> Runtime::close_lane(const Lane& lane) {
    auto state = state_;
    if (!state) return Error{ErrorCode::NotRunning, Stage::Close, "runtime is empty"};
    auto lane_state = lane.state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!lane_state || lane_state->owner.lock() != state)
        return failure(*state, ErrorCode::WrongRuntime, Stage::Close, "lane belongs to another runtime");
    if (lane_state->closed) return {};
    lane_state->closed = true;
    for (const auto& task : lane_state->queue)
        cancel_pending(*state, task, ErrorCode::LaneClosed, Stage::Close);
    lane_state->queue.clear();
    state->reserved_capacity -= lane_state->options.reserved_capacity;
    auto it = std::find(state->lanes.begin(), state->lanes.end(), lane_state);
    if (it != state->lanes.end()) state->lanes.erase(it);
    record(*state, Stage::Close, 0, 0, {}, "lane closed");
    return {};
}
Result<ExecutionContext> Runtime::enter(const Lane& lane, std::string_view phase) {
    auto state = state_;
    if (!state) return Error{ErrorCode::NotRunning, Stage::Enter, "runtime is empty"};
    auto lane_state = lane.state_;
    auto entry = std::make_unique<EntryState>();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!lane_state || lane_state->owner.lock() != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Enter, "lane belongs to another runtime");
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Enter, "runtime is stopping");
        if (lane_state->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Enter, "lane is closed");
        if (lane_state->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Enter, "current thread differs from lane owner");
        if (lane_state->options.phase != phase)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Enter, "host phase does not match the lane contract");
        if (lane_state->entered)
            return failure(*state, ErrorCode::ReentrantEntry, Stage::Enter, "lane already has an execution context");
        entry->owner = state;
        entry->lane = lane_state;
        lane_state->entered = true;
        ++state->entries;
    }
    ExecutionContext context;
    context.state_ = std::move(entry);
    Result<void> validation;
    try {
        if (lane_state->options.validate_entry)
            validation = lane_state->options.validate_entry();
    } catch (const std::exception& exception) {
        validation = Error{ErrorCode::BackendFailure, Stage::Enter, exception.what()};
    } catch (...) {
        validation = Error{ErrorCode::BackendFailure, Stage::Enter, "host entry validation threw a C++ exception"};
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!validation) {
            auto error = std::move(validation).error();
            error.stage = Stage::Enter;
            error.lane = lane_state->name;
            record(*state, Stage::Enter, 0, 0, error.code, error.message);
            return error;
        }
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Enter, "runtime stopped during host entry validation");
        if (lane_state->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Enter, "lane closed during host entry validation");
    }
    return context;
}
ShutdownTicket Runtime::stop() noexcept {
    ShutdownTicket ticket;
    ticket.state_ = state_;
    if (!state_) return ticket;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase == RuntimePhase::Running) {
            state_->phase = RuntimePhase::Stopping;
            state_->root->closed = true;
            for (const auto& lane : state_->lanes) {
                for (const auto& task : lane->queue)
                    cancel_pending(*state_, task, ErrorCode::NotRunning, Stage::Stop);
                lane->queue.clear();
            }
            record(*state_, Stage::Stop, 0, 0, {}, {});
        } else if (state_->phase == RuntimePhase::CleanupFailed) {
            // A failed release keeps the module/Domain ownership with the host. A later
            // stop() is an explicit retry and must travel through Releasing again.
            state_->phase = RuntimePhase::Stopping;
            record(*state_, Stage::Stop, 0, 0, {}, "retrying cleanup after CleanupFailed");
        }
    }
    finalize(state_);
    return ticket;
}
RuntimeSnapshot Runtime::snapshot() const { return detail::snapshot(state_); }
Result<RuntimeActivity> Runtime::acquire_activity(const ExecutionContext& context) {
    if (!context.state_ || !context.state_->owner)
        return Error{ErrorCode::WrongRuntime, Stage::Invoke, "execution context is empty"};
    auto state = context.state_->owner;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke,
                           "runtime is stopping");
        if (!context.state_->lane || context.state_->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke,
                           "execution context lane is closed");
        if (context.state_->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke,
                           "current thread differs from execution context lane");
        ++state->active;
    }
    return RuntimeActivity(std::move(state));
}
RuntimeActivity::~RuntimeActivity() {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        --state_->active;
    }
    detail::finalize(state_);
}
RuntimeActivity::RuntimeActivity(RuntimeActivity&& other) noexcept
    : state_(std::move(other.state_)) {}
RuntimeActivity& RuntimeActivity::operator=(RuntimeActivity&& other) noexcept {
    if (this != &other) {
        if (state_) {
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                --state_->active;
            }
            detail::finalize(state_);
        }
        state_ = std::move(other.state_);
    }
    return *this;
}
Result<void> Runtime::register_shutdown_participant(
    const std::shared_ptr<ShutdownParticipant>& participant) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Stop, "runtime is empty"};
    if (!participant) return Error{ErrorCode::InvalidArgument, Stage::Stop,
                                  "shutdown participant is empty"};
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->phase != RuntimePhase::Running)
        return failure(*state_, ErrorCode::NotRunning, Stage::Stop,
                       "runtime is stopping");
    state_->shutdown_participants.push_back(participant);
    return {};
}
Result<ObjectRef> Runtime::retain_object(const ObjectRef& object) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Object, "runtime is empty"};
    // Validation order (contract, see design doc section 8.1): the running-state check
    // precedes the null fast path, so a stopped runtime rejects a null retain with
    // NotRunning instead of returning an empty reference.
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != RuntimePhase::Running)
            return failure(*state_, ErrorCode::NotRunning, Stage::Object, "runtime is stopping");
        ++state_->active;
    }
    ObjectOperation lease{state_};
    return guarded_object_call<ObjectRef>(*state_, [&] {
        return state_->backend->retain_object(Value(object));
    });
}
Result<WeakRef> Runtime::make_weak(const ObjectRef& object) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Object, "runtime is empty"};
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != RuntimePhase::Running)
            return failure(*state_, ErrorCode::NotRunning, Stage::Object, "runtime is stopping");
        ++state_->active;
    }
    ObjectOperation lease{state_};
    return guarded_object_call<WeakRef>(*state_, [&] {
        return state_->backend->make_weak(object);
    });
}
Result<ObjectRef> Runtime::promote_weak(const WeakRef& weak) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Object, "runtime is empty"};
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != RuntimePhase::Running)
            return failure(*state_, ErrorCode::NotRunning, Stage::Object, "runtime is stopping");
        ++state_->active;
    }
    ObjectOperation lease{state_};
    return guarded_object_call<ObjectRef>(*state_, [&] {
        return state_->backend->promote_weak(weak);
    });
}
Result<void> Runtime::check_context(const ExecutionContext& context, const Lane& lane) const {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Enter, "runtime is empty"};
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!context.state_ || context.state_->owner != state_ || !lane.state_ ||
        lane.state_->owner.lock() != state_)
        return Error{ErrorCode::WrongRuntime, Stage::Enter, "context or lane belongs to another runtime"};
    if (context.state_->lane != lane.state_)
        return Error{ErrorCode::InvalidArgument, Stage::Enter, "context belongs to another lane"};
    if (lane.state_->closed)
        return Error{ErrorCode::LaneClosed, Stage::Enter, "lane is closed"};
    if (lane.state_->thread != std::this_thread::get_id())
        return Error{ErrorCode::WrongThread, Stage::Enter, "current thread differs from lane owner"};
    if (state_->phase != RuntimePhase::Running)
        return Error{ErrorCode::NotRunning, Stage::Enter, "runtime is stopping"};
    return {};
}

} // namespace monobridge
