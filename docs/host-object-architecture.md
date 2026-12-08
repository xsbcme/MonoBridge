# MonoBridge 宿主执行与对象生命周期契约

**中文** | [English](host-object-architecture.en.md)

本文描述库的接入边界。公开声明以 include/monobridge 为准；各后端支持的成员和运行时版本须分别验证。库契约不包含消费方的业务模型或界面接线。

## 模块与所有权

| 模块 | 职责 | 消费方提供 |
|---|---|---|
| Runtime | Scope、Lane、调用入口、任务、停止票据和诊断 | 合法入口及其存活期 |
| Mono.Host | Mono 符号适配、类型/成员访问、对象与释放 | 已运行的 Mono、Domain、符号源和串行 Executor |
| Executor.Serial | 可选的单线程 FIFO 执行器 | 退出前完成依赖对象释放 |
| Mono | 默认工厂，未注入时创建单线程执行器 | Mono 运行环境 |
| Application | 可选的能力、功能及资源编排，依赖 Runtime | 功能实现、业务服务与驱动入口 |

消费方选择并组合这些目标。库不识别外部业务类型、配置、展示方式或其他库的会话。业务适配、联合关闭顺序和应用验收记录由消费方维护。

## Lane 与 Executor

Lane 约束 Runtime 调用入口：线程、阶段、重入、Scope 和实例归属。默认绑定创建线程；可通过 LaneOptions::validate_entry 检查宿主维护的实际条件。宿主保持条件在 ExecutionContext 存续期间有效。关闭旧通道后可观察 snapshot.drained()，但这不证明宿主回调已返回或捕获资源已销毁。

Executor 决定 Mono API 实际执行线程，与 Lane 的业务任务队列职责不同。MonoOptions::executor 接受宿主的串行实现；需要完全由宿主调度时链接 MonoBridge::Mono.Host，使用 make_mono_backend_with_executor。默认 MonoBridge::Mono 工厂未收到执行器时，通过独立 MonoBridge::Executor.Serial 创建工作线程。

从执行器外部发起的 Mono 操作同步投递并等待。宿主必须持续泵送，避免等待正在等待此执行器的调用线程。post、is_current_thread、thread_id、pump、drain、shutdown 和 report_failure 遵守 executor.hpp；执行器保持可用直到所有依赖对象和释放工作完成。清理失败必须报告并允许显式重试，不能把未完成释放当作停止成功。

## 对象与成员

Runtime 已声明 bind_instance、bind_field、read_field、write_field、retain_object、make_weak 和 promote_weak 等接口。所选后端负责实际实现和支持范围；不能从头文件存在推断任意运行时或数据类型都已验收。

- ObjectRef/WeakRef 持有后端 token，不向业务公开可长期保存的裸托管地址。
- 托管可达性与业务有效性分开判断；后者由消费方的适配器负责。
- 成员与对象不可用于错误 Runtime、失效 Domain 或不兼容类型。宿主保持 Domain、映像及 Mono 有效。
- 弱引用提升可能因目标被回收而失败。真实 GC、并发回收和具体 Mono 版本须独立验收。
- 数据跨线程交接由消费方选择拥有存储的值或显式同步；对象引用不授予任意线程调用业务成员的权限。

单次调用使用的内部根在 Mono 执行路径内释放；长期对象 token 的释放和后端断开通过执行器协调。Runtime 停止会清理后端跟踪的句柄，之后释放旧 token 不应再次释放同一 GCHandle。释放线程、失败重试与终态以实际后端契约及测试为准。

## 停止与卸载

Runtime 按 Running → Stopping → Releasing → Stopped 收尾。Stopping 拒绝新操作并取消排队任务，等待活动调用和执行上下文退出；Releasing 等待后端释放完成。失败进入 CleanupFailed，票据不报告完成，再次 stop 可重试。

消费方先停止生产者并排空自己登记的恢复动作，再关闭 Scope、释放执行上下文并调用 stop。保持 Executor 可驱动、Mono/Domain/映像有效，直到停止和依赖对象释放完成。最后等待宿主原生入口实际返回，再卸载包含库代码的模块。停止票据不负责证明宿主自己的回调或其他库已经停止。

## 交付与验收

静态包按目标导入，头文件、库及 CMake 配置由完整性清单核对。包身份只用于识别混装或意外修改；不证明编译器、运行库、Mono 版本或业务效果兼容。消费方更新完整包后重新运行自身集成测试。

库的验证覆盖错误线程/阶段、重入、关闭中调用、对象归属、GC、释放失败与重试、后端异常以及独立链接。消费方负责实际入口、业务对象失效和应用关闭的联合验收。通用库说明不携带某个消费应用的测试结果或资源快照。
