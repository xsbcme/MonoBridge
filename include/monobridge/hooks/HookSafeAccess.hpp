#pragma once

#include <monobridge/backend.hpp>

#include <memory>

namespace monobridge { class Runtime; }

namespace monobridge::hooks {

// A prebound scalar accessor for native replacement callbacks. The object
// pointer is the managed `this` passed in RCX on Windows x64. The accessor
// attaches the current thread itself and holds no managed reference after the
// call returns.
class HookSafeAccess {
public:
    HookSafeAccess() = default;
    HookSafeAccess(std::shared_ptr<HookSafeAccessBackend> backend,
                   HookSafeFieldBinding binding);

    bool valid() const noexcept { return static_cast<bool>(backend_) && binding_.token; }
    std::uint64_t generation() const noexcept { return binding_.generation; }
    ValueType value_type() const noexcept { return binding_.value_type; }

    Result<std::int32_t> read_i32(void* object) const;
    Result<std::int64_t> read_i64(void* object) const;
    Result<float> read_f32(void* object) const;
    Result<double> read_f64(void* object) const;

    Result<void> write_i32(void* object, std::int32_t value) const;
    Result<void> write_i64(void* object, std::int64_t value) const;
    Result<void> write_f32(void* object, float value) const;
    Result<void> write_f64(void* object, double value) const;

private:
    Error invalid_argument(const char* message) const;

    std::shared_ptr<HookSafeAccessBackend> backend_;
    HookSafeFieldBinding binding_;
};

// Binds through backend.hook_safe_backend(). Missing capability, unsupported
// value types and ambiguous specs surface as errors instead of raw pointers.
Result<HookSafeAccess> make_hook_safe_access(Backend& backend, FieldSpec spec);
Result<HookSafeAccess> make_hook_safe_access(Runtime& runtime, FieldSpec spec);

} // namespace monobridge::hooks
