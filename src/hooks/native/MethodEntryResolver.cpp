#include <monobridge/hooks/MethodEntryResolver.hpp>

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>

namespace monobridge::hooks {
namespace {

using DomainGet = void* (__cdecl*)();
using ThreadAttach = void* (__cdecl*)(void*);
using ImageLoaded = void* (__cdecl*)(const char*);
using ClassFromName = void* (__cdecl*)(void*, const char*, const char*);
using MethodFromName = void* (__cdecl*)(void*, const char*, int);
using CompileMethod = void* (__cdecl*)(void*);

struct MonoSymbols {
    HMODULE module = nullptr;
    DomainGet domain_get = nullptr;
    DomainGet root_domain_get = nullptr;
    ThreadAttach thread_attach = nullptr;
    ImageLoaded image_loaded = nullptr;
    ClassFromName class_from_name = nullptr;
    MethodFromName method_from_name = nullptr;
    CompileMethod compile_method = nullptr;
};

template <typename FunctionPointer>
FunctionPointer load_symbol(HMODULE module, const char* name) {
    if (!module || !name) return nullptr;
    FARPROC address = GetProcAddress(module, name);
    return reinterpret_cast<FunctionPointer>(reinterpret_cast<void*>(address));
}

MonoSymbols load_symbols(const std::string& module_name) {
    MonoSymbols symbols;
    symbols.module = GetModuleHandleA(module_name.c_str());
    if (!symbols.module) return symbols;
    symbols.domain_get = load_symbol<DomainGet>(symbols.module, "mono_domain_get");
    symbols.root_domain_get = load_symbol<DomainGet>(symbols.module, "mono_get_root_domain");
    symbols.thread_attach = load_symbol<ThreadAttach>(symbols.module, "mono_thread_attach");
    symbols.image_loaded = load_symbol<ImageLoaded>(symbols.module, "mono_image_loaded");
    symbols.class_from_name = load_symbol<ClassFromName>(symbols.module, "mono_class_from_name");
    symbols.method_from_name = load_symbol<MethodFromName>(symbols.module,
                                                            "mono_class_get_method_from_name");
    symbols.compile_method = load_symbol<CompileMethod>(symbols.module, "mono_compile_method");
    return symbols;
}

// MonoMethod starts with two 16-bit flag words. The second word is the
// implementation flags; bit 0x0008 is MethodImplAttributes.NoInlining.
// This is the same field HarmonyX edits through RuntimeMethodHandle.
bool force_no_inlining_real(void*, void* method, bool* changed, std::string* detail) {
    *changed = false;
    if (!method) return false;
    auto* implementation_flags = reinterpret_cast<std::uint16_t*>(method) + 1;
    if ((*implementation_flags & 0x0008u) != 0) return true;

    DWORD old_protect = 0;
    if (!VirtualProtect(implementation_flags, sizeof(std::uint16_t),
                        PAGE_READWRITE, &old_protect)) {
        if (detail) *detail = "VirtualProtect failed while clearing inlining";
        return false;
    }
    *implementation_flags = static_cast<std::uint16_t>(*implementation_flags | 0x0008u);
    DWORD ignored = 0;
    VirtualProtect(implementation_flags, sizeof(std::uint16_t), old_protect, &ignored);
    *changed = true;
    return true;
}

// Adapters with the same signature as the injected backend. They only unwrap
// `context` back into the loaded symbol table; no resolution policy lives here.
void* real_domain_get(void* context) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->domain_get ? symbols->domain_get() : nullptr;
}

void* real_root_domain_get(void* context) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->root_domain_get ? symbols->root_domain_get() : nullptr;
}

void* real_thread_attach(void* context, void* domain) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->thread_attach ? symbols->thread_attach(domain) : nullptr;
}

void* real_image_loaded(void* context, const char* name) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->image_loaded ? symbols->image_loaded(name) : nullptr;
}

void* real_class_from_name(void* context, void* image, const char* name_space,
                           const char* type) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->class_from_name ? symbols->class_from_name(image, name_space, type) : nullptr;
}

void* real_method_from_name(void* context, void* klass, const char* method,
                            std::int32_t parameter_count) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->method_from_name
               ? symbols->method_from_name(klass, method, parameter_count)
               : nullptr;
}

void* real_compile_method(void* context, void* method) {
    auto* symbols = static_cast<MonoSymbols*>(context);
    return symbols->compile_method ? symbols->compile_method(method) : nullptr;
}

} // namespace

