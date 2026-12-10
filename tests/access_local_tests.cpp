#include <monobridge/AccessDiagnostics.hpp>
#include <monobridge/BindingRegistry.hpp>
#include <monobridge/WritePolicy.hpp>
#include <monobridge/hooks/HookSafeAccess.hpp>
#include <monobridge/runtime.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expression)                                                        \
    do {                                                                         \
        if (!(expression)) {                                                      \
            std::fprintf(stderr, "FAIL %s line %d: %s\n", __func__, __LINE__,     \
                         #expression);                                            \
            ++g_failures;                                                         \
        }                                                                        \
    } while (false)

template <class T>
T take(monobridge::Result<T> result) {
    if (!result) {
        std::fprintf(stderr, "unexpected result error: %s\n",
                     monobridge::error_code_name(result.error().code));
        std::exit(2);
    }
    return std::move(result).value();
}

using monobridge::Backend;
using monobridge::Error;
using monobridge::ErrorCode;
using monobridge::FieldKind;
using monobridge::FieldSpec;
using monobridge::FieldToken;
using monobridge::HookSafeAccessBackend;
using monobridge::HookSafeFieldBinding;
using monobridge::MethodSpec;
using monobridge::MethodToken;
using monobridge::ObjectRef;
using monobridge::Result;
using monobridge::Stage;
using monobridge::Value;
using monobridge::ValueType;
using monobridge::WeakRef;

struct Cell {
    Value value;
    std::uint32_t flags = 0;
};

struct AccessState {
    std::unordered_map<std::string, std::shared_ptr<Cell>> cells;
    std::atomic<std::uint64_t> generation{1};
    std::atomic<int> bind_calls{0};
    bool ambiguous = false;
    bool bind_failure = false;
    bool readonly = false;
    bool corrupt_write = false;
    bool write_failure = false;
    bool hook_safe_available = true;
    bool hook_safe_bind_failure = false;
    bool hook_safe_read_failure = false;
    bool hook_safe_write_failure = false;
};

std::string key_of(const FieldSpec& spec) {
    return monobridge::detail::field_target(spec) +
           (spec.kind == FieldKind::Static ? "|static" : "|instance");
}

Value default_value(ValueType type) {
    switch (type) {
        case ValueType::Boolean: return Value(false);
        case ValueType::Int32: return Value(std::int32_t{0});
        case ValueType::Int64: return Value(std::int64_t{0});
        case ValueType::Float32: return Value(0.0f);
        case ValueType::Float64: return Value(0.0);
        case ValueType::String: return Value(std::string{});
        case ValueType::Object: return Value(ObjectRef{});
        case ValueType::Void: break;
    }
    return Value(std::monostate{});
}

class SimpleFieldToken final : public FieldToken {
public:
    FieldSpec spec;
    std::uint64_t generation = 0;
};

class SimpleMethodToken final : public MethodToken {
public:
    MethodSpec spec;
};

class FakeHookSafeBackend final : public HookSafeAccessBackend {
public:
    explicit FakeHookSafeBackend(std::shared_ptr<AccessState> state)
        : state_(std::move(state)) {}

    Result<HookSafeFieldBinding> bind_field(const FieldSpec& spec) override {
        if (!state_->hook_safe_available) {
            return Error{ErrorCode::CapabilityUnavailable, Stage::Bind,
                         "hook-safe access disabled"};
        }
        if (state_->hook_safe_bind_failure) {
            return Error{ErrorCode::BindingNotFound, Stage::Bind, "hook-safe bind failed"};
        }
        if (spec.kind != FieldKind::Instance) {
            return Error{ErrorCode::UnsupportedValueType, Stage::Bind,
                         "hook-safe backend supports instance fields only"};
        }
        auto cell = state_->cells.find(key_of(spec));
        if (cell == state_->cells.end()) {
            return Error{ErrorCode::BindingNotFound, Stage::Bind, "field cell missing"};
        }
        HookSafeFieldBinding binding;
        binding.generation = state_->generation.load();
        binding.value_type = spec.value_type;
        binding.native_field = cell->second.get();
        auto token = std::make_shared<SimpleFieldToken>();
        token->spec = spec;
        token->generation = binding.generation;
        binding.token = std::move(token);
        return binding;
    }

    Result<std::int32_t> read_i32(const HookSafeFieldBinding& field, void* object) override {
        return read<std::int32_t>(field, object, ValueType::Int32);
    }
    Result<std::int64_t> read_i64(const HookSafeFieldBinding& field, void* object) override {
        return read<std::int64_t>(field, object, ValueType::Int64);
    }
    Result<float> read_f32(const HookSafeFieldBinding& field, void* object) override {
        return read<float>(field, object, ValueType::Float32);
    }
    Result<double> read_f64(const HookSafeFieldBinding& field, void* object) override {
        return read<double>(field, object, ValueType::Float64);
    }
    Result<void> write_i32(const HookSafeFieldBinding& field, void* object,
                           std::int32_t value) override {
        return write<std::int32_t>(field, object, value, ValueType::Int32);
    }
    Result<void> write_i64(const HookSafeFieldBinding& field, void* object,
                           std::int64_t value) override {
        return write<std::int64_t>(field, object, value, ValueType::Int64);
    }
    Result<void> write_f32(const HookSafeFieldBinding& field, void* object,
                           float value) override {
        return write<float>(field, object, value, ValueType::Float32);
    }
    Result<void> write_f64(const HookSafeFieldBinding& field, void* object,
                           double value) override {
        return write<double>(field, object, value, ValueType::Float64);
    }

private:
    Cell* cell_of(const HookSafeFieldBinding& field, void* object) const {
        if (!object || !field.native_field || field.value_type == ValueType::Void) return nullptr;
        return static_cast<Cell*>(field.native_field);
    }

    template <class T>
    Result<T> read(const HookSafeFieldBinding& field, void* object, ValueType expected) {
        Cell* cell = cell_of(field, object);
        if (!cell || field.value_type != expected) {
            return Error{ErrorCode::InvalidArgument, Stage::Invoke, "invalid hook-safe field"};
        }
        if (state_->hook_safe_read_failure) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke, "hook-safe read fault"};
        }
        if (!std::holds_alternative<T>(cell->value)) {
            return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "cell type mismatch"};
        }
        return std::get<T>(cell->value);
    }

    template <class T>
    Result<void> write(const HookSafeFieldBinding& field, void* object,
                       T value, ValueType expected) {
        Cell* cell = cell_of(field, object);
        if (!cell || field.value_type != expected) {
            return Error{ErrorCode::InvalidArgument, Stage::Invoke, "invalid hook-safe field"};
        }
        if (state_->hook_safe_write_failure) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke, "hook-safe write fault"};
        }
        cell->value = Value(value);
        return {};
    }

    std::shared_ptr<AccessState> state_;
};

