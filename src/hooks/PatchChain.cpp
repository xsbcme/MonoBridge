#include <monobridge/hooks/PatchChain.hpp>

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>

namespace monobridge::hooks {
namespace {
constexpr std::size_t kJumpWindow = 16;   // 覆盖最长跳板 + 解码安全余量
} // namespace

// 逐页验证整个 [address, address+need) 区间。审查 F10：旧实现只检查起始页，
// 且 protect & 0xff 丢掉了 PAGE_GUARD；跨页指针槽位和 guard 页会被误判可读。
static bool memory_range_ok(const void* address, std::size_t need, bool executable) noexcept {
    if (!address || need == 0) return false;
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    // 括号阻断 windows.h 的 max 宏展开。
    if (begin > (std::numeric_limits<std::uintptr_t>::max)() - need) return false; // 防 wrap
    const auto end = begin + need;
    std::uintptr_t cursor = begin;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info))) return false;
        if (info.State != MEM_COMMIT) return false;
        // PAGE_GUARD / PAGE_NOACCESS 是高位标志，不能用 & 0xff 判掉。
        if (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        const DWORD protect = info.Protect & 0xff;
        if (executable) {
            const bool ok = protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
                            protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
            if (!ok) return false;
        } else {
            const bool ok = protect == PAGE_READONLY || protect == PAGE_READWRITE ||
                            protect == PAGE_WRITECOPY || protect == PAGE_EXECUTE ||
                            protect == PAGE_EXECUTE_READ || protect == PAGE_EXECUTE_READWRITE ||
                            protect == PAGE_EXECUTE_WRITECOPY;
            if (!ok) return false;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        const auto region_end = base + info.RegionSize;
        if (region_end <= cursor) return false;           // VirtualQuery 未推进，拒绝
        cursor = region_end;
    }
    return true;
}

bool is_executable_memory(const void* address, std::size_t need) noexcept {
    return memory_range_ok(address, need, true);
}

bool is_readable_memory(const void* address, std::size_t need) noexcept {
    return memory_range_ok(address, need, false);
}

namespace {

// 生产解码器。返回三态：clean / jump / invalid。
// 审查 F2：不认识的字节与"读不到"必须分开，后者不能再被当作可 patch 的干净入口。
// 审查 F3：LEA 形状取的是计算出的地址本身，不能像 FF25 那样再解引用一次。
JumpDecodeStatus real_decode_jump(void*, const void* address,
                                  JumpShape* shape, void** target) {
    if (!is_executable_memory(address, kJumpWindow)) return JumpDecodeStatus::invalid;
    const auto* at = static_cast<const std::uint8_t*>(address);

    if (at[0] == 0xE9) {                       // jmp rel32
        std::int32_t rel = 0;
        std::memcpy(&rel, at + 1, sizeof(rel));
        const void* dest = at + 5 + static_cast<std::int64_t>(rel);
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::rel32_jmp;
        *target = const_cast<void*>(dest);
        return JumpDecodeStatus::jump;
    }
    if (at[0] == 0xEB) {                       // jmp rel8
        std::int8_t rel = 0;
        std::memcpy(&rel, at + 1, sizeof(rel));
        const void* dest = at + 2 + static_cast<std::int64_t>(rel);
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::short_jmp;
        *target = const_cast<void*>(dest);
        return JumpDecodeStatus::jump;
    }
    if (at[0] == 0xFF && at[1] == 0x25) {      // jmp qword [rip+rel32]
        std::int32_t rel = 0;
        std::memcpy(&rel, at + 2, sizeof(rel));
        const void* slot = at + 6 + static_cast<std::int64_t>(rel);
        // 指针槽位必须整体可读，跨页/守卫页一律拒绝。
        if (!is_readable_memory(slot, sizeof(void*))) return JumpDecodeStatus::invalid;
        void* dest = *reinterpret_cast<void* const*>(slot);
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::rip_indirect_jmp;
        *target = dest;
        return JumpDecodeStatus::jump;
    }
    if (at[0] == 0x48 && at[1] == 0xB8 && at[10] == 0xFF && at[11] == 0xE0) {
        void* dest = nullptr;                  // mov rax,imm64; jmp rax
        std::memcpy(&dest, at + 2, sizeof(dest));
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::rax_abs_jmp;
        *target = dest;
        return JumpDecodeStatus::jump;
    }
    if (at[0] == 0x49 && at[1] == 0xBA && at[10] == 0x41 &&
        at[11] == 0xFF && at[12] == 0xE2) {
        void* dest = nullptr;                  // mov r10,imm64; jmp r10
        std::memcpy(&dest, at + 2, sizeof(dest));
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::r10_abs_jmp;
        *target = dest;
        return JumpDecodeStatus::jump;
    }
    if (at[0] == 0x48 && at[1] == 0x8D && at[2] == 0x05 &&
        at[7] == 0xFF && at[8] == 0xE0) {      // lea rax,[rip+rel32]; jmp rax
        std::int32_t rel = 0;
        std::memcpy(&rel, at + 3, sizeof(rel));
        // lea 计算出的地址就是跳转目的地。这里没有间接读取，
        // 旧实现多解引用一次，把合法的 LEA 跳板误判成干净入口。
        void* dest = const_cast<std::uint8_t*>(at + 7 + static_cast<std::int64_t>(rel));
        if (!is_executable_memory(dest, 1)) return JumpDecodeStatus::invalid;
        *shape = JumpShape::lea_rip_jmp;
        *target = dest;
        return JumpDecodeStatus::jump;
    }
    return JumpDecodeStatus::clean;
}

bool module_path_of(const void* address, char* buffer, std::size_t capacity) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module)) {
        return false;
    }
    const DWORD length = GetModuleFileNameA(module, buffer, static_cast<DWORD>(capacity));
    return length > 0 && length < capacity;
}

