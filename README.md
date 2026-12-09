<p align="center">
  <img src="docs/assets/brand/monobridge-banner.svg" alt="MonoBridge — Extend Mono games with C++." width="100%">
</p>

<p align="center"><strong>中文</strong> · <a href="README.en.md">English</a></p>
<p align="center"><strong>用 C++ 为 Mono 游戏构建扩展与辅助功能。</strong></p>
<p align="center">
  <a href="#capabilities">能力</a> · <a href="#quick-start">快速开始</a> · <a href="#integration">接入方式</a> · <a href="#architecture">架构</a> · <a href="docs/README.md">完整文档</a>
</p>

MonoBridge 是**面向 Mono 游戏扩展与辅助功能开发的 C++ 桥接框架**。连接游戏已有或宿主自行初始化的 Mono 运行时，提供类型化托管方法调用、字段读写和对象生命周期管理，支持宿主注入执行器或使用默认串行执行器，统一管理任务调度、停止清理与错误诊断。可用于状态查看、参数调整、调试工具和额外辅助功能。

主要接入场景是**游戏已经运行的 Mono 环境**；也可连接消费方自行初始化的 Mono，用于独立工具与测试。游戏规则、版本映射、功能界面和部署方式由使用方决定，库提供可复用的桥接接口。语言最低要求为 C++17，消费方可以选择更高的 C++ 标准。

> **项目状态**：`0.1.0` 开发版，采用 [MIT License](LICENSE)。公开源码基线已在 Windows x64 / Visual Studio 2022 验证。本地后续开发另已通过真实 Mono 独立进程生命周期与静态 SDK 消费测试；新增实现未包含在本次文档提交中，详见分基线记录。[查看已验证范围](docs/validation.md)。

<a name="capabilities"></a>

## 从游戏功能出发

| 你要实现的功能 | 使用的桥接能力 |
|---|---|
| **状态查看与调试** | 绑定托管方法和字段，将读取结果交给自己的工具或界面 |
| **参数调整与辅助操作** | 在游戏允许的入口读写已绑定字段，调用现有托管逻辑 |
| **持续跟踪游戏对象** | 用 ObjectRef / WeakRef 表达引用关系，处理对象与 Runtime 的归属 |
| **组合多个扩展功能** | 独立作用域、任务取消和可选 Application 编排功能启停 |
| **接入自己的线程与工具链** | 注入执行器和符号来源，或选用默认串行执行器 |

这些是使用库开发功能的方式；具体游戏成员、功能逻辑与版本适配由消费方实现。线程附着只满足 Mono API 的接入要求，游戏主线程或帧阶段要求仍须由消费方通过执行器和入口约束保证。

## 支撑功能的基础能力

| 关注点 | MonoBridge 提供 |
|---|---|
| **表达调用** | 类型化静态/实例方法、字段读写、严格签名匹配、UTF-8 字符串 |
| **约束入口** | Lane 的线程、阶段、重复进入与实例归属检查 |
| **选择线程** | 注入宿主 Executor；或单独链接库提供的串行工作线程 |
| **组织任务** | 同步调用、跨线程提交、宿主驱动 pump、配额、轮转和时间预算 |
| **管理对象** | ObjectRef / WeakRef、根与句柄释放、所属 Runtime 校验 |
| **完成停止** | Scope 树取消、活动操作排空、停止票据、释放失败保留与重试 |
| **观察问题** | 拥有存储的错误、操作编号、有界诊断事件与丢弃计数 |
| **按需编排** | 可选 Application：能力依赖、功能启停、资源恢复台账 |

支持的基础值类型为 `void`、`bool`、`int32`、`int64`、`float`、`double` 和 UTF-8 `string`。对象与成员的支持范围由实际后端决定。数组、自定义值类型、泛型实例化、Hook、动态 Domain 卸载和运行中重连仍需独立扩展及验收。

<a name="quick-start"></a>

## 先运行一个独立样例

