#pragma once

#include "error.hpp"

#include <memory>
#include <string>
#include <variant>
#include <type_traits>
#include <vector>

namespace monobridge {

enum class ValueType { Void, Boolean, Int32, Int64, Float32, Float64, String, Object };

struct TypeName {
    std::string assembly;
    std::string name_space;
    std::string name;
};

struct MethodName {
    TypeName owner;
    std::string name;
};

enum class MethodKind { Static, Instance };

struct MethodSpec {
    MethodName name;
    ValueType result = ValueType::Void;
    std::vector<ValueType> parameters;
    MethodKind kind = MethodKind::Static;
};

// A field reference is a typed named slot on an owning type.
struct FieldName {
    TypeName owner;
    std::string name;
};

enum class FieldKind { Instance, Static };

struct FieldSpec {
    FieldName name;
    ValueType value_type = ValueType::Int32;
    FieldKind kind = FieldKind::Instance;
};

class MethodToken {
public:
    virtual ~MethodToken() = default;
};

// A field binding's native metadata. The backend owns its external lifetime contract.
class FieldToken {
public:
    virtual ~FieldToken() = default;
};

// An opaque, refcounted managed-object handle. Values copied across threads keep the
// referenced object reachable; the last copy releases the backend handle. The null
// object is represented by an empty handle.
class ObjectToken {
public:
    virtual ~ObjectToken() = default;
    // True when the handle represents the null managed object.
    virtual bool is_null() const = 0;
};

// A prebound scalar field for native hook callbacks. native_field is backend
// private (MonoClassField* for the Mono backend) and is only interpreted by the
// backend that produced this binding.
struct HookSafeFieldBinding {
    std::uint64_t generation = 0;
    ValueType value_type = ValueType::Void;
    void* native_field = nullptr;
    std::shared_ptr<const FieldToken> token;
};

// Synchronous field access for a native replacement running on the target
// thread. Implementations attach the current thread themselves and never
// dispatch through a host executor.
class HookSafeAccessBackend {
public:
    virtual ~HookSafeAccessBackend() = default;
    virtual Result<HookSafeFieldBinding> bind_field(const FieldSpec& spec) = 0;
    virtual Result<std::int32_t> read_i32(const HookSafeFieldBinding& field, void* object) = 0;
    virtual Result<std::int64_t> read_i64(const HookSafeFieldBinding& field, void* object) = 0;
    virtual Result<float> read_f32(const HookSafeFieldBinding& field, void* object) = 0;
    virtual Result<double> read_f64(const HookSafeFieldBinding& field, void* object) = 0;
    virtual Result<void> write_i32(const HookSafeFieldBinding& field, void* object,
                                   std::int32_t value) = 0;
    virtual Result<void> write_i64(const HookSafeFieldBinding& field, void* object,
                                   std::int64_t value) = 0;
    virtual Result<void> write_f32(const HookSafeFieldBinding& field, void* object,
                                   float value) = 0;
    virtual Result<void> write_f64(const HookSafeFieldBinding& field, void* object,
                                   double value) = 0;
};

// A value-carried object reference. Copying and moving are cheap; destruction drops
// one handle reference. An empty reference denotes the null managed object.
class ObjectRef {
public:
    ObjectRef() = default;
    explicit ObjectRef(std::shared_ptr<const ObjectToken> token) : token_(std::move(token)) {}
    bool is_null() const noexcept { return !token_ || token_->is_null(); }
    const std::shared_ptr<const ObjectToken>& token() const noexcept { return token_; }
    explicit operator bool() const noexcept { return !is_null(); }
private:
    std::shared_ptr<const ObjectToken> token_;
};

// A weak reference to a managed object. Promotion to a strong ObjectRef fails with
// ObjectCollected once the target has been reclaimed by the GC.
class WeakRef {
public:
    WeakRef() = default;
    explicit WeakRef(std::shared_ptr<const ObjectToken> token) : token_(std::move(token)) {}
    const std::shared_ptr<const ObjectToken>& token() const noexcept { return token_; }
    explicit operator bool() const noexcept { return static_cast<bool>(token_); }
private:
    std::shared_ptr<const ObjectToken> token_;
};

// ObjectRef participates in the Value variant so object-typed results and parameters
// flow through the same invoke/decode path as scalars and strings.
using Value = std::variant<std::monostate, bool, std::int32_t, std::int64_t,
                           float, double, std::string, ObjectRef>;

// Calls are made outside runtime locks. bind/invoke may overlap on different lanes.
// connect precedes every operation; disconnect runs once after all operations exit.
// Tokens own native metadata only. The backend owns its external lifetime contract.
class Backend {
public:
    virtual ~Backend() = default;
    virtual Result<void> connect() = 0;
    virtual Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec& spec) = 0;
    virtual Result<Value> invoke(const MethodToken& method,
                                 const std::vector<Value>& arguments) = 0;
    // Instance invocation: the target object must originate from this backend and be
    // compatible with the method's declaring type. The backend keeps the target and any
    // object arguments reachable for the duration of the call.
    virtual Result<Value> invoke_instance(const MethodToken& method,
                                          const ObjectToken& target,
                                          const std::vector<Value>& arguments) = 0;
    virtual Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec& spec) = 0;
    virtual Result<Value> read_field(const FieldToken& field) = 0;
    virtual Result<Value> read_field_instance(const FieldToken& field, const ObjectToken& target) = 0;
    virtual Result<void> write_field(const FieldToken& field, const Value& value) = 0;
    virtual Result<void> write_field_instance(const FieldToken& field, const ObjectToken& target,
                                              const Value& value) = 0;
    // Create a strong reference from a managed object value produced by invoke/read.
    // Returns an empty ObjectRef when the value is the null managed object.
    virtual Result<ObjectRef> retain_object(const Value& value) = 0;
    // Create a weak reference from a strong one. The weak reference keeps no strong
    // handle; the target may be collected independently.
    virtual Result<WeakRef> make_weak(const ObjectRef& object) = 0;
    // Promote a weak reference to a strong one. Fails with ObjectCollected when the
    // target has been reclaimed. The promotion is safe under a concurrent GC: the
    // backend re-verifies the target after creating the strong handle.
    virtual Result<ObjectRef> promote_weak(const WeakRef& weak) = 0;
    // Monotonic generation of images and metadata visible to this backend. The
    // Runtime caches tokens only while this value matches the bind generation.
    virtual std::uint64_t binding_generation() const noexcept { return 0; }

    // Enables token caching. Backends whose metadata can change without a
    // generation update keep this off and resolve on every bind.
    virtual bool stable_bindings() const noexcept { return false; }

    // Optional hook-safe backend. Backends without synchronous field access leave
    // the default error so native replacements stay fail-closed.
    virtual Result<std::shared_ptr<HookSafeAccessBackend>> hook_safe_backend() {
        return Error{ErrorCode::CapabilityUnavailable, Stage::Invoke,
                     "backend has no hook-safe field access"};
    }

    // Releases backend-owned resources. A cleanup or scheduling failure is reported by
    // throwing; Runtime maps it to CleanupFailed and keeps the shutdown ticket incomplete.
    virtual void disconnect() = 0;
};

