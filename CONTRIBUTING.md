# 贡献与维护

**中文** | [English](CONTRIBUTING.en.md)

MonoBridge 是采用 [MIT License](LICENSE) 的独立 Mono 接入框架。贡献围绕库公开契约与实现展开；先读[架构](docs/architecture.md)和[宿主契约](docs/host-object-architecture.md)。只提交有权贡献的内容，并保留已有许可声明。

## 修改原则

- 公共 API 位于 include/monobridge。扩展后端通过 Backend、SymbolSource、MonoOptions 和 Executor 接入，保持目标依赖可独立选择。
- Runtime/Lane 入口、Mono 执行线程和外部环境存活期分别建模。异步失败与清理失败保留可观察结果及重试路径。
- 业务类型、具体应用入口、多库接线和联合验收记录放在消费方。演示只展示通用框架用法。
- 修改公开接口时同步中英文说明、安装目标和独立调用样例。已有测试增加能揭示实际行为缺口的断言。

## 提交前验证

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
cmake --build --preset release --parallel
ctest --preset release
.\scripts\build_managed_tests.cmd
python -B scripts/verify_docs.py
```

检查仓库内文档链接、编码和包内双语链接。涉及包元数据时，在新目录构建并安装，使用只链接公开目标的消费者验证；宿主执行路径尤其检查 Mono.Host 不引入默认工作线程实现。真实 Mono 的版本、GC 与关闭联测单独记录，不用模拟结果替代。

提交源码、文档、测试和必需资源；排除 build、日志、二进制、IDE 状态、旧备份与凭据。提交说明写明具体行为、验证结果和未覆盖边界。仓库当前不提供未经运行的 CI 成功状态。
