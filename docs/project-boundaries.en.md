# Responsibilities and integration boundaries

[中文](project-boundaries.md) | **English**

MonoBridge is an independent C++ framework for extending Mono-based games. It provides Backend, typed calls, binding/object lifetimes, Runtime/Lane, Executor interfaces, task admission, shutdown and diagnostics. Optional Application supplies generic feature/resource orchestration.

## Runtime and application ownership

The main use connects to an existing host Mono runtime. The host owns it and supplies the target Domain, assembly information and execution environment; consumers define business semantics, call phases and shutdown order. Standalone tools may initialize Mono before connecting; initialization and final cleanup remain with the runtime owner. Runtime origin and executor selection are independent decisions.

The library contains no game-specific rules, assembly mappings, interface or deployment flow. Consumers use public interfaces, while library builds, tests and releases require no application project. The library maintains generic samples, contracts and fixtures; consumers maintain business mappings and actual-environment acceptance.

## Versions and capabilities

Headers, static libraries, companion assemblies and guides should come from the same release commit. Version 0.1.0 is a development release; see [validation](validation.en.md). A complete independent Hook engine is outside current capabilities. Contract tests do not establish actual interception or cross-engine coexistence.

Project-owned code uses [MIT](../LICENSE); Mono is not distributed. See [publishing](publishing.en.md) for package identity and release rules.
