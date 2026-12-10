#pragma once

#include <monobridge/hooks/NativeHookTypes.hpp>

namespace monobridge::hooks {

// Injectable Mono C-API surface. Every callback receives `context` so a test
// backend can keep per-fixture state without any global mutable singleton.
// The production resolver fills this table from GetProcAddress; local tests
// fill it with in-process fakes, so the whole resolution chain is testable on
// a machine with no Mono runtime installed.
struct MonoMethodEntryBackend {
    void* context = nullptr;

    void* (*domain_get)(void* context) = nullptr;
    void* (*root_domain_get)(void* context) = nullptr;
    void* (*thread_attach)(void* context, void* domain) = nullptr;
    void* (*image_loaded)(void* context, const char* name) = nullptr;
    void* (*class_from_name)(void* context, void* image, const char* name_space,
                             const char* type) = nullptr;
    void* (*method_from_name)(void* context, void* klass, const char* method,
                              std::int32_t parameter_count) = nullptr;
    void* (*compile_method)(void* context, void* method) = nullptr;
    // Optional. Production clears MethodImplAttributes.NoInlining in place.
    // A fake may override this to simulate a read-only MonoMethod.
    bool (*set_no_inlining)(void* context, void* method, bool* changed,
                            std::string* detail) = nullptr;
};

// Resolves through an explicit backend. All validation, domain attachment and
// NoInlining handling live here, so both real and fake runtimes share one path.
MonoMethodEntryResult resolve_mono_method_entry_with(
    const MonoMethodEntryRequest& request, const MonoMethodEntryBackend& backend);

// Production entry point: loads the exported Mono C API from `runtime_module`
// and delegates to resolve_mono_method_entry_with().
MonoMethodEntryResult resolve_mono_method_entry(const MonoMethodEntryRequest& request);

} // namespace monobridge::hooks
