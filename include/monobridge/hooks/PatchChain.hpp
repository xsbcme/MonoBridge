#pragma once

#include <monobridge/hooks/NativeHookTypes.hpp>

#include <cstddef>

namespace monobridge::hooks {

// 逐页验证整个区间，拒绝 guard/no-access、跨页失效和指针溢出。
// NativeMethodHook 的入口校验与 PatchChain 共用，避免两处语义漂移。
bool is_executable_memory(const void* address, std::size_t need) noexcept;
bool is_readable_memory(const void* address, std::size_t need) noexcept;

// 可注入的跳板解码后端。生产版本读进程真实内存；测试版本读合成缓冲区。
// 每个回调拿 context，避免全局可变单例。
struct PatchChainBackend {
    void* context = nullptr;

    // 识别 address 处的纯跳转。三态语义：
    //   clean   = 可读可执行、确定不是跳板（普通序言）
    //   jump    = 识别出跳板，shape/target 有效
    //   invalid = 读不到/无效/不确定，必须 fail-closed，不得当作干净入口
    JumpDecodeStatus (*decode_jump)(void* context, const void* address,
                                    JumpShape* shape, void** target) = nullptr;

    // 判定地址归属。无法判定必须返回 PatchOwner::unknown。
    PatchOwner (*resolve_owner)(void* context, const void* address) = nullptr;

    // 判定地址是否落在指定模块。origin_module_hint 为空时测试后端可返回 true。
    bool (*is_in_module)(void* context, const void* address,
                         const char* module_hint) = nullptr;
};

// 通过可注入后端走链。所有校验策略集中在这里，生产/测试共用一条路径。
// trusted_origin 非空时，只有等于它的链尾才被认作可信 Mono 方法；
// 匿名可执行页本身不构成身份证据。
// accept_unknown_entry 只放宽"链首即链尾且无跳板"这一种情况：入口由调用方
// 直接给出，归属证明由上层负责；origin_is_method 仍为 false。
PatchChainResult walk_patch_chain_with(void* entry, const void* our_replacement,
                                       std::uint32_t max_hops,
                                       const char* origin_module_hint,
                                       const PatchChainBackend& backend,
                                       const void* trusted_origin = nullptr,
                                       bool accept_unknown_entry = false);

// 生产入口：decode_jump 读真实内存，resolve_owner 用 VirtualQuery +
// GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS)。
PatchChainResult walk_patch_chain(void* entry, const void* our_replacement,
                                  std::uint32_t max_hops,
                                  const char* origin_module_hint = nullptr,
                                  const void* trusted_origin = nullptr,
                                  bool accept_unknown_entry = false);

} // namespace monobridge::hooks
