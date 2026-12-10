# MonoBridge architecture and implementation contracts

[中文](architecture.md) | **English**

Version 0.1.0, documentation updated December 9, 2026.

MonoBridge supplies reusable bridge capabilities for C++ extensions and companion features on Mono-based games. It primarily connects to an existing game runtime and can also connect to consumer-initialized Mono. Runtime ownership and executor selection are independent. Consumers implement concrete game features, version mappings and deployment.

This records the supporting modules, state transitions, extension points and acceptance boundaries; future work is listed separately.

## 1. Dependency direction

```mermaid
flowchart TD
    Host[Host entry] --> App[Application feature and resource orchestration]
    App --> Feature[Feature]
    Feature --> Service[Consumer service contract]
    Adapter[Consumer adapter] -. implements .-> Service
    Adapter --> Runtime[MonoBridge Runtime]
    App --> Runtime
    Host --> Mono[Mono Backend]
    Runtime --> Contract[Backend contract]
    Mono -. implements .-> Contract
    Mono --> Symbols[SymbolSource]
    Win32[Loaded Windows module] -. implements .-> Symbols
```

Application depends on Runtime and supplies FeatureHost, CapabilityRegistry and ResourceLedger. Features receive services through constructors; consumer adapters centralize managed-member declarations and shared-state coordination. Core lifecycle, scheduling and diagnostics use standard C++. Mono adaptation implements Backend; Windows module retention implements the symbol source.

Host, Feature, Service and Adapter denote consumer roles, not built-in business implementations. Runtime/Mono do not select consumer applications or other infrastructure libraries. Combined integration and business adapters belong to consumers. Application is optional. Public headers support independent clients using C++17 or newer. CMake targets declare a minimum language requirement without pinning the consumer's standard version. Windows headers remain in platform implementation files.

## 2. Design mechanisms

| Mechanism | Implementation | Purpose |
|---|---|---|
| Ports/adapters | Backend / MonoBackend | Test scheduling independently; replace runtime adaptation |
| Dependency injection | Runtime::connect / MonoOptions | Explicit construction-time dependencies and ownership |
| RAII | Scope / ExecutionContext / Root / LoadedModule | Cleanup on returns and C++ exceptions |
| Commands | Owning TaskState | Submission, observation, cancellation and closure |
| State machines | RuntimePhase / TaskStatus / FeaturePhase | Coordinate entry, activation, draining and terminal states |
| Typed facade | Method / Runtime templates | Express expected signatures |
| Composite lifetime | Parent/child Scope | Associate subtree cancellation and activity counts |
| Registry | CapabilityRegistry | Publish capability state/revisions and reconcile dependencies |
| Compensation | ResourceLedger / ResourceScope | Retain recovery actions per owner, LIFO and retryable |

Extensions include Backend, SymbolSource, domain-image lookup, Feature and consumer service contracts. Hosts drive enter/pump and may encapsulate thread/event-loop wiring in their adapters.

## 3. Ownership

| Object | Lifetime |
|---|---|
| RuntimeState | Shared by Runtime, active contexts/operations and stop tickets |
| Backend | Exclusively owned by RuntimeState |
| ScopeState | Shared by Scope, bindings and descendant parent chains |
| LaneState | Shared by RuntimeState, Lane and bindings |
| BindingState | Shared by Method/tasks; weak RuntimeState reference |
| TaskState | Shared by queue/Task; weak RuntimeState reference |
| Mono method token | Metadata and backend identity retained by binding |
| Mono argument/result roots | GCHandles retained for a single backend call |
| Module reference | SymbolSource retains the module; backend retains SymbolSource |

Runtime destruction initiates stop. Cancellation removes the queue's task reference. Retained binding Scope/Lane state lets old handles return clear errors after closure. Descendants check parent close flags; subtree snapshots include backend operations already entered.

## 4. Runtime state machine

