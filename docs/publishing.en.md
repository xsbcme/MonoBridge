# Private repository and distribution boundaries

[中文](publishing.md) | **English**

This private repository develops the independent MonoBridge library. It retains public APIs, implementations, managed companion code, tests, samples, packaging tools, required artwork and bilingual documents. Exclude builds, logs, machine settings, credentials, backups and consumer materials. Its independent history starts with a library source snapshot rather than importing unrelated workspace projects or history.

## Licensing status

A distribution license for owned code has not been selected. This is not a public software release; private access does not grant redistribution rights. Do not infer a project license from dependencies or generate unapproved open-source terms. Mono itself is not included. Runtime licensing/distribution obligations depend on its actual source and the consumer's delivery model.

## Local SDKs

tools/binary-package/Build.ps1 builds configuration-specific static SDKs, verifies the include/lib manifest and produces package identity. Match compiler, architecture and MSVC runtime. Integrity is not signing, provenance trust or Mono compatibility. The build script does not upload sources or create releases.

## Future publication

Maintainers decide licensing, copyright and file scope before external release. Review dependency provenance, links, personal information and credentials. Validate source/installed consumers in clean directories; identify version, source commit, interface changes, actual tests and unverified environments. A future public repository should start independent history from a reviewed file snapshot rather than expose private development history or change this repository's visibility.

Creating this private repository does not publish the project, change commercial rights or promise compatibility with arbitrary real Mono environments.

## December 9, 2026 documentation synchronization

This pass synchronizes documentation and required documentation checks, excluding uncommitted feature implementations, raw logs and handoff material. A separate checkout verifies links and scope against the published source. It does not change visibility, create a Release or select a project license. Future refactors need matching interfaces, migration notes, usage skills and actual tests.
