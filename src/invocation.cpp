#include "detail/runtime_state.hpp"

#include <monobridge/AccessDiagnostics.hpp>
#include <monobridge/WritePolicy.hpp>

#include <algorithm>
#include <exception>
#include <string>

namespace monobridge {
namespace detail {
namespace {

void emit_access(AccessDiagnosticStage stage, bool ok, ErrorCode code,
                 std::uint64_t trace, std::uint64_t operation,
                 std::uint64_t runtime, std::uint64_t generation,
                 const std::string& target, const std::string& detail) noexcept {
    try {
    AccessDiagnosticRecord record;
    record.stage = stage;
    record.ok = ok;
    record.code = code;
    record.trace_id = trace;
    record.operation_id = operation;
    record.runtime_id = runtime;
    record.generation = generation;
    record.target = target;
    record.detail = detail;
    emit_access_diagnostic(record);
    } catch (...) {}
}

std::string method_key(const MethodSpec& spec) {
    std::string key = method_target(spec);
    key += "|kind=";
    key += spec.kind == MethodKind::Static ? "static" : "instance";
    key += "|result=";
    key += std::to_string(static_cast<int>(spec.result));
    key += "|params=";
    for (auto item : spec.parameters) key += std::to_string(static_cast<int>(item)) + ",";
    return key;
}

std::string field_key(const FieldSpec& spec) {
    std::string key = field_target(spec);
    key += "|kind=";
    key += spec.kind == FieldKind::Static ? "static" : "instance";
    key += "|type=";
    key += std::to_string(static_cast<int>(spec.value_type));
    return key;
}

BindingGeneration current_generation(const RuntimeState& state) {
    return {state.id, state.backend ? state.backend->binding_generation() : 0};
}

Result<std::shared_ptr<const MethodToken>> resolve_method_token(
    const std::shared_ptr<RuntimeState>& state, const std::string& key,
    BindingGeneration generation, const MethodSpec& spec) {
    auto bind = [&] { return state->backend->bind(spec); };
    if (state->backend->stable_bindings())
        return state->bindings->lookup_or_bind_method(key, generation, bind);
    try {
        return bind();
    } catch (const std::exception& exception) {
        return Error{ErrorCode::BackendFailure, Stage::Bind, exception.what()};
    } catch (...) {
        return Error{ErrorCode::BackendFailure, Stage::Bind,
                     "backend bind threw a C++ exception"};
    }
}

void commit_method_token(const std::shared_ptr<RuntimeState>& state,
                         const std::string& key, BindingGeneration generation,
                         const std::shared_ptr<const MethodToken>& token) {
    if (state->backend->stable_bindings())
        state->bindings->commit_method(key, generation, token);
}

Result<std::shared_ptr<const FieldToken>> resolve_field_token(
    const std::shared_ptr<RuntimeState>& state, const std::string& key,
    BindingGeneration generation, const FieldSpec& spec) {
    auto bind = [&] { return state->backend->bind_field(spec); };
    if (state->backend->stable_bindings())
        return state->bindings->lookup_or_bind_field(key, generation, bind);
    try {
        return bind();
    } catch (const std::exception& exception) {
        return Error{ErrorCode::BackendFailure, Stage::Bind, exception.what()};
    } catch (...) {
        return Error{ErrorCode::BackendFailure, Stage::Bind,
                     "backend field bind threw a C++ exception"};
    }
}

void commit_field_token(const std::shared_ptr<RuntimeState>& state,
                        const std::string& key, BindingGeneration generation,
                        const std::shared_ptr<const FieldToken>& token) {
    if (state->backend->stable_bindings())
        state->bindings->commit_field(key, generation, token);
}

} // namespace
Result<Value> invoke_shutdown(const std::shared_ptr<RuntimeState>& state,
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments) {
    if (!state || !method || method->owner.lock() != state)
        return Error{ErrorCode::WrongRuntime, Stage::Releasing,
                     "shutdown method belongs to another runtime"};
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->phase != RuntimePhase::Releasing || state->disconnecting)
            return Error{ErrorCode::NotRunning, Stage::Releasing,
                         "runtime is not accepting shutdown calls"};
    }
    return call_backend(*state, *method, arguments, next_operation_id(*state));
}

