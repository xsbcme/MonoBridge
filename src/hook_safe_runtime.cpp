#include "detail/runtime_state.hpp"

namespace monobridge {
namespace {
using namespace detail;
struct LeasedField final : FieldToken {
    std::uint64_t runtime;
    HookSafeFieldBinding binding;
    LeasedField(std::uint64_t id, HookSafeFieldBinding value)
        : runtime(id), binding(std::move(value)) {}
};
class RuntimeAccess final : public HookSafeAccessBackend {
public:
    RuntimeAccess(std::weak_ptr<RuntimeState> owner, std::shared_ptr<HookSafeAccessBackend> inner)
        : owner_(std::move(owner)), inner_(std::move(inner)) {}
    Result<HookSafeFieldBinding> bind_field(const FieldSpec& spec) override {
        return run([&](RuntimeState& state) -> Result<HookSafeFieldBinding> {
            auto result = inner_->bind_field(spec);
            if (!result) return result.error();
            if (!result.value().token)
                return Error{ErrorCode::BackendFailure, Stage::Bind, "empty callback field token"};
            if (result.value().generation != state.backend->binding_generation())
                return Error{ErrorCode::BindingExpired, Stage::Bind, "callback binding changed during bind"};
            auto value = std::move(result).value();
            value.token = std::make_shared<LeasedField>(state.id, value);
            return value;
        });
    }
    Result<std::int32_t> read_i32(const HookSafeFieldBinding& field, void* object) override {
        return field_call(field, ValueType::Int32, [&](const HookSafeFieldBinding& raw) { return inner_->read_i32(raw, object); });
    }
    Result<void> write_i32(const HookSafeFieldBinding& field, void* object, std::int32_t value) override {
        return field_call(field, ValueType::Int32, [&](const HookSafeFieldBinding& raw) { return inner_->write_i32(raw, object, value); });
    }
    Result<std::int64_t> read_i64(const HookSafeFieldBinding& field, void* object) override {
        return field_call(field, ValueType::Int64, [&](const HookSafeFieldBinding& raw) { return inner_->read_i64(raw, object); });
    }
    Result<void> write_i64(const HookSafeFieldBinding& field, void* object, std::int64_t value) override {
        return field_call(field, ValueType::Int64, [&](const HookSafeFieldBinding& raw) { return inner_->write_i64(raw, object, value); });
    }
    Result<float> read_f32(const HookSafeFieldBinding& field, void* object) override {
        return field_call(field, ValueType::Float32, [&](const HookSafeFieldBinding& raw) { return inner_->read_f32(raw, object); });
    }
    Result<void> write_f32(const HookSafeFieldBinding& field, void* object, float value) override {
        return field_call(field, ValueType::Float32, [&](const HookSafeFieldBinding& raw) { return inner_->write_f32(raw, object, value); });
    }
    Result<double> read_f64(const HookSafeFieldBinding& field, void* object) override {
        return field_call(field, ValueType::Float64, [&](const HookSafeFieldBinding& raw) { return inner_->read_f64(raw, object); });
    }
    Result<void> write_f64(const HookSafeFieldBinding& field, void* object, double value) override {
        return field_call(field, ValueType::Float64, [&](const HookSafeFieldBinding& raw) { return inner_->write_f64(raw, object, value); });
    }
private:
    template<class Function>
    auto run(Function&& function) -> decltype(function(std::declval<RuntimeState&>())) {
        using Return = decltype(function(std::declval<RuntimeState&>()));
        auto state = owner_.lock();
        if (!state) return Return(Error{ErrorCode::NotRunning, Stage::Invoke, "callback runtime is gone"});
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->phase != RuntimePhase::Running)
                return Return(Error{ErrorCode::NotRunning, Stage::Invoke, "callback runtime is stopping"});
            ++state->active;
        }
        ObjectOperation lease{state};
        try { return function(*state); }
        catch (const std::exception& exception) {
            return Return(Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()});
        } catch (...) {
            return Return(Error{ErrorCode::BackendFailure, Stage::Invoke, "callback backend threw"});
        }
    }
    template<class Function>
    auto field_call(const HookSafeFieldBinding& field, ValueType expected, Function&& function)
        -> decltype(function(field)) {
        using Return = decltype(function(field));
        return run([&](RuntimeState& state) -> Return {
            const auto* token = dynamic_cast<const LeasedField*>(field.token.get());
            if (!token || token->runtime != state.id)
                return Error{ErrorCode::WrongRuntime, Stage::Invoke, "foreign callback field"};
            if (field.generation != token->binding.generation ||
                field.native_field != token->binding.native_field ||
                field.value_type != token->binding.value_type)
                return Error{ErrorCode::InvalidArgument, Stage::Invoke, "callback field was modified"};
            if (field.generation != state.backend->binding_generation())
                return Error{ErrorCode::BindingExpired, Stage::Invoke, "callback binding is stale"};
            if (field.value_type != expected)
                return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "callback scalar type mismatch"};
            return function(token->binding);
        });
    }
    std::weak_ptr<RuntimeState> owner_;
    std::shared_ptr<HookSafeAccessBackend> inner_;
};
}
Result<std::shared_ptr<HookSafeAccessBackend>> Runtime::hook_safe_backend() {
    auto state = state_;
    if (!state) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->phase != RuntimePhase::Running)
            return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is stopping"};
        ++state->active;
    }
    detail::ObjectOperation lease{state};
    try {
        auto inner = state->backend->hook_safe_backend();
        if (!inner) return inner.error();
        if (!inner.value()) return Error{ErrorCode::BackendFailure, Stage::Invoke, "empty callback backend"};
        return std::shared_ptr<HookSafeAccessBackend>(std::make_shared<RuntimeAccess>(state, std::move(inner).value()));
    } catch (const std::exception& exception) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
    } catch (...) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke, "callback backend factory threw"};
    }
}
} // namespace monobridge
