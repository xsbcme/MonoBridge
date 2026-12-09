# Validation scope and reproduction

[中文](validation.md) | **English**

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

- Full calls, GC pressure and multi-Domain behavior on real Mono/Unity runtime forks.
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
