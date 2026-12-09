# MonoBridge 架构与实现契约

**中文** | [English](architecture.en.md)

版本 0.1.0，整理日期 2026-12-09。

MonoBridge 为 Mono 游戏的 C++ 扩展与辅助功能提供通用桥接能力。主要接入游戏已有的 Mono，也可连接消费方自行初始化的运行时；运行时所有权和执行器选择相互独立。具体游戏功能、版本映射和部署由消费方实现。

本文描述支撑这些用途的模块、状态转换、扩展方式和验收边界。后续阶段独立列在文末。

## 1. 依赖方向

```mermaid
flowchart TD
    Host[宿主执行入口] --> App[Application 功能与资源运行]
    App --> Feature[Feature 功能模块]
    Feature --> Service[产品业务服务接口]
    Adapter[产品适配器] -. 实现 .-> Service
    Adapter --> Runtime[MonoBridge Runtime]
    App --> Runtime
    Host --> Mono[Mono Backend]
    Runtime --> Contract[Backend 契约]
    Mono -. 实现 .-> Contract
    Mono --> Symbols[SymbolSource]
    Win32[Windows 已加载模块] -. 实现 .-> Symbols
```

Application 库依赖 Runtime，提供 FeatureHost、CapabilityRegistry 和 ResourceLedger。功能通过构造注入的业务服务访问具体产品，适配器集中处理成员声明与共享状态协调。

核心库包含标准 C++ 生命周期、调度和诊断。Mono 适配库实现后端契约，Windows 模块包装持有导出来源的引用。业务层负责程序集和方法声明、宿主线程入口、展示和日志消费。

图中的 Host、Feature、Service 和 Adapter 表示消费方角色，不是库内预置的业务实现。Runtime 与 Mono 后端不选择消费应用或其他基础设施库；多库组合与业务适配文档由消费方维护。Application 是依赖 Runtime 的可选通用编排组件，不是 Mono 连接的必需依赖。

核心头文件可由采用 C++17 或更高标准的独立项目消费；CMake 目标声明最低语言要求，不固定消费方的标准版本。Windows 头文件集中在平台源文件内。

## 2. 设计模式的使用

| 模式或原则 | 当前实现 | 解决的问题 |
|---|---|---|
| Ports and Adapters | `Backend` 与 MonoBackend | 调度逻辑通过受控后端独立验证，替换运行时接入实现 |
| Dependency Injection | `Runtime::connect`、MonoOptions | 依赖和所有权在构造阶段显式提供 |
| RAII | Scope、ExecutionContext、Root、LoadedModule | 正常返回与 C++ 异常下的资源释放 |
| Command | 拥有参数的 TaskState | 跨线程提交、状态查询、取消和关闭 |
| State Machine | RuntimePhase、TaskStatus、FeaturePhase | 保证入口检查、激活、回收、排空和终态一致 |
| Typed Facade | Method 与 Runtime 模板 API | 调用方直接表达预期签名 |
| Composite lifetime | 父子 Scope | 将一组相关功能的取消与活动计数关联起来 |
| Registry | CapabilityRegistry | 集中发布能力状态和修订，按功能声明协调依赖 |
| Compensation | ResourceLedger、ResourceScope | 独立保存恢复动作，按所有者逆序执行并保留失败重试 |

扩展点包括 Backend、SymbolSource、域内映像解析回调、Feature 和由产品定义的业务服务接口。宿主直接调用 `enter` 和 `pump`，其线程和事件循环接入可以封装在业务适配层。

## 3. 所有权

| 对象 | 所有者和生命周期 |
|---|---|
| RuntimeState | Runtime、活动执行上下文、运行中操作和停止票据共享 |
| Backend | RuntimeState 独占 |
| ScopeState | Scope、绑定和子 Scope 的父链共享 |
| LaneState | RuntimeState、Lane、绑定共享 |
| BindingState | Method 和已提交任务共享，弱引用 RuntimeState |
| TaskState | 队列和调用方 Task 共享，弱引用 RuntimeState |
| Mono 方法 token | 只保存元数据引用和后端身份，由绑定持有 |
| Mono 参数和返回值根 | 单次后端调用内以 GCHandle 持有并释放 |
| 模块引用 | SymbolSource 持有，后端持有 SymbolSource |

Runtime 析构时发起停止。队列取消会移除队列对任务的引用。绑定保留的作用域和通道引用支持句柄在关闭后返回明确失败。

Scope 自身关闭时写入关闭标志，子 Scope 在父链中检查该标志。活动计数逐级更新，父 Scope 的快照反映整个子树中已进入后端的操作。

## 4. Runtime 状态机

```mermaid
stateDiagram-v2
    [*] --> Running: connect 成功
    Running --> Stopping: stop 或析构
    Stopping --> Releasing: active_operations 和 active_entries 均为零
    Releasing --> Stopped: disconnect 完成
    Releasing --> CleanupFailed: 释放或调度失败
    CleanupFailed --> Stopping: stop 显式重试
    Stopped --> [*]
```

