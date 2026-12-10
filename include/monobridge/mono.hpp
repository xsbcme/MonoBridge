#pragma once
#include "backend.hpp"
#include "executor.hpp"
#include <functional>
#include <atomic>

namespace monobridge {

// The source retains the exporting module until the backend is destroyed.
class SymbolSource {
public:
    virtual ~SymbolSource() = default;
    virtual void* find(const char* name) const noexcept = 0;
};

struct MonoOptions {
    std::shared_ptr<SymbolSource> symbols;
    // Optional host-owned serial executor for every Mono API call. When omitted,
    // MonoBridge creates and owns a dedicated single-thread executor.
    std::shared_ptr<Executor> executor;
    // Null selects the root domain. The host keeps this domain and its images alive
    // until stop().completed(), and keeps Mono alive until backend destruction.
    void* domain = nullptr;
    // Optional authoritative lookup of an already-loaded image in this domain.
    // Called while attached to the selected domain. Host retains returned images.
    std::function<Result<void*>(void* domain, const std::string& assembly)> image_resolver;
    // Enables cached method/field tokens. Without metadata_epoch this requires
    // immutable images for the entire backend lifetime.
    bool stable_bindings = false;
    // Hosts increment this epoch before metadata changes and retain old metadata
    // until admitted operations drain. This invalidates cache hits as well as misses.
    // The host must serialize publication with binding resolution and suspend new
    // access during mutation; the epoch is not a metadata lock or an unload protocol.
    std::shared_ptr<const std::atomic<std::uint64_t>> metadata_epoch;
};

std::unique_ptr<Backend> make_mono_backend(MonoOptions options);
// Requires a host-provided executor and never constructs the default worker.
// Throws std::invalid_argument if options.executor is empty.
std::unique_ptr<Backend> make_mono_backend_with_executor(MonoOptions options);

#ifdef _WIN32
// Retains an already-loaded module by its explicit file name or full path.
Result<std::shared_ptr<SymbolSource>> retain_loaded_mono_module(const std::wstring& name);
#endif
} // namespace monobridge