```mermaid
stateDiagram-v2
    [*] --> Running: connect succeeds
    Running --> Stopping: stop or destruction
    Stopping --> Releasing: operations and entries drained
    Releasing --> Stopped: disconnect succeeds
    Releasing --> CleanupFailed: release or dispatch fails
    CleanupFailed --> Stopping: explicit stop retry
    Stopped --> [*]
```

A failed connect calls disconnect once to roll back partial resources and returns an owned error; backends support that path. stop is idempotent: first close admission, mark the root Scope closed and cancel queued tasks; later calls observe the same stop state.

State transitions under lock ensure one disconnect executor at a time; actual disconnect runs outside the lock. CleanupFailed supports another stop attempt; only success publishes Stopped. Backend destruction may happen later when the final RuntimeState owner releases it. Live execution contexts keep Stopping incomplete even without active backend calls. Keep external Domains/modules valid through stop and handle release, and wait for host native calls to return before unloading library code.

## 5. Task state machine

```mermaid
stateDiagram-v2
    [*] --> Pending: submit accepted
    Pending --> Running: pump claims work
    Pending --> Cancelled: cancellation or close
    Pending --> DeadlineExceeded: expired before claim
    Running --> Succeeded: backend success and matching result
    Running --> Failed: backend error or C++ exception
```

Runtime locking orders claim/cancel/close. Accepted tasks have per-Runtime operation IDs; terminal states retain Result<Value>, with owning arguments/results. Pending cancellation removes the item and publishes cancellation; Running returns AlreadyRunning, terminal cancellation returns AlreadyFinished. Scope/Runtime closure produces Cancelled while preserving ScopeClosed/NotRunning details.

Ordinary capacity bounds pending tasks across lanes; control capacity is separate. Lane limits/reservations protect admission, and operation Scope quotas include descendants. Scheduling rotates operation Scopes with FIFO per Scope/priority. Claim/cancel immediately frees capacity. pump budgets count examined items, including expired work. Preconstructed error context lets asynchronous failures reach a terminal state even if later error-text allocation fails; caller-facing allocation still follows normal C++ allocation-failure semantics.

## 6. Execution constraints

Lanes hold host names and thread identities; hosts retain thread validity and recreate lanes rather than trusting reused thread IDs. enter checks Runtime, Lane, thread and entry ownership. invoke verifies context/binding Runtime and Lane, Scope, thread and lifecycle.

bind is metadata work and may originate on other threads. MonoBackend routes Mono operations through its Executor, synchronously waiting when off-thread; method entry still validates the bound Lane. These are different scheduling responsibilities.

Public Runtime operations support concurrent use while its wrapper stays alive and unmoved. Scope close/query and Task query/cancel support concurrency. Wrapper movement/destruction for Runtime, Scope, Method, Lane and ExecutionContext requires external synchronization.

## 7. Lock rules

- RuntimeState protects phases, Scope flags/counts, lane entry, queues, activity and diagnostics.
- TaskState protects a task's state/result. When both locks are needed, Runtime precedes Task.
- Task::poll/status only acquire Task locking.
- Backend connect/bind/invoke/disconnect and injected clocks run outside Runtime locking.
- Activity leases retain RuntimeState and decrement counts even on exceptions.

Backends support bind/invoke originating on multiple lanes. Operations start after successful connection; disconnect waits for every backend operation and execution context to exit.

## 8. Mono types and invocation

Binding examines declared methods for name, static flag, count, argument/result types, byref and calling convention. GenericParam metadata excludes open generic methods; multiple full matches return AmbiguousBinding.

| C++ | Mono |
|---|---|
| void | System.Void |
| bool | System.Boolean |
| std::int32_t | System.Int32 |
| std::int64_t | System.Int64 |
| float | System.Single |
| double | System.Double |
| std::string | System.String |

