# 生命周期契约与回归验证

**中文** | [English](lifecycle-regressions.en.md)

本文说明源码中的生命周期契约、回归用例与验收边界。适用范围以所列接口和测试文件是否存在为准。

## 实现范围

| 位置 | 修复后的行为 |
|---|---|
| `src/hooks.cpp` | Session 固定所属 Runtime 和 Lane；外来上下文在 Provider 调用前被拒绝；异常通过 RAII 归还操作权；创建期间停止仍保留清理所有者 |
| `src/scope.cpp` | `ShutdownTicket::retry()` 可在 Runtime 包装对象销毁后重试失败清理；并发重试只有一个执行者 |
| `src/invocation.cpp` | 直接调用、上下文调用、任务执行和关闭调用均检查绑定代际；解析发现变化时最多重新绑定一次 |
| `src/hook_safe_runtime.cpp` | 回调字段访问通过 Runtime 活动租约准入；停止等待已准入访问退出；停止后拒绝新访问 |
| `backends/mono/mono_backend.cpp` | 保留的回调适配器不会访问已销毁 Backend；方法与字段 token 在执行器线程复核代际；静态方法的对象返回值不再经过 unbox |
| `src/hooks/NativeHookProvider.cpp` | 资源先登记再执行；关闭失败、部分成功和异常均保留剩余所有权；忙碌中的关闭返回未完成 |
| `src/WritePolicy.cpp` | 普通写入默认不回读；显式校验支持 NaN 和宿主对象身份比较；写后失败说明写入已经提交 |
| 诊断层 | Sink 抛出的异常不改变调用结果 |

Native Provider 的修改属于资源台账与清理协议。它不定义机器码补丁、入口链解析、指令重定位或线程冻结机制。

## 公开接口与接入契约

优先通过 `Runtime::hook_safe_backend()` 或 `make_hook_safe_access(Runtime&, FieldSpec)` 创建带活动租约的回调字段访问器。直接从 Backend 创建适配器不会自动获得 Runtime 准入。字段需要预先绑定；支持实例字段的 `int32`、`int64`、`float`、`double`。宿主保证传入对象在整个访问期间存活且地址有效，访问器不持有对象。该路径有锁和错误构造开销，不承诺无分配、无锁或实时执行。

普通 Mono 操作仍通过注入的 Executor 或默认串行工作线程执行。回调标量访问在当前线程同步完成，其线程附着有独立边界；这不是任意托管调用的通用旁路。

`MonoOptions::metadata_epoch` 是宿主提供的共享原子计数器。宿主必须将元数据发布与绑定解析串行化，在变更期间阻止新的访问，提前递增 epoch，并保留旧元数据直到已准入操作退出。epoch 只是失效通知，不是元数据锁、完整热重载或 Domain 卸载协议。没有 epoch 时，`stable_bindings=true` 要求映像在后端生命周期内不可变。发现过期后重新绑定；持续变化时返回 `BindingExpired`。

```cpp
runtime.write_field(context, field, value);                // 不额外回读
runtime.write_field(context, field, value, WritePolicy{}); // 写后回读
```

实例字段重载在 `field` 后传入目标对象。`check_expected_old` 是可选的写前比较，不是原子 compare-and-swap。`equivalent` 可提供对象身份比较；两个不同 GCHandle 包装不能直接判定托管对象不相等。缺少比较能力时返回 `CapabilityUnavailable`。出现 `write committed; ...` 表示写入已完成、后续校验失败，不表示回滚。

保留停止票据直到成功收尾。`ticket.retry()` 重试 `CleanupFailed`，不等待活动操作归零，也不会重新启动 Runtime。它可能同步等待宿主执行器处理清理任务，因此宿主必须持续泵送队列。Runtime 包装对象销毁后，票据仍保留清理状态。失败时不能丢弃所有清理所有者再卸载相关代码。

`NativeHookProvider` 禁止复制。`NativeMethodHook` 保留移动构造，删除移动赋值，避免覆盖仍可能清理失败的资源；这是一项源码兼容性变化。

## 单元测试覆盖

