#include <Windows.h>

#include <cstdio>

namespace {
using Domain = void*;
using Assembly = void*;
using MonoDomainGet = Domain(__cdecl*)();
using AssemblyOpen = Assembly(__cdecl*)(Domain, const char*);
using JitExec = int(__cdecl*)(Domain, Assembly, int, char**);
using SetDirs = void(__cdecl*)(const char*, const char*);
using SetAssembliesPath = void(__cdecl*)(const char*);
using ConfigParse = void(__cdecl*)(const char*);
using JitInit = Domain(__cdecl*)(const char*, const char*);
using JitCleanup = void(__cdecl*)(Domain);
}

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr,
            "usage: mono_hook_runner <mono dll> <config dir> <assembly paths> <test exe>\n");
        return 2;
    }

    HMODULE mono = LoadLibraryExA(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mono) {
        std::fprintf(stderr, "failed to load Mono runtime (win32=%lu)\n", GetLastError());
        return 3;
    }

    auto get_symbol = [mono](const char* name) {
        auto symbol = GetProcAddress(mono, name);
        if (!symbol) std::fprintf(stderr, "Mono runtime is missing symbol %s\n", name);
        return symbol;
    };
    const auto set_dirs = reinterpret_cast<SetDirs>(get_symbol("mono_set_dirs"));
    const auto set_assemblies = reinterpret_cast<SetAssembliesPath>(get_symbol("mono_set_assemblies_path"));
    const auto config_parse = reinterpret_cast<ConfigParse>(get_symbol("mono_config_parse"));
    const auto jit_init = reinterpret_cast<JitInit>(get_symbol("mono_jit_init_version"));
    const auto jit_cleanup = reinterpret_cast<JitCleanup>(get_symbol("mono_jit_cleanup"));
    const auto assembly_open = reinterpret_cast<AssemblyOpen>(get_symbol("mono_domain_assembly_open"));
    const auto jit_exec = reinterpret_cast<JitExec>(get_symbol("mono_jit_exec"));
    if (!set_dirs || !set_assemblies || !config_parse || !jit_init || !jit_cleanup ||
        !assembly_open || !jit_exec) {
        FreeLibrary(mono);
        return 4;
    }

    set_dirs(argv[3], argv[2]);
    set_assemblies(argv[3]);
    config_parse(nullptr);
    Domain domain = jit_init("MonoBridge.HookTest", "v4.0.30319");
    if (!domain) {
        FreeLibrary(mono);
        return 5;
    }

    Assembly assembly = assembly_open(domain, argv[4]);
    if (!assembly) {
        jit_cleanup(domain);
        FreeLibrary(mono);
        return 6;
    }

    char* managed_args[] = {argv[4]};
    const int result = jit_exec(domain, assembly, 1, managed_args);
    jit_cleanup(domain);
    FreeLibrary(mono);
    std::printf("embedded Mono hook tests exit=%d\n", result);
    return result;
}
