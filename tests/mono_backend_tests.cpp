#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>

#include <array>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <atomic>
#include <future>
#include <thread>
#include <utility>

using namespace monobridge;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template <class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result); CHECK(result.error().code == expected);
}
namespace {
struct Type { int code; bool byref = false; };
struct Method {
    std::string name;
    Type result;
    std::vector<Type> arguments;
    std::uint32_t flags = 0x10;
    std::uint32_t token = 0x06000001;
    std::uint32_t convention = 0;
    std::uint32_t implementation = 0;
};
struct Object {
    Type type;
    std::array<unsigned char, 8> data{};
    std::vector<std::uint16_t> text;
};
struct Image { std::string name; };
struct Fake {
    std::string missing;
    int domain_marker = 0;
    void* current = nullptr;
    bool no_domain = false;
    bool fail_attach = false;
    bool fail_switch = false;
    bool fail_root = false;
    int fail_root_call = 0;
    int root_calls = 0;
    bool fail_array_address = false;
    bool missing_generic_table = false;
    bool invalid_generic_rows = false;
    bool enumeration_throws = false;
    int fail_target_call = 0;
    int target_calls = 0;
    bool null_result = false;
    bool wrong_result = false;
    bool throws_managed = false;
    bool formatting_throws = false;
    bool invalid_utf16 = false;
    int attaches = 0;
    int detaches = 0;
    std::thread::id attach_thread;
    std::thread::id free_thread;
    int switches = 0;
    int calls = 0;
    int unbox_calls = 0;
    int field_reads = 0;
    int field_writes = 0;
    int weak_calls = 0;
    bool fail_weak = false;
    bool collect_weak = false;
    bool instance_expected = false;
    bool fail_field = false;
    bool read_only_field = false;
    int null_field_writes = 0;
    void* last_argument = nullptr;
    std::uint32_t next_root = 1;
    std::map<std::uint32_t, Object*> roots;
    std::map<std::uint32_t, Object*> weak;
    std::vector<std::unique_ptr<Object>> objects;
    std::vector<Method> methods;
    std::vector<std::uint32_t> generic_owners;
    struct Field {
        std::string name;
        Type type;
        std::uint32_t flags = 0;       // 0x10 = static
        std::array<unsigned char, 8> data{};
        Object* object_data = nullptr; // reference-typed field storage
    };
    std::vector<Field> fields;
    Type owner_type{0x12};
    int domain_class = 0;
    int current_domain_method = 0;
    int assemblies_method = 0;
    std::vector<Image> images;
    std::vector<void*> reflection_elements;
    static Fake* active;
    Fake() { active = this; }
    Object* make(int type) {
        auto object = std::make_unique<Object>(); object->type.code = type;
        auto* pointer = object.get(); objects.push_back(std::move(object)); return pointer;
    }
    static void* get_root_domain() { return active->no_domain ? nullptr : &active->domain_marker; }
    static void* domain_get() { return active->current; }
    static int domain_set(void* domain, int) {
        if (active->fail_switch) return 0;
        ++active->switches; active->current = domain; return 1;
    }
    static void* thread_attach(void* domain) {
        if (active->fail_attach) return nullptr;
        ++active->attaches; active->attach_thread = std::this_thread::get_id();
        active->current = domain; return &active->domain_marker;
    }
    static void thread_detach(void*) { ++active->detaches; active->current = nullptr; }
    static void* image_loaded(const char* name) { return std::strcmp(name, "Fixture") == 0 ? active : nullptr; }
    static void* get_corlib() { return active; }
    static void* class_get_method_from_name(void* klass, const char* name, int parameters) {
        CHECK(klass == &active->domain_class && parameters == 0);
        if (std::strcmp(name, "get_CurrentDomain") == 0) return &active->current_domain_method;
        if (std::strcmp(name, "GetAssemblies") == 0) return &active->assemblies_method;
        return nullptr;
    }
    static void* reflection_assembly_get_assembly(void* reflection) { return reflection; }
    static void* assembly_get_image(void* assembly) { return assembly; }
    static const char* image_get_name(void* image) { return static_cast<Image*>(image)->name.c_str(); }
    static std::uintptr_t array_length(void* array) {
        CHECK(array != nullptr);
        return active->reflection_elements.size();
    }
    static char* array_addr_with_size(void* array, int size, std::uintptr_t index) {
        CHECK(array != nullptr && size == sizeof(void*));
        if (active->fail_array_address) return nullptr;
        return reinterpret_cast<char*>(&active->reflection_elements.at(index));
    }
    static void* class_from_name(void*, const char* space, const char* name) {
        if (std::strcmp(space, "System") == 0 && std::strcmp(name, "AppDomain") == 0) return &active->domain_class;
        return std::strcmp(space, "Tests") == 0 && std::strcmp(name, "Bridge") == 0 ? &active->owner_type : nullptr;
    }
    static void* class_get_methods(void*, void** iterator) {
        const auto index = reinterpret_cast<std::uintptr_t>(*iterator);
        if (index >= active->methods.size()) return nullptr;
        *iterator = reinterpret_cast<void*>(index + 1); return &active->methods[index];
    }
    static const char* method_get_name(void* method) { return static_cast<Method*>(method)->name.c_str(); }
    static std::uint32_t method_get_flags(void* method, std::uint32_t* implementation) {
        *implementation = static_cast<Method*>(method)->implementation;
        return static_cast<Method*>(method)->flags;
    }
    static std::uint32_t method_get_token(void* method) { return static_cast<Method*>(method)->token; }
    static void* image_get_table_info(void*, int table) {
        CHECK(table == 0x2a);
        return active->missing_generic_table ? nullptr : active;
    }
    static int table_info_get_rows(void*) {
        return active->invalid_generic_rows ? -1 : static_cast<int>(active->generic_owners.size());
    }
    static std::uint32_t metadata_decode_row_col(void*, int row, unsigned int column) {
        CHECK(column == 2); return active->generic_owners.at(static_cast<std::size_t>(row));
    }
    static void* method_signature(void* method) { return method; }
    static std::uint32_t signature_get_param_count(void* method) {
        return static_cast<std::uint32_t>(static_cast<Method*>(method)->arguments.size());
    }
    static std::uint32_t signature_get_call_conv(void* method) { return static_cast<Method*>(method)->convention; }
    static void* signature_get_params(void* method, void** iterator) {
        auto& arguments = static_cast<Method*>(method)->arguments;
        const auto index = reinterpret_cast<std::uintptr_t>(*iterator);
        if (index >= arguments.size()) return nullptr;
        *iterator = reinterpret_cast<void*>(index + 1); return &arguments[index];
    }
    static void* signature_get_return_type(void* method) { return &static_cast<Method*>(method)->result; }
    static int type_is_byref(void* type) { return static_cast<Type*>(type)->byref ? 1 : 0; }
    static int type_get_type(void* type) { return static_cast<Type*>(type)->code; }
    static void* runtime_invoke(void* raw, void* instance, void** arguments, void** exception) {
        if (raw == &active->current_domain_method) {
            CHECK(instance == nullptr);
            *exception = nullptr;
            return active->make(0x12);
        }
        if (raw == &active->assemblies_method) {
            CHECK(instance != nullptr);
            *exception = active->enumeration_throws ? active->make(0x12) : nullptr;
            return active->enumeration_throws ? nullptr : active->make(0x12);
        }
        auto& method = *static_cast<Method*>(raw);
        // Static methods require a null instance; instance methods require non-null.
        const bool is_static = (method.flags & 0x10) != 0;
        CHECK(is_static ? instance == nullptr : instance != nullptr);
        ++active->calls;
        active->last_argument = arguments && !method.arguments.empty() ? arguments[0] : nullptr;
        *exception = nullptr;
        if (active->throws_managed) { *exception = active->make(0x12); return nullptr; }
        if (active->null_result || method.result.code == 0x01) return nullptr;
        auto* result = active->make(active->wrong_result ? 0x02 : method.result.code);
        if (method.result.code == 0x0e) {
            if (active->invalid_utf16) result->text = {0xd800};
            else if (arguments) {
                auto* text = static_cast<Object*>(arguments[0]);
                bool rooted = false;
                for (const auto& root : active->roots) if (root.second == text) rooted = true;
                CHECK(rooted);
                result->text = text->text;
            }
        } else if (arguments && !method.arguments.empty()) {
            std::size_t size = 0;
            switch (method.result.code) {
            case 0x02: size = 1; break;
            case 0x08: case 0x0c: size = 4; break;
            case 0x0a: case 0x0d: size = 8; break;
            default: break;
            }
            std::memcpy(result->data.data(), arguments[0], size);
        }
        return result;
    }
    static void* object_unbox(void* object) {
        auto* boxed = static_cast<Object*>(object);
        // Mono asserts for reference types here; mirror that contract so fake
        // object-return tests cannot hide an invalid native API call.
        CHECK(boxed->type.code == 0x02 || boxed->type.code == 0x08 ||
              boxed->type.code == 0x0a || boxed->type.code == 0x0c ||
              boxed->type.code == 0x0d);
        ++active->unbox_calls;
        return boxed->data.data();
    }
    static void* object_get_class(void* object) { return &static_cast<Object*>(object)->type; }
    static void* class_get_type(void* type) { return type; }
    static const char* class_get_name(void*) { return "FixtureException"; }
    static const char* class_get_namespace(void*) { return "Tests"; }
    static std::uint32_t gchandle_new(void* object, int pinned) {
        CHECK(pinned == 0 || pinned == 1);
        ++active->root_calls;
        if (active->fail_root || active->root_calls == active->fail_root_call) return 0;
        const auto id = active->next_root++; active->roots[id] = static_cast<Object*>(object); return id;
    }
    static std::uint32_t gchandle_new_weakref(void* object, int) {
        ++active->weak_calls;
        if (active->fail_weak) return 0;
        const auto id = active->next_root++; active->weak[id] = static_cast<Object*>(object); return id;
    }
    static void* gchandle_get_target(std::uint32_t handle) {
        ++active->target_calls;
        if (active->target_calls == active->fail_target_call) return nullptr;
        auto strong = active->roots.find(handle);
        if (strong != active->roots.end()) return strong->second;
        auto weak = active->weak.find(handle);
        if (weak != active->weak.end()) {
            // A collected weak target is reported as null; the handle entry itself
            // remains until explicitly freed (matching Mono's weakref semantics).
            if (active->collect_weak) return nullptr;
            return weak->second;
        }
        return nullptr;
    }
    static void gchandle_free(std::uint32_t handle) {
        active->free_thread = std::this_thread::get_id();
        if (active->roots.erase(handle) == 1) return;
        CHECK(active->weak.erase(handle) == 1);
    }
    static void* string_new_utf16(void*, const std::uint16_t* data, std::int32_t size) {
        auto* object = active->make(0x0e); object->text.assign(data, data + size); return object;
    }
    static int string_length(void* object) { return static_cast<int>(static_cast<Object*>(object)->text.size()); }
    static std::uint16_t* string_chars(void* object) { return static_cast<Object*>(object)->text.data(); }
    static void* object_to_string(void*, void** exception) {
        if (active->formatting_throws) { *exception = active->make(0x12); return nullptr; }
        *exception = nullptr;
        auto* text = active->make(0x0e); text->text = {'f','i','x','t','u','r','e',' ','f','a','i','l','e','d'}; return text;
    }
    static Field* find_field(void* klass, const char* name) {
        CHECK(klass == &active->owner_type || klass == static_cast<void*>(&active->domain_class));
        for (auto& field : active->fields)
            if (field.name == name) return &field;
        return nullptr;
    }
    static void* class_get_field_from_name(void* klass, const char* name) { return find_field(klass, name); }
    static std::uint32_t field_get_flags(void* field) { return static_cast<Field*>(field)->flags; }
    static std::uint32_t field_get_offset(void* field) { (void)field; return 0; }
    static void* field_get_type(void* field) { return &static_cast<Field*>(field)->type; }
    static void* field_get_parent(void* field) { (void)field; return &active->owner_type; }
    static void* class_vtable(void*, void*) { return &active->owner_type; }
    static void field_get_value(void* object, void* field, void* value) {
        ++active->field_reads;
        (void)object;
        std::memcpy(value, static_cast<Field*>(field)->data.data(), static_cast<Field*>(field)->data.size());
    }
    static void field_set_value(void* object, void* field, void* value) {
        ++active->field_writes;
        if (!object) { ++active->null_field_writes; return; }
        if (active->read_only_field) return;
        std::memcpy(static_cast<Field*>(field)->data.data(), value, static_cast<Field*>(field)->data.size());
    }
    static void* field_get_value_object(void*, void* field, void*) {
        ++active->field_reads;
        return static_cast<Field*>(field)->object_data;
    }
    static void field_static_get_value(void*, void* field, void* value) {
        ++active->field_reads;
        std::memcpy(value, static_cast<Field*>(field)->data.data(), static_cast<Field*>(field)->data.size());
    }
    static void field_static_set_value(void*, void* field, void* value) {
        ++active->field_writes;
        if (active->read_only_field) return;
        std::memcpy(static_cast<Field*>(field)->data.data(), value, static_cast<Field*>(field)->data.size());
    }
    static void* value_box(void*, void*, void*) { return nullptr; }
};
Fake* Fake::active = nullptr;
struct Symbols final : SymbolSource {
    explicit Symbols(Fake& fixture) : fixture_(fixture) {}
    void* find(const char* name) const noexcept override {
        if (fixture_.missing == name) return nullptr;
#define SYMBOL(member) if (std::strcmp(name, "mono_" #member) == 0) return reinterpret_cast<void*>(&Fake::member);
        SYMBOL(get_root_domain) SYMBOL(domain_get) SYMBOL(domain_set)
        SYMBOL(thread_attach) SYMBOL(thread_detach) SYMBOL(image_loaded)
        SYMBOL(get_corlib) SYMBOL(class_get_method_from_name) SYMBOL(reflection_assembly_get_assembly)
        SYMBOL(assembly_get_image) SYMBOL(image_get_name) SYMBOL(array_length) SYMBOL(array_addr_with_size)
        SYMBOL(class_from_name) SYMBOL(class_get_methods) SYMBOL(method_get_name)
        SYMBOL(method_get_flags) SYMBOL(method_get_token) SYMBOL(image_get_table_info)
        SYMBOL(table_info_get_rows) SYMBOL(metadata_decode_row_col) SYMBOL(method_signature)
        SYMBOL(signature_get_param_count) SYMBOL(signature_get_call_conv) SYMBOL(signature_get_params)
        SYMBOL(signature_get_return_type) SYMBOL(type_is_byref) SYMBOL(type_get_type)
        SYMBOL(runtime_invoke) SYMBOL(object_unbox) SYMBOL(object_get_class)
        SYMBOL(class_get_type) SYMBOL(class_get_name) SYMBOL(class_get_namespace)
        SYMBOL(gchandle_new) SYMBOL(gchandle_get_target) SYMBOL(gchandle_free)
        SYMBOL(gchandle_new_weakref)
        SYMBOL(string_new_utf16) SYMBOL(string_length) SYMBOL(string_chars) SYMBOL(object_to_string)
        SYMBOL(class_get_field_from_name) SYMBOL(field_get_flags) SYMBOL(field_get_offset)
        SYMBOL(field_get_type) SYMBOL(field_get_parent) SYMBOL(class_vtable)
        SYMBOL(field_get_value) SYMBOL(field_set_value) SYMBOL(field_get_value_object)
        SYMBOL(field_static_get_value) SYMBOL(field_static_set_value) SYMBOL(value_box)
#undef SYMBOL
        return nullptr;
    }
    Fake& fixture_;
};
MethodName name() { return {{"Fixture", "Tests", "Bridge"}, "Echo"}; }
MonoOptions options_for(Fake& fake) {
    MonoOptions options;
    options.symbols = std::make_shared<Symbols>(fake);
    options.image_resolver = [&fake](void* domain, const std::string& assembly) -> Result<void*> {
        if (domain != &fake.domain_marker || Fake::domain_get() != domain)
            return Error{ErrorCode::WrongRuntime, Stage::Bind, "wrong resolver domain"};
        return Fake::image_loaded(assembly.c_str());
    };
    return options;
}
struct Fixture {
    Fake fake;
    Runtime runtime;
    Scope scope;
    Lane lane;
    Fixture() : runtime(take(Runtime::connect(make_mono_backend(options_for(fake))))),
        scope(take(runtime.create_scope())), lane(take(runtime.create_lane("mono-fixture"))) {}
    void method(int result, std::vector<Type> arguments = {}) {
        fake.methods.push_back({"Echo", {result}, std::move(arguments)});
    }
};
void injected_executor_owns_mono_calls() {
    Fake fake;
    fake.methods.push_back({"Echo", {0x1c}, {}});
    auto executor = make_serial_executor();
    auto options = options_for(fake);
    options.executor = executor;
    auto backend = make_mono_backend(std::move(options));
    CHECK(backend->connect());
    MethodSpec spec{name(), ValueType::Object, {}, MethodKind::Static};
    auto method = take(backend->bind(spec));
    auto value = take(backend->invoke(*method, {}));
    CHECK(std::holds_alternative<ObjectRef>(value));
    CHECK(fake.attach_thread == executor->thread_id());
    auto object = std::get<ObjectRef>(std::move(value));
    std::thread token_releaser([object = std::move(object)]() mutable {
        object = ObjectRef{};
    });
    token_releaser.join();
    CHECK(fake.free_thread == executor->thread_id());

    backend->disconnect();

    std::atomic<bool> posted{false};
    CHECK(executor->post([&posted] { posted.store(true, std::memory_order_release); }));
    CHECK(executor->drain());
    CHECK(posted.load(std::memory_order_acquire));
    CHECK(executor->shutdown());
}
void executor_reentrant_drain_and_failures() {
    std::atomic<int> failures{0};
    auto executor = make_serial_executor([&failures](std::exception_ptr) { ++failures; });
    std::promise<bool> drained_inside;
    CHECK(executor->post([executor, &drained_inside] {
        drained_inside.set_value(!executor->drain());
    }));
    CHECK(drained_inside.get_future().get());

    std::promise<void> pump_started;
    std::promise<void> allow_pump;
    auto allow_pump_signal = allow_pump.get_future().share();
    std::promise<bool> pump_result;
    std::atomic<bool> nested_task_ran{false};
    CHECK(executor->post([executor, &pump_started, allow_pump_signal, &pump_result] {
        pump_started.set_value();
        allow_pump_signal.wait();
        auto pumped = executor->pump(1);
        pump_result.set_value(pumped && pumped.value() == 1);
    }));
    pump_started.get_future().wait();
    CHECK(executor->post([&nested_task_ran] { nested_task_ran.store(true); }));
    allow_pump.set_value();
    CHECK(pump_result.get_future().get());
    CHECK(nested_task_ran.load());
    CHECK(!executor->pump(1));

    CHECK(executor->post([] { throw std::runtime_error("expected asynchronous task failure"); }));
    CHECK(executor->drain());
    CHECK(failures.load() == 1);
    CHECK(executor->shutdown());
    CHECK(!executor->post([] {}));
}

void exports_and_root() {
    code(Runtime::connect(make_mono_backend({})), ErrorCode::InvalidArgument);
    Fake fake;
    fake.missing = "mono_runtime_invoke";
    auto missing = Runtime::connect(make_mono_backend(options_for(fake)));
    code(missing, ErrorCode::BackendUnavailable);
    CHECK(missing.error().message.find(fake.missing) != std::string::npos);
    fake.missing.clear(); fake.no_domain = true;
    code(Runtime::connect(make_mono_backend(options_for(fake))), ErrorCode::BackendUnavailable);
}
void instance_binding_selection() {
    Fake fake;
    fake.methods.push_back({"Echo", {0x08}, {}});
    fake.methods.push_back({"Echo", {0x08}, {}});
    fake.methods.back().flags = 0;
    auto backend = make_mono_backend(options_for(fake));
    CHECK(backend->connect());
    MethodSpec spec{name(), ValueType::Int32, {}, MethodKind::Instance};
    auto instance = take(backend->bind(spec));
    code(backend->invoke(*instance, {}), ErrorCode::InvalidArgument);
    CHECK(fake.calls == 0);
    spec.kind = MethodKind::Static;
    auto statik = take(backend->bind(spec));
    CHECK(std::holds_alternative<std::int32_t>(take(backend->invoke(*statik, {}))));
    fake.methods[0].flags = 0;
    code(backend->bind(spec), ErrorCode::SignatureMismatch);
    spec.kind = MethodKind::Instance;
    code(backend->bind(spec), ErrorCode::AmbiguousBinding);
    backend->disconnect();
    CHECK(fake.roots.empty());
}
void exact_signatures() {
    Fixture f; f.method(0x08);
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()));
    CHECK(f.fake.attaches == 2 && f.fake.detaches == 2);
    code(f.runtime.bind<bool()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    f.fake.methods[0].result.byref = true;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    f.fake.methods[0].result.byref = false;
    f.fake.methods[0].flags = 0;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    f.fake.methods[0].flags = 0x10;
    f.fake.generic_owners = {3};
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    f.fake.generic_owners.clear();
    f.fake.missing_generic_table = true;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::BackendFailure);
    f.fake.missing_generic_table = false; f.fake.invalid_generic_rows = true;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::BackendFailure);
    f.fake.invalid_generic_rows = false;
    f.method(0x08);
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::AmbiguousBinding);
}
void internal_call_conventions() {
    Fixture f; f.method(0x08);
    auto& candidate = f.fake.methods[0];
    candidate.convention = 1;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    candidate.implementation = 0x1000;
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()));
    {
        auto context = take(f.runtime.enter(f.lane));
        CHECK(take(f.runtime.invoke(context, method)) == 0);
    }
    candidate.convention = 5;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::SignatureMismatch);
    candidate.convention = 0;
    CHECK(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()));
}
template <class T> void scalar(int type, T value) {
    Fixture f; f.method(type, {{type}});
    auto method = take(f.runtime.bind<T(T)>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    CHECK(take(f.runtime.invoke(context, method, value)) == value);
    CHECK(f.fake.roots.empty());
}
void scalar_packing() {
    scalar<bool>(0x02, false); scalar<bool>(0x02, true);
    scalar<std::int32_t>(0x08, -42);
    scalar<std::int64_t>(0x0a, 0x123456789abcdefLL);
    scalar<float>(0x0c, 1.25f); scalar<double>(0x0d, -2.5);
}
void strings_and_roots() {
    Fixture f; f.method(0x0e, {{0x0e}});
    auto method = take(f.runtime.bind<std::string(std::string)>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    const std::string text = std::string("a\0", 2) + "\xe4\xb8\xad\xf0\x9f\x98\x80";
    CHECK(take(f.runtime.invoke(context, method, text)) == text);
    CHECK(take(f.runtime.invoke(context, method, std::string{})).empty());
    CHECK(f.fake.roots.empty());
    const std::string invalid[] = {"\xc0\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe4\xb8", "\x80"};
    for (const auto& value : invalid) code(f.runtime.invoke(context, method, value), ErrorCode::EncodingError);
    f.fake.invalid_utf16 = true;
    code(f.runtime.invoke(context, method, std::string("x")), ErrorCode::EncodingError);
    CHECK(f.fake.roots.empty());
}
void managed_failures() {
    Fixture f; f.method(0x08);
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    f.fake.null_result = true;
    code(f.runtime.invoke(context, method), ErrorCode::NullResult);
    f.fake.null_result = false; f.fake.wrong_result = true;
    code(f.runtime.invoke(context, method), ErrorCode::SignatureMismatch);
    f.fake.wrong_result = false; f.fake.throws_managed = true;
    auto failure = f.runtime.invoke(context, method);
    code(failure, ErrorCode::ManagedException);
    CHECK(failure.error().message == "fixture failed");
    f.fake.formatting_throws = true;
    auto secondary = f.runtime.invoke(context, method);
    code(secondary, ErrorCode::ManagedException);
    CHECK(secondary.error().message.find("formatting failed") != std::string::npos);
    CHECK(f.fake.roots.empty());
    f.fake.throws_managed = false; f.fake.fail_root = true;
    code(f.runtime.invoke(context, method), ErrorCode::BackendFailure);
}
void unavailable_root_targets() {
    Fixture f; f.method(0x0e, {{0x0e}});
    auto method = take(f.runtime.bind<std::string(std::string)>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    f.fake.fail_target_call = 1;
    code(f.runtime.invoke(context, method, std::string("x")), ErrorCode::BackendFailure);
    CHECK(f.fake.calls == 0 && f.fake.roots.empty());
    f.fake.target_calls = 0; f.fake.fail_target_call = 2;
    code(f.runtime.invoke(context, method, std::string("x")), ErrorCode::BackendFailure);
    CHECK(f.fake.calls == 1 && f.fake.roots.empty());
    f.fake.throws_managed = true;
    f.fake.target_calls = 0; f.fake.fail_target_call = 2;
    auto exception = f.runtime.invoke(context, method, std::string("x"));
    code(exception, ErrorCode::ManagedException);
    CHECK(exception.error().message.find("root target unavailable") != std::string::npos);
    CHECK(f.fake.roots.empty());
    f.fake.target_calls = 0; f.fake.fail_target_call = 3;
    auto text = f.runtime.invoke(context, method, std::string("x"));
    code(text, ErrorCode::ManagedException);
    CHECK(text.error().message.find("exception text unavailable") != std::string::npos);
    CHECK(f.fake.roots.empty());
    CHECK(f.fake.attaches == f.fake.detaches);
}
void existing_thread_domain() {
    Fixture f; f.method(0x08);
    int previous_domain = 0;
    f.fake.current = &previous_domain;
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()));
    CHECK(f.fake.current == &previous_domain);
    CHECK(f.fake.attaches == 1 && f.fake.detaches == 1 && f.fake.switches == 2);
    f.fake.fail_switch = true;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::BackendUnavailable);
    CHECK(f.fake.current == &previous_domain);
    f.fake.current = nullptr; f.fake.fail_attach = true;
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name()), ErrorCode::BackendUnavailable);
}
void void_success() {
    Fixture f; f.method(0x01);
    auto method = take(f.runtime.bind<void()>(f.scope, f.lane, name()));
    auto task = take(f.runtime.submit(method));
    CHECK(take(f.runtime.pump(f.lane)).executed == 1);
    CHECK(task.poll()->has_value());
    CHECK(f.fake.attaches == f.fake.detaches);
}
void domain_resolver_contract() {
    Fake fake;
    fake.methods.push_back({"Echo", {0x08}, {}});
    fake.missing = "mono_image_loaded";
    auto options = options_for(fake);
    auto runtime = take(Runtime::connect(make_mono_backend(options)));
    auto scope = take(runtime.create_scope()); auto lane = take(runtime.create_lane("resolver"));
    take(runtime.bind<std::int32_t()>(scope, lane, name()));
    CHECK(fake.attaches == fake.detaches);
    options.image_resolver = [](void*, const std::string&) -> Result<void*> { return static_cast<void*>(nullptr); };
    auto null_runtime = take(Runtime::connect(make_mono_backend(options)));
    auto null_scope = take(null_runtime.create_scope()); auto null_lane = take(null_runtime.create_lane("null"));
    code(null_runtime.bind<std::int32_t()>(null_scope, null_lane, name()), ErrorCode::BindingNotFound);
    options.image_resolver = [](void*, const std::string&) -> Result<void*> {
        return Error{ErrorCode::AmbiguousBinding, Stage::Bind, "duplicate image"};
    };
    auto ambiguous = take(Runtime::connect(make_mono_backend(options)));
    auto ambiguous_scope = take(ambiguous.create_scope()); auto ambiguous_lane = take(ambiguous.create_lane("ambiguous"));
    code(ambiguous.bind<std::int32_t()>(ambiguous_scope, ambiguous_lane, name()), ErrorCode::AmbiguousBinding);
    options.image_resolver = [](void*, const std::string&) -> Result<void*> { throw std::runtime_error("resolver threw"); };
    auto throwing = take(Runtime::connect(make_mono_backend(options)));
    auto throwing_scope = take(throwing.create_scope()); auto throwing_lane = take(throwing.create_lane("throwing"));
    code(throwing.bind<std::int32_t()>(throwing_scope, throwing_lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.attaches == fake.detaches);
    options.image_resolver = {};
    fake.missing = "mono_get_corlib";
    auto missing = Runtime::connect(make_mono_backend(options));
    code(missing, ErrorCode::BackendUnavailable);
    CHECK(missing.error().message.find("mono_get_corlib") != std::string::npos);
}
void default_domain_enumeration() {
    Fake fake;
    fake.methods.push_back({"Echo", {0x08}, {}});
    fake.images = {{"Other"}, {"Fixture.dll"}};
    for (auto& image : fake.images) fake.reflection_elements.push_back(&image);
    auto options = options_for(fake);
    options.image_resolver = {};
    auto runtime = take(Runtime::connect(make_mono_backend(options)));
    auto scope = take(runtime.create_scope());
    auto lane = take(runtime.create_lane("enumeration"));
    take(runtime.bind<std::int32_t()>(scope, lane, name()));
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);

    fake.target_calls = 0; fake.fail_target_call = 1;
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.target_calls = 0; fake.fail_target_call = 2;
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.fail_target_call = 0; fake.fail_array_address = true;
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.fail_array_address = false; fake.root_calls = 0; fake.fail_root_call = 2;
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.fail_root_call = 0; fake.enumeration_throws = true;
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BackendFailure);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.enumeration_throws = false;
    fake.images[0].name = "Fixture.exe";
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::AmbiguousBinding);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
    fake.images[0].name = "Other"; fake.images[1].name = "Missing";
    code(runtime.bind<std::int32_t()>(scope, lane, name()), ErrorCode::BindingNotFound);
    CHECK(fake.roots.empty() && fake.attaches == fake.detaches);
}
void loaded_module() {
#ifdef _WIN32
    code(retain_loaded_mono_module(L""), ErrorCode::InvalidArgument);
    code(retain_loaded_mono_module(L"monobridge-missing-fixture.dll"), ErrorCode::BackendUnavailable);
    auto module = take(retain_loaded_mono_module(L"kernel32.dll"));
    CHECK(module->find("GetCurrentThreadId") != nullptr);
#endif
}
void object_retain_and_weak() {
    // A method returning a managed object (MONO_TYPE_OBJECT = 0x1c) produces an ObjectRef.
    Fixture f;
    f.method(0x1c);                       // Echo returns an object
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, method));
    CHECK(!object.is_null());
    // Strong reference keeps the object rooted (a handle is allocated).
    CHECK(!f.fake.roots.empty());
    // Downgrade to weak and promote back.
    auto weak = take(f.runtime.make_weak(object));
    CHECK(static_cast<bool>(weak));
    const int target_calls_before_promotion = f.fake.target_calls;
    auto promoted = take(f.runtime.promote_weak(weak));
    CHECK(!promoted.is_null());
    CHECK(f.fake.target_calls == target_calls_before_promotion + 1);
    // A collected weak target fails promotion with ObjectCollected.
    f.fake.collect_weak = true;
    code(f.runtime.promote_weak(weak), ErrorCode::ObjectCollected);
    f.fake.collect_weak = false;
    // Releasing all strong references frees the handle (roots drain on scope close).
    object = ObjectRef{};
    promoted = ObjectRef{};
    weak = WeakRef{};
}
void object_null_result() {
    // A method returning null (NullResult) yields an empty ObjectRef rather than an error
    // only when the backend reports a null object; here NullResult maps to an error.
    Fixture f;
    f.method(0x1c);
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    f.fake.null_result = true;
    code(f.runtime.invoke(context, method), ErrorCode::NullResult);
}
void reference_returns_never_unbox() {
    Fixture f;
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    f.fake.methods.push_back({"Self", {0x1c}, {}, 0});
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Make"}));
    auto self = take(f.runtime.bind_instance<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Self"}));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, make));
    CHECK(!object.is_null());
    auto result = take(f.runtime.invoke(context, self, object));
    CHECK(!result.is_null());
    CHECK(f.fake.unbox_calls == 0);
}
void instance_method_invoke() {
    // An instance method on a managed target object.
    Fixture f;
    f.fake.methods.push_back({"Echo", {0x08}, {}});
    f.fake.methods.back().flags = 0;      // instance method
    // Produce a target object through a factory method returning an object. Push the
    // factory before binding so the vector does not reallocate and invalidate the
    // Method* captured by bind_instance for Echo.
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    auto method = take(f.runtime.bind_instance<std::int32_t()>(f.scope, f.lane, name()));
    MethodName factory{{"Fixture", "Tests", "Bridge"}, "Make"};
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, factory));
    auto context = take(f.runtime.enter(f.lane));
    auto target = take(f.runtime.invoke(context, make));
    CHECK(!target.is_null());
    // Invoke the instance method on the target.
    CHECK(take(f.runtime.invoke(context, method, target)) == 0);
    CHECK(f.fake.calls >= 1);
}
void field_read_write() {
    Fixture f;
    f.fake.fields.push_back({"Count", {0x08}});   // instance Int32 field
    auto field = take(f.runtime.bind_field<std::int32_t>(f.scope, f.lane, {{"Fixture", "Tests", "Bridge"}, "Count"}));
    auto context = take(f.runtime.enter(f.lane));
    // Instance field read requires a target object.
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    MethodName factory{{"Fixture", "Tests", "Bridge"}, "Make"};
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, factory));
    auto target = take(f.runtime.invoke(context, make));
    CHECK(!target.is_null());
    // Read initial value, write a new one, read back.
    auto initial = take(f.runtime.read_field(context, field, target));
    CHECK(initial == 0);
    CHECK(f.runtime.write_field(context, field, target, 42));
    CHECK(take(f.runtime.read_field(context, field, target)) == 42);
    // Static field path.
    f.fake.fields.push_back({"Total", {0x08}});
    f.fake.fields.back().flags = 0x10;    // static
    auto static_field = take(f.runtime.bind_field<std::int32_t>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Total"}, FieldKind::Static));
    CHECK(f.runtime.write_field(context, static_field, 7));
    CHECK(take(f.runtime.read_field(context, static_field)) == 7);
}
void float_field_is_a_value_type() {
    Fixture f;
    f.fake.fields.push_back({"Speed", {0x0c}});
    float expected = 3.5f;
    std::memcpy(f.fake.fields[0].data.data(), &expected, sizeof(expected));
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    auto field = take(f.runtime.bind_field<float>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Speed"}));
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Make"}));
    auto context = take(f.runtime.enter(f.lane));
    auto target = take(f.runtime.invoke(context, make));
    CHECK(take(f.runtime.read_field(context, field, target)) == expected);
}
void class_field_is_a_reference_type() {
    Fixture f;
    f.fake.fields.push_back({"Reference", {0x12}});
    CHECK(f.runtime.bind_field<ObjectRef>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Reference"}));
}
void static_object_parameter_passes_managed_target() {
    Fake fake;
    fake.methods.push_back({"Make", {0x1c}, {}});
    fake.methods.push_back({"Accept", {0x01}, {{0x1c}}});
    auto backend = make_mono_backend(options_for(fake));
    CHECK(backend->connect());
    MethodSpec factory{{{"Fixture", "Tests", "Bridge"}, "Make"}, ValueType::Object, {}};
    MethodSpec accept{{{"Fixture", "Tests", "Bridge"}, "Accept"}, ValueType::Void, {ValueType::Object}};
    auto factory_token = take(backend->bind(factory));
    auto accept_token = take(backend->bind(accept));
    auto result = take(backend->invoke(*factory_token, {}));
    auto object = std::get<ObjectRef>(result);
    CHECK(fake.roots.size() == 1);
    void* expected = fake.roots.begin()->second;
    CHECK(backend->invoke(*accept_token, {Value(object)}));
    CHECK(fake.last_argument == expected);
}
void stop_releases_handles_before_completion() {
    Fixture f;
    f.method(0x1c);
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, method));
    auto weak = take(f.runtime.make_weak(object));
    context = ExecutionContext{};
    auto ticket = f.runtime.stop();
    object = ObjectRef{};
    weak = WeakRef{};
    CHECK(!ticket.completed() || (f.fake.roots.empty() && f.fake.weak.empty()));
}
void stop_ticket_accounts_for_live_handles() {
    Fixture f;
    f.method(0x1c);
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, method));
    auto weak = take(f.runtime.make_weak(object));
    context = ExecutionContext{};
    auto ticket = f.runtime.stop();
    const bool completed_with_live_handles = ticket.completed() &&
        (!f.fake.roots.empty() || !f.fake.weak.empty());
    object = ObjectRef{};
    weak = WeakRef{};
    CHECK(!completed_with_live_handles);
    CHECK(ticket.completed());
}
void foreign_runtime_retain_is_rejected() {
    Fixture f;
    f.method(0x1c);
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, method));
    auto other = take(Runtime::connect(make_mono_backend(options_for(f.fake))));
    code(other.retain_object(object), ErrorCode::WrongRuntime);
}
void stopped_runtime_rejects_null_retain() {
    Fixture f;
    auto ticket = f.runtime.stop();
    CHECK(ticket.completed());
    code(f.runtime.retain_object(ObjectRef{}), ErrorCode::NotRunning);
}
void stopped_runtime_rejects_retain() {
    Fixture f;
    f.method(0x1c);
    auto method = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane, name()));
    auto context = take(f.runtime.enter(f.lane));
    auto object = take(f.runtime.invoke(context, method));
    context = ExecutionContext{};
    auto ticket = f.runtime.stop();
    CHECK(ticket.completed());
    code(f.runtime.retain_object(object), ErrorCode::NotRunning);
}
void object_field_uses_mono_return_value() {
    Fixture f;
    f.fake.fields.push_back({"Reference", {0x1c}});
    f.fake.fields[0].object_data = f.fake.make(0x1c);
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    auto field = take(f.runtime.bind_field<ObjectRef>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Reference"}));
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Make"}));
    auto context = take(f.runtime.enter(f.lane));
    auto target = take(f.runtime.invoke(context, make));
    auto result = take(f.runtime.read_field(context, field, target));
    CHECK(!result.is_null());
}
void string_field_read_returns_text() {
    Fixture f;
    f.fake.fields.push_back({"Name", {0x0e}});
    f.fake.fields[0].object_data = f.fake.make(0x0e);
    f.fake.fields[0].object_data->text = {'T', 'e', 's', 't'};
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    auto field = take(f.runtime.bind_field<std::string>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Name"}));
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Make"}));
    auto context = take(f.runtime.enter(f.lane));
    auto target = take(f.runtime.invoke(context, make));
    CHECK(take(f.runtime.read_field(context, field, target)) == "Test");
}
void readonly_field_write_is_rejected() {
    Fixture f;
    f.fake.fields.push_back({"ReadOnly", {0x08}, 0x20});
    f.fake.methods.push_back({"Make", {0x1c}, {}});
    auto field = take(f.runtime.bind_field<std::int32_t>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "ReadOnly"}));
    auto make = take(f.runtime.bind<ObjectRef()>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Make"}));
    auto context = take(f.runtime.enter(f.lane));
    auto target = take(f.runtime.invoke(context, make));
    code(f.runtime.write_field(context, field, target, 42), ErrorCode::ReadOnlyField);
}
void unsupported_static_reference_write_has_no_side_effect() {
    Fixture f;
    f.fake.fields.push_back({"Reference", {0x1c}, 0x10});
    auto field = take(f.runtime.bind_field<ObjectRef>(f.scope, f.lane,
        {{"Fixture", "Tests", "Bridge"}, "Reference"}, FieldKind::Static));
    auto context = take(f.runtime.enter(f.lane));
    code(f.runtime.write_field(context, field, ObjectRef{}), ErrorCode::UnsupportedValueType);
    CHECK(f.fake.null_field_writes == 0);
}
void retained_callback_backend_is_inert_after_destruction() {
    Fake fake; fake.fields.push_back({"Number",{0x08}});
    std::shared_ptr<HookSafeAccessBackend> adapter; HookSafeFieldBinding field;
    FieldSpec spec{{{"Fixture","Tests","Bridge"},"Number"},ValueType::Int32,FieldKind::Instance};
    {
        auto backend=make_mono_backend(options_for(fake)); CHECK(backend->connect());
        adapter=take(backend->hook_safe_backend()); field=take(adapter->bind_field(spec));
        CHECK(adapter->read_i32(field,&fake));
        backend->disconnect();
    }
    code(adapter->bind_field(spec),ErrorCode::NotRunning);
    code(adapter->read_i32(field,&fake),ErrorCode::BackendUnavailable);
    code(adapter->write_i32(field,&fake,7),ErrorCode::BackendUnavailable);
}
void callback_backend_rejects_foreign_field_tokens() {
    Fake fake; fake.fields.push_back({"Number",{0x08}});
    auto a=make_mono_backend(options_for(fake)),b=make_mono_backend(options_for(fake));
    CHECK(a->connect());CHECK(b->connect());
    auto aa=take(a->hook_safe_backend()),bb=take(b->hook_safe_backend());
    FieldSpec spec{{{"Fixture","Tests","Bridge"},"Number"},ValueType::Int32,FieldKind::Instance};
    auto field=take(aa->bind_field(spec));
    code(bb->read_i32(field,&fake),ErrorCode::WrongRuntime);
    code(bb->write_i32(field,&fake,7),ErrorCode::WrongRuntime);
    a->disconnect();b->disconnect();
}
void metadata_epoch_invalidates_cache_hits_and_callbacks() {
    Fake fake; fake.fields.push_back({"Number",{0x08}});
    auto epoch=std::make_shared<std::atomic<std::uint64_t>>(0);
    auto options=options_for(fake); options.stable_bindings=true; options.metadata_epoch=epoch;
    int resolutions=0;auto resolver=options.image_resolver;
    options.image_resolver=[&](void* domain,const std::string& name)->Result<void*>{++resolutions;return resolver(domain,name);};
    auto runtime=take(Runtime::connect(make_mono_backend(std::move(options))));
    auto scope=take(runtime.create_scope());auto lane=take(runtime.create_lane("epoch"));
    FieldSpec spec{{{"Fixture","Tests","Bridge"},"Number"},ValueType::Int32,FieldKind::Instance};
    auto field=take(runtime.bind_field<std::int32_t>(scope,lane,spec.name));
    auto cached=take(runtime.bind_field<std::int32_t>(scope,lane,spec.name));(void)cached;CHECK(resolutions==1);
    auto adapter=take(runtime.hook_safe_backend());auto callback_field=take(adapter->bind_field(spec));
    ++*epoch;
    auto context=take(runtime.enter(lane));
    // The instance target is intentionally absent: use the callback entry to
    // assert stale metadata is rejected before any Mono field API call.
    code(adapter->read_i32(callback_field,&fake),ErrorCode::BindingExpired);
    code(adapter->write_i32(callback_field,&fake,4),ErrorCode::BindingExpired);
    const int before=resolutions;
    auto rebound=take(runtime.bind_field<std::int32_t>(scope,lane,spec.name));(void)rebound;
    CHECK(resolutions==before+1);auto refreshed=take(adapter->bind_field(spec));
    CHECK(refreshed.generation>callback_field.generation);CHECK(adapter->read_i32(refreshed,&fake));
    (void)field;
}
void callback_backend_rejects_static_fields() {
    Fake fake;fake.fields.push_back({"Number",{0x08},0x10});
    auto backend=make_mono_backend(options_for(fake));CHECK(backend->connect());auto adapter=take(backend->hook_safe_backend());
    FieldSpec spec{{{"Fixture","Tests","Bridge"},"Number"},ValueType::Int32,FieldKind::Static};
    code(adapter->bind_field(spec),ErrorCode::UnsupportedValueType);backend->disconnect();
}
struct InterceptExecutor final : Executor {
    std::shared_ptr<Executor> inner = make_serial_executor();
    std::function<void()> before_next_task;
    Result<void> post(Task task) override {
        auto before = std::exchange(before_next_task, {});
        return inner->post([before=std::move(before),task=std::move(task)] {
            if (before) before();
            task();
        });
    }
    bool is_current_thread() const noexcept override { return inner->is_current_thread(); }
    std::thread::id thread_id() const noexcept override { return inner->thread_id(); }
    Result<std::size_t> pump(std::size_t limit) override { return inner->pump(limit); }
    Result<void> drain() override { return inner->drain(); }
    Result<void> shutdown() override { return inner->shutdown(); }
    void report_failure(std::exception_ptr failure) noexcept override { inner->report_failure(failure); }
};
void executor_boundary_rechecks_all_method_and_field_tokens() {
    for (int operation=0; operation<6; ++operation) {
        Fake fake;
        fake.methods.push_back({"Read",{0x08},{}});
        fake.methods.push_back({"ReadInstance",{0x08},{},0});
        fake.methods.push_back({"Make",{0x1c},{}});
        fake.fields.push_back({"StaticNumber",{0x08},0x10});
        fake.fields.push_back({"Number",{0x08}});
        auto epoch=std::make_shared<std::atomic<std::uint64_t>>(0);
        auto executor=std::make_shared<InterceptExecutor>();
        auto options=options_for(fake);options.executor=executor;options.metadata_epoch=epoch;
        auto runtime=take(Runtime::connect(make_mono_backend(std::move(options))));
        auto scope=take(runtime.create_scope());auto lane=take(runtime.create_lane("execution-boundary"));
        auto method=take(runtime.bind<std::int32_t()>(scope,lane,{{"Fixture","Tests","Bridge"},"Read"}));
        auto instance=take(runtime.bind_instance<std::int32_t()>(scope,lane,{{"Fixture","Tests","Bridge"},"ReadInstance"}));
        auto make=take(runtime.bind<ObjectRef()>(scope,lane,{{"Fixture","Tests","Bridge"},"Make"}));
        auto field=take(runtime.bind_field<std::int32_t>(scope,lane,{{"Fixture","Tests","Bridge"},"Number"}));
        auto static_field=take(runtime.bind_field<std::int32_t>(scope,lane,{{"Fixture","Tests","Bridge"},"StaticNumber"},FieldKind::Static));
        auto context=take(runtime.enter(lane));auto target=take(runtime.invoke(context,make));
        const auto calls=fake.calls;
        // Runs after Runtime preflight, immediately before the backend task.
        executor->before_next_task=[epoch]{epoch->fetch_add(1);};
        switch(operation) {
        case 0: code(runtime.invoke(context,method),ErrorCode::BindingExpired);break;
        case 1: code(runtime.invoke(context,instance,target),ErrorCode::BindingExpired);break;
        case 2: code(runtime.read_field(context,static_field),ErrorCode::BindingExpired);break;
        case 3: code(runtime.read_field(context,field,target),ErrorCode::BindingExpired);break;
        case 4: code(runtime.write_field(context,static_field,std::int32_t{8}),ErrorCode::BindingExpired);break;
        case 5: code(runtime.write_field(context,field,target,std::int32_t{8}),ErrorCode::BindingExpired);break;
        }
        CHECK(epoch->load()==1 && fake.calls==calls && fake.field_reads==0 && fake.field_writes==0);
    }
}
void raw_callback_tokens_cannot_be_restamped_or_retyped() {
    Fake fake;fake.fields.push_back({"Number",{0x08}});
    auto epoch=std::make_shared<std::atomic<std::uint64_t>>(0);
    auto options=options_for(fake);options.metadata_epoch=epoch;
    auto backend=make_mono_backend(std::move(options));CHECK(backend->connect());
    auto adapter=take(backend->hook_safe_backend());
    FieldSpec spec{{{"Fixture","Tests","Bridge"},"Number"},ValueType::Int32,FieldKind::Instance};
    auto field=take(adapter->bind_field(spec));auto modified=field;modified.value_type=ValueType::Int64;
    code(adapter->read_i64(modified,&fake),ErrorCode::InvalidArgument);
    code(adapter->write_i64(modified,&fake,42),ErrorCode::InvalidArgument);
    ++*epoch;modified=field;modified.generation=backend->binding_generation();
    code(adapter->read_i32(modified,&fake),ErrorCode::InvalidArgument);
    code(adapter->write_i32(modified,&fake,42),ErrorCode::InvalidArgument);
    CHECK(fake.field_reads==0 && fake.field_writes==0);backend->disconnect();
}

}
int main() {
    const std::pair<const char*, void(*)()> tests[] = {
        {"retained_callback_backend_is_inert_after_destruction",retained_callback_backend_is_inert_after_destruction},
        {"callback_backend_rejects_foreign_field_tokens",callback_backend_rejects_foreign_field_tokens},
        {"metadata_epoch_invalidates_cache_hits_and_callbacks",metadata_epoch_invalidates_cache_hits_and_callbacks},
        {"callback_backend_rejects_static_fields",callback_backend_rejects_static_fields},
        {"executor_boundary_rechecks_all_method_and_field_tokens",executor_boundary_rechecks_all_method_and_field_tokens},
        {"raw_callback_tokens_cannot_be_restamped_or_retyped",raw_callback_tokens_cannot_be_restamped_or_retyped},

        {"injected_executor_owns_mono_calls", injected_executor_owns_mono_calls},
        {"executor_reentrant_drain_and_failures", executor_reentrant_drain_and_failures},
        {"exports_and_root", exports_and_root}, {"exact_signatures", exact_signatures},
        {"instance_binding_selection", instance_binding_selection},
        {"internal_call_conventions", internal_call_conventions},
        {"scalar_packing", scalar_packing}, {"strings_and_roots", strings_and_roots},
        {"managed_failures", managed_failures}, {"unavailable_root_targets", unavailable_root_targets},
        {"existing_thread_domain", existing_thread_domain},
        {"domain_resolver_contract", domain_resolver_contract},
        {"default_domain_enumeration", default_domain_enumeration},
        {"void_success", void_success}, {"loaded_module", loaded_module},
        {"object_retain_and_weak", object_retain_and_weak},
        {"object_null_result", object_null_result},
        {"reference_returns_never_unbox", reference_returns_never_unbox},
        {"instance_method_invoke", instance_method_invoke},
        {"field_read_write", field_read_write},
        {"float_field_is_a_value_type", float_field_is_a_value_type},
        {"class_field_is_a_reference_type", class_field_is_a_reference_type},
        {"static_object_parameter_passes_managed_target", static_object_parameter_passes_managed_target},
        {"stop_releases_handles_before_completion", stop_releases_handles_before_completion},
        {"stopped_runtime_rejects_retain", stopped_runtime_rejects_retain},
        {"stop_ticket_accounts_for_live_handles", stop_ticket_accounts_for_live_handles},
        {"foreign_runtime_retain_is_rejected", foreign_runtime_retain_is_rejected},
        {"stopped_runtime_rejects_null_retain", stopped_runtime_rejects_null_retain},
        {"object_field_uses_mono_return_value", object_field_uses_mono_return_value},
        {"string_field_read_returns_text", string_field_read_returns_text},
        {"readonly_field_write_is_rejected", readonly_field_write_is_rejected},
        {"unsupported_static_reference_write_has_no_side_effect", unsupported_static_reference_write_has_no_side_effect}
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& exception) { ++failures; std::cerr << "FAIL " << test.first << " - " << exception.what() << '\n'; }
    }
    std::cout << "mono_contracts=" << std::size(tests) << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
