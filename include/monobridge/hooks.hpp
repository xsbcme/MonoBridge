#pragma once

#include <monobridge/runtime.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace monobridge {

class HookProvider {
public:
    virtual ~HookProvider() = default;
    virtual Result<std::int32_t> capabilities(const ExecutionContext&) = 0;
    virtual Result<std::int64_t> create_session(const ExecutionContext&) = 0;
    virtual Result<std::int64_t> install(const ExecutionContext&, std::int64_t session,
                                         const std::string& target_key,
                                         const std::string& replacement_key) = 0;
    // false means the managed hook is still in flight and must remain tracked.
    virtual Result<bool> remove(const ExecutionContext&, std::int64_t session,
                                std::int64_t hook) = 0;
    // false means the managed session is draining and must remain tracked.
    virtual Result<bool> close_session(const ExecutionContext&, std::int64_t session) = 0;
    virtual Result<bool> close_session_for_shutdown(ShutdownContext&,
                                                    std::int64_t session) = 0;
};

namespace detail { struct HookSessionState; }

class HookHandle {
public:
    HookHandle() = default;
    std::int64_t id() const noexcept { return id_; }
    Result<bool> remove(const ExecutionContext& context) const;
    explicit operator bool() const noexcept { return id_ != 0 && !state_.expired(); }
private:
    friend class HookSession;
    HookHandle(std::weak_ptr<detail::HookSessionState> state, std::int64_t id)
        : state_(std::move(state)), id_(id) {}
    std::weak_ptr<detail::HookSessionState> state_;
    std::int64_t id_ = 0;
};

class HookSession {
public:
    HookSession() = default;
    // Destruction requests closure; the Runtime participant retains the provider/session
    // until Runtime::stop() drains it. Call close(context) for immediate cleanup.
    ~HookSession();
    HookSession(HookSession&&) noexcept;
    HookSession& operator=(HookSession&&) noexcept;
    HookSession(const HookSession&) = delete;
    HookSession& operator=(const HookSession&) = delete;

    static Result<HookSession> open(Runtime& runtime, const ExecutionContext& context,
                                    std::shared_ptr<HookProvider> provider);
    // Binds MonoBridge.Hooks.Bridge's fixed typed entry points. Managed Bridge.Configure
    // must already have received the host's approved MethodInfo catalog.
    static Result<HookSession> create_managed(Runtime& runtime, const Scope& scope,
                                              const Lane& lane,
                                              const ExecutionContext& context);
    Result<HookHandle> install(const ExecutionContext& context,
                               std::string target_key,
                               std::string replacement_key);
    Result<bool> remove(const ExecutionContext& context, std::int64_t hook);
    Result<bool> close(const ExecutionContext& context);
    std::int64_t id() const noexcept;

private:
    explicit HookSession(std::shared_ptr<detail::HookSessionState> state)
        : state_(std::move(state)) {}
    std::shared_ptr<detail::HookSessionState> state_;
};

} // namespace monobridge
