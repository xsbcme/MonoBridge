# MonoBridge 接入指南

**中文** | [English](integration.en.md)

为 Mono 游戏开发 C++ 扩展与辅助功能的接入指南。主要场景是连接游戏已有的 Mono；也支持连接消费方自行初始化的 Mono，用于独立工具与测试。两种方式共用桥接接口，Mono 的初始化与最终清理由运行时所有者负责。

当前版本为 0.1.3，首个验证平台为 Windows x64，最低语言要求为 C++17，消费方可以选择更高的 C++ 标准。CMake 目标通过 `cxx_std_17` 声明最低要求，不将消费方固定到 C++17。项目名称表示原生宿主与 Mono 运行时之间的桥接，公共命名空间为 `monobridge`。

## 当前能力

| 能力 | 实现情况 |
|---|---|
| 独立构建和安装 | CMake、源码集成、静态库、`find_package` |
| 后端扩展 | 注入 `Backend`，核心调度与具体 Mono API 解耦 |
| 生命周期 | Runtime、父子 Scope、执行上下文、停止票据 |
| 调用方式 | 类型化静态方法，同步调用与宿主驱动队列 |
| 对象与成员 | 实例方法、类型化字段、ObjectRef/WeakRef；实际支持以所选后端及运行时验收为准 |
| Mono 执行器 | 宿主注入的串行执行器，或独立目标提供的默认工作线程 |
| 线程约束 | 执行通道绑定线程、宿主阶段声明、入口检查与重复进入检查 |
| 调度隔离 | 独立操作 Scope、子树配额、通道预留、控制队列、按作用域轮转、时间预算 |
| 功能运行 | 能力依赖、独立启停、失败回滚、显式重试、线程安全的用户意图 |
| 资源回收 | 延后执行、LIFO、活动操作排空、失败保留和重试 |
| 任务状态 | Pending、Running 与四种终态，可查询结果与取消 |
| 诊断 | 有界事件、操作编号、阶段、目标、通道、丢弃事件计数 |
| Mono 适配 | 已加载模块的符号解析、线程接入、Domain 切换、严格签名匹配 |
| 数据类型 | void、bool、int32、int64、float、double、UTF-8 string |
| 托管错误 | 托管异常、空结果、签名不匹配、编码错误 |

数组、自定义值类型、泛型实例化、Hook、动态 Domain 卸载和运行中重连仍需独立扩展及验收。公开契约见 `include/monobridge`，对象和执行接入见[宿主契约](host-object-architecture.md)。

本库定义 Mono 连接、调用、调度和资源生命周期，不指定消费应用、界面库或业务模型。消费方负责提供合法执行入口、解释业务数据，并在自身项目中维护多库组合和集成验收记录。

## 目录

```text
include/monobridge/       公共契约和类型化 API
src/                     生命周期、调度、任务与错误
backends/mono/           Mono API 适配
platform/win32/          已加载模块的所有权
samples/                 可运行的独立后端样例
tests/                  运行时与 Mono 适配契约测试
cmake/                   安装包配置
docs/architecture.md     实现约束和后续扩展顺序
```

## 构建与验证

安装 Visual Studio 2022 的 C++ 桌面开发组件以及 CMake 3.24 或更高版本，在项目根目录执行以下命令。预设使用 x64，框架库启用 `/W4`；可通过 `MONOBRIDGE_WARNINGS_AS_ERRORS` 开启 `/WX`。

```powershell
cmake --preset vs2022-x64
cmake --build --preset debug
ctest --preset debug
cmake --build --preset release
ctest --preset release
.\build\vs2022-x64\Release\monobridge_counter.exe
```

`monobridge_counter` 使用内存后端演示完整调用流程，可以在独立环境运行。`monobridge_mono_tests` 使用受控符号源检查 Mono 适配器的真实实现路径，包括参数布局、签名筛选、GCHandle 释放和编码处理。

测试覆盖运行时、对象生命周期、Mono 适配、桥接协议、宿主目标独立链接、功能与资源契约及分层服务示例；托管测试有独立构建入口。配置匹配的 Mono 路径后还会启用 `monobridge.mono_lifecycle_smoke`，在自有独立进程中验证真实 Mono 对象与释放路径，Debug/Release 均已通过。静态 SDK 的安装后独立消费者也已通过。命令与配置见[验证记录](validation.md)；游戏宿主入口及业务效果由消费方继续验收。

### 源码接入

