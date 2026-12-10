# MonoBridge integration guide

[中文](integration.md) | **English**

MonoBridge 0.1.3 is a C++ framework for extending Mono-based games. The primary scenario connects to the game's existing Mono; consumer-initialized Mono is also usable for standalone tools and tests. Both use the same bridge API, while the runtime owner handles initialization and final cleanup. C++17 is the minimum language requirement; consumers can select a newer C++ standard. CMake targets publish `cxx_std_17` as a minimum requirement rather than pinning consumers to C++17. Its first validated platform is Windows x64; the public namespace is `monobridge`.

## Capabilities and boundaries

The library provides standalone CMake/static-package integration, injectable Backend implementations, Runtime/Scope/ExecutionContext/stop tickets, typed static and instance methods, fields, ObjectRef/WeakRef, host-injected or optional serial execution, lane thread/phase checks, scheduling isolation, feature orchestration, resource compensation and bounded diagnostics.

Mono adaptation resolves exports from loaded modules, attaches threads, switches Domains and matches signatures strictly. Basic values include void, bool, int32, int64, float, double and UTF-8 strings. Errors include managed exceptions, null results, signature mismatches and encoding failures. Actual object/member support depends on the selected backend and runtime acceptance.

Arrays, custom value types, generic instantiation, hooks, dynamic Domain unloading and live reconnection need independent extension and acceptance. See [host contracts](host-object-architecture.en.md). The library defines Mono connection, invocation, scheduling and resource lifetime; consumers own business interpretation, legal entry points and multi-library integration records.

## Source map

Public contracts live in include/monobridge; src implements lifecycle, scheduling, tasks, execution and errors. backends/mono adapts Mono, platform/win32 retains loaded modules, samples provides independent backend examples, tests contains native contracts, managed contains the companion bridge/tests, and cmake configures installation. Documentation records implementation constraints and extension boundaries.

## Build and test

Use Visual Studio 2022 Desktop development with C++ and CMake 3.24+. From the repository root:

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug
ctest --preset debug
cmake --build --preset release
ctest --preset release
.\build\vs2022-x64\Release\monobridge_counter.exe
```

Framework targets enable /W4. MONOBRIDGE_WARNINGS_AS_ERRORS enables /WX and is on in the development preset. monobridge_counter uses an in-memory backend. monobridge_mono_tests exercises the actual adapter with controlled symbols, including argument layout, signature matching, GCHandle release and encoding. Native tests cover Runtime, objects, Mono adaptation, protocol, host-only linkage, features/resources and the layered example. Managed tests have a separate build target. Matching Mono paths additionally enable `monobridge.mono_lifecycle_smoke`, which passed real Mono object/release tests in an owned separate process in both configurations. Independent installed-SDK consumers also passed. See [validation](validation.en.md) for configuration and commands; consumers still accept game-host entry points and business effects.

### Add sources

```cmake
add_subdirectory(path/to/MonoBridge)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

Examples/tests default off as a subdirectory; MONOBRIDGE_BUILD_EXAMPLES and MONOBRIDGE_BUILD_TESTS control them. With MONOBRIDGE_BUILD_MONO=OFF, link MonoBridge::Runtime for a custom backend.

For host scheduling, link MonoBridge::Mono.Host, inject MonoOptions::executor and call make_mono_backend_with_executor. Runtime and Mono.Host contain no default worker implementation. make_serial_executor belongs to MonoBridge::Executor.Serial. MonoBridge::Mono retains the default factory and links that executor target, creating a worker if none is supplied. Direct serial-executor consumers should link its target explicitly.

### Use an installed SDK

```powershell
.\tools\binary-package\Build.ps1 -Output C:/libs/monobridge
```

Choose a new output directory. The Windows x64 package includes Debug/Release static libraries, Debug symbols, headers and CMake configuration. The script uses VS2022 and the dynamic MSVC runtime, /MDd for Debug and /MD for Release. The host supplies already running Mono. Runtime, Mono.Host, Executor.Serial, Mono and Application are individually selectable.

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Runtime Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

Set CMAKE_PREFIX_PATH to the package root. Match compiler, architecture, configuration and MSVC runtime; CMAKE_MSVC_RUNTIME_LIBRARY selects runtime policy for custom builds.

