#include <monobridge/hooks/NativeHookProvider.hpp>

#include <monobridge/hooks/native/NativeMethodHook.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <utility>
#include <vector>

namespace monobridge::hooks {
namespace {

ErrorCode error_code_for(NativeHookStatus status) {
    switch (status) {
        case NativeHookStatus::invalid_argument:
            return ErrorCode::InvalidArgument;
        case NativeHookStatus::mono_module_missing:
        case NativeHookStatus::mono_symbol_missing:
        case NativeHookStatus::mono_assembly_missing:
        case NativeHookStatus::mono_class_missing:
        case NativeHookStatus::mono_method_missing:
            return ErrorCode::BindingNotFound;
        case NativeHookStatus::not_compiled:
        case NativeHookStatus::chain_too_deep:
        case NativeHookStatus::decode_failed:
        case NativeHookStatus::allocation_failed:
        case NativeHookStatus::protection_failed:
        case NativeHookStatus::already_owned:
        case NativeHookStatus::not_installed:
        case NativeHookStatus::restore_failed:
        case NativeHookStatus::mono_not_attached:
        case NativeHookStatus::unsupported_platform:
        case NativeHookStatus::foreign_patch:
        case NativeHookStatus::unreadable_memory:
        case NativeHookStatus::thread_freeze_failed:
        case NativeHookStatus::lifecycle_policy_missing:
        case NativeHookStatus::failed:
            return ErrorCode::BackendFailure;
        case NativeHookStatus::ok:
            break;
    }
    return ErrorCode::BackendFailure;
}

bool has_prefix(const std::string& value, const char* prefix) {
    const std::size_t length = std::char_traits<char>::length(prefix);
    return value.size() >= length && value.compare(0, length, prefix) == 0;
}

bool parse_pointer_key(const std::string& key, void** out) {
    *out = nullptr;
    std::string text = key;
    if (has_prefix(text, "entry:")) text.erase(0, 6);
    else if (has_prefix(text, "ptr:")) text.erase(0, 4);
    else if (has_prefix(text, "native:")) text.erase(0, 7);
    if (text.empty()) return false;

    std::size_t consumed = 0;
    unsigned long long value = 0;
    try {
        value = std::stoull(text, &consumed, 0);
    } catch (...) {
        return false;
    }
    if (consumed != text.size()) return false;
    if (value > static_cast<unsigned long long>(std::numeric_limits<std::uintptr_t>::max())) return false;
    if (value == 0) return false;
    *out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(value));
    return true;
}

Error make_error(ErrorCode code, Stage stage, const std::string& message) {
    return Error{code, stage, message};
}

} // namespace

NativeHookProvider::NativeHookProvider(NativeHookProviderOptions options)
    : state_(std::make_shared<State>()) {
    state_->options = options;
}

NativeHookProvider::~NativeHookProvider() {
    std::vector<std::int64_t> sessions;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        for (const auto& entry : state_->sessions) sessions.push_back(entry.first);
    }
    for (const auto session : sessions) (void)remove_all(session);
}

Error NativeHookProvider::install_error(const NativeHookResult& result) const {
    std::string message = std::string("native hook failed (") +
                          native_hook_status_text(result.status) + "): " + result.detail;
    return make_error(error_code_for(result.status), Stage::Invoke, message);
}

Result<std::int32_t> NativeHookProvider::capabilities(const ExecutionContext&) {
    return std::int32_t{1};
}

Result<std::int64_t> NativeHookProvider::create_session(const ExecutionContext&) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->next_session == 0)
        return make_error(ErrorCode::RequestIdExhausted, Stage::Bind, "session id exhausted");
    const auto id = state_->next_session;
    state_->next_session = id == std::numeric_limits<std::int64_t>::max() ? 0 : id + 1;
    state_->sessions.emplace(id, SessionState{});
    return id;
}