// 审查 F2：匿名可执行页只能说明"不是已知原生模块"，不能证明是 Mono JIT 方法。
// 身份必须由调用方通过 trusted_origin（Mono 解析层返回值）提供，否则返回 unknown。
PatchOwner real_resolve_owner(void*, const void* address) {
    char path[MAX_PATH]{};
    if (!module_path_of(address, path, sizeof(path))) {
        return PatchOwner::unknown;
    }
    std::string lower(path);
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    if (lower.find("mono-2.0") != std::string::npos ||
        lower.find("mono.dll") != std::string::npos) {
        return PatchOwner::mono_runtime;
    }
    return PatchOwner::third_party;
}

bool real_is_in_module(void*, const void* address, const char* module_hint) {
    if (!module_hint || !*module_hint) return true;  // 空提示跳过校验（本地夹具）
    char path[MAX_PATH]{};
    if (!module_path_of(address, path, sizeof(path))) return false;
    // 按原生模块文件名比对，不区分大小写。
    const char* slash = std::strrchr(path, '\\');
    const char* file = slash ? slash + 1 : path;
    return _stricmp(file, module_hint) == 0;
}

std::string shape_name(JumpShape shape) {
    switch (shape) {
        case JumpShape::rel32_jmp: return "rel32_jmp";
        case JumpShape::rip_indirect_jmp: return "rip_indirect_jmp";
        case JumpShape::rax_abs_jmp: return "rax_abs_jmp";
        case JumpShape::r10_abs_jmp: return "r10_abs_jmp";
        case JumpShape::short_jmp: return "short_jmp";
        case JumpShape::lea_rip_jmp: return "lea_rip_jmp";
        case JumpShape::none: break;
    }
    return "none";
}

} // namespace

