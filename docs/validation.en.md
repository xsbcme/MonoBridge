# Source-configuration validation and reproduction

[中文](validation.md) | **English**

These source configurations include runtime lifecycle and managed-core fixtures. Results were recorded on December 9, 2026, on Windows x64 / Visual Studio 2022. Validate a distribution against its matching source, options and package identity; a version number alone does not transfer results between configurations.

## Configuration matrix

| Configuration | Recorded Debug / Release results |
|---|---|
| Runtime, Hooks/Native Hooks/compatibility adapter disabled, real Mono lifecycle enabled | CTest 9/9 each, including 19 real-Mono checks each |
| Managed core, Native Hooks/compatibility adapter disabled, matching Mono enabled | CTest 14/14 each; .NET Framework and actual Mono core contracts each 16 cases / 52 checks |
| Default lifecycle-contract configuration | CTest 13/13 each |
| Contracts with Hooks and Native Hooks disabled | CTest 8/8 each |
| Installed runtime-SDK consumers | 2/2 each, consuming Mono.Host and Full without Hooks only through the installation |
| .NET Framework managed bridge entry | 23 groups, `managed_bridge=424 failures=0` |

Runtime lifecycle regressions cover 23 groups, fake-resource Provider lifetime 11 groups and HookSession contracts 12 groups. Core fixtures use a fake Provider and leave direct method calls unchanged. Passing core contracts does not implement an independent interception engine.

The actual Mono fixture runs owned `OwnedLifecycleFixture.dll` in a separate process, checking object returns, reference lifetime, invalidation, release and shutdown. The test environment supplies Mono and matching framework assemblies; the library does not redistribute them.

## Reproduce the runtime matrix

The official Windows x64 Mono 6.12.0.206 installer comes from the [Mono stable downloads page](https://www.mono-project.com/download/stable/) (`mono-6.12.0.206-x64-0.msi`). The MSI used for local validation has SHA-256 `4125f57d97cfa88257915edc969e913de198cd8e22396a29849037479a0ac368`; verify a download with `Get-FileHash -Algorithm SHA256 .\mono-6.12.0.206-x64-0.msi`. After installing the MSI, use `EmbedRuntime/mono-2.0-sgen.dll`, `etc/mono`, and `lib/mono/4.5` from the **same installation** for `$monoDll`, `$monoConfig`, and `$monoAssemblies`. Use the standard `lib/mono/4.5`, not a Portable Profile `mscorlib.dll`. The local extracted fixture at `tests/runtime-official/` is Git-ignored; neither the SDK nor the repository distributes it.

Set these three variables to the corresponding runtime file, configuration directory and framework assembly directory, then run from the repository root:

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

Use a new SDK output directory. Installed consumers are in `tests/consumers/no_hooks`; point `CMAKE_PREFIX_PATH` at the new SDK and build/test Debug and Release. The SDK contains five static libraries using `/MDd` and `/MD` respectively; its 37 header, library and configuration manifest entries were verified.

See [lifecycle contracts](lifecycle-regressions.en.md) for matrix/assertions and [managed adapter boundaries](managed-hook-boundaries.en.md) for core builds. The default direct compiler script requires no NuGet. Building the .NET Framework 4.5.2 project requires its reference assemblies. Compilation of an optional compatibility engine from cached dependencies does not count as actual interception acceptance.

## Acceptance limits

Actual game hosts, sustained GC pressure, multiple domains, dynamic unloading, arbitrary native callback draining and same-target cross-engine coexistence remain unverified. Resource-ownership/cleanup tests do not prove that arbitrary trampolines or modules are unloadable. A complete independent Hook engine remains outside delivered capabilities.

Run `python -B scripts/verify_docs.py` for documentation checks. Keep logs and temporary results in output directories, outside source commits.
