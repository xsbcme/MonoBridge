#pragma once
#include <monobridge/runtime.hpp>
#include <atomic>
#include <functional>
#include <limits>
#include <stdexcept>

namespace counter_sample {
using namespace monobridge;
struct State {
    std::atomic<std::int32_t> counter{0};
    std::atomic<int> connections{0};
    std::atomic<int> calls{0};
    std::atomic<int> disconnections{0};
    bool fail_connect = false;
    std::function<void()> on_bind;
    std::function<void()> on_invoke;
};
inline MethodName name(std::string method) {
    return {{"CounterSample", "Sample", "Counter"}, std::move(method)};
}
struct Token final : MethodToken {
    std::shared_ptr<State> owner;
    std::string method;
};
class CounterBackend final : public Backend {
public:
    explicit CounterBackend(std::shared_ptr<State> state) : state_(std::move(state)) {}
    Result<void> connect() override {
        ++state_->connections;
        if (state_->fail_connect) return Error{ErrorCode::BackendUnavailable, Stage::Connect, "counter unavailable"};
        return {};
    }
    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec& spec) override {
        if (state_->on_bind) state_->on_bind();
        if (spec.name.owner.assembly != "CounterSample" || spec.name.owner.name_space != "Sample" ||
            spec.name.owner.name != "Counter")
            return Error{ErrorCode::BindingNotFound, Stage::Bind, "counter type unavailable"};
        const auto& method = spec.name.name;
        ValueType result = ValueType::Int32;
        std::vector<ValueType> parameters;
        if (method == "Add") parameters = {ValueType::Int32};
        else if (method == "Reset") result = ValueType::Void;
        else if (method == "False") result = ValueType::Boolean;
        else if (method == "Echo") { result = ValueType::String; parameters = {ValueType::String}; }
        else if (method != "Read" && method != "Failure" && method != "Mismatch")
            return Error{ErrorCode::BindingNotFound, Stage::Bind, "counter method unavailable"};
        if (result != spec.result || parameters != spec.parameters)
            return Error{ErrorCode::SignatureMismatch, Stage::Bind, "counter signature mismatch"};
        auto token = std::make_shared<Token>();
        token->owner = state_;
        token->method = method;
        return std::shared_ptr<const MethodToken>(std::move(token));
    }
    Result<Value> invoke(const MethodToken& raw, const std::vector<Value>& arguments) override {
        const auto* token = dynamic_cast<const Token*>(&raw);
        if (!token || token->owner != state_)
            return Error{ErrorCode::WrongRuntime, Stage::Invoke, "foreign counter token"};
        ++state_->calls;
        if (state_->on_invoke) state_->on_invoke();
        if (token->method == "Add") {
            const auto amount = std::get<std::int32_t>(arguments.at(0));
            auto current = state_->counter.load();
            for (;;) {
                const auto updated = static_cast<std::int64_t>(current) + amount;
                if (updated < (std::numeric_limits<std::int32_t>::min)() ||
                    updated > (std::numeric_limits<std::int32_t>::max)()) {
                    return Error{ErrorCode::InvalidArgument, Stage::Invoke, "counter addition exceeds Int32 range"};
                }
                const auto value = static_cast<std::int32_t>(updated);
                if (state_->counter.compare_exchange_weak(current, value)) return Value(value);
            }
        }
        if (token->method == "Reset") { state_->counter = 0; return Value(std::monostate{}); }
        if (token->method == "False" || token->method == "Mismatch") return Value(false);
        if (token->method == "Echo") return arguments.at(0);
        if (token->method == "Failure") throw std::runtime_error("counter call failed");
        return Value(state_->counter.load());
    }
    Result<Value> invoke_instance(const MethodToken&, const ObjectToken&,
                                  const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "counter backend has no instance methods"};
    }
    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Bind, "counter backend has no fields"};
    }
    Result<Value> read_field(const FieldToken&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "counter backend has no fields"};
    }
    Result<Value> read_field_instance(const FieldToken&, const ObjectToken&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "counter backend has no fields"};
    }
    Result<void> write_field(const FieldToken&, const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "counter backend has no fields"};
    }
    Result<void> write_field_instance(const FieldToken&, const ObjectToken&, const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "counter backend has no fields"};
    }
    Result<ObjectRef> retain_object(const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "counter backend has no objects"};
    }
    Result<WeakRef> make_weak(const ObjectRef&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "counter backend has no objects"};
    }
    Result<ObjectRef> promote_weak(const WeakRef&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "counter backend has no objects"};
    }
    void disconnect() override { ++state_->disconnections; }
private:
    std::shared_ptr<State> state_;
};
inline std::unique_ptr<Backend> backend(std::shared_ptr<State> state = std::make_shared<State>()) {
    return std::make_unique<CounterBackend>(std::move(state));
}
} // namespace counter_sample
