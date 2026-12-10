# Source-configuration validation and reproduction

[中文](validation.md) | **English**

The current source passed the following local checks on Windows x64 / Visual Studio 2022. Recorded December 10, 2026, at source commit `8a83a8f` (`main`). Full-source tests and the no-Hooks SDK release pipeline use separate build configurations.

## Configuration matrix

| Configuration | Recorded Debug / Release results |
|---|---|
| Full source: Hooks and Native Hooks enabled with official Mono 6.12.0.206; RuntimeDetour compatibility adapter disabled | CTest 16/16 each; real Mono lifecycle 19 checks each; managed-core contracts in a separate Mono process 16 cases / 52 checks each; native-hook tests cover install/remove, trampoline, cross-page protection and injected `VirtualProtect` restoration failure |
| Static SDK release: Hooks, Native Hooks and RuntimeDetour compatibility adapter disabled; Mono not loaded | Contract CTest 8/8 each; managed bridge 23 groups / 424 checks / zero failures; packaged-document checks 14 assets / 40 links / zero failures; independent extracted-ZIP consumers 2/2 each |

Runtime lifecycle regressions cover 23 groups, fake-resource Provider lifetime 11 groups and HookSession contracts 12 groups. Core fixtures use a fake Provider and leave direct method calls unchanged. Passing core contracts does not implement an independent interception engine.

The real-Mono fixture runs owned `OwnedLifecycleFixture.dll` in a separate process, checking object returns, reference lifetime, invalidation, release and shutdown. Another Mono process exercises managed-core contracts with a fake Provider; native-hook cases verify entry patching and rollback on controlled targets. The library has also been integrated and run in an actual consumer host. Consumer-specific test records remain with the consumer project, while this repository provides independently reproducible library tests. The test environment supplies Mono and matching framework assemblies; the library does not redistribute them.

## Reproduce the runtime matrix

The official Windows x64 Mono 6.12.0.206 installer comes from the [Mono stable downloads page](https://www.mono-project.com/download/stable/) (`mono-6.12.0.206-x64-0.msi`). The MSI used for local validation has SHA-256 `4125f57d97cfa88257915edc969e913de198cd8e22396a29849037479a0ac368`; verify a download with `Get-FileHash -Algorithm SHA256 .\mono-6.12.0.206-x64-0.msi`. After installing the MSI, use `EmbedRuntime/mono-2.0-sgen.dll`, `etc/mono`, and `lib/mono/4.5` from the **same installation** for `$monoDll`, `$monoConfig`, and `$monoAssemblies`. Use the standard `lib/mono/4.5`, not a Portable Profile `mscorlib.dll`. The local extracted fixture at `tests/runtime-official/` is Git-ignored; neither the SDK nor the repository distributes it.

Set these three variables to the corresponding runtime file, configuration directory and framework assembly directory, then run from the repository root:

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

The CMake command above reproduces the full-source tests; `Build.ps1 -RuntimeOnly` builds a separate no-Hooks SDK. Use a new SDK output directory. Installed consumers are in `tests/consumers/no_hooks`; point `CMAKE_PREFIX_PATH` at the new SDK and build/test Debug and Release. See [GitHub builds](https://github.com/xsbcme/MonoBridge/blob/main/docs/github-actions.en.md) for the complete ZIP packaging and independent consumer validation pipeline.

See [lifecycle contracts](lifecycle-regressions.en.md) for matrix/assertions and [managed adapter boundaries](managed-hook-boundaries.en.md) for core builds. The default direct compiler script requires no NuGet. Building the .NET Framework 4.5.2 project requires its reference assemblies. Compilation of an optional compatibility engine from cached dependencies does not count as actual interception acceptance.

## Validation scope

The matrix above is reproducible from this repository. Integration and runtime validation in an actual consumer host add coverage without implying compatibility with every Mono fork or host. The managed core tests session contracts using a fake Provider; an independent managed-method entry interception engine is not part of this release. Consumer-specific scenarios such as dynamic Domain unloading and same-target cross-engine coexistence are validated by the integrating project when needed.

Run `python -B scripts/verify_docs.py` for documentation checks. Keep logs and temporary results in output directories, outside source commits.
