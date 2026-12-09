# Contributing and maintenance

[中文](CONTRIBUTING.md) | **English**

MonoBridge is an independent Mono integration framework, licensed under the [MIT License](LICENSE). Contributions should focus on its public contracts and implementation. Read [architecture](docs/architecture.en.md) and [host contracts](docs/host-object-architecture.en.md) first. Submit only work you have the right to contribute, and preserve existing license notices.

## Change principles

- Public APIs live in include/monobridge. Extend through Backend, SymbolSource, MonoOptions and Executor while preserving independently selectable targets.
- Model Runtime/Lane entry, actual Mono execution and external lifetime separately. Keep asynchronous/cleanup failures observable and retryable.
- Business types, specific application entry, multi-library wiring and combined acceptance belong in consumers. Samples demonstrate generic framework usage.
- Update bilingual guides, installed targets and standalone examples when public interfaces change. Add assertions that expose actual behavior gaps.

## Before committing

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

Check local document links, encoding and packaged bilingual links. For package changes, build/install into a new directory and verify consumers linking only public targets. Especially check that Mono.Host brings no default worker implementation. Record actual Mono version/GC/shutdown acceptance separately from simulated results.

Commit sources, documents, tests and required assets. Exclude builds, logs, binaries, IDE state, backups and credentials. Describe behavior, validation and unverified boundaries in commit messages. The repository provides no unexecuted CI-success claims.
