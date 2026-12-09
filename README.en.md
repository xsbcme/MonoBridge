<p align="center">
  <img src="docs/assets/brand/monobridge-banner.svg" alt="MonoBridge — Native code. Managed world." width="100%">
</p>

<p align="center"><a href="README.md">中文</a> · <strong>English</strong></p>
<p align="center"><strong>Typed calls. Explicit lifetimes. Host-controlled execution.</strong></p>
<p align="center">
  <a href="#capabilities">Capabilities</a> · <a href="#quick-start">Quick start</a> · <a href="#integration">Integration</a> · <a href="#architecture">Architecture</a> · <a href="docs/README.en.md">Documentation</a>
</p>

MonoBridge is a **modular C++ framework for Mono integration**, designed to embed in native projects. Typed methods, scopes, execution lanes and object handles connect native calls to an already running Mono environment. Business state and host entry points remain application-owned. C++17 is the minimum language requirement; consumers can select a newer C++ standard.

> **Repository status:** private development repository, version `0.1.0`. Current validation targets Windows x64 / Visual Studio 2022. A distribution license for owned code has not been selected; repository access does not grant redistribution rights. No Mono runtime is distributed here.

<a name="capabilities"></a>

## From a typed call to a completed shutdown

| Concern | What MonoBridge provides |
|---|---|
| **Express calls** | Typed static/instance methods, field access, strict signatures and UTF-8 strings |
| **Validate entry** | Lane checks for thread, phase, reentry and runtime identity |
| **Choose execution** | Inject a host Executor, or separately link a library-owned serial worker |
| **Schedule work** | Synchronous calls, cross-thread submission, host-driven pump, quotas, rotation and time budgets |
| **Manage objects** | ObjectRef / WeakRef, roots, handle release and runtime ownership checks |
| **Finish shutdown** | Scope-tree cancellation, active-work draining, stop tickets and retryable cleanup failures |
| **Understand failures** | Owned errors, operation IDs, bounded diagnostics and lost-event counts |
| **Compose optionally** | Application layer for capabilities, feature lifecycles and resource compensation |

Basic values include `void`, `bool`, `int32`, `int64`, `float`, `double` and UTF-8 `string`. Object/member support depends on the selected backend. Arrays, custom value types, generic instantiation, hooks, dynamic Domain unloading and live reconnection require separate extensions and acceptance.

<a name="architecture"></a>

## Clear boundaries. Replaceable integration.

<img src="docs/assets/brand/monobridge-architecture.svg" alt="Host, MonoBridge Runtime and Mono ownership boundaries" width="100%">

**Lane and Executor have different jobs.** A Lane validates the caller's thread and entry phase; an Executor determines where Mono APIs actually run. Keep host executors pumping through release and avoid circular waits between calling and execution threads.

| CMake target | Purpose |
|---|---|
| `MonoBridge::Runtime` | Lifecycle, Scope, Lane, tasks and diagnostics; accepts custom Backend implementations |
| `MonoBridge::Mono.Host` | Mono backend accepting a host Executor, without linking the default worker implementation |
| `MonoBridge::Executor.Serial` | Optional single-thread FIFO executor |
| `MonoBridge::Mono` | Default Mono factory; creates a serial worker when no executor is injected |
| `MonoBridge::Application` | Optional capability, feature and resource orchestration, depending on Runtime |

Hosts own Mono initialization, assembly loading, Domain/image lifetimes, actual entry points and business semantics. MonoBridge owns connection, invocation, scheduling and resource lifecycle. [Explore the architecture →](docs/architecture.en.md)

<a name="quick-start"></a>

## Run a standalone example first

Install Visual Studio 2022 Desktop development with C++, a Windows SDK and CMake 3.24+. From the repository root:

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
.\build\vs2022-x64\Debug\monobridge_counter.exe

cmake --build --preset release --parallel
ctest --preset release
```

`monobridge_counter` uses an in-memory backend and needs no Mono runtime. `monobridge_layered_counter` demonstrates the optional Application layer. These repeatable examples do not establish acceptance on a real Mono runtime.

```cpp
#include <monobridge/runtime.hpp>
#include "counter_backend.hpp" // From samples/; applications may supply their own Backend.

using namespace monobridge;

