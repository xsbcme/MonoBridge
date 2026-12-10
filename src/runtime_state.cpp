#include "detail/runtime_state.hpp"

#include <algorithm>
#include <exception>

namespace monobridge {
namespace detail {
bool closed(const std::shared_ptr<ScopeState>& scope) noexcept {
    for (auto current = scope; current; current = current->parent) {
        if (current->closed) return true;
    }
    return false;
}
bool descendant(const std::shared_ptr<ScopeState>& scope,
                const std::shared_ptr<ScopeState>& parent) noexcept {
    for (auto current = scope; current; current = current->parent) {
        if (current == parent) return true;
    }
    return false;
}
namespace {
// Caller must hold state.diagnostic_mutex. Splitting the unlocked core lets failure()
// allocate the operation id and record the event under one critical section.
void record_unlocked(RuntimeState& state, Stage stage, std::uint64_t operation,
                     std::uint64_t scope, std::optional<ErrorCode> error,
                     std::string_view message, const BindingState* binding) noexcept {
    try {
        const auto sequence = state.next_event++;
        if (state.options.diagnostic_capacity == 0) {
            ++state.lost;
            return;
        }
        if (state.events.size() == state.options.diagnostic_capacity) {
            state.events.pop_front();
            ++state.lost;
        }
        state.events.push_back({sequence, operation, scope, stage, error, std::string(message),
            binding ? method_target(binding->spec) : std::string{},
            binding ? binding->lane->name : std::string{}});
    } catch (...) {
        ++state.lost;
    }
}
}
void record(RuntimeState& state, Stage stage, std::uint64_t operation,
            std::uint64_t scope, std::optional<ErrorCode> error,
            std::string_view message, const BindingState* binding) noexcept {
    std::lock_guard<std::mutex> lock(state.diagnostic_mutex);
    record_unlocked(state, stage, operation, scope, error, message, binding);
}
Error failure(RuntimeState& state, ErrorCode code, Stage stage, std::string message,
              std::uint64_t operation, std::uint64_t scope, const BindingState* binding) {
    std::lock_guard<std::mutex> lock(state.diagnostic_mutex);
    if (operation == 0) operation = state.next_operation++;
    record_unlocked(state, stage, operation, scope, code, message, binding);
    return {code, stage, std::move(message), operation,
            binding ? method_target(binding->spec) : std::string{},
            binding ? binding->lane->name : std::string{}};
}
std::uint64_t next_operation_id(RuntimeState& state) {
    std::lock_guard<std::mutex> lock(state.diagnostic_mutex);
    return state.next_operation++;
}
void add_active(RuntimeState& state, const std::shared_ptr<ScopeState>& scope,
                const std::shared_ptr<ScopeState>& dependency,
                const std::shared_ptr<LaneState>& lane) noexcept {
    ++state.active;
    ++lane->active;
    for (auto current = scope; current; current = current->parent) ++current->active;
    for (auto current = dependency; current; current = current->parent)
        if (!descendant(scope, current)) ++current->active;
}
void finalize(const std::shared_ptr<RuntimeState>& state) noexcept {
    // Advance Stopping -> Releasing once all admitted operations and execution
    // contexts have exited. The transition and the activity check share one lock
    // boundary so no operation can slip in after we observe quiescence.
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->phase != RuntimePhase::Stopping || state->active != 0 ||
            state->entries != 0 || state->finalizing || state->disconnecting) return;
        state->phase = RuntimePhase::Releasing;
        state->finalizing = true;
        record(*state, Stage::Releasing, 0, 0, {}, "draining handles and releasing backend");
    }
    bool cleanup_pending = false;
    Error cleanup_error;
    std::vector<std::shared_ptr<ShutdownParticipant>> participants;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        participants.swap(state->shutdown_participants);
    }
    ShutdownContext context(state);
    for (auto it = participants.begin(); it != participants.end();) {
        const auto& participant = *it;
        Result<bool> result = Error{ErrorCode::BackendFailure, Stage::Releasing,
                                    "shutdown participant failed"};
        try {
            result = participant->shutdown(context);
        } catch (const std::exception& exception) {
            result = Error{ErrorCode::BackendFailure, Stage::Releasing, exception.what()};
        } catch (...) {
            result = Error{ErrorCode::BackendFailure, Stage::Releasing,
                           "shutdown participant threw a C++ exception"};
        }
        if (result && result.value()) {
            it = participants.erase(it);
        } else {
            cleanup_pending = true;
            if (!result && cleanup_error.message.empty()) cleanup_error = result.error();
            ++it;
        }
    }
    if (cleanup_pending) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->shutdown_participants.swap(participants);
        state->phase = RuntimePhase::CleanupFailed;
        state->finalizing = false;
        const auto code = cleanup_error.message.empty()
            ? ErrorCode::BackendFailure : cleanup_error.code;
        const auto message = cleanup_error.message.empty()
            ? "shutdown participants are still draining" : cleanup_error.message;
        record(*state, Stage::Releasing, 0, 0, code, message);
        return;
    }

    // Releasing remains active until backend disconnect returns. MonoBackend synchronously
    // dispatches handle cleanup and disconnect onto its configured executor, so the stop
    // ticket cannot complete while executor work is still pending. The host keeps the Mono
    // domain and module alive until the ticket reports completion.
    try {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->disconnecting = true;
        }
        state->backend->disconnect();
    } catch (const std::exception& exception) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->disconnecting = false;
        state->finalizing = false;
        state->phase = RuntimePhase::CleanupFailed;
        record(*state, Stage::Releasing, 0, 0, ErrorCode::BackendFailure, exception.what());
        return;
    } catch (...) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->disconnecting = false;
        state->finalizing = false;
        state->phase = RuntimePhase::CleanupFailed;
        record(*state, Stage::Releasing, 0, 0, ErrorCode::BackendFailure,
               "backend disconnect threw a C++ exception during release");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->finalizing = false;
        state->phase = RuntimePhase::Stopped;
        record(*state, Stage::Stop, 0, 0, {}, "backend released");
    }
}
Operation::~Operation() {
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        --owner->active;
        --lane->active;
        for (auto current = scope; current; current = current->parent) --current->active;
        for (auto current = dependency; current; current = current->parent)
            if (!descendant(scope, current)) --current->active;
    }
    finalize(owner);
}
ObjectOperation::~ObjectOperation() {
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        --owner->active;
    }
    finalize(owner);
}
EntryState::~EntryState() {
    if (!owner) return;
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        lane->entered = false;
        --owner->entries;
    }
    finalize(owner);
}
RuntimeSnapshot snapshot(const std::shared_ptr<RuntimeState>& state) {
    if (!state) return {};
    // Lock order: runtime mutex first, diagnostics second. Writers that hold only the
    // diagnostic lock never take the runtime mutex, so this cannot deadlock.
    std::lock_guard<std::mutex> lock(state->mutex);
    std::lock_guard<std::mutex> diagnostics(state->diagnostic_mutex);
    return {state->id, state->phase, state->pending, state->active, state->entries,
            state->lost, {state->events.begin(), state->events.end()}};
}
} // namespace detail
} // namespace monobridge
