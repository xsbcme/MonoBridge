#include <monobridge/hooks.hpp>
#include "detail/runtime_state.hpp"

#include <algorithm>
#include <exception>
#include <optional>
#include <utility>

namespace monobridge::detail {
struct HookSessionState final : ShutdownParticipant,
                               std::enable_shared_from_this<HookSessionState> {
    std::mutex mutex;
    std::shared_ptr<HookProvider> provider;
    std::weak_ptr<RuntimeState> owner;
    std::weak_ptr<LaneState> lane;
    std::int64_t session = 0;
    std::map<std::int64_t, bool> hooks; // true while removal has been requested
    bool busy = false;
    bool close_requested = false;
    bool closed = false;
    struct BusyReset {
        HookSessionState& state;
        ~BusyReset() {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.busy = false;
        }
    };

    Result<void> validate(const ExecutionContext& context) const {
        if (!context.state_ || context.state_->owner != owner.lock())
            return Error{ErrorCode::WrongRuntime, Stage::Invoke,
                         "hook context belongs to another runtime"};
        if (context.state_->lane != lane.lock())
            return Error{ErrorCode::InvalidArgument, Stage::Invoke,
                         "hook context belongs to another lane"};
        return {};
    }

    Result<bool> remove(const ExecutionContext& context, std::int64_t hook) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed || hooks.find(hook) == hooks.end()) return true;
            if (busy) return Error{ErrorCode::InvalidArgument, Stage::Close,
                                   "hook session is already processing an operation"};
            busy = true;
            hooks[hook] = true;
        }
        BusyReset reset{*this};
        Result<bool> result = Error{ErrorCode::BackendFailure, Stage::Close,
                                    "hook removal failed"};
        try { result = provider->remove(context, session, hook); }
        catch (const std::exception& e) { result = Error{ErrorCode::BackendFailure, Stage::Close, e.what()}; }
        catch (...) { result = Error{ErrorCode::BackendFailure, Stage::Close, "hook provider threw during removal"}; }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (result && result.value()) hooks.erase(hook);
        }
        return result;
    }

    Result<bool> close(const ExecutionContext& context) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            close_requested = true;
            if (closed) return true;
            if (busy) return false;
            busy = true;
        }
        BusyReset reset{*this};
        bool all_removed = true;
        std::optional<Error> removal_error;
        std::vector<std::int64_t> ids;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const auto& hook : hooks) ids.push_back(hook.first);
        }
        for (const auto hook : ids) {
            auto removed = remove_unlocked(context, hook);
            if (!removed) { all_removed = false; if (!removal_error) removal_error = removed.error(); }
            else if (!removed.value()) all_removed = false;
        }
        Result<bool> result = false;
        if (all_removed) {
            try { result = provider->close_session(context, session); }
            catch (const std::exception& e) { result = Error{ErrorCode::BackendFailure, Stage::Close, e.what()}; }
            catch (...) { result = Error{ErrorCode::BackendFailure, Stage::Close, "hook provider threw during close"}; }
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (result && result.value()) { closed = true; hooks.clear(); }
        }
        if (!all_removed) {
            if (removal_error) return std::move(*removal_error);
            return false;
        }
        return result;
    }

    Result<bool> remove_unlocked(const ExecutionContext& context, std::int64_t hook) {
        bool exists;
        {
            std::lock_guard<std::mutex> lock(mutex);
            exists = hooks.find(hook) != hooks.end();
        }
        if (!exists) return true;
        Result<bool> result = Error{ErrorCode::BackendFailure, Stage::Close, "hook removal failed"};
        try { result = provider->remove(context, session, hook); }
        catch (const std::exception& e) { result = Error{ErrorCode::BackendFailure, Stage::Close, e.what()}; }
        catch (...) { result = Error{ErrorCode::BackendFailure, Stage::Close, "hook provider threw during removal"}; }
        if (result && result.value()) {
            std::lock_guard<std::mutex> lock(mutex);
            hooks.erase(hook);
        }
        return result;
    }

    Result<bool> shutdown(ShutdownContext& context) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            close_requested = true;
            if (closed) return true;
            if (session <= 0) { closed = true; return true; }
            if (busy) return false;
            busy = true;
        }
        BusyReset reset{*this};
        Result<bool> result = Error{ErrorCode::BackendFailure, Stage::Releasing,
                                    "hook session cleanup failed"};
        try { result = provider->close_session_for_shutdown(context, session); }
        catch (const std::exception& e) { result = Error{ErrorCode::BackendFailure, Stage::Releasing, e.what()}; }
        catch (...) { result = Error{ErrorCode::BackendFailure, Stage::Releasing, "hook provider threw during shutdown"}; }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (result && result.value()) { closed = true; hooks.clear(); }
        }
        return result;
    }
};
} // namespace monobridge::detail

