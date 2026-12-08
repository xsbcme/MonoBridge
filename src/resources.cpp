#include <monobridge/application.hpp>

#include <algorithm>
#include <exception>

namespace monobridge {
namespace detail {
struct CleanupEntry {
    std::string name;
    CleanupAction action;
};
struct ResourceState {
    mutable std::mutex mutex;
    ScopeView operations;
    bool closing = false;
    bool running = false;
    std::vector<std::shared_ptr<CleanupEntry>> actions;
    std::optional<Error> last_error;
};
struct LedgerState {
    mutable std::mutex mutex;
    std::vector<std::shared_ptr<ResourceState>> owners;
    std::size_t cursor = 0;
};
}
using detail::ResourceState;

ResourceScope::ResourceScope(std::shared_ptr<ResourceState> state) : state_(std::move(state)) {}
ResourceScope::~ResourceScope() { close(); }
ResourceScope::ResourceScope(ResourceScope&&) noexcept = default;
ResourceScope& ResourceScope::operator=(ResourceScope&& other) noexcept {
    if (this != &other) {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}
Result<void> ResourceScope::defer(std::string name, CleanupAction action) {
    if (!state_ || !action || name.empty())
        return Error{ErrorCode::InvalidArgument, Stage::Close, "cleanup requires an owner, name and action"};
    auto entry = std::make_shared<detail::CleanupEntry>(detail::CleanupEntry{std::move(name), std::move(action)});
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->closing) return Error{ErrorCode::ScopeClosed, Stage::Close, "resource owner is closing"};
    state_->actions.push_back(std::move(entry));
    return {};
}
void ResourceScope::close() noexcept {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->closing = true;
}
ResourceSnapshot ResourceScope::snapshot() const {
    if (!state_) return {true, false, 0, {}};
    std::lock_guard<std::mutex> lock(state_->mutex);
    return {state_->closing, state_->running, state_->actions.size(), state_->last_error};
}
ResourceLedger::ResourceLedger(Runtime& runtime, Lane lane)
    : runtime_(runtime), lane_(std::move(lane)), state_(std::make_shared<detail::LedgerState>()) {}
ResourceLedger::~ResourceLedger() = default;
ResourceScope ResourceLedger::create(ScopeView operations) {
    auto owner = std::make_shared<ResourceState>();
    owner->operations = std::move(operations);
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->owners.push_back(owner);
    return ResourceScope(std::move(owner));
}
Result<void> ResourceLedger::check_context(const ExecutionContext& context) const {
    return runtime_.check_context(context, lane_);
}
std::size_t ResourceLedger::pending_owners() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return static_cast<std::size_t>(std::count_if(state_->owners.begin(), state_->owners.end(), [](const auto& owner) {
        std::lock_guard<std::mutex> owner_lock(owner->mutex);
        return !owner->closing || owner->running || !owner->actions.empty();
    }));
}
Result<CleanupProgress> ResourceLedger::drain(const ExecutionContext& context, std::size_t max_actions) {
    auto valid = check_context(context);
    if (!valid) return std::move(valid).error();
    std::vector<std::shared_ptr<ResourceState>> owners;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        owners = state_->owners;
        if (!owners.empty()) {
            const auto offset = state_->cursor % owners.size();
            std::rotate(owners.begin(), owners.begin() + offset, owners.end());
            state_->cursor = (offset + 1) % owners.size();
        }
    }
    CleanupProgress progress;
    std::size_t attempted = 0;
    for (const auto& owner : owners) {
        const auto operations = owner->operations.snapshot();
        if (operations.active_operations != 0 || operations.pending != 0 || !operations.closed) continue;
        while (attempted < max_actions) {
            std::shared_ptr<detail::CleanupEntry> action;
            {
                std::lock_guard<std::mutex> lock(owner->mutex);
                if (!owner->closing || owner->running || owner->actions.empty()) break;
                action = owner->actions.back();
                owner->running = true;
            }
            struct RunningGuard {
                ResourceState& owner;
                ~RunningGuard() {
                    std::lock_guard<std::mutex> lock(owner.mutex);
                    owner.running = false;
                }
            } running{*owner};
            Result<void> result;
            try {
                result = action->action(context);
            } catch (const std::exception& exception) {
                result = Error{ErrorCode::BackendFailure, Stage::Close, exception.what()};
            } catch (...) {
                result = Error{ErrorCode::BackendFailure, Stage::Close, "cleanup threw a C++ exception"};
            }
            ++attempted;
            std::lock_guard<std::mutex> lock(owner->mutex);
            owner->running = false;
            if (!result) {
                auto error = std::move(result).error();
                error.target = action->name;
                owner->last_error = std::move(error);
                ++progress.failed_actions;
                break;
            }
            owner->actions.pop_back();
            owner->last_error.reset();
            ++progress.completed_actions;
        }
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto& registered = state_->owners;
        registered.erase(std::remove_if(registered.begin(), registered.end(), [](const auto& owner) {
            std::lock_guard<std::mutex> owner_lock(owner->mutex);
            return owner->closing && !owner->running && owner->actions.empty();
        }), registered.end());
        progress.pending_owners = registered.size();
    }
    return progress;
}
} // namespace monobridge