Result<std::int64_t> NativeHookProvider::install(const ExecutionContext&,
                                                 std::int64_t session,
                                                 const std::string& target_key,
                                                 const std::string& replacement_key) {
    if (state_->options.require_lifecycle_policy && !has_global_hook_lifecycle()) {
        return make_error(ErrorCode::InvalidArgument, Stage::Bind,
                          "lifecycle policy is required; call "
                          "NativeMethodHook::set_lifecycle_policy before install");
    }
    void* entry = nullptr;
    void* replacement = nullptr;
    if (!parse_pointer_key(target_key, &entry)) {
        return make_error(ErrorCode::InvalidArgument, Stage::Bind,
                          "target_key must be an executable address key");
    }
    if (!parse_pointer_key(replacement_key, &replacement)) {
        return make_error(ErrorCode::InvalidArgument, Stage::Bind,
                          "replacement_key must be an executable address key");
    }

    std::int64_t id;
    NativeMethodHook* hook;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto found = state_->sessions.find(session);
        if (found == state_->sessions.end() || found->second.closing)
            return make_error(ErrorCode::NotRunning, Stage::Bind, "hook session is closed");
        if (found->second.busy)
            return make_error(ErrorCode::InvalidArgument, Stage::Bind, "hook session is busy");
        if (state_->next_hook == 0)
            return make_error(ErrorCode::RequestIdExhausted, Stage::Bind, "hook id exhausted");
        id = state_->next_hook;
        state_->next_hook = id == std::numeric_limits<std::int64_t>::max() ? 0 : id + 1;
        auto resource = std::make_unique<NativeMethodHook>();
        hook = resource.get();
        found->second.hooks.emplace(id, std::move(resource));
        found->second.busy = true;
    }
    // Ownership is recorded before the operation. Even an exception after a
    // side effect leaves a resource available to the close/retry protocol.
    Operation operation{state_, session};
    NativeHookRequest request;
    request.entry = entry;
    request.replacement = replacement;
    request.max_hops = state_->options.max_hops;
    request.freeze_threads = state_->options.freeze_threads;
    // 高层消费者显式设置的共存策略与来源证据必须透传到低层请求。
    request.policy = state_->options.policy;
    request.allow_third_party = state_->options.allow_third_party;
    request.origin_module_hint = state_->options.origin_module_hint;
    request.trusted_origin = state_->options.trusted_origin;

    NativeHookResult installed = hook->install(request);
    if (!installed.ok()) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!hook->installed()) state_->sessions.at(session).hooks.erase(id);
        return install_error(installed);
    }
    return id;
}

Result<bool> NativeHookProvider::remove(const ExecutionContext&,
                                        std::int64_t session,
                                        std::int64_t hook_id) {
    NativeMethodHook* hook;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto found = state_->sessions.find(session);
        if (found == state_->sessions.end()) return true;
        if (found->second.busy) return false;
        auto resource = found->second.hooks.find(hook_id);
        if (resource == found->second.hooks.end()) return true;
        hook = resource->second.get();
        found->second.busy = true;
    }
    Operation operation{state_, session};
    const auto result = hook->remove();
    if (!result.ok() && result.status != NativeHookStatus::not_installed)
        return make_error(error_code_for(result.status), Stage::Close,
                          std::string("native hook removal failed: ") + result.detail);
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->sessions.at(session).hooks.erase(hook_id);
    return true;
}

Result<bool> NativeHookProvider::remove_all(std::int64_t session) {
    std::vector<std::pair<std::int64_t, NativeMethodHook*>> resources;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto found = state_->sessions.find(session);
        if (found == state_->sessions.end()) return true;
        found->second.closing = true;
        if (found->second.busy) return false;
        for (const auto& resource : found->second.hooks)
            resources.emplace_back(resource.first, resource.second.get());
        found->second.busy = true;
    }
    Operation operation{state_, session};
    std::optional<Error> failure;
    for (const auto& resource : resources) {
        const auto result = resource.second->remove();
        if (!result.ok() && result.status != NativeHookStatus::not_installed) {
            if (!failure) failure = make_error(error_code_for(result.status), Stage::Close,
                std::string("native hook removal failed: ") + result.detail);
            continue;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->sessions.at(session).hooks.erase(resource.first);
    }
    if (failure) return *failure;
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->sessions.erase(session);
    return true;
}

Result<bool> NativeHookProvider::close_session(const ExecutionContext&,
                                               std::int64_t session) {
    return remove_all(session);
}

Result<bool> NativeHookProvider::close_session_for_shutdown(ShutdownContext&,
                                                            std::int64_t session) {
    return remove_all(session);
}

std::size_t NativeHookProvider::active_hook_count() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::size_t count = 0;
    for (const auto& session : state_->sessions) count += session.second.hooks.size();
    return count;
}

} // namespace monobridge::hooks
