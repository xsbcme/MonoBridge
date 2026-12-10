# 源码配置验证与复现

**中文** | [English](validation.en.md)

以下为包含运行时生命周期与托管核心夹具的源码配置验证，记录日期为 2026-12-09，环境为 Windows x64 / Visual Studio 2022。发布包须对照其源码、构建选项和包身份验证，不能仅按版本号套用另一配置的测试结果。

## 配置矩阵

| 配置 | Debug / Release 已记录结果 |
|---|---|
| 运行时，关闭 Hooks、Native Hooks 与兼容适配器，启用真实 Mono 生命周期夹具 | CTest 各 9/9，包含真实 Mono 各 19 条检查 |
| 托管核心配置，关闭 Native Hooks 与兼容适配器，启用匹配的 Mono | CTest 各 14/14；.NET Framework 与真实 Mono 核心契约各 16 组、52 条检查 |
| 生命周期契约默认配置 | CTest 各 13/13 |
| 关闭 Hooks 与 Native Hooks 的契约配置 | CTest 各 8/8 |
| 运行时 SDK 安装后消费者 | 两配置各 2/2，仅通过安装包消费 Mono.Host 与无 Hooks 的 Full |
| .NET Framework 托管桥接入口 | 23 组，`managed_bridge=424 failures=0` |

Runtime 生命周期回归覆盖 23 组，假资源 Provider 生命周期 11 组，HookSession 契约 12 组。核心夹具使用假 Provider，直接方法调用保持原行为；通过核心夹具不表示已经实现独立拦截引擎。

真实 Mono 夹具在独立进程运行自有 `OwnedLifecycleFixture.dll`，验证对象返回、引用存活、失效、释放和停止。Mono 与匹配框架程序集由测试环境提供，不随库分发。

## 复现运行时矩阵

官方 Windows x64 Mono 6.12.0.206 安装包来自 [Mono 稳定版下载页](https://www.mono-project.com/download/stable/)（文件 `mono-6.12.0.206-x64-0.msi`）。本地验证所用 MSI 的 SHA-256 为 `4125f57d97cfa88257915edc969e913de198cd8e22396a29849037479a0ac368`；下载后先执行 `Get-FileHash -Algorithm SHA256 .\mono-6.12.0.206-x64-0.msi` 核对。安装该 MSI 后，从**同一次安装**的 `EmbedRuntime/mono-2.0-sgen.dll`、`etc/mono` 与 `lib/mono/4.5` 设置 `$monoDll`、`$monoConfig` 和 `$monoAssemblies`。选择标准 `lib/mono/4.5`，不要使用 Portable Profile 的 `mscorlib.dll`。源码树内的 `tests/runtime-official/` 是本机提取夹具目录，已被 Git 忽略；不作为 SDK 或仓库附件分发。

将这三个变量设置为对应运行库文件、配置目录与框架程序集目录，然后从仓库根运行：

```powershell
cmake -S . -B build/runtime-validation -G "Visual Studio 17 2022" -A x64 `
  -DMONOBRIDGE_BUILD_TESTS=ON -DMONOBRIDGE_BUILD_EXAMPLES=ON `
  -DMONOBRIDGE_WARNINGS_AS_ERRORS=ON -DMONOBRIDGE_BUILD_HOOKS=OFF `
  -DMONOBRIDGE_BUILD_NATIVE_HOOKS=OFF -DMONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT=OFF `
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

SDK 输出目录须尚不存在。安装后消费者位于 `tests/consumers/no_hooks`，通过 `CMAKE_PREFIX_PATH` 指向新 SDK，并分别执行 Debug 与 Release。SDK 包含 5 个静态库，分别使用 `/MDd` 与 `/MD`；相关 37 项头、库和配置清单已验证。

生命周期矩阵与断言见[生命周期契约](lifecycle-regressions.md)，托管核心构建见[托管适配器边界](managed-hook-boundaries.md)。默认直接编译脚本不依赖 NuGet；使用 .NET Framework 4.5.2 项目构建时须安装对应引用程序集。仅使用缓存编译过的可选兼容引擎不计入实际拦截验收。

## 验收边界

尚未认证实际游戏宿主、长期 GC 压力、多域、动态卸载、任意原生回调排空和跨引擎同目标共存。资源所有权与清理协议通过测试，不表示任意跳板或模块已可卸载。完整独立 Hook 引擎尚未交付。

检查文档运行 `python -B scripts/verify_docs.py`；构建日志和临时结果保留在输出目录，不随源码提交。
