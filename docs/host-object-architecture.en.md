# MonoBridge host execution and object lifetime contracts

[中文](host-object-architecture.md) | **English**

This describes library integration boundaries. Public declarations in include/monobridge are authoritative. Validate each backend's supported members and runtime versions separately. Business models and UI wiring are outside these contracts.

## Modules and ownership

| Module | Responsibility | Supplied by the consumer |
|---|---|---|
| Runtime | Scope, Lane, entry, tasks, stop tickets and diagnostics | Valid entry points and their lifetime |
| Mono.Host | Mono symbols, types/members, objects and release | Running Mono, Domain, symbols and serial Executor |
| Executor.Serial | Optional single-thread FIFO executor | Release dependents before shutdown |
| Mono | Default factory creating a worker when none is injected | Mono environment |
| Application | Optional generic capability, feature and resource orchestration | Features, business services and driving entry |

Consumers choose these targets. The library does not identify external business types, configuration, presentation or other libraries' sessions. Consumers own adapters, combined shutdown ordering and application acceptance records.

## Lane and Executor

Lane constrains Runtime entry: thread, phase, reentry, Scope and instance identity. It defaults to the creating thread. LaneOptions::validate_entry checks host-maintained conditions, which remain valid throughout ExecutionContext lifetime. After closing an old lane, snapshot.drained() describes its drain status, not whether host callbacks have returned or captured resources have been destroyed.

Executor determines the actual Mono API thread and differs from Lane's business task queue. MonoOptions::executor accepts a host serial implementation. Link MonoBridge::Mono.Host and call make_mono_backend_with_executor for fully host-driven execution. Without an injected executor, the default MonoBridge::Mono factory creates a worker through the independent MonoBridge::Executor.Serial target.

Mono operations issued off-executor are posted synchronously and awaited. Keep the host queue pumping and avoid waiting on a calling thread that is itself awaiting the executor. Follow executor.hpp for post, is_current_thread, thread_id, pump, drain, shutdown and report_failure. Keep execution available through dependent-object and release completion. Report cleanup failure and allow explicit retry; unfinished release is not successful shutdown.

## Objects and members

Runtime declares bind_instance, bind_field, read_field, write_field, retain_object, make_weak and promote_weak. Selected backends implement their actual support; declarations alone do not establish acceptance for every runtime or value type.

- ObjectRef/WeakRef retain backend tokens rather than exposing long-lived raw managed addresses to business code.
- Managed reachability and business validity are separate; consumer adapters decide the latter.
- Members/objects cannot be used with the wrong Runtime, invalid Domain or incompatible type. Hosts retain Mono, Domains and images.
- Promotion may fail after collection. Actual GC, concurrent collection and Mono versions require separate acceptance.
- Consumers choose owned values or explicit synchronization for cross-thread transfer. Object references do not authorize business-member calls from arbitrary threads.

Internal per-call roots release within Mono execution. Long-lived token release and backend disconnect coordinate through the executor. Runtime stop cleans tracked handles; subsequent old-token destruction must not free the same GCHandle twice. The backend's actual contracts and tests define release-thread, retry and terminal behavior.

## Stop and unloading

Runtime follows Running → Stopping → Releasing → Stopped. Stopping rejects work, cancels queued tasks and waits for active calls/entries. Releasing waits for backend cleanup; failure becomes CleanupFailed, leaving the ticket incomplete so another stop can retry.

Consumers first stop producers and drain registered compensation work, then close Scopes, release execution contexts and call stop. Keep the Executor drivable and Mono/Domains/images valid through stop and dependent-object release. Finally wait for native host entry calls to return before unloading modules containing library code. Stop tickets do not prove the host's callbacks or other libraries have stopped.

## Delivery and acceptance

Import static SDK targets as needed. Integrity manifests check headers, libraries and CMake configuration. Identity detects mixed packages or accidental modifications; it does not establish compiler/runtime/Mono compatibility or business correctness. Replace the complete SDK and rerun consumer integration tests.

Library checks cover wrong thread/phase, reentry, calls during close, object identity, GC, release failure/retry, backend exceptions and independent linkage. Consumers validate actual entries, business-object invalidation and combined shutdown. Generic library documents contain no particular consumer's results or resource snapshots.
