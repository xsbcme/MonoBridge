# Managed Hook core and optional adapter

[中文](managed-hook-boundaries.md) | **English**

The managed core and optional adapter build independently. The core owns session contracts and resources without modifying method entries. **A complete independent Hook engine has not been implemented.**

## Directories and dependencies

| Directory | Responsibility and dependencies |
|---|---|
| `managed/MonoBridge.Hooks` | Catalog, Session, Bridge and `IHookProvider`; .NET base libraries only, with no MonoMod, Cecil or adapter reference |
| `managed/MonoBridge.Hooks.Tests` | Builds `CoreTests.cs` by default, using an explicitly invoked fake provider; direct method calls are not intercepted |
| `managed/MonoBridge.Hooks.RuntimeDetour` | Existing provider moved unchanged into a separate assembly; external package declarations live here |
| `managed/MonoBridge.Hooks.RuntimeDetour.Tests` | Optional project for the existing engine fixtures, separate from core contract tests |

The adapter references the core; the core does not load the adapter. Existing C++ `MonoBridge::Hooks` sessions and the native provider are separate layers. Session interfaces do not define native patching or guarantee coexistence of engines modifying the same target.

## Explicit provider selection

Hosts must call `Bridge.Configure(catalog, provider)`. The retained one-argument overload is obsolete and throws `NotSupportedException`; it no longer selects RuntimeDetour implicitly. Existing consumers must update initialization. Replacing DLLs alone does not preserve the previous default behavior.

Consumers choosing the existing compatibility provider must also reference `MonoBridge.Hooks.RuntimeDetour.dll` explicitly. `RuntimeDetourProvider` keeps the `MonoBridge.Hooks` namespace but moves assemblies, requiring consumer recompilation. Core contract tests do not need that assembly.

A provider must clean up unpublished resources when installation fails and return a non-null cleanup handle on success. Session retains ownership after cleanup failure and permits retries, so handle cleanup must support retry after failure. `Remove` or `Close` returning false means pending work: retain the session and retry later. Once stopping begins, new invocations fall back to the original delegate rather than entering replacement logic.

Session activity counts cover only its delegate invocations. The underlying provider must still guarantee cleanup completion prevents entry into reclaimed code. These counts do not prove arbitrary native callbacks, trampolines or modules can be unloaded. Discarding every cleanup owner has no automatic recovery guarantee.

`Bridge.CloseSession()` runs session cleanup outside the registry lock so host cleanup can access Bridge. Session disposal ownership coordinates concurrent close. Rejected reconfiguration leaves the unused catalog mutable. Original-call parameters must use a concrete delegate type rather than abstract `Delegate`.

## Default offline build

Run from the repository root. The default branch does not discover NuGet, restore packages or copy engine assemblies:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass `
  -File scripts/build_managed_hook_tests.ps1 `
  -OutputDirectory build/managed-core
.\build\managed-core\core\MonoBridge.Hooks.Tests.exe
```

Outputs are `core/MonoBridge.Hooks.dll` and `core/MonoBridge.Hooks.Tests.exe`. Source projects target .NET Framework 4.5.2 / C# 5; the direct script uses the local .NET Framework 4 compiler. Update tooling that relied on the previous output layout.

Windows CMake builds add `monobridge_managed_hook_tests` and CTest entry `monobridge.managed_hook_contracts` when the compiler and PowerShell are available. Matching Mono paths additionally enable `monobridge.mono_hook_contracts`, running the same owned fixture in a separate process.

`MONOBRIDGE_BUILD_RUNTIMEDETOUR_COMPAT` defaults to `OFF`. Default installation includes only managed core sources. Explicit opt-in installs adapter sources and, with tests enabled, adds the compatibility fixture build. This branch requires NuGet and external dependencies. Core contract tests do not include actual compatibility-engine interception acceptance.

After installing to a fresh prefix, check its contents and compile production code exclusively from installed sources. The consumer fixture still comes from the repository; choose a fresh output directory:

```powershell
.\scripts\verify_managed_hook_install.ps1 `
  -InstallPrefix build/managed-core-validation/install `
  -OutputDirectory build/managed-core-validation/installed-consumer
```

## Contract coverage and capability limits

The core suite contains 16 cases and 52 checks: assembly references, implicit engine rejection, catalog validation, install failure, null handles, repeated/partial cleanup failures, original forwarding, replacement exceptions, activity drain, concurrent/reentrant close, stop during install and Bridge lock boundaries. It also asserts direct owned-method calls remain unchanged, keeping fake-provider tests distinct from interception tests.

See [validation](validation.en.md) for build matrices, installed-source compilation and measured results, and [lifecycle regressions](lifecycle-regressions.en.md) for earlier ownership work.

The managed core does not include an independent interception engine. `NativeMethodHook` provides native entry modification and has passed controlled regressions and integration in an actual consumer host. Managed-core session tests do not establish arbitrary callback draining, dynamic unloading or same-target cross-engine coexistence; consumers exercising those scenarios validate them in their own environments.
