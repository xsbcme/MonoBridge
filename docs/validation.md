# 验证范围与复现

**中文** | [English](validation.en.md)

本页描述 0.1.0 已发布实现的验证基线。结果来自 Windows x64 / Visual Studio 2022；对应版本的云端执行记录见 GitHub Actions。测试数量随构建选项变化，CTest 条目与托管断言分别统计。

0.1.2 为文档与打包维护版，运行时代码沿用 0.1.0。下表保留该实现基线的结果；新版本的构建和包验证以对应 Actions 运行记录为准。

## 已验证范围

2026-12-09 的已发布实现及安装包验证：

| 范围 | 结果 |
|---|---|
| Debug / Release 原生构建与 CTest | 均成功，各 7/7 |
| .NET Framework 托管入口 | 23 组，`managed_bridge=424 failures=0` |
| 独立已安装 SDK 消费者 | Debug / Release 各 2/2 |
| SDK 许可 | 包根与 `share/monobridge/LICENSE` 保留 MIT 原文 |

原生测试覆盖 Runtime、Application、对象生命周期、Mono 适配、桥接协议、宿主目标独立链接和分层样例。SDK 消费者验证只链接 Mono.Host 的入口及默认串行执行器。

## 复现

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

托管脚本查找 Windows .NET Framework 4 的 C# 编译器，也可构建 `monobridge_managed_tests` 目标。这组托管入口测试不等于在 Mono 运行时执行。

静态 SDK 在新目录生成，解压后仅通过 `find_package` 构建独立消费者，核对配置、头、库、伴随资料和包身份；SDK 目标与配置见包内 README；源码打包入口为 tools/binary-package/Build.ps1。文件摘要用于发现混装与意外修改，不证明运行库兼容性。

## 实际 Mono 与宿主验收

0.1.0 的上述可复现矩阵使用受控符号源与 .NET Framework 托管入口。真实 Mono 运行库、游戏宿主、长期 GC 压力、多域与 Domain 卸载不属于该版本的已验证范围。实际接入前需针对目标运行库、程序集、线程驱动与关闭顺序单独验证。

开发版本的额外试验结果应随对应源码和可复现夹具发布后再计入版本验证矩阵。库不分发 Mono 运行库，不承诺任意 Unity/Mono 分支、Linux/macOS 或第三方 Backend 的兼容性。完整独立 Hook 引擎不属于当前交付能力。
