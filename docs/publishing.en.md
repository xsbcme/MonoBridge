# Public source and distribution

[中文](publishing.md) | **English**

MonoBridge is an independent Mono bridge library, currently a `0.1.3` development version. The repository retains public APIs, implementations, managed companion code, tests, samples, packaging tools, required artwork and bilingual documents. Exclude builds, logs, machine settings, credentials, backups and consumer materials.

## License and dependencies

Project-owned code uses the [MIT License](../LICENSE), with copyright attributed to xsbcme and MonoBridge contributors. Keep the copyright and permission notices when distributing copies or substantial portions; LICENSE contains the authoritative terms.

Mono itself is not included. Actual runtimes and any third-party dependencies retain their respective licenses; this project's MIT license does not replace their original notices.

## Version and validation scope

`0.1.3` is a development version. Current validation targets Windows x64 / Visual Studio 2022; C++17 is the minimum language requirement. Controlled native tests, .NET Framework managed tests, real Mono separate-process lifecycle tests and independent fresh static-SDK consumer checks have run; results and source baselines are recorded in [validation](validation.en.md). Other Mono forks, sustained GC pressure, Domain unloading and game-host integration need separate acceptance. Distributions use results for their matching source configurations.

Source visibility, Git tags and GitHub Releases are maintained separately. The [GitHub workflow](github-actions.en.md) builds and tests ordinary commits, then publishes a static SDK for version-matched `v*` tags after validation. Public source or an ordinary commit alone does not create a Release. Versions starting with `0.` are prereleases and provide no stable-version or cross-platform compatibility guarantee. A complete independent Hook engine is outside the current delivered capabilities.

## Static SDKs

`tools/binary-package/Build.ps1` builds configuration-specific static SDKs, checks the include/lib manifest and produces package identity. CMake installs the license to `share/monobridge/LICENSE`; the packaging tool also retains `LICENSE` at the package root.

Match compiler, architecture and MSVC runtime. Integrity manifests detect mixed files or accidental changes; they do not provide signing, provenance trust or Mono compatibility evidence. Local packaging does not upload. The GitHub publication job uploads only after independent consumers pass against the extracted ZIP, with source identity and SHA-256 digests attached.

## Maintenance and publication

Sources, public headers, companion assemblies, installed targets, documentation, licenses and package identity should match one commit. Interface changes need matching migration notes and bilingual examples. Validate source and installed consumers in clean directories, recording actual commands, configurations and unverified scope.

Commit history and repository contents are part of publication. Keep credentials, personal paths, consumer material and raw investigation logs out of commits; a GitHub privacy email helps limit personal contact exposure. Independent libraries maintain separate repositories and versions; consumers coordinate combinations.
