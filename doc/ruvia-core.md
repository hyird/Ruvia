# `ruvia::core` 运行时 API 手册

`ruvia::core` 提供独立于 HTTP 的协程运行时。符号位于 `ruvia`，`detail` 不属于公开契约。声明以各节链接的安装头为准；取值、移动与错误分类见[全局公开 API 契约](api-contract.md)。

## 目录

- [1. 定位与接入](#1-定位与接入)
- [2. 运行模型与通用契约](#2-运行模型与通用契约)
- [3. 协程与任务](#3-协程与任务)
- [4. 事件循环与 Worker](#4-事件循环与-worker)
- [5. 生命周期标注、投递结果与可调用包装](#5-生命周期标注投递结果与可调用包装)
- [6. 取消、时长、定时与操作中断](#6-取消时长定时与操作中断)
- [7. Worker 等待与同步原语](#7-worker-等待与同步原语)
- [8. 阻塞卸载](#8-阻塞卸载)
- [9. 示例索引](#9-示例索引)

## 1. 定位与接入

### 1.1 职责边界

Core 管理 Worker、任务、取消、定时、同步与阻塞卸载。[Web](ruvia-web.md) 在其上提供服务器、路由、客户端与数据后端；[HTTP 编解码](ruvia-http.md) 不依赖 Core。

### 1.2 CMake 接入、依赖与公开编译定义

```cmake
find_package(ruvia REQUIRED COMPONENTS core)
target_link_libraries(my_tool PRIVATE ruvia::core)
```

目标传播 standalone Asio 和线程依赖，Windows 另链接 `ws2_32`、`mswsock`，使用静态 CRT。编译定义与工具链见 [README](README.md#21-cmake-选项与条件编译宏)。Sanitizer 不会自动切换分配器，须在最终目标上[显式选择系统分配器](README.md#22-在下游-cmake-项目中使用)。

### 1.3 最短接入

**自管线程池**：`worker_pool` 拥有 Worker 线程，`root_task` 在其他线程等待结果。

```cpp
#include "ruvia/worker_pool.h"
#include "ruvia/worker_timer.h"

ruvia::worker_pool pool({.worker_count_ = 2, .queue_capacity_ = 1024});
pool.start();

ruvia::worker_ref worker = pool.next_worker();
auto root = worker.submit([](ruvia::worker_ref w) -> ruvia::task<int> {
    (void)co_await ruvia::sleep_for(w, std::chrono::milliseconds(10));
    co_return 42;
}(worker)).take_value();

int answer = std::move(root).take_value();
pool.join();
```

**挂载外部 `io_context`**：调用方拥有 context 与线程，根任务结束时请求退役，`run()` 在退役与调用方自身工作完成后返回（原生 Asio 互操作经 `"ruvia/asio_bridge.h"` 引入）。

```cpp
#include "ruvia/asio_bridge.h"

ruvia::task<void> run(ruvia::worker_attachment& attachment) {
    // ... 业务协程 ...
    attachment.request_stop();
    co_return;
}

asio::io_context context(asio::config_from_concurrency_hint(ASIO_CONCURRENCY_HINT_UNSAFE_IO));
ruvia::worker_attachment attachment(context);
auto root = attachment.worker().submit(run(attachment)).take_value();
attachment.run();
std::move(root).take_value();
```

生命周期主链：

```mermaid
flowchart LR
    build["构造 worker_pool / worker_attachment"] --> start["start() / run()"]
    start --> admit["submit / post（有界准入）"]
    admit --> work["Worker 线程执行协程与回调"]
    work --> stop["request_stop()：关闭准入"]
    stop --> drain["排空根任务、on_stop 回调、defer_cleanup；取消定时器"]
    drain --> join["join() / run() 返回：句柄失效，首个失败重抛或交给失败出口"]
```

### 1.4 公开头总览

- 任务：[`task.h`](#api-task-h)、[`task_group.h`](#api-task-group-h)、[`asio_completion.h`](#api-asio-completion-h)、[`asio_bridge.h`](#api-asio-bridge-h)、[`capability_scope.h`](#api-capability-scope-h)、[`task_combinators.h`](#api-task-combinators-h)、[`value_or_task.h`](#api-value-or-task-h)
- Worker：[`root_task.h`](#api-root-task-h)、[`worker_pool.h`](#api-worker-pool-h)、[`worker_completion_node.h`](#api-worker-completion-node-h)、[`worker_ref.h`](#api-worker-ref-h)、[`worker_runtime.h`](#api-worker-runtime-h)、[`allocator.h`](#api-allocator-h)、[`failure_report.h`](#api-failure-report-h)
- 基础类型：[`lifetimebound.h`](#api-lifetimebound-h)、[`delivery_result.h`](#api-delivery-result-h)、[`move_only_function.h`](#api-move-only-function-h)、[`function_ref.h`](#api-function-ref-h)
- 取消与定时：[`stop_token.h`](#api-stop-token-h)、[`timeout_duration.h`](#api-timeout-duration-h)、[`operation_options.h`](#api-operation-options-h)、[`worker_timer.h`](#api-worker-timer-h)、[`worker_cancellation.h`](#api-worker-cancellation-h)、[`lane_lease.h`](#api-lane-lease-h)、[`operation_abort.h`](#api-operation-abort-h)
- 同步：[`wait_result.h`](#api-wait-result-h)、[`worker_signal.h`](#api-worker-signal-h)、[`pool_lease.h`](#api-pool-lease-h)、[`worker_wait.h`](#api-worker-wait-h)、[`suspend_race.h`](#api-suspend-race-h)、[`worker_channel.h`](#api-worker-channel-h)、[`process_signal.h`](#api-process-signal-h)、[`async_semaphore.h`](#api-async-semaphore-h)、[`async_event.h`](#api-async-event-h)、[`intrusive_list.h`](#api-intrusive-list-h)
- 阻塞卸载：[`blocking_pool_options.h`](#api-blocking-pool-options-h)、[`blocking_pool.h`](#api-blocking-pool-h)

## 2. 运行模型与通用契约

### 2.1 Worker 亲和与跨线程边界

```mermaid
flowchart LR
    other["任意线程"] -->|"post* / submit"| queue["Worker 有界准入队列"]
    other -->|"request_stop / defer_cleanup / defer_completion / enqueue_completion* / defer_resume（不受队列满拒绝）"| lane["Worker 完成与恢复通道"]
    queue --> worker["Worker 线程：独占 io_context，运行协程、定时器与回调"]
    lane --> worker
    worker -->|"run_blocking：只传自有数据"| pool["blocking_pool 线程"]
    pool -->|"结果交付，回到原 Worker 恢复"| worker
```

一个线程一次只能运行一个 Worker，否则抛 `std::logic_error`。`worker_ref` 可复制，不拥有 context。跨线程只传自有数据或不可变快照；阻塞和 CPU 密集工作交给 [`run_blocking`](#api-blocking-pool-h)，不可访问 Worker 局部状态。

**亲和检查发生在何时？**

- `task_group`、`capability_scope`、`worker_signal`、`pool_lease_scheduler` 可在其他线程构造；空端点抛 `std::invalid_argument`。
- 同步操作（派生子任务、绑定能力、通知、尝试取租约、注册定时与中断）在调用时检查。`task_group::join()` 和 `worker_signal::wait()` 在创建与启动时各查一次。其余绑定 Worker 的冷操作通常到 `co_await` 才检查。错线程抛 `std::logic_error`。
- 任务组的计数和停止控制、租约调度器的关闭和状态查询无锁且不检查线程，跨线程并发访问是数据竞争。不得在其他线程销毁非空作用域或归还租约。

- **跨线程安全入口**：`worker_ref` 的投递、提交、上报、清理、停机注册与延迟/侵入式完成方法、`stop_source::request_stop`、`async_semaphore` 的获取、查询与关闭、`async_event` 的发布、查询与创建等待、`blocking_pool::post`、`worker_pool::request_stop`、`worker_attachment::request_stop`、`process_signal_watcher::cancel()` 与析构，以及非 Worker 线程上的 `root_task::wait` / `wait_for` / `take_value`。
- **停止回调线程**：普通停止回调在请求停止的线程执行。操作 Worker 局部状态时，用 [`worker_cancellation_registration`](#api-worker-cancellation-h) 将回调限定在所属 Worker。

### 2.2 惰性任务与冷操作

调用协程只分配帧并存放参数；`co_await std::move(t)`、`submit`、`spawn` 或 Asio 实际发起时才运行。未启动可丢弃；仍挂在活跃[操作域](#api-capability-scope-h)的冷任务只能在绑定 Worker 析构。移动或销毁已启动未完成的任务会 `std::terminate()`。取消是协作式请求，仍须等任务退出。

**冷等待物**（两种 `join`、`value_or_task`、`yield`、睡眠、信号、槽位获取、事件及 `async_asio`）可具名后 `co_await op`，但不可取址：

- 未启动时丢弃不入队、不消耗通知或槽位，但信号和调度器已被借用。只有启动前可移动，事件和 Asio 等待物连冷态也不能移动。
- 首次进入 `await_ready()`（Asio 为 `await_suspend()`）即消耗机会。亲和检查失败不消耗通知、槽位或汇合权，但不能重试；重复启动或等待移后源抛 `std::logic_error`。
- 移动已尝试启动的等待物（含同步完成或检查失败）、再次移动移后源，或真正挂起后在进入 `await_resume()` 前析构，均会 `std::terminate()`。恢复已入队也不例外；`await_suspend()` 返回 `false` 不算挂起。

### 2.3 同线程延迟唤醒

通知、释放、关闭、取消和超时先确定结果，再经完成通道在等待者 Worker 的后续轮次恢复，不递归进入等待方。`task_group` 先延迟结算子任务并回收帧，最后再投递 `join`；外部循环已分离时，两种作用域汇合都可在最终退役轮次直接完成。

- **直接恢复例外**：`co_await task` 以对称转移启动子任务，子任务完成后直接恢复等待方。
- **无需挂起**：`await_ready()` 已能裁决的结果直接完成，不跳转轮次。组合等待物可在探测与交接之间推动其他操作；信号、租约和作用域汇合在登记续体前复核，期间已就绪则 `await_suspend()` 返回 `false`，不再投递恢复。
- **顺序与进展**：同一线程发出的 `defer_resume` 按请求顺序执行；不同线程之间无顺序。完成回调持续入队时，已排队的协程恢复仍能得到执行，不必等待完成队列清空。
- **运行义务**：事件循环在执行前被销毁时，已投递的恢复被丢弃、协程永不恢复；Worker 必须运行到其准入的全部操作完成。

### 2.4 输入拥有化与借用

协程按值参数随冷帧存活，引用参数与协程 lambda 的捕获只借用到任务结束。宜用无捕获 lambda，把输入作为按值参数传入。持有 `worker_ref` 不延长底层 context 寿命。借用的宿主、回调目标与状态位须地址稳定，具体释放点见各节。

### 2.5 错误模型

`post*`、`defer_completion` 投递的回调抛出异常时，Worker 关闭准入，尚未执行的队列回调只销毁不调用，失败送至池、挂载或运行时钩子。`blocking_pool::post` 的回调失败只以 `"blocking pool task"` [上报](#api-failure-report-h)，不停止池。两类队列及 `defer_cleanup` 均在锁外执行和原位销毁回调，执行后不再移动目标。

### 2.6 成功、错误、取消与回收

`ok()` 反映原始结果，不随负载移走而改变；是否还能取值看 `valid()` 或 `has_value()`。任务异常在消费点重抛；放弃根任务不取消执行，无人消费的失败转交失败出口。停止与回收是两件事：已准入任务、结果析构产生的清理和停机回调都可能延长退役。

### 2.7 超时与取消输入

`operation_options` 的相对上限从启动算，非正值抛 `std::invalid_argument`。绝对截止期允许已过期；嵌套操作传 `{.timeout_ = deadline.timeout()}` 共用截止期，避免重置预算。睡眠时长是目标而非上限，非正值无需等待。

- **已取消 / 已过期**：已过期的绝对截止期不是错误。等待已有可交付结果时仍优先交付，无结果才以 `cancelled` / `timed_out` 结束；准入型操作 `async_semaphore::acquire` 与 `run_blocking` 则在发放许可或投递工作前检查启动时已请求的取消与已过期的截止期，拒绝新工作。

### 2.8 内存与分配器

- **全局接管**：非 Windows 以 `WHOLE_ARCHIVE` 链接启用 `override` 的 `mimalloc-static`，接管 `malloc` / `free` 与全局 `new` / `delete`；Windows 保持静态 CRT 与普通 mimalloc 依赖，并默认以 `WHOLE_ARCHIVE` 链接 `ruvia::detail_core_allocator_mimalloc`（包含 `<mimalloc-new-delete.h>`）全局接管 `new` / `delete`。两端均不得叠加另一套全局分配器替换。
- **Linux triplet**：`x64-linux` 与 `x64-linux-musl` 为 mimalloc 设置 `-DMI_NO_THP=ON`；`x64-linux-musl` 另设 `-DMI_LIBC_MUSL=ON`。
- **内存回收**：通过 [`configure_allocator_purge()`](#api-allocator-h) 调整 mimalloc 回收参数。空闲 Worker 可在自身线程调用 `collect_thread_heap()`。

普通 `task` 的控制状态内嵌于帧，只有挂入活跃操作域才另分配节点。帧分配失败在返回任务前抛 `std::bad_alloc`。无 Worker 级帧缓存；选用系统分配器也适用于 Core 内部存储。

## 3. 协程与任务

<a id="api-task-h"></a>
### 3.1 `task.h`

[源码](../ruvia-core/include/ruvia/task.h)

`task<T>` 是单指针大小的唯一所有者，`T` 可为 `void`，不能是引用。移后源可再移动、析构，但等待、派生、挂接或以 Asio 发起空任务均抛 `std::logic_error`。作用域清理冷帧时，从参数析构中重入移动该任务会 `std::terminate()`。

`task_awaiter` 在交接前复核 Worker 和作用域，过期或重复等待抛 `std::logic_error`。`co_return` 直接在 promise 内构造结果，构造失败记为任务失败；提取时的移动异常直接传播。`await_resume()` 返回结果或传播异常时即回收已完成的帧，不等具名等待物析构。支持过对齐结果；GCC 13/14 可能错位帧内过对齐局部量，应为它们单独分配存储。

<a id="api-task-group-h"></a>
### 3.2 `task_group.h`

[源码](../ruvia-core/include/ruvia/task_group.h)

- `spawn` 接管前校验任务、作用域和线程，失败抛 `std::logic_error` 且不移走任务。成功则在当前栈立即执行到首次挂起；计数包括准入中的子任务。须自行把 `token()` 传给子任务。
- 创建 `join()` 不关闭 `spawn`。首次成功启动汇合才关闭准入并独占汇合权；即使同步就绪也要走到 `await_resume()`，此后不可再汇合。等所有子任务退役后重抛首个失败。
- **失败策略**：首个子任务失败使作用域自动 `request_stop()`；之后与其不等价（见 [`equivalent_failures`](#api-failure-report-h)）的失败以 `"additional task scope child"` 上报，等价失败被合并。
- Worker 和组须活到汇合完成。有活跃子任务或未完成的汇合时析构组会 `std::terminate()`；全部退役但未汇合的首个失败以 `"task_group child"` 上报。

<a id="api-asio-completion-h"></a>
### 3.3 `asio_completion.h`

[源码](../ruvia-core/include/ruvia/asio_completion.h)

此头不依赖 Asio。`asio_completion<T>` 即使带错误码也保留非 `void` 的部分进度（如已传输字节数）。移动或 `take_value()` 成功即销毁源负载，再次访问抛 `std::logic_error`，再移动只传错误码。移动抛出时源仍持有负载，内容取决于 `T` 的移动语义，可检查后重试。

<a id="api-asio-bridge-h"></a>
### 3.4 `asio_bridge.h`

[源码](../ruvia-core/include/ruvia/asio_bridge.h)

**从 Ruvia 等待 Asio**。`async_asio` 向发起函数交付仅移动的单次处理器，接收 `(std::error_code[, result])`，返回 [`asio_completion`](#api-asio-completion-h)。`await_suspend()` 首次启动时遇空发起函数抛 `std::invalid_argument`，重复启动、亲和检查失败或执行器失效抛 `std::logic_error`，均不发起；同步完成不挂起。发起中销毁等待物也会 `std::terminate()`。

- 未绑定时，挂起后在处理器调用线程内联恢复。绑定时，处理器关联 `asio_executor(worker)`，由 `defer_resume` 回到该 Worker；届时上下文已分离会 `std::terminate()`。
- 处理器未经调用即销毁，等待方抛 `asio_abandoned_completion`；构造结果失败原样重抛。结果构造期间可销毁处理器并复用其存储，不改变本次等待的恢复目标。调用已移走或用过的处理器会 `std::terminate()`。发起函数若抛出，处理器必须在展开中未经调用而销毁；已调用或仍被队列持有都会 `std::terminate()`。

**从 Asio 启动任务**。`async_start` 在实际发起线程内联启动，`deferred` 构造时不启动。绑定操作域的任务须在所属 Worker 创建并发起；接管前亲和失败不移走任务。空或失效任务抛 `std::logic_error`，不调用处理器。

- 启动所在 Worker 保活至提取结果和回收帧。操作状态使用处理器的关联分配器；持有关联执行器工作守卫，即使同步完成也经该执行器 `asio::post`，先释放帧和操作状态，再调用处理器。
- `task_completion_result<T>` 依次表示值、`std::exception_ptr`（`void` 仅传异常指针）。交付前移动失败也进结果。若 `T` 移动可能抛出，用 `as_awaitable` 从等待处重抛，避免 `async_start` 配 `asio::use_awaitable` 时在 Asio 处理器内移动失败。

**挂载外部循环**（[示例](#13-最短接入)）。每个 context 只允许一个 `worker_attachment`，重复挂载或队列容量不在 `[1, SIZE_MAX / 2]` 抛 `std::invalid_argument`。`blocking_pool_` 给选项则自建池（默认一线程），给指针则借用到挂载结束，`nullptr` 禁用。

- `attachment.run()` 安装 Worker 身份；直接 `run()` / `poll()` 须在驱动线程全程持有 `worker_runner_guard`，否则普通 Asio 回调不能识别当前 Worker。允许同 Worker 嵌套，退出恢复此前仍有效的身份。空或分离后运行、安装守卫、取 `asio_context` / `asio_executor` 均抛 `std::logic_error`；排空期间仍可取后两者。
- 移后源 `worker()` 返回无效端点，析构和停机无操作。正常析构等同 `request_stop()`；回调可销毁挂载，但调用方的 context 须活过挂载、驱动和全部 I/O。挂载保活循环直至退役，不停止、重启或 join 外部循环，也不取消无关工作。
- 若旧挂载已退役，同一 `io_context` 可在原 `run()` 返回前重新挂载。此时原生 Asio 处理器抛出异常，`run()` 请求停止当前挂载的 Worker，而非已退役的 Worker，并向调用方传播异常。
- **提前销毁 context**：只有在没有已启动未完成的任务或停机回调、已准入的侵入式完成/恢复或延迟清理时才合法。此时同步分离 Worker，再交付定时器取消通知，未启动的停机回调不再执行。仍有上述在途工作时把 `std::logic_error` 报告给无主诊断并 `std::terminate()`。
- **失败交付**：先请求挂载停止，再在报告线程上于运行时锁外同步调用；通常是 context 线程，但 `report_failure()` 或放弃已完成根任务可在其他线程报告；调用可能并发或重入，接收器负责自身同步。
- **失败接收器寿命**：接收器可销毁挂载或 `worker_ref` 句柄；目标在调用期间存活，并保留到最后一个挂载状态持有者释放；借用捕获须覆盖该寿命，禁止捕获拥有型挂载形成环；全部持有者消失后的迟到失败回落默认诊断。
- `failure_` 为空时用 `report_unhandled_failure`；含处理器的具名选项须移动传入。

<a id="api-capability-scope-h"></a>
### 3.5 `capability_scope.h`

[源码](../ruvia-core/include/ruvia/capability_scope.h)

`capability_scope` 跟踪宿主签发的冷任务与借用能力，不负责调度子任务。`attach(std::move(task))` 先校验 Worker 和任务状态；Worker 不匹配、任务为空、已绑定或已启动时抛 `std::logic_error`，不接管源任务。挂到已关闭域，或域封闭时任务仍冷，帧立即销毁，只留下可跨线程析构的失效句柄；等待它抛 `std::logic_error("capability operation scope has expired")`。

- `close()` 要求没有运行中操作，可从冷帧清理重入。`seal()` 先关闭准入，连清理回调也不能再启动同域冷任务，已启动者和能力链接保留到结束。
- `close_and_join()` 在等待时才检查线程、独占汇合权并 `seal()`；等操作和能力清理全部退役。首次 `await_resume()` 前重复启动汇合抛 `std::logic_error`，此后新建汇合幂等完成。
- 析构自动关闭。空域可在异线程关闭或封闭；异线程关闭非空域、仍有运行操作时 `close()`、运行或退役中析构、取得汇合权却未观察完成就析构，均会 `std::terminate()`。

`capability_link` 和类型安全的 `capability_registration` 零分配借用宿主，登记节点应声明在负载成员之后，确保先摘链。关闭或退役时在绑定 Worker 至多调用一次 `noexcept` 过期成员；主动析构节点仅摘链。绑定已关闭域保持非活跃，不调用清理。

活跃时重复绑定、未绑定或过期时访问 `scope()`、`require_active()` 或登记的 `attach()` 抛 `std::logic_error`。宿主复制或移动须显式重绑新地址，移动后源可重新绑定。仍在链上时异线程重绑或析构会 `std::terminate()`。

<a id="api-task-combinators-h"></a>
### 3.6 `task_combinators.h`

[源码](../ruvia-core/include/ruvia/task_combinators.h)

`run_task_group` 的主体或错误处理器、`when_any` 的任一工厂、`sync_wait` 的工厂为空时，在执行用户工作前抛 `std::invalid_argument`。直接传给 `sync_wait` 的冷任务若仍绑定活跃作用域，则抛 `std::logic_error`，不接管源任务。

- `run_task_group` 调用 `body(task_group&)`，主体失败时调用 `on_error()` 并请求停止；所有出口先等子任务退出再传播失败。主体在其他线程结束时，先回到所属 Worker 再处理错误与汇合。
- `when_all` 在接管任务前检查所有输入的作用域归属。任一任务绑定到其他 Worker 的活跃作用域时，同步抛 `std::logic_error`，调用方保留全部原任务。成功时按输入顺序返回元组，`void` 用 `std::monostate`，全为 `void` 则直接返回 `task<void>`。
- `when_any` 给工厂同一个停止令牌，按所属 Worker 收到结果的顺序裁决，异线程结束的分支先投递回来。首个结果按输入下标存入 `variant`（`void` 同上），移动结果时重入完成的分支不能抢占。成功、子任务失败或存结果失败都会请求其余任务停止并等待退出。落后分支的非取消异常和已有结果后额外的派生或汇合异常均上报。
- `sync_wait` 禁止在 Worker 调用（`std::logic_error`）。终止钩子仍在 Worker 线程上运行，即使端点已脱离，也不能调用 `sync_wait` 或阻塞等待根任务。临时池的零线程配置表示一个 Worker，在 0 号上执行工厂返回或直接传入的冷任务，等池退出再交付。任务与池汇合都失败时保留任务异常，以 `"sync_wait pool join"` 上报后者。

**`call_on`** 在目标端执行同步或异步函数，调用端接收结果或异常。无效端点或空函数同步抛 `std::invalid_argument`。同 Worker 不排队；即使异步函数在其他线程完成，结果或异常也交回调用 Worker。有界调用先注册等待；同步函数不能被抢占，但执行期间取消或到期会阻止成功交付。

- **准入**：`call_on` 的期限从冷任务启动时起算，包含排队和等待。跨 Worker 调用先预留目标队列槽，再在调用方注册等待、准备作业，全部成功后才投递。队列满不准备作业；注册或构造失败释放预留，异常交还调用方。`fn` 开始前任一端停机、调用取消或到期，均不调用 `fn`。超时、取消或停机、队列满分别抛出错误码为 `timed_out`、`operation_canceled`、`resource_unavailable_try_again` 的 `std::system_error`。
- **退役**：停止等待不会撤销已经开始的工作。即使调用方已退出，目标 Worker 仍保持执行上下文附着，直至已启动的协程完成并在目标 Worker 上销毁。回调须持有其使用的数据；停机不会强制销毁挂起帧。

```cpp
#include <variant>
#include "ruvia/task_combinators.h"

int first_value() {
    return ruvia::sync_wait([](ruvia::worker_ref worker) -> ruvia::task<int> {
        auto value = co_await ruvia::when_any(worker,
            [](ruvia::stop_token) -> ruvia::task<int> { co_return 7; },
            [](ruvia::stop_token stop) -> ruvia::task<int> { co_return stop.stop_requested() ? 0 : 8; });
        const int first = std::visit([](int v) { return v; }, value);
        const auto result = co_await ruvia::call_on(worker, worker, [first] { return first * 2; });
        co_return result;
    });
}
```

<a id="api-value-or-task-h"></a>
### 3.7 `value_or_task.h`

[源码](../ruvia-core/include/ruvia/value_or_task.h)

`value_or_task<T>` 是[单次等待物](#22-惰性任务与冷操作)，不能交给 `spawn` 或 `submit`。`ready()` 只表示持有未消费的立即结果，不表示成功。立即路径不挂起、不分配帧（`void` 默认已完成）；任务路径保留原约束并对称转移。移动负载抛出也消耗源；任务失败或提取异常均传播并退役结果。

## 4. 事件循环与 Worker

<a id="api-root-task-h"></a>
### 4.1 `root_task.h`

[源码](../ruvia-core/include/ruvia/root_task.h)

`submit` 接受时返回 `root_task`，拒绝时[退回冷任务](#api-delivery-result-h)。已接受却因停机或队列销毁未能启动，根任务以 `worker_submit_rejected(post_status::stopping)` 失败。

- `wait()` / `wait_for()` 禁止在任何 Worker 上调用；`take_value()` 在 Worker 上只能取已就绪结果，否则抛 `std::logic_error`。相对上限自调用计，已过截止期只查当前状态。移后或已消费的句柄不再就绪，等待和取值均抛 `std::logic_error`。
- 取值先从句柄分离已就绪的状态，再在锁外移动结果。移动期间可重入替换或销毁原句柄，不影响本次取值。移动赋值先接管再退役旧状态。放弃句柄不销毁挂起帧；未观察失败交给 Worker，循环独占结果在退役前销毁，析构可再提交清理。

**`worker_stop_registration` 控制 [`on_stop`](#api-worker-ref-h) 回调是否启动。** `reset()` 或析构可撤回已排队但还没进入 `fn()` 的回调。进入后既不取消也不等待，捕获保留到异步清理完成。取消、完成、端点分离或移后 `registered()` 为假。移动赋值先接管新注册，旧捕获析构中重入写入的注册最终生效。

<a id="api-worker-pool-h"></a>
### 4.2 `worker_pool.h`

[源码](../ruvia-core/include/ruvia/worker_pool.h)

`worker_count_ == 0` 按硬件并发数选择，至少一个。每个 Worker 单独限流，容量须在 `[1, SIZE_MAX / 2]`，否则抛 `std::invalid_argument`。`blocking_pool_` 给选项时所有 Worker 共享一个自建池（默认一线程），给指针则借用到池销毁，`nullptr` 禁用。

- `worker(i)` 越界抛 `std::out_of_range`。`next_worker()` 原子轮转；`worker_for` 对数量取模，字符串先按跨平台一致的 64 位 FNV-1a 散列，与 [Web](ruvia-web.md#api-app-h) 共用。
- 启动前即可 `submit`。`start()` 启动线程但不等就绪，重复启动抛 `std::logic_error`，创建线程失败则停止并汇合后重抛。`request_stop()` 只关闭准入，不等待。
- `join()` 请求停机并等清理完成；启动前调用也会开临时线程排空并运行停机回调。成员 Worker、自有阻塞池线程、持有成员投递预留、正在派发停机通知或从本次汇合诊断重入时，等待前抛 `std::logic_error`，不消费失败。析构自动停机汇合，同类依赖冲突会 `std::terminate()`。
- 任一成员失败使全池停止。全部线程退出后关闭失败准入，按 Worker 索引重抛首个失败一次，其余按 [`worker_group`](#api-worker-runtime-h) 规则汇总。汇合后端点失效；未观察的首个失败在析构时以 `"worker pool"` 上报。

<a id="api-worker-completion-node-h"></a>
### 4.3 `worker_completion_node.h`

[源码](../ruvia-core/include/ruvia/worker_completion_node.h)

调用方保持侵入式节点地址稳定，直到 `enqueue_completion` 返回 `false` 或 Worker 调用 `run_(&node)`。链指针由派发器维护；`run_` 抛出按 [Worker 失败](#25-错误模型)处理。

<a id="api-worker-ref-h"></a>
### 4.4 `worker_ref.h`

[源码](../ruvia-core/include/ruvia/worker_ref.h)

`current()` 在非 Worker 线程返回空端点。Worker ID 在进程内从 1 唯一分配，空、移后或已分离为 0。`valid()` 仅表示上下文仍附着，排空期间可有效但不再 `accepting()`。`blocking_pool()` 只借用，无池或无效时返回空指针，跨线程须同步池退役。`yield` 在当前 Worker 让出一轮。

**有界准入**。`queue_full` 或 `stopping`（含无效端点）拒绝新工作。`accepted` 不保证执行；分离时未执行回调连同输入销毁。投递期间固定端点，工厂重入清空句柄也安全。

- `submit` 先拒绝空任务（`std::logic_error`），取得退役保护和槽位后才分配状态，拒绝时不分配。活跃操作域的任务须在所属 Worker 提交且只能由它接收；接管前亲和错误不移走任务。过期任务仍可获准，到后续启动轮次才将 `std::logic_error` 存入根任务。
- `post_factory` 同步借用工厂，预留成功才在调用线程执行。抛出或产出空回调（`std::invalid_argument`）释放预留。`post_payload` 也只在获准后包装；它与 `post` 拒绝时分别退回原负载、原回调。空工厂或 `post` 空回调在准入前就抛 `std::invalid_argument`。

**绕过容量限制的通道**。完成与恢复均[延迟执行](#23-同线程延迟唤醒)。`defer_cleanup` 和 `defer_completion` 即使端点无效也先拒绝空回调（`std::invalid_argument`）。

| 入口 | 退役边界 |
| --- | --- |
| `defer_cleanup` | 先取退役保护，失败返回 `false`，不移动或复制输入；成功则回调和输入均在分离前退役。 |
| `defer_completion` | 服务已准入操作，不另取清理保护。先登记在途再移动，移动重入停机仍等交付；空或已分离返回 `false`，在调用线程销毁回调。 |
| `enqueue_completion` | [侵入式零分配](#api-worker-completion-node-h)。空或分离返回 `false`；非空端点遇空 `run_` 会 `std::terminate()`。`_or_terminate` 版连拒绝也终止。 |
| `defer_resume` | 空续体、空或已分离端点、恢复队列分配失败均 `std::terminate()`。 |

**停机通知：异步清理与同步观察**

- `on_stop` 先构造回调，再依次检查端点无效（`std::logic_error`）、空回调（`std::invalid_argument`）、停止接收（`std::runtime_error`）。停机后在 Worker 后续轮次调用，退役等待返回的任务完成。发起或执行失败不跳过其他回调。[撤回](#api-root-task-h)时在监听锁外移动、销毁目标，可重入请求停止。
- `register_shutdown` 只弱持有共享所有者；`worker_shutdown_registration` 须作为首个成员，保证最后摘链，可跨线程析构。空所有者或成员指针优先抛 `std::invalid_argument`，重复登记抛 `std::logic_error`，空端点或停止接收返回 `false`。
- 首次触发停止的线程在锁外按登记顺序通知仍存活的观察者，先全部 `worker_stopping()`，再全部 `worker_stopping_complete()`，两阶段各至多一次且不可抛。线程未必是 Worker，不得在通知栈上汇合所属运行时、组或池；强制分离只摘链不通知。

`report_failure` 忽略空异常，无效端点转无主上报。

- **失败出口（`report_failure`）**：`report_failure`、被放弃根任务的失败与失败的停机回调都进入同一 Worker 失败出口。挂载 Worker 请求退役并调用 `failure_`；受管 Worker 使所属 `worker_runtime` 失败并停止所在组；同一 Worker 首个失败之外的等价失败不重复上报，不等价失败以 `"additional worker failure"` 上报。独立运行时 `join()` 完成或所在组开始汇总失败后，迟到的失败立即以 `"worker failure after retirement"` 上报，不再调用运行时钩子或改变汇合结果。

<a id="api-worker-runtime-h"></a>
### 4.5 `worker_runtime.h`

[源码](../ruvia-core/include/ruvia/worker_runtime.h)

- **Linux 线程栈**：`worker_runtime`（含未启动时新建的清理线程）和 [`blocking_pool`](#api-blocking-pool-h) 创建线程时显式请求 8 MiB 栈，不依赖应用的链接选项。不改变 [`worker_attachment`](#api-asio-bridge-h) 借用的宿主线程。

运行时借用阻塞池，队列限制同 [`worker_pool`](#api-worker-pool-h)。`single_owner` 要求只在拥有线程访问 I/O 对象；`synchronized` 使用 Asio 默认并发提示，未知策略抛 `std::invalid_argument`。

**启动与服务**。发布或启停前只能 `configure` 一次，移动钩子时可重入 `observe_failure()`。`start()` 在提前停机时返回 `false`；启动线程调用 `startup_`，由拥有者 `mark_ready()`。就绪后 `request_serve()` 在拥有线程调用 `serve_`，返回才发布服务态。重复配置或启动、未就绪请求服务、未启动就等待、拥有线程等待未完成阶段均抛 `std::logic_error`。阶段等待遇提前停止返回 `false`，遇失败重抛。

**停机顺序**（收尾钩子不可抛）：

1. `request_stop()` 中止待定阶段并派发[两轮通知](#api-worker-ref-h)。每次返回前均已关闭准入，重复或重入不等胜出派发结束。
2. 已接收的投递、控制、根任务、停机回调和清理排空后，拥有线程调用 `stop_admission_`。若自定义，须在外部生产者静默后调用 `finalize()`；缺省自动执行。
3. `finalize()` 请求停止且只生效一次，提前调用或重入不会越过排空或钩子返回。拥有线程执行 `finalize_` 并释放工作守卫，不停止 context；目标移动和析构可重入。
4. I/O 和完成处理器排空、端点分离后执行 `shutdown_`。此时仍 `is_current()`，但不再 `valid()`。线程亲和性只用于本地清理，不能再启动依赖该端点恢复的等待、定时器或子任务。

`post_control` 仅在运行且准入开放时接受。拒绝不移走回调，成功先预留再移动，移动时触发停机不撤销。捕获在 `stop_admission_` 前退役；接受空回调会 `std::terminate()`，执行异常使运行时失败。

**失败与汇合**。`fail` 仅首个有效失败返回 `true`、唤醒阶段等待者并停机；空异常、已汇合或组已开始汇总均返回 `false`。`failure_` 在报告线程锁外同步执行一次，捕获保活到返回。配置该钩子或 `observe_failure()` 即接管上报责任，重复观察返回同一异常。

- `join()` 是线程屏障，不重抛运行失败。并发调用共享屏障；启动前停机会先等外部派发，再在拥有线程排空。拥有线程、停机派发栈（含通知组）、持有投递预留时调用抛 `std::logic_error`。即使已解除 Worker 绑定，在该线程的 `thread_local` 析构中也不能汇合自身或所属组。析构请求停止并汇合，依赖冲突则 `std::terminate()`，未观察失败以 `"worker runtime"` 上报。
- `async_join` 创建时固定目标并复制调用端，不延长宿主寿命。启动检查调用端亲和；原目标已析构视为完成，否则检查相同依赖。请求停机后交给共享后台线程汇合，释放保活状态再经调用端恢复，允许与同步汇合及随后析构并发。
- `async_join` 的目标在停机通知、失败回调、线程退出或发布唤醒期间反向 `join()` 等待方会形成循环依赖，抛 `std::logic_error`。即使回调由其他线程触发也受此限制。后台汇合线程启动失败时，等待方收到异常，之后可重试。

**`worker_group`** 借用成员，析构只移除并同步观察，须显式汇合。除停机请求及其查询外由同一生命周期线程操作。

- 启停前只能添加未失败、不属于任何组的冷成员。`launch()` 只启动，建线程失败先停机汇合再重抛；`start()` 还等全部就绪，成功后才能 `serve()`。两种启动互斥且各阶段限一次，违例抛 `std::logic_error`。
- 成员失败停止全组并唤醒等待者，阶段调用重抛原异常；成员独立提前停止抛 `std::runtime_error`，组主动停止则返回 `false`，返回前关闭全体准入。生命周期线程在同步停机通知中调用尚未执行的合法阶段时，不等待本次通知返回。
- 组主动停机时，先中止全组阶段等待并关闭全部成员的准入，再通知成员的停机观察者。观察者可重入请求组停机，不会递归触发下一成员的通知。若另一 Worker 正在异步汇合本批尚未完成停机通知的成员，观察者同步汇合该 Worker 会抛 `std::logic_error`，避免互等。
- `join()` 在成员 Worker、成员失败回调、持有预留、派发停机通知或当前汇合线程重入时，不请求停止，抛 `std::logic_error`。否则停止并等待全部成员退出，关闭全组失败准入，再等待已接收的失败回调结束。返回指定 `primary` 或登记顺序首个失败。其余以 `"additional worker"` 上报，等价失败合并计数；重复汇合返回首次结果，不重复诊断。

<a id="api-allocator-h"></a>
### 4.6 `allocator.h`

[源码](../ruvia-core/include/ruvia/allocator.h)

`configure_allocator_purge` 只改指定的回收延迟（毫秒）、共享区域延迟倍数和释放时页面回收策略。`collect_thread_heap` 收集调用线程的堆，`force` 还清理共享区域可回收范围，不影响存活分配。系统分配器下两者均无操作。

<a id="api-failure-report-h"></a>
### 4.7 `failure_report.h`

[源码](../ruvia-core/include/ruvia/failure_report.h)

- `equivalent_failures` 认同一异常对象，或动态类型与 `what()` 均相同的 `std::exception`；空只等于空。`is_cancellation_error` 识别标准库、Asio、Winsock 取消码及对应系统异常，也识别因取消、Worker 或池停止产生的 `blocking_operation_rejected`。
- Windows 系统类别（含 Asio）经 `FormatMessageW` 转 UTF-8，无消息用 `<category>:<value>`；`system_error_text` 替换相应消息后缀，其余沿用 `what()`。非标准异常写作 `unknown exception`。
- `report_unhandled_failure` 用于无人接收或重抛的失败。空异常或零次忽略，多次追加 ` (x<occurrences>)`。默认向 stderr 写 `ruvia: <context> failed: <what>`，ASCII 控制字节转义为 `\xhh`，每秒最多 20 行，下一行附 ` (+<n> suppressed)`；写入失败无备用出口。
- `set_unhandled_failure_sink` 无锁替换进程级出口并返回旧值，`nullptr` 恢复默认。自定义出口可由任意报告线程并发调用，不得抛出；收到未转义、无前缀、不限流的上下文和描述（含次数，分配失败可省略次数）。两个视图只在回调期间有效。

## 5. 生命周期标注、投递结果与可调用包装

<a id="api-lifetimebound-h"></a>
### 5.1 `lifetimebound.h`

[源码](../ruvia-core/include/ruvia/lifetimebound.h)

`RUVIA_LIFETIMEBOUND` 让编译器诊断返回值借用；`RUVIA_LIFETIME_CAPTURE_BY_THIS` 标记 `bind`、`add` 等把引用存入自身的操作。保留预定义宏，不支持时展开为空，不延长寿命。

<a id="api-delivery-result-h"></a>
### 5.2 `delivery_result.h`

[源码](../ruvia-core/include/ruvia/delivery_result.h)

`delivery_result` 区分接受值与被拒负载。`rejected()` 在接受或负载已消费时为空，取错分支或重复提取抛 `std::logic_error`。移动、`take_value()` 或 `take_rejected()` 成功立即销毁源负载；移动抛出则源仍持有负载，内容由其移动语义决定，可检查后重试。结果不可重赋，替换时用新变量或 `optional::emplace`。

<a id="api-move-only-function-h"></a>
### 5.3 `move_only_function.h`

[源码](../ruvia-core/include/ruvia/move_only_function.h)

`move_only_function` 要求目标可按对应的左值和右值调用。与 `function_ref` 共用签名规则：参数与返回类型相同，只可保留或去掉 `const`、`noexcept`。跨兼容签名移动直接转移目标，不二次包装或分配。`void` 可丢弃返回值；调用空包装或空视图会 `std::terminate()`。

- 空函数、成员指针、空可调用包装及递归引用它们的 `reference_wrapper` 均产生空包装。赋值先提交新目标，再独立销毁旧目标，即使源由旧目标拥有也安全；析构中重入赋值最终生效。
- **内联存储**：目标 `sizeof <= 3 * sizeof(void*)`、对齐不超过 `alignof(std::max_align_t)` 且可 `noexcept` 移动构造时内联存放，否则在堆上分配。
- **`const` / `noexcept` 语义**：严格传递签名上的 `const` 与 `noexcept` 限定；在 `const` 签名下对同一包装并发调用须由目标自行同步。
- **引用结果**：返回引用的签名只接受直接返回兼容引用的目标（允许增加 cv 限定与派生到基类转换），不从返回值或转换临时量生成引用。需要自定义引用转换（含按值返回 `std::reference_wrapper`）时，用显式 `-> T&` / `-> const T&` 的适配 lambda 返回实际存活对象；包装不延长其寿命。

<a id="api-function-ref-h"></a>
### 5.4 `function_ref.h`

[源码](../ruvia-core/include/ruvia/function_ref.h)

视图占两个指针，平凡可复制，零分配借用左值对象、自由函数或拥有型包装。可变签名的拥有者须为非常量左值，视图也不能带 `const`；`const` 签名拥有者可供两种视图借用。成员绑定如 `function_ref<void() noexcept>::from_member<&reader::cancel>(input)`，目标须活过视图。

- **拥有型包装的借用**：包装须活过视图；从非空包装取得的视图调用包装当前的目标。清空包装不会清空视图，但在重新赋值前调用它会 `std::terminate()`；从空包装取得的视图始终为空。
- `from_function<fn>()` 在编译期检查调用签名：函数指针不得为空，可调用对象须能以 `const` 左值调用。
- 相等按目标和跳板指针逐项比较。`from_raw` 遇空跳板将目标也归空，所有空视图相等。`from_function<fn>()` 不存储目标地址，跳板非空，与直接用 `&fn` 构造的视图不相等。

## 6. 取消、时长、定时与操作中断

<a id="api-stop-token-h"></a>
### 6.1 `stop_token.h`

[源码](../ruvia-core/include/ruvia/stop_token.h)

`stop_source` 首次 `token()` 才分配共享状态，可能抛 `std::bad_alloc`。任意线程可请求停止，只有首次返回 `true`；回调在请求线程返回前执行，可销毁源。源未停止就退役时，已有令牌仍有状态但不可取消；默认或移后令牌无状态。同一状态的令牌相等。

**登记与撤销**。`register_callback` 固定状态后才移动目标或退役旧注册，期间可以销毁令牌宿主。回调须 `noexcept`，至多执行一次。空目标或不可取消的令牌不登记；源在构造回调期间未停止就退役则返回前释放目标，已停止则返回前同步执行。

- `stop_registration` 内嵌节点。摘链即 `!registered()`，不代表回调已退出。`reset()` 撤销进行中的登记，等待其他线程此前摘链的调用，即使槽位已复用。自注销不等自己或已被替换的调用。析构也注销，但旧目标析构不可再往其中挂新回调。
- 移出旧目标或销毁移后源时，同线程重绑活令牌延至槽位可复用。暂存时未登记，可覆盖或撤销。已停止令牌仍同步调用；暂存期间停止则提交时调用。若外线程先撤销登记或取得旧回调退役权，暂存重绑随之取消，即使令牌已停止。

**多源取消**。`stop_group group{a.token(), b.token()}` 也可嵌套。组间同步转发取消不随嵌套深度增加调用栈，也不分配内存。组须活到使用令牌的操作完成或汇合，副本不延长父注册寿命。析构先注销父回调并等外线程退出，再退役自身源；回调可自注销或销毁正在转发的组。

- **透传**：0 或 1 个不同的可取消父源，或**传入多个父令牌但构造时任一父令牌已 `stop_requested()`** 时，直接透传该令牌、零堆分配且不注册父回调。
- **组合**：多个父源共享一个下游状态，重复源与嵌套源只触发每个下游回调一次；前两个父注册内嵌，更多父注册按实际数量分配。

<a id="api-timeout-duration-h"></a>
### 6.2 `timeout_duration.h`

[源码](../ruvia-core/include/ruvia/timeout_duration.h)

`timeout_duration` 接受有单位的整数、浮点 chrono 时长（不含 `bool` 与字符类型），保留 `steady_clock` tick，允许非正值，策略由使用方决定。未配置用 `std::nullopt`。与 chrono 比较或读计数须先 `.value()`。

`saturating_duration_cast` 从原计数直接转换到有符号整数 tick。双方周期各自合法即可，换算比本身可超出 `std::ratio` 表示范围。

- **整数换算**：不宽于 `uintmax_t` 的整数计数按有理周期精确换算，正小数 tick 向上取整，负数向零截断，越界饱和。
- **浮点换算**：计数为整数且绝对值可用 `uintmax_t` 表示时，与整数输入一样精确换算，避免取整前丢失余数。其他计数经 `long double` 换算，乘法可能溢出时提前饱和。NaN 为零，无穷饱和；正值换算下溢时保留一个目标 tick。支持 C++20 常量求值。
- `deadline_after` 遇非正延迟返回起点，正值向上取整，只有相加越界才饱和；`ceil_milliseconds` 非正归零，正值向上取整并饱和。

<a id="api-operation-options-h"></a>
### 6.3 `operation_options.h`

[源码](../ruvia-core/include/ruvia/operation_options.h)

`operation_timeout` 区分相对上限（如 `{.timeout_ = 1.5s}`）与绝对截止期，形态与值都相同才相等。相对时长至少一个 tick；非正或 NaN 抛 `std::invalid_argument`，`try_from_value` 则返回 `std::nullopt`。

- `override_operation_options` 只收紧预算。两个相对值取较短者；涉及绝对值则以合并时刻解析，取较早截止期。显式有状态的令牌替换原令牌，否则继承；[出站客户端](ruvia-web.md#api-http-client-h) 相同。
- 累加取消源用 `linked_operation_options`，上限不变，父令牌按 [`stop_group`](#api-stop-token-h) 组合。`options()` 借用内部选项，链接对象须地址稳定并活到全部操作完成。
- `operation_deadline` 在启动时解析绝对截止期。`remaining()` 无上限为空，过期为零，正余量向上取整到毫秒并饱和。`constrained_by` 取当前期限与新上限中较早者；用 `timeout()` [传递预算](#27-超时与取消输入)。

<a id="api-worker-timer-h"></a>
### 6.4 `worker_timer.h`

[源码](../ruvia-core/include/ruvia/worker_timer.h)

**登记**。`worker_timer_registration::schedule` 依次检查空回调、默认空端点（`std::invalid_argument`）、错 Worker 或上下文已分离、重入或仍在等待触发（`std::logic_error`）。若队列已停，包括移入回调时停止，返回 `false`，不保留或调用回调。成功后弱引用派发器，回调在 Worker 上至多执行一次，不得抛出。

| 操作 | Worker 认领回调前的效果 |
| --- | --- |
| 注册 `cancel()` 或析构 | 静默撤回，包括跨线程句柄请求的通知。当前 Worker 立即释放，其他线程由 Worker 异步释放。析构期间释放回调时，不得对正在析构的注册重入 `schedule()`，否则抛 `std::logic_error`。 |
| `cancel_and_notify()` | 解绑并交付 `cancelled`，本线程也不重入。随后销毁、取消或复用注册均不撤回通知。 |
| `cancellation().cancel()` | 弱句柄仅取消对应代际。即使同轮正在处理其他定时器，也优先于到期；重复请求只交付一次。未激活时取句柄抛 `std::logic_error`。 |

认领后取消不等回调退出，借用捕获须活到回调结束。正常到期为 `expired`，停机为 `cancelled`。`registered()` 只反映是否仍在队列。若当前底层等待异常结束，Worker 停止定时器队列，向仍待通知的注册交付 `cancelled`，并通过事件循环传播 `std::system_error`。已撤销或被替换的旧等待不影响新登记。

- **重入**：`schedule` 进入函数后先确定目标 Worker 并预留槽位，再移入完成对象。移动期间清空或改绑调用方的 `worker_ref` 不改变定时器归属。预留槽位、移入完成对象、扩容或启动底层等待期间，销毁注册对象或对它调用 `cancel()` / `cancel_and_notify()` 都会撤回尚未发布的登记，`schedule` 返回 `false`。此时尚无可通知的代际，不调用完成对象，也不影响在原址重建的注册。退役时先撤销旧定时器的活动代际，再移出完成对象；移出期间可复用同一注册或取消同一 Worker 上的其他定时器，原槽位在移出完成前不复用。
- **跨 Worker 复用**：到期或取消后可登记到另一个 Worker；该 Worker 以 acquire/release 次序观察释放，经完成得知到期的调用方即可复用。

**`wait_bounds`** 构造时固定端点和选项，`await_ready()` 首先调用 `start()`，检查亲和并开始计时。失败也消耗机会；再次启动或启动移后源抛 `std::logic_error`，尝试启动后移动会 `std::terminate()`。`ended()` 优先报告取消，再报告超时。

- `arm_deadline` 无期限时成功但不登记，队列已停止返回 `false` 且不调用 `end`；分配失败由所有者回滚。登记后到期以 `timed_out`、队列停止或跨线程取消以 `worker_stopping` 在 Worker 上调用 `end`。未布置时取取消句柄抛 `std::logic_error`。
- **成员次序**：`wait_bounds` 须声明在所有者末位的 `stop_registration` 之前；持有停止回调也会获取的锁的完成路径只调用 `cancel_deadline()`，不得重置停止注册（会 join 回调而死锁）。

**睡眠**。`sleep_for` 从启动计，`sleep_until` 采用绝对目标。令牌停止优先返回 `cancelled`，定时器队列停止返回 `worker_stopping`，否则已到目标立即 `elapsed`。时长饱和，`hours::max()` 等效于等待停止。先布置定时器和停止回调再交接续体，已有结果不挂起；跨线程取消经 Worker 校验，完成后的请求无效。

<a id="api-worker-cancellation-h"></a>
### 6.5 `worker_cancellation.h`

[源码](../ruvia-core/include/ruvia/worker_cancellation.h)

每个操作固定一个 `worker_cancellation_registration`，把跨线程停止请求送回指定 Worker。无需另分配回调存储。

```cpp
auto cancel = [&socket]() noexcept { socket.cancel(); };
ruvia::worker_cancellation_registration registration(worker, stop, cancel);
```

先准备好回调需要的状态，再构造注册或调用 `arm`。如果 `stop` 已请求停止，回调会在注册返回前执行。`cancel` 及其借用的资源必须保持有效，直到登记撤销或已经开始的回调结束。

- `arm` 不借用端点与令牌对象。重复登记或错 Worker 抛 `std::logic_error`，空回调抛 `std::invalid_argument`。不可停止令牌不触发回调。
- `reset()` 或析构先解除停止登记，等待外线程认领的投递完成，再撤回未执行通知。可重复撤销并原址复用。绑定可停止令牌且 Worker 仍有效时，在其他线程撤销或析构会 `std::terminate()`。
- 在所属 Worker 调用 `request_stop()` 时同步交付；其他线程只排入通知，Worker 从完成通道交付，不受普通任务队列容量或停止准入影响。上下文分离后不再交付。
- 每次登记至多调用一次。回调可撤销自身、重新登记，或撤销同批尚未执行的其他登记。撤销不会打断正在执行的自身回调；已撤销的通知既不触达旧目标，也不会误取消随后复用相同存储的新操作。

<a id="api-lane-lease-h"></a>
### 6.6 `lane_lease.h`

[源码](../ruvia-core/include/ruvia/lane_lease.h)

须单独包含 `"ruvia/lane_lease.h"`。`lane_lease` 借用 `bool& active`，空闲才置位，持有者析构时清零，移后源不再改动。忙时直接构造得到空租约，`acquire_lane` 则抛 `std::logic_error`，空消息回落 `"operation lane is already active"`。

<a id="api-operation-abort-h"></a>
### 6.7 `operation_abort.h`

[源码](../ruvia-core/include/ruvia/operation_abort.h)

`start_linked_operation` 合并用户与宿主停止源，不让用户令牌覆盖宿主停机。空启动器同步抛 `std::invalid_argument`。返回的冷任务按值持有启动器和选项，启动时才调用启动器；子任务可借用两者至完成。在 Worker 上启动时，即使子任务在其他线程完成，也会回到启动 Worker 提取结果、回收子任务。需要同步校验的输入应在调用 `start_linked_operation` 前检查。

跨调用的流、事务用 `optional_operation_link`，只在双独立可停止源时堆分配，其余内联，`options()` 返回借用。

`operation_abort_guard` 借用操作名与具名 `noexcept` 目标（或 [`from_member`](#api-function-ref-h) 绑定的对象），在所属 Worker 记录首个中断原因并同步调用一次。析构在该 Worker 撤回通知并静默取消定时器。

- **同步拒绝**：构造时依次检查 Worker 亲和性（违约抛 `std::logic_error`）、回调与操作名非空（否则抛 `std::invalid_argument`）、已请求停止（`operation_canceled`）和截止期已过（`timed_out`）。需要定时器但队列已停止时抛 `operation_canceled`。后三项均为 `std::system_error`，不调用回调。
- **登记期间的停止**：以构造时传入的 Worker 和停止令牌为准，在定时器登记期间重入改写原句柄或选项不改变绑定。登记后再次检查原令牌，此时已请求停止则同步抛 `operation_canceled`，撤销登记与定时器，不调用回调。通过检查后发生的停止由所属 Worker 交付。
- `throw_if_interrupted()` 按记录原因抛 `std::system_error`：超时为 `timed_out`，令牌取消和 Worker 停机均为 `operation_canceled`。直接调用 `throw_cause` 时空名回落 `"operation interrupted"`。

`operation_steps` 构造即解析绝对期限，`try_next()` 沿用同一期限与令牌，过期返回空。`interrupted()` 只有在超时码且本预算已过，或取消码且本令牌已停止或当前 Worker 仍有效但不再接收时，才归因为本操作中断。

## 7. Worker 等待与同步原语

<a id="api-wait-result-h"></a>
### 7.1 `wait_result.h`

[源码](../ruvia-core/include/ruvia/wait_result.h)

`wait_result<T>` 区分成功（`value`）、对端关闭（`closed`）、Worker 停机（`worker_stopping`，含定时器队列停止）、`timed_out` 与 `cancelled`。组合等待用 `from_value` 构造成功；`from_status` 只接受后四种，否则抛 `std::invalid_argument`。

`valid()` 表示尚未消费，失败也可有效。`value()` 和 `take_value()` 在无值或已消费时抛 `std::logic_error`，`void` 也校验成功。移动或提取成功后源失效，状态与 `ok()` 不变。

- **异常安全**：移动构造或提取成功时立即销毁源负载；若负载移动抛出，源仍有效，`value()` 仍可借用，内容取决于负载自身的移动语义，可检查后重试。再次移动已消费的结果不再移动负载。

<a id="api-worker-signal-h"></a>
### 7.2 `worker_signal.h`

[源码](../ruvia-core/include/ruvia/worker_signal.h)

`worker_signal` 是同一 Worker 内可重复使用的通知。`notify()` 摘下所有排队者，按 FIFO 投递恢复，入队失败会 `std::terminate()`。无人排队时多次通知合并为一次，下一次等待可直接消费；探测和登记之间到达也不挂起。

- `wait()` 从创建就占用信号，冷移动转交占用。`wait_task()` 在返回冷任务前同步创建等待，供 `when_all` 等组合器观察启动前的通知。
- `await_resume()` 或等待物析构才释放占用，派发续体不释放，启动检查失败也保留到析构。Worker 仍有效时异线程销毁占用中的等待物，或还有占用时销毁信号，均会 `std::terminate()`。
- 已挂起后没有取消或超时；销毁前须 `notify()` 并等全部等待者恢复。

<a id="api-pool-lease-h"></a>
### 7.3 `pool_lease.h`

[源码](../ruvia-core/include/ruvia/pool_lease.h)

`pool_lease_scheduler` 在单个 Worker 管理 `0..pool_size-1` 槽位。容量为零抛 `std::invalid_argument`。`try_acquire` 在已关闭或无空闲槽时返回空。下标只定位资源，不授予归还权，资源使用期不得超过租约。

`co_await` 成功后，保留 `wait_result<pool_lease>` 即可持有槽位，用 `result.value().slot()` 定位资源。需要转交时，用 `auto lease = std::move(result).take_value();` 移出整个租约，再移动给新持有者。可空持有用 `std::optional<pool_lease>`；提前归还用 `lease.release()`。

**归还和寿命**。归还先使租约失效，重复释放无操作，失效后 `slot()` 抛 `std::logic_error`。移动赋值先接管再归还旧租约。有效租约只能在绑定 Worker 归还，包括析构和移动赋值，否则 `std::terminate()`。

`acquire` 等待物从冷构造到析构都占用调度器，冷移动转交占用。冷态未排队可跨线程释放；挂起前取得但未消费的租约在绑定 Worker 自动归还。Worker 有效时异线程撤队、尚有等待物或租约就销毁调度器，均会 `std::terminate()`。

**获取时的裁决顺序**：

1. 依次检查 `closed`、`cancelled`、空闲槽位、`worker_stopping`、`timed_out`。所以停机或过期但有空槽时仍能同步租出。
2. 布置期限与取消后按原期限复核再排队。期间归还或关闭可直接完成；建立失败传播异常，不占槽。`set_on_leave` 借用目标，仅真正排过队的等待者在所属 Worker 投递恢复前同步通知一次。
3. 本 Worker 请求停止令牌时，返回前即摘队并提交 `cancelled`；跨线程请求经[可撤销通知](#api-worker-cancellation-h)交付。超时只影响该等待者。

- **交接**：`release()` 跳过已取消或已到期的队首等待者，把槽位提交给首个仍有效的等待者；无人等待时归还空闲槽位。若 Worker 已停止准入，即使跨线程停机通知还未派发，也以 `worker_stopping` 结束排队，不再交接给排队者。协程在后续轮次恢复，之后的取消或 `close()` 不撤销已提交的获取。
- **关闭**：`close()` 先为全部排队者确定 `closed`，再同步通知离队、于后续轮次恢复等待者。离队回调中请求取消不会改写同批其他等待者的结果。Worker 停机以 `worker_stopping` 完成队列时同理。
- `close()` 幂等，重复调用返回 `false`。归还和关闭都不等协程恢复。

<a id="api-worker-wait-h"></a>
### 7.4 `worker_wait.h`

[源码](../ruvia-core/include/ruvia/worker_wait.h)

`make_worker_wait_state` 构造状态后向其 `worker()` 登记[停机观察](#api-worker-ref-h)，停止接收时抛 `std::system_error(operation_canceled)`。状态须绑定该 Worker，把 `shutdown_registration_` 声明为首个成员，确保最后才摘链。[侵入式队列](#api-intrusive-list-h)可用于撤销等待。

<a id="api-suspend-race-h"></a>
### 7.5 `suspend_race.h`

[源码](../ruvia-core/include/ruvia/suspend_race.h)

`suspend_race_state` 避免同步完成在 `await_suspend` 返回前恢复并销毁当前帧。状态本身不提供跨线程同步，须在同一 Worker 或同一锁下串行访问。发起操作后，在 `await_suspend` 末尾调用 `suspend()`。

| 先后次序 | 调用方责任 |
| --- | --- |
| `complete` 在先 | 缓存结果并返回 `false`，随后 `suspend` 也返回 `false`，不要唤醒。`take_ready_before_suspend()` 只尝试消费这种结果。 |
| `suspend` 在先 | 登记续体并返回 `true`。随后 `complete` 返回 `true`，由调用方取 `continuation()` 唤醒，必须在析构前 `take_value()`。 |

提交非 `void` 结果时若移动抛出，等待状态回滚，可重新调用 `complete`。已挂起时仍保留原续体，不能再次调用 `suspend`。重复挂起、完成或提取，消费后再挂起、未就绪就提取、错路径取续体，或挂起后未消费即析构，都将 `std::terminate()`。

<a id="api-worker-channel-h"></a>
### 7.6 `worker_channel.h`

[源码](../ruvia-core/include/ruvia/worker_channel.h)

**有界队列**。多个线程通过 `sender()` 取得可复制弱句柄，仅绑定 Worker 能消费。`try_send` 满时直接返回 `full`，`sender().send(caller, value, options)` 则在调用端挂起。除 `sent` 外的结果均可[取回未交付负载](#api-delivery-result-h)。任一端停机结束相关挂起发送；目标停机不再接收，已交付值不因取消撤回。

`close()` 保留排队项供 `receive` 排空，`close_and_clear()` 在锁外丢弃。接收端移后 `.worker()` 安全返回空端点。

**一次性交付**。`auto [receiver, sender] = make_worker_oneshot<T>(worker)` 后用 `std::move(sender).send(value)`（`void` 不传值）与 `co_await std::move(receiver).receive(options)`。接收端关闭或结束则发送返回 `false`。发送成功即确定结果，接收任务尚未启动也不被后续取消撤回。放弃或关闭发送端、构造负载失败都会关闭等待；构造异常原样交还发送方，不可重试。

<a id="api-process-signal-h"></a>
### 7.7 `process_signal.h`

[源码](../ruvia-core/include/ruvia/process_signal.h)

`process_signal_watcher` 默认监听 `SIGINT`、`SIGTERM`。构造时先保存信号集合，再分配监听状态并注册；重复编号只订阅一次。无效 Worker、空回调、空列表或非正编号抛 `std::invalid_argument`；错线程构造抛 `std::logic_error`，已停止接收抛 `std::runtime_error`。每次收到信号在 Worker 调用回调，异常以 `"process_signal_watcher callback"` 上报。

`cancel()` 可由多个线程并发调用，析构可在任意线程执行。在绑定 Worker 直接释放 `asio::signal_set`，其他线程标记取消后经完成通道回收。停机自动取消。移动赋值先接管新监听，再取消原监听；原回调捕获析构时重入赋值的监听最终生效。

<a id="api-async-semaphore-h"></a>
### 7.8 `async_semaphore.h`

[源码](../ruvia-core/include/ruvia/async_semaphore.h)

多个 Worker 共享固定配额，不分槽位、不占用阻塞线程等待。零容量抛 `std::invalid_argument`。可用量快照不预留，关闭后为零；`try_acquire()` 不插队，已满或关闭时返回空。

- `acquire` 冷任务持有共享状态，不借用信号量。关闭或析构不等持有者，排队者及随后启动的冷任务得到 `closed`。`permit` 可比信号量活得久，单一持有者可在任意线程归还，重复无效；析构自动归还，移动赋值先接管新许可再归还旧许可。
- `acquire_for_cleanup` 只用于已准入工作的必要收尾，与普通请求共用 FIFO。即使 Worker 不再接收仍可获取或等待，只有信号量关闭才拒绝，须驱动循环到收尾完成。
- **交接**：取消、超时或调用方 Worker 停机分别以 `cancelled`、`timed_out`、`worker_stopping` 结束普通 `acquire()`，不影响清理请求或其他 Worker。归还时跳过已失效的等待者，直接把许可留给最早的有效等待者；已提交的交接不会被之后的取消、超时或关闭撤销。挂起者通过原 Worker 的完成通道恢复，归还线程不内联执行它。FIFO 保证准入顺序，不保证不同 Worker 的执行顺序。
- **持有**：成功的 `wait_result<permit>` 本身就占用一份许可，直到结果销毁或将许可移出。需要限制实际阻塞调用时，把许可移入工作闭包。只在等待协程中持有许可会在 `run_blocking` 提前返回时过早放行后继；若选择 `run_blocking_joined`，也可在等待协程中持有到调用结束。

例如，启动时创建 `auto files = std::make_shared<ruvia::async_semaphore>(2);`，所有 Worker 调用下列函数时传入同一个 `files`。它限制同时排队或执行的文件操作总数，其他类别可用独立配额；不为任何类别预留专用线程。

```cpp
#include <cstdint>
#include <filesystem>
#include <memory>
#include <utility>

#include "ruvia/async_semaphore.h"
#include "ruvia/blocking_pool.h"

ruvia::task<ruvia::wait_result<std::uintmax_t>> limited_file_size(
    ruvia::worker_ref worker, std::shared_ptr<ruvia::async_semaphore> files,
    std::filesystem::path path, ruvia::operation_options options = {}) {
    // 排队和执行共享一个截止期，不在准入后重新计时。
    options.timeout_ = ruvia::operation_deadline(options.timeout_).timeout();
    auto admitted = co_await files->acquire(worker, options);
    if (!admitted.ok()) {
        co_return ruvia::wait_result<std::uintmax_t>::from_status(admitted.status());
    }
    auto work = [permit = std::move(admitted).take_value(), path = std::move(path)] {
        return std::filesystem::file_size(path);
    };
    auto result = co_await ruvia::run_blocking(worker, std::move(work), std::move(options));
    // 准入失败以上面的等待状态返回；阻塞池拒绝与文件异常在这里抛出。
    co_return ruvia::wait_result<std::uintmax_t>::from_value(std::move(result).take_value());
}
```

<a id="api-async-event-h"></a>
### 7.9 `async_event.h`

[源码](../ruvia-core/include/ruvia/async_event.h)

`async_event` 一次发布、不可复位。先写好共享结果再 `set()`，所有得到 `value` 的等待者都能观察发布前的写入。重复发布无效；已挂起者只在各自 Worker 恢复。未发布即析构则等待者得到 `closed`，已创建的冷等待仍能安全启动，已发布结果不撤销。

`wait` 直接返回 `wait_status`。启动和发布时先检查取消、超时和 Worker 停机，不影响共享工作或其他等待者；未中断的迟到者立即成功。无截止期不启动定时器。`wait_for_cleanup` 仅用于必要收尾，不接受取消或期限，Worker 停止接收后仍等发布或关闭。两者已提交的结果都不受恢复前取消或停机影响。

<a id="api-intrusive-list-h"></a>
### 7.10 `intrusive_list.h`

[源码](../ruvia-core/include/ruvia/intrusive_list.h)

`intrusive_list<T, &T::link_>` 不拥有节点。同一节点可用不同链接参与多个队列；同一链接重复入表抛 `std::logic_error`，两表不变。`contains` 同时认链接与所属表；移除非成员返回 `false`。摘下即可复用，清空或析构表只摘链不销毁节点。

`for_each` 按入队顺序访问，允许摘除并销毁当前节点，不得追加或改变其他节点的入队关系，访问者异常原样传播。

- 表和链接均可默认构造，不可复制或移动。调用方保证节点地址稳定、串行化表和链接的访问，并在节点销毁前摘链。仍在表中的链接析构触发 `std::terminate()`。
- 正常操作不分配内存；遍历、清空和析构表为 O(n)，其余操作为 O(1)。

## 8. 阻塞卸载

<a id="api-blocking-pool-options-h"></a>
### 8.1 `blocking_pool_options.h`

[源码](../ruvia-core/include/ruvia/blocking_pool_options.h)

`thread_count_ == 0` 取硬件并发数的一半（向上取整），限制在 2–8。`queue_capacity_ == 0` 取线程数的 64 倍，仅计等待空闲线程的任务。默认容量乘法或线程数加容量溢出，抛 `std::invalid_argument`。

<a id="api-blocking-pool-h"></a>
### 8.2 `blocking_pool.h`

[源码](../ruvia-core/include/ruvia/blocking_pool.h)

阻塞池构造即启动线程。同步 SDK、慢文件访问等工作须按值或移动拥有全部输入，不能借用请求或 Worker 状态。池内可再提交，但不得等待同池其他任务，否则可能耗尽全部线程。

**直接投递与停机**

- `post` 拒绝空目标（`std::invalid_argument`），先占槽再移动。`stats().queued_` 统计已占用的队列槽，包括正在移动目标的投递，不包括已出队任务。`queue_full` 或 `stopping`（含移动中停止）退回原目标。移动与析构可重入 `stats()`、`post()` 或 `request_stop()`。回调抛出只[上报](#25-错误模型)。
- `completed_` 包含已出队但跳过或抛出的任务。`rejected_` 单计过载，`discarded_` 计停机丢弃及停机后投递。
- `request_stop()` 幂等，停止接收，在锁外销毁未启动任务，唤醒线程，不中断已运行调用。`join()` 和析构还等全部线程、在途投递及排队任务析构完成；非池排空线程重入不等自身析构。
- 禁止在 Worker 阻塞汇合。从本池线程、持有投递预留的调用栈或绑定本池的 Worker 汇合，修改状态前抛 `std::logic_error`；这些位置析构池会 `std::terminate()`。底层线程汇合异常以 `"blocking pool join"` 上报后终止。

**协程卸载：何时可以回收资源？**

`run_blocking` 和 `run_blocking_joined` 在创建冷任务前就拒绝空函数（`std::invalid_argument`），启动才检查 Worker 亲和（`std::logic_error`）。默认在启动时取 Worker 绑定池；显式传池则创建时固定目标，不延长池寿命。原池停止或析构后不会改投绑定池或同址新池。

- **预判**：启动后依次判定，命中即返回且不投递 `fn`：无池 → `unavailable`；令牌已停止 → `cancelled`；截止期已过 → `timed_out`；Worker 不再接收 → `worker_stopping`。
- **投递**：池先预留槽位，再构造闭包、注册截止期、取消与停机通知，全部成功后才将工作交给池线程。准入时队列已满或池已停止，不构造闭包，分别返回 `queue_full` 或 `pool_stopped`。闭包构造或等待注册抛异常（如定时器分配失败）时立即归还预留槽位并传播异常，保证 `fn` 不会执行。准备期间池停止则不发布闭包，返回 `pool_stopped`。
- **认领前**：池线程与等待端使用相同的停止令牌和绝对截止期，相对期限从任务启动时计。取消、超时或 Worker 停机先发生时，不执行 `fn`，分别返回 `cancelled`、`timed_out` 或 `worker_stopping`。`run_blocking_joined` 在等待 Worker 上销毁未认领的闭包再返回，无须等池线程空闲；队列槽位仍可能保留至出队或池停止。若池先丢弃该项，则销毁闭包后返回 `pool_stopped`。
- **认领后**：无法中断已开始执行的 `fn`。`run_blocking` 在取消、超时或 Worker 停机后立即停止等待，迟到结果在池线程丢弃。**`run_blocking_joined` 始终等到 `fn` 执行结束且闭包捕获在池线程析构后才返回实际结果**（`completed` 持值或 `failed` 持异常）。调用方因此可以安全清理独占文件、缓冲或租约。
- **反向等待**：`run_blocking_joined` 的工作函数及其捕获析构不得同步 `join()` 正在等它的 Worker 池。即使使用借用池或显式指定的阻塞池，或排队任务被丢弃，反向汇合也会在请求停机前抛 `std::logic_error`。不要让异常逃出析构函数。

限制实际并发量时，参见[将许可移入工作闭包的示例](#api-async-semaphore-h)。

**区分拒绝与失败**。`blocking_result` 记录状态，拒绝本身不抛异常。工作异常或接收 Worker 移动结果失败均记为 `failed`。`value()` / `take_value()` 对失败重抛原异常，对拒绝抛 `blocking_operation_rejected`（`what()` 来自 `describe_blocking_status`），对已消费结果抛 `std::logic_error`。`error()` 在非失败或已消费时为空。

- `from_error` 拒绝空异常；`from_status` 只接受 `queue_full`、`pool_stopped`、`worker_stopping`、`cancelled`、`timed_out`、`unavailable`，其他值抛 `std::invalid_argument`。
- **异常安全**：移动构造或 `take_value()` 成功时立即销毁源负载，`status()` 不变。若已交付的值在移动或提取时抛出，源仍有效，内容取决于负载自身的移动语义，可检查后重试。再次移动已消费的结果不再移动负载。

## 9. 示例索引

| 示例 | 演示的 core API |
| --- | --- |
| [sql_core.cpp](../examples/sql_core.cpp) | 自管 `worker_pool`、`worker(index)`、`root_task` 结果收集（`--loops` 模式） |
| [http_client.cpp](../examples/http_client.cpp) | `worker_pool` 承载独立出站 HTTP 客户端 |
| [realtime_tunnels.cpp](../examples/realtime_tunnels.cpp) | `worker_pool` 承载独立 WebSocket 客户端、请求内 `task_group::spawn` / `join` 与 `sleep_for` |
| [sql_orm.cpp](../examples/sql_orm.cpp) | `worker_attachment` 挂载外部 `io_context`、根任务结束时 `request_stop()`、`task_group`、`sleep_for` |
| [http_server.cpp](../examples/http_server.cpp) | 带 `stop_token` 的 `sleep_for` 与 `sleep_status` |
| [workers_blocking.cpp](../examples/workers_blocking.cpp) | 阻塞卸载的 Web 封装（底层为 `run_blocking`） |