Result<Value> invoke_context_erased(const EntryState* context,
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments) {
    const auto state = context ? context->owner : nullptr;
    if (!state) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    std::uint64_t operation;
    std::shared_ptr<ScopeState> operation_scope;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!method || method->owner.lock() != state || !context || context->owner != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke,
                           "method or context belongs to another runtime");
        if (context->lane != method->lane)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Invoke,
                           "method requires its bound lane", 0, method->scope->id, method.get());
        if (method->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke,
                           "lane is closed", 0, method->scope->id, method.get());
        if (method->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke,
                           "current thread differs from lane owner", 0, method->scope->id, method.get());
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke,
                           "runtime is stopping", 0, method->scope->id, method.get());
        operation_scope = method->scope;
        if (closed(operation_scope))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Invoke,
                           "scope is closed", 0, operation_scope->id, method.get());
        operation = next_operation_id(*state);
        add_active(*state, operation_scope, method->scope, method->lane);
    }
    Operation lease{state, operation_scope, method->scope, method->lane};
    auto result = call_backend(*state, *method, arguments, operation);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        record_result(*state, *method, operation, operation_scope->id, result);
    }
    return result;
}

Result<Value> call_backend(RuntimeState& state, const BindingState& binding,
                           const std::vector<Value>& arguments, std::uint64_t operation) {
    Result<Value> result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend call failed"};
    try {
        if (binding.generation != current_generation(state))
            result = Error{ErrorCode::BindingExpired, Stage::Invoke,
                           "method binding generation is stale"};
        else
            result = state.backend->invoke(*binding.token, arguments);
        if (result && value_type(result.value()) != binding.spec.result) {
            result = Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                           "backend returned a value incompatible with the binding"};
        }
    } catch (const std::exception& exception) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
    } catch (...) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend threw an unknown C++ exception"};
    }
    if (!result) {
        auto error = std::move(result).error();
        error.operation_id = operation;
        error.stage = Stage::Invoke;
        error.target = method_target(binding.spec);
        error.lane = binding.lane->name;
        result = std::move(error);
    }
    return result;
}
void record_result(RuntimeState& state, const BindingState& binding,
                   std::uint64_t operation, std::uint64_t scope, const Result<Value>& result) noexcept {
    if (result) record(state, Stage::Invoke, operation, scope, {}, "call completed", &binding);
    else record(state, Stage::Invoke, operation, scope,
                result.error().code, result.error().message, &binding);
}
void record_result(RuntimeState& state, const FieldBindingState& binding,
                   std::uint64_t operation, std::uint64_t scope, const Result<Value>& result) noexcept {
    (void)binding;
    if (result) record(state, Stage::Invoke, operation, scope, {}, "field operation completed", nullptr);
    else record(state, Stage::Invoke, operation, scope,
                result.error().code, result.error().message, nullptr);
}
} // namespace detail
using namespace detail;