```cmake
add_subdirectory(path/to/monobridge)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

作为子目录接入时，样例与框架测试默认关闭。可以分别通过 `MONOBRIDGE_BUILD_EXAMPLES` 和 `MONOBRIDGE_BUILD_TESTS` 控制。

只使用运行时和自定义后端时，可以设置 `MONOBRIDGE_BUILD_MONO=OFF` 并链接 `MonoBridge::Runtime`。

宿主自建执行器时链接 `MonoBridge::Mono.Host`，调用 `make_mono_backend_with_executor`，
通过 `MonoOptions::executor` 注入。该目标与 Runtime 均不包含默认工作线程实现。
`make_serial_executor` 位于独立 `MonoBridge::Executor.Serial` 目标；默认 `MonoBridge::Mono`
继续提供旧工厂并传递链接该目标，未注入时创建工作线程。需要直接创建默认执行器的消费者
应显式链接 `MonoBridge::Executor.Serial`。

### 安装包接入

使用打包脚本生成 Windows x64 开发包，包含 Debug、Release 静态库、Debug 调试信息、公共头文件和 CMake 配置。输出目录必须尚不存在，打包完成后可将整个目录复制到消费项目。

```powershell
.\tools\binary-package\Build.ps1 -Output C:/libs/monobridge
```

打包脚本使用 Visual Studio 2022 和动态 MSVC 运行库（Debug `/MDd`，Release `/MD`）。Mono 后端需要宿主提供已加载的 Mono 运行时。开发包包含 `Runtime`、`Mono.Host`、`Executor.Serial`、`Mono` 和 `Application` 目标，按需链接。也可以使用 CMake 安装规则自行构建和安装指定配置。

```cmake
find_package(MonoBridge 0.1 CONFIG REQUIRED COMPONENTS Runtime Mono)
target_link_libraries(your_target PRIVATE MonoBridge::Mono)
```

打包脚本生成的开发包包含 `MonoBridge_PACKAGE_ID` 和文件哈希清单。`find_package` 会验证包的头文件、库文件和 CMake 配置，发现缺失或内容不一致时停止配置。消费项目可以在 `find_package` 前设置 `MonoBridge_EXPECTED_PACKAGE_ID`，锁定已验证的开发包身份。更新开发包时，需要重新验证并更新该身份。该检查用于识别混装和意外修改，不能证明二进制可信，也不能代替运行时兼容性测试。通过普通 CMake 安装生成的包不包含此清单。

通过 `CMAKE_PREFIX_PATH` 指向安装目录。静态库与调用方应统一编译器、位数、构建配置和 MSVC 运行库设置。可通过 `CMAKE_MSVC_RUNTIME_LIBRARY` 选择宿主所需的运行库。

## 使用流程

完整可编译代码见 `samples/native_counter.cpp`。下面的 `require` 与该样例一致，在结果失败时把错误交给应用处理。

```cpp
#include <monobridge/runtime.hpp>
#include "counter_backend.hpp"
#include <stdexcept>

using namespace monobridge;