class AccessBackend final : public Backend {
public:
    explicit AccessBackend(std::shared_ptr<AccessState> state) : state_(std::move(state)) {}
    Result<void> connect() override { return {}; }

    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec& spec) override {
        auto token = std::make_shared<SimpleMethodToken>();
        token->spec = spec;
        return std::shared_ptr<const MethodToken>(std::move(token));
    }

    Result<Value> invoke(const MethodToken&, const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "not used"};
    }
    Result<Value> invoke_instance(const MethodToken&, const monobridge::ObjectToken&,
                                  const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "not used"};
    }

    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec& spec) override {
        state_->bind_calls.fetch_add(1);
        if (state_->bind_failure) {
            return Error{ErrorCode::BindingNotFound, Stage::Bind, "fake bind failed"};
        }
        if (state_->ambiguous) {
            return Error{ErrorCode::AmbiguousBinding, Stage::Bind, "fake ambiguous field"};
        }
        auto key = key_of(spec);
        auto it = state_->cells.find(key);
        if (it == state_->cells.end()) {
            auto cell = std::make_shared<Cell>();
            cell->value = default_value(spec.value_type);
            cell->flags = state_->readonly ? 0x0020u : 0u;
            it = state_->cells.emplace(key, std::move(cell)).first;
        }
        auto token = std::make_shared<SimpleFieldToken>();
        token->spec = spec;
        token->generation = state_->generation.load();
        return std::shared_ptr<const FieldToken>(std::move(token));
    }

    Result<Value> read_field(const FieldToken& field) override {
        const auto* token = dynamic_cast<const SimpleFieldToken*>(&field);
        if (!token) return Error{ErrorCode::WrongRuntime, Stage::Invoke, "foreign token"};
        auto it = state_->cells.find(key_of(token->spec));
        if (it == state_->cells.end()) {
            return Error{ErrorCode::BindingNotFound, Stage::Invoke, "cell missing"};
        }
        if (monobridge::detail::value_type(it->second->value) != token->spec.value_type) {
            return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "cell type mismatch"};
        }
        return it->second->value;
    }

    Result<Value> read_field_instance(const FieldToken& field,
                                      const monobridge::ObjectToken&) override {
        return read_field(field);
    }

    Result<void> write_field(const FieldToken& field, const Value& value) override {
        const auto* token = dynamic_cast<const SimpleFieldToken*>(&field);
        if (!token) return Error{ErrorCode::WrongRuntime, Stage::Invoke, "foreign token"};
        auto it = state_->cells.find(key_of(token->spec));
        if (it == state_->cells.end()) {
            return Error{ErrorCode::BindingNotFound, Stage::Invoke, "cell missing"};
        }
        if ((it->second->flags & 0x0020u) != 0) {
            return Error{ErrorCode::ReadOnlyField, Stage::Invoke, "field is read-only"};
        }
        if (state_->write_failure) {
            return Error{ErrorCode::BackendFailure, Stage::Invoke, "fake write failure"};
        }
        it->second->value = state_->corrupt_write ? default_value(token->spec.value_type) : value;
        return {};
    }

    Result<void> write_field_instance(const FieldToken& field,
                                      const monobridge::ObjectToken&,
                                      const Value& value) override {
        return write_field(field, value);
    }

    Result<ObjectRef> retain_object(const Value&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "not used"};
    }
    Result<WeakRef> make_weak(const ObjectRef&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "not used"};
    }
    Result<ObjectRef> promote_weak(const WeakRef&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Object, "not used"};
    }
    std::uint64_t binding_generation() const noexcept override {
        return state_->generation.load();
    }
    bool stable_bindings() const noexcept override { return true; }
    Result<std::shared_ptr<HookSafeAccessBackend>> hook_safe_backend() override {
        if (!state_->hook_safe_available) {
            return Error{ErrorCode::CapabilityUnavailable, Stage::Invoke,
                         "backend has no hook-safe field access"};
        }
        return std::shared_ptr<HookSafeAccessBackend>(
            std::make_shared<FakeHookSafeBackend>(state_));
    }
    void disconnect() override {}

