# MonoBridge 静态库开发包

**中文** | [English](README.en.md)

Windows x64、MSVC 2022 的 Mono 接入库，最低要求 C++17，可使用更高标准。包包含 Debug/Release 静态库、头文件、CMake 配置及库自身的接入文档。动态 MSVC 运行库分别为 /MDd、/MD；与消费方统一编译器、架构和构建配置。

仅需普通运行时调用、对象访问与执行器时，可运行 `Build.ps1 -Output C:/libs/monobridge-runtime -RuntimeOnly`。该配置关闭可选 Hook 目标及其兼容适配器，使用独立构建目录；仍同时提供 Debug/Release、默认 Mono 工厂和宿主执行器入口。输出目录必须尚不存在，消费方应锁定新包身份后重新配置和测试。

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

通过 CMAKE_PREFIX_PATH 指向包根目录。连接游戏已有的 Mono，或先由独立消费方初始化 Mono；运行时所有者保证其存活。库不会替宿主启动、卸载或选择业务程序集。

| 目标 | 用途 |
|---|---|
| MonoBridge::Runtime | 生命周期、执行通道、任务与诊断 |
| MonoBridge::Mono.Host | Mono 后端，仅接受宿主提供的 Executor |
| MonoBridge::Executor.Serial | 可选默认单线程实现 |
| MonoBridge::Mono | 默认工厂，未注入执行器时自建工作线程 |
| MonoBridge::Application | 可选的通用功能和资源编排 |

宿主自建执行器时选择 Mono.Host，通过 MonoOptions::executor 注入并调用 make_mono_backend_with_executor。执行器须持续驱动到释放完成，Mono API 的执行规则见[宿主契约](../../docs/host-object-architecture.md)。库接口和状态机见[架构说明](../../docs/architecture.md)。

消费方负责业务语义、多库组合、合法线程/阶段和应用关闭；这些内容不属于本包的接口。库自身的测试不代表任意宿主或 Mono 分支已通过验收。

CMake 会验证包内头文件、库和配置的哈希；设置 MonoBridge_EXPECTED_PACKAGE_ID 可锁定已验证包。整体替换后重新配置并验证，不能混用不同包的文件。完整性检查不替代来源信任或运行时兼容性验证。

项目自有代码采用 [MIT License](../../LICENSE)，分发 SDK 时保留 LICENSE。本包不包含 Mono 运行库，实际运行库沿用自身许可。

**打包流程已通过本地验证**：Debug/Release 契约测试各 8/8，托管桥接 424 条检查零失败，包内文档检查 14 项/40 个链接零失败，ZIP 解压后独立消费者各 2/2。完整源码配置另在官方 Mono 6.12.0.206 下通过 Debug/Release CTest 各 16/16；配置、复现命令与适用范围见[验证记录](../../docs/validation.md)。