准备 Visual Studio 2022 的 C++ 桌面开发组件、Windows SDK 和 CMake 3.24+，在仓库根目录运行：

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug --parallel
ctest --preset debug
.\build\vs2022-x64\Debug\monobridge_counter.exe

cmake --build --preset release --parallel
ctest --preset release
```

`monobridge_counter` 使用内存后端，让你先熟悉绑定、提交和停止流程；`monobridge_layered_counter` 演示可选的功能编排。游戏接入沿用这些契约，改用 Mono 后端和实际游戏成员。内存样例与消费方自行初始化真实 Mono 的测试是不同路径。

```cpp
#include <monobridge/runtime.hpp>
#include "counter_backend.hpp" // 来自 samples/，应用可提供自己的 Backend。

using namespace monobridge;

// require 将 Result 失败交给应用处理，完整实现见样例。
auto runtime = require(Runtime::connect(counter_sample::backend()));
auto scope = require(runtime.create_scope());
auto lane = require(runtime.create_lane("host-main"));
auto add = require(runtime.bind<std::int32_t(std::int32_t)>(
    scope, lane, counter_sample::name("Add")));

auto task = require(runtime.submit(add, 7));
auto progress = require(runtime.pump(lane));
auto result = task.poll();
auto stopped = runtime.stop(); // 观察 stopped.completed()，再释放外部环境。
```

完整程序见 [native_counter.cpp](samples/native_counter.cpp)；同步调用、宿主阶段校验、对象和关闭顺序见[接入指南](docs/integration.md)。

<a name="integration"></a>

## 两种运行时来源，同一套桥接接口

| 接入场景 | Mono 从哪里来 | 消费方如何接入 |
|---|---|---|
| **游戏内扩展：主要场景** | 游戏已初始化并加载程序集 | 提供已有运行库符号和目标 Domain，在确认的游戏入口执行扩展功能 |
| **独立工具与测试** | 消费方自行加载、初始化并持有 Mono | 初始化完成后连接，停止桥接并释放句柄后再清理自己的运行时 |

两种场景都通过 `MonoOptions` 提供符号来源、目标 Domain 和可选映像解析。MonoBridge 不创建第二个运行时来替代游戏的 Mono，也不负责初始化或关闭 Mono 本身；本仓库不分发 Mono 运行时。**运行时来源与执行器选择相互独立**：宿主注入和默认串行执行器是调度方式。

源码接入：

```cmake
add_subdirectory(path/to/MonoBridge)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

已有执行线程时链接 `MonoBridge::Mono.Host`，通过 `MonoOptions::executor` 注入并调用 `make_mono_backend_with_executor`。只需要调度及自定义后端时，设置 `MONOBRIDGE_BUILD_MONO=OFF`，链接 `MonoBridge::Runtime`。子目录接入默认不构建样例和测试。

主要场景：连接游戏已加载的 Mono。使用目标环境的实际模块名、Domain、程序集和成员名：

```cpp
#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>

using namespace monobridge;

auto symbols = require(retain_loaded_mono_module(L"mono-2.0-bdwgc.dll"));
MonoOptions options;
options.symbols = symbols;
// options.executor = hostExecutor; // 可选：注入宿主串行执行器。
auto runtime = require(Runtime::connect(make_mono_backend(std::move(options))));
```

模块包装保留已加载模块；库不启动 Mono 或替宿主选择业务程序集。必需符号、Domain 和运行时分支须在目标环境验证，详见[宿主执行与对象生命周期](docs/host-object-architecture.md)。

静态开发包：

```powershell
.\tools\binary-package\Build.ps1 -Output C:/libs/monobridge
```

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

设置 `CMAKE_PREFIX_PATH` 指向完整开发包。打包脚本提供 Windows x64、Debug `/MDd` 和 Release `/MD` 静态库、头文件与配置，消费方须匹配编译器和运行库。包身份与摘要检查识别混装、缺失和意外修改，不代替来源信任或运行时兼容性验收。[开发包说明 →](tools/binary-package/README.md)

