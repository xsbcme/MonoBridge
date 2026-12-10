#include "detail/runtime_state.hpp"

namespace monobridge {
using namespace detail;

Scope::Scope(std::weak_ptr<RuntimeState> owner, std::shared_ptr<ScopeState> state)
    : owner_(std::move(owner)), state_(std::move(state)) {}
Scope::~Scope() { close(); }
Scope::Scope(Scope&& other) noexcept = default;
Scope& Scope::operator=(Scope&& other) noexcept {
    if (this != &other) {
        close();
        owner_ = std::move(other.owner_);
        state_ = std::move(other.state_);
    }
    return *this;
}
ScopeSnapshot Scope::snapshot() const noexcept {
    auto owner = owner_.lock();
    if (!owner || !state_) return {};
    std::lock_guard<std::mutex> lock(owner->mutex);
    return {state_->id, closed(state_), state_->active, state_->pending};
}
ScopeSnapshot Scope::close() noexcept {
    auto owner = owner_.lock();
    if (!owner || !state_) return {};
    std::lock_guard<std::mutex> lock(owner->mutex);
    if (!state_->closed) {
        state_->closed = true;
        cancel_scope(*owner, state_);
        record(*owner, Stage::Close, 0, state_->id, {}, {});
    }
    return {state_->id, true, state_->active};
}
ScopeView Scope::view() const noexcept {
    ScopeView observer;
    observer.owner_ = owner_;
    observer.state_ = state_;
    return observer;
}
ScopeSnapshot ScopeView::snapshot() const noexcept {
    auto owner = owner_.lock();
    if (!owner || !state_) return {};
    std::lock_guard<std::mutex> lock(owner->mutex);
    return {state_->id, closed(state_), state_->active, state_->pending};
}
LaneSnapshot Lane::snapshot() const noexcept {
    if (!state_) return {};
    auto owner = state_->owner.lock();
    if (!owner) return {};
    std::lock_guard<std::mutex> lock(owner->mutex);
    return {state_->closed || owner->phase != RuntimePhase::Running,
            state_->active, state_->entered ? std::size_t{1} : std::size_t{0},
            state_->queue.size()};
}
ExecutionContext::ExecutionContext() = default;
ExecutionContext::~ExecutionContext() = default;
ExecutionContext::ExecutionContext(ExecutionContext&& other) noexcept = default;
ExecutionContext& ExecutionContext::operator=(ExecutionContext&& other) noexcept = default;
RuntimeSnapshot ShutdownTicket::snapshot() const { return detail::snapshot(state_); }
void ShutdownTicket::retry() const noexcept {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != RuntimePhase::CleanupFailed) return;
        state_->phase = RuntimePhase::Stopping;
    }
    detail::finalize(state_);
}
bool ShutdownTicket::completed() const noexcept {
    if (!state_) return true;
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->phase == RuntimePhase::Stopped;
}
} // namespace monobridge