Result<std::shared_ptr<BindingState>> Runtime::bind_erased(
    const Scope& scope, const Lane& lane, MethodSpec spec) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Bind, "runtime is empty"};
    auto state = state_;
    auto scope_state = scope.state_;
    auto lane_state = lane.state_;
    std::uint64_t operation;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (scope.owner_.lock() != state || !scope_state || !lane_state || lane_state->owner.lock() != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Bind, "scope or lane belongs to another runtime");
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Bind, "runtime is stopping");
        if (closed(scope_state))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Bind, "scope is closed");
        if (lane_state->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Bind, "lane is closed");
        const auto contains_zero = [](const std::string& text) { return text.find('\0') != std::string::npos; };
        if (spec.name.owner.assembly.empty() || spec.name.owner.name.empty() || spec.name.name.empty() ||
            contains_zero(spec.name.owner.assembly) || contains_zero(spec.name.owner.name_space) ||
            contains_zero(spec.name.owner.name) || contains_zero(spec.name.name))
            return failure(*state, ErrorCode::InvalidArgument, Stage::Bind, "binding requires valid assembly, type and method names");
        operation = next_operation_id(*state);
        add_active(*state, scope_state, {}, lane_state);
    }
    Operation lease{state, scope_state, {}, lane_state};
    BindingGeneration generation = current_generation(*state);
    const std::string key = method_key(spec);
    emit_access(AccessDiagnosticStage::bind_begin, true, ErrorCode::InvalidArgument,
                operation, operation, state->id, generation.backend_generation,
                key, "method bind");
    Result<std::shared_ptr<const MethodToken>> token =
        resolve_method_token(state, key, generation, spec);
    // A resolver may discover a new image while binding. Retry once against
    // its new generation; never publish a token stamped with an older epoch.
    if (token && generation != current_generation(*state)) {
        generation = current_generation(*state);
        token = resolve_method_token(state, key, generation, spec);
    }
    if (token && generation != current_generation(*state))
        token = Error{ErrorCode::BindingExpired, Stage::Bind, "metadata changed during binding"};
    if (token) {
        emit_access(AccessDiagnosticStage::bind_commit, true, ErrorCode::InvalidArgument,
                    operation, operation, state->id, generation.backend_generation,
                    key, "method token ready");
    } else {
        emit_access(AccessDiagnosticStage::bind_failed, false, token.error().code,
                    operation, operation, state->id, generation.backend_generation,
                    key, token.error().message);
    }
    auto binding = std::make_shared<BindingState>();
    binding->spec = std::move(spec);
    binding->generation = generation;
    binding->lane = lane_state;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!token) return failure(*state, token.error().code, Stage::Bind, token.error().message, operation, scope_state->id, binding.get());
    if (!token.value()) return failure(*state, ErrorCode::BackendFailure, Stage::Bind, "backend returned an empty token", operation, scope_state->id, binding.get());
    if (state->phase != RuntimePhase::Running)
        return failure(*state, ErrorCode::NotRunning, Stage::Bind, "runtime stopped during binding", operation, scope_state->id, binding.get());
    if (closed(scope_state))
        return failure(*state, ErrorCode::ScopeClosed, Stage::Bind, "scope closed during binding", operation, scope_state->id, binding.get());
    if (lane_state->closed)
        return failure(*state, ErrorCode::LaneClosed, Stage::Bind, "lane closed during binding", operation, scope_state->id, binding.get());
    binding->owner = state;
    binding->scope = scope_state;
    binding->lane = lane_state;
    commit_method_token(state, key, generation, token.value());
    binding->token = std::move(token).value();
    record(*state, Stage::Bind, operation, scope_state->id, {}, binding->spec.name.name, binding.get());
    return binding;
}
Result<Value> Runtime::invoke_erased(const ExecutionContext& context,
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments, const Scope* scope) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    auto state = state_;
    std::uint64_t operation;
    std::shared_ptr<ScopeState> operation_scope;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (scope && (scope->owner_.lock() != state || !scope->state_))
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke, "operation scope belongs to another runtime");
        if (!method || method->owner.lock() != state || !context.state_ || context.state_->owner != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke, "method or context belongs to another runtime");
        if (method->generation != current_generation(*state))
            return failure(*state, ErrorCode::BindingExpired, Stage::Invoke,
                           "method binding generation is stale", 0, method->scope ? method->scope->id : 0);
        if (context.state_->lane != method->lane)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Invoke, "method requires its bound lane", 0, method->scope->id, method.get());
        if (method->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke, "lane is closed", 0, method->scope->id, method.get());
        if (method->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke, "current thread differs from lane owner", 0, method->scope->id, method.get());
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke, "runtime is stopping", 0, method->scope->id, method.get());
        operation_scope = scope ? scope->state_ : method->scope;
        if (closed(operation_scope) || closed(method->scope))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Invoke, "scope is closed", 0, operation_scope->id, method.get());
        operation = next_operation_id(*state);
        add_active(*state, operation_scope, method->scope, method->lane);
    }
    Operation lease{state, operation_scope, method->scope, method->lane};
    auto result = call_backend(*state, *method, arguments, operation);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        record_result(*state, *method, operation, operation_scope->id, result);
    }
    return result;
}
Result<Value> Runtime::invoke_instance_erased(const ExecutionContext& context,
    const std::shared_ptr<BindingState>& method, const ObjectToken& target,
    std::vector<Value> arguments) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    auto state = state_;
    std::uint64_t operation;
    std::shared_ptr<ScopeState> operation_scope;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!method || method->owner.lock() != state || !context.state_ || context.state_->owner != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke, "method or context belongs to another runtime");
        if (method->generation != current_generation(*state))
            return failure(*state, ErrorCode::BindingExpired, Stage::Invoke,
                           "method binding generation is stale", 0, method->scope ? method->scope->id : 0);
        if (context.state_->lane != method->lane)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Invoke, "method requires its bound lane", 0, method->scope->id, method.get());
        if (method->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke, "lane is closed", 0, method->scope->id, method.get());
        if (method->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke, "current thread differs from lane owner", 0, method->scope->id, method.get());
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke, "runtime is stopping", 0, method->scope->id, method.get());
        operation_scope = method->scope;
        if (closed(operation_scope))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Invoke, "scope is closed", 0, operation_scope->id, method.get());
        operation = next_operation_id(*state);
        add_active(*state, operation_scope, method->scope, method->lane);
    }
    Operation lease{state, operation_scope, method->scope, method->lane};
    Result<Value> result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend instance call failed"};
    try {
        result = state->backend->invoke_instance(*method->token, target, arguments);
        if (result && value_type(result.value()) != method->spec.result)
            result = Error{ErrorCode::SignatureMismatch, Stage::Invoke, "backend returned a value incompatible with the binding"};
    } catch (const std::exception& exception) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
    } catch (...) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend threw an unknown C++ exception"};
    }
    if (!result) {
        auto error = std::move(result).error();
        error.operation_id = operation;
        error.stage = Stage::Invoke;
        error.target = method_target(method->spec);
        error.lane = method->lane->name;
        result = std::move(error);
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        record_result(*state, *method, operation, operation_scope->id, result);
    }
    return result;
}
Result<std::shared_ptr<FieldBindingState>> Runtime::bind_field_erased(
    const Scope& scope, const Lane& lane, FieldSpec spec) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Bind, "runtime is empty"};
    auto state = state_;
    auto scope_state = scope.state_;
    auto lane_state = lane.state_;
    std::uint64_t operation;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (scope.owner_.lock() != state || !scope_state || !lane_state || lane_state->owner.lock() != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Bind, "scope or lane belongs to another runtime");
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Bind, "runtime is stopping");
        if (closed(scope_state))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Bind, "scope is closed");
        if (lane_state->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Bind, "lane is closed");
        const auto contains_zero = [](const std::string& text) { return text.find('\0') != std::string::npos; };
        if (spec.name.owner.assembly.empty() || spec.name.owner.name.empty() || spec.name.name.empty() ||
            contains_zero(spec.name.owner.assembly) || contains_zero(spec.name.owner.name_space) ||
            contains_zero(spec.name.owner.name) || contains_zero(spec.name.name))
            return failure(*state, ErrorCode::InvalidArgument, Stage::Bind, "field binding requires valid assembly, type and field names");
        operation = next_operation_id(*state);
        add_active(*state, scope_state, {}, lane_state);
    }
    Operation lease{state, scope_state, {}, lane_state};
    BindingGeneration generation = current_generation(*state);
    const std::string key = field_key(spec);
    emit_access(AccessDiagnosticStage::bind_begin, true, ErrorCode::InvalidArgument,
                operation, operation, state->id, generation.backend_generation,
                key, "field bind");
    Result<std::shared_ptr<const FieldToken>> token =
        resolve_field_token(state, key, generation, spec);
    // A resolver may discover a new image while binding. Retry once against
    // its new generation; never publish a token stamped with an older epoch.
    if (token && generation != current_generation(*state)) {
        generation = current_generation(*state);
        token = resolve_field_token(state, key, generation, spec);
    }
    if (token && generation != current_generation(*state))
        token = Error{ErrorCode::BindingExpired, Stage::Bind, "metadata changed during binding"};
    if (token) {
        emit_access(AccessDiagnosticStage::bind_commit, true, ErrorCode::InvalidArgument,
                    operation, operation, state->id, generation.backend_generation,
                    key, "field token ready");
    } else {
        emit_access(AccessDiagnosticStage::bind_failed, false, token.error().code,
                    operation, operation, state->id, generation.backend_generation,
                    key, token.error().message);
    }
    auto binding = std::make_shared<FieldBindingState>();
    binding->spec = std::move(spec);
    binding->generation = generation;
    binding->lane = lane_state;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!token) return failure(*state, token.error().code, Stage::Bind, token.error().message, operation, scope_state->id, nullptr);
    if (!token.value()) return failure(*state, ErrorCode::BackendFailure, Stage::Bind, "backend returned an empty field token", operation, scope_state->id, nullptr);
    if (state->phase != RuntimePhase::Running)
        return failure(*state, ErrorCode::NotRunning, Stage::Bind, "runtime stopped during field binding", operation, scope_state->id, nullptr);
    if (closed(scope_state))
        return failure(*state, ErrorCode::ScopeClosed, Stage::Bind, "scope closed during field binding", operation, scope_state->id, nullptr);
    if (lane_state->closed)
        return failure(*state, ErrorCode::LaneClosed, Stage::Bind, "lane closed during field binding", operation, scope_state->id, nullptr);
    binding->owner = state;
    binding->scope = scope_state;
    binding->lane = lane_state;
    commit_field_token(state, key, generation, token.value());
    binding->token = std::move(token).value();
    record(*state, Stage::Bind, operation, scope_state->id, {}, field_target(binding->spec), nullptr);
    return binding;
}
Result<Value> Runtime::read_field_erased(const ExecutionContext& context,
    const std::shared_ptr<FieldBindingState>& field, const ObjectToken* target) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    auto state = state_;
    const BindingGeneration live_generation = current_generation(*state);
    std::uint64_t operation;
    std::shared_ptr<ScopeState> operation_scope;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!field || field->owner.lock() != state || !context.state_ || context.state_->owner != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke, "field or context belongs to another runtime");
        if (field->generation != live_generation)
            return failure(*state, ErrorCode::BindingExpired, Stage::Invoke,
                           "field binding generation is stale", 0, field->scope ? field->scope->id : 0);
        if (context.state_->lane != field->lane)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Invoke, "field requires its bound lane", 0, field->scope->id, nullptr);
        if (field->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke, "lane is closed", 0, field->scope->id, nullptr);
        if (field->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke, "current thread differs from lane owner", 0, field->scope->id, nullptr);
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke, "runtime is stopping", 0, field->scope->id, nullptr);
        operation_scope = field->scope;
        if (closed(operation_scope))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Invoke, "scope is closed", 0, operation_scope->id, nullptr);
        operation = next_operation_id(*state);
        add_active(*state, operation_scope, field->scope, field->lane);
    }
    Operation lease{state, operation_scope, field->scope, field->lane};
    emit_access(AccessDiagnosticStage::read_begin, true, ErrorCode::InvalidArgument,
                operation, operation, state->id, live_generation.backend_generation,
                field_target(field->spec), target ? "instance read" : "static read");
    Result<Value> result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend field read failed"};
    try {
        result = target ? state->backend->read_field_instance(*field->token, *target)
                        : state->backend->read_field(*field->token);
        if (result && value_type(result.value()) != field->spec.value_type)
            result = Error{ErrorCode::SignatureMismatch, Stage::Invoke, "backend returned a value incompatible with the field binding"};
    } catch (const std::exception& exception) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
    } catch (...) {
        result = Error{ErrorCode::BackendFailure, Stage::Invoke, "backend field read threw a C++ exception"};
    }
    if (!result) {
        auto error = std::move(result).error();
        error.operation_id = operation;
        error.stage = Stage::Invoke;
        error.target = field_target(field->spec);
        error.lane = field->lane->name;
        result = std::move(error);
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        record_result(*state, *field, operation, operation_scope->id, result);
    }
    emit_access(result ? AccessDiagnosticStage::read_ok : AccessDiagnosticStage::read_failed,
                result.has_value(), result ? ErrorCode::InvalidArgument : result.error().code,
                operation, operation, state->id, live_generation.backend_generation,
                field_target(field->spec), result ? "read completed" : result.error().message);
    return result;
}
Result<void> Runtime::write_field_erased(const ExecutionContext& context,
    const std::shared_ptr<FieldBindingState>& field, const ObjectToken* target, Value value, WritePolicy policy) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Invoke, "runtime is empty"};
    auto state = state_;
    const BindingGeneration live_generation = current_generation(*state);
    std::uint64_t operation;
    std::shared_ptr<ScopeState> operation_scope;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!field || field->owner.lock() != state || !context.state_ || context.state_->owner != state)
            return failure(*state, ErrorCode::WrongRuntime, Stage::Invoke, "field or context belongs to another runtime");
        if (field->generation != live_generation)
            return failure(*state, ErrorCode::BindingExpired, Stage::Invoke,
                           "field binding generation is stale", 0, field->scope ? field->scope->id : 0);
        if (context.state_->lane != field->lane)
            return failure(*state, ErrorCode::InvalidArgument, Stage::Invoke, "field requires its bound lane", 0, field->scope->id, nullptr);
        if (field->lane->closed)
            return failure(*state, ErrorCode::LaneClosed, Stage::Invoke, "lane is closed", 0, field->scope->id, nullptr);
        if (field->lane->thread != std::this_thread::get_id())
            return failure(*state, ErrorCode::WrongThread, Stage::Invoke, "current thread differs from lane owner", 0, field->scope->id, nullptr);
        if (state->phase != RuntimePhase::Running)
            return failure(*state, ErrorCode::NotRunning, Stage::Invoke, "runtime is stopping", 0, field->scope->id, nullptr);
        operation_scope = field->scope;
        if (closed(operation_scope))
            return failure(*state, ErrorCode::ScopeClosed, Stage::Invoke, "scope is closed", 0, operation_scope->id, nullptr);
        operation = next_operation_id(*state);
        add_active(*state, operation_scope, field->scope, field->lane);
    }
    Operation lease{state, operation_scope, field->scope, field->lane};
    emit_access(AccessDiagnosticStage::write_begin, true, ErrorCode::InvalidArgument,
                operation, operation, state->id, live_generation.backend_generation,
                field_target(field->spec), target ? "instance write" : "static write");
    if (value_type(value) != field->spec.value_type) {
        Error error{ErrorCode::SignatureMismatch, Stage::Invoke,
                    "value differs from the bound field signature"};
        error.operation_id = operation;
        error.target = field_target(field->spec);
        error.lane = field->lane->name;
        emit_access(AccessDiagnosticStage::write_failed, false, error.code,
                    operation, operation, state->id, live_generation.backend_generation,
                    error.target, error.message);
        return error;
    }

    const Value requested = value;
    auto read = [&]() -> Result<Value> {
        try {
            Result<Value> observed = target
                ? state->backend->read_field_instance(*field->token, *target)
                : state->backend->read_field(*field->token);
            if (observed && value_type(observed.value()) != field->spec.value_type) {
                return Error{ErrorCode::SignatureMismatch, Stage::Invoke,
                             "backend returned a value incompatible with the field binding"};
            }
            return observed;
        } catch (const std::exception& exception) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
        } catch (...) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke,
                         "backend field read threw a C++ exception"};
        }
    };
    auto write = [&]() -> Result<void> {
        try {
            return target ? state->backend->write_field_instance(*field->token, *target, value)
                          : state->backend->write_field(*field->token, value);
        } catch (const std::exception& exception) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
        } catch (...) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke,
                         "backend field write threw a C++ exception"};
        }
    };

    Result<void> result = apply_write_policy(policy, requested, read, write);
    emit_access(AccessDiagnosticStage::write_verify, result.has_value(),
                result ? ErrorCode::InvalidArgument : result.error().code,
                operation, operation, state->id, live_generation.backend_generation,
                field_target(field->spec),
                result ? "read-back matched" : result.error().message);
    if (!result) {
        auto error = std::move(result).error();
        error.operation_id = operation;
        error.stage = Stage::Invoke;
        error.target = field_target(field->spec);
        error.lane = field->lane->name;
        result = std::move(error);
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (result) record(*state, Stage::Invoke, operation, operation_scope->id, {}, "field write completed", nullptr);
        else record(*state, Stage::Invoke, operation, operation_scope->id,
                    result.error().code, result.error().message, nullptr);
    }
    emit_access(result ? AccessDiagnosticStage::write_ok : AccessDiagnosticStage::write_failed,
                result.has_value(), result ? ErrorCode::InvalidArgument : result.error().code,
                operation, operation, state->id, live_generation.backend_generation,
                field_target(field->spec), result ? "write completed" : result.error().message);
    return result;
}
} // namespace monobridge