<a name="architecture"></a>

## 清晰的边界，可替换的接入

<img src="docs/assets/brand/monobridge-architecture.svg" alt="宿主、MonoBridge Runtime 与 Mono 的职责边界" width="100%">

**Lane 与 Executor 分工明确。** Lane 校验调用者进入 Runtime 的线程和时机；Executor 决定 Mono API 实际执行在哪条线程。使用宿主执行器时，应持续驱动队列至释放完成，避免调用线程与执行线程互相等待。

| CMake 目标 | 用途 |
|---|---|
| `MonoBridge::Runtime` | 生命周期、Scope、Lane、任务与诊断；支持自定义 Backend |
| `MonoBridge::Mono.Host` | 接受宿主 Executor 的 Mono 后端，不链接默认工作线程实现 |
| `MonoBridge::Executor.Serial` | 可选的单线程 FIFO 执行器 |
| `MonoBridge::Mono` | 默认 Mono 工厂，未注入时创建串行工作线程 |
| `MonoBridge::Application` | 可选的能力、功能与资源编排，依赖 Runtime |

游戏接入时，游戏拥有 Mono 初始化、程序集加载及最终清理；消费方选择已有 Domain 和程序集，安排实际入口，并保证桥接资源先于运行时销毁。独立工具中，这些运行时职责由工具自身承担。MonoBridge 负责连接、调用、调度和桥接资源生命周期。[查看架构 →](docs/architecture.md)

## 停止是一个可观察的过程

```mermaid
stateDiagram-v2
    Running --> Stopping: stop
    Stopping --> Releasing: operations and entries drained
    Releasing --> Stopped: release completed
    Releasing --> CleanupFailed: release failed
    CleanupFailed --> Stopping: explicit retry
```

停止先拒绝新入口并取消排队任务；在途调用与执行上下文退出后，才开始后端释放。只有释放成功才报告 `Stopped`。宿主须保持执行器可驱动、Mono 与 Domain 有效，直至停止完成和依赖句柄释放，并等待自己的原生入口实际返回后卸载模块。

## 源码地图

```text
include/monobridge/      公共契约与类型化 API
src/                    生命周期、调度、执行器及可选 Application
backends/mono/          Mono 符号适配与桥接协议
platform/win32/         已加载模块引用
managed/               托管桥接与受控测试
samples/               独立后端和分层调用样例
tests/                 原生契约、对象、宿主链接与协议测试
tools/binary-package/  静态开发包构建与身份校验
docs/                  架构、接入、验证与双语说明
```

## 文档与验证

- [文档导航](docs/README.md) · [接入指南](docs/integration.md) · [架构契约](docs/architecture.md)
- [线程、对象与关闭](docs/host-object-architecture.md) · [验证范围](docs/validation.md)
- [贡献指南](CONTRIBUTING.md) · [源码开放与分发](docs/publishing.md)
- [GitHub 自动构建与 Releases](docs/github-actions.md)：普通提交自动测试；版本标签通过验证后发布 Windows x64 静态 SDK。

2026-12-09：公开源码基线的 Debug/Release CTest 各 **7/7**、安装后独立消费者各 **2/2**；本地后续运行时配置各 **9/9**，包含真实 Mono 自有对象生命周期各 **19 条检查**，新静态 SDK 独立消费者各 **2/2**。托管入口通过 **23 组、424 条检查**。本地新增源码和夹具尚未随本次文档发布；游戏宿主、其他 Mono 分支、长期 GC 压力与动态 Domain 卸载仍需分别验收。[查看配置、基线和实际结果](docs/validation.md)。

<!-- project-boundaries -->
项目职责、文档归属与本次提交范围见[项目边界](docs/project-boundaries.md)。功能以所检出提交的公开头与源码为准；本机未提交的重构不自动构成仓库交付。