private:
    std::shared_ptr<AccessState> state_;
};

struct Fixture {
    std::shared_ptr<AccessState> state = std::make_shared<AccessState>();
    monobridge::Runtime runtime = take(monobridge::Runtime::connect(
        std::make_unique<AccessBackend>(state)));
    monobridge::Scope scope = take(runtime.create_scope());
    monobridge::Lane lane = take(runtime.create_lane("access-test"));

    monobridge::ExecutionContext context() { return take(runtime.enter(lane)); }
};

FieldSpec int_field(const char* name = "Value") {
    return FieldSpec{{{"Fixture", "Tests", "Type"}, name},
                     ValueType::Int32, FieldKind::Instance};
}

FieldSpec float_field(const char* name = "Value") {
    return FieldSpec{{{"Fixture", "Tests", "Type"}, name},
                     ValueType::Float32, FieldKind::Instance};
}

void test_write_policy_unit() {
    std::function<Result<Value>()> good_read = [] { return Value(std::int32_t{42}); };
    std::function<Result<void>()> good_write = [] { return Result<void>(); };
    monobridge::WritePolicy verify;
    CHECK(monobridge::apply_write_policy(verify, Value(std::int32_t{42}), good_read, good_write));

    std::function<Result<Value>()> bad_read = [] { return Value(std::int32_t{7}); };
    Result<void> mismatch = monobridge::apply_write_policy(
        verify, Value(std::int32_t{42}), bad_read, good_write);
    CHECK(!mismatch);
    CHECK(mismatch.error().code == ErrorCode::VerificationFailed);

    monobridge::WritePolicy compare;
    compare.verify = false;
    compare.check_expected_old = true;
    compare.expected_old = Value(std::int32_t{1});
    Result<void> old_mismatch = monobridge::apply_write_policy(
        compare, Value(std::int32_t{2}), good_read, good_write);
    CHECK(!old_mismatch);
    CHECK(old_mismatch.error().code == ErrorCode::VerificationFailed);

    compare.expected_old = Value(std::int32_t{42});
    CHECK(monobridge::apply_write_policy(compare, Value(std::int32_t{2}), good_read, good_write));
}

void test_binding_cache_and_generation() {
    Fixture fixture;
    auto field = take(fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field().name));
    auto context = fixture.context();
    CHECK(take(fixture.runtime.read_field(context, field)) == 0);

    auto field2 = take(fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field().name));
    CHECK(fixture.state->bind_calls.load() == 1);
    CHECK(fixture.runtime.snapshot().instance_id != 0);

    fixture.state->generation.fetch_add(1);
    Result<std::int32_t> expired = fixture.runtime.read_field(context, field);
    CHECK(!expired);
    CHECK(expired.error().code == ErrorCode::BindingExpired);

    auto refreshed = take(fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field().name));
    CHECK(fixture.state->bind_calls.load() == 2);
    CHECK(take(fixture.runtime.read_field(context, refreshed)) == 0);
}