The packaging script records MonoBridge_PACKAGE_ID and file hashes. find_package verifies headers/libraries/configuration and stops on missing or mismatched files. Set MonoBridge_EXPECTED_PACKAGE_ID before find_package to pin a validated SDK; update it after replacing and validating a complete package. Integrity identifies mixed or accidentally modified contents, not trust or runtime compatibility. Ordinary cmake --install packages do not include this manifest.

## Call flow

The complete program and require helper are in samples/native_counter.cpp. require turns a failed Result into application-handled failure.

```cpp
#include <monobridge/runtime.hpp>
#include "counter_backend.hpp"
#include <stdexcept>

using namespace monobridge;
template <class T> T require(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

void run_sample() {
    auto runtime = require(Runtime::connect(counter_sample::backend()));
    auto scope = require(runtime.create_scope());
    auto lane = require(runtime.create_lane("main"));
    auto add = require(runtime.bind<std::int32_t(std::int32_t)>(
        scope, lane, {{"CounterSample", "Sample", "Counter"}, "Add"}));
    auto task = require(runtime.submit(add, 7));
    auto progress = require(runtime.pump(lane, 16));
    auto result = task.poll();
    if (result) {
        auto value = require(std::move(*result));
        (void)value;
        (void)progress;
    }
    auto stopped = runtime.stop();
    if (!stopped.completed()) {
        // Release outstanding entries and observe the ticket again.
    }
}
```

For synchronous calls, obtain ExecutionContext from runtime.enter(lane), then call runtime.invoke(context, method, arguments...). Context destruction releases entry ownership.

### Validate host timing

LaneOptions::validate_entry runs on the lane thread and checks host-maintained phases/lifetime. enter and pump use the same validation. Failure returns an error and preserves pending tasks.

```cpp
LaneOptions options;
options.phase = "Update";
options.validate_entry = [&host]() -> Result<void> {
    if (!host.is_update_active()) {
        return Error{ErrorCode::InvalidArgument, Stage::Enter, "host update is unavailable"};
    }
    return {};
};
auto lane = require(runtime.create_lane("host-update", std::move(options)));
// Invoke runtime.enter(lane, "Update") or runtime.pump(lane, {}, "Update")
// from the actual verified host callback.
```

The host preserves entry conditions throughout context lifetime. Captures outlive Lane/binding/context handles retaining the callback. Thread IDs and phase names only check host declarations. When a thread exits or becomes unsuitable, close_lane rejects new entry/calls/submissions, cancels queued work and releases reserved capacity; already entered backend operations finish. Close is idempotent across lane copies and does not wait for active work.

lane.snapshot() reports close state, active operations, entries and queued work. After close, drained() becoming true stays true. It does not prove host callback return or capture destruction; manage native-module lifetime separately.

### Connect to running Mono

```cpp
#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>

auto symbols = require(retain_loaded_mono_module(L"mono-2.0-bdwgc.dll"));
auto runtime = require(Runtime::connect(make_mono_backend({symbols})));
auto scope = require(runtime.create_scope());
auto lane = require(runtime.create_lane("host-main"));
auto read = require(runtime.bind<std::int32_t()>(
    scope, lane, {{"YourAssembly", "YourNamespace", "Counter"}, "Read"}));
```

The default lookup queries AppDomain.GetAssemblies in the target Domain and rejects ambiguous image names. MonoOptions::image_resolver can supply authoritative domain-specific lookup. The host chooses module, loaded assembly/image, namespace, type and method. MonoOptions::domain defaults to the root Domain; custom SymbolSource implementations are supported.

In game integration, the game owns Mono initialization, assembly loading and final cleanup; extension consumers use that environment and release bridge resources before runtime teardown. Standalone tools that initialize Mono own those runtime responsibilities themselves. Target Domain/images stay alive until stop completion; Mono stays alive until backend destruction. The native module containing library code covers actual host-entry return and handle release. An already attached thread's original Domain remains alive throughout invocation. Missing required exports are named during connection. API prototypes were checked against upstream mono-6.12.0.206 headers; Unity and other forks require real-runtime acceptance.

## Tasks and stopping

