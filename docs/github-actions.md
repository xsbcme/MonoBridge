# GitHub 自动构建与 Releases

**中文** | [English](github-actions.en.md)

[Windows SDK 工作流](../.github/workflows/windows-sdk.yml) 在 GitHub 托管的 Windows 2022 运行器上构建，无需维护自己的构建服务器，也无需配置个人访问令牌。仓库需要允许 GitHub Actions 运行；发布任务通过本次工作流的 `GITHUB_TOKEN` 获得仓库内容写权限。

## 触发与产物

| 操作 | 结果 |
|---|---|
| 推送到 `main`、提交 Pull Request | 检查双语文档，构建和测试，保留 Actions 产物 |
| Actions 页面手动运行 `Windows SDK` | 执行同一构建流程，保留产物 |
| 推送与 CMake 版本一致的 `v*` 标签 | 测试通过后自动上传 SDK 并发布 GitHub Release |

普通提交和手动运行不会创建 Release。Actions 产物保留 14 天，正式分发使用 Releases 中的附件。构建或消费者测试失败时，发布任务不会执行，测试日志仍尽量保留。

首个配置只交付 **Windows x64 / MSVC 2022 静态 SDK**，包含 Debug `/MDd`、Release `/MD` 两套库、公开头文件、CMake 配置、托管桥接源码、接入文档和 MIT 许可证。消费方必须匹配架构、工具链和运行库；语言最低要求 C++17，可以选择更高标准。

Release 附件包含：

- `MonoBridge-<版本>-windows-x64-msvc2022-md.zip`：完整安装目录。
- `release-info.json`：源码提交、标签、版本、平台、工具链及构建配置。
- `SHA256SUMS.txt`：ZIP 与元数据的 SHA-256 摘要。

ZIP 内同样保留 `release-info.json`。解压后，将完整目录加入 `CMAKE_PREFIX_PATH`，按[静态开发包说明](../tools/binary-package/README.md)使用。保留全部 `include`、`lib` 和包清单，不要手工混合不同版本的文件。

## 发布版本

先合并并验证源码和文档，再确保根 `CMakeLists.txt` 的 `project(MonoBridge VERSION ...)` 与标签一致。例如项目版本为 `0.1.3` 时：

```powershell
git tag v0.1.3
git push origin v0.1.3
```

也接受 `v0.1.3-rc.1` 等预发布标签。版本不匹配会立即失败。`0.x` 和带预发布后缀的版本标记为 prerelease，不设置为 Latest。

上传先进入草稿，全部附件成功后才公开。已公开的同名 Release 不覆盖；同名附件也不覆盖。如果上传中断，先检查草稿和 Actions 日志，清理草稿中的本次失败附件后再重跑失败任务。已公开的产物需要修复时，发布新版本和新标签。

## 验证边界与本地复现

**本地发布流程已通过**：无 Hooks SDK 的 Debug/Release 契约测试各 `8/8`，托管桥接 `424` 条检查零失败，包内文档检查 14 项/40 个链接零失败，ZIP 解压后独立消费者各 `2/2`。另使用官方 Mono 6.12.0.206 验证完整源码配置，Debug/Release CTest 各 `16/16`。配置和命令见[验证记录](validation.md)；GitHub 托管运行器的执行结果见对应提交的 Actions 记录。

工作流先对源码执行 Debug/Release 原生 CTest 和 .NET Framework 托管测试，再调用现有 SDK 打包工具。随后解压生成的 ZIP，使用独立的 [CI 消费者](../tests/ci-consumer/CMakeLists.txt) 验证 `Mono.Host` 和默认 `Mono` 工厂的链接与运行，消费者只通过安装包查找头文件和库。宿主专用目标同时检查默认工作线程依赖未混入其链接接口。

这套发布流程验证受控契约、打包和消费者链接，不加载或分发 Mono 运行库。官方 Mono 测试与实际消费宿主接入验证分别记录在[验证范围](validation.md)；工作流结果仅代表其配置，不替代其他 Mono 版本的验证。

本地可用相同脚本完整复现，输出路径必须是源码树外尚不存在的目录：

```powershell
./scripts/ci/BuildRelease.ps1 -WorkDirectory C:/temp/monobridge-ci
# 也可用 -Tag v0.1.3 验证标签格式和版本一致性；本地脚本不会上传。
```

脚本、工作流与本地结果不代表云端已运行成功。以对应提交的 Actions 状态和 Release 附件为准；仅添加工作流不会补发已有标签，也不会自动创建版本标签。
