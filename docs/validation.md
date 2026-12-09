# 验证范围与复现

**中文** | [English](validation.en.md)

## 2026-12-09 最新验证状态与源码基线

真实 Mono 独立进程测试已在本地后续开发源码上通过，不能再概括为“项目未经过真实 Mono 测试”。本次提交更新说明，保留公开实现基线；以下两组结果对应不同源码，不能互相替代。

| 范围 | 已公开实现基线 | 本地后续运行时开发 |
|---|---|---|
| Windows x64 / VS2022 Debug、Release CTest | 各 7/7 | 各 9/9 |
| 真实 Mono 自有对象生命周期 | 未在该基线执行 | 各 19 条检查、0 失败，包含于 9 项 CTest |
| 安装后独立静态 SDK 消费者 | 各 2/2 | 各 2/2 |
| .NET Framework 托管入口 | 23 组，424 条检查、0 失败 | 23 组，424 条检查、0 失败 |

公开实现基线为 `c3212b49b5821057ad2493210c6e95e723bb41da`；本次文档提交不改变其运行时代码。本地后续配置开启原生 `/WX`，关闭可选 Hook 目标和兼容适配器；静态 SDK 各包含 5 个库，Debug `/MDd`、Release `/MD`，37 项头文件、库及 CMake 配置清单核验通过。该本地包身份为 `a5e10d395d5025af382ce436ecbfe78434e0dafe765e818b29f9c81a4e817ffe`，它对应本地开发源码，不是上述公开提交的二进制发布包。

真实夹具使用本机已有的 Unity Mono 运行库与匹配框架程序集，在自有独立进程中执行自有程序集，检查对象返回、引用存活、失效、释放与停止。没有启动或附加实际游戏，也不分发 Mono。消费应用的业务适配与联合验收记录归使用方维护。

本地新增源码、夹具及运行时专用打包开关未随本次文档提交发布，因此不提供以当前公开检出复现上述 9 项配置的命令。下方构建命令适用于已公开基线；后续功能发布应携带对应源码、迁移说明与可复现证据。本地不同配置的测试数量不直接比较。

游戏宿主入口、其他 Mono 分支、长时间 GC 压力、多域行为和动态 Domain 卸载仍需分别验收。本地测试通过不表示这些场景已验证，也不表示已创建 GitHub Release。以下历史记录保留各自执行范围。

记录日期：2026-12-08。以下结果来自独立 MonoBridge 源码目录，非来源工作区的旧构建缓存。环境为 Windows 10 x64、MSVC 19.44.35225、Windows SDK 10.0.26100 和 Visual Studio 2022。

## 本次结果

| 范围 | 实测 |
|---|---|
| Debug / Release 全量原生构建 | 均成功，开发预设开启 /W4、/WX |
| Debug / Release CTest | 各 7/7 |
| 托管入口 | `managed_bridge=424 failures=0`，23 组用例 |
| 内存后端样例 | `operation=2 result=7 executed=1`；`shutdown=completed events=7` |
| 分层样例 | `combined=30 remaining=20 restored=0` |
| 静态开发包 | Debug/Release 构建安装成功；包内 8 份双语说明、14 个本地链接通过检查 |
| 独立已安装消费者 | Debug/Release 各 2/2；仅链接 Mono.Host 的入口及默认串行执行器 |
| 仓库文档与视觉资源 | 20 份文档/资源、74 个本地链接；双语入口与 SVG 检查通过，图形已本地渲染检查 |

7 项 CTest 分别覆盖分层示例、Application、Runtime、对象生命周期、宿主专用链接、Mono 适配和桥接协议。一个 CTest 项目可包含多项断言，不能将它与托管断言数量混用。

托管测试分别经显式 MSBuild 目标和直接脚本运行，均通过。MSBuild 目标曾报告一条 CS1668 的 LIB 环境搜索路径警告；直接运行脚本未出现该警告。本次没有复现旧的 BindingEntry CS0649 警告，不宣称所有环境均无警告。

## 复现命令

从仓库根运行：

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

托管入口使用 Windows .NET Framework 4 的 C# 编译器，脚本在 Framework64/Framework 标准路径查找；它不是实际 Mono 运行时。也可构建显式目标 `monobridge_managed_tests`；它未加入 CTest，以允许没有该编译器的环境运行原生测试。

文档脚本核对本地 Markdown/HTML 链接、中英文入口和 SVG 资源。构建产物、JUnit、CTest 日志及本机图片预览保存在被忽略的构建目录或外部验证目录，不上传仓库。

静态开发包应在新目录生成，核对双语入口、share/monobridge/docs、CMake 导入目标和包身份；不因源码测试通过而推断任意已安装包正确。完整性检查用于识别混装和意外修改。

## 尚未验收

- 公开实现基线上的真实 Mono 调用链，以及其他 Unity/Mono 分支、长期 GC 压力和多域行为。本地后续源码的独立进程测试已通过，见本页最新记录。
- 特定消费环境中的入口、业务对象失效、长时间运行及卸载联测。
- Linux/macOS、任意编译器组合和动态 Domain 卸载。
- 任意第三方 Backend 的类型与资源契约。

模拟符号源验证适配器实现路径，不等于运行了真实 Mono。源码开放不代表稳定版、跨平台兼容承诺或未经运行的 CI 状态。

## 2026-12-09 文档发布检查

本轮在独立检出目录运行 `python -B scripts/verify_docs.py`，22 份文档/资源、84 个本地链接全部通过，包含双语入口及 SVG 安全结构检查。仓库外只读文档审计同时核对了 20 份 Markdown 的语言切换及相对链接，第三方原文未修改。

本次只更新文档，未重跑上述原生或托管测试，也未将工作区尚未提交的生命周期及 Hook 扩展纳入发布。上表保留原执行日期和源码基线，不能用后续本机结果替代。

## 2026-12-09 MIT 公开准备复测

在独立检出目录复测已提交的库实现基线，并加入 MIT 许可、公开版说明和 SDK 许可安装规则；未混入开发工作区的未提交功能。

| 范围 | 本轮结果 |
|---|---|
| Windows x64 / VS2022 Debug、Release | 构建成功，CTest 各 7/7 |
| .NET Framework 托管入口 | 23 组通过，`managed_bridge=424 failures=0` |
| 新静态 SDK | Debug/Release 安装成功；根 LICENSE 和 share/monobridge/LICENSE 与仓库原文一致 |
| 包内文档 | 8 份说明、16 个本地链接通过 |
| 干净已安装消费者 | C++20；Debug/Release 各 2/2，只链接 Mono.Host 的入口及默认串行执行器均通过 |
| 仓库文档 | 22 份文档/资源、96 个本地链接，双语入口与 SVG 检查通过 |

本轮不包含真实 Mono、GC 压力或实际宿主联测，不以开发版源码开放替代这些验收。日志和本地产物未纳入源码仓库。