- submit may run on other threads, owns argument values and returns an operation ID.
- Hosts pump lanes on their designated thread. The item budget includes expired items.
- Synchronous/queued calls check Runtime, Scope, Lane and thread ownership.
- Deadlines are checked before start; a running managed invocation retains its actual completion result.
- Cancelling Pending produces a terminal result; cancelling Running returns AlreadyRunning.
- Closing/destructing a Scope cancels its subtree's pending work; entered backend calls finish.
- stop closes entry and cancels pending work. After operations and entries exit, Releasing waits for backend release. Only success becomes Stopped; CleanupFailed is incomplete and another stop can retry.
- Stop tickets can outlive Runtime. Moving/destructing wrappers requires external synchronization.
- Runtime queues retain tasks; Task handles query/cancel, and Scopes control group cleanup.
- Each Runtime has independent identity; reconnect by creating a new Runtime.

## Features and business services

Link MonoBridge::Application and include monobridge/application.hpp. samples/layered_counter.cpp, counter_service.hpp and counter_adapter.hpp demonstrate separated contracts/adapters. Features receive business services through constructors. Adapters centralize managed-member declarations and shared-state coordination. Two sample features contribute 10 and 20; closing the first leaves 20 and closing both restores the original value. Reads use a valid execution context; cross-thread display can copy owned values.

FeatureHost retains desired user state and evaluates capability dependencies. After rebinding/validation, CapabilityRegistry::publish creates a revision affecting dependent features. Missing capabilities become Blocked; failures become Failed; a repeated enable request explicitly retries.

Each activation owns an operation Scope. invoke_in/submit_in assign shared Method work to the current feature; closing the operation Scope cancels its queued tasks. Closing the binding Scope also cancels dependent tasks.

FeatureSpec::tasks bounds ordinary pending work across a feature subtree. LaneOptions controls ordinary/reserved capacity, checked at registration. Control work has separate bounded capacity. Scheduling rotates operation Scopes, retaining FIFO within Scope/priority; after four consecutive control tasks, ordinary work may run. PumpOptions time budgets are checked between calls; managed calls run until return. LaneOptions::phase must match enter/pump's phase and the actual host callback.

## Resource compensation and application shutdown

Before mutating external state, register recovery with ResourceScope::defer. Actions capture owned services/state, execute LIFO per owner and support retry after partial failure. Failed actions remain pending while other owners advance. ResourceScope destruction requests closure; ResourceLedger retains actions until success.

FeatureHost::add/tick run on its creating thread; tick uses the registered lane context. request_enabled, request_shutdown and snapshot support other callers. Feature/resource callbacks execute outside locks.

1. Call FeatureHost::request_shutdown.
2. Continue tick at a valid entry until shutdown_completed; close/drain other owners.
3. Wait for ResourceLedger::pending_owners to reach zero.
4. Close the session Scope, release execution contexts, call Runtime::stop and observe completion.
5. Release host Domain/module/framework code after host entries return.

Hosts retain Runtime, CapabilityRegistry and ResourceLedger. Orphaned feature cleanup stays in ResourceLedger after FeatureHost destruction and needs continued drain. A stopped Runtime rejects cleanup invocations, making ordering part of the integration contract.

## Diagnose failures

Retain Result/Task and inspect error code, stage, operation_id, target and lane. Correlate IDs with runtime.snapshot() events.

| Symptom | Check |
|---|---|
| Pending forever | Correct lane thread pumps; per-entry budget permits progress |
| WrongThread | Current thread matches the registered lane |
| ReentrantEntry | A previous context still owns this lane |
| ScopeClosed | Scope or parent lifetime ended |
| SignatureMismatch | Result/arguments/static flag/byref/generics/calling convention |
| BackendUnavailable | Exports, root Domain, attachment or Domain switching |
| ManagedException | Owned exception text and operation ID |
| Incomplete stop | active_operations and active_entries reached zero |

The diagnostic ring defaults to 256 events and increments lost_events on overflow. Consumers can periodically snapshot into their own logging; sensitive-parameter logging is their choice. Managed exceptions become failures. Native access violations remain process-level faults. Failure to restore an original Domain breaks the lifetime contract and currently terminates through fail-fast.
