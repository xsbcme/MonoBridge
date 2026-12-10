#include <monobridge/mono.hpp>
#include <monobridge/hooks/HookSafeAccess.hpp>

#include <array>
#include <cstddef>
#include <functional>
#include <atomic>
#include <cstring>
#include <limits>
#include <exception>
#include <future>
#include <stdexcept>
#include <mutex>
#include <set>
#include <unordered_map>
#include <utility>

namespace monobridge {
namespace {
// ABI reference: mono/mono tag mono-6.12.0.206, metadata public headers.
// MonoBool is a 32-bit C API value. A boxed System.Boolean occupies one byte.
static_assert(sizeof(bool) == 1, "MonoBridge currently requires a one-byte C++ bool ABI");
struct Api {
    void* (*get_root_domain)() = nullptr;
    void* (*domain_get)() = nullptr;
    int (*domain_set)(void*, int) = nullptr;
    void* (*thread_attach)(void*) = nullptr;
    void (*thread_detach)(void*) = nullptr;
    void* (*get_corlib)() = nullptr;
    void* (*class_get_method_from_name)(void*, const char*, int) = nullptr;
    void* (*reflection_assembly_get_assembly)(void*) = nullptr;
    void* (*assembly_get_image)(void*) = nullptr;
    const char* (*image_get_name)(void*) = nullptr;
    std::uintptr_t (*array_length)(void*) = nullptr;
    char* (*array_addr_with_size)(void*, int, std::uintptr_t) = nullptr;
    void* (*class_from_name)(void*, const char*, const char*) = nullptr;
    void* (*class_get_methods)(void*, void**) = nullptr;
    const char* (*method_get_name)(void*) = nullptr;
    std::uint32_t (*method_get_flags)(void*, std::uint32_t*) = nullptr;
    std::uint32_t (*method_get_token)(void*) = nullptr;
    void* (*image_get_table_info)(void*, int) = nullptr;
    int (*table_info_get_rows)(void*) = nullptr;
    std::uint32_t (*metadata_decode_row_col)(void*, int, unsigned int) = nullptr;
    void* (*method_signature)(void*) = nullptr;
    std::uint32_t (*signature_get_param_count)(void*) = nullptr;
    std::uint32_t (*signature_get_call_conv)(void*) = nullptr;
    void* (*signature_get_params)(void*, void**) = nullptr;
    void* (*signature_get_return_type)(void*) = nullptr;
    int (*type_is_byref)(void*) = nullptr;
    int (*type_get_type)(void*) = nullptr;
    // mono_type_get_underlying_type turns a MonoType for an enum into its
    // storage type (int32 for Stat.StatTypes). Without it, enum fields and
    // enum parameters report MONO_TYPE_VALUETYPE and never match Int32.
    void* (*type_get_underlying_type)(void*) = nullptr;
    void* (*runtime_invoke)(void*, void*, void**, void**) = nullptr;
    void* (*object_unbox)(void*) = nullptr;
    void* (*object_get_class)(void*) = nullptr;
    void* (*class_get_type)(void*) = nullptr;
    const char* (*class_get_name)(void*) = nullptr;
    const char* (*class_get_namespace)(void*) = nullptr;
    std::uint32_t (*gchandle_new)(void*, int) = nullptr;
    std::uint32_t (*gchandle_new_weakref)(void*, int) = nullptr;
    void* (*gchandle_get_target)(std::uint32_t) = nullptr;
    void (*gchandle_free)(std::uint32_t) = nullptr;
    void* (*string_new_utf16)(void*, const std::uint16_t*, std::int32_t) = nullptr;
    int (*string_length)(void*) = nullptr;
    std::uint16_t* (*string_chars)(void*) = nullptr;
    void* (*object_to_string)(void*, void**) = nullptr;
    void* (*class_get_field_from_name)(void*, const char*) = nullptr;
    std::uint32_t (*field_get_flags)(void*) = nullptr;
    std::uint32_t (*field_get_offset)(void*) = nullptr;
    void* (*class_vtable)(void*, void*) = nullptr;
    void* (*field_get_parent)(void*) = nullptr;
    void* (*field_get_type)(void*) = nullptr;
    void (*field_get_value)(void*, void*, void*) = nullptr;
    void (*field_set_value)(void*, void*, void*) = nullptr;
    // mono_field_get_value_object(MonoDomain*, MonoClassField*, MonoObject*) -> MonoObject*.
    // Returns the field value as a managed object; reference-typed fields return the
    // object itself, value-typed fields return a boxed object.
    void* (*field_get_value_object)(void*, void*, void*) = nullptr;
    void (*field_static_get_value)(void*, void*, void*) = nullptr;
    void (*field_static_set_value)(void*, void*, void*) = nullptr;
    void* (*value_box)(void*, void*, void*) = nullptr;
};

class ThreadAccess {
public:
    ThreadAccess(const Api& api, void* domain) : api_(api), previous_(api.domain_get()) {
        if (!previous_) {
            attached_ = api_.thread_attach(domain);
            valid_ = attached_ != nullptr;
        } else {
            valid_ = previous_ == domain || api_.domain_set(domain, 0) != 0;
            switched_ = valid_ && previous_ != domain;
        }
    }
    ~ThreadAccess() {
        if (attached_) api_.thread_detach(attached_);
        else if (switched_) {
            // The host contract keeps the previous domain alive through this call.
            if (!api_.domain_set(previous_, 0)) std::terminate();
        }
    }
    bool valid() const noexcept { return valid_; }
private:
    const Api& api_;
    void* previous_ = nullptr;
    void* attached_ = nullptr;
    bool switched_ = false;
    bool valid_ = false;
};
class Root {
public:
    Root(const Api& api, void* object) : api_(api), handle_(api.gchandle_new(object, 1)) {}
    ~Root() { if (handle_) api_.gchandle_free(handle_); }
    Root(Root&& other) noexcept : api_(other.api_), handle_(std::exchange(other.handle_, 0)) {}
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    bool valid() const noexcept { return handle_ != 0; }
    void* get() const noexcept { return handle_ ? api_.gchandle_get_target(handle_) : nullptr; }
private:
    const Api& api_;
    std::uint32_t handle_;
};
// Shared lifetime marker and handle registry. The backend keeps one strong reference;
// ObjectToken and FieldToken hold a copy so a handle can still be released after the
// backend has dropped its own state, as long as Mono itself remains loaded.
//
// The registry tracks every live handle so that stop() can actively invalidate them:
// disconnect() drains the registry and frees each handle once. A token destroyed after
// that finds its handle already gone and skips the second free (exactly-once release).
struct BackendLifetime {
    std::atomic<bool> disconnected{false};
    std::mutex access_mutex;
    std::atomic<std::uint64_t> generation{1};
    std::mutex generation_mutex;
    std::shared_ptr<const std::atomic<std::uint64_t>> metadata_epoch;
    std::uint64_t observed_epoch = 0;
    std::uint64_t current_generation() noexcept {
        std::lock_guard<std::mutex> lock(generation_mutex);
        if (metadata_epoch) {
            const auto epoch = metadata_epoch->load(std::memory_order_acquire);
            if (epoch != observed_epoch) {
                observed_epoch = epoch;
                generation.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        return generation.load(std::memory_order_acquire);
    }
    std::mutex mutex;
    std::set<std::uint32_t> live_handles;
    // Owned copy of the resolved Api table used to free handles during disconnect().
    std::shared_ptr<Api> api;
    std::shared_ptr<Executor> executor;
};
// A strong or weak managed-object handle. The handle id is owned by this token; the
// last reference releases it through the backend's GCHandle API. Handles created for
// the null object carry handle == 0 and are inert.
template <class Function>
auto execute_sync(const std::shared_ptr<Executor>& executor, Function&& function)
    -> decltype(function()) {
    using Return = decltype(function());
    if (!executor) throw std::runtime_error("Mono executor is unavailable");
    if (executor->is_current_thread()) return function();

    auto task = std::make_shared<std::packaged_task<Return()>>(std::forward<Function>(function));
    auto result = task->get_future();
    auto posted = executor->post([task] { (*task)(); });
    if (!posted) {
        auto failure = std::make_exception_ptr(std::runtime_error(posted.error().message));
        executor->report_failure(failure);
        std::rethrow_exception(failure);
    }
    try { return result.get(); }
    catch (...) {
        executor->report_failure(std::current_exception());
        throw;
    }
}

class MonoObjectToken final : public ObjectToken {
public:
    MonoObjectToken(std::shared_ptr<const int> identity,
                    std::shared_ptr<BackendLifetime> lifetime,
                    std::shared_ptr<Api> api, std::uint32_t handle, bool weak)
        : identity_(std::move(identity)), lifetime_(std::move(lifetime)),
          api_(std::move(api)), handle_(handle), weak_(weak) {}
    ~MonoObjectToken() override { release(); }
    MonoObjectToken(MonoObjectToken&& other) noexcept
        : identity_(std::move(other.identity_)), lifetime_(std::move(other.lifetime_)),
          api_(std::move(other.api_)), handle_(std::exchange(other.handle_, 0)), weak_(other.weak_) {}
    MonoObjectToken(const MonoObjectToken&) = delete;
    MonoObjectToken& operator=(const MonoObjectToken&) = delete;
    bool is_null() const override { return handle_ == 0; }
    bool is_weak() const noexcept { return weak_; }
    std::uint32_t handle() const noexcept { return handle_; }
    const std::shared_ptr<Api>& api() const noexcept { return api_; }
    const std::shared_ptr<const int>& identity() const noexcept { return identity_; }
    const std::shared_ptr<BackendLifetime>& lifetime() const noexcept { return lifetime_; }
    void* target() const noexcept {
        return (api_ && handle_ && api_->gchandle_get_target) ? api_->gchandle_get_target(handle_) : nullptr;
    }
private:
    void release() noexcept {
        if (!handle_ || !api_ || !api_->gchandle_free || !lifetime_) return;
        const auto handle = handle_;
        handle_ = 0;
        auto lifetime = lifetime_;
        auto api = api_;
        try {
            execute_sync(lifetime->executor, [lifetime, api, handle] {
                std::lock_guard<std::mutex> lock(lifetime->mutex);
                if (lifetime->live_handles.erase(handle) == 1)
                    api->gchandle_free(handle);
            });
        } catch (...) {
            lifetime->executor->report_failure(std::current_exception());
        }
    }
    std::shared_ptr<const int> identity_;
    std::shared_ptr<BackendLifetime> lifetime_;
    // Owned copy of the Api table so a token can still release its handle after the
    // backend has been destroyed, as long as Mono itself remains loaded.
    std::shared_ptr<Api> api_;
    std::uint32_t handle_ = 0;
    bool weak_ = false;
};
class MonoFieldToken final : public FieldToken {
public:
    std::shared_ptr<const int> identity;
    std::uint64_t generation = 0;
    void* field = nullptr;      // MonoClassField*
    void* klass = nullptr;      // declaring MonoClass*
    std::uint32_t flags = 0;    // Mono field attributes (FIELD_ATTRIBUTE_*)
    FieldSpec spec;
};
Error error(ErrorCode code, Stage stage, std::string message) {
    return {code, stage, std::move(message)};
}

// Hook-safe scalar access. It never queues work; the current target thread is
// attached to the Mono domain for the duration of one read or write.
class MonoHookSafeAccessBackend final : public HookSafeAccessBackend {
public:
    using BindField = std::function<Result<std::shared_ptr<const FieldToken>>(const FieldSpec&)>;
    using Generation = std::function<std::uint64_t()>;

    MonoHookSafeAccessBackend(Api api, void* domain,
                              std::shared_ptr<BackendLifetime> lifetime,
                              std::shared_ptr<const int> identity,
                              BindField bind, Generation generation)
        : api_(api), domain_(domain), lifetime_(std::move(lifetime)),
          identity_(std::move(identity)), bind_(std::move(bind)), generation_(std::move(generation)) {}

    Result<HookSafeFieldBinding> bind_field(const FieldSpec& spec) override {
        try {
        if (spec.kind != FieldKind::Instance)
            return error(ErrorCode::UnsupportedValueType, Stage::Bind, "hook-safe access requires an instance field");
        // The copied bind service schedules first and checks the lifetime on the
        // executor. Never hold access_mutex while waiting for that executor.
        Result<std::shared_ptr<const FieldToken>> bound = bind_(spec);
        if (!bound) return std::move(bound).error();
        const auto* token = dynamic_cast<const MonoFieldToken*>(bound.value().get());
        if (!token) return error(ErrorCode::BackendFailure, Stage::Bind, "field token is not a Mono field");
        constexpr std::uint32_t init_only = 0x0020;
        constexpr std::uint32_t literal = 0x0040;
        if (token->flags & (init_only | literal))
            return error(ErrorCode::ReadOnlyField, Stage::Bind, "hook-safe field is read-only");
        HookSafeFieldBinding result;
        result.generation = token->generation;
        if (generation_ && result.generation != generation_())
            return error(ErrorCode::BindingExpired, Stage::Bind, "callback metadata changed during binding");
        result.value_type = spec.value_type;
        result.native_field = token->field;
        result.token = std::move(bound).value();
        return result;
        } catch (const std::exception& exception) {
            return error(ErrorCode::BackendFailure, Stage::Bind, exception.what());
        } catch (...) {
            return error(ErrorCode::BackendFailure, Stage::Bind, "callback binding service threw");
        }
    }

    Result<std::int32_t> read_i32(const HookSafeFieldBinding& field, void* object) override {
        return read_scalar<std::int32_t>(field, object, ValueType::Int32);
    }
    Result<std::int64_t> read_i64(const HookSafeFieldBinding& field, void* object) override {
        return read_scalar<std::int64_t>(field, object, ValueType::Int64);
    }
    Result<float> read_f32(const HookSafeFieldBinding& field, void* object) override {
        return read_scalar<float>(field, object, ValueType::Float32);
    }
    Result<double> read_f64(const HookSafeFieldBinding& field, void* object) override {
        return read_scalar<double>(field, object, ValueType::Float64);
    }
    Result<void> write_i32(const HookSafeFieldBinding& field, void* object,
                           std::int32_t value) override {
        return write_scalar<std::int32_t>(field, object, value, ValueType::Int32);
    }
    Result<void> write_i64(const HookSafeFieldBinding& field, void* object,
                           std::int64_t value) override {
        return write_scalar<std::int64_t>(field, object, value, ValueType::Int64);
    }
    Result<void> write_f32(const HookSafeFieldBinding& field, void* object,
                           float value) override {
        return write_scalar<float>(field, object, value, ValueType::Float32);
    }
    Result<void> write_f64(const HookSafeFieldBinding& field, void* object,
                           double value) override {
        return write_scalar<double>(field, object, value, ValueType::Float64);
    }

private:
    bool valid() const noexcept {
        return domain_ && lifetime_ && lifetime_->disconnected.load(std::memory_order_acquire) == false &&
               api_.domain_get && api_.thread_attach && api_.thread_detach &&
               api_.field_get_value && api_.field_set_value;
    }

    template <class T>
    Result<T> read_scalar(const HookSafeFieldBinding& field, void* object, ValueType expected) {
        std::lock_guard<std::mutex> lock(lifetime_->access_mutex);
        if (!valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono hook-safe backend is unavailable");
        if (field.generation != lifetime_->current_generation())
            return error(ErrorCode::BindingExpired, Stage::Invoke, "hook-safe binding generation is stale");
        const auto* token = dynamic_cast<const MonoFieldToken*>(field.token.get());
        if (!token || token->identity != identity_ || token->field != field.native_field)
            return error(ErrorCode::WrongRuntime, Stage::Invoke, "invalid hook-safe field token");
        if (!field.native_field || !object || field.value_type != expected ||
            token->spec.value_type != expected || token->generation != field.generation)
            return error(ErrorCode::InvalidArgument, Stage::Invoke, "invalid hook-safe field binding");
        ThreadAccess access(api_, domain_);
        if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
        std::array<std::byte, 16> storage{};
        api_.field_get_value(object, field.native_field, storage.data());
        T value{};
        std::memcpy(&value, storage.data(), sizeof(value));
        return value;
    }

    template <class T>
    Result<void> write_scalar(const HookSafeFieldBinding& field, void* object,
                              T value, ValueType expected) {
        std::lock_guard<std::mutex> lock(lifetime_->access_mutex);
        if (!valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono hook-safe backend is unavailable");
        if (field.generation != lifetime_->current_generation())
            return error(ErrorCode::BindingExpired, Stage::Invoke, "hook-safe binding generation is stale");
        const auto* token = dynamic_cast<const MonoFieldToken*>(field.token.get());
        if (!token || token->identity != identity_ || token->field != field.native_field)
            return error(ErrorCode::WrongRuntime, Stage::Invoke, "invalid hook-safe field token");
        if (!field.native_field || !object || field.value_type != expected ||
            token->spec.value_type != expected || token->generation != field.generation)
            return error(ErrorCode::InvalidArgument, Stage::Invoke, "invalid hook-safe field binding");
        ThreadAccess access(api_, domain_);
        if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
        std::array<std::byte, 16> storage{};
        std::memcpy(storage.data(), &value, sizeof(value));
        api_.field_set_value(object, field.native_field, storage.data());
        return {};
    }

    Api api_;
    void* domain_ = nullptr;
    std::shared_ptr<BackendLifetime> lifetime_;
    std::shared_ptr<const int> identity_;
    BindField bind_;
    Generation generation_;
};

Result<std::u16string> utf16(const std::string& input) {
    std::u16string output;
    for (std::size_t i = 0; i < input.size();) {
        const auto first = static_cast<unsigned char>(input[i++]);
        std::uint32_t point = first;
        unsigned int remaining = 0;
        std::uint32_t minimum = 0;
        if (first >= 0xc2 && first <= 0xdf) { remaining = 1; point &= 0x1f; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { remaining = 2; point &= 0x0f; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { remaining = 3; point &= 0x07; minimum = 0x10000; }
        else if (first >= 0x80) return error(ErrorCode::EncodingError, Stage::Invoke, "invalid UTF-8 leading byte");
        if (input.size() - i < remaining) return error(ErrorCode::EncodingError, Stage::Invoke, "truncated UTF-8 sequence");
        for (unsigned int n = 0; n < remaining; ++n) {
            const auto next = static_cast<unsigned char>(input[i++]);
            if ((next & 0xc0) != 0x80) return error(ErrorCode::EncodingError, Stage::Invoke, "invalid UTF-8 continuation");
            point = (point << 6) | (next & 0x3f);
        }
        if (point < minimum || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff))
            return error(ErrorCode::EncodingError, Stage::Invoke, "invalid Unicode scalar");
        if (point < 0x10000) output.push_back(static_cast<char16_t>(point));
        else {
            point -= 0x10000;
            output.push_back(static_cast<char16_t>(0xd800 + (point >> 10)));
            output.push_back(static_cast<char16_t>(0xdc00 + (point & 0x3ff)));
        }
    }
    return output;
}
Result<std::string> utf8(const Api& api, void* object) {
    const auto length = api.string_length(object);
    const auto* characters = api.string_chars(object);
    if (length < 0 || (length != 0 && !characters))
        return error(ErrorCode::BackendFailure, Stage::Invoke, "invalid Mono string storage");
    std::string output;
    for (int i = 0; i < length; ++i) {
        std::uint32_t point = characters[i];
        if (point >= 0xd800 && point <= 0xdbff) {
            if (++i == length || characters[i] < 0xdc00 || characters[i] > 0xdfff)
                return error(ErrorCode::EncodingError, Stage::Invoke, "unpaired UTF-16 high surrogate");
            point = 0x10000 + ((point - 0xd800) << 10) + (characters[i] - 0xdc00);
        } else if (point >= 0xdc00 && point <= 0xdfff)
            return error(ErrorCode::EncodingError, Stage::Invoke, "unpaired UTF-16 low surrogate");
        if (point < 0x80) output.push_back(static_cast<char>(point));
        else if (point < 0x800) {
            output.push_back(static_cast<char>(0xc0 | (point >> 6)));
            output.push_back(static_cast<char>(0x80 | (point & 0x3f)));
        } else if (point < 0x10000) {
            output.push_back(static_cast<char>(0xe0 | (point >> 12)));
            output.push_back(static_cast<char>(0x80 | ((point >> 6) & 0x3f)));
            output.push_back(static_cast<char>(0x80 | (point & 0x3f)));
        } else {
            output.push_back(static_cast<char>(0xf0 | (point >> 18)));
            output.push_back(static_cast<char>(0x80 | ((point >> 12) & 0x3f)));
            output.push_back(static_cast<char>(0x80 | ((point >> 6) & 0x3f)));
            output.push_back(static_cast<char>(0x80 | (point & 0x3f)));
        }
    }
    return output;
}
int mono_type(ValueType type) noexcept {
    switch (type) {
    case ValueType::Void: return 0x01;
    case ValueType::Boolean: return 0x02;
    case ValueType::Int32: return 0x08;
    case ValueType::Int64: return 0x0a;
    case ValueType::Float32: return 0x0c;
    case ValueType::Float64: return 0x0d;
    case ValueType::String: return 0x0e;
    case ValueType::Object: return 0x1c;   // MONO_TYPE_OBJECT
    }
    return -1;
}
// MonoTypeEnum reference-type codes that can carry a managed object. Objects may
// surface as CLASS, OBJECT, SZARRAY, ARRAY, STRING or GENERICINST. Codes follow the
// MonoTypeEnum values in mono/metadata/blob.h (tag mono-6.12.0.206).
bool mono_is_object_type(int code) noexcept {
    switch (code) {
    case 0x0e:   // MONO_TYPE_STRING
    case 0x12:   // MONO_TYPE_CLASS
    case 0x14:   // MONO_TYPE_ARRAY
    case 0x15:   // MONO_TYPE_GENERICINST
    case 0x1c:   // MONO_TYPE_OBJECT
    case 0x1d:   // MONO_TYPE_SZARRAY
        return true;
    default:
        return false;
    }
}
struct MonoToken final : MethodToken {
    std::shared_ptr<const int> identity;
    std::uint64_t generation = 0;
    void* method = nullptr;
    MethodSpec spec;
};
std::string simple_image_name(std::string name) {
    const auto extension = name.rfind('.');
    if (extension != std::string::npos &&
        (name.substr(extension) == ".dll" || name.substr(extension) == ".exe"))
        name.resize(extension);
    return name;
}
Result<void*> loaded_domain_image(const Api& api, const std::string& requested) {
    auto* corlib = api.get_corlib();
    if (!corlib) return error(ErrorCode::BackendUnavailable, Stage::Bind, "Mono core library unavailable");
    auto* klass = api.class_from_name(corlib, "System", "AppDomain");
    if (!klass) return error(ErrorCode::BackendUnavailable, Stage::Bind, "System.AppDomain unavailable");
    auto* current_method = api.class_get_method_from_name(klass, "get_CurrentDomain", 0);
    auto* assemblies_method = api.class_get_method_from_name(klass, "GetAssemblies", 0);
    if (!current_method || !assemblies_method)
        return error(ErrorCode::BackendUnavailable, Stage::Bind, "domain assembly enumeration unavailable");
    void* exception = nullptr;
    auto* current = api.runtime_invoke(current_method, nullptr, nullptr, &exception);
    if (exception || !current)
        return error(ErrorCode::BackendFailure, Stage::Bind, "current domain query failed");
    Root domain_root(api, current);
    if (!domain_root.valid()) return error(ErrorCode::BackendFailure, Stage::Bind, "domain root allocation failed");
    auto* domain_object = domain_root.get();
    if (!domain_object) return error(ErrorCode::BackendFailure, Stage::Bind, "domain root target unavailable");
    auto* assemblies = api.runtime_invoke(assemblies_method, domain_object, nullptr, &exception);
    if (exception || !assemblies)
        return error(ErrorCode::BackendFailure, Stage::Bind, "domain assembly enumeration failed");
    Root assemblies_root(api, assemblies);
    if (!assemblies_root.valid()) return error(ErrorCode::BackendFailure, Stage::Bind, "assembly array root allocation failed");
    const auto target = simple_image_name(requested);
    void* match = nullptr;
    auto* assemblies_object = assemblies_root.get();
    if (!assemblies_object) return error(ErrorCode::BackendFailure, Stage::Bind, "assembly array root target unavailable");
    const auto count = api.array_length(assemblies_object);
    for (std::uintptr_t index = 0; index < count; ++index) {
        void* reflection = nullptr;
        const auto* address = api.array_addr_with_size(assemblies_object, sizeof(void*), index);
        if (!address) return error(ErrorCode::BackendFailure, Stage::Bind, "assembly array element unavailable");
        std::memcpy(&reflection, address, sizeof(void*));
        auto* assembly = reflection ? api.reflection_assembly_get_assembly(reflection) : nullptr;
        auto* image = assembly ? api.assembly_get_image(assembly) : nullptr;
        const auto* name = image ? api.image_get_name(image) : nullptr;
        if (!name || simple_image_name(name) != target) continue;
        if (match && match != image)
            return error(ErrorCode::AmbiguousBinding, Stage::Bind, "multiple domain images match " + requested);
        match = image;
    }
    if (!match) return error(ErrorCode::BindingNotFound, Stage::Bind, "domain image unavailable: " + requested);
    return match;
}
class MonoBackend final : public Backend {
public:
    ~MonoBackend() override {
        std::lock_guard<std::mutex> lock(lifetime_->access_mutex);
        lifetime_->disconnected.store(true, std::memory_order_release);
    }
    explicit MonoBackend(MonoOptions options) : options_(std::move(options)) {
        executor_ = options_.executor;
        lifetime_->executor = executor_;
        lifetime_->metadata_epoch = options_.metadata_epoch;
    }
    Result<void> connect() override;
    Result<void> connect_impl();
    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec& spec) override;
    Result<std::shared_ptr<const MethodToken>> bind_impl(const MethodSpec& spec);
    Result<Value> invoke(const MethodToken& token, const std::vector<Value>& arguments) override;
    Result<Value> invoke_impl(const MethodToken& token, const std::vector<Value>& arguments);
    Result<Value> invoke_instance(const MethodToken& method, const ObjectToken& target,
                                  const std::vector<Value>& arguments) override;
    Result<Value> invoke_instance_impl(const MethodToken& method, const ObjectToken& target,
                                      const std::vector<Value>& arguments);
    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec& spec) override;
    Result<std::shared_ptr<const FieldToken>> bind_field_impl(const FieldSpec& spec);
    Result<Value> read_field(const FieldToken& field) override;
    Result<Value> read_field_impl(const FieldToken& field);
    Result<Value> read_field_instance(const FieldToken& field, const ObjectToken& target) override;
    Result<Value> read_field_instance_impl(const FieldToken& field, const ObjectToken& target);
    Result<void> write_field(const FieldToken& field, const Value& value) override;
    Result<void> write_field_impl(const FieldToken& field, const Value& value);
    Result<void> write_field_instance(const FieldToken& field, const ObjectToken& target,
                                      const Value& value) override;
    Result<void> write_field_instance_impl(const FieldToken& field, const ObjectToken& target,
                                           const Value& value);
    Result<ObjectRef> retain_object(const Value& value) override;
    Result<ObjectRef> retain_object_impl(const Value& value);
    Result<WeakRef> make_weak(const ObjectRef& object) override;
    Result<WeakRef> make_weak_impl(const ObjectRef& object);
    Result<ObjectRef> promote_weak(const WeakRef& weak) override;
    Result<ObjectRef> promote_weak_impl(const WeakRef& weak);
    std::uint64_t binding_generation() const noexcept override;
    bool stable_bindings() const noexcept override;
    Result<std::shared_ptr<HookSafeAccessBackend>> hook_safe_backend() override;
    void disconnect() override;
    void disconnect_impl();
private:
    bool matches(void* type, ValueType expected) const {
        if (!type || api_.type_is_byref(type)) return false;
        auto code = api_.type_get_type(type);
        // Enums are MonoType kind VALUETYPE (0x11). Compare their underlying
        // storage type instead, so Stat.StatTypes can bind as Int32.
        if (code == 0x11 && api_.type_get_underlying_type) {  // MONO_TYPE_VALUETYPE
            void* underlying = api_.type_get_underlying_type(type);
            if (underlying && underlying != type) code = api_.type_get_type(underlying);
        }
        if (expected == ValueType::Object) return mono_is_object_type(code);
        return code == mono_type(expected);
    }
    Result<bool> generic_method(void* image, void* method) const {
        // ECMA-335 GenericParam.Owner is a TypeOrMethodDef coded index.
        auto* table = api_.image_get_table_info(image, 0x2a);
        if (!table) return error(ErrorCode::BackendFailure, Stage::Bind, "generic parameter metadata unavailable");
        const auto owner = ((api_.method_get_token(method) & 0x00ffffffu) << 1) | 1u;
        const auto rows = api_.table_info_get_rows(table);
        if (rows < 0) return error(ErrorCode::BackendFailure, Stage::Bind, "invalid generic parameter metadata");
        for (int row = 0; row < rows; ++row)
            if (api_.metadata_decode_row_col(table, row, 2) == owner) return true;
        return false;
    }
    std::string exception_text(void* exception) const;
    // Convert one argument value into a raw pointer for runtime_invoke, rooting strings
    // and object arguments for the duration of the call.
    Result<void*> pack_argument(const Value& value, ValueType expected, std::vector<Root>& roots);
    // Convert a boxed/raw managed value into a Value, handling strings and objects.
    Result<Value> unpack_result(void* object, ValueType expected, std::vector<Root>& roots);
    Result<std::shared_ptr<MonoObjectToken>> new_handle(void* object, bool weak);
    Result<Value> read_value_from(void* storage, void* type, ValueType expected, std::vector<Root>& roots);
    Result<void> write_value_to(void* storage, void* type, const Value& value, ValueType expected);
    void* track_image(const std::string& assembly, void* image) {
        auto it = image_generations_.find(assembly);
        if (it == image_generations_.end()) {
            // First observation establishes the baseline; no invalidation yet.
            image_generations_.emplace(assembly, image);
        } else if (it->second != image) {
            it->second = image;
            lifetime_->generation.fetch_add(1, std::memory_order_acq_rel);
        }
        return image;
    }
    template <class Function>
    auto on_executor(Function&& function) -> decltype(function()) {
        return execute_sync(executor_, std::forward<Function>(function));
    }
    MonoOptions options_;
    std::shared_ptr<Executor> executor_;
    Api api_;
    // Owned, shareable copy of the Api table handed to object tokens so they can
    // release handles after the backend is destroyed. Populated at connect().
    std::shared_ptr<Api> api_table_ = std::make_shared<Api>();
    void* domain_ = nullptr;
    std::shared_ptr<const int> identity_ = std::make_shared<const int>(0);
    std::shared_ptr<BackendLifetime> lifetime_ = std::make_shared<BackendLifetime>();
    std::unordered_map<std::string, void*> image_generations_;
};
// Promote a strong-handle Result into a Value carrying an ObjectRef.
Result<Value> object_value(Result<std::shared_ptr<MonoObjectToken>> handle) {
    if (!handle) return std::move(handle).error();
    return Value(ObjectRef(std::move(handle).value()));
}
void MonoBackend::disconnect() {
    on_executor([this] { disconnect_impl(); });
}
Result<void> MonoBackend::connect() {
    return on_executor([this] { return connect_impl(); });
}
Result<std::shared_ptr<const MethodToken>> MonoBackend::bind(const MethodSpec& spec) {
    return on_executor([this, &spec] { return bind_impl(spec); });
}
Result<Value> MonoBackend::invoke(const MethodToken& token, const std::vector<Value>& arguments) {
    return on_executor([this, &token, &arguments] { return invoke_impl(token, arguments); });
}
Result<Value> MonoBackend::invoke_instance(const MethodToken& method, const ObjectToken& target,
                                            const std::vector<Value>& arguments) {
    return on_executor([this, &method, &target, &arguments] {
        return invoke_instance_impl(method, target, arguments);
    });
}
Result<std::shared_ptr<const FieldToken>> MonoBackend::bind_field(const FieldSpec& spec) {
    return on_executor([this, &spec] { return bind_field_impl(spec); });
}
Result<Value> MonoBackend::read_field(const FieldToken& field) {
    return on_executor([this, &field] { return read_field_impl(field); });
}
Result<Value> MonoBackend::read_field_instance(const FieldToken& field, const ObjectToken& target) {
    return on_executor([this, &field, &target] { return read_field_instance_impl(field, target); });
}
Result<void> MonoBackend::write_field(const FieldToken& field, const Value& value) {
    return on_executor([this, &field, &value] { return write_field_impl(field, value); });
}
Result<void> MonoBackend::write_field_instance(const FieldToken& field, const ObjectToken& target,
                                                const Value& value) {
    return on_executor([this, &field, &target, &value] {
        return write_field_instance_impl(field, target, value);
    });
}
Result<ObjectRef> MonoBackend::retain_object(const Value& value) {
    return on_executor([this, &value] { return retain_object_impl(value); });
}
Result<WeakRef> MonoBackend::make_weak(const ObjectRef& object) {
    return on_executor([this, &object] { return make_weak_impl(object); });
}
Result<ObjectRef> MonoBackend::promote_weak(const WeakRef& weak) {
    return on_executor([this, &weak] { return promote_weak_impl(weak); });
}

void MonoBackend::disconnect_impl() {
    if (!lifetime_) return;
    std::unique_lock<std::mutex> access_lock(lifetime_->access_mutex, std::try_to_lock);
    if (!access_lock.owns_lock())
        throw std::runtime_error("Mono callback access is still draining");
    if (domain_ && api_.domain_get && api_.thread_attach && api_.thread_detach) {
        ThreadAccess access(api_, domain_);
        if (!access.valid()) throw std::runtime_error("Mono thread access failed during disconnect");
        lifetime_->disconnected.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(lifetime_->mutex);
        if (lifetime_->api && lifetime_->api->gchandle_free) {
            for (const auto handle : lifetime_->live_handles)
                lifetime_->api->gchandle_free(handle);
        }
        lifetime_->live_handles.clear();
    } else {
        lifetime_->disconnected.store(true, std::memory_order_release);
    }
    domain_ = nullptr;
}
Result<void> MonoBackend::connect_impl() {
    if (!options_.symbols) return error(ErrorCode::InvalidArgument, Stage::Connect, "Mono symbol source required");
    std::string missing;
#define MB_LOAD(member) \
    api_.member = reinterpret_cast<decltype(api_.member)>(options_.symbols->find("mono_" #member)); \
    if (!api_.member) { if (!missing.empty()) missing += ", "; missing += "mono_" #member; }
    MB_LOAD(get_root_domain)
    MB_LOAD(domain_get)
    MB_LOAD(domain_set)
    MB_LOAD(thread_attach)
    MB_LOAD(thread_detach)
    if (!options_.image_resolver) {
        MB_LOAD(get_corlib)
        MB_LOAD(class_get_method_from_name)
        MB_LOAD(reflection_assembly_get_assembly)
        MB_LOAD(assembly_get_image)
        MB_LOAD(image_get_name)
        MB_LOAD(array_length)
        MB_LOAD(array_addr_with_size)
    }
    MB_LOAD(class_from_name)
    MB_LOAD(class_get_methods)
    MB_LOAD(method_get_name)
    MB_LOAD(method_get_flags)
    MB_LOAD(method_get_token)
    MB_LOAD(image_get_table_info)
    MB_LOAD(table_info_get_rows)
    MB_LOAD(metadata_decode_row_col)
    MB_LOAD(method_signature)
    MB_LOAD(signature_get_param_count)
    MB_LOAD(signature_get_call_conv)
    MB_LOAD(signature_get_params)
    MB_LOAD(signature_get_return_type)
    MB_LOAD(type_is_byref)
    MB_LOAD(type_get_type)
    // Optional: only needed to bind enum fields/parameters by storage type.
    api_.type_get_underlying_type = reinterpret_cast<decltype(api_.type_get_underlying_type)>(
        options_.symbols->find("mono_type_get_underlying_type"));
    MB_LOAD(runtime_invoke)
    MB_LOAD(object_unbox)
    MB_LOAD(object_get_class)
    MB_LOAD(class_get_type)
    MB_LOAD(class_get_name)
    MB_LOAD(class_get_namespace)
    MB_LOAD(gchandle_new)
    MB_LOAD(gchandle_get_target)
    MB_LOAD(gchandle_free)
    MB_LOAD(string_new_utf16)
    MB_LOAD(string_length)
    MB_LOAD(string_chars)
#undef MB_LOAD
    api_.object_to_string = reinterpret_cast<decltype(api_.object_to_string)>(options_.symbols->find("mono_object_to_string"));
    // Optional capabilities: weak references and field access may be absent from a
    // trimmed runtime. Their absence makes the corresponding operations report
    // UnsupportedValueType instead of failing with a missing export.
    api_.gchandle_new_weakref = reinterpret_cast<decltype(api_.gchandle_new_weakref)>(options_.symbols->find("mono_gchandle_new_weakref"));
    api_.class_get_field_from_name = reinterpret_cast<decltype(api_.class_get_field_from_name)>(options_.symbols->find("mono_class_get_field_from_name"));
    api_.field_get_flags = reinterpret_cast<decltype(api_.field_get_flags)>(options_.symbols->find("mono_field_get_flags"));
    api_.field_get_offset = reinterpret_cast<decltype(api_.field_get_offset)>(options_.symbols->find("mono_field_get_offset"));
    api_.field_get_type = reinterpret_cast<decltype(api_.field_get_type)>(options_.symbols->find("mono_field_get_type"));
    api_.field_get_parent = reinterpret_cast<decltype(api_.field_get_parent)>(options_.symbols->find("mono_field_get_parent"));
    api_.class_vtable = reinterpret_cast<decltype(api_.class_vtable)>(options_.symbols->find("mono_class_vtable"));
    api_.field_get_value = reinterpret_cast<decltype(api_.field_get_value)>(options_.symbols->find("mono_field_get_value"));
    api_.field_set_value = reinterpret_cast<decltype(api_.field_set_value)>(options_.symbols->find("mono_field_set_value"));
    api_.field_get_value_object = reinterpret_cast<decltype(api_.field_get_value_object)>(options_.symbols->find("mono_field_get_value_object"));
    api_.field_static_get_value = reinterpret_cast<decltype(api_.field_static_get_value)>(options_.symbols->find("mono_field_static_get_value"));
    api_.field_static_set_value = reinterpret_cast<decltype(api_.field_static_set_value)>(options_.symbols->find("mono_field_static_set_value"));
    api_.value_box = reinterpret_cast<decltype(api_.value_box)>(options_.symbols->find("mono_value_box"));
    if (!missing.empty()) return error(ErrorCode::BackendUnavailable, Stage::Connect, "missing Mono exports: " + missing);
    domain_ = options_.domain ? options_.domain : api_.get_root_domain();
    if (!domain_) return error(ErrorCode::BackendUnavailable, Stage::Connect, "Mono root domain is unavailable");
    {
        ThreadAccess access(api_, domain_);
        if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Connect,
                                          "Mono thread attachment failed");
    }
    // Publish the resolved symbol table to tokens so a handle released after backend
    // destruction still reaches the loaded Mono module through its own copy, and to the
    // shared lifetime so disconnect() can drain the handle registry.
    *api_table_ = api_;
    lifetime_->api = api_table_;
    return {};
}
Result<std::shared_ptr<const MethodToken>> MonoBackend::bind_impl(const MethodSpec& spec) {
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Bind, "Mono backend disconnected");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Bind, "Mono thread attachment or domain switch failed");
    if (spec.name.owner.name.find('`') != std::string::npos)
        return error(ErrorCode::SignatureMismatch, Stage::Bind, "open generic types are unsupported");
    auto resolved = options_.image_resolver
        ? options_.image_resolver(domain_, spec.name.owner.assembly)
        : loaded_domain_image(api_, spec.name.owner.assembly);
    if (!resolved) return std::move(resolved).error();
    auto* image = track_image(spec.name.owner.assembly, resolved.value());
    if (!image) return error(ErrorCode::BindingNotFound, Stage::Bind, "domain image resolver returned null");
    const auto generation = lifetime_->current_generation();
    auto* klass = api_.class_from_name(image, spec.name.owner.name_space.c_str(), spec.name.owner.name.c_str());
    if (!klass) return error(ErrorCode::BindingNotFound, Stage::Bind, "Mono type unavailable: " + spec.name.owner.name);
    void* iterator = nullptr;
    void* match = nullptr;
    bool named = false;
    while (auto* method = api_.class_get_methods(klass, &iterator)) {
        const auto* name = api_.method_get_name(method);
        if (!name || spec.name.name != name) continue;
        named = true;
        std::uint32_t implementation = 0;
        constexpr std::uint32_t static_flag = 0x0010;
        const bool is_static = (api_.method_get_flags(method, &implementation) & static_flag) != 0;
        if (is_static != (spec.kind == MethodKind::Static)) continue;
        auto generic = generic_method(image, method);
        if (!generic) return std::move(generic).error();
        if (generic.value()) continue;
        auto* signature = api_.method_signature(method);
        if (!signature) continue;
        const auto convention = api_.signature_get_call_conv(signature);
        // Mono marks Windows InternalCall signatures CDECL in mono/metadata/loader.c.
        constexpr std::uint32_t internal_call = 0x1000;
        const bool supported_convention = convention == 0 ||
            (convention == 1 && (implementation & internal_call) != 0);
        if (!supported_convention ||
            api_.signature_get_param_count(signature) != spec.parameters.size() ||
            !matches(api_.signature_get_return_type(signature), spec.result)) continue;
        void* parameters = nullptr;
        bool compatible = true;
        for (auto expected : spec.parameters) {
            if (expected == ValueType::Void || !matches(api_.signature_get_params(signature, &parameters), expected)) {
                compatible = false;
                break;
            }
        }
        if (!compatible) continue;
        if (match) return error(ErrorCode::AmbiguousBinding, Stage::Bind, "multiple exact method matches: " + spec.name.name);
        match = method;
    }
    if (!match) return error(named ? ErrorCode::SignatureMismatch : ErrorCode::BindingNotFound,
        Stage::Bind, "exact method signature unavailable: " + spec.name.name);
    auto token = std::make_shared<MonoToken>();
    token->identity = identity_;
    token->generation = generation;
    token->method = match;
    token->spec = spec;
    return std::shared_ptr<const MethodToken>(std::move(token));
}
std::string MonoBackend::exception_text(void* exception) const {
    Root root(api_, exception);
    if (!root.valid()) return "managed exception (root creation failed)";
    auto* exception_object = root.get();
    if (!exception_object) return "managed exception (root target unavailable)";
    auto* klass = api_.object_get_class(exception_object);
    const char* space = klass ? api_.class_get_namespace(klass) : nullptr;
    const char* name = klass ? api_.class_get_name(klass) : nullptr;
    std::string message = space ? space : "";
    if (!message.empty()) message += ".";
    message += name ? name : "ManagedException";
    if (!api_.object_to_string) return message;
    void* secondary = nullptr;
    auto* text = api_.object_to_string(exception_object, &secondary);
    if (secondary || !text) return message + " (exception formatting failed)";
    Root text_root(api_, text);
    if (!text_root.valid()) return message;
    auto* text_object = text_root.get();
    if (!text_object) return message + " (exception text unavailable)";
    auto decoded = utf8(api_, text_object);
    return decoded ? std::move(decoded).value() : message + " (invalid exception text)";
}
Result<Value> MonoBackend::invoke_impl(const MethodToken& raw, const std::vector<Value>& arguments) {
    const auto* token = dynamic_cast<const MonoToken*>(&raw);
    if (!token || token->identity != identity_) return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono method token");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono method binding is stale at execution");
    if (token->spec.kind != MethodKind::Static)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "instance method requires a managed target");
    if (arguments.size() != token->spec.parameters.size())
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "argument count differs from bound signature");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    auto storage = arguments;
    std::vector<void*> parameters(arguments.size());
    std::vector<Root> roots;
    roots.reserve(arguments.size());
    for (std::size_t i = 0; i < storage.size(); ++i) {
        if (detail::value_type(storage[i]) != token->spec.parameters[i])
            return error(ErrorCode::SignatureMismatch, Stage::Invoke, "argument type differs from bound signature");
        if (auto* text = std::get_if<std::string>(&storage[i])) {
            auto converted = utf16(*text);
            if (!converted) return std::move(converted).error();
            if (converted.value().size() > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)()))
                return error(ErrorCode::InvalidArgument, Stage::Invoke, "string exceeds Mono length limit");
            auto* object = api_.string_new_utf16(domain_,
                reinterpret_cast<const std::uint16_t*>(converted.value().data()),
                static_cast<std::int32_t>(converted.value().size()));
            if (!object) return error(ErrorCode::NullResult, Stage::Invoke, "Mono string allocation returned null");
            roots.emplace_back(api_, object);
            if (!roots.back().valid()) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono argument root creation failed");
            parameters[i] = roots.back().get();
            if (!parameters[i]) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono argument root target unavailable");
        } else if (auto* ref = std::get_if<ObjectRef>(&storage[i])) {
            // Object arguments pass the managed target address, not the C++ wrapper.
            if (ref->is_null()) {
                parameters[i] = nullptr;
            } else {
                const auto* object = dynamic_cast<const MonoObjectToken*>(ref->token().get());
                if (!object || object->identity() != identity_)
                    return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono object argument");
                parameters[i] = object->target();
                if (!parameters[i])
                    return error(ErrorCode::ObjectCollected, Stage::Invoke, "object argument target is unavailable");
            }
        } else {
            std::visit([&](auto& scalar) { parameters[i] = &scalar; }, storage[i]);
        }
    }
    void* exception = nullptr;
    auto* object = api_.runtime_invoke(token->method, nullptr,
                                     parameters.empty() ? nullptr : parameters.data(), &exception);
    if (exception) return error(ErrorCode::ManagedException, Stage::Invoke, exception_text(exception));
    if (token->spec.result == ValueType::Void) return Value(std::monostate{});
    if (!object) return error(ErrorCode::NullResult, Stage::Invoke, "non-nullable managed result is null");
    Root result(api_, object);
    if (!result.valid()) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono result root creation failed");
    auto* result_object = result.get();
    if (!result_object) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono result root target unavailable");
    auto* klass = api_.object_get_class(result_object);
    if (!klass || !matches(api_.class_get_type(klass), token->spec.result))
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "boxed result type differs from bound signature");
    if (token->spec.result == ValueType::String) {
        auto text = utf8(api_, result_object);
        if (!text) return std::move(text).error();
        return Value(std::move(text).value());
    }
    if (token->spec.result == ValueType::Object)
        return object_value(new_handle(result_object, false));
    auto* data = api_.object_unbox(result_object);
    if (!data) return error(ErrorCode::BackendFailure, Stage::Invoke, "boxed result has no data");
    switch (token->spec.result) {
    case ValueType::Boolean: {
        std::uint8_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return Value(value != 0);
    }
    case ValueType::Int32: { std::int32_t value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Int64: { std::int64_t value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Float32: { float value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Float64: { double value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    default: return error(ErrorCode::SignatureMismatch, Stage::Invoke, "unsupported boxed result type");
    }
}
Result<Value> MonoBackend::invoke_instance_impl(const MethodToken& raw, const ObjectToken& target,
                                       const std::vector<Value>& arguments) {
    const auto* token = dynamic_cast<const MonoToken*>(&raw);
    if (!token || token->identity != identity_) return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono method token");
    const auto* object = dynamic_cast<const MonoObjectToken*>(&target);
    if (!object || object->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono object reference");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono method binding is stale at execution");
    if (token->spec.kind != MethodKind::Instance)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "static method does not take a managed target");
    if (object->is_null())
        return error(ErrorCode::NullObject, Stage::Invoke, "instance method invoked on the null object");
    if (arguments.size() != token->spec.parameters.size())
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "argument count differs from bound signature");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    // The target is already rooted through its strong handle; object arguments are
    // rooted through their own handles. Strings get temporary roots for the call.
    std::vector<void*> parameters(arguments.size());
    std::vector<Root> roots;
    roots.reserve(arguments.size());
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (detail::value_type(arguments[i]) != token->spec.parameters[i])
            return error(ErrorCode::SignatureMismatch, Stage::Invoke, "argument type differs from bound signature");
        if (auto* text = std::get_if<std::string>(&arguments[i])) {
            auto packed = pack_argument(arguments[i], token->spec.parameters[i], roots);
            if (!packed) return std::move(packed).error();
            parameters[i] = packed.value();
        } else if (auto* ref = std::get_if<ObjectRef>(&arguments[i])) {
            // Route object arguments through pack_argument so a foreign backend token
            // is rejected instead of dereferencing a failed dynamic_cast.
            auto packed = pack_argument(arguments[i], token->spec.parameters[i], roots);
            if (!packed) return std::move(packed).error();
            parameters[i] = packed.value();
        } else {
            std::visit([&](const auto& scalar) {
                using T = std::decay_t<decltype(scalar)>;
                if constexpr (std::is_same_v<T, std::monostate> || std::is_same_v<T, std::string> ||
                              std::is_same_v<T, ObjectRef>) {
                    parameters[i] = nullptr;
                } else {
                    // runtime_invoke reads the argument through the pointer; the scalar
                    // storage is const here so strip the const for the C ABI.
                    parameters[i] = const_cast<void*>(static_cast<const void*>(&scalar));
                }
            }, arguments[i]);
        }
    }
    void* exception = nullptr;
    auto* result = api_.runtime_invoke(token->method, object->target(),
                                     parameters.empty() ? nullptr : parameters.data(), &exception);
    if (exception) return error(ErrorCode::ManagedException, Stage::Invoke, exception_text(exception));
    if (token->spec.result == ValueType::Void) return Value(std::monostate{});
    if (!result) return error(ErrorCode::NullResult, Stage::Invoke, "non-nullable managed result is null");
    Root result_root(api_, result);
    if (!result_root.valid()) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono result root creation failed");
    auto* result_object = result_root.get();
    if (!result_object) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono result root target unavailable");
    auto* klass = api_.object_get_class(result_object);
    if (!klass || !matches(api_.class_get_type(klass), token->spec.result))
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "boxed result type differs from bound signature");
    if (token->spec.result == ValueType::String) {
        auto text = utf8(api_, result_object);
        if (!text) return std::move(text).error();
        return Value(std::move(text).value());
    }
    if (token->spec.result == ValueType::Object)
        return object_value(new_handle(result_object, false));
    auto* data = api_.object_unbox(result_object);
    if (!data) return error(ErrorCode::BackendFailure, Stage::Invoke, "boxed result has no data");
    switch (token->spec.result) {
    case ValueType::Boolean: {
        std::uint8_t value = 0; std::memcpy(&value, data, sizeof(value)); return Value(value != 0);
    }
    case ValueType::Int32: { std::int32_t value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Int64: { std::int64_t value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Float32: { float value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    case ValueType::Float64: { double value; std::memcpy(&value, data, sizeof(value)); return Value(value); }
    default: return error(ErrorCode::SignatureMismatch, Stage::Invoke, "unsupported boxed result type");
    }
}
Result<std::shared_ptr<MonoObjectToken>> MonoBackend::new_handle(void* object, bool weak) {
    if (!object) return std::make_shared<MonoObjectToken>(identity_, lifetime_, api_table_, 0, weak);
    if (weak && !api_.gchandle_new_weakref)
        return error(ErrorCode::UnsupportedValueType, Stage::Object, "Mono weak references are unavailable");
    const auto handle = weak ? api_.gchandle_new_weakref(object, 0) : api_.gchandle_new(object, 0);
    if (!handle) return error(ErrorCode::BackendFailure, Stage::Object, "Mono object handle allocation failed");
    // Register the live handle so stop() can actively invalidate it during release.
    {
        std::lock_guard<std::mutex> lock(lifetime_->mutex);
        lifetime_->live_handles.insert(handle);
    }
    return std::make_shared<MonoObjectToken>(identity_, lifetime_, api_table_, handle, weak);
}
Result<ObjectRef> MonoBackend::retain_object_impl(const Value& value) {
    const auto* object = std::get_if<ObjectRef>(&value);
    if (!object) return error(ErrorCode::SignatureMismatch, Stage::Object, "value is not an object reference");
    // An already-held object reference just re-shares its token. Empty means null.
    if (!object->token()) return ObjectRef{};
    // A reference produced by another runtime carries a foreign identity and must not
    // be re-shared under this backend's lifetime contract.
    const auto* token = dynamic_cast<const MonoObjectToken*>(object->token().get());
    if (!token || token->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Object, "foreign Mono object reference");
    return ObjectRef(object->token());
}
Result<WeakRef> MonoBackend::make_weak_impl(const ObjectRef& object) {
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Object, "Mono backend disconnected");
    if (object.is_null()) return WeakRef{};
    const auto* token = dynamic_cast<const MonoObjectToken*>(object.token().get());
    if (!token || token->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Object, "foreign Mono object reference");
    if (token->is_weak()) return WeakRef(object.token());   // already weak
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Object, "Mono thread access failed");
    auto weak = new_handle(token->target(), true);
    if (!weak) return std::move(weak).error();
    return WeakRef(std::move(weak).value());
}
Result<ObjectRef> MonoBackend::promote_weak_impl(const WeakRef& weak) {
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Object, "Mono backend disconnected");
    if (!weak.token()) return ObjectRef{};
    const auto* token = dynamic_cast<const MonoObjectToken*>(weak.token().get());
    if (!token || token->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Object, "foreign Mono weak reference");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Object, "Mono thread access failed");
    // Keep the object returned by the weak-handle lookup in a stack local while
    // creating the strong handle. A second weak lookup is not a valid promotion
    // check because the target may move between lookups, and comparing raw object
    // addresses can reject a successfully rooted object.
    void* target = token->target();
    if (!target) return error(ErrorCode::ObjectCollected, Stage::Object, "weak reference target was collected");
    auto strong = new_handle(target, false);
    if (!strong) return std::move(strong).error();
    return ObjectRef(std::move(strong).value());
}
std::uint64_t MonoBackend::binding_generation() const noexcept {
    return lifetime_->current_generation();
}
bool MonoBackend::stable_bindings() const noexcept {
    return options_.stable_bindings;
}
Result<std::shared_ptr<HookSafeAccessBackend>> MonoBackend::hook_safe_backend() {
    return on_executor([this]() -> Result<std::shared_ptr<HookSafeAccessBackend>> {
    if (!domain_ || !lifetime_) {
        return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    }
    auto backend = std::make_shared<MonoHookSafeAccessBackend>(
        api_, domain_, lifetime_, identity_,
        [self = this, lifetime = lifetime_, executor = executor_](const FieldSpec& spec) {
            if (lifetime->disconnected.load(std::memory_order_acquire))
                return Result<std::shared_ptr<const FieldToken>>(error(ErrorCode::NotRunning, Stage::Bind, "Mono backend disconnected"));
            return execute_sync(executor, [self, lifetime, spec]() -> Result<std::shared_ptr<const FieldToken>> {
                std::lock_guard<std::mutex> lock(lifetime->access_mutex);
                if (lifetime->disconnected.load(std::memory_order_acquire))
                    return error(ErrorCode::NotRunning, Stage::Bind, "Mono backend disconnected");
                return self->bind_field_impl(spec);
            });
        },
        [lifetime = lifetime_] { return lifetime->current_generation(); });
    return std::shared_ptr<HookSafeAccessBackend>(std::move(backend));
    });
}
Result<std::shared_ptr<const FieldToken>> MonoBackend::bind_field_impl(const FieldSpec& spec) {
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Bind, "Mono backend disconnected");
    // Field binding needs the lookup, attribute and type symbols together; a partially
    // present field API set is unusable and must report unsupported rather than call
    // through a null function pointer later.
    if (!api_.class_get_field_from_name || !api_.field_get_flags || !api_.field_get_type)
        return error(ErrorCode::UnsupportedValueType, Stage::Bind, "Mono field access is unavailable");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Bind, "Mono thread access failed");
    if (spec.name.owner.name.find('`') != std::string::npos)
        return error(ErrorCode::SignatureMismatch, Stage::Bind, "open generic types are unsupported");
    auto resolved = options_.image_resolver
        ? options_.image_resolver(domain_, spec.name.owner.assembly)
        : loaded_domain_image(api_, spec.name.owner.assembly);
    if (!resolved) return std::move(resolved).error();
    auto* image = track_image(spec.name.owner.assembly, resolved.value());
    if (!image) return error(ErrorCode::BindingNotFound, Stage::Bind, "domain image resolver returned null");
    const auto generation = lifetime_->current_generation();
    auto* klass = api_.class_from_name(image, spec.name.owner.name_space.c_str(), spec.name.owner.name.c_str());
    if (!klass) return error(ErrorCode::BindingNotFound, Stage::Bind, "Mono type unavailable: " + spec.name.owner.name);
    auto* field = api_.class_get_field_from_name(klass, spec.name.name.c_str());
    if (!field) return error(ErrorCode::BindingNotFound, Stage::Bind, "Mono field unavailable: " + spec.name.name);
    constexpr std::uint32_t static_flag = 0x0010;
    const std::uint32_t flags = api_.field_get_flags(field);
    const bool is_static = (flags & static_flag) != 0;
    if (is_static != (spec.kind == FieldKind::Static))
        return error(ErrorCode::SignatureMismatch, Stage::Bind, "field static/instance kind mismatch");
    if (!matches(api_.field_get_type(field), spec.value_type))
        return error(ErrorCode::SignatureMismatch, Stage::Bind, "field type differs from bound signature");
    auto token = std::make_shared<MonoFieldToken>();
    token->identity = identity_;
    token->generation = generation;
    token->field = field;
    token->klass = klass;
    token->flags = flags;
    token->spec = spec;
    return std::shared_ptr<const FieldToken>(std::move(token));
}
Result<Value> MonoBackend::read_field_impl(const FieldToken& raw) {
    const auto* token = dynamic_cast<const MonoFieldToken*>(&raw);
    if (!token || token->identity != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono field token");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono field binding is stale at execution");
    if (token->spec.kind != FieldKind::Static)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "instance field requires a target object");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    std::vector<Root> roots;
    void* type = api_.field_get_type(token->field);
    // Reference-typed fields read through field_get_value_object; value-typed through
    // field_static_get_value with a class vtable. A string field is a reference type but
    // must decode to UTF-8 text rather than surface as an ObjectRef (design doc 8.3).
    // Missing symbols report unsupported instead of calling through a null pointer.
    if (mono_is_object_type(api_.type_get_type(type))) {
        if (!api_.field_get_value_object)
            return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono object field read is unavailable");
        auto* object = api_.field_get_value_object(domain_, token->field, nullptr);
        if (!object) return Value(ObjectRef{});
        if (token->spec.value_type == ValueType::String) {
            auto text = utf8(api_, object);
            if (!text) return std::move(text).error();
            return Value(std::move(text).value());
        }
        return object_value(new_handle(object, false));
    }
    if (!api_.class_vtable || !api_.field_static_get_value)
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono static field read is unavailable");
    auto* vtable = api_.class_vtable(domain_, token->klass);
    if (!vtable) return error(ErrorCode::BackendFailure, Stage::Invoke, "field declaring class has no vtable");
    std::array<std::byte, 16> storage{};
    api_.field_static_get_value(vtable, token->field, storage.data());
    return read_value_from(storage.data(), type, token->spec.value_type, roots);
}
Result<Value> MonoBackend::read_field_instance_impl(const FieldToken& raw, const ObjectToken& target) {
    const auto* token = dynamic_cast<const MonoFieldToken*>(&raw);
    if (!token || token->identity != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono field token");
    const auto* object = dynamic_cast<const MonoObjectToken*>(&target);
    if (!object || object->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono object reference");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono field binding is stale at execution");
    if (token->spec.kind != FieldKind::Instance)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "static field does not take a target object");
    if (object->is_null())
        return error(ErrorCode::NullObject, Stage::Invoke, "instance field read on the null object");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    std::vector<Root> roots;
    void* type = api_.field_get_type(token->field);
    if (mono_is_object_type(api_.type_get_type(type))) {
        if (!api_.field_get_value_object)
            return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono object field read is unavailable");
        auto* field_object = api_.field_get_value_object(domain_, token->field, object->target());
        if (!field_object) return Value(ObjectRef{});
        if (token->spec.value_type == ValueType::String) {
            auto text = utf8(api_, field_object);
            if (!text) return std::move(text).error();
            return Value(std::move(text).value());
        }
        return object_value(new_handle(field_object, false));
    }
    if (!api_.field_get_value)
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono instance field read is unavailable");
    std::array<std::byte, 16> storage{};
    api_.field_get_value(object->target(), token->field, storage.data());
    return read_value_from(storage.data(), type, token->spec.value_type, roots);
}
Result<void> MonoBackend::write_field_impl(const FieldToken& raw, const Value& value) {
    const auto* token = dynamic_cast<const MonoFieldToken*>(&raw);
    if (!token || token->identity != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono field token");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono field binding is stale at execution");
    if (token->spec.kind != FieldKind::Static)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "instance field requires a target object");
    // FIELD_ATTRIBUTE_INIT_ONLY (0x20) and FIELD_ATTRIBUTE_LITERAL (0x40) are read-only.
    constexpr std::uint32_t init_only = 0x0020;
    constexpr std::uint32_t literal = 0x0040;
    if (token->flags & (init_only | literal))
        return error(ErrorCode::ReadOnlyField, Stage::Invoke, "field is read-only");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    void* type = api_.field_get_type(token->field);
    if (mono_is_object_type(api_.type_get_type(type))) {
        // Static reference-typed field writes have no supported Mono write barrier here;
        // reject before touching the field so the rejection has no side effect.
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "static reference field write is unsupported");
    }
    if (!api_.class_vtable || !api_.field_static_set_value)
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono static field write is unavailable");
    auto* vtable = api_.class_vtable(domain_, token->klass);
    if (!vtable) return error(ErrorCode::BackendFailure, Stage::Invoke, "field declaring class has no vtable");
    std::array<std::byte, 16> storage{};
    auto prepared = write_value_to(storage.data(), type, value, token->spec.value_type);
    if (!prepared) return std::move(prepared).error();
    api_.field_static_set_value(vtable, token->field, storage.data());
    return {};
}
Result<void> MonoBackend::write_field_instance_impl(const FieldToken& raw, const ObjectToken& target,
                                              const Value& value) {
    const auto* token = dynamic_cast<const MonoFieldToken*>(&raw);
    if (!token || token->identity != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono field token");
    const auto* object = dynamic_cast<const MonoObjectToken*>(&target);
    if (!object || object->identity() != identity_)
        return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono object reference");
    if (!domain_) return error(ErrorCode::NotRunning, Stage::Invoke, "Mono backend disconnected");
    if (token->generation != lifetime_->current_generation())
        return error(ErrorCode::BindingExpired, Stage::Invoke, "Mono field binding is stale at execution");
    if (token->spec.kind != FieldKind::Instance)
        return error(ErrorCode::InvalidArgument, Stage::Invoke, "static field does not take a target object");
    if (object->is_null())
        return error(ErrorCode::NullObject, Stage::Invoke, "instance field write on the null object");
    constexpr std::uint32_t init_only = 0x0020;
    constexpr std::uint32_t literal = 0x0040;
    if (token->flags & (init_only | literal))
        return error(ErrorCode::ReadOnlyField, Stage::Invoke, "field is read-only");
    ThreadAccess access(api_, domain_);
    if (!access.valid()) return error(ErrorCode::BackendUnavailable, Stage::Invoke, "Mono thread access failed");
    if (!api_.field_set_value)
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "Mono instance field write is unavailable");
    void* type = api_.field_get_type(token->field);
    if (mono_is_object_type(api_.type_get_type(type))) {
        std::vector<Root> roots;
        auto target_value = pack_argument(value, token->spec.value_type, roots);
        if (!target_value) return std::move(target_value).error();
        api_.field_set_value(object->target(), token->field, target_value.value());
        return {};
    }
    std::array<std::byte, 16> storage{};
    auto prepared = write_value_to(storage.data(), type, value, token->spec.value_type);
    if (!prepared) return std::move(prepared).error();
    api_.field_set_value(object->target(), token->field, storage.data());
    return {};
}
Result<void*> MonoBackend::pack_argument(const Value& value, ValueType expected, std::vector<Root>& roots) {
    if (detail::value_type(value) != expected)
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "argument type differs from bound signature");
    if (auto* text = std::get_if<std::string>(&value)) {
        auto converted = utf16(*text);
        if (!converted) return std::move(converted).error();
        if (converted.value().size() > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)()))
            return error(ErrorCode::InvalidArgument, Stage::Invoke, "string exceeds Mono length limit");
        auto* object = api_.string_new_utf16(domain_,
            reinterpret_cast<const std::uint16_t*>(converted.value().data()),
            static_cast<std::int32_t>(converted.value().size()));
        if (!object) return error(ErrorCode::NullResult, Stage::Invoke, "Mono string allocation returned null");
        roots.emplace_back(api_, object);
        if (!roots.back().valid()) return error(ErrorCode::BackendFailure, Stage::Invoke, "Mono argument root creation failed");
        return roots.back().get();
    }
    if (auto* object = std::get_if<ObjectRef>(&value)) {
        if (object->is_null()) return static_cast<void*>(nullptr);
        const auto* token = dynamic_cast<const MonoObjectToken*>(object->token().get());
        if (!token || token->identity() != identity_)
            return error(ErrorCode::WrongRuntime, Stage::Invoke, "foreign Mono object argument");
        return token->target();
    }
    // Scalars are copied into the roots buffer below by the caller via &value storage.
    // pack_argument only handles the non-scalar cases; the caller passes scalars directly.
    return error(ErrorCode::SignatureMismatch, Stage::Invoke, "non-scalar argument not handled here");
}
Result<Value> MonoBackend::read_value_from(void* storage, void* type, ValueType expected, std::vector<Root>& roots) {
    (void)roots;
    (void)type;
    switch (expected) {
    case ValueType::Boolean: {
        std::uint8_t value = 0; std::memcpy(&value, storage, sizeof(value)); return Value(value != 0);
    }
    case ValueType::Int32: { std::int32_t value; std::memcpy(&value, storage, sizeof(value)); return Value(value); }
    case ValueType::Int64: { std::int64_t value; std::memcpy(&value, storage, sizeof(value)); return Value(value); }
    case ValueType::Float32: { float value; std::memcpy(&value, storage, sizeof(value)); return Value(value); }
    case ValueType::Float64: { double value; std::memcpy(&value, storage, sizeof(value)); return Value(value); }
    case ValueType::String: {
        auto text = utf8(api_, storage);
        if (!text) return std::move(text).error();
        return Value(std::move(text).value());
    }
    case ValueType::Object: return object_value(new_handle(storage, false));
    default: return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "unsupported field value type");
    }
}
Result<void> MonoBackend::write_value_to(void* storage, void* type, const Value& value, ValueType expected) {
    (void)type;
    if (detail::value_type(value) != expected)
        return error(ErrorCode::SignatureMismatch, Stage::Invoke, "field write value type mismatch");
    switch (expected) {
    case ValueType::Boolean: {
        auto v = std::get<bool>(value) ? std::uint8_t{1} : std::uint8_t{0};
        std::memcpy(storage, &v, sizeof(v)); return {};
    }
    case ValueType::Int32: { auto v = std::get<std::int32_t>(value); std::memcpy(storage, &v, sizeof(v)); return {}; }
    case ValueType::Int64: { auto v = std::get<std::int64_t>(value); std::memcpy(storage, &v, sizeof(v)); return {}; }
    case ValueType::Float32: { auto v = std::get<float>(value); std::memcpy(storage, &v, sizeof(v)); return {}; }
    case ValueType::Float64: { auto v = std::get<double>(value); std::memcpy(storage, &v, sizeof(v)); return {}; }
    case ValueType::String:
    case ValueType::Object:
        return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "reference field write requires object path");
    default: return error(ErrorCode::UnsupportedValueType, Stage::Invoke, "unsupported field value type");
    }
}
} // namespace
std::unique_ptr<Backend> make_mono_backend_with_executor(MonoOptions options) {
    if (!options.executor) throw std::invalid_argument("Mono executor is required");
    return std::make_unique<MonoBackend>(std::move(options));
}
} // namespace monobridge
