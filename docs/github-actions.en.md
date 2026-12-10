# GitHub builds and Releases

[中文](github-actions.md) | **English**

The [Windows SDK workflow](../.github/workflows/windows-sdk.yml) runs on GitHub-hosted Windows 2022 runners. No self-hosted build server or personal access token is required. GitHub Actions must be allowed for the repository; the release job receives repository contents write permission through the workflow's `GITHUB_TOKEN`.

## Triggers and artifacts

| Event | Result |
|---|---|
| Push to `main`, or a Pull Request | Check bilingual documentation, build, test and retain Actions artifacts |
| Manually run `Windows SDK` from Actions | Run the same build and retain artifacts |
| Push a `v*` tag matching the CMake version | Upload the validated SDK and publish a GitHub Release |

Ordinary commits and manual runs do not create Releases. Actions artifacts are retained for 14 days; use Release assets for distribution. Failed builds or consumer tests block publication, while test logs are retained where available.

The initial configuration delivers a **Windows x64 / MSVC 2022 static SDK** with Debug `/MDd` and Release `/MD` libraries, public headers, CMake configuration, managed bridge sources, integration documents and the MIT license. Consumers must match architecture, toolchain and runtime. C++17 is the minimum; newer language standards can be selected.

Release assets include:

- `MonoBridge-<version>-windows-x64-msvc2022-md.zip`: the complete installation directory.
- `release-info.json`: source commit, tag, version, platform, toolchain and configurations.
- `SHA256SUMS.txt`: SHA-256 digests for the ZIP and metadata.

The ZIP also contains `release-info.json`. Extract it and add the complete directory to `CMAKE_PREFIX_PATH`, following the [static SDK guide](../tools/binary-package/README.en.md). Keep all headers, libraries and package manifests together; do not mix files from different versions.

## Publishing a version

Merge and validate sources and documents first. The tag must match `project(MonoBridge VERSION ...)` in the root `CMakeLists.txt`. For project version `0.1.3`:

```powershell
git tag v0.1.3
git push origin v0.1.3
```

Prerelease tags such as `v0.1.3-rc.1` are also accepted. Version mismatches fail immediately. Versions starting with `0.` and tags with prerelease suffixes are marked as prereleases and are not set as Latest.

Uploads go to a draft, which is published only after all assets upload successfully. An existing published Release is never overwritten; existing asset names are not overwritten either. After an interrupted upload, inspect the draft and Actions logs, remove assets from that failed attempt, and rerun the failed job. Corrections to published assets require a new version and tag.

## Validation scope and local reproduction

**The local release pipeline passed:** Debug/Release no-Hooks SDK contract tests `8/8` each, managed bridge `424` checks with zero failures, packaged-document checks 14 assets / 40 links with zero failures, and independent extracted-ZIP consumers `2/2` each. The separate full-source configuration with official Mono 6.12.0.206 passed CTest `16/16` each in Debug/Release. See [validation](validation.en.md) for configurations and commands; check the commit's Actions run for results on GitHub-hosted runners.

The workflow runs native CTest in Debug/Release and managed tests under .NET Framework, then calls the existing SDK builder. It extracts the generated ZIP and builds separate [CI consumers](../tests/ci-consumer/CMakeLists.txt) against that installation, checking the host-only and default Mono factories in both configurations. Consumer headers and libraries are resolved only through the installed package. The host target's link interface is also checked for accidental default-worker dependencies.

The release pipeline checks controlled contracts, packaging and consumer linking without loading or distributing Mono. Official Mono tests and integration in an actual consumer host are recorded separately in [validation](validation.en.md); the workflow result applies to its own configuration, not to every Mono version.

Run the same pipeline locally with a fresh output directory outside the source tree:

```powershell
./scripts/ci/BuildRelease.ps1 -WorkDirectory C:/temp/monobridge-ci
# Add -Tag v0.1.3 to check tag syntax and version matching; the local script never uploads.
```

Workflow configuration and local results do not prove a successful cloud run. Check the Actions status for the relevant commit and its Release assets. Adding the workflow does not republish existing tags or create version tags automatically.