void test_bind_failures() {
    Fixture fixture;
    fixture.state->bind_failure = true;
    Result<monobridge::Field<std::int32_t>> failed = fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field().name);
    CHECK(!failed);
    CHECK(failed.error().code == ErrorCode::BindingNotFound);

    fixture.state->bind_failure = false;
    fixture.state->ambiguous = true;
    Result<monobridge::Field<std::int32_t>> ambiguous = fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field("Ambiguous").name);
    CHECK(!ambiguous);
    CHECK(ambiguous.error().code == ErrorCode::AmbiguousBinding);

    fixture.state->ambiguous = false;
    fixture.state->readonly = true;
    auto readonly = take(fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field("ReadOnly").name));
    auto context = fixture.context();
    Result<void> write = fixture.runtime.write_field(context, readonly, std::int32_t{9});
    CHECK(!write);
    CHECK(write.error().code == ErrorCode::ReadOnlyField);
}

void test_write_verification() {
    Fixture fixture;
    auto field = take(fixture.runtime.bind_field<std::int32_t>(
        fixture.scope, fixture.lane, int_field().name));
    auto context = fixture.context();
    CHECK(fixture.runtime.write_field(context, field, std::int32_t{42}));
    CHECK(take(fixture.runtime.read_field(context, field)) == 42);

    fixture.state->corrupt_write = true;
    Result<void> failed = fixture.runtime.write_field(context, field, std::int32_t{99}, monobridge::WritePolicy{});
    CHECK(!failed);
    CHECK(failed.error().code == ErrorCode::VerificationFailed);

    fixture.state->corrupt_write = false;
    fixture.state->write_failure = true;
    Result<void> backend_failed = fixture.runtime.write_field(context, field, std::int32_t{7});
    CHECK(!backend_failed);
    CHECK(backend_failed.error().code == ErrorCode::BackendFailure);
}

void test_diagnostics_memory_and_file() {
    monobridge::MemoryAccessDiagnosticSink sink(64);
    monobridge::set_access_diagnostic_sink(&sink);
    {
        Fixture fixture;
        auto field = take(fixture.runtime.bind_field<std::int32_t>(
            fixture.scope, fixture.lane, int_field().name));
        auto context = fixture.context();
        CHECK(fixture.runtime.write_field(context, field, std::int32_t{11}));
        CHECK(take(fixture.runtime.read_field(context, field)) == 11);
    }
    monobridge::set_access_diagnostic_sink(nullptr);

    auto records = sink.snapshot();
    CHECK(!records.empty());
    bool saw_write_ok = false;
    bool saw_read_ok = false;
    for (const auto& record : records) {
        saw_write_ok = saw_write_ok || record.stage == monobridge::AccessDiagnosticStage::write_ok;
        saw_read_ok = saw_read_ok || record.stage == monobridge::AccessDiagnosticStage::read_ok;
        CHECK(record.runtime_id != 0 || record.trace_id != 0);
    }
    CHECK(saw_write_ok);
    CHECK(saw_read_ok);

    const char* path = "monobridge-access-local-tests.log";
    std::remove(path);
    {
        monobridge::FileAccessDiagnosticSink file_sink(path);
        CHECK(file_sink.opened());
        monobridge::set_access_diagnostic_sink(&file_sink);
        Fixture fixture;
        auto field = take(fixture.runtime.bind_field<std::int32_t>(
            fixture.scope, fixture.lane, int_field().name));
        auto context = fixture.context();
        CHECK(fixture.runtime.write_field(context, field, std::int32_t{13}));
        monobridge::set_access_diagnostic_sink(nullptr);
    }
    FILE* file = nullptr;
    fopen_s(&file, path, "rb");
    CHECK(file != nullptr);
    if (file) {
        char buffer[2048]{};
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer) - 1, file);
        buffer[read] = '\0';
        std::fclose(file);
        CHECK(std::strstr(buffer, "stage=write_ok") != nullptr);
    }
    std::remove(path);
}