namespace detail {

template <class T> struct ValueTraits {
    static_assert(!std::is_same_v<T, T>,
        "MonoBridge signatures support void, bool, int32_t, int64_t, float, double, std::string and ObjectRef");
};
template <> struct ValueTraits<void> { static constexpr ValueType type = ValueType::Void; };
template <> struct ValueTraits<bool> { static constexpr ValueType type = ValueType::Boolean; };
template <> struct ValueTraits<std::int32_t> { static constexpr ValueType type = ValueType::Int32; };
template <> struct ValueTraits<std::int64_t> { static constexpr ValueType type = ValueType::Int64; };
template <> struct ValueTraits<float> { static constexpr ValueType type = ValueType::Float32; };
template <> struct ValueTraits<double> { static constexpr ValueType type = ValueType::Float64; };
template <> struct ValueTraits<std::string> { static constexpr ValueType type = ValueType::String; };
template <> struct ValueTraits<ObjectRef> { static constexpr ValueType type = ValueType::Object; };

inline ValueType value_type(const Value& value) noexcept {
    return std::visit([](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, std::monostate>) return ValueType::Void;
        else return ValueTraits<T>::type;
    }, value);
}

inline std::string method_target(const MethodSpec& spec) {
    const auto& owner = spec.name.owner;
    return owner.assembly + "/" + (owner.name_space.empty() ? "" : owner.name_space + ".") +
           owner.name + "." + spec.name.name;
}

inline std::string field_target(const FieldSpec& spec) {
    const auto& owner = spec.name.owner;
    return owner.assembly + "/" + (owner.name_space.empty() ? "" : owner.name_space + ".") +
           owner.name + "." + spec.name.name;
}

template <class T> struct Identity { using type = T; };

template <class Signature> struct SignatureTraits;
template <class R, class... Args>
struct SignatureTraits<R(Args...)> {
    static MethodSpec specification(MethodName name) {
        return {std::move(name), ValueTraits<R>::type, {ValueTraits<Args>::type...}};
    }
};

template <class T>
Result<T> decode(Result<Value> result) {
    if (!result) return std::move(result).error();
    if constexpr (std::is_void_v<T>) {
        if (!std::holds_alternative<std::monostate>(result.value())) {
            return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "expected void result"};
        }
        return {};
    } else {
        if (auto* value = std::get_if<T>(&result.value())) return std::move(*value);
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "unexpected result type"};
    }
}

} // namespace detail
} // namespace monobridge
