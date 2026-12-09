# Project boundaries and publication status

[中文](project-boundaries.md) | **English**

Updated December 9, 2026. MonoBridge is an independent C++ bridge framework for game extensions and companion features on Mono. This page defines library responsibilities, documentation ownership and the current publication boundary.

## Library responsibilities

The library defines Backend, typed calls, binding/object lifetimes, Runtime/Lane, executor integration, task admission, shutdown and diagnostics. The Mono backend adapts a host-loaded runtime. Optional Application supplies generic feature/resource orchestration only.

The primary scenario connects to Mono already running in a game. The game owns the runtime; consumers supply target Domain/assembly information and define feature semantics, entry phases, executor progress and extension shutdown. Standalone tools and tests may initialize Mono before connecting the library; runtime initialization and final cleanup remain with its owner. Runtime ownership and executor selection are independent integration decisions.

The library supplies general game-extension capabilities, without built-in game rules, assembly mappings or concrete game features. Consumers implement UI, windows/devices, application feature catalogs, cross-library wiring and deployment. The library does not need to know individual consumer projects.

## Documentation and source boundaries

General guides use neutral host/type/member examples, without requiring another library's files, targets or packages. Declare actual runtime and optional dependencies; project independence does not imply the absence of technical dependencies.

Business mappings, actual application acceptance, combined publication and handoffs belong in consumers or outside the workspace repository. Decompiled materials, machine directories, temporary logs and old packages are neither library usage guides nor dependency provenance evidence.

## Local development acceptance and remote publication scope

On December 9, 2026, local runtime sources passed Debug/Release CTest 9/9 each (including 19 owned-object real Mono lifecycle checks each), 424 managed entry checks, and fresh static-SDK consumers 2/2 each. The SDK disables optional Hook targets and supports default and injected executors. See [latest validation](validation.en.md) for evidence and configuration. These are local development results; this documentation maintenance does not publish new implementation sources.

### Existing public commits

Published sources retain the committed library implementation baseline, with the MIT license and publication documentation. Local uncommitted lifecycle and Hook extensions are not included. Public headers, CMake targets, companion assemblies and interfaces follow the checked-out commit.

Hook extensions require independent implementation and acceptance. A complete independent Hook engine is outside the delivered 0.1.0 capabilities; contract fixtures do not establish actual interception acceptance.

Keep historical test dates/configurations. Newer local results do not automatically validate GitHub's current source. Future feature commits need matching sources, migration notes and reproducible evidence. One passing configuration does not establish arbitrary runtime forks, GC pressure, Domain unloading or consumer acceptance.

## Publication principles

Sources, companion code, documentation, dependency notices and package identity should match one commit; validate installations in fresh directories. Independent libraries maintain separate repositories and versions; consumers coordinate combinations.

Project-owned code uses the [MIT License](../LICENSE). Version 0.1.0 is a development version; source publication does not create a GitHub Release or distribute Mono itself. See [publishing](publishing.en.md) and [validation](validation.en.md).