// require routes Result failures to the application; see the complete sample.
auto runtime = require(Runtime::connect(counter_sample::backend()));
auto scope = require(runtime.create_scope());
auto lane = require(runtime.create_lane("host-main"));
auto add = require(runtime.bind<std::int32_t(std::int32_t)>(
    scope, lane, counter_sample::name("Add")));

auto task = require(runtime.submit(add, 7));
auto progress = require(runtime.pump(lane));
auto result = task.poll();
auto stopped = runtime.stop(); // Observe stopped.completed() before releasing the environment.
```

See [native_counter.cpp](samples/native_counter.cpp) for the complete program and [integration](docs/integration.en.md) for synchronous calls, host phase validation, objects and shutdown ordering.

<a name="integration"></a>

## Choose the integration your host needs

From source:

```cmake
add_subdirectory(path/to/MonoBridge)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

For an existing execution thread, link `MonoBridge::Mono.Host`, inject `MonoOptions::executor` and call `make_mono_backend_with_executor`. For scheduling with a custom backend, set `MONOBRIDGE_BUILD_MONO=OFF` and link `MonoBridge::Runtime`. Examples/tests default off when used as a subdirectory.

Connect to host-loaded Mono using its actual module, assembly and member names:

```cpp
#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>

using namespace monobridge;

auto symbols = require(retain_loaded_mono_module(L"mono-2.0-bdwgc.dll"));
MonoOptions options;
options.symbols = symbols;
// options.executor = hostExecutor; // Optional host-owned serial executor.
auto runtime = require(Runtime::connect(make_mono_backend(std::move(options))));
```

The module wrapper retains an already loaded module. The library neither starts Mono nor selects business assemblies. Validate required exports, Domains and runtime forks in the target environment; see [host execution and object lifetimes](docs/host-object-architecture.en.md).

Static development package:

```powershell
.\tools\binary-package\Build.ps1 -Output C:/libs/monobridge
```

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

Point `CMAKE_PREFIX_PATH` to the complete package. The script supplies Windows x64 static libraries for Debug `/MDd` and Release `/MD`, public headers and configuration; match the compiler and runtime. Package identity/digests detect missing, mixed or unexpectedly modified files, not provenance trust or runtime compatibility. [Package guide →](tools/binary-package/README.en.md)

## Shutdown is observable

```mermaid
stateDiagram-v2
    Running --> Stopping: stop
    Stopping --> Releasing: operations and entries drained
    Releasing --> Stopped: release completed
    Releasing --> CleanupFailed: release failed
    CleanupFailed --> Stopping: explicit retry
```

Stopping rejects new entry and cancels queued tasks. Backend release begins after active calls and execution contexts exit; only successful release publishes `Stopped`. Keep the executor running and Mono/Domain alive through stop completion and dependent-handle release. Before unloading native modules, also wait for the host's own native entry calls to return.

## Source map

```text
include/monobridge/      Public contracts and typed API
src/                    Lifecycle, scheduling, execution and optional Application
backends/mono/          Mono symbol adaptation and bridge protocol
platform/win32/         Loaded-module retention
managed/               Managed bridge and controlled tests
samples/               Standalone backend and layered examples
tests/                 Native, object, host-link and protocol contracts
tools/binary-package/  Static SDK generation and identity checks
docs/                  Architecture, integration, validation and bilingual guides
```

## Documentation and verification

- [Documentation](docs/README.en.md) · [Integration](docs/integration.en.md) · [Architecture](docs/architecture.en.md)
- [Threads, objects and shutdown](docs/host-object-architecture.en.md) · [Validation scope](docs/validation.en.md)
- [Contributing](CONTRIBUTING.en.md) · [Private repository and distribution](docs/publishing.en.md)

Current tests use controlled backends, simulated Mono symbols and local .NET Framework managed entry points. Real Mono forks, GC pressure and consumer-environment integration still need acceptance; these tests do not promise arbitrary Mono/Unity or cross-system compatibility. Validation describes actual commands, results and limits. No unexecuted CI badges are provided.

<!-- project-boundaries -->
See [project boundaries](docs/project-boundaries.en.md) for responsibilities, documentation ownership and this commit’s scope. Features follow checked-out public headers and source; uncommitted local refactors are not repository deliverables.