void test_hook_safe_access() {
    auto state = std::make_shared<AccessState>();
    auto backend = std::make_unique<AccessBackend>(state);
    auto field_spec = int_field();
    (void)backend->bind_field(field_spec);
    monobridge::hooks::HookSafeAccess accessor =
        take(monobridge::hooks::make_hook_safe_access(*backend, field_spec));
    CHECK(accessor.valid());
    CHECK(accessor.generation() == 1);
    void* object = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
    CHECK(take(accessor.read_i32(object)) == 0);
    CHECK(accessor.write_i32(object, std::int32_t{77}));
    CHECK(take(accessor.read_i32(object)) == 77);

    auto wrong = accessor.read_f32(object);
    CHECK(!wrong);
    CHECK(wrong.error().code == ErrorCode::SignatureMismatch);
    Result<std::int32_t> null_target = accessor.read_i32(nullptr);
    CHECK(!null_target);
    CHECK(null_target.error().code == ErrorCode::InvalidArgument);

    state->hook_safe_read_failure = true;
    Result<std::int32_t> read_fault = accessor.read_i32(object);
    CHECK(!read_fault);
    CHECK(read_fault.error().code == ErrorCode::BackendFailure);
    state->hook_safe_read_failure = false;

    state->hook_safe_write_failure = true;
    Result<void> write_fault = accessor.write_i32(object, std::int32_t{1});
    CHECK(!write_fault);
    CHECK(write_fault.error().code == ErrorCode::BackendFailure);
    state->hook_safe_write_failure = false;
    CHECK(take(accessor.read_i32(object)) == 77);
}

void test_hook_safe_unsupported_paths() {
    auto state = std::make_shared<AccessState>();
    auto backend = std::make_unique<AccessBackend>(state);
    auto string_field = FieldSpec{{{"Fixture", "Tests", "Type"}, "Text"},
                                  ValueType::String, FieldKind::Instance};
    Result<monobridge::hooks::HookSafeAccess> unsupported =
        monobridge::hooks::make_hook_safe_access(*backend, string_field);
    CHECK(!unsupported);
    CHECK(unsupported.error().code == ErrorCode::UnsupportedValueType);

    auto int_spec = int_field();
    (void)backend->bind_field(int_spec);
    state->hook_safe_available = false;
    Result<monobridge::hooks::HookSafeAccess> no_capability =
        monobridge::hooks::make_hook_safe_access(*backend, int_spec);
    CHECK(!no_capability);
    CHECK(no_capability.error().code == ErrorCode::CapabilityUnavailable);

    state->hook_safe_available = true;
    state->hook_safe_bind_failure = true;
    Result<monobridge::hooks::HookSafeAccess> bind_failed =
        monobridge::hooks::make_hook_safe_access(*backend, int_spec);
    CHECK(!bind_failed);
    CHECK(bind_failed.error().code == ErrorCode::BindingNotFound);
}

void test_registry_concurrency() {
    monobridge::BindingRegistry registry;
    monobridge::BindingGeneration generation{9, 3};
    std::atomic<int> bind_calls{0};
    std::vector<std::thread> threads;
    std::vector<Result<std::shared_ptr<const FieldToken>>> results(4,
        Error{ErrorCode::BackendFailure, Stage::Bind, "not run"});
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i] {
            results[static_cast<std::size_t>(i)] = registry.resolve_field(
                "Assembly/Type.Field|kind=instance|type=8", generation, [&] {
                    bind_calls.fetch_add(1);
                    auto token = std::make_shared<SimpleFieldToken>();
                    return Result<std::shared_ptr<const FieldToken>>(
                        std::shared_ptr<const FieldToken>(std::move(token)));
                });
        });
    }
    for (auto& thread : threads) thread.join();
    for (const auto& result : results) CHECK(result);
    CHECK(registry.size() == 1);
    CHECK(bind_calls.load() >= 1);
    auto stats = registry.stats();
    CHECK(stats.field_commits >= 1);
    CHECK(stats.field_hits + stats.field_misses + stats.field_stale >= 4);
}

void test_registry_runtime_expiry() {
    monobridge::BindingRegistry registry;
    monobridge::BindingGeneration first{1, 1};
    auto bind = [] {
        auto token = std::make_shared<SimpleFieldToken>();
        return Result<std::shared_ptr<const FieldToken>>(
            std::shared_ptr<const FieldToken>(std::move(token)));
    };
    CHECK(registry.resolve_field("key", first, bind));
    CHECK(registry.size() == 1);
    registry.expire_runtime(2);
    CHECK(registry.size() == 1);
    registry.expire_runtime(1);
    CHECK(registry.size() == 0);
}

} // namespace

int main() {
    test_write_policy_unit();
    test_binding_cache_and_generation();
    test_bind_failures();
    test_write_verification();
    test_diagnostics_memory_and_file();
    test_hook_safe_access();
    test_hook_safe_unsupported_paths();
    test_registry_concurrency();
    test_registry_runtime_expiry();
    if (g_failures != 0) {
        std::fprintf(stderr, "access local tests failed: %d\n", g_failures);
        return 1;
    }
    std::printf("access local tests passed\n");
    return 0;
}
