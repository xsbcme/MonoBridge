# Lifecycle contracts and regression validation

[中文](lifecycle-regressions.md) | **English**

This guide describes source lifecycle contracts, regression cases and acceptance boundaries. Applicability follows the listed interfaces and test files.

## Implemented changes

| Area | Behavior |
|---|---|
| HookSession | Runtime/Lane ownership checks before provider calls; RAII restores operation ownership; stopping during creation retains cleanup |
| ShutdownTicket | Retry after wrapper destruction; concurrent retries have one cleanup executor |
| Invocation | Direct, context, queued and shutdown generation checks; one bounded rebind on discovered changes |
| Runtime callback adapter | Activity leases keep shutdown pending until admitted accesses exit and reject new access after stop |
| Mono backend | Retained adapters reject backend destruction; tokens revalidate on the executor thread; reference returns bypass unboxing |
| Native provider | Ownership recorded before resource operations; failed, partial and interrupted cleanup retain remaining resources; busy close reports pending |
| Write policy | Ordinary writes skip readback; explicit verification handles NaN and host object identity; post-write errors identify committed writes |
| Diagnostics | Sink exceptions do not change operation results |

Native changes concern ownership and cleanup bookkeeping. Patch encoding, entry resolution, instruction relocation and thread freezing were not redesigned.

## Public contracts

Prefer `Runtime::hook_safe_backend()` or `make_hook_safe_access(Runtime&, FieldSpec)` for Runtime activity leases. A backend-created adapter does not automatically acquire those leases. Bind fields in advance. Supported instance scalars are int32, int64, float and double. The host keeps the object alive and its address valid throughout access. This path has locks and error construction; it is not allocation-free, lock-free or real-time.

Ordinary Mono calls run through the host executor or default serial worker. Callback scalar access runs synchronously on the current thread with its own attachment boundary; it is not a general bypass for managed calls.

`MonoOptions::metadata_epoch` provides invalidation notifications. The host serializes publication with binding resolution, suspends new access during mutation, increments the epoch beforehand and retains old metadata until admitted operations drain. The epoch is not a metadata lock, complete hot reload or Domain unload protocol. Without it, `stable_bindings=true` requires immutable images. Rebind expired tokens; repeated churn returns `BindingExpired`.

```cpp
runtime.write_field(context, field, value);                // no additional read
runtime.write_field(context, field, value, WritePolicy{}); // verify after write
```

Instance overloads take the object after the field. `check_expected_old` is a pre-write comparison, not atomic compare-and-swap. Supply `equivalent` for object identity. Distinct handle wrappers do not imply distinct objects; unavailable comparison returns `CapabilityUnavailable`. A `write committed; ...` error reports verification failure after the write, not rollback.

Retain shutdown tickets until cleanup completes. `ticket.retry()` retries `CleanupFailed` without restarting Runtime or waiting for active operations. It may wait synchronously for executor cleanup; the host must keep pumping. A ticket retains cleanup after wrapper destruction. Do not discard all cleanup owners and unload code on failure.

`NativeHookProvider` is noncopyable. `NativeMethodHook` remains move-constructible but is no longer move-assignable, preventing a live, fallible owner from being overwritten. This is a source compatibility change.

## Tests

| Source | Coverage |
|---|---|
| `tests/lifecycle_regression_tests.cpp` | 23 cases: stale direct/context/queued/shutdown calls, bounded rebinding, wrapper destruction, concurrent retry ownership, reentrant/parallel callback drain, foreign/tampered fields, four scalars, exception leases, write counts, floating-point edges, object identity, expected-old values, committed-write errors and diagnostics |
| `tests/provider_lifecycle_tests.cpp` | 11 cases: unknown sessions, repeated/partial failure, busy close, install/remove exceptions, empty records, reentrancy, diagnostics, parallel close and batch interruption; fake resource counters verify retained ownership |
| `tests/hook_tests.cpp` | 12 session contract cases including foreign Runtime/Lane, stop during creation, exception recovery and wrapper destruction |
| `tests/mono_backend_tests.cpp` | Strict reference-unbox rejection, adapter lifetime, foreign tokens, cache-hit invalidation, static rejection; executor advances epoch after Runtime preflight for six method/field paths, checking no Mono side effects; callback tokens cannot be restamped/retyped |
| `tests/mono_lifecycle_smoke.cpp` | A separate process hosts real Mono and an owned C# assembly: objects, verified fields, callback access, invalidation/rebinding, pending shutdown and post-stop rejection |
| `tests/consumers/no_hooks` | Installed-package-only `find_package` consumers verify Mono.Host linkage and Full without Hooks |

Concurrency tests use condition variables rather than timing sleeps. Provider tests replace low-level resources and do not link executable-memory modification code. CTest entries, named cases and fixture checks are different counts.

## Reproduce

Requires Windows x64, Visual Studio 2022 C++ tools, CMake 3.24+, and the .NET Framework 4 compiler for managed tests.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/validate_lifecycle.ps1
```

The script builds/tests Debug and Release with default options and Hooks disabled, installs the latter, tests independent consumers and runs managed bridge tests. A failed command stops the script.

Real Mono is optional and not redistributed:

```powershell
.\scripts\validate_lifecycle.ps1 `
  -MonoRuntimeDll 'C:/LocalMono/bin/mono-2.0-bdwgc.dll' `
  -MonoConfigDirectory 'C:/LocalMono/etc' `
  -MonoAssemblyPath 'C:/LocalMono/lib/mono/4.5'
```

Replace paths with matching runtime, configuration and framework directories. The separate process generates/loads `OwnedLifecycleFixture.dll`; it does not launch or attach to consumer applications. Expected output: `real_mono_lifecycle_checks=19 failures=0`. See [validation](validation.en.md); logs remain in the ignored build directory.

## Remaining boundaries

- Field-access leases do not prove arbitrary native replacement/trampoline execution has drained.
- NativeMethodHook retirement now gates reclamation on outstanding thread-resume responsibility and tests reclamation after recovery; this does not prove every host thread has left arbitrary replacement or trampoline code. Runtime/Session/ticket ownership retains cleanup; direct provider users must resolve incomplete cleanup before destruction.
- Arbitrary same-target third-party installation, removal and unloading orders are not certified.
- Managed core is isolated from RuntimeDetour; the original provider lives in an optional adapter assembly. A complete independent engine remains unimplemented. See [managed Hook boundaries](managed-hook-boundaries.en.md) for explicit configuration and migration.
- Raw diagnostic sink registration requires producer shutdown and in-flight write drain before unregistration/destruction; assigning null is not a destruction barrier.
- Actual consumer hosts, prolonged GC pressure, multiple Domains, dynamic unloading and other systems remain unaccepted.
