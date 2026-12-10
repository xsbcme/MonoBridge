#include <monobridge/BindingRegistry.hpp>

#include <utility>

namespace monobridge {

Result<std::shared_ptr<const FieldToken>> BindingRegistry::lookup_or_bind_field(
    const std::string& key,
    BindingGeneration generation,
    const std::function<Result<std::shared_ptr<const FieldToken>>()>& bind) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end() && it->second.field) {
            if (it->second.generation == generation) {
                ++stats_.field_hits;
                return it->second.field;
            }
            it->second.field.reset();
            ++stats_.field_stale;
        } else {
            ++stats_.field_misses;
        }
    }

    Result<std::shared_ptr<const FieldToken>> token =
        Error{ErrorCode::BackendFailure, Stage::Bind, "field binding failed"};
    try {
        token = bind();
    } catch (const std::exception& exception) {
        token = Error{ErrorCode::BackendFailure, Stage::Bind, exception.what()};
    } catch (...) {
        token = Error{ErrorCode::BackendFailure, Stage::Bind,
                      "field binding threw a C++ exception"};
    }
    if (!token || !token.value()) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end()) it->second.field.reset();
        return token;
    }
    return token;
}

void BindingRegistry::commit_field(const std::string& key,
                                   BindingGeneration generation,
                                   std::shared_ptr<const FieldToken> token) {
    if (!token) return;
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[key];
    entry.generation = generation;
    entry.field = std::move(token);
    ++stats_.field_commits;
}

Result<std::shared_ptr<const FieldToken>> BindingRegistry::resolve_field(
    const std::string& key,
    BindingGeneration generation,
    const std::function<Result<std::shared_ptr<const FieldToken>>()>& bind) {
    Result<std::shared_ptr<const FieldToken>> token = lookup_or_bind_field(key, generation, bind);
    if (token) commit_field(key, generation, token.value());
    return token;
}

Result<std::shared_ptr<const MethodToken>> BindingRegistry::lookup_or_bind_method(
    const std::string& key,
    BindingGeneration generation,
    const std::function<Result<std::shared_ptr<const MethodToken>>()>& bind) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end() && it->second.method) {
            if (it->second.generation == generation) {
                ++stats_.method_hits;
                return it->second.method;
            }
            it->second.method.reset();
            ++stats_.method_stale;
        } else {
            ++stats_.method_misses;
        }
    }

    Result<std::shared_ptr<const MethodToken>> token =
        Error{ErrorCode::BackendFailure, Stage::Bind, "method binding failed"};
    try {
        token = bind();
    } catch (const std::exception& exception) {
        token = Error{ErrorCode::BackendFailure, Stage::Bind, exception.what()};
    } catch (...) {
        token = Error{ErrorCode::BackendFailure, Stage::Bind,
                      "method binding threw a C++ exception"};
    }
    if (!token || !token.value()) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end()) it->second.method.reset();
        return token;
    }
    return token;
}

void BindingRegistry::commit_method(const std::string& key,
                                    BindingGeneration generation,
                                    std::shared_ptr<const MethodToken> token) {
    if (!token) return;
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[key];
    entry.generation = generation;
    entry.method = std::move(token);
    ++stats_.method_commits;
}

Result<std::shared_ptr<const MethodToken>> BindingRegistry::resolve_method(
    const std::string& key,
    BindingGeneration generation,
    const std::function<Result<std::shared_ptr<const MethodToken>>()>& bind) {
    Result<std::shared_ptr<const MethodToken>> token = lookup_or_bind_method(key, generation, bind);
    if (token) commit_method(key, generation, token.value());
    return token;
}

void BindingRegistry::expire_runtime(std::uint64_t runtime_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.generation.runtime_id == runtime_id) it = entries_.erase(it);
        else ++it;
    }
}

BindingRegistryStats BindingRegistry::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

std::size_t BindingRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

} // namespace monobridge