`connect` 失败会调用一次 `disconnect` 回滚已建立的后端资源，返回拥有存储的错误。后端必须支持这一失败清理路径。

`stop` 幂等。第一次调用关闭接收入口，标记 root Scope 关闭，取消所有排队任务。后续调用返回同一状态的停止票据。

最终断开通过锁内状态转换保证同一时刻只有一个执行者，实际 `disconnect` 在锁外执行。释放失败进入 CleanupFailed，再次 `stop` 可重试；Stopped 只在断开成功后发布。Backend 的析构可能更晚，取决于 RuntimeState 的最后一个持有者。

存在活动执行上下文时，即使没有正在运行的后端调用，停止票据仍保持 Stopping。宿主在卸载 Domain、Mono 模块或包含框架代码的模块前，应观察停止完成并释放框架句柄。包含框架代码的原生模块还需等待宿主入口调用实际返回。

## 5. 任务状态机

```mermaid
stateDiagram-v2
    [*] --> Pending: submit 接受
    Pending --> Running: pump 认领
    Pending --> Cancelled: cancel、scope close 或 runtime stop
    Pending --> DeadlineExceeded: 认领前已到截止时间
    Running --> Succeeded: 后端成功且返回类型匹配
    Running --> Failed: 后端返回错误或抛出 C++ 异常
```

Runtime 锁负责协调认领、取消和关闭的先后。已接受任务具有唯一的运行时内操作编号，所有终态持有 `Result<Value>`。任务参数与结果均拥有存储。

`cancel` 对 Pending 移除队列项并发布取消结果，对 Running 返回 AlreadyRunning，对终态返回 AlreadyFinished。Scope 或 Runtime 关闭产生 Cancelled 终态，同时保留具体的 ScopeClosed 或 NotRunning 错误码。

普通队列容量限制所有 Lane 的普通 Pending 总数，控制队列单独限额。通道容量与预留保护通道接收能力，操作 Scope 的普通任务配额包含子树。每次调度按操作 Scope 轮转，同一优先级和 Scope 内保留 FIFO。认领或取消立即释放队列容量。`pump` 的预算限制检查过的队列项数量，可以避免大量过期任务使一次入口失去处理上限。

已接受任务预先构造失败上下文，保证异步执行阶段构造错误文本失败时仍能发布失败终态。面向调用方的分配操作仍遵循标准 C++ 内存分配失败语义。

## 6. 执行约束

Lane 是宿主定义的执行通道，包含名称和线程身份。宿主负责让该线程的生命周期覆盖通道使用期。线程编号被操作系统复用时，需要由宿主销毁旧通道并重新建立连接。

`enter` 检查 Runtime、Lane、当前线程和入口占用，成功后取得执行上下文。`invoke` 要求上下文与绑定属于同一个 Runtime 和 Lane，同时检查 Scope、线程与运行阶段。

`bind` 是元数据操作，允许在其他调用线程发起。MonoBackend 把 Mono 操作交给配置的 Executor，跨执行器线程发起时同步等待；方法入口仍检查绑定时的 Lane。Lane 约束调用入口，Executor 约束 Mono API 实际执行线程，两者不应混为同一个队列。

Runtime 实例的公开操作可在保持对象存活且没有移动的前提下并发使用。Scope 的关闭与查询可以并发进行，Scope、Method、Lane、ExecutionContext 包装对象的移动或析构需要调用方同步。Task 的查询和取消可并发进行。

## 7. 锁规则

- RuntimeState 的互斥锁保护状态、Scope 标志及计数、Lane 入口、队列、活动数和诊断环。
- TaskState 的互斥锁保护单个任务的状态和结果。
- 同时需要两个锁时，先取得 Runtime 锁，再取得 Task 锁。
- `Task::poll` 和 `status` 只取得 Task 锁。
- 后端 connect、bind、invoke、disconnect 与注入的时钟在 Runtime 锁外执行。
- 每个后端操作通过活动租约延长 RuntimeState 生命周期，异常退出也会递减计数。

后端需要支持不同通道上的 bind 和 invoke 并发。后端在连接完成后开始接受操作，断开只会发生在所有后端操作与执行上下文退出以后。

## 8. Mono 类型与调用

绑定遍历目标类型声明的方法，并检查名称、静态标志、参数数量、每个参数、返回类型、byref 与调用约定。GenericParam 元数据用于排除开放泛型方法。多个完整匹配返回 AmbiguousBinding。

支持的类型映射如下。

| C++ | Mono |
|---|---|
| void | System.Void |
| bool | System.Boolean |
| std::int32_t | System.Int32 |
| std::int64_t | System.Int64 |
| float | System.Single |
| double | System.Double |
| std::string | System.String |

原生字符串采用严格 UTF-8，显式转换成 UTF-16，并保留内嵌零字符。输入的托管字符串在后续分配前固定，调用期间保持根。返回值固定后检查实际类型，再复制标量或字符串。