namespace monobridge {
namespace {
class ManagedHookProvider final : public HookProvider {
public:
    ManagedHookProvider(Method<std::int32_t()> capabilities,
        Method<std::int64_t()> create, Method<std::int64_t(std::int64_t, std::string, std::string)> install,
        Method<bool(std::int64_t, std::int64_t)> remove,
        Method<bool(std::int64_t)> close)
        : capabilities_(std::move(capabilities)), create_(std::move(create)),
          install_(std::move(install)), remove_(std::move(remove)), close_(std::move(close)) {}
    Result<std::int32_t> capabilities(const ExecutionContext& c) override { return Runtime::invoke_context(c, capabilities_); }
    Result<std::int64_t> create_session(const ExecutionContext& c) override { return Runtime::invoke_context(c, create_); }
    Result<std::int64_t> install(const ExecutionContext& c, std::int64_t s,
        const std::string& t, const std::string& r) override { return Runtime::invoke_context(c, install_, s, t, r); }
    Result<bool> remove(const ExecutionContext& c, std::int64_t s, std::int64_t h) override { return Runtime::invoke_context(c, remove_, s, h); }
    Result<bool> close_session(const ExecutionContext& c, std::int64_t s) override { return Runtime::invoke_context(c, close_, s); }
    Result<bool> close_session_for_shutdown(ShutdownContext& c, std::int64_t s) override { return c.invoke(close_, s); }
private:
    Method<std::int32_t()> capabilities_;
    Method<std::int64_t()> create_;
    Method<std::int64_t(std::int64_t, std::string, std::string)> install_;
    Method<bool(std::int64_t, std::int64_t)> remove_;
    Method<bool(std::int64_t)> close_;
};
}

HookSession::~HookSession() {
    if (state_) { std::lock_guard<std::mutex> lock(state_->mutex); state_->close_requested = true; }
}
HookSession::HookSession(HookSession&& other) noexcept : state_(std::move(other.state_)) {}
HookSession& HookSession::operator=(HookSession&& other) noexcept {
    if (this != &other) {
        if (state_) { std::lock_guard<std::mutex> lock(state_->mutex); state_->close_requested = true; }
        state_ = std::move(other.state_);
    }
    return *this;
}
Result<HookSession> HookSession::open(Runtime& runtime, const ExecutionContext& context,
                                      std::shared_ptr<HookProvider> provider) {
    if (!provider) return Error{ErrorCode::InvalidArgument, Stage::Bind, "hook provider is empty"};
    if (!runtime.state_ || !context.state_ || context.state_->owner != runtime.state_)
        return Error{ErrorCode::WrongRuntime, Stage::Bind,
                     "hook context belongs to another runtime"};
    auto activity = Runtime::acquire_activity(context);
    if (!activity) return std::move(activity).error();
    auto state = std::make_shared<detail::HookSessionState>();
    state->provider = provider;
    state->owner = runtime.state_;
    state->lane = context.state_->lane;
    auto registered = runtime.register_shutdown_participant(state);
    if (!registered) return std::move(registered).error();
    Result<std::int32_t> caps = Error{ErrorCode::BackendFailure, Stage::Invoke,
                                      "hook capability query failed"};
    try { caps = provider->capabilities(context); }
    catch (const std::exception& e) { caps = Error{ErrorCode::BackendFailure, Stage::Invoke, e.what()}; }
    catch (...) { caps = Error{ErrorCode::BackendFailure, Stage::Invoke,
                               "hook provider threw during capability query"}; }
    if (!caps) return std::move(caps).error();
    if ((caps.value() & 1) == 0) return Error{ErrorCode::CapabilityUnavailable, Stage::Bind,
                                             "managed hook provider lacks capability bit 0"};
    Result<std::int64_t> id = Error{ErrorCode::BackendFailure, Stage::Invoke,
                                    "hook session creation failed"};
    try { id = provider->create_session(context); }
    catch (const std::exception& e) { id = Error{ErrorCode::BackendFailure, Stage::Invoke, e.what()}; }
    catch (...) { id = Error{ErrorCode::BackendFailure, Stage::Invoke,
                             "hook provider threw during session creation"}; }
    if (!id) return std::move(id).error();
    if (id.value() <= 0) return Error{ErrorCode::BackendFailure, Stage::Bind,
                                     "managed hook provider returned an invalid session id"};
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->session = id.value();
    }
    {
        std::lock_guard<std::mutex> lock(runtime.state_->mutex);
        if (runtime.state_->phase != RuntimePhase::Running)
            return Error{ErrorCode::NotRunning, Stage::Bind,
                         "runtime stopped during hook session creation"};
    }
    return HookSession(std::move(state));
}
Result<HookSession> HookSession::create_managed(Runtime& runtime, const Scope& scope,
                                               const Lane& lane,
                                               const ExecutionContext& context) {
    const TypeName owner{"MonoBridge.Hooks", "MonoBridge.Hooks", "Bridge"};
    auto capabilities = runtime.bind<std::int32_t()>(scope, lane, {owner, "Capabilities"});
    if (!capabilities) return std::move(capabilities).error();
    auto create = runtime.bind<std::int64_t()>(scope, lane, {owner, "CreateSession"});
    if (!create) return std::move(create).error();
    auto install = runtime.bind<std::int64_t(std::int64_t, std::string, std::string)>(scope, lane,
        {owner, "Install"});
    if (!install) return std::move(install).error();
    auto remove = runtime.bind<bool(std::int64_t, std::int64_t)>(scope, lane, {owner, "Remove"});
    if (!remove) return std::move(remove).error();
    auto close = runtime.bind<bool(std::int64_t)>(scope, lane, {owner, "CloseSession"});
    if (!close) return std::move(close).error();
    return open(runtime, context, std::make_shared<ManagedHookProvider>(
        std::move(capabilities).value(), std::move(create).value(), std::move(install).value(),
        std::move(remove).value(), std::move(close).value()));
}
Result<HookHandle> HookSession::install(const ExecutionContext& context, std::string target,
                                       std::string replacement) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Invoke, "hook session is empty"};
    auto valid = state_->validate(context);
    if (!valid) return valid.error();
    auto activity = Runtime::acquire_activity(context);
    if (!activity) return std::move(activity).error();
    if (target.empty() || replacement.empty() || target.find('\0') != std::string::npos ||
        replacement.find('\0') != std::string::npos)
        return Error{ErrorCode::InvalidArgument, Stage::Bind, "hook keys must be nonempty and contain no NUL"};
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->closed || state_->close_requested) return Error{ErrorCode::NotRunning, Stage::Close, "hook session is closing"};
        if (state_->busy) return Error{ErrorCode::InvalidArgument, Stage::Invoke, "hook session is already processing an operation"};
        state_->busy = true;
    }
    detail::HookSessionState::BusyReset reset{*state_};
    Result<std::int64_t> id = Error{ErrorCode::BackendFailure, Stage::Invoke, "hook install failed"};
    try { id = state_->provider->install(context, state_->session, target, replacement); }
    catch (const std::exception& e) { id = Error{ErrorCode::BackendFailure, Stage::Invoke, e.what()}; }
    catch (...) { id = Error{ErrorCode::BackendFailure, Stage::Invoke, "hook provider threw during installation"}; }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (id && id.value() > 0) state_->hooks.emplace(id.value(), false);
    }
    if (!id) return std::move(id).error();
    if (id.value() <= 0) return Error{ErrorCode::BackendFailure, Stage::Invoke, "hook provider returned an invalid hook id"};
    return HookHandle(state_, id.value());
}
Result<bool> HookSession::remove(const ExecutionContext& context, std::int64_t hook) {
    if (!state_) return true;
    auto valid = state_->validate(context);
    if (!valid) return valid.error();
    auto activity = Runtime::acquire_activity(context);
    if (!activity) return std::move(activity).error();
    if (hook <= 0) return Error{ErrorCode::InvalidArgument, Stage::Close, "hook id must be positive"};
    return state_->remove(context, hook);
}
Result<bool> HookHandle::remove(const ExecutionContext& context) const {
    auto state = state_.lock();
    if (!state || id_ <= 0) return true;
    auto valid = state->validate(context);
    if (!valid) return valid.error();
    auto activity = Runtime::acquire_activity(context);
    if (!activity) return std::move(activity).error();
    return state->remove(context, id_);
}
Result<bool> HookSession::close(const ExecutionContext& context) {
    if (!state_) return true;
    auto valid = state_->validate(context);
    if (!valid) return valid.error();
    auto activity = Runtime::acquire_activity(context);
    if (!activity) return std::move(activity).error();
    return state_->close(context);
}
std::int64_t HookSession::id() const noexcept { return state_ ? state_->session : 0; }
} // namespace monobridge
