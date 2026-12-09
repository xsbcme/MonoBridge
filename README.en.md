<p align="center">
  <img src="docs/assets/brand/monobridge-banner.svg" alt="MonoBridge — Extend Mono games with C++." width="100%">
</p>

<p align="center"><a href="README.md">中文</a> · <strong>English</strong></p>
<p align="center"><strong>Build extensions and companion features for Mono games with C++.</strong></p>
<p align="center">
  <a href="#capabilities">Capabilities</a> · <a href="#quick-start">Quick start</a> · <a href="#integration">Integration</a> · <a href="#architecture">Architecture</a> · <a href="docs/README.en.md">Documentation</a>
</p>

MonoBridge is a **C++ bridge framework for Mono game extensions and companion features**. It connects to an existing game runtime or consumer-initialized Mono, providing typed managed calls, field access and object lifetime management. Inject a host executor or use the default serial executor, with shared task scheduling, shutdown cleanup and error diagnostics. Use these APIs to build state inspection, parameter adjustment, debugging tools and companion features.

The primary integration scenario connects to **Mono already running inside a game**. A consumer-initialized Mono runtime can also support standalone tools and tests. Consumers define game rules, version mappings, interfaces and deployment; the library supplies reusable bridge APIs. C++17 is the minimum language requirement; consumers can select a newer C++ standard.

> **Project status:** `0.1.0` development version, licensed under the [MIT License](LICENSE). The public source baseline is validated on Windows x64 / Visual Studio 2022. Later local development also passed real Mono separate-process lifecycle and static-SDK consumer tests; those implementation additions are not included in this documentation commit. See the baseline-specific record. See [validation scope](docs/validation.en.md).

<a name="capabilities"></a>

## Start with the game feature

| What you want to build | Bridge capabilities to use |
|---|---|
| **State inspection and debugging** | Bind managed methods and fields, then present readings in your own tools or interface |
| **Parameter adjustment and helper actions** | Read/write bound fields and invoke existing managed logic at valid game entry points |
| **Track game objects** | Express references with ObjectRef / WeakRef and check runtime ownership |
| **Compose extension features** | Isolate scopes, cancel tasks and optionally orchestrate feature activation with Application |
| **Use your own execution and tooling** | Inject an executor and symbol source, or select the default serial executor |

These are ways to build features with the library. Consumers implement game-member mappings, feature logic and version adaptation. Mono thread attachment alone does not satisfy game main-thread or frame-phase requirements; consumers enforce those through execution and entry contracts.

## Infrastructure behind the features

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

`monobridge_counter` uses an in-memory backend to introduce binding, submission and shutdown. `monobridge_layered_counter` demonstrates optional feature orchestration. Game integrations use the same contracts with the Mono backend and actual game members. This in-memory example is separate from tests where a consumer initializes real Mono.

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

## Two runtime sources, one bridge API

| Integration scenario | Where Mono comes from | Consumer integration |
|---|---|---|
| **In-game extensions: primary scenario** | The game has initialized Mono and loaded assemblies | Supply existing runtime symbols and a target Domain; execute features at verified game entry points |
| **Standalone tools and tests** | The consumer loads, initializes and owns Mono | Connect after initialization; stop the bridge and release handles before cleaning up the owned runtime |

Both scenarios supply symbols, a target Domain and optional image lookup through `MonoOptions`. MonoBridge does not create a second runtime to replace the game's Mono or initialize/clean up Mono itself. This repository does not distribute Mono. **Runtime ownership and executor selection are independent**: host injection and the default serial executor are scheduling choices.

From source:

```cmake
add_subdirectory(path/to/MonoBridge)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

For an existing execution thread, link `MonoBridge::Mono.Host`, inject `MonoOptions::executor` and call `make_mono_backend_with_executor`. For scheduling with a custom backend, set `MONOBRIDGE_BUILD_MONO=OFF` and link `MonoBridge::Runtime`. Examples/tests default off when used as a subdirectory.

Primary scenario: connect to Mono already loaded by the game. Use the target environment's actual module, Domain, assembly and member names:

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

For game integration, the game owns Mono initialization, assembly loading and final cleanup. Consumers select existing Domains/assemblies, arrange entry points and release bridge resources before runtime teardown. A standalone tool owns its runtime instead. MonoBridge handles connection, invocation, scheduling and bridge-resource lifetimes. [Explore the architecture →](docs/architecture.en.md)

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
- [Contributing](CONTRIBUTING.en.md) · [Public source and distribution](docs/publishing.en.md)
- [GitHub builds and Releases](docs/github-actions.en.md): ordinary commits run checks; validated version tags publish Windows x64 static SDKs.

December 9, 2026: the public source baseline passed Debug/Release CTest **7/7 each** and installed consumers **2/2 each**. Later local runtime development passed **9/9 each**, including **19 owned-object real Mono lifecycle checks each**, plus fresh static-SDK consumers **2/2 each**. The managed entry passed **23 groups and 424 checks**. Local implementation additions and fixtures are not published in this documentation commit. Game hosts, other forks, sustained GC pressure and dynamic Domain unloading require separate acceptance. [Configurations, baselines and results](docs/validation.en.md).

<!-- project-boundaries -->
See [project boundaries](docs/project-boundaries.en.md) for responsibilities, documentation ownership and this commit’s scope. Features follow checked-out public headers and source; uncommitted local refactors are not repository deliverables.