传入 `mono_runtime_invoke` 的值类型参数指向其本地存储，引用类型参数使用对象地址。托管 bool 按一字节复制，C API 的 mono_bool 按 32 位使用。

托管异常拥有优先级，返回对象在异常存在时不进入结果解码。异常格式化发生二次托管异常时，返回异常类型及格式化失败说明。

## 9. Mono 线程与外部生命周期

MonoOptions 接受宿主提供的串行 Executor；默认 Mono 工厂在未提供时使用独立单线程实现。Mono.Host 与 Runtime 目标不传递默认线程实现，Executor.Serial 单独交付。绑定、调用、对象释放和断开经同一执行器协调，宿主必须持续驱动其队列至释放完成。

在执行器线程使用 `mono_domain_get` 判断接入状态。未接入线程由框架 attach，调用结束时 detach。已接入线程保持宿主所有权，必要时切换目标 Domain 并在结束时恢复。

程序集通过当前目标 Domain 的 AppDomain.GetAssemblies 查询，或使用宿主注入的权威 image_resolver。默认解析检测同名映像歧义。

目标 Domain、原 Domain、程序集映像和方法元数据由宿主保证存活。当前实现支持宿主协调的停止后释放，动态 Domain 卸载和主动失效通知位于后续阶段。

原 Domain 的恢复失败采用 fail-fast。该路径表示外部生命周期契约被破坏，需要真实宿主验收和崩溃记录辅助定位。原生访问违规属于进程级故障边界。

## 10. 诊断

Error 拥有消息、操作编号、阶段、目标和 Lane 名称。取消和截止时间错误使用提交阶段预分配的上下文。DiagnosticEvent 记录序号、操作编号、Scope、阶段、错误码、消息、目标和 Lane。

操作编号在一个 Runtime 内递增，跨 Runtime 时结合 instance_id 关联。序号用于判断事件先后，丢弃计数表示容量覆盖或记录分配失败。

诊断写入采用有界保留和尽力记录。快照复制在宿主调用时完成，宿主可按自身格式输出到文件、界面或遥测。

## 11. 当前验证

运行时契约覆盖连接失败回滚、同步值、排队执行、跨实例误用、父 Scope 关闭、线程误用、重复入口、容量恢复、截止时间、后端异常与错误返回类型、等待执行上下文、运行中取消、绑定期间关闭与停止、有界诊断、句柄存活期、移动语义、移出后任务句柄的安全查询、跨线程活动调用停止和并发提交停止。

Mono 适配契约覆盖缺失导出、root Domain 缺失、完整签名与泛型筛选、所有已支持标量、UTF-8/UTF-16 边界、字符串根、托管异常及二次异常、已有线程的 Domain 恢复、void 返回和 Windows 模块引用。

Debug 和 Release 的验证均在 Windows x64、MSVC 19.44 下执行。本地后续源码已增加并通过真实 Mono 自有对象生命周期测试；它与当前公开实现的受控测试分开记录在[验证范围](validation.md)。其他分支、多域及长期 GC 压力仍需扩展覆盖。

## 12. 功能与资源运行

每次功能激活具有独立操作 Scope。BindingState 保留绑定 Scope，TaskState 同时保留其操作 Scope。任一作用域关闭都会取消相关排队任务，活动计数对两条祖先链的并集计数。

FeatureHost 管理 Disabled、Blocked、Starting、Running、Stopping 和 Failed 状态。用户意图通过独立的受锁保护请求表提供。每轮 tick 读取能力修订，仅重新协调实际依赖发生变化的功能。启动和更新异常按功能记录，清理成功后允许显式重试或因依赖修订而重建。

ResourceLedger 在功能对象以外持有恢复动作。ResourceScope 关闭后，操作 Scope 的待执行和活动任务均排空才执行动作。清理按所有者轮转并在所有者内逆序执行。失败动作保留以供后续 drain 重试。清理只在有效的通道上下文中执行。

Runtime 的底层停止、应用资源排空和宿主卸载按 README 中的关闭顺序协调。对象 API 的后端与实际运行时覆盖须分别验证；动态域卸载和 Hook 排空仍需独立扩展。

## 13. 后续扩展顺序

1. 将本地已验证的独立真实 Mono 夹具与对应实现整理为可发布源码，再接入持续验证，扩展长期 GC 压力、多域同名映像和更多运行时分支。
2. 对已有实例方法、字段与强弱对象引用持续补充真实运行时验收；完整类型身份、对象根、释放线程和关闭排空按各后端实际能力验证。
3. 添加数组、值类型、泛型和引用参数，每类能力建立独立类型校验与布局验收。
4. 将 Hook 作为可选扩展。安装、原始调用发布、激活、排空和恢复失败需要完整状态机与可恢复资源记录。
5. 基于已验收的扩展接入具体业务，逐条验证功能效果和诊断记录。

后端扩展通过实现 Backend 接口接入。先使用契约测试验证结果和生命周期语义，再增加对应真实环境验收。接口演进应同步检查公共头文件、错误信息、独立消费构建和关闭路径。
