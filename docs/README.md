# MonoBridge 文档

**中文** | [English](README.en.md)

MonoBridge 面向 Mono 游戏的 C++ 扩展与辅助功能开发。优先从连接游戏已有 Mono 开始；消费方自行初始化的 Mono 也可用于独立工具与测试。

对应 0.1.0 开发快照，更新于 2026-12-09。以实际公开头和本次构建结果为准。

| 从哪里开始 | 说明 |
|---|---|
| [项目边界与发布状态](project-boundaries.md) | 库与使用方职责、资料归属及源码发布范围 |
| [项目首页](../README.md) | 游戏扩展用途、两种运行时来源、快速开始与架构 |
| [接入指南](integration.md) | 构建、调用、阶段、任务、功能与关闭顺序 |
| [架构与实现契约](architecture.md) | 所有权、状态机、锁、类型与扩展 |
| [宿主执行与对象生命周期](host-object-architecture.md) | Lane/Executor、对象根、释放与卸载边界 |
| [静态开发包](../tools/binary-package/README.md) | 分配置静态库、完整性清单与消费方要求 |
| [GitHub 自动构建与 Releases](github-actions.md) | 自动测试、静态 SDK 附件、版本标签与发布规则 |
| [验证范围](validation.md) | 实测结果、复现命令及未覆盖范围 |
| [贡献指南](../CONTRIBUTING.md) | 接口、文档与测试的维护方式 |
| [仓库与分发](publishing.md) | MIT 许可、源码范围与 SDK 分发 |

先运行内存后端样例，再根据实际宿主选择默认 Mono 工厂或注入执行器。本地后续源码已通过真实 Mono 独立进程生命周期测试和静态 SDK 消费验证，与公开实现的结果分开记录在[验证范围](validation.md)。游戏宿主、其他运行时分支、长期 GC 压力和卸载行为仍需验收。库文档只定义通用接入；业务适配与联合验收记录放在消费方项目。
