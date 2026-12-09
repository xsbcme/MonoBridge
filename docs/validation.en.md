# Validation scope and reproduction

[中文](validation.md) | **English**

## December 9, 2026 latest validation status and source baselines

Real Mono separate-process tests have passed on later local development sources. A blanket statement that the project has never been tested on real Mono is outdated. This documentation commit retains the published implementation; the two result sets below apply to different sources and cannot replace each other.

| Scope | Published implementation baseline | Later local runtime development |
|---|---|---|
| Windows x64 / VS2022 Debug and Release CTest | 7/7 each | 9/9 each |
| Owned-object real Mono lifecycle | Not executed on this baseline | 19 checks each, zero failures; included in the nine CTest entries |
| Independent installed static-SDK consumers | 2/2 each | 2/2 each |
| .NET Framework managed entry | 23 groups, 424 checks, zero failures | 23 groups, 424 checks, zero failures |

The published implementation baseline is `c3212b49b5821057ad2493210c6e95e723bb41da`; this documentation commit does not change its runtime code. Later local native validation enables `/WX` and disables optional Hook targets and compatibility adapters. Its static SDK contains five libraries per configuration, Debug `/MDd` and Release `/MD`; all 37 manifest entries covering headers, libraries and CMake configuration passed verification. Local package identity: `a5e10d395d5025af382ce436ecbfe78434e0dafe765e818b29f9c81a4e817ffe`. This package corresponds to local development sources, not a binary release of the published commit above.

The real fixture uses an existing local Unity Mono runtime and matching framework assemblies in an owned separate process with owned assemblies. It checks object returns, reference lifetime, invalidation, release and shutdown without launching or attaching to a game. Mono is not redistributed. Application-specific adaptation and combined acceptance records belong to consumers.

Local implementation additions, fixtures and runtime-only packaging switches are not published in this documentation commit, so the nine-entry configuration cannot be reproduced from this public checkout. Commands below apply to the published baseline; future implementation publication needs matching sources, migration notes and reproducible evidence. Test counts from different configurations are not directly comparable.

Game-host entry points, other Mono forks, sustained GC pressure, multi-Domain behavior and dynamic Domain unloading need separate acceptance. Passing local tests does not accept those scenarios or create a GitHub Release. Historical entries below retain their original scope.

Recorded December 8, 2026, from the independent MonoBridge source directory rather than old workspace caches. Environment: Windows 10 x64, MSVC 19.44.35225, Windows SDK 10.0.26100 and Visual Studio 2022.

## Results from this pass

| Scope | Measured result |
|---|---|
| Complete native Debug / Release builds | Both passed with development-preset /W4 and /WX |
| Debug / Release CTest | 7/7 each |
| Managed entry | `managed_bridge=424 failures=0`, 23 test groups |
| In-memory backend example | `operation=2 result=7 executed=1`; `shutdown=completed events=7` |
| Layered example | `combined=30 remaining=20 restored=0` |
| Static development package | Debug/Release built and installed; 8 bilingual documents and 14 local links checked |
| Independent installed consumers | 2/2 in both configurations; Mono.Host-only entry and default serial executor |
| Repository documents/artwork | 20 documents/assets and 74 local links; bilingual entries and SVG checks passed; artwork rendered locally |

The seven CTest entries cover the layered example, Application, Runtime, object lifetime, host-only linkage, Mono adaptation and bridge protocol. Entries may contain many assertions; their count is distinct from managed assertions.

Managed tests passed through both the explicit MSBuild target and the direct script. The MSBuild target reported one CS1668 LIB search-path environment warning; direct invocation did not. Earlier BindingEntry CS0649 warnings were not reproduced here; this does not claim warning-free operation in every environment.

## Reproduce

Run from the repository root:

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

The managed script uses the Windows .NET Framework 4 C# compiler, found in standard Framework64/Framework directories. This is not an actual Mono runtime. The explicit monobridge_managed_tests target is also available; it stays outside CTest so native tests can run without that compiler.

The documentation script checks local Markdown/HTML links, bilingual entries and SVG assets. Build products, JUnit, CTest logs and local artwork previews stay in ignored build directories or external verification folders rather than the repository.

Generate static SDKs in new directories and check bilingual entries, share/monobridge/docs, imported targets and package identity. Passing source tests does not validate arbitrary installed packages. Integrity checks detect accidental modification or mixed contents.

## Not yet accepted

- Real Mono calls on the published implementation baseline, plus other Unity/Mono forks, sustained GC pressure and multi-Domain behavior. Separate-process tests on later local sources passed; see the latest entry above.
- Actual consumer entry, business-object invalidation, long-running operation and unloading.
- Linux/macOS, arbitrary compiler combinations and dynamic Domain unloading.
- Type/resource contracts of arbitrary third-party Backends.

Simulated symbol sources exercise actual adapter implementation paths without running real Mono. Source publication does not establish a stable release, cross-platform guarantee or unexecuted CI status.

## December 9, 2026 documentation publication checks

In a separate checkout, `python -B scripts/verify_docs.py` passed for 22 documents/assets and 84 local links, including language switches and SVG structure checks. An external read-only documentation audit also checked language switches and relative links in 20 Markdown files. Original third-party material was unchanged.

This publication changes documentation only. It did not rerun the native or managed tests above, and does not publish uncommitted lifecycle or Hook extensions. Historical results retain their original execution date and source baseline; later local results do not replace them.

## December 9, 2026 MIT publication preparation checks

A separate checkout revalidated the committed library implementation baseline with the MIT license, public-source documentation and SDK license installation rules. Uncommitted development-workspace features were excluded.

| Scope | This pass |
|---|---|
| Windows x64 / VS2022 Debug and Release | Builds passed; CTest 7/7 in each configuration |
| .NET Framework managed entry points | 23 groups passed; `managed_bridge=424 failures=0` |
| Fresh static SDK | Debug/Release installed; root LICENSE and share/monobridge/LICENSE match repository bytes |
| Packaged documentation | 8 documents and 16 local links passed |
| Clean installed consumers | C++20; Debug/Release 2/2 each, covering a host-only Mono.Host entry point and the default serial worker |
| Repository documentation | 22 documents/assets and 96 local links; language switches and SVG checks passed |

This pass does not cover real Mono, GC pressure or actual host integration. Publishing development sources does not replace those checks. Logs and local artifacts are excluded from the source repository.
