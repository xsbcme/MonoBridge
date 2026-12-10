#pragma once

#include <monobridge/hooks.hpp>
#include <monobridge/hooks/native/NativeMethodHook.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace monobridge::hooks {

struct NativeHookProviderOptions {
    std::uint32_t max_hops = 8;
    bool freeze_threads = true;
    // 共存策略与来源约束必须能从高层传入，不能只停留在 NativeHookRequest。
    CoexistencePolicy policy = CoexistencePolicy::reject_unknown;
    bool allow_third_party = false;
    std::string origin_module_hint;
    // 由 Mono 解析层提供的原始方法入口；匿名 JIT 页需要它证明身份。
    void* trusted_origin = nullptr;
    // 生产可验证契约：开启后未注册 HookLifecyclePolicy 的 install 直接失败。
    bool require_lifecycle_policy = false;
};

// Default native implementation of the MonoBridge HookProvider abstraction.
// target_key accepts "entry:0x...", "ptr:0x...", "0x..." or a decimal address.
// replacement_key uses the same formats. Mono method binding is resolved
// separately by resolve_mono_method_entry(); this provider never patches a
// business method by name on its own.
class NativeHookProvider final : public ::monobridge::HookProvider {
public:
    explicit NativeHookProvider(NativeHookProviderOptions options = {});
    ~NativeHookProvider() override;
    NativeHookProvider(const NativeHookProvider&) = delete;
    NativeHookProvider& operator=(const NativeHookProvider&) = delete;

    Result<std::int32_t> capabilities(const ExecutionContext& context) override;
    Result<std::int64_t> create_session(const ExecutionContext& context) override;
    Result<std::int64_t> install(const ExecutionContext& context,
                                 std::int64_t session,
                                 const std::string& target_key,
                                 const std::string& replacement_key) override;
    Result<bool> remove(const ExecutionContext& context,
                        std::int64_t session,
                        std::int64_t hook) override;
    Result<bool> close_session(const ExecutionContext& context,
                               std::int64_t session) override;
    Result<bool> close_session_for_shutdown(ShutdownContext& context,
                                            std::int64_t session) override;

    std::size_t active_hook_count() const;

private:
    struct SessionState {
        std::map<std::int64_t, std::unique_ptr<NativeMethodHook>> hooks;
        bool closing = false;
        bool busy = false;
    };

    struct State {
        std::mutex mutex;
        std::map<std::int64_t, SessionState> sessions;
        std::int64_t next_session = 1;
        std::int64_t next_hook = 1;
        NativeHookProviderOptions options;
    };

    struct Operation {
        std::shared_ptr<State> state;
        std::int64_t session;
        ~Operation() {
            std::lock_guard<std::mutex> lock(state->mutex);
            auto found = state->sessions.find(session);
            if (found != state->sessions.end()) found->second.busy = false;
        }
    };

    Error install_error(const NativeHookResult& result) const;
    Result<bool> remove_all(std::int64_t session);

    std::shared_ptr<State> state_;
};

} // namespace monobridge::hooks
