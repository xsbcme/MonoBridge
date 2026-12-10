#pragma once

#include <monobridge/backend.hpp>

#include <functional>

namespace monobridge {

struct WritePolicy {
    WritePolicy() = default;
    explicit WritePolicy(bool verify_after_write) : verify(verify_after_write) {}
    // Read the field back after write and compare with the requested value.
    bool verify = true;
    // Optional compare-before-write. Empty means no expected-old constraint.
    bool check_expected_old = false;
    Value expected_old;
    // Optional backend/host equality, including managed object identity. Never
    // infer object identity from two independently allocated handle wrappers.
    std::function<Result<bool>(const Value&, const Value&)> equivalent;
};

// Applies a write through the supplied backend operation. With verify enabled,
// the read-back must match the requested value and the bound value type.
Result<void> apply_write_policy(const WritePolicy& policy,
                                const Value& requested,
                                const std::function<Result<Value>()>& read,
                                const std::function<Result<void>()>& write);

} // namespace monobridge
