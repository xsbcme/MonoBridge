#include <monobridge/hooks/HookSafeAccess.hpp>
#include <monobridge/runtime.hpp>

#include <utility>

namespace monobridge::hooks {

HookSafeAccess::HookSafeAccess(std::shared_ptr<HookSafeAccessBackend> backend,
                               HookSafeFieldBinding binding)
    : backend_(std::move(backend)), binding_(std::move(binding)) {}

Error HookSafeAccess::invalid_argument(const char* message) const {
    return Error{ErrorCode::InvalidArgument, Stage::Invoke, message};
}

Result<std::int32_t> HookSafeAccess::read_i32(void* object) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Int32)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Int32"};
    return backend_->read_i32(binding_, object);
}

Result<std::int64_t> HookSafeAccess::read_i64(void* object) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Int64)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Int64"};
    return backend_->read_i64(binding_, object);
}

Result<float> HookSafeAccess::read_f32(void* object) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Float32)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Float32"};
    return backend_->read_f32(binding_, object);
}

Result<double> HookSafeAccess::read_f64(void* object) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Float64)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Float64"};
    return backend_->read_f64(binding_, object);
}

Result<void> HookSafeAccess::write_i32(void* object, std::int32_t value) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Int32)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Int32"};
    return backend_->write_i32(binding_, object, value);
}

Result<void> HookSafeAccess::write_i64(void* object, std::int64_t value) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Int64)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Int64"};
    return backend_->write_i64(binding_, object, value);
}

Result<void> HookSafeAccess::write_f32(void* object, float value) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Float32)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Float32"};
    return backend_->write_f32(binding_, object, value);
}

Result<void> HookSafeAccess::write_f64(void* object, double value) const {
    if (!valid()) return invalid_argument("hook-safe accessor is empty");
    if (!object) return invalid_argument("target object is null");
    if (binding_.value_type != ValueType::Float64)
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                     "bound field is not Float64"};
    return backend_->write_f64(binding_, object, value);
}

namespace {
template <class Owner>
Result<HookSafeAccess> make_access(Owner& backend, FieldSpec spec) {
    if (spec.value_type != ValueType::Int32 && spec.value_type != ValueType::Int64 &&
        spec.value_type != ValueType::Float32 && spec.value_type != ValueType::Float64) {
        return Error{ErrorCode::UnsupportedValueType, Stage::Bind,
                     "hook-safe access supports scalar fields only"};
    }
    Result<std::shared_ptr<HookSafeAccessBackend>> safe = backend.hook_safe_backend();
    if (!safe) return std::move(safe).error();
    Result<HookSafeFieldBinding> binding = safe.value()->bind_field(spec);
    if (!binding) return std::move(binding).error();
    return HookSafeAccess(std::move(safe).value(), std::move(binding).value());
}
}
Result<HookSafeAccess> make_hook_safe_access(Backend& backend, FieldSpec spec) {
    return make_access(backend, std::move(spec));
}
Result<HookSafeAccess> make_hook_safe_access(Runtime& runtime, FieldSpec spec) {
    return make_access(runtime, std::move(spec));
}

} // namespace monobridge::hooks