Strict UTF-8 converts explicitly to UTF-16, preserving embedded NULs. Managed input strings are pinned before further allocations and rooted during invocation. Results are pinned, type-checked and copied. Value-type mono_runtime_invoke arguments point to local storage; references use object addresses. Managed bool copies one byte; C API mono_bool uses 32 bits.

Managed exceptions take priority over result decoding. If exception formatting raises another managed exception, report its type and the formatting failure.

## 9. Mono threads and external lifetime

MonoOptions accepts a host serial Executor. The default Mono factory uses the separate serial implementation when none is injected. Runtime/Mono.Host do not carry the default worker dependency. Bind/call/object-release/disconnect coordinate on that executor; keep it pumping until release completes.

On the executor thread, mono_domain_get checks attachment. Library-attached threads detach after the operation; host-attached threads retain host ownership, temporarily switching to the target Domain and restoring their original Domain. Assembly lookup uses target-Domain AppDomain.GetAssemblies or authoritative image_resolver, rejecting ambiguous default image names.

Hosts retain target/original Domains, images and method metadata. Coordinated stop-before-release is supported; dynamic unloading/invalidation notification is future work. Failure to restore the original Domain is fail-fast; native access violations remain process-level failures requiring actual-host diagnostics.

## 10. Diagnostics

Error owns message, operation ID, stage, target and Lane. Cancellation/deadline failures use preallocated submission context. DiagnosticEvent adds event sequence and Scope. Correlate operation IDs with instance_id across runtimes; sequences order events and lost counts indicate overwrites or recording allocation failures.

Recording is bounded/best-effort. Host-requested snapshots copy owned data for application-selected file, display or telemetry output.

## 11. Validation

Runtime contracts cover connection rollback, synchronous/queued values, wrong Runtime/thread, parent closure, reentry, capacity, deadlines, backend exceptions/types, live entries, running cancellation, concurrent bind/close/stop, diagnostics, handle lifetime, move behavior, safe moved-from task queries and cross-thread activity/submission shutdown.

Controlled Mono tests cover exports/root Domain, signatures/generics, supported scalars, UTF-8/UTF-16, roots, managed/formatting exceptions, original-Domain restoration, void returns and Windows module references. Debug/Release validation runs on Windows x64 / MSVC 19.44. The owned real Mono lifecycle fixture passed 19 checks per configuration, along with independent installed-SDK builds; [validation](validation.en.md) records these separately from controlled symbols. Other forks, multi-Domain behavior and sustained GC pressure need broader integration coverage.

## 12. Features and resources

Each feature activation owns an operation Scope. BindingState retains binding Scope; tasks retain operation Scope. Either closure cancels dependent pending tasks, and activity counts cover the union of ancestor chains.

FeatureHost uses Disabled, Blocked, Starting, Running, Stopping and Failed. A separately locked request table retains user intent. tick reconciles actual capability revisions, records per-feature start/update exceptions, and permits explicit retry or dependency-driven rebuilding after cleanup.

ResourceLedger retains compensation beyond feature lifetime. After ResourceScope closes, its operation Scope must drain before LIFO actions run. Owners rotate; failures remain for a later drain on a valid lane context. Coordinate resource drain, Runtime stop and host unloading in the order described in the integration guide. Object support varies by backend; dynamic Domain unload/hook draining remain extensions.

## 13. Extension order

1. Expand the existing real Mono acceptance fixture and add it to recurring verification, covering sustained GC pressure, same-name images across Domains and additional runtime forks.
2. Extend real-runtime coverage for existing instance/field/strong/weak APIs, validating identity, roots, release thread and draining per backend.
3. Add arrays, value types, generics and reference parameters with separate type/layout acceptance.
4. Treat hooks as optional, with installation, original-call publication, activation, drain and retryable restoration state.
5. Build business adapters atop accepted capabilities and verify each effect/diagnostic.

Implement Backend extensions against contract tests before runtime acceptance. Interface evolution updates public headers, errors, independent clients and shutdown paths together.
