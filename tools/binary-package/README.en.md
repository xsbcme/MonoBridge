# MonoBridge static development package

[中文](README.md) | **English**

A Windows x64 / MSVC 2022 Mono integration SDK requiring C++17 or newer. It includes Debug/Release static libraries, public headers, CMake configuration and library-owned integration guides. Match compiler, architecture and configuration with the consumer. Dynamic MSVC runtimes are /MDd and /MD respectively.

For ordinary runtime calls, object access and executors, run `Build.ps1 -Output C:/libs/monobridge-runtime -RuntimeOnly`. This configuration disables optional Hook targets and their compatibility adapter in a separate build directory. Both Debug/Release, the default Mono factory and host-executor integration remain available. The output directory must not already exist; pin the new package identity before reconfiguring and testing consumers.

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

Set CMAKE_PREFIX_PATH to the package root. Connect to existing game Mono, or initialize Mono in a standalone consumer first. The runtime owner retains it; the library does not start/unload the runtime or select business assemblies.

| Target | Purpose |
|---|---|
| MonoBridge::Runtime | Lifecycle, lanes, tasks and diagnostics |
| MonoBridge::Mono.Host | Mono backend requiring an injected Executor |
| MonoBridge::Executor.Serial | Optional default serial worker |
| MonoBridge::Mono | Default factory creating a worker when no executor is injected |
| MonoBridge::Application | Optional generic feature and resource orchestration |

For a host executor, select Mono.Host, inject MonoOptions::executor and call make_mono_backend_with_executor. Keep execution pumping through release. See [host contracts](../../docs/host-object-architecture.en.md) for execution and [architecture](../../docs/architecture.en.md) for interfaces/state machines.

Consumers own business semantics, multi-library wiring, legal thread/phase entry and application shutdown. Library tests do not establish acceptance for arbitrary hosts or Mono forks.

CMake verifies hashes of public headers, libraries and configuration. Set MonoBridge_EXPECTED_PACKAGE_ID to pin a validated package. Replace the entire SDK, reconfigure and retest; do not mix files from different packages. Integrity does not replace provenance trust or runtime compatibility acceptance.

Project-owned code uses the [MIT License](../../LICENSE). Keep LICENSE with distributed SDKs. Mono itself is not included and retains its own licensing terms.

**The packaging pipeline passed local validation:** Debug/Release contract tests 8/8 each, managed bridge 424 checks with zero failures, packaged-document checks 14 assets / 40 links with zero failures, and independent extracted-ZIP consumers 2/2 each. The separate full-source configuration passed Debug/Release CTest 16/16 each with official Mono 6.12.0.206. See [validation](../../docs/validation.en.md) for configurations, reproduction commands and scope.
