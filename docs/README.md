# MonoBridge 文档

**中文** | [English](README.en.md)

MonoBridge 面向 Mono 游戏的 C++ 扩展与辅助功能开发。优先从连接游戏已有 Mono 开始；消费方自行初始化的 Mono 也可用于独立工具与测试。

对应 0.1.3 开发快照，更新于 2026-12-10。能力以对应版本的公开头和验证矩阵为准。

| 从哪里开始 | 说明 |
|---|---|
| [项目职责与接入边界](project-boundaries.md) | 库职责、运行时所有权与能力边界 |
| [项目首页](../README.md) | 游戏扩展用途、两种运行时来源、快速开始与架构 |
| [接入指南](integration.md) | 构建、调用、阶段、任务、功能与关闭顺序 |
| [架构与实现契约](architecture.md) | 所有权、状态机、锁、类型与扩展 |
| [宿主执行与对象生命周期](host-object-architecture.md) | Lane/Executor、对象根、释放与卸载边界 |
| [静态开发包](../tools/binary-package/README.md) | 分配置静态库、完整性清单与消费方要求 |
| [GitHub 自动构建与 Releases](github-actions.md) | 自动测试、静态 SDK 附件、版本标签与发布规则 |
| [验证范围](validation.md) | 实测结果、复现命令及未覆盖范围 |
| [生命周期修复与本地回归](lifecycle-regressions.md) | 代际检查、回调租约、清理重试、写入策略及本地测试脚本 |
| [托管 Hook 核心与可选适配器](managed-hook-boundaries.md) | 依赖隔离、显式 Provider、离线契约测试与未完成的引擎边界 |
| [贡献指南](../CONTRIBUTING.md) | 接口、文档与测试的维护方式 |
| [仓库与分发](publishing.md) | MIT 许可、源码范围与 SDK 分发 |

先运行内存后端样例，再根据实际宿主选择默认 Mono 工厂或注入执行器。本地真实 Mono 独立进程生命周期测试和静态 SDK 独立消费验证已通过，详见[最新验证记录](validation.md)；其他分支、长期 GC 压力和游戏宿主卸载仍需分别验收。库文档只定义通用接入；业务适配与联合验收记录放在消费方项目。
