# 源码配置验证与复现

**中文** | [English](validation.en.md)

Windows x64 / Visual Studio 2022 上，当前源码已通过以下本地验证。记录日期：2026-12-10；源码提交：`8a83a8f`（`main`）。完整源码测试与无 Hooks SDK 发布测试采用不同构建配置，分别列出。

## 配置矩阵

| 配置 | Debug / Release 已记录结果 |
|---|---|
| 完整源码：启用 Hooks、Native Hooks 和官方 Mono 6.12.0.206；关闭 RuntimeDetour 兼容适配器 | CTest 各 16/16；真实 Mono 生命周期各 19 条检查；独立 Mono 进程中的托管核心契约各 16 组、52 条检查；原生 Hook 测试覆盖安装/移除、trampoline、跨页权限和 `VirtualProtect` 恢复失败注入 |
| 静态 SDK 发布：关闭 Hooks、Native Hooks 和 RuntimeDetour 兼容适配器，不加载 Mono | 契约 CTest 各 8/8；托管桥接 23 组、424 条检查、零失败；包内文档检查 14 项、40 个链接、零失败；ZIP 解压后独立消费者各 2/2 |

Runtime 生命周期回归覆盖 23 组，假资源 Provider 生命周期 11 组，HookSession 契约 12 组。核心夹具使用假 Provider，直接方法调用保持原行为；通过核心夹具不表示已经实现独立拦截引擎。

真实 Mono 夹具在独立进程运行自有 `OwnedLifecycleFixture.dll`，验证对象返回、引用存活、失效、释放和停止。另一独立 Mono 进程运行托管核心契约，实际加载运行时并使用假 Provider；原生 Hook 用例在受控入口验证机器码修改与回滚。此外，库已在实际消费宿主中完成接入与运行验证；业务侧的测试记录由消费方项目维护，公开仓库使用独立夹具提供可复现的库级结果。Mono 与匹配框架程序集由测试环境提供，不随库分发。

## 复现运行时矩阵

官方 Windows x64 Mono 6.12.0.206 安装包来自 [Mono 稳定版下载页](https://www.mono-project.com/download/stable/)（文件 `mono-6.12.0.206-x64-0.msi`）。本地验证所用 MSI 的 SHA-256 为 `4125f57d97cfa88257915edc969e913de198cd8e22396a29849037479a0ac368`；下载后先执行 `Get-FileHash -Algorithm SHA256 .\mono-6.12.0.206-x64-0.msi` 核对。安装该 MSI 后，从**同一次安装**的 `EmbedRuntime/mono-2.0-sgen.dll`、`etc/mono` 与 `lib/mono/4.5` 设置 `$monoDll`、`$monoConfig` 和 `$monoAssemblies`。选择标准 `lib/mono/4.5`，不要使用 Portable Profile 的 `mscorlib.dll`。源码树内的 `tests/runtime-official/` 是本机提取夹具目录，已被 Git 忽略；不作为 SDK 或仓库附件分发。

将这三个变量设置为对应运行库文件、配置目录与框架程序集目录，然后从仓库根运行：

```powershell
cmake -S . -B build/runtime-validation -G "Visual Studio 17 2022" -A x64 `
  -DMONOBRIDGE_BUILD_TESTS=ON -DMONOBRIDGE_BUILD_EXAMPLES=ON `
  -DMONOBRIDGE_WARNINGS_AS_ERRORS=ON -DMONOBRIDGE_BUILD_HOOKS=ON `
  -DMONOBRIDGE_BUILD_NATIVE_HOOKS=ON -DMONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT=OFF `
  "-DMONOBRIDGE_MONO_RUNTIME_DLL=$monoDll" `
  "-DMONOBRIDGE_MONO_CONFIG_DIR=$monoConfig" `
  "-DMONOBRIDGE_MONO_ASSEMBLY_PATH=$monoAssemblies"
cmake --build build/runtime-validation --config Debug --parallel
ctest --test-dir build/runtime-validation -C Debug --output-on-failure
cmake --build build/runtime-validation --config Release --parallel
ctest --test-dir build/runtime-validation -C Release --output-on-failure
.\scripts\build_managed_tests.cmd
.\tools\binary-package\Build.ps1 -RuntimeOnly -Output C:/libs/monobridge-runtime
```

上面的 CMake 命令复现完整源码测试；`Build.ps1 -RuntimeOnly` 单独构建无 Hooks SDK。SDK 输出目录须尚不存在。安装后消费者位于 `tests/consumers/no_hooks`，通过 `CMAKE_PREFIX_PATH` 指向新 SDK，并分别执行 Debug 与 Release。完整的 ZIP 打包及独立消费者验证流程见[自动构建说明](https://github.com/xsbcme/MonoBridge/blob/main/docs/github-actions.md)。

生命周期矩阵与断言见[生命周期契约](lifecycle-regressions.md)，托管核心构建见[托管适配器边界](managed-hook-boundaries.md)。默认直接编译脚本不依赖 NuGet；使用 .NET Framework 4.5.2 项目构建时须安装对应引用程序集。仅使用缓存编译过的可选兼容引擎不计入实际拦截验收。

## 验证范围

公开可复现的结果覆盖上表两套配置；实际消费宿主的接入验证是补充验证，不作为所有 Mono 分支或宿主环境的通用兼容承诺。托管核心使用假 Provider 验证会话契约，独立托管方法入口拦截引擎不属于当前交付；动态 Domain 卸载、跨引擎同目标共存等场景按消费方需求单独验证。

检查文档运行 `python -B scripts/verify_docs.py`；构建日志和临时结果保留在输出目录，不随源码提交。
