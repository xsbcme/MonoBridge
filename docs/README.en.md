# MonoBridge documentation

[中文](README.md) | **English**

MonoBridge supports C++ extensions and companion features for Mono-based games. Start with the game's existing Mono environment; a consumer-initialized runtime can also support standalone tools and tests.

For the 0.1.0 development snapshot, updated December 9, 2026. Actual public headers and current build results take precedence.

| Entry | Contents |
|---|---|
| [Project boundaries and publication status](project-boundaries.en.md) | Library/consumer responsibilities, documentation ownership and source publication scope |
| [Project home](../README.en.md) | Game-extension use cases, two runtime sources, quick start and architecture |
| [Integration](integration.en.md) | Builds, invocation, phases, tasks, features and shutdown ordering |
| [Architecture and implementation](architecture.en.md) | Ownership, state machines, locks, types and extensions |
| [Host execution and object lifetimes](host-object-architecture.en.md) | Lane/Executor, roots, release and unloading boundaries |
| [Static SDK](../tools/binary-package/README.en.md) | Configuration-specific libraries, integrity manifests and consumer requirements |
| [GitHub builds and Releases](github-actions.en.md) | Automated tests, static SDK assets, version tags and publication rules |
| [Validation](validation.en.md) | Measured results, reproduction and unverified scope |
| [Contributing](../CONTRIBUTING.en.md) | Maintaining interfaces, documentation and tests |
| [Repository and distribution](publishing.en.md) | MIT license, source scope and SDK distribution |

Run the in-memory example first, then choose the default Mono factory or an injected executor for the actual host. Later local sources passed real Mono separate-process lifecycle tests and static-SDK consumer checks, recorded separately from the published implementation in [validation](validation.en.md). Game hosts, other forks, sustained GC pressure and unloading require separate acceptance. Library documents define generic integration; business adapters and combined acceptance records belong in the consumer project.