PatchChainResult walk_patch_chain_with(void* entry, const void* our_replacement,
                                       std::uint32_t max_hops,
                                       const char* origin_module_hint,
                                       const PatchChainBackend& backend,
                                       const void* trusted_origin,
                                       bool accept_unknown_entry) {
    PatchChainResult result;
    if (!entry || !our_replacement || !backend.decode_jump ||
        !backend.resolve_owner || !backend.is_in_module || max_hops == 0) {
        result.status = NativeHookStatus::invalid_argument;
        result.detail = "patch chain backend incomplete";
        return result;
    }

    // 防自缠绕与循环：visited 包含 entry，命中已访问地址即 chain_too_deep。
    std::unordered_set<void*> visited;
    visited.insert(entry);

    void* current = entry;
    for (std::uint32_t i = 0; i < max_hops; ++i) {
        JumpShape shape = JumpShape::none;
        void* target = nullptr;
        const JumpDecodeStatus decoded =
            backend.decode_jump(backend.context, current, &shape, &target);
        if (decoded == JumpDecodeStatus::invalid) {
            result.status = NativeHookStatus::unreadable_memory;
            result.detail = "chain node at hop " + std::to_string(i) +
                            " is unreadable or invalid";
            return result;
        }
        if (decoded == JumpDecodeStatus::clean) {
            // 链尾：不是跳板。accept_unknown_entry 只放宽调用方直接给出的链首入口；
            // 跳板指向的链尾（i>0）必须给出归属证据或可信来源才能 patch。
            const PatchOwner owner = backend.resolve_owner(backend.context, current);
            const bool trusted = trusted_origin && current == trusted_origin;
            const bool direct_entry = (i == 0 && accept_unknown_entry);
            if ((owner == PatchOwner::unknown || owner == PatchOwner::self) &&
                !trusted && !direct_entry) {
                result.status = NativeHookStatus::foreign_patch;
                result.detail = "chain terminal owner is " +
                                std::to_string(static_cast<int>(owner)) +
                                "; no trusted_origin evidence";
                return result;
            }
            const bool in_module =
                backend.is_in_module(backend.context, current, origin_module_hint);
            result.origin = current;
            result.origin_is_method = trusted || (in_module && owner == PatchOwner::mono_runtime);
            result.status = NativeHookStatus::ok;
            result.detail = "chain length=" + std::to_string(i) +
                            " terminal=" + shape_name(shape) +
                            " origin_is_method=" + (result.origin_is_method ? "1" : "0");
            return result;
        }

        // 是跳板：己方遗留跳板说明已经装过，直接拒绝避免自缠绕。
        if (target == our_replacement) {
            result.status = NativeHookStatus::foreign_patch;
            result.detail = "chain points to our own replacement; refuse to re-enter";
            return result;
        }
        if (visited.find(target) != visited.end()) {
            result.status = NativeHookStatus::chain_too_deep;
            result.detail = "cycle in patch chain";
            return result;
        }
        visited.insert(target);

        // 审查 F2：中间节点的归属同样要判定。unknown/self 只有可信 origin 才放过。
        const PatchOwner hop_owner = backend.resolve_owner(backend.context, target);
        const bool hop_trusted = trusted_origin && target == trusted_origin;
        if ((hop_owner == PatchOwner::unknown || hop_owner == PatchOwner::self) && !hop_trusted) {
            result.status = NativeHookStatus::foreign_patch;
            result.detail = "intermediate chain node owner is " +
                            std::to_string(static_cast<int>(hop_owner)) +
                            "; no trusted_origin evidence";
            return result;
        }

        ChainHop hop;
        hop.address = current;
        hop.shape = shape;
        hop.target = target;
        hop.owner = hop_owner;
        result.hops.push_back(hop);
        current = target;
    }

    result.status = NativeHookStatus::chain_too_deep;
    result.detail = "chain exceeded max_hops";
    return result;
}

PatchChainResult walk_patch_chain(void* entry, const void* our_replacement,
                                  std::uint32_t max_hops,
                                  const char* origin_module_hint,
                                  const void* trusted_origin,
                                  bool accept_unknown_entry) {
    PatchChainBackend backend;
    backend.decode_jump = &real_decode_jump;
    backend.resolve_owner = &real_resolve_owner;
    backend.is_in_module = &real_is_in_module;
    return walk_patch_chain_with(entry, our_replacement, max_hops,
                                 origin_module_hint, backend, trusted_origin,
                                 accept_unknown_entry);
}

} // namespace monobridge::hooks