template <class T>
T require(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

void run_sample() {
    auto runtime = require(Runtime::connect(counter_sample::backend()));
    auto scope = require(runtime.create_scope());
    auto lane = require(runtime.create_lane("main"));
    auto add = require(runtime.bind<std::int32_t(std::int32_t)>(
        scope, lane, {{"CounterSample", "Sample", "Counter"}, "Add"}));

    auto task = require(runtime.submit(add, 7));
    auto progress = require(runtime.pump(lane, 16));
    auto result = task.poll();
    if (result) {
        auto value = require(std::move(*result));
        // The application consumes value and progress here.
        (void)value;
        (void)progress;
    }

    auto stopped = runtime.stop();
    if (!stopped.completed()) {
        // Release outstanding execution contexts and observe the ticket again.
    }
}
```

同步调用先取得 `runtime.enter(lane)` 返回的 `ExecutionContext`，然后调用 `runtime.invoke(context, method, arguments...)`。执行上下文析构时释放通道入口。

### 宿主执行时机校验

宿主可以在创建通道时提供入口校验。回调在目标通道线程上执行，适用于检查宿主维护的执行阶段或生命周期状态。`enter` 和 `pump` 使用同一校验，失败时返回错误，待执行任务保留在队列中。

```cpp
LaneOptions options;
options.phase = "Update";
options.validate_entry = [&host]() -> Result<void> {
    if (!host.is_update_active()) {
        return Error{ErrorCode::InvalidArgument, Stage::Enter, "host update is unavailable"};
    }
    return {};
};
auto lane = require(runtime.create_lane("host-update", std::move(options)));
// The host calls runtime.enter(lane, "Update") or runtime.pump(lane, {}, "Update")
// from its verified update callback.
```

宿主需要在执行上下文存续期间保持执行条件有效。通道、绑定及执行上下文可能保留回调，捕获的宿主状态必须覆盖这些句柄的生命周期。线程 ID 和阶段名称只能检查宿主声明的契约，实际线程与阶段需要宿主自行验证。宿主得知执行线程退出或不再适用时，应调用 `runtime.close_lane(lane)`，并为新线程创建新通道及重新绑定。关闭后会拒绝新入口、调用和提交，取消排队任务，释放预留队列容量。已经进入后端的操作继续完成，关闭通道本身不等待活动操作。关闭是幂等的，通道的所有副本共享关闭状态。

`lane.snapshot()` 提供关闭状态、活动后端操作数、活动入口数和排队数。调用 `close_lane` 后，可观察 `snapshot.drained()`，在其为真时确认该通道的入口和后端操作已排空。快照仅描述读取时刻的状态。旧通道关闭后不会再接受新操作，因此排空结果保持成立。快照不能证明宿主自身回调已返回，也不能证明保存在通道或绑定中的回调对象已销毁。宿主需同步管理这些对象及原生模块的生命周期。

### 对接已运行的 Mono

```cpp
#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>

// These calls use the same require helper as the complete sample.
auto symbols = require(retain_loaded_mono_module(L"mono-2.0-bdwgc.dll"));
auto runtime = require(Runtime::connect(make_mono_backend({symbols})));
auto scope = require(runtime.create_scope());
auto lane = require(runtime.create_lane("host-main"));
auto read = require(runtime.bind<std::int32_t()>(
    scope, lane, {{"YourAssembly", "YourNamespace", "Counter"}, "Read"}));
```

默认通过目标 Domain 的 AppDomain.GetAssemblies 查询已加载程序集，遇到同名映像歧义会返回错误。宿主也可通过 MonoOptions::image_resolver 注入该 Domain 的权威映像解析。

模块名称、已加载程序集映像名、命名空间、类型名和方法名由宿主填写。`MonoOptions::domain` 可指定目标 Domain，空值选择 root Domain。符号来源也可以由宿主实现 `SymbolSource` 后注入。

游戏接入时，Mono 的初始化、程序集加载和最终清理由游戏负责；扩展消费方使用已有环境，保证自己的桥接资源先于运行时销毁。独立工具自行初始化 Mono 时，由工具承担这些运行时职责。目标 Domain 及相关映像需存活到停止票据完成，Mono 需存活到后端销毁。包含框架代码的原生模块需覆盖全部宿主入口调用的实际返回与框架句柄释放。已接入线程的原 Domain 也需覆盖整个调用过程。缺失必需导出会在连接阶段列出具体名称。

Mono API 原型按上游 `mono-6.12.0.206` 的公开头文件核对。Unity 或其他分支应通过真实运行时验收确认兼容性。

## 任务与关闭语义

- `submit` 可以从其他线程调用，参数按值拥有，成功返回操作编号。
- `pump` 由宿主在对应线程驱动，每次最多处理指定数量的队列项，包含过期项。
- 同步调用与任务执行都会检查 Runtime、Scope、Lane 和线程归属。
- 截止时间在任务开始前检查。运行中的托管调用保留其真实完成结果。
- 取消 Pending 任务会产生终态。取消 Running 任务返回 `AlreadyRunning`。
- Scope 析构或显式关闭会取消自身及子作用域的待执行任务，已进入后端的调用继续收尾。
- `stop` 关闭入口并取消待执行任务。活动调用和执行上下文全部退出后进入 Releasing，后端释放成功才发布 Stopped；CleanupFailed 不表示完成，可再次调用 `stop` 重试。
- 停止票据可以跨越 Runtime 对象的生命周期。Runtime 的移动和析构只允许由外部同步保护。
- 任务由 Runtime 队列持有，Task 句柄用于查询与显式取消，Scope 控制整体清理。
- 每次新建 Runtime 都获得独立实例身份。重新连接通过创建新 Runtime 完成。

## 功能模块与业务服务

链接 `MonoBridge::Application` 并包含 `monobridge/application.hpp`。可编译的分层示例在 `samples/layered_counter.cpp`，业务契约与适配实现分别位于 `samples/counter_service.hpp` 和 `samples/counter_adapter.hpp`。

功能通过构造函数接收业务服务，服务适配器集中声明托管成员并协调共享资源。示例中两个功能分别贡献 10 和 20，关闭第一个后剩余值为 20，关闭全部后恢复初值。业务读取直接使用有效的执行上下文。跨线程展示数据可由产品自行复制为拥有存储的值。

FeatureHost 保留用户期望状态，按能力依赖运行每个功能。适配器完成重新绑定及验证后调用 CapabilityRegistry::publish，每次发布产生新修订，影响对应依赖的功能。缺失能力进入 Blocked，功能失败进入 Failed。重复启用请求触发一次显式重试。

每次功能激活建立独立操作 Scope。共享 Method 的使用者通过 invoke_in 和 submit_in 指定当前功能，关闭操作 Scope 会取消该功能的排队任务。绑定 Scope 关闭也会取消依赖该绑定的任务。

FeatureSpec::tasks 限制功能的普通优先级待执行任务及其子 Scope。LaneOptions 支持普通队列容量和预留容量，预留在通道注册时检查。控制任务使用独立的有界容量。任务按操作 Scope 轮转，同 Scope 和优先级内保留 FIFO，连续四个控制任务后允许一个普通任务执行。PumpOptions 的时间预算在调用之间检查，托管调用执行到返回。

宿主通过 LaneOptions::phase 声明入口阶段，并在 enter 或 pump 时提供一致的阶段名称。宿主负责把入口接到实际线程和阶段回调。

## 恢复资源与应用关闭

在修改外部状态前，向 ResourceScope::defer 登记恢复动作。动作捕获拥有生命周期的服务和状态，按登记顺序逆序执行。每个动作需支持部分失败后的重试。一个所有者清理失败后保留当前动作，其他所有者继续推进。ResourceScope 析构将其标记为关闭，ResourceLedger 持有动作至成功处理。

FeatureHost::add 和 tick 在创建线程调用，tick 使用注册通道的 ExecutionContext。request_enabled、request_shutdown 和 snapshot 支持其他调用线程。功能回调与资源回调都在锁外执行。

应用关闭按以下顺序完成。

1. 调用 FeatureHost::request_shutdown。
2. 在有效入口继续 tick，等待 shutdown_completed，并关闭和排空其他资源所有者。
3. 确认 ResourceLedger::pending_owners 归零。
4. 关闭会话 Scope，释放执行上下文，再调用 Runtime::stop 并等待停止票据。
5. 释放宿主 Domain、模块和框架代码。

应用层持有的 Runtime、CapabilityRegistry 和 ResourceLedger 由宿主保证存活。FeatureHost 析构后遗留动作继续保存在 ResourceLedger，宿主继续驱动 drain。已停止的 Runtime 会拒绝后续清理调用，因此关闭顺序属于接入契约。

## 定位失败

保留 `Result` 或 `Task`，首先查看 `error().code`、`stage`、`operation_id`、`target` 和 `lane`。再使用 `runtime.snapshot()` 中相同操作编号的事件追踪提交与完成。

| 现象 | 需要检查的内容 |
|---|---|
| 任务一直 Pending | 对应线程是否调用了 `pump`，队列项是否超过此次泵送的预算 |
| `WrongThread` | 当前线程与创建 Lane 时指定的线程是否一致 |
| `ReentrantEntry` | 同一 Lane 的执行上下文是否仍在存活 |
| `ScopeClosed` | Scope 是否已析构，父 Scope 是否已关闭 |
| `SignatureMismatch` | 返回值、参数、静态标志、byref、泛型和调用约定 |
| `BackendUnavailable` | 必需导出、root Domain、线程接入与 Domain 切换 |
| `ManagedException` | 拥有存储的异常文本及对应调用编号 |
| 停止票据未完成 | `active_operations` 与 `active_entries` 是否归零 |

诊断环默认保存最近 256 条事件，超出容量时增加 `lost_events`。宿主可定期读取快照后接入自己的日志系统。敏感参数值由应用自行决定是否记录。

托管异常会转换成失败结果。原生访问违规等进程级故障依赖宿主调试与崩溃记录。原 Domain 恢复失败表示生命周期契约已被破坏，当前实现采用 fail-fast 终止处理。
