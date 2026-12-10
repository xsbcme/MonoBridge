# 托管 Hook 核心与可选适配器

**中文** | [English](managed-hook-boundaries.en.md)

托管核心与可选适配器独立构建。核心只负责会话契约和资源所有权，不修改方法入口；**完整独立 Hook 引擎尚未实现**。

## 目录与依赖

| 目录 | 职责与依赖 |
|---|---|
| `managed/MonoBridge.Hooks` | Catalog、Session、Bridge、`IHookProvider`；只依赖 .NET 基础类库，不引用 MonoMod、Cecil 或兼容适配器 |
| `managed/MonoBridge.Hooks.Tests` | 默认编译 `CoreTests.cs`，使用显式调用的假 Provider；不拦截直接方法调用 |
| `managed/MonoBridge.Hooks.RuntimeDetour` | 原有 Provider 移至独立程序集，保留原实现；外部包清单只在此目录 |
| `managed/MonoBridge.Hooks.RuntimeDetour.Tests` | 原有引擎夹具的可选项目，与核心契约测试分开 |

依赖方向是可选适配器引用核心，核心不会反向加载适配器。现有 C++ `MonoBridge::Hooks` 会话接口与原生 Provider 是另外的层；会话接口不定义机器码实现，也不保证不同引擎修改同一目标时的共存。

## 显式选择 Provider

宿主须调用 `Bridge.Configure(catalog, provider)`。原来的单参数 `Configure(catalog)` 保留为标记废弃的入口，调用时抛出 `NotSupportedException`，不再隐式创建 RuntimeDetour。旧消费者须修改初始化代码；仅替换 DLL 不能保持原来的默认行为。

需要原有兼容 Provider 的消费者还须显式引用新的 `MonoBridge.Hooks.RuntimeDetour.dll`，并自行选择实例。`RuntimeDetourProvider` 命名空间仍为 `MonoBridge.Hooks`，但所属程序集已改变，需要重新编译消费者。核心契约测试不要求该程序集存在。

Provider 安装失败时须自行清理尚未交付的资源；成功后必须返回非空清理句柄。句柄清理失败时，Session 保留所有权并允许重试，因此清理实现须支持失败后重试。`Remove`、`Close` 的 `false` 表示尚未完成，宿主须保留 Session 并稍后重试。停止开始后，新调用退回原委托，不再准入替换逻辑。

Session 的在途计数只覆盖进入它的委托调用。底层 Provider 仍须保证清理完成后不再进入已回收的代码；这些计数不能证明任意原生回调、跳板或模块可以卸载。遗失全部清理所有者后没有自动恢复承诺。

`Bridge.CloseSession()` 在注册表锁外调用 Session 清理，允许宿主清理代码访问 Bridge；并发关闭通过 Session 的清理所有者标记协调。被拒绝的重复配置不会封存调用者尚未使用的 Catalog。原委托形参必须是具体委托类型，不能使用抽象 `Delegate`。

## 默认离线构建

从仓库根运行；默认分支不查找 NuGet、不还原外部包，也不复制引擎 DLL：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass `
  -File scripts/build_managed_hook_tests.ps1 `
  -OutputDirectory build/managed-core
.\build\managed-core\core\MonoBridge.Hooks.Tests.exe
```

输出为 `core/MonoBridge.Hooks.dll` 和 `core/MonoBridge.Hooks.Tests.exe`。源码项目还提供 .NET Framework 4.5.2 / C# 5 的 `.csproj`；直接脚本使用本机 .NET Framework 4 编译器。旧工具依赖固定输出路径时须同步更新。

Windows 的 CMake 默认构建在编译器与 PowerShell 可用时增加 `monobridge_managed_hook_tests`，CTest 增加 `monobridge.managed_hook_contracts`。配置匹配的 Mono 路径后，还增加 `monobridge.mono_hook_contracts`，在独立进程中运行同一自有夹具。

`MONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT` 默认为 `OFF`；默认安装只包含核心托管源码。显式开启后才安装兼容适配器源码，并在测试开启时添加兼容夹具构建；此分支需要 NuGet 和外部依赖。核心契约测试不包含兼容引擎的实际拦截验收。

新目录安装后，可验证安装内容并只从包内生产源码编译核心。测试夹具仍取自源码仓库；输出目录须为新目录：

```powershell
.\scripts\verify_managed_hook_install.ps1 `
  -InstallPrefix build/managed-core-validation/install `
  -OutputDirectory build/managed-core-validation/installed-consumer
```

## 契约覆盖与能力边界

核心契约有 16 组、52 条检查，覆盖依赖引用、隐式引擎拒绝、目录验证、安装失败、空句柄、连续/部分清理失败、原委托、替换异常、在途退出、并发/重入关闭、安装期间停止、Bridge 锁边界。夹具还断言直接调用自有方法保持原结果，避免把假 Provider 误算为方法劫持。

构建矩阵、安装后独立编译和实际结果见[验证范围](validation.md)。先前的资源生命周期工作见[生命周期修复与本地回归](lifecycle-regressions.md)。

托管核心不包含独立方法拦截引擎；原生入口修改由 `NativeMethodHook` 提供，并已通过受控回归及实际消费宿主接入验证。任意回调排空、动态卸载和跨引擎同目标共存不由托管核心会话测试保证，由采用这些场景的消费方验证。
