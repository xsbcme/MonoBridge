#include <monobridge/mono.hpp>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

namespace monobridge {
namespace {
class LoadedModule final : public SymbolSource {
public:
    explicit LoadedModule(HMODULE module) : module_(module) {}
    ~LoadedModule() override { FreeLibrary(module_); }
    void* find(const char* name) const noexcept override {
        return reinterpret_cast<void*>(GetProcAddress(module_, name));
    }
private:
    HMODULE module_;
};
}
Result<std::shared_ptr<SymbolSource>> retain_loaded_mono_module(const std::wstring& name) {
    if (name.empty() || name.find(L'\0') != std::wstring::npos)
        return Error{ErrorCode::InvalidArgument, Stage::Connect, "module name is empty or contains a zero character"};
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(0, name.c_str(), &module)) {
        return Error{ErrorCode::BackendUnavailable, Stage::Connect,
            "loaded Mono module unavailable, Win32 error " + std::to_string(GetLastError())};
    }
    try {
        return std::shared_ptr<SymbolSource>(std::make_shared<LoadedModule>(module));
    } catch (...) {
        FreeLibrary(module);
        throw;
    }
}
} // namespace monobridge