MonoMethodEntryResult resolve_mono_method_entry_with(
    const MonoMethodEntryRequest& request, const MonoMethodEntryBackend& backend) {
    MonoMethodEntryResult result;

    if (!backend.domain_get || !backend.thread_attach || !backend.image_loaded ||
        !backend.class_from_name || !backend.method_from_name || !backend.compile_method) {
        result.status = NativeHookStatus::mono_symbol_missing;
        result.detail = "required Mono backend callback is null";
        return result;
    }
    if (request.binding.assembly.empty() || request.binding.type.empty() ||
        request.binding.method.empty()) {
        result.status = NativeHookStatus::invalid_argument;
        result.detail = "assembly, type and method are required";
        return result;
    }

    // mono_compile_method runs JIT code and may hit safepoints. Caller thread
    // must be attached; this mirrors the runtime rule proved by MonoBridge.
    void* domain = backend.domain_get(backend.context);
    if (!domain && backend.root_domain_get) domain = backend.root_domain_get(backend.context);
    if (!domain) {
        result.status = NativeHookStatus::mono_not_attached;
        result.detail = "mono_domain_get and mono_get_root_domain both returned null";
        return result;
    }
    void* thread = backend.thread_attach(backend.context, domain);
    if (!thread) {
        result.status = NativeHookStatus::mono_not_attached;
        result.detail = "mono_thread_attach failed";
        return result;
    }

    void* image = backend.image_loaded(backend.context, request.binding.assembly.c_str());
    if (!image) {
        result.status = NativeHookStatus::mono_assembly_missing;
        result.detail = "assembly image not loaded: " + request.binding.assembly;
        return result;
    }

    const char* name_space = request.binding.name_space.c_str();
    void* klass = backend.class_from_name(backend.context, image, name_space,
                                          request.binding.type.c_str());
    if (!klass && !request.binding.name_space.empty()) {
        klass = backend.class_from_name(backend.context, image, "",
                                        request.binding.type.c_str());
    }
    if (!klass) {
        result.status = NativeHookStatus::mono_class_missing;
        result.detail = "type not found: " + request.binding.type;
        return result;
    }

    void* method = backend.method_from_name(backend.context, klass,
                                            request.binding.method.c_str(),
                                            request.binding.parameter_count);
    if (!method) {
        result.status = NativeHookStatus::mono_method_missing;
        result.detail = "method not found: " + request.binding.method;
        return result;
    }
    result.method = method;

    if (request.force_no_inlining) {
        bool changed = false;
        std::string detail;
        bool ok = false;
        if (backend.set_no_inlining) {
            ok = backend.set_no_inlining(backend.context, method, &changed, &detail);
        } else {
            ok = force_no_inlining_real(backend.context, method, &changed, &detail);
        }
        if (!ok) {
            result.status = NativeHookStatus::protection_failed;
            result.detail = detail.empty() ? "NoInlining update failed" : detail;
            return result;
        }
        result.no_inlining_changed = changed;
    }

    void* entry = backend.compile_method(backend.context, method);
    if (!entry) {
        result.status = NativeHookStatus::not_compiled;
        result.detail = "compile_method returned null; retry after first managed call";
        return result;
    }

    result.status = NativeHookStatus::ok;
    result.entry = entry;
    std::ostringstream detail;
    detail << request.binding.assembly << "!" << request.binding.type << "."
           << request.binding.method << " method=" << method << " entry=" << entry
           << " no_inlining_changed=" << (result.no_inlining_changed ? 1 : 0);
    result.detail = detail.str();
    return result;
}

MonoMethodEntryResult resolve_mono_method_entry(const MonoMethodEntryRequest& request) {
    const MonoSymbols symbols = load_symbols(request.runtime_module);
    if (!symbols.module) {
        MonoMethodEntryResult result;
        result.status = NativeHookStatus::mono_module_missing;
        result.detail = "runtime module not loaded: " + request.runtime_module;
        return result;
    }

    MonoMethodEntryBackend backend;
    backend.context = const_cast<MonoSymbols*>(&symbols);
    backend.domain_get = &real_domain_get;
    backend.root_domain_get = &real_root_domain_get;
    backend.thread_attach = &real_thread_attach;
    backend.image_loaded = &real_image_loaded;
    backend.class_from_name = &real_class_from_name;
    backend.method_from_name = &real_method_from_name;
    backend.compile_method = &real_compile_method;
    backend.set_no_inlining = &force_no_inlining_real;
    return resolve_mono_method_entry_with(request, backend);
}

} // namespace monobridge::hooks
