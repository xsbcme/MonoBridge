# Validation and reproduction

[中文](validation.md) | **English**

This page describes the released 0.1.0 implementation baseline on Windows x64 / Visual Studio 2022. Consult GitHub Actions for version-specific cloud runs. Counts depend on build options; CTest entries and managed assertions are separate measures.

Version 0.1.2 is a documentation and packaging maintenance release with the same runtime implementation as 0.1.0. The table retains that implementation baseline; consult the matching Actions run for new-version build and package checks.

## Verified scope

Published implementation and installed-package checks on December 9, 2026:

| Scope | Result |
|---|---|
| Debug / Release native builds and CTest | Successful, 7/7 each |
| .NET Framework managed entry | 23 groups, `managed_bridge=424 failures=0` |
| Independent installed-SDK consumers | 2/2 in Debug and Release |
| SDK license | Original MIT text at package root and `share/monobridge/LICENSE` |

Native tests cover Runtime, Application, object lifetimes, Mono adaptation, bridge protocol, host-target link closure and layered samples. SDK consumers verify the Mono.Host-only entry and default serial executor.

## Reproduce

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

The managed script locates the Windows .NET Framework 4 C# compiler. The `monobridge_managed_tests` target is an alternative. These managed-entry tests are not execution on Mono.

Generate the static SDK in a fresh directory. After extraction, build an independent consumer using only `find_package`, checking configurations, headers, libraries, companion materials and package identity. See the bundled README for SDK targets and configuration; the source packaging entry is tools/binary-package/Build.ps1. Digests detect mixed files and accidental modification, not runtime compatibility.

## Actual Mono and host acceptance

The reproducible 0.1.0 matrix above uses controlled symbol sources and .NET Framework managed entry tests. Actual Mono runtimes, game hosts, sustained GC pressure, multiple domains and Domain unloading are outside that version's verified scope. Validate the target runtime, assemblies, executor driving and shutdown order before application integration.

Additional development experiments enter the version matrix when their matching sources and reproducible fixtures are released. Mono is not distributed. Compatibility with arbitrary Unity/Mono branches, Linux/macOS or third-party Backends is not promised. A complete independent Hook engine is not part of current deliverables.
