#pragma once

#include <monobridge/backend.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace monobridge {

struct BindingGeneration {
    std::uint64_t runtime_id = 0;
    std::uint64_t backend_generation = 0;
};

inline bool operator==(const BindingGeneration& left, const BindingGeneration& right) noexcept {
    return left.runtime_id == right.runtime_id &&
           left.backend_generation == right.backend_generation;
}

inline bool operator!=(const BindingGeneration& left, const BindingGeneration& right) noexcept {
    return !(left == right);
}

struct BindingRegistryStats {
    std::uint64_t field_hits = 0;
    std::uint64_t field_misses = 0;
    std::uint64_t field_commits = 0;
    std::uint64_t field_stale = 0;
    std::uint64_t method_hits = 0;
    std::uint64_t method_misses = 0;
    std::uint64_t method_commits = 0;
    std::uint64_t method_stale = 0;
};

// Caches backend tokens by a canonical target key and generation. A stale
// generation is re-resolved through the supplied bind function; failed
// re-resolution evicts the entry so no stale native metadata survives.
class BindingRegistry {
public:
    // lookup_or_bind_* never caches a token. Runtime commits only after scope,
    // lane and phase validation succeeds, so a rejected bind cannot poison the
    // shared cache.
    Result<std::shared_ptr<const FieldToken>> lookup_or_bind_field(
        const std::string& key,
        BindingGeneration generation,
        const std::function<Result<std::shared_ptr<const FieldToken>>()>& bind);

    void commit_field(const std::string& key, BindingGeneration generation,
                      std::shared_ptr<const FieldToken> token);

    Result<std::shared_ptr<const FieldToken>> resolve_field(
        const std::string& key,
        BindingGeneration generation,
        const std::function<Result<std::shared_ptr<const FieldToken>>()>& bind);

    Result<std::shared_ptr<const MethodToken>> lookup_or_bind_method(
        const std::string& key,
        BindingGeneration generation,
        const std::function<Result<std::shared_ptr<const MethodToken>>()>& bind);

    void commit_method(const std::string& key, BindingGeneration generation,
                       std::shared_ptr<const MethodToken> token);

    Result<std::shared_ptr<const MethodToken>> resolve_method(
        const std::string& key,
        BindingGeneration generation,
        const std::function<Result<std::shared_ptr<const MethodToken>>()>& bind);

    void expire_runtime(std::uint64_t runtime_id);
    BindingRegistryStats stats() const;
    std::size_t size() const;

private:
    struct Entry {
        BindingGeneration generation;
        std::shared_ptr<const FieldToken> field;
        std::shared_ptr<const MethodToken> method;
    };

    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
    BindingRegistryStats stats_;
};

} // namespace monobridge