| 测试文件 | 用例与关键断言 |
|---|---|
| `tests/lifecycle_regression_tests.cpp` | 23 组：直接/上下文/排队/关闭调用失效；绑定中代际变化和有界失败；包装销毁后重试；并发重试唯一所有者；回调重入停止与跨线程排空；外来/篡改 token；四种标量；异常归还租约；默认写入次数；NaN/零/无穷；对象身份；预期旧值；写后失败；诊断隔离 |
| `tests/provider_lifecycle_tests.cpp` | 11 组：未知 Session；连续清理失败；部分关闭；忙碌关闭；安装/移除异常；空登记回收；重入关闭；诊断异常；跨线程关闭；批量清理异常。假资源的 active/removed/abandoned 计数验证无遗失所有者 |
| `tests/hook_tests.cpp` | Session 契约共 12 组，新增外来 Runtime/Lane、创建中停止、异常后重试及包装销毁后清理 |
| `tests/mono_backend_tests.cpp` | 严格禁止引用类型 unbox；适配器存活期、外来 token、缓存命中失效及静态字段拒绝；可控执行器在执行前递增 epoch，覆盖静态/实例方法及静态/实例字段读写六条路径，断言 Mono 调用次数不增加；拒绝回调 token 重新盖章和改变类型 |
| `tests/mono_lifecycle_smoke.cpp` | 独立进程初始化真实 Mono，仅加载自有 C# 夹具；对象创建、字段读写和校验、回调访问、失效与重新绑定、上下文退出前停止未完成、停止后拒绝访问 |
| `tests/consumers/no_hooks` | 安装后只通过 `find_package` 消费；Mono.Host 独立链接，Full 在无 Hooks 安装中可链接并执行 |

并发测试使用条件变量控制窗口，不依靠短暂休眠碰撞。Provider 生命周期测试替换底层资源实现，不链接真实机器码修改实现。CTest 项目数量、可执行文件的用例数量和夹具检查数量分别统计。

## 复现

要求 Windows x64、Visual Studio 2022 C++ 工具链、CMake 3.24+；托管测试还需要 .NET Framework 4 的 `csc.exe`。从仓库根运行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/validate_lifecycle.ps1
```

脚本构建 Debug/Release，运行默认配置和关闭 Hooks 配置，安装后构建独立消费者，最后运行托管桥接测试。任何原生命令失败都会立即报错退出。

真实 Mono 是可选本地依赖，不随库分发：

```powershell
.\scripts\validate_lifecycle.ps1 `
  -MonoRuntimeDll 'C:/LocalMono/bin/mono-2.0-bdwgc.dll' `
  -MonoConfigDirectory 'C:/LocalMono/etc' `
  -MonoAssemblyPath 'C:/LocalMono/lib/mono/4.5'
```

这些路径需要替换为匹配的运行库、配置目录及框架程序集目录。真实测试生成并加载 `OwnedLifecycleFixture.dll`，不启动或附加消费应用。预期输出为 `real_mono_lifecycle_checks=19 failures=0`。详细结果见[验证范围](validation.md)，日志在脚本选择的构建目录中，不纳入版本控制。

## 仍需独立验收

- 字段访问活动租约只证明这些访问已退出，不能证明任意 native replacement 或 trampoline 已无执行者。
- NativeMethodHook 的退休队列已补线程恢复责任门槛，并覆盖恢复成功后的回收；仍未证明所有宿主线程都已退出任意 replacement 或 trampoline。Runtime/Session/票据路径保留清理所有者；直接 Provider 使用者须在析构前处理未完成的清理。
- 没有认证与第三方引擎同时修改同一目标的任意安装、移除及卸载顺序。
- 托管核心已与 RuntimeDetour 隔离，原 Provider 位于可选兼容程序集；尚未实现完整独立引擎。显式配置与迁移见[托管 Hook 边界](managed-hook-boundaries.md)。
- 全局诊断 Sink 注册仍使用裸指针。宿主需停止诊断生产并等待在途写入退出，再注销和销毁；设置空指针本身不是并发销毁屏障。
- 真实消费宿主、长期 GC 压力、多 Domain、动态卸载及其他系统仍未验收。
