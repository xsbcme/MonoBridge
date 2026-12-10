# MonoBridge documentation

[中文](README.md) | **English**

MonoBridge supports C++ extensions and companion features for Mono-based games. Start with the game's existing Mono environment; a consumer-initialized runtime can also support standalone tools and tests.

For the 0.1.3 development snapshot, updated December 10, 2026. Actual public headers and current build results take precedence.

| Entry | Contents |
|---|---|
| [Responsibilities and integration boundaries](project-boundaries.en.md) | Library responsibilities, runtime ownership and capability limits |
| [Project home](../README.en.md) | Game-extension use cases, two runtime sources, quick start and architecture |
| [Integration](integration.en.md) | Builds, invocation, phases, tasks, features and shutdown ordering |
| [Architecture and implementation](architecture.en.md) | Ownership, state machines, locks, types and extensions |
| [Host execution and object lifetimes](host-object-architecture.en.md) | Lane/Executor, roots, release and unloading boundaries |
| [Static SDK](../tools/binary-package/README.en.md) | Configuration-specific libraries, integrity manifests and consumer requirements |
| [GitHub builds and Releases](github-actions.en.md) | Automated tests, static SDK assets, version tags and publication rules |
| [Validation](validation.en.md) | Measured results, reproduction and unverified scope |
| [Lifecycle regressions](lifecycle-regressions.en.md) | Generation checks, callback leases, cleanup retries, write policies and local validation script |
| [Managed Hook boundaries](managed-hook-boundaries.en.md) | Dependency isolation, explicit providers, offline contract tests and remaining engine work |
| [Contributing](../CONTRIBUTING.en.md) | Maintaining interfaces, documentation and tests |
| [Repository and distribution](publishing.en.md) | MIT license, source scope and SDK distribution |

Run the in-memory example first, then choose the default Mono factory or an injected executor for the actual host. Local real Mono separate-process lifecycle tests and independent installed-SDK checks passed; see [latest validation](validation.en.md). Other forks, sustained GC pressure and game-host unloading require separate acceptance. Library documents define generic integration; business adapters and combined acceptance records belong in the consumer project.
