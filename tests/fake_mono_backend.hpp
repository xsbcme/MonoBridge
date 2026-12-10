#pragma once

// Local, dependency-free stand-in for the Mono C API used by the hook resolver.
// It lets the entire resolve -> install -> invoke -> remove chain be exercised
// on a machine with no game and no mono-2.0-bdwgc.dll loaded.

#include <monobridge/hooks/MethodEntryResolver.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdint>
#include <cstring>
#include <string>

namespace monobridge::test {

class FakeMonoFixture final {
public:
    FakeMonoFixture() {
#ifdef _WIN32
        method_memory_ = static_cast<std::uint8_t*>(
            ::VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
#endif
        if (method_memory_) {
            // MonoMethod layout: two 16-bit words; the second is iflags.
            method_memory_[0] = 0;
            method_memory_[1] = 0;
            std::memset(method_memory_ + 2, 0, 14);
        }
    }

    ~FakeMonoFixture() {
#ifdef _WIN32
        if (method_memory_) ::VirtualFree(method_memory_, 0, MEM_RELEASE);
#endif
    }

    FakeMonoFixture(const FakeMonoFixture&) = delete;
    FakeMonoFixture& operator=(const FakeMonoFixture&) = delete;

    // Failure knobs. Each flips one step of the resolution chain.
    bool domain_available = true;
    bool root_domain_available = true;
    bool attach_succeeds = true;
    bool assembly_loaded = true;
    bool class_exists = true;
    bool method_exists = true;
    bool compiled = true;
    bool require_empty_namespace = false;
    bool inline_already_set = false;
    bool inlining_write_allowed = true;

    void* jit_entry = nullptr;

    int domain_calls = 0;
    int attach_calls = 0;
    int compile_calls = 0;
    bool set_no_inlining_called = false;
    std::string last_assembly;
    std::string last_type;
    std::string last_method;

    void* method_pointer() const { return method_memory_; }

    std::uint16_t implementation_flags() const {
        if (!method_memory_) return 0;
        std::uint16_t value = 0;
        std::memcpy(&value, method_memory_ + 2, sizeof(value));
        return value;
    }

    monobridge::hooks::MonoMethodEntryBackend backend() {
        monobridge::hooks::MonoMethodEntryBackend table;
        table.context = this;
        table.domain_get = &fake_domain_get;
        table.root_domain_get = &fake_root_domain_get;
        table.thread_attach = &fake_thread_attach;
        table.image_loaded = &fake_image_loaded;
        table.class_from_name = &fake_class_from_name;
        table.method_from_name = &fake_method_from_name;
        table.compile_method = &fake_compile_method;
        table.set_no_inlining = &fake_set_no_inlining;
        return table;
    }

    monobridge::hooks::MonoMethodEntryBackend backend_missing_symbol() {
        auto table = backend();
        table.compile_method = nullptr;
        return table;
    }

private:
    static void* fake_domain_get(void* context) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        ++self->domain_calls;
        return self->domain_available ? self : nullptr;
    }

    static void* fake_root_domain_get(void* context) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        return self->root_domain_available ? self : nullptr;
    }

    static void* fake_thread_attach(void* context, void* domain) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        ++self->attach_calls;
        (void)domain;
        return self->attach_succeeds ? self : nullptr;
    }

    static void* fake_image_loaded(void* context, const char* name) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        self->last_assembly = name ? name : "";
        return self->assembly_loaded ? self : nullptr;
    }

    static void* fake_class_from_name(void* context, void* image, const char* name_space,
                                      const char* type) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        (void)image;
        self->last_type = type ? type : "";
        if (!self->class_exists) return nullptr;
        if (self->require_empty_namespace && name_space && name_space[0] != '\0') return nullptr;
        return self;
    }

    static void* fake_method_from_name(void* context, void* klass, const char* method,
                                       std::int32_t parameter_count) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        (void)klass;
        (void)parameter_count;
        self->last_method = method ? method : "";
        if (!self->method_exists) return nullptr;
        return self->method_pointer();
    }

    static void* fake_compile_method(void* context, void* method) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        ++self->compile_calls;
        (void)method;
        return self->compiled ? self->jit_entry : nullptr;
    }

    static bool fake_set_no_inlining(void* context, void* method, bool* changed,
                                     std::string* detail) {
        auto* self = static_cast<FakeMonoFixture*>(context);
        self->set_no_inlining_called = true;
        *changed = false;
        (void)method;
        if (!self->inlining_write_allowed) {
            if (detail) *detail = "fake NoInlining write rejected";
            return false;
        }
        if (self->inline_already_set) return true;
        auto* flags = reinterpret_cast<std::uint16_t*>(self->method_memory_) + 1;
        *flags = static_cast<std::uint16_t>(*flags | 0x0008u);
        *changed = true;
        return true;
    }

    std::uint8_t* method_memory_ = nullptr;
};

} // namespace monobridge::test
