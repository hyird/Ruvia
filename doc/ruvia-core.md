# `ruvia::core` 运行时 API 手册

`ruvia-core`（CMake target `ruvia::core`）是 Ruvia 的独立运行时底座：惰性协程任务、Worker 事件循环、有界投递、停止令牌、超时与定时器、跨线程通道、单次交付、槽位租约、阻塞卸载池与失败上报。它不含 HTTP、TLS、Web 或数据后端语义，可脱离 `ruvia::http` 与 `ruvia::web` 单独使用。

本手册以 `ruvia-core/CMakeLists.txt` 中 `ruvia_install_public_headers(core ...)` 的安装集合为唯一范围，逐头列出全部非 `detail` 公开 API。所有符号位于 `namespace ruvia`；`ruvia::detail` 中的符号不是公开契约，即使出现在安装头中。跨四库共享的公开边界、信任边界单次校验、取值命名、移动后状态与四级错误分流见 [全局公开 API 契约规范](api-contract.md)，本手册仅维护 `ruvia::core` 特有的运行模型与逐头契约。

## 目录

- [1. 定位与接入](#1-定位与接入)
  - [1.1 职责边界](#11-职责边界)
  - [1.2 CMake 接入、依赖与公开编译定义](#12-cmake-接入依赖与公开编译定义)
  - [1.3 最短接入](#13-最短接入)
  - [1.4 公开头总览](#14-公开头总览)
  - [1.5 从旧版 Core 迁移](#15-从旧版-core-迁移)
- [2. 运行模型与通用契约](#2-运行模型与通用契约)
  - [2.1 Worker 亲和与跨线程边界](#21-worker-亲和与跨线程边界)
  - [2.2 惰性任务与冷操作](#22-惰性任务与冷操作)
  - [2.3 同线程延迟唤醒](#23-同线程延迟唤醒)
  - [2.4 输入拥有化与借用](#24-输入拥有化与借用)
  - [2.5 错误模型](#25-错误模型)
  - [2.6 成功、错误、取消与回收](#26-成功错误取消与回收)
  - [2.7 超时与取消输入](#27-超时与取消输入)
  - [2.8 内存与分配器](#28-内存与分配器)
- [3. 协程与任务](#3-协程与任务)：`task.h`、`task_scope.h`、`asio_bridge.h`、`operation_scope.h`、`client_lifecycle.h`
- [4. 事件循环与 Worker](#4-事件循环与-worker)：`event_loop.h`、`worker_ref.h`、`worker_runtime.h`、`failure_report.h`
- [5. 生命周期标注、投递结果与可调用包装](#5-生命周期标注投递结果与可调用包装)：`lifetimebound.h`、`delivery_result.h`、`move_only_function.h`、`function_ref.h`
- [6. 取消、时长、定时与操作中断](#6-取消时长定时与操作中断)：`stop_token.h`、`timeout_duration.h`、`operation_options.h`、`worker_timer.h`、`worker_cancellation.h`、`operation_interrupt.h`
- [7. Worker 等待与槽位池原语](#7-worker-等待与槽位池原语)：`wait_result.h`、`channel.h`、`one_shot.h`、`worker_signal.h`、`pool_lease.h`、`slot_pool.h`、`worker_wait.h`、`suspend_race.h`
- [8. 阻塞卸载](#8-阻塞卸载)：`blocking_pool_options.h`、`blocking_pool.h`
- [9. 示例索引](#9-示例索引)

---

## 1. 定位与接入

### 1.1 职责边界

- **负责**：协程 `task<T>` 与结构化任务域、单线程 Worker 与 standalone Asio 事件循环、有界准入投递、停止令牌与截止期、单 Worker 定时器、跨线程通道与单次交付、槽位租约、阻塞卸载池、mimalloc 线程堆收集与无主失败上报。
- **不负责**：HTTP 协议与编解码（见 [ruvia-http.md](ruvia-http.md)）；服务器、路由、出站客户端与生产应用的 Share-Nothing Worker 拓扑（见 [ruvia-web.md](ruvia-web.md)）；数据库、ORM 与 Redis 后端（见 [ruvia-db.md](ruvia-db.md)）。
- **依赖方向**：`ruvia::web` 复用本库的事件循环、协程与租约；`ruvia::db` 通过 `ruvia::web` 间接依赖本库；`ruvia::http` 不依赖本库。
- **头文件**：公开头统一置于 `include/ruvia/` 下（安装至 `${CMAKE_INSTALL_INCLUDEDIR}/ruvia/`），以 `#include "ruvia/task.h"` 形式包含。

### 1.2 CMake 接入、依赖与公开编译定义

```cmake
find_package(ruvia REQUIRED COMPONENTS core)
target_link_libraries(my_tool PRIVATE ruvia::core)
```

构建开关、vcpkg 工具链与安装流程见 [README.md](README.md)。`ruvia::core` 对使用方传播以下契约：

| 项目 | 值 | 契约 |
| --- | --- | --- |
| 公开依赖 | `asio::asio`（standalone Asio）、`Threads::Threads` | 使用方无需另行链接 |
| Windows 链接 | PUBLIC `ws2_32`、`mswsock` | 静态 CRT（`MultiThreaded$<$<CONFIG:Debug>:Debug>`）与普通 mimalloc 依赖 |
| 非 Windows 分配器 | 必须存在 `STATIC_LIBRARY` 类型的 `mimalloc-static` | 默认以 `WHOLE_ARCHIVE` 链接并启用 mimalloc `override`；缺失时配置失败 |

- **编译定义与选项**：语言标准、四个 `ASIO_*` 定义与 MSVC 选项见 [公开编译定义与选项](README.md#21-cmake-选项与条件编译宏)。
- **Sanitizer 构建**：在最终链接 Core 的目标上[显式选择系统分配器](README.md#22-在下游-cmake-项目中使用)；CMake 不会根据 Sanitizer 选项自动切换。
- **公开宏**：`lifetimebound.h` 提供编译器诊断属性宏 [`RUVIA_LIFETIMEBOUND` 与 `RUVIA_LIFETIME_CAPTURE_BY_THIS`](#api-lifetimebound-h)；公开 API 表面不含平台条件编译分支。

### 1.3 最短接入

**自管线程池**：`event_loop_pool` 拥有 Worker 线程，`root_task` 在其他线程等待结果。

```cpp
#include "ruvia/event_loop.h"
#include "ruvia/worker_timer.h"

ruvia::event_loop_pool pool({.loop_count_ = 2, .queue_capacity_ = 1024});
pool.start();

ruvia::event_loop loop = pool.next_loop();
auto root = loop.submit([](ruvia::worker_ref worker) -> ruvia::task<int> {
    (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(10));
    co_return 42;
}(loop.worker())).take_value();

int answer = std::move(root).take_value();
pool.join();
```

**挂载外部 `io_context`**：调用方拥有 context 与线程，根任务结束时请求退役，`run()` 在退役与调用方自身工作完成后返回（原生 Asio 互操作经 `"ruvia/asio_bridge.h"` 引入）。

```cpp
#include "ruvia/asio_bridge.h"

ruvia::task<void> run(ruvia::event_loop_attachment& attachment) {
    // ... 业务协程 ...
    attachment.request_stop();
    co_return;
}

asio::io_context context(asio::config_from_concurrency_hint(ASIO_CONCURRENCY_HINT_UNSAFE_IO));
ruvia::event_loop_attachment attachment(context);
auto root = attachment.loop().submit(run(attachment)).take_value();
attachment.run();
std::move(root).take_value();
```

生命周期主链：

```mermaid
flowchart LR
    build["构造 event_loop_pool / event_loop_attachment"] --> start["start() / run()"]
    start --> admit["submit / post（有界准入）"]
    admit --> work["Worker 线程执行协程与回调"]
    work --> stop["request_stop()：关闭准入"]
    stop --> drain["排空根任务、on_stop 回调、defer_cleanup；取消定时器"]
    drain --> join["join() / run() 返回：句柄失效，首个失败重抛或交给失败出口"]
```

### 1.4 公开头总览

| 公开头 | 领域 | 公开符号 | 章节 |
| --- | --- | --- | --- |
| `ruvia/task.h` | 协程 | `task`、`task_awaiter` | [3.1](#api-task-h) |
| `ruvia/task_scope.h` | 结构化并发 | `task_scope`、`task_scope::join_operation` | [3.2](#api-task-scope-h) |
| `ruvia/asio_bridge.h` | Asio 互操作 | `task_completion_result`、`asio_completion`、`asio_abandoned_completion`、`asio_completion_awaiter`、`async_asio`、`asio_executor`、`asio_context`、`event_loop_attachment_options`、`event_loop_attachment`、`event_loop_runner_guard`、`async_start`、`as_awaitable` | [3.3](#api-asio-bridge-h) |
| `ruvia/operation_scope.h` | 宿主操作域 | `capability_expire_member`、`capability_member_owner`、`operation_scope`、`operation_scope::join_operation`、`capability_link`、`capability_registration` | [3.4](#api-operation-scope-h) |
| `ruvia/client_lifecycle.h` | 独立客户端生命周期 | `client_phase`、`client_lifecycle_owner`、`client_lifecycle` | [3.5](#api-client-lifecycle-h) |
| `ruvia/event_loop.h` | 事件循环 | `root_task`、`event_loop_submit_rejected`、`event_loop_submit_result`、`event_loop_stop_registration`、`event_loop`、`event_loop_pool_options`、`event_loop_pool` | [4.1](#api-event-loop-h) |
| `ruvia/worker_ref.h` | 派发端点 | `worker_id`、`worker_selection_hash`、`worker_shutdown_observer`、`worker_shutdown_registration`、`worker_completion_node`、`worker_ref` | [4.2](#api-worker-ref-h) |
| `ruvia/worker_runtime.h` | 底层 Worker 生命周期 | `worker_runtime_state`、`worker_io_policy`、`worker_runtime_options`、`worker_runtime_hooks`、`worker_runtime`、`worker_group`、`collect_thread_heap` | [4.3](#api-worker-runtime-h) |
| `ruvia/failure_report.h` | 失败文本与上报 | `error_code_text`、`system_error_text`、`unhandled_failure_sink`、`set_unhandled_failure_sink`、`get_unhandled_failure_sink`、`report_unhandled_failure`、`equivalent_failures` | [4.4](#api-failure-report-h) |
| `ruvia/lifetimebound.h` | 生命周期属性 | `RUVIA_LIFETIMEBOUND`、`RUVIA_LIFETIME_CAPTURE_BY_THIS` | [5.1](#api-lifetimebound-h) |
| `ruvia/delivery_result.h` | 投递结果 | `delivery_result`、`post_status`、`post_result` | [5.2](#api-delivery-result-h) |
| `ruvia/move_only_function.h` | 拥有型可调用包装 | `move_only_function_inline_size`、`move_only_function_inline_alignment`、`move_only_function_fits_inline`、`move_only_function_target`、`convertible_move_only_function_signature`、`move_only_function` | [5.3](#api-move-only-function-h) |
| `ruvia/function_ref.h` | 零分配可调用借用视图 | `convertible_function_ref_signature`、`mutable_function_ref_owner_signature`、`const_function_ref_owner_signature`、`function_ref_function_target`、`function_ref_callable_target`、`function_ref_non_borrowing_rvalue`、`function_ref_nontype_target`、`function_ref` | [5.4](#api-function-ref-h) |
| `ruvia/stop_token.h` | 取消 | `stop_registration`、`stop_token`、`stop_source`、`stop_group` | [6.1](#api-stop-token-h) |
| `ruvia/timeout_duration.h` | 时长 | `duration_rep`、`saturating_duration_cast`、`timeout_duration`、`deadline_after`、`ceil_milliseconds` | [6.2](#api-timeout-duration-h) |
| `ruvia/operation_options.h` | 操作上限 | `operation_timeout`、`operation_options`、`override_operation_options`、`linked_operation_options`、`operation_deadline`、`deadline_lifecycle` | [6.3](#api-operation-options-h) |
| `ruvia/worker_timer.h` | 定时器与睡眠 | `worker_timer_cancellation`、`worker_timer_status`、`worker_timer_registration`、`wait_bounds`、`sleep_status`、`sleep_for`、`sleep_until`、`sleep_operation` | [6.4](#api-worker-timer-h) |
| `ruvia/worker_cancellation.h` | 跨线程取消投递 | `worker_cancellation_owner`、`worker_cancellation_target`、`make_worker_cancellation_target`、`worker_cancellation_dispatch`、`worker_cancellation_post`、`worker_cancellation_post_is_inline`、`worker_cancellation_registration` | [6.5](#api-worker-cancellation-h) |
| `ruvia/operation_interrupt.h` | 可中断 I/O 操作构件 | `operation_lane_lease`、`acquire_operation_lane`、`linked_operation_starter`、`start_linked_operation`、`bound_operation_options`、`make_operation_link`、`operation_interrupt_source`、`operation_interrupt_cause`、`operation_interrupt`、`operation_steps` | [6.6](#api-operation-interrupt-h) |
| `ruvia/wait_result.h` | 等待结果 | `wait_status`、`wait_result` | [7.1](#api-wait-result-h) |
| `ruvia/channel.h` | 有界 MPSC 通道 | `channel_send_status`、`channel_object`、`channel_value`、`channel_options`、`channel_send_result`、`channel_send_operation`、`channel_receive_operation`、`channel_sender`、`channel_receiver`、`make_channel` | [7.2](#api-channel-h) |
| `ruvia/one_shot.h` | 单次交付 | `one_shot_complete_status`、`one_shot_payload`、`one_shot_value`、`one_shot_complete_result`、`one_shot_completion`、`one_shot_receiver`、`one_shot_receiver::wait_operation`、`make_one_shot` | [7.3](#api-one-shot-h) |
| `ruvia/worker_signal.h` | 同 Worker 通知 | `worker_signal`、`worker_signal::wait_operation` | [7.4](#api-worker-signal-h) |
| `ruvia/pool_lease.h` | 槽位租约 | `pool_lease_scheduler`、`pool_lease_acquire_operation` | [7.5](#api-pool-lease-h) |
| `ruvia/slot_pool.h` | 连接槽位池编排 | `pool_slot_abort_reason`、`slot_pool_policy`、`slot_pool`、`slot_pool::acquire_awaiter`、`slot_pool::lease_guard`、`slot_pool::cancellation_guard` | [7.6](#api-slot-pool-h) |
| `ruvia/worker_wait.h` | 等待原语构件 | `worker_wait_token`、`worker_wait_slot`、`worker_wait_slot::deferred_wake`、`worker_single_wait_awaiter`、`worker_shutdown_registered`、`worker_wait_state`、`make_worker_wait_state`、`intrusive_waiter_fifo` | [7.7](#api-worker-wait-h) |
| `ruvia/suspend_race.h` | 挂起竞争裁决 | `suspend_race_value`、`suspend_race_state` | [7.8](#api-suspend-race-h) |
| `ruvia/blocking_pool_options.h` | 阻塞池配置 | `blocking_pool_options` | [8.1](#api-blocking-pool-options-h) |
| `ruvia/blocking_pool.h` | 阻塞卸载 | `blocking_result_value`、`blocking_pool_stats`、`blocking_pool`、`blocking_status`、`describe_blocking_status`、`blocking_operation_rejected`、`blocking_result`、`blocking_callable`、`run_blocking`、`run_blocking_joined` | [8.2](#api-blocking-pool-h) |

### 1.5 从旧版 Core 迁移

- **重新编译并链接使用方**：不能混用旧版和当前版本的 Core 库、对象文件或公开头；`task<T>` 句柄仍是一个指针，不代表 ABI 兼容。
- **外部 Asio 循环**：优先改用 `attachment.run()`；直接驱动 `io_context` 时用 [`event_loop_runner_guard`](#api-asio-bridge-h) 保留 Worker 身份。
- **运行时线程约束**：`worker_runtime` 默认采用 [`single_owner`](#api-worker-runtime-h)。不同线程需要操作同一 context 下各自拥有的原生 I/O 对象时，显式选择 `synchronized`。
- **钩子**：运行时的 `stop_admission_`、`finalize_`、`failure_`、`shutdown_` 和挂载的 `failure_` 现在要求 `noexcept`。在钩子内部处理可恢复的失败。
- **Windows 异步汇合**：用 `co_await runtime.async_join(caller)` 代替 `prepare_thread_join()` 和原生线程句柄等待。
- **标识符重命名（无兼容别名）**：`worker_id_type` 改为 `worker_id`；`claim_operation_lane` 改为 `acquire_operation_lane`；`client_lifecycle::request_close()` 改为 `client_lifecycle::request_stop()`。
- **停止令牌与定时器签名收紧**：`stop_token::register_callback` 回调收紧为 `move_only_function<void() noexcept>`；`worker_timer_registration::schedule` 回调收紧为 `move_only_function<void(worker_timer_status) noexcept>` 并移除右值 `worker_ref&&` 删除重载（不再借用调用方 `worker_ref`）；`stop_source::request_stop()` 返回 `bool`（首次请求返回 `true`）；`stop_source::token()`、`task_scope::token()`、`client_lifecycle::token()` 因首次调用惰性分配共享 `stop_state` 而移除 `noexcept`（可抛 `std::bad_alloc`）。
- **时长与超时精度 / 构造**：`timeout_duration` 移除裸整数毫秒构造函数，必须传入满足 `duration_rep` 的 `std::chrono::duration`（支持整数与浮点，拒绝 `bool` 与字符类型），且 `value()` 返回 `std::chrono::steady_clock::duration`；`operation_timeout::duration()` 返回 `std::optional<std::chrono::steady_clock::duration>`；`slot_pool::acquire` 第二参数由 `std::optional<timeout_duration>` 改为 `std::optional<operation_timeout>`（拒绝非正相对时长）。
- **宿主操作域与等待构件**：`operation_scope` 移除无参默认构造与 `bind_worker()`，须在构造时传入 `const worker_ref&`；`worker_wait_slot::complete(...)` 与 `complete_ended_wait()` 返回 `[[nodiscard]] deferred_wake`（须在释放领域状态锁后调用 `.wake()`），且 `complete(wait_status)` 移除 `noexcept`（传入 `wait_status::value` 抛 `std::invalid_argument`）；`wait_bounds::arm_deadline(owner)` 移除 `bool watch_worker` 参数。
- **等待物、结果与函数包装**：`asio_completion_awaiter::await_resume()` 对 `void` 亦移除 `noexcept`（弃置未调用的处理器抛 `asio_abandoned_completion`）；`blocking_result::error()` 改为按值返回 `std::exception_ptr`；`channel_receiver::worker()` 与 `one_shot_receiver::worker()` 移除 `noexcept`（移空接收端调用抛 `std::logic_error`），`channel_receiver<T>::receive_operation` 提升为顶层 `channel_receive_operation<T>` 并支持同 Worker 多接收者并发 FIFO 排队；`one_shot` 原生支持 `T = void`（`delivery_result` 在 `T = void` 时禁用 `rejected()` / `take_rejected()`）；`move_only_function` 与 `function_ref` 移除隐藏默认模板参数成为严格单模板参数类模板，扩展支持 cv / 引用限定签名并新增公开约束概念。

---

## 2. 运行模型与通用契约

跨四库通用契约见 [全局公开 API 契约规范](api-contract.md)；本章是 `ruvia::core` 各头文件共享的唯一运行时规则来源，第 3–9 章只记录各 API 的特有契约。

### 2.1 Worker 亲和与跨线程边界

```mermaid
flowchart LR
    other["任意线程"] -->|"post* / submit"| queue["Worker 有界准入队列"]
    other -->|"send / complete / request_stop / defer_cleanup / defer_completion / enqueue_completion* / defer_resume（不受队列满拒绝）"| lane["Worker 完成与恢复通道"]
    queue --> worker["Worker 线程：独占 io_context，运行协程、定时器与回调"]
    lane --> worker
    worker -->|"run_blocking：只传自有数据"| pool["blocking_pool 线程"]
    pool -->|"one_shot 交付，回到原 Worker 恢复"| worker
```

- **Worker**：一个线程驱动一个 `asio::io_context`；`worker_ref` 是指向它的可复制稳定派发端点，不拥有 context。
- **单线程单 Worker**：一个线程不能同时运行两个 Ruvia Worker，否则抛 `std::logic_error`。
- **Worker 亲和与校验时机切分**：
  - **构造期预检**：`task_scope`、`operation_scope`、`worker_signal`、`pool_lease_scheduler`、`slot_pool` 在构造时仅校验 `worker_ref.valid()`（空句柄同步抛 `std::invalid_argument`），可在非绑定线程预构造；非空 `task_scope`、`operation_scope` 或仍链入作用域的 `capability_link` / 冷 `task` 在非绑定 Worker 线程关闭或析构触发 `std::terminate()`。
  - **调用期同步校验 `worker.is_current()`（异线程立即同步抛 `std::logic_error`）**：创建冷等待物的 `task_scope::join()`、`worker_signal::wait()`（二者在 `await_ready()` 再次校验），以及同步亲和入口 `task_scope::spawn`、`operation_scope::attach`、`capability_link` / `capability_registration` 有参构造与 `bind`、`client_lifecycle::require_ready`、`worker_signal::notify`、`worker_timer_registration::schedule`、`wait_bounds::start`、`worker_single_wait_awaiter::start`、`worker_cancellation_target::next_operation_id`、`worker_cancellation_registration` 构造、`operation_interrupt` 构造 / `bind`、`slot_pool::cancellation_guard` 构造与 `slot_pool::arm_deadline`。
  - **`co_await` 启动期校验（创建冷等待物或冷 `task` 时不检亲和，推迟至 `await_ready` / `await_suspend` / 协程体首部抛 `std::logic_error`）**：`operation_scope::close_and_join()`、`sleep_for` / `sleep_until`、`channel_receiver::receive`、`channel_sender::send_wait`（非空发送端要求在**任意某个** Worker 线程启动）、`one_shot_receiver::wait`、`pool_lease_scheduler::acquire`、`slot_pool::acquire`、`run_blocking` / `run_blocking_joined`、`root_task::await`、`worker_runtime::async_join`、`client_lifecycle::connect` / `shutdown`、`async_asio(worker, initiate)`，以及经 `operation_scope::attach` 绑定的冷 `task<T>`。
  - **单 Worker 无锁同步成员（跨线程并发调用无运行时检查、属数据竞争 UB）**：`pool_lease_scheduler` 与 `slot_pool` 的 `try_acquire()`、`release()`、`close()`、`closed()` / `closing()` 及槽位状态方法，以及 `task_scope` 的 `size()`、`empty()` 与停止控制。
- **跨线程安全入口**：`worker_ref` 的投递与延迟/侵入式完成方法、`event_loop` 的提交/上报/清理/停机注册、`channel_sender::send` / `close`、`one_shot_completion::complete`、`stop_source::request_stop`、`blocking_pool::post`、`event_loop_pool::request_stop`、`event_loop_attachment::request_stop`，以及非 Worker 线程上的 `root_task::wait` / `wait_for` / `take_value`（Worker 线程内改用 `root_task::await`）。
- **跨线程数据**：只传独立所有权数据或不可变快照；不得把 Worker 局部状态的引用交给其他线程。
- **停止回调线程**：停止回调在请求停止的线程执行；影响 Worker 状态时只投递操作 id / 代际，由 Worker 自行校验（见 [`worker_cancellation.h`](#api-worker-cancellation-h)）。
- **阻塞卸载**：阻塞或 CPU 密集型调用必须经 [`run_blocking`](#api-blocking-pool-h) 卸载；闭包按值或移动拥有全部输入，严禁访问 Worker 局部状态。Web 请求上下文的封装入口见 [ruvia-web.md](ruvia-web.md#api-context-h)。
- **锁外执行**：用户回调、负载移动与析构均在内部互斥锁外执行；[`worker_wait_slot`](#api-worker-wait-h) 的组合协议是唯一要求调用方持锁的公开构件。

### 2.2 惰性任务与冷操作

**任务状态**：

| 状态 | 进入方式 | 可直接析构 | 说明 |
| --- | --- | --- | --- |
| 空 | 被移动后的源 | 是 | `valid() == false`；`co_await` 抛 `std::logic_error` |
| 冷（cold） | 调用协程函数 | 未挂接作用域可任意线程析构；仍链入活跃 `operation_scope` 时仅限绑定 Worker（异线程析构触发 `std::terminate()`） | 已分配帧，函数体未执行；析构销毁帧与已移入的参数 |
| 已过期（expired） | 挂接至已关闭 `operation_scope`，或冷帧被 `close()` / `seal()` / `close_and_join()` 提前回收 | 是（任意线程安全） | `valid() == false`；`co_await` 抛 `std::logic_error("capability operation scope has expired")` |
| 已启动（started） | `co_await std::move(t)`、`event_loop::submit`、`task_scope::spawn`、`async_start` / `as_awaitable` | 否：析构或移动触发 `std::terminate()` | 必须运行到完成 |
| 已完成 | 协程到达 `final_suspend` | 是 | 结果被提取后帧随宿主回收 |

- **协作式取消**：取消只能经停止令牌、`task_scope::request_stop()` 或 `operation_options::stop_token_` 请求；请求后仍必须 `co_await` 或 `join` 等待任务退出。
- **放弃根任务**：析构未 `take_value()` 的 `root_task` 不销毁挂起帧。事件循环继续拥有任务直到完成，并在停机退役前销毁仍由循环独占的结果，使结果析构提交的 `defer_cleanup` 得以执行。未观察的失败交给循环失败出口。
- **宿主绑定任务**：Web 请求、客户端、数据库与 Redis 等宿主通过 [`operation_scope::attach`](#api-operation-scope-h) 将任务控制块挂接到操作域并返回同一 `task<T>`，保持全库统一单指针任务句柄（`sizeof(task<T>) == sizeof(void*)`）。
- **冷操作等待物**：`task_scope::join_operation`、`operation_scope::join_operation`、`sleep_operation`、`channel_receive_operation`（即 `channel_receiver::receive_operation`）、`channel_send_operation`、`one_shot_receiver::wait_operation`、`worker_signal::wait_operation`、`pool_lease_acquire_operation`、`slot_pool::acquire_awaiter` 遵循同一规则（[`asio_completion_awaiter`](#api-asio-bridge-h) 除**不可移动**外共享同套单次、禁取址与挂起析构守卫规则）：
  - **单次**：只能 `co_await` 一次，第二次抛 `std::logic_error`。
  - **移动**：仅进入 `await_ready()` 启动前可移动；移动已启动（含未挂起同步完成）的等待物触发 `std::terminate()`。
  - **取址**：一元 `operator&` 已删除，防止保存已发布的等待物地址。
  - **丢弃**：未启动即析构不消费数据、不进入等待队列；`worker_signal::wait_operation`、`pool_lease_acquire_operation` 与 `slot_pool::acquire_awaiter` 从冷构造起即占用所属信号或调度器直至析构或移出（冷等待存活期间销毁宿主同样触发 `std::terminate()`），见 [7.4](#api-worker-signal-h)、[7.5](#api-pool-lease-h)、[7.6](#api-slot-pool-h)。
  - **启动与挂起守卫**：`co_await` 时才读取状态并开始计时；可具名保存后再 `co_await op;`。一旦 `await_suspend` 真挂起，在进入 `await_resume()` 之前（含完成事件已排入恢复队列但尚未恢复的窗口）销毁等待物一律触发 `std::terminate()`。

### 2.3 同线程延迟唤醒

同一 Worker 上的挂起等待通常经完成通道投递到**后续事件循环轮次**；触发方的调用栈先返回，连续释放、关闭或通知不会形成递归链。

| 事件源 | 唤醒方式 |
| --- | --- |
| `channel_sender::send` / `close`、接收方释放槽位、Worker 停机 | 接收方或等待发送方经各自 Worker 的侵入式完成通道在后续轮次恢复 |
| `one_shot_completion::complete`、`one_shot_receiver::close` | 等待方经绑定 Worker 的侵入式完成通道在后续轮次恢复 |
| `pool_lease_scheduler::release` / `close` | 在调用返回前提交槽位或 `closed`，协程经完成通道在后续轮次恢复 |
| `worker_signal::notify` | 摘下全部等待者，按 FIFO 顺序经完成通道在后续轮次恢复 |
| `task_scope` 子任务完成 | 在后续轮次结算失败、回收帧；最后一个子任务结算后，另行投递已挂起的 `join`。若外部循环已解除挂载，则在当前的子任务结算轮次完成 `join` |
| `operation_scope::close_and_join` | 最后一个已启动挂接操作与能力清理回调退役后，经完成通道在后续轮次恢复（外部循环已脱离上下文时内联恢复） |
| 停止令牌触发（等待已挂起） | 在请求线程持锁提交 `cancelled`，恢复经绑定 Worker 延迟执行 |
| 通道收发、`one_shot` 接收、连接池租约获取超时 | 先摘除等待者并提交 `timed_out`，再在绑定 Worker 的后续轮次恢复 |
| `worker_timer_registration::cancel_and_notify` | 在 Worker 自身线程调用时投递完成回调，不重入 |
| `worker_ref::defer_completion` / `enqueue_completion` | 后续轮次执行，不内联 |

- **直接恢复例外**：`co_await task` 以对称转移启动子任务，子任务完成后直接恢复等待方。
- **无需挂起**：`await_ready` 已能裁决的结果（数据就绪、已关闭、已取消、已过期）直接完成，不挂起也不跳转轮次。
- **顺序与进展**：同一线程发出的 `defer_resume` 按请求顺序执行；不同线程之间无顺序。完成回调持续入队时，已排队的协程恢复仍能得到执行，不必等待完成队列清空。
- **运行义务**：事件循环在执行前被销毁时，已投递的恢复被丢弃、协程永不恢复；Worker 必须运行到其准入的全部操作完成。

### 2.4 输入拥有化与借用

- **协程参数**：`task` 协程的按值参数在调用时移入协程帧，冷任务也拥有它们；引用参数与协程 lambda 的捕获只被借用，必须存活到任务完成。协程 lambda 不应带捕获，输入改用按值参数传入（见 [1.3](#13-最短接入)）。
- **入口拥有化**：跨越挂起点的公开异步入口与长寿命池在构造/返回前拥有其端点或输入：`run_blocking` / `run_blocking_joined` 按值持有 `worker_ref`、`fn` 与 `operation_options`；`pool_lease_scheduler` 与 `slot_pool` 按值接收并保留稳定的 `worker_ref` 端点；`worker_timer_registration::schedule` 仅持有底层派发器的弱引用而不借用调用方 `worker_ref` 对象；`channel_sender::send_wait` 持有待发送值；`pool_lease_scheduler::acquire` 复制 `operation_options`。
- **转发边界**：无额外语义的任务转发直接返回底层 `task`；跨挂起保活、取消绑定、RAII、异常收敛与结果转换仍保留必要的协程帧。
- **借用宿主**：以下 API 只借用调用方提供的宿主，宿主必须地址稳定并覆盖借用期；临时量入口一律 `= delete`（`void` 返回的自捕获方法标注 `RUVIA_LIFETIME_CAPTURE_BY_THIS`，其余标注 `RUVIA_LIFETIMEBOUND`）。

| API | 借用对象 | 已删除的入口 |
| --- | --- | --- |
| `event_loop_attachment(asio::io_context&, ...)` | 调用方 `asio::io_context`，覆盖挂载寿命 | — |
| `asio_context(loop)` / `asio_context(runtime)` | 循环或 `worker_runtime` 底层 `asio::io_context` 引用 | `asio_context(event_loop&&)`、`asio_context(const event_loop&&)`、`asio_context(worker_runtime&&)` |
| `task_scope(const worker_ref&)` | `worker_ref`，覆盖作用域寿命 | `task_scope(worker_ref&&)`、`task_scope(const worker_ref&&)` |
| `operation_scope(const worker_ref&)` | `worker_ref`，覆盖作用域寿命 | `operation_scope(worker_ref&&)`、`operation_scope(const worker_ref&&)` |
| `capability_link::bind` / `capability_registration::bind` | `operation_scope` 与宿主对象 | `bind(...) &&` |
| `client_lifecycle(owner_type&, const event_loop&, ...)` | `owner_type` 与 `event_loop`，覆盖生命周期 | `client_lifecycle(owner_type&, event_loop&&, ...)`、`client_lifecycle(owner_type&, const event_loop&&, ...)` |
| `worker_group::add(worker_runtime&)` | 成员 `worker_runtime`，覆盖组寿命 | — |
| `worker_signal(const worker_ref&)` | `worker_ref`，覆盖信号寿命 | `worker_signal(worker_ref&&)`、`worker_signal(const worker_ref&&)` |
| `sleep_for` / `sleep_until` | `worker_ref`，覆盖返回的 `sleep_operation` | 两个函数各自的 `worker_ref&&` 与 `const worker_ref&&` 重载 |
| `wait_bounds::start` | `worker_ref`，直到 `wait_bounds` 析构 | `start(const worker_ref&, const char*) &&`、`start(worker_ref&&, const char*) &`、`start(const worker_ref&&, const char*) &` |
| `pool_lease_acquire_operation` / `slot_pool::acquire_awaiter` | 所属调度器或 `slot_pool`，以及 `set_on_leave<fn>(target)` 的左值 `target` | `acquire(...) &&`、`set_on_leave<fn>(target&&)` |
| `slot_pool(owner_type&, ...)`、`lease_guard` / `cancellation_guard` / `deadline_kind` | `slot_pool` 借用 `owner_type&`；守卫借用 `slot_pool&`；`deadline_kind` 返回槽位内部类别指针 | `deadline_kind(std::size_t) const&&` |
| `channel_receiver::receive`、`one_shot_receiver::wait` | 接收端（接收端销毁即关闭等待） | `receive(...) &&`、`wait(...) &&` |
| `event_loop::worker() const&` | 返回循环内部端点的引用 | `worker() const&& = delete` |
| `linked_operation_options::options()` | 返回内部选项的引用 | `options() const&&` |
| `worker_cancellation_registration` | `shared_ptr` 所指目标与 `identity` 槽位 | 以 `shared_ptr&&` / `const shared_ptr&&` 构造 |
| `operation_lane_lease(bool&)` / `acquire_operation_lane(bool&, ...)` | 调用方 `bool& active` 互斥状态位，覆盖租约寿命 | — |
| `operation_interrupt` | `operation_interrupt_source`、`worker_ref`、`target` 与 `operation_name` | 右值 `source`、`worker_ref` 与 `target` 构造/`bind` 重载 |
| `function_ref` | 左值可调用对象、函数指针/引用或 `move_only_function` | 右值可调用对象与右值 `move_only_function` |

- **左值限定宿主**：`task_scope`、`worker_runtime`、`delivery_result`、`wait_result`、`blocking_result`、`root_task` 等以 `&` / `const&` 暴露借用访问，并删除右值重载；右值只经 `take_*()` 提取。各节“已删除重载”列出完整清单。

### 2.5 错误模型

| 类别 | 形状 | 示例 |
| --- | --- | --- |
| 正常推进、背压与终止状态 | 状态枚举 / 结果类型，拒绝时退回未消费负载 | `post_status::queue_full`、`channel_send_status::full`、`one_shot_complete_status::in_progress`、`wait_status::closed`、`blocking_status::timed_out`、`sleep_status::cancelled` / `worker_stopping` |
| 本地参数或配置错误 | `std::invalid_argument`、`std::length_error`、`std::out_of_range` | 零容量通道、零容量池（`pool_lease_scheduler` / `slot_pool`）、零队列容量、空工作回调（空可调用对象作为数据值时仍可交付或退回）、非正 `operation_timeout`、无效 `worker_ref`、越界 `event_loop_pool::loop(index)` |
| 时序或亲和误用 | `std::logic_error` | 不在绑定 Worker 上启动、重复 `co_await`、在 Worker 线程同步等待 `root_task`、在自身 Worker/池线程/投递预留上 `join()`、从被移空的接收端取 `worker()`、启动空 `task` |
| 停机期间注册新状态 | `std::runtime_error` | 在已停止接收的 Worker 上 `make_channel` / `make_one_shot` / `on_stop` |
| 严格入口的拒绝 | 专用异常 | `blocking_operation_rejected`、`asio_abandoned_completion`（`event_loop_submit_rejected` 仅于已准入根任务在运行前因循环停机而被丢弃时抛出） |
| 任务或回调自身的异常 | 原样保存并在消费点重抛 | `co_await`、`root_task::take_value` / `await`、`task_scope::join`、`blocking_result::value` |
| 分配失败 | `std::bad_alloc` | 协程帧、状态块、超出内联存储的可调用对象 |
| 生命周期违约 | `std::terminate()` | 销毁或移动已启动未完成的 `task`、移动已启动或销毁已挂起未进入 `await_resume()` 的等待物、`async_asio` 发起闭包在交接处理器后抛异常、销毁仍有活动子任务的 `task_scope`、销毁仍有已租出槽位的 `pool_lease_scheduler` / `slot_pool`、在池线程/投递预留/绑定 Worker 上析构 `blocking_pool`、调用空 `move_only_function` / `function_ref` |
| 无主失败 | [`report_unhandled_failure`](#api-failure-report-h) | 被放弃根任务在无失败出口时、`task_scope` 未 join 的子任务失败、`blocking_pool::post` 回调抛异常、未 join 池或客户端后台关闭的未观测失败 |

- **统一成功谓词**：`delivery_result`、`wait_result`、`blocking_result` 与 `asio_completion` 统一提供 `ok() const noexcept`，分别等价于 `accepted()`、`has_value()`、`completed()` 与 `!code()`。
- **投递回调退役**：`worker_ref::post*`、`defer_completion`、`event_loop::defer_cleanup` 与 `blocking_pool::post` 的任务返回或抛出后，在队列锁外原位销毁，不再调用目标的移动构造函数。准入及交付前仍可能移动目标。
- **投递回调失败**：经 `worker_ref::post*` / `defer_completion` 投递到 Worker 的回调若抛出异常，即为该 Worker 的运行时失败；失败交给其失败出口（池、挂载或 `worker_runtime` 钩子），Worker 停止接收，队列中尚未执行的回调被销毁而不调用。相比之下，直接经 [`blocking_pool::post`](#api-blocking-pool-h) 投递的回调抛异常不会停止阻塞池，而是以 `"blocking pool task"` 交由 `report_unhandled_failure` 上报。

### 2.6 成功、错误、取消与回收

| 原语 | 成功 | 错误 | 取消 / 超时 / 停机 | 回收 |
| --- | --- | --- | --- | --- |
| `co_await task<T>` | 返回 `T` | 重抛协程异常 | 仅协作式 | 结果移出后，`co_await` 表达式结束时回收帧 |
| `async_start` | 处理器收到值 | 处理器收到 `std::exception_ptr` | 仅协作式 | 帧与操作状态先回收，再调用处理器 |
| `root_task<T>` | `take_value() &&` 返回 `T` | 重抛；已准入但因停机未运行时为 `event_loop_submit_rejected(stopping)` | 放弃后循环继续运行 | 共享状态由句柄与循环共同持有，`take_value()` 提取后释放值 |
| `task_scope` | `join` 正常返回 | 重抛首个子任务失败，其余不等价失败上报 | 首个失败自动 `request_stop()` | 子任务帧在结算轮次回收，先于 `join` 恢复 |
| `channel` 接收 | `wait_result` 持值 | 负载移动异常从 `co_await` 抛出，槽位归还 | `closed` / `worker_stopping` / `timed_out` / `cancelled` | 值移出后槽位立即归还；`close()` 在调用线程销毁缓冲值 |
| `channel` 发送 | `sent` | 负载移动异常抛出，预留槽位归还 | `full` / `closed` / `worker_stopping` / `timed_out` / `cancelled`，均退回值 | 未交付值经结果退回调用方 |
| `one_shot` | `completed`；等待方取得值 | 构造值失败抛出且可重试；接收端移动失败时异常交给接收端，值视为已消费 | `already_completed` / `in_progress` / `receiver_closed` / `worker_stopping`；等待 `closed` / `worker_stopping` / `timed_out` / `cancelled` | 接收端关闭时销毁未消费值 |
| `sleep_operation` | `elapsed` | 误用抛 `std::logic_error` | `cancelled` / `worker_stopping` | 定时器注册随操作析构 |
| `pool_lease_acquire_operation` | 槽位下标 | 误用抛 `std::logic_error` | `closed` / `cancelled` / `worker_stopping` / `timed_out` | 槽位由调用方 `release()` 归还 |
| `run_blocking` | `blocking_result` 持值 | 结果 `failed()`，`value()` 重抛 | `queue_full` / `pool_stopped` / `worker_stopping` / `cancelled` / `timed_out` / `unavailable` | 迟到结果在池线程上丢弃 |
| `worker_signal` 等待 | 返回 | 误用抛 `std::logic_error` | 无取消；必须由 `notify()` 完成 | 信号析构前所有等待必须完成 |

### 2.7 超时与取消输入

- **唯一入参**：有上限的操作以末位 `operation_options options = {}` 作控制参数，没有截止期平行重载；参数顺序为 `(worker, 对象…, 控制)`。适用：`channel_receiver::receive`、`channel_sender::send_wait`、`one_shot_receiver::wait`、`pool_lease_scheduler::acquire`、`run_blocking`、`worker_single_wait_awaiter`。
- **上限与目标**：上限（bound）一律是 [`operation_timeout`](#api-operation-options-h)，非正相对值在构造时即抛 `std::invalid_argument`；睡眠时长是目标（target）而非上限，`sleep_for` / `sleep_until` 末位为 `stop_token = {}`，非正时长立即 `elapsed`。
- **计时起点**：相对上限自 `co_await` 启动计时；绝对截止期原样使用，可与调用方其他阶段共享。
- **已取消 / 已过期**：已过期的绝对截止期不是错误。接收与等待已有可交付结果时仍优先交付，无结果才以 `cancelled` / `timed_out` 结束；准入型操作 `channel_sender::send_wait` 与 `run_blocking` 则在预留槽位或投递工作前检查启动时已请求的取消与已过期的截止期，拒绝新工作。
- **嵌套预算**：已启动操作把剩余预算交给嵌套操作时传 `{.timeout_ = deadline.timeout()}`（同一绝对截止期），不重新折算为相对时长。
- **合并**：`override_operation_options` 只收紧上限并以显式 token 替换原 token；合并时仅复制实际继承的 token，覆盖值直接移入。累计取消只经 `linked_operation_options`。出站客户端的 `with_options` 沿用同一规则，见 [ruvia-web.md](ruvia-web.md#api-http-client-h)。
- **配置时长**：配置输入（超时、心跳、探活）使用 [`timeout_duration`](#api-timeout-duration-h)；未配置用 `std::nullopt` 表示，零或负值不能代替未配置。缓存 TTL、会话有效期与限流窗口不属于该契约。
- **显式解包**：`timeout_duration` 读取计数用 `.value().count()`；与经过时长比较前必须 `.value()`，混合类型比较不可编译。

### 2.8 内存与分配器

以下描述默认的 mimalloc 后端；显式选择系统分配器时，Core 的内部存储也使用系统分配器。

- **原生分配**：全库使用标准容器，不设 `std::pmr` 包装层、`mi_heap_t`、Worker 级池、尺寸类、空闲块或协程帧缓存；分配直接落在调用线程的 mimalloc 线程堆，可在任意线程释放。
- **协程帧**：调用协程时建立帧；编译器可省略独立的帧分配。控制块通常与帧共用一次分配，无法复用时单独分配。分配失败在返回 `task` 前抛 `std::bad_alloc`；支持过对齐结果类型。
- **停止状态**：`stop_state` 仅在首次调用 `stop_source::token()` 时惰性分配（来自进程生命周期的 mimalloc 资源），未观察令牌的源全程零堆分配；分配后最后一个持有者可在任意线程（含分配线程退出后）释放。
- **小对象内联**：`move_only_function` 内联不超过 `3 * sizeof(void*)` 的目标；内部取消、定时与唤醒回调均落在内联存储内，注册不分配。
- **非 Windows 接管**：mimalloc 普通 `override` 接管 `malloc` / `free` 与全局 `new` / `delete`，不得叠加另一套全局分配器替换；Windows 保持静态 CRT 与普通 mimalloc 依赖。
- **Linux triplet**：`x64-linux` 与 `x64-linux-musl` 为 mimalloc 设置 `-DMI_NO_THP=ON`；`x64-linux-musl` 另设 `-DMI_LIBC_MUSL=ON`。
- **手动收集**：mimalloc 回收参数保持默认；空闲 Worker 可在自身线程调用 [`collect_thread_heap()`](#api-worker-runtime-h)。

---

## 3. 协程与任务

<a id="api-task-h"></a>
### 3.1 `task.h`

源码：[../ruvia-core/include/ruvia/task.h](../ruvia-core/include/ruvia/task.h)。结构化惰性协程所有者及其等待物；状态与取消规则见 [2.2](#22-惰性任务与冷操作)。

**`template <typename T> class [[nodiscard]] task final`**

| 声明 | 契约 |
| --- | --- |
| `using value_type = T;` | 结果类型；`T` 可为 `void`，不得为引用（`static_assert` 拒绝） |
| `using promise_type = detail::task_promise<T>;` | 协程协议所需；promise 为实现细节，不直接使用 |
| `using coroutine_type = std::coroutine_handle<promise_type>;` | 协程句柄类型 |
| `task() = delete;` | 只能由协程调用产生 |
| `task(const task&) = delete;`、`task& operator=(const task&) = delete;` | 唯一所有者 |
| `task(task&& other) noexcept;` | 转移帧所有权，移后源变为空任务（`valid() == false`，析构与再次移动安全，对其 `co_await`、`task_scope::spawn`、`operation_scope::attach`、`async_start` 抛 `std::logic_error`）；移动已启动未完成的任务，或在绑定 `operation_scope` 清理冷帧重入期间（冷参数析构中）移动该任务，均触发 `std::terminate()` |
| `task& operator=(task&&) = delete;` | 禁止覆盖赋值，避免隐式销毁已启动帧 |
| `~task();` | 空、未挂接作用域的冷任务、已由作用域过期的空壳句柄或已完成任务可在任意线程安全析构；**仍链入活跃 `operation_scope` 的冷 `task<T>` 在非绑定 Worker 线程析构**，或已启动未完成时析构，均触发 `std::terminate()` |
| `[[nodiscard]] bool valid() const noexcept;` | 是否持有非空且未过期的协程句柄 |
| `[[nodiscard]] task_awaiter<T> operator co_await() &&;` | 启动任务；空任务、作用域已过期、重复等待或宿主绑定任务不在绑定 Worker 上均抛 `std::logic_error` |
| `[[nodiscard]] task_awaiter<T> operator co_await() & = delete;` | 拒绝等待左值任务 |
| `[[nodiscard]] task_awaiter<T> operator co_await() const& = delete;` | 拒绝等待常量左值任务 |
| `[[nodiscard]] task_awaiter<T> operator co_await() const&& = delete;` | 拒绝等待常量右值任务；只允许 `co_await std::move(t)` |

- **指针大小**：`sizeof(task<T>) == sizeof(void*)`（含 `task<void>` 与经 [`operation_scope::attach`](#api-operation-scope-h) 挂接宿主操作域的任务），仅持有一个 `std::coroutine_handle`。
- **协程体**：`task<T>` 协程以 `co_return expr;` 完成，`expr` 须可构造 `T`；`task<void>` 以 `co_return;` 或流出函数体完成；未捕获异常保存为结果。
- **结果构造**：`co_return expr` 直接在 promise 内构造 `T`，不经中间结果移动；构造异常保存为任务失败，提取结果时的移动异常向等待方传播。
- **初始挂起**：协程总在首条语句前挂起，函数体直到启动才执行。
- **过对齐**：支持过对齐结果类型；GCC 13/14 可能错位协程帧内的过对齐局部变量，此类局部量应放在独立分配的拥有型存储中。

**`template <typename T> class task_awaiter final`**：`co_await std::move(t)` 的等待物，在一个 await 表达式内拥有已启动的任务，只能由 `task` 构造。

| 声明 | 契约 |
| --- | --- |
| `task_awaiter(const task_awaiter&) = delete;`、`task_awaiter& operator=(const task_awaiter&) = delete;` | 不可复制 |
| `task_awaiter(task_awaiter&&) = delete;`、`task_awaiter& operator=(task_awaiter&&) = delete;` | 不可移动 |
| `void operator&() const = delete;` | 不可取址 |
| `[[nodiscard]] bool await_ready() const noexcept;` | 任务已完成时为真 |
| `[[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) noexcept;` | 记录续体、标记已启动，并对称转移进入子任务 |
| `[[nodiscard]] T await_resume() requires(!std::is_void_v<T>);`<br>`void await_resume() requires std::is_void_v<T>;` | 返回结果（非 `void` 结果如 `tl::expected` 强制 `[[nodiscard]]` 诊断丢弃返回值）或重抛子任务异常；随后回收帧 |

<a id="api-task-scope-h"></a>
### 3.2 `task_scope.h`

源码：[../ruvia-core/include/ruvia/task_scope.h](../ruvia-core/include/ruvia/task_scope.h)。单 Worker 亲和的结构化并发任务域。

**`class task_scope final`**

| 声明 | 契约 |
| --- | --- |
| `explicit task_scope(const worker_ref& worker_value RUVIA_LIFETIMEBOUND);` | 借用 Worker；无效 `worker_ref` 抛 `std::invalid_argument`；内部 `stop_source` 在首次调用 `token()` 时惰性分配 |
| `task_scope(worker_ref&&) = delete;`、`task_scope(const worker_ref&&) = delete;` | 拒绝临时 `worker_ref` |
| `~task_scope();` | 有活动子任务或 `join` 已启动未完成时 `std::terminate()`；全部子任务已完成但未 join 时，首个失败以上下文 `"task scope child"` 交给 `report_unhandled_failure` |
| `task_scope(const task_scope&) = delete;`、`task_scope& operator=(const task_scope&) = delete;` | 子任务节点与 join 借用作用域地址 |
| `task_scope(task_scope&&) = delete;`、`task_scope& operator=(task_scope&&) = delete;` | 同上 |
| `void spawn(task<void>&& task) &;` | 须在绑定 Worker 调用；在调用栈内立即启动子任务直到其首次挂起。接管前校验作用域、任务状态和 Worker 亲和；失败抛 `std::logic_error` 且不移走任务。 |
| `void spawn(task<void>&&) && = delete;` | 拒绝临时作用域 |
| `void request_stop() & noexcept;` | 请求作用域停止令牌（停止控制与下方计数查询均属绑定 Worker 亲和状态，不可跨线程并发调用） |
| `[[nodiscard]] stop_token token() const&;` | 观察作用域令牌（不请求停止）；首次调用惰性创建共享停止状态（可能抛 `std::bad_alloc`） |
| `[[nodiscard]] bool stop_requested() const& noexcept;` | 令牌是否已请求停止 |
| `[[nodiscard]] std::size_t size() const& noexcept;` | 活动子任务数（单 Worker 无锁状态，含正在准入的 `spawn`） |
| `[[nodiscard]] bool empty() const& noexcept;` | `size() == 0`（单 Worker 无锁状态） |
| `void request_stop() && = delete;` | 拒绝临时作用域 |
| `stop_token token() const&& = delete;` | 同上 |
| `bool stop_requested() const&& = delete;` | 同上 |
| `std::size_t size() const&& = delete;` | 同上 |
| `bool empty() const&& = delete;` | 同上 |
| `[[nodiscard]] join_operation join() & RUVIA_LIFETIMEBOUND;` | 调用创建冷等待物时即同步校验 `worker_.is_current()`（异线程立即同步抛 `std::logic_error`）；单次 join 限制推迟至 `await_ready()` 检查 |
| `join_operation join() && = delete;` | 拒绝临时作用域 |

**`class task_scope::join_operation final`**：冷操作规则见 [2.2](#22-惰性任务与冷操作)。

| 声明 | 契约 |
| --- | --- |
| `join_operation(const join_operation&) = delete;` | 不可复制 |
| `join_operation& operator=(const join_operation&) = delete;`、`join_operation& operator=(join_operation&&) = delete;` | 不可赋值 |
| `join_operation(join_operation&& other) noexcept;` | 仅进入 `await_ready()` 前可移动（移后源析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；**一旦进入过 `await_ready()`（含无活动子任务同步完成或已 `await_resume()` 完成），移动均触发 `std::terminate()`** |
| `~join_operation();` | 已挂起但尚未进入 `await_resume()`（含最后一个子任务已排入恢复队列）即被销毁时触发 `std::terminate()` |
| `void operator&() const = delete;` | 不可取址 |
| `[[nodiscard]] bool await_ready();` | 须在绑定 Worker；作用域已被 join 时抛 `std::logic_error("task scope can only be joined once")`；无活动子任务时直接完成 |
| `void await_suspend(std::coroutine_handle<> continuation) noexcept;` | 独占作用域并关闭 `spawn` |
| `void await_resume();` | 重抛首个子任务失败；作用域不再持有已交付的异常 |

- **冷 join**：未启动的 `join_operation` 不关闭 `spawn`；启动后作用域只能 join 一次。
- **失败策略**：首个子任务失败使作用域自动 `request_stop()`；之后与其不等价（见 [`equivalent_failures`](#api-failure-report-h)）的失败以 `"additional task scope child"` 上报，等价失败被合并。
- **令牌传递**：作用域不会把令牌自动注入子任务；子任务需显式接收 `token()` 并协作退出。
- **寿命**：作用域与 Worker 必须存活到 join 完成和全部子任务完成。

<a id="api-asio-bridge-h"></a>
### 3.3 `asio_bridge.h`

源码：[../ruvia-core/include/ruvia/asio_bridge.h](../ruvia-core/include/ruvia/asio_bridge.h)。双向桥接 `task<T>` 与 standalone Asio：既支持把回调式 Asio 异步操作适配为 Ruvia 协程等待物（含 Worker 亲和版本），也支持把 `task<T>` 作为 Asio 异步操作启动或适配为 `asio::awaitable<T>`，并承接外部 `asio::io_context` 挂载（`event_loop_attachment`、`event_loop_runner_guard`）与原生执行器/上下文访问（`asio_context`、`asio_executor`）。（Asio IP/TCP 端点解析与 `close_socket` 见 [ruvia-web.md `asio_ip_endpoint.h`](ruvia-web.md#api-asio-ip-endpoint-h)。）

**`template <typename result_type> class asio_completion final`**：拥有 `std::error_code` 与（非 `void` 时的）部分进度结果（如已传输字节数），不可赋值。

| 声明 | 契约 |
| --- | --- |
| `explicit asio_completion(std::error_code code) noexcept requires std::is_void_v<result_type>;` | 仅 `void` 完成 |
| `asio_completion(std::error_code code, result_type value) noexcept(std::is_nothrow_move_constructible_v<result_type>) requires(!std::is_void_v<result_type>);` | 同时保存错误码与结果 |
| `asio_completion(const asio_completion&) = default;`<br>`asio_completion(asio_completion&&) noexcept(std::is_void_v<result_type> \|\| std::is_nothrow_move_constructible_v<result_type>) = default;` | 跟随 `result_type` 的复制/移动语义；移动后 `code()` / `ok()` / `failed()` 不变，非 `void` 结果处于 `result_type` 自身的移动后状态 |
| `asio_completion& operator=(const asio_completion&) = delete;`、`asio_completion& operator=(asio_completion&&) = delete;` | 不可赋值 |
| `[[nodiscard]] std::error_code code() const noexcept;` | 完成错误码 |
| `[[nodiscard]] bool ok() const noexcept;`、`[[nodiscard]] bool failed() const noexcept;` | `!code()` / `static_cast<bool>(code())` |
| `[[nodiscard]] const result_type& value() const& noexcept RUVIA_LIFETIMEBOUND requires(!std::is_void_v<result_type>);`<br>`const result_type& value() const&& = delete;` | 左值只读借用（仅非 `void` 可用，禁止右值借用） |
| `[[nodiscard]] result_type take_value() && noexcept(std::is_nothrow_move_constructible_v<result_type>) requires(!std::is_void_v<result_type>);` | 右值提取结果（仅非 `void` 可用；提取后 `code()` / `ok()` / `failed()` 不变） |

**`class asio_abandoned_completion final : public std::runtime_error`**

| 声明 | 契约 |
| --- | --- |
| `asio_abandoned_completion();` | 固定 `what()` 为 `"Asio completion handler was abandoned without being invoked"`；底层 Asio 完成处理器未经调用即被销毁（如未运行完即销毁的外部 `io_context` 丢弃已排队处理器）时，由 `asio_completion_awaiter::await_resume()` 抛出 |

**`template <typename result_type, typename initiate_type, bool worker_bound = false> class asio_completion_awaiter final`**：`async_asio` 返回的不可移动单次等待物（跨表达式留存时经 `std::optional::emplace` 等原位构造）。

| 声明 | 契约 |
| --- | --- |
| `explicit asio_completion_awaiter(initiate_type initiate) noexcept(std::is_nothrow_move_constructible_v<initiate_type>) requires(!worker_bound);` | 未绑定 Worker 的原位构造 |
| `asio_completion_awaiter(worker_ref worker, initiate_type initiate) noexcept(std::is_nothrow_move_constructible_v<initiate_type>) requires worker_bound;` | Worker 亲和版原位构造（构造期不校验 `worker`，推迟至 `await_suspend`） |
| `~asio_completion_awaiter();` | 处于发起中、已挂起或挂起完成后尚未进入 `await_resume()` 时析构触发 `std::terminate()` |
| `asio_completion_awaiter(const asio_completion_awaiter&) = delete;`、`asio_completion_awaiter& operator=(const asio_completion_awaiter&) = delete;`<br>`asio_completion_awaiter(asio_completion_awaiter&&) = delete;`、`asio_completion_awaiter& operator=(asio_completion_awaiter&&) = delete;` | 不可复制、不可移动 |
| `void operator&() const = delete;` | 不可取址 |
| `[[nodiscard]] bool await_ready() const noexcept;` | 恒返回 `false` |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 同步校验非重复等待及（`worker_bound` 时）`worker_.is_current()` 与 `asio_executor(worker_)` 有效（违约均抛 `std::logic_error`），再调用 `initiate_`；同步完成时不挂起 |
| `[[nodiscard]] asio_completion<result_type> await_resume();` | 返回完成结果，或重抛结果构造异常 / `asio_abandoned_completion` |

- **单次处理器与异常守卫**：向 `initiate_` 传入带弃置检测的单次仅移动处理器（对已被移走或已调用的处理器再次调用 `operator()` 立即 `std::terminate()`）。若 `initiate_` 抛出异常，处理器必须**既未被保留在存活队列中，也未在抛异常前被调用过**（须已在栈展开中未经调用而析构），否则在 `await_suspend` 的 `catch` 块内**立即触发 `std::terminate()`**。
- **完成恢复上下文（回调三要素）**：单次处理器由底层 Asio 操作持有，允许发起时同步完成或发起与完成在不同线程交错；`worker_bound == false` 时，挂起后**在调用完成处理器的线程上直接内联调用 `continuation.resume()`**；`worker_bound == true` 时，处理器关联执行器固定为 `asio_executor(worker_)`，挂起后总经 `worker_.defer_resume(continuation)` 在绑定 Worker 后续轮次恢复（若此时绑定 Worker 上下文已脱离，`defer_resume` 触发 `std::terminate()`）。

**自由函数与类型别名**

| 声明 | 契约 |
| --- | --- |
| `template <typename result_type = void, typename initiate_type> [[nodiscard]] asio_completion_awaiter<result_type, std::decay_t<initiate_type>> async_asio(initiate_type&& initiate);` | 把回调式 Asio 发起闭包适配为 Ruvia 协程等待物；`initiate` 接收一个形如 `(std::error_code[, result_type])` 的处理器，`co_await` 返回 `asio_completion<result_type>` |
| `template <typename result_type = void, typename initiate_type> [[nodiscard]] asio_completion_awaiter<result_type, std::decay_t<initiate_type>, true> async_asio(const worker_ref& worker, initiate_type&& initiate);` | Worker 亲和版适配器：须在 `worker` 线程 `co_await`；向 `initiate` 传入关联执行器为 `asio_executor(worker)` 的单次仅移动处理器，挂起后总经 `worker` 完成通道恢复 |
| `[[nodiscard]] asio::io_context::executor_type asio_executor(const worker_ref& worker);`<br>`[[nodiscard]] asio::io_context::executor_type asio_executor(const event_loop& loop);` | 取得绑定 Worker 或事件循环的原生 `io_context` 执行器；空/已分离 `worker_ref` 或空/已退役 `event_loop` 抛 `std::logic_error`，停机排空期间仍可取得以完成已准入操作 |
| `[[nodiscard]] asio::io_context& asio_context(const event_loop& loop RUVIA_LIFETIMEBOUND);`<br>`[[nodiscard]] asio::io_context& asio_context(worker_runtime& runtime RUVIA_LIFETIMEBOUND) noexcept;`<br>`asio::io_context& asio_context(event_loop&&) = delete;`、`asio::io_context& asio_context(const event_loop&&) = delete;`、`asio::io_context& asio_context(worker_runtime&&) = delete;` | 取得循环或 `worker_runtime` 底层 `asio::io_context` 引用供原生 Asio 互操作；借用宿主底层存储（宿主须活过其上全部 I/O），空或已退役循环抛 `std::logic_error` |
| `template <typename T> using task_completion_result = std::conditional_t<std::is_void_v<T>, std::exception_ptr, std::variant<T, std::exception_ptr>>;` | 值在前、失败在后；`void` 任务直接以 `std::exception_ptr` 满足 Asio disposition |
| `template <typename T, typename completion_token_type> auto async_start(task<T>&& task_value, completion_token_type&& token);` | 完成签名：`void` 为 `void(std::exception_ptr)`，否则为 `void(task_completion_result<T>&&)` |
| `template <typename T> [[nodiscard]] asio::awaitable<T> as_awaitable(task<T>&& task_value);` | 供 `co_spawn` 等 Asio 协程所有者使用；失败时从 awaitable 重抛；`void` 任务不增加包装帧 |

- **结果移动异常**：`async_start` 把交付给处理器之前的移动异常放入 `task_completion_result<T>`；`as_awaitable` 从 `co_await` 重抛。对可能抛出移动异常的 `T`，使用 `as_awaitable` 而不是直接把 `asio::use_awaitable` 传给 `async_start`，避免在 Asio 的完成处理器内移动结果。
- **启动线程与 Worker 保活**：`async_start` 在实际发起的线程内联启动任务；`deferred` 等延迟令牌构造时不启动。仍绑定 `operation_scope` 的冷任务须在所属 Worker 创建 Asio 操作并发起，接管前的亲和错误抛 `std::logic_error` 且不移走任务。发起空任务或作用域已失效的任务时抛 `std::logic_error`，不调用完成处理器。在 Worker 启动的任务会保活该 Worker 至结果提取与帧回收完成。
- **交付**：`async_start` 保持处理器关联执行器的工作守卫，并总是经该执行器 `asio::post` 交付，即使任务同步完成；操作状态使用处理器关联分配器。
- **回收顺序**：交付前先提取结果并回收协程帧与操作状态，再调用处理器；拥有型处理器可在析构中安全发布外部就绪。

**`struct event_loop_attachment_options final`**

| 字段 | 默认值 | 契约 |
| --- | --- | --- |
| `std::size_t queue_capacity_` | `1024` | 有界准入队列容量；`0` 或超过 `SIZE_MAX / 2` 抛 `std::invalid_argument` |
| `std::variant<blocking_pool_options, blocking_pool*> blocking_pool_` | `blocking_pool_options{.thread_count_ = 1}` | 选项：挂载自行拥有一个池；指针：借用调用方的池，须比挂载存活更久；`nullptr`：循环没有池 |
| `move_only_function<void(std::exception_ptr) noexcept> failure_` | 空 | 不可抛失败接收器；空时使用 `report_unhandled_failure` |

- **失败交付**：先请求挂载停止，再在报告线程上于运行时锁外同步调用；通常是 context 线程，但 `report_failure()` 或放弃已完成根任务可在其他线程报告；调用可能并发或重入，接收器负责自身同步。
- **失败接收器寿命**：接收器可销毁挂载或循环句柄；目标在调用期间存活，并保留到最后一个循环状态持有者释放；借用捕获须覆盖该寿命，禁止捕获拥有型循环形成环；全部持有者消失后的迟到失败回落默认诊断。
- **具名选项**：带 `failure_` 的具名选项须 `std::move` 交给 `event_loop_attachment` 构造函数。

**`class event_loop_attachment final`**：把 Ruvia Worker 挂载到调用方拥有的 `asio::io_context`。

| 声明 | 契约 |
| --- | --- |
| `explicit event_loop_attachment(asio::io_context& io_context RUVIA_LIFETIMEBOUND, event_loop_attachment_options options = {});` | 直接创建并挂载到调用方 `io_context`（`io_context` 须活过挂载） |
| `~event_loop_attachment();` | 等同 `request_stop()` |
| `event_loop_attachment(const event_loop_attachment&) = delete;`、`event_loop_attachment& operator=(const event_loop_attachment&) = delete;` | 唯一所有者 |
| `event_loop_attachment(event_loop_attachment&& other) noexcept;` | 转移挂载，不触碰 context；移后源 `other.valid() == false`，析构与 `other.request_stop()` 安全无操作（不停止已转移给目标的挂载），`other.loop()` 返回无效默认 `event_loop`（`noexcept`），`other.run()` 与 `event_loop_runner_guard(other)` 抛 `std::logic_error` |
| `event_loop_attachment& operator=(event_loop_attachment&& other) = delete;` | 移动赋值会隐式停止目标挂载，故删除 |
| `[[nodiscard]] bool valid() const noexcept;` | 退役完成后为 `false` |
| `[[nodiscard]] event_loop loop() const& noexcept RUVIA_LIFETIMEBOUND;` | 挂载的循环句柄 |
| `event_loop loop() const&& = delete;` | 拒绝从临时挂载取句柄 |
| `void run() &;` | 在当前线程运行 context 并安装 Worker 身份；无效或已分离时抛 `std::logic_error`；回调可在 `run()` 期间销毁挂载，context 须存活到返回 |
| `void run() && = delete;` | 拒绝在临时挂载上运行 |
| `void request_stop() noexcept;` | 任意线程立即关闭准入，并开始退役 |

- **唯一挂载**：一个 `io_context` 只能有一个 Ruvia 挂载，重复挂载抛 `std::invalid_argument`。
- **驱动线程**：在同一个线程上调用 `attachment.run()` 即可安装 Worker 身份。若宿主直接调用 `io_context::run()` 或 `poll()`，须在该线程上先构造 `ruvia::event_loop_runner_guard guard(attachment);` 并持有至驱动调用返回，否则普通 Asio 回调中的 `worker_ref::current()` 无法取得该 Worker。
- **不越权**：挂载从不调用 `io_context::stop()`，也不重启或 join 它不拥有的 context；`request_stop()` 只退役 Ruvia 管理的工作，不取消无关操作。
- **退役序列**：与池循环相同：关闭准入 → 排空停机回调、根任务与延迟清理 → 取消定时器 → Worker 在 context 线程退役；期间挂载在 context 上保持工作，普通 `run()` 在退役与调用方自身工作都完成后返回。
- **提前销毁 context**：仅在没有已启动未完成任务、已准入的侵入式完成/恢复、停机回调或延迟清理时合法，此时 context 关闭同步退役 Worker；否则把 `std::logic_error` 报告给无主诊断并 `std::terminate()`。
- **退役后**：循环句柄失效，`asio_context()` 与 `asio_executor()` 抛 `std::logic_error`；外部 context 仍归调用方。

**`class event_loop_runner_guard final`**：调用方直接驱动外部 `asio::io_context`（而非经 `event_loop_attachment::run()`）期间，在当前线程安装并维持对应 Worker 身份的 RAII 守卫。

| 声明 | 契约 |
| --- | --- |
| `explicit event_loop_runner_guard(const event_loop_attachment& attachment);`<br>`explicit event_loop_runner_guard(const event_loop& loop);` | 在当前线程安装目标循环的 Worker 身份；空或已退役挂载/循环抛 `std::logic_error`，当前线程已运行另一 Worker 时抛 `std::logic_error`（同 Worker 嵌套允许） |
| `~event_loop_runner_guard();` | 恢复进入前的线程 Worker 身份（若期间 Worker 已脱离上下文则不恢复已退役身份） |
| `event_loop_runner_guard(const event_loop_runner_guard&) = delete;`、`event_loop_runner_guard& operator=(const event_loop_runner_guard&) = delete;`<br>`event_loop_runner_guard(event_loop_runner_guard&&) = delete;`、`event_loop_runner_guard& operator=(event_loop_runner_guard&&) = delete;` | 不可复制、不可移动 |

<a id="api-operation-scope-h"></a>
### 3.4 `operation_scope.h`

源码：[../ruvia-core/include/ruvia/operation_scope.h](../ruvia-core/include/ruvia/operation_scope.h)。Worker 亲和的宿主操作域：跟踪单个宿主（请求、客户端、会话、数据库/Redis 等）签发的 `task<T>` 与借用能力句柄，无需平行的任务包装模板，不含运行期子任务调度（运行中子任务归 [`task_scope`](#api-task-scope-h)）。

| 声明 | 契约 |
| --- | --- |
| `template <typename member_type> concept capability_expire_member` | 仅匹配形如 `void (owner_type::*)() noexcept` 的成员函数指针 |
| `template <capability_expire_member member_type> using capability_member_owner = ...;` | 提取 `member_type` 所属的宿主类型 `owner_type` |

**`class operation_scope final`**（不可复制、不可移动）

| 声明 | 契约 |
| --- | --- |
| `explicit operation_scope(const worker_ref& worker RUVIA_LIFETIMEBOUND);` | 构造期即固定并借用单个 Worker（须活过作用域）；无效 `worker_ref` 抛 `std::invalid_argument`。跨错 Worker 附加、启动、join 或注册能力均抛 `std::logic_error` |
| `operation_scope(worker_ref&&) = delete;`、`operation_scope(const worker_ref&&) = delete;` | 拒绝临时 `worker_ref` |
| `~operation_scope();` | 自动关闭作用域；空作用域（无挂接任务、无能力节点、无挂起 join）可在任意线程安全析构；若有已启动未完成或正在退役的冷帧清理操作，或在非绑定 Worker 上销毁**非空**作用域，触发 `std::terminate()` |
| `operation_scope(const operation_scope&) = delete;`、`operation_scope& operator=(const operation_scope&) = delete;`<br>`operation_scope(operation_scope&&) = delete;`、`operation_scope& operator=(operation_scope&&) = delete;` | 地址固定 |
| `void close() noexcept;` | 封闭作用域并提前销毁仍处于冷态的协程体（控制块保留至外部 `task<T>` 析构）。冷帧清理可重入 `close()`；作用域必须存活到该帧退役。空作用域在非绑定线程关闭仅置 `active_ = false`；若有已启动未完成的绑定操作，或在非绑定 Worker 上关闭**非空**作用域，触发 `std::terminate()` |
| `void seal() noexcept;` | 封闭新准入并丢弃冷帧，允许已启动操作继续运行，能力链接保持有效直到它们结束；空作用域在异线程封闭仅置 `active_ = false`，在非绑定 Worker 上封闭**非空**作用域触发 `std::terminate()` |
| `[[nodiscard]] join_operation close_and_join() & noexcept RUVIA_LIFETIMEBOUND;`、`join_operation close_and_join() && = delete;` | 创建冷等待物（`noexcept`，不校验亲和，拒绝右值作用域）；实际封闭与亲和校验在 `co_await` 启动时执行 |
| `[[nodiscard]] bool active() const noexcept;`、`[[nodiscard]] bool has_pending_operations() const noexcept;` | 是否仍活跃 / 是否有挂接操作 |
| `template <typename T> [[nodiscard]] task<T> attach(task<T> task_value) & RUVIA_LIFETIMEBOUND;`、`template <typename T> task<T> attach(task<T>) && = delete;` | 须在绑定 Worker 调用（否则抛 `std::logic_error`），空任务或已绑定/已启动任务抛 `std::logic_error`；活跃时把冷任务挂入本作用域并原样返回单指针 `task<T>`；作用域已关闭时立即销毁冷帧并返回已过期 `task<T>`（`valid() == false`，可在任意线程析构，之后 `co_await` 抛 `std::logic_error`） |

**`class operation_scope::join_operation final`**：冷操作规则见 [2.2](#22-惰性任务与冷操作)。

| 声明 | 契约 |
| --- | --- |
| `~join_operation();` | 已挂起但尚未进入 `await_resume()`（含已完成排入恢复队列的窗口）即被销毁时触发 `std::terminate()` |
| `join_operation(const join_operation&) = delete;`、`join_operation& operator=(const join_operation&) = delete;`、`join_operation& operator=(join_operation&&) = delete;` | 不可复制或赋值 |
| `join_operation(join_operation&& other) noexcept;` | 仅进入 `await_ready()` 前可移动（移后源析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；已启动或已挂起时移动触发 `std::terminate()` |
| `void operator&() const = delete;` | 不可取址 |
| `[[nodiscard]] bool await_ready();` | 须在绑定 Worker（否则抛 `std::logic_error`）；移后源或并发在途重复 join 抛 `std::logic_error`；首次启动执行 `seal()`，无待退役操作时直接完成；已完成退役后在同一绑定 Worker 上再次 `co_await close_and_join()` 幂等立即返回 `true` |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;` | 登记续体等待全部已启动操作与能力清理退役（支持清理回调重入） |
| `void await_resume() noexcept;` | 清除挂起守卫并完成退役汇合 |

**`class capability_link final`**：底层无类型侵入式能力节点。

| 声明 | 契约 |
| --- | --- |
| `capability_link() noexcept = default;` | 未绑定空节点 |
| `capability_link(operation_scope& scope RUVIA_LIFETIMEBOUND, void* target RUVIA_LIFETIMEBOUND, void (*cleanup)(void*) noexcept);` | 须在 `scope` 的绑定 Worker 调用（否则抛 `std::logic_error`）；`scope.active()` 时零分配链入作用域，已关闭时不抛异常、不链入、不调用 `cleanup` 而直接处于非活跃态 |
| `capability_link(const capability_link& other, void* target RUVIA_LIFETIMEBOUND) noexcept;`<br>`capability_link(capability_link&& other, void* target RUVIA_LIFETIMEBOUND) noexcept;` | 显式重绑新 `target` 地址（仍链入作用域时须在绑定 Worker 执行，否则 `std::terminate()`）；移动重绑后源 `other` 解链回到未绑定非活跃态（可再次 `bind`） |
| `~capability_link();` | 摘除未过期节点（不调用 `cleanup`）；**仍链入作用域时若在非绑定 Worker 线程析构，触发 `std::terminate()`** |
| `capability_link(const capability_link&) = delete;`、`capability_link& operator=(const capability_link&) = delete;`<br>`capability_link(capability_link&&) = delete;`、`capability_link& operator=(capability_link&&) = delete;` | 禁止隐式复制或移动 |
| `void require_active() const;` | 未绑定或已随作用域过期时抛 `std::logic_error` |
| `[[nodiscard]] operation_scope& scope() const& RUVIA_LIFETIMEBOUND;`、`operation_scope& scope() const&& = delete;` | 借用所属活跃作用域；未绑定或已过期抛 `std::logic_error` |
| `void bind(operation_scope& scope RUVIA_LIFETIME_CAPTURE_BY_THIS, void* target RUVIA_LIFETIME_CAPTURE_BY_THIS, void (*cleanup)(void*) noexcept) &;`<br>`void bind(operation_scope&, void*, void (*)(void*) noexcept) && = delete;` | 限左值延迟绑定；已处于活跃绑定或不在 `scope` 绑定 Worker 调用抛 `std::logic_error`；`scope` 已关闭时保持非活跃态不抛异常 |

**`template <auto expire_member> requires capability_expire_member<decltype(expire_member)> class capability_registration final`**：类型安全的侵入式能力登记节点（须声明在宿主负载成员之后以先摘链再析构，隐式复制与移动随内部 `capability_link` 一并删除）。

| 声明 | 契约 |
| --- | --- |
| `using owner_type = capability_member_owner<decltype(expire_member)>;` | 所属宿主类型 |
| `capability_registration() noexcept = default;` | 未绑定空登记 |
| `capability_registration(operation_scope& scope RUVIA_LIFETIMEBOUND, owner_type& owner RUVIA_LIFETIMEBOUND);` | 规则同 `capability_link` 有参构造（须在绑定 Worker，已关闭作用域不抛异常直接非活跃）；回调三要素：由节点无分配持有，在绑定 Worker 线程于作用域关闭/退役时调用至多一次 `(owner.*expire_member)()`（`noexcept`） |
| `capability_registration(const capability_registration& other, owner_type& rebound RUVIA_LIFETIMEBOUND) noexcept;`<br>`capability_registration(capability_registration&& other, owner_type& rebound RUVIA_LIFETIMEBOUND) noexcept;` | 宿主复制或移动时显式重绑新 `owner` 地址（活跃时须在绑定 Worker 执行，否则 `std::terminate()`）；移动重绑后源 `other` 解链回到未绑定非活跃态（调 `require_active()` / `scope()` / `attach()` 抛 `std::logic_error`，可再次调用 `other.bind(...)`） |
| `void bind(operation_scope& scope RUVIA_LIFETIME_CAPTURE_BY_THIS, owner_type& owner RUVIA_LIFETIME_CAPTURE_BY_THIS) &;`<br>`void bind(operation_scope&, owner_type&) && = delete;` | 规则同 `capability_link::bind` |
| `void require_active() const;` | 未绑定或已随作用域过期时抛 `std::logic_error` |
| `[[nodiscard]] operation_scope& scope() const& RUVIA_LIFETIMEBOUND;`、`operation_scope& scope() const&& = delete;` | 借用所属活跃作用域；未绑定或已过期抛 `std::logic_error` |
| `template <typename T> [[nodiscard]] task<T> attach(task<T> task_value) const& RUVIA_LIFETIMEBOUND;`<br>`template <typename T> task<T> attach(task<T>) const&& = delete;` | 校验活跃后把冷任务挂入所属作用域并返回 `task<T>`（未绑定、已过期或不在绑定 Worker 抛 `std::logic_error`） |

<a id="api-client-lifecycle-h"></a>
### 3.5 `client_lifecycle.h`

源码：[../ruvia-core/include/ruvia/client_lifecycle.h](../ruvia-core/include/ruvia/client_lifecycle.h)。供地址稳定的独立客户端状态块（如 `tcp_client`、`http_client`、`db_client`、`redis_client`）组合复用的单 Worker 启动、操作准入、协作式取消与事件循环停机排空状态机（零 Asio 头依赖）。

| 声明 | 契约 |
| --- | --- |
| `enum class client_phase : std::uint8_t { fresh, connecting, connected, closing, closed };` | 独立客户端五阶段原子状态 |
| `template <typename owner_type> concept client_lifecycle_owner` | 约束宿主类型：提供可转为 `std::string_view` 的静态 `client_name`、静态 `throw_not_ready()`、`shared_from_this() -> std::shared_ptr<owner_type>`、`noexcept` 的 `backend().close_now()`。`backend().connect(operation_options)`、`backend().join()`、`backend().join_after_operations()` 均为可选，若提供则须返回 `task<void>` |

**`template <typename owner_type> class client_lifecycle final`**（不可复制、不可移动；构造期静态校验 `owner_type` 满足 `client_lifecycle_owner` 约束）

| 声明 | 契约 |
| --- | --- |
| `client_lifecycle(owner_type& owner_value RUVIA_LIFETIMEBOUND, const event_loop& loop RUVIA_LIFETIMEBOUND, client_phase initial = client_phase::fresh);` | 校验 `loop.worker().valid()` 且 `initial` 不为 `connecting` / `closing`（否则均抛 `std::invalid_argument`），并在构造期自动向 `loop.on_stop(...)` 注册停机回调（要求 `owner_value` 已被 `std::shared_ptr` 托管，注册失败时回滚未发布的后端与操作域并重抛）；`initial == client_phase::closed` 时跳过停机注册并直接关闭操作域 |
| `client_lifecycle(owner_type&, event_loop&&, client_phase = client_phase::fresh) = delete;`<br>`client_lifecycle(owner_type&, const event_loop&&, client_phase = client_phase::fresh) = delete;`<br>`client_lifecycle(const client_lifecycle&) = delete;`、`client_lifecycle& operator=(const client_lifecycle&) = delete;`<br>`client_lifecycle(client_lifecycle&&) = delete;`、`client_lifecycle& operator=(client_lifecycle&&) = delete;` | 拒绝临时 `event_loop`，显式禁止复制与移动 |
| `~client_lifecycle();` | 尚未连接且未借出操作域的 `fresh` 客户端直接关闭空操作域并注销 `on_stop`，无需事件循环再运行一轮；其余情形下未进入 `closed` 或仍有挂接操作时触发 `std::terminate()`；无调用方在 `shutdown()` 中等待的后台关闭失败在关闭完成时即上报给事件循环，析构时仍未被观测才兜底经 `report_unhandled_failure` 上报 |
| `[[nodiscard]] static event_loop require_loop(event_loop loop);` | 校验循环有效，无效时抛 `std::invalid_argument` |
| `[[nodiscard]] task<void> connect(operation_options options = {});` | 仅当 `owner.backend().connect(operation_options)` 返回 `task<void>` 时可用；调用创建冷任务时同步取 `owner_.shared_from_this()`（未由 `shared_ptr` 托管抛 `std::bad_weak_ptr`），**在 `co_await` 启动时**校验绑定 Worker 亲和（异线程抛 `std::logic_error`）并执行 `fresh -> connecting -> connected`（重复连接抛 `std::logic_error`，已关闭抛 `std::runtime_error`），失败时收尾关闭并重抛启动异常 |
| `void require_ready() const;` | 须在绑定 Worker（否则抛 `std::logic_error`）且处于 `connected`（否则调用 `owner_type::throw_not_ready()`） |
| `[[nodiscard]] ::ruvia::operation_scope& operation_scope() & noexcept RUVIA_LIFETIMEBOUND;`<br>`::ruvia::operation_scope& operation_scope() && = delete;` | 借用内部操作域（拒绝右值） |
| `[[nodiscard]] stop_token token() const&;`<br>`stop_token token() const&& = delete;` | 获取客户端停止令牌（拒绝右值；首次调用惰性分配，可能抛 `std::bad_alloc`） |
| `void request_stop() noexcept;` | 跨线程幂等请求停止并关闭。启动连接前且操作域尚未借出的 `fresh` 客户端可由非绑定线程直接关闭空操作域并注销停机回调。其余情形（包括初始即 `connected` 的客户端）在绑定 Worker 上启动后端与操作域的异步收尾；跨线程通过 `loop.defer_cleanup(...)` 投递，外部挂载须继续运行至退役。无法投递且关闭尚未完成时触发 `std::terminate()`；无 `shutdown()` 等待者时关闭失败上报至事件循环 |
| `[[nodiscard]] task<void> shutdown();` | 调用创建冷任务时同步取 `owner_.shared_from_this()`（未由 `shared_ptr` 托管抛 `std::bad_weak_ptr`），**在 `co_await` 启动时**校验绑定 Worker 亲和（异线程抛 `std::logic_error`）。关闭后端准入后，依次等待连接退出、可选 `backend().join()`、`operation_scope().close_and_join()`、可选 `backend().join_after_operations()`；后一个钩子可排空操作或能力退役时移交的工作。完成收尾后重抛首个失败 |

---

## 4. 事件循环与 Worker

<a id="api-event-loop-h"></a>
### 4.1 `event_loop.h`

源码：[../ruvia-core/include/ruvia/event_loop.h](../ruvia-core/include/ruvia/event_loop.h)。事件循环句柄、根任务与自管线程池（零 Asio 头依赖；外部 `asio::io_context` 挂载与原生 `asio_context` / `asio_executor` 互操作已迁至 [`asio_bridge.h`](#api-asio-bridge-h)）。

**`template <typename T> class [[nodiscard]] root_task final`**：`event_loop::submit` 返回的跨线程等待句柄。

| 声明 | 契约 |
| --- | --- |
| `root_task(const root_task&) = delete;`、`root_task& operator=(const root_task&) = delete;` | 唯一句柄 |
| `root_task(root_task&& other) noexcept;` | 转移状态；移动后（或 `take_value()` / `await()` 后）源 `valid() == false`、`ready() == false`，析构与重赋值安全，调 `wait()` / `wait_for()` / `take_value()` 或 `co_await` 其 `await()` 抛 `std::logic_error` |
| `root_task& operator=(root_task&& other) noexcept;` | 先接管源状态，再退役旧状态；旧结果析构时改写源句柄或释放宿主不会丢失已接管任务 |
| `~root_task();` | 放弃句柄：任务继续运行；已完成或之后完成的未观察失败交给循环失败出口 |
| `[[nodiscard]] bool valid() const noexcept;` | 有状态且结果未被消费 |
| `[[nodiscard]] bool ready() const noexcept;` | 已完成且结果未被消费 |
| `void wait() const;` | 阻塞到完成；空句柄或在任意 Worker 线程调用抛 `std::logic_error` |
| `[[nodiscard]] bool wait_for(operation_timeout timeout) const;` | 有界等待，返回是否完成；相对上限自调用时计时，已过的绝对截止期只报告当前状态；空句柄或在任意 Worker 线程调用抛 `std::logic_error` |
| `[[nodiscard]] task<T> await(const worker_ref& caller, operation_options options = {}) &&;` | 在 `caller` Worker 协程内异步等待并消费结果（替代 Worker 线程内禁止的同步 `wait()` / `take_value()`）：**调用时立即按值接管 `root`**（原 `root.valid() == false`，丢弃返回的冷 `task<T>` 等同放弃根任务；`caller` 按值复制不借用），**在 `co_await` 启动返回的 `task<T>` 时**校验 `caller.is_current()` 与句柄非空/未消费（否则抛 `std::logic_error`）；未就绪时挂起等待完成，超时、取消或 `caller` 停机均抛 `std::runtime_error`（原根任务继续运行）；完成后返回 `T` 或重抛根任务异常 |
| `void await(const worker_ref&, operation_options = {}) & = delete;`、`void await(const worker_ref&, operation_options = {}) const& = delete;`、`void await(const worker_ref&, operation_options = {}) const&& = delete;` | 只允许非常量右值 `co_await std::move(root).await(caller, options)` |
| `[[nodiscard]] T take_value() && requires(!std::is_void_v<T>);`<br>`void take_value() && requires std::is_void_v<T>;` | 等待并消费结果：返回 `T` 或重抛失败；空句柄、已消费，或任务未就绪而在任意 Worker 线程调用抛 `std::logic_error`（Worker 线程内改用 `await()`） |
| `void take_value() & = delete;`、`void take_value() const& = delete;`、`void take_value() const&& = delete;` | 只允许非常量右值 `std::move(root).take_value()` |

- **`take_value()` 重入**：用户结果移动在状态锁外执行，可重入本句柄；调用期间句柄对象必须存活，移动期间替换其状态受支持。

**`class event_loop_submit_rejected final : public std::runtime_error`**

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] post_status status() const noexcept;` | `queue_full`（`what()` 为 `"event loop root task queue is full"`）或 `stopping`（`"event loop is stopping"`） |

- **构造**：只由 `event_loop` 产生；已准入但因停机未启动或队列排空销毁的根任务以它（`post_status::stopping`）完成。

**`template <typename T> using event_loop_submit_result = delivery_result<task<T>, post_status, post_status::accepted, root_task<T>>;`**：接受时以 `value()` / `take_value()` 取得 `root_task`，拒绝时以 `rejected()` / `take_rejected()` 退回冷任务（见 [5.2](#api-delivery-result-h)）。

**`class event_loop_stop_registration final`**：`on_stop` 的注册句柄。

| 声明 | 契约 |
| --- | --- |
| `event_loop_stop_registration() noexcept = default;` | 空注册 |
| `~event_loop_stop_registration();` | 等同 `reset()` |
| `event_loop_stop_registration(const event_loop_stop_registration&) = delete;`、`event_loop_stop_registration& operator=(const event_loop_stop_registration&) = delete;` | 唯一句柄 |
| `event_loop_stop_registration(event_loop_stop_registration&&) noexcept = default;` | 转移；移后源 `registered() == false`，`reset()` 与析构安全无操作 |
| `event_loop_stop_registration& operator=(event_loop_stop_registration&& other) noexcept;` | 先接管新注册再退役旧回调；旧捕获析构中重入写入的注册最终生效 |
| `[[nodiscard]] bool registered() const noexcept;` | 是否仍持有未取消、未完成且所属 Worker 执行上下文尚未脱离的有效停机回调注册（回调已完成、已取消或 Worker 已退役后返回 `false`） |
| `void reset() noexcept;` | 取消尚未开始执行 `fn()` 的回调（**即使停机已触发使回调排入延迟轮次，只要 Worker 尚未开始执行 `fn()` 仍会成功撤回且不交付**）；`fn()` 已开始执行后不再撤销且不阻塞等待，其捕获保留到异步清理完成 |

**`class event_loop final`**：指向一个 Ruvia 运行时的轻量句柄，不拥有线程，也不直接暴露 Asio 头依赖（需访问底层 `asio::io_context` 或执行器时包含 `"ruvia/asio_bridge.h"` 并调用 `asio_context(loop)` / `asio_executor(loop)`）。

| 声明 | 契约 |
| --- | --- |
| `event_loop() noexcept = default;` | 无效句柄（移动构造/移动赋值后的源亦等同此空句柄，`valid() == false`） |
| `[[nodiscard]] bool valid() const noexcept;` | Worker 执行上下文仍附着 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;` | 循环的 Worker 端点（准入、身份、投递、定时器与完成通道）；默认构造时返回空端点；引用不得比循环宿主活得久 |
| `const worker_ref& worker() const&& = delete;` | 禁止从右值循环借用 Worker 端点 |
| `void report_failure(std::exception_ptr failure) const noexcept;` | 上报终止性运行时失败，不在调用线程抛出；空指针忽略；无效句柄转 `report_unhandled_failure` |
| `template <typename fn_type> requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && move_only_function_target<void(), fn_type> [[nodiscard]] bool defer_cleanup(fn_type&& fn) const;` | 循环级冷路径资源清理，`fn` 须为 `void()` 可调用 |
| `template <typename T> [[nodiscard]] event_loop_submit_result<T> submit(task<T>&& task_value) const;` | 有界提交；支持 `void` 与任意可移动结果类型 `T` |
| `template <typename fn_type> requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && std::move_constructible<std::decay_t<fn_type>> && std::invocable<std::decay_t<fn_type>&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&>, task<void>> [[nodiscard]] event_loop_stop_registration on_stop(fn_type&& fn) const;` | 注册循环停机异步清理回调 |

- **提交准入**：`submit` 先取有界槽位，再分配完成状态并移动任务；`queue_full` 或 `stopping`（含无效循环）时不分配，原样退回冷任务。`submit` **不**在提交点同步预检 `task_value.valid()`：空或已过期的 `task<T>` 在准入成功时仍同步返回 `accepted` 的 `root_task<T>`，随后在循环线程启动轮次捕获 `std::logic_error` 存入 `root_task` 失败结果。
- **亲和拒绝**：仍绑定 `operation_scope` 的冷任务须在所属 Worker 上提交；如果准入，目标必须是同一 Worker。接管前的亲和错误同步抛 `std::logic_error`，不移走任务。
- **启动执行**：准入后根任务在循环线程的后续轮次启动；循环拥有已启动协程直到完成。
- **清理通道**：`defer_cleanup` 先对全部可空可调用对象（含 `move_only_function` 各限定签名、`function_ref`、`std::function`、函数指针、成员指针及 `std::reference_wrapper`）同步判空，空回调一律同步抛 `std::invalid_argument`（即使循环已退役或为空句柄也先校验参数）；随后绕过有界准入先取得退役保护再构造回调，未取得保护时返回 `false` 且不移动或复制 `fn`。已准入回调及其输入在循环释放执行上下文前退役。与 [`worker_ref::defer_completion`](#api-worker-ref-h) 的区别是后者服务已准入操作且不取退役保护。
- **停机回调**：`on_stop` 先把 `fn` 构造为 `move_only_function<task<void>()>`，再依次同步校验：空/已退役循环句柄抛 `std::logic_error` $\rightarrow$ 空 `fn` 抛 `std::invalid_argument` $\rightarrow$ 循环已停止接收抛 `std::runtime_error`。停机触发后在循环线程的后续轮次调用 `fn` 并运行返回的任务（不在请求停机的调用栈内执行），退役等待其完成。
- **回调异常**：`fn` 抛出、返回的任务无法启动或任务执行失败时，异常交给循环失败出口，不跳过其他停机回调。取消未开始执行的回调时在监听锁外移动并销毁目标，这些操作可请求循环停止。
- **失败出口**：`report_failure`、被放弃根任务的失败与失败的停机回调都进入同一循环失败出口：池中循环使整个池停止并由 `join()` 重抛；挂载循环请求退役并调用 `failure_`；`worker_runtime::loop()` 使该运行时失败。

**`struct event_loop_pool_options final`**

| 字段 | 默认值 | 契约 |
| --- | --- | --- |
| `std::size_t loop_count_` | `0` | `0` 选择 `std::thread::hardware_concurrency()`（至少 1） |
| `std::size_t queue_capacity_` | `1024` | 每个循环的准入队列容量；`0` 或超过 `SIZE_MAX / 2` 抛 `std::invalid_argument` |
| `worker_io_policy io_policy_` | `worker_io_policy::single_owner` | 每个循环的 `io_context` 并发提示（见 [`worker_io_policy`](#api-worker-runtime-h)） |
| `std::variant<blocking_pool_options, blocking_pool*> blocking_pool_` | `blocking_pool_options{.thread_count_ = 1}` | 选项：池拥有一个由全部循环共享的阻塞池；指针：借用，须比本池存活更久；`nullptr`：循环没有阻塞池 |

**`class event_loop_pool final`**：管理固定数量独立事件循环线程。

| 声明 | 契约 |
| --- | --- |
| `explicit event_loop_pool(event_loop_pool_options options = {});` | 创建全部循环，尚不启动线程 |
| `~event_loop_pool();` | 等待路径依赖当前线程时（见下方 `join()` 的拒绝条件）`std::terminate()`；否则 `request_stop()` + join，未被 `join()` 观察的首个失败以 `"event loop pool"` 上报 |
| `event_loop_pool(const event_loop_pool&) = delete;`、`event_loop_pool& operator=(const event_loop_pool&) = delete;` | 固定地址 |
| `event_loop_pool(event_loop_pool&&) = delete;`、`event_loop_pool& operator=(event_loop_pool&&) = delete;` | 同上 |
| `void start();` | 启动全部线程，不等待就绪；重复启动抛 `std::logic_error`；线程创建失败时停止并 join 后重抛 |
| `void request_stop() noexcept;` | 任意线程关闭全部循环准入，不等待 |
| `void join();` | 停止并等待每个 Worker 完成托管清理，重抛首个失败；从成员 Worker、自有阻塞池线程、持有相应投递预留的调用栈、成员停机通知或当前 join 的诊断回调重入时，在等待前抛 `std::logic_error`，不消费首个失败；`start()` 前调用时创建短生命期线程排空已准入工作并运行停机回调；join 后循环句柄失效，重复 join 不再重抛 |
| `[[nodiscard]] std::size_t loop_count() const noexcept;` | 循环数 |
| `[[nodiscard]] event_loop loop(std::size_t index) const;` | 越界抛 `std::out_of_range` |
| `[[nodiscard]] event_loop next_loop() noexcept;` | 原子轮转选择 |
| `[[nodiscard]] event_loop loop_for(std::uint64_t key) const noexcept;` | `key % loop_count()` |
| `[[nodiscard]] event_loop loop_for(std::string_view key) const noexcept;` | `loop_for(worker_selection_hash(key))` |

- **启动前准入**：`start()` 前 `submit` 可被准入，线程启动后执行。
- **失败策略**：任一循环失败使整个池停止；首个失败由 `join()` 重抛，其后不等价的失败以 `"additional event loop failure"` 上报。全部 Worker 线程退出后，`join()` 在汇总成员失败前关闭失败准入；此后经保留句柄上报的失败立即以 `"event loop failure after pool retirement"` 上报，不丢失也不留给下次 `join()`。

<a id="api-worker-ref-h"></a>
### 4.2 `worker_ref.h`

源码：[../ruvia-core/include/ruvia/worker_ref.h](../ruvia-core/include/ruvia/worker_ref.h)。跨线程安全的稳定派发端点。

| 声明 | 契约 |
| --- | --- |
| `using worker_id = std::uint64_t;` | Worker 身份类型 |
| `[[nodiscard]] std::uint64_t worker_selection_hash(std::string_view key) noexcept;` | 64 位 FNV-1a，跨平台结果一致；供 `event_loop_pool::loop_for` 与 Web `worker_for`（见 [ruvia-web.md](ruvia-web.md#api-app-h)）共用 |
| `template <typename owner_type> concept worker_shutdown_observer` | 提供 `noexcept` 的 `worker_stopping()` 和/或 `worker_stopping_complete()` 两阶段停机回调 |
| `class worker_shutdown_registration final` | 零分配 O(1) 侵入式停机登记节点（不可复制、不可移动）；须作为共享所有者的首个成员声明，以确保其他成员析构后才解链 |
| `struct worker_completion_node { worker_completion_node* next_{nullptr}; void (*run_)(worker_completion_node*) noexcept {nullptr}; };` | 16 字节侵入式完成节点，用于零堆分配向 Worker 完成通道投递回调；调用方须保持节点地址稳定直到 `run_` 执行或 `enqueue_completion()` 返回 `false` |

**`class worker_ref final`**：可复制；只持有派发端点，不拥有 Worker 的 `io_context`。

| 声明 | 契约 |
| --- | --- |
| `worker_ref() noexcept = default;` | 空端点（移动构造/移动赋值后的源亦变为空端点，`valid() == false`、`id() == 0`） |
| `[[nodiscard]] static worker_ref current() noexcept;` | 返回当前调用线程正在运行的 Worker 端点；非 Worker 线程返回空端点 |
| `[[nodiscard]] bool valid() const noexcept;` | 执行上下文仍附着 |
| `[[nodiscard]] bool accepting() const noexcept;` | 仍接受新工作 |
| `[[nodiscard]] bool is_current() const noexcept;` | 调用线程正在运行该 Worker |
| `[[nodiscard]] worker_id id() const noexcept;` | 进程内唯一、从 1 开始；空端点或已脱离上下文的端点为 `0` |
| `[[nodiscard]] ruvia::blocking_pool* blocking_pool() const noexcept;` | 借出该 Worker 事件循环使用的阻塞池，无池、空端点或已脱离上下文的端点返回 `nullptr`；指针不延长池寿命，跨线程使用须与池的退役同步 |
| `template <worker_shutdown_observer owner_type> [[nodiscard]] bool register_shutdown(const std::shared_ptr<owner_type>& owner, worker_shutdown_registration std::type_identity_t<owner_type>::* registration) const;` | 将 `owner->*registration` 链入 Worker 停机登记表（仅持弱引用）；空 `owner` 或空成员指针先同步抛 `std::invalid_argument`（即使在空端点上），重复登记抛 `std::logic_error`，Worker 已停止接收或空端点返回 `false` |
| `[[nodiscard]] post_status post_factory(move_only_function<move_only_function<void()>()> factory) const;` | 通用有界投递 |
| `template <typename payload_type, typename wrap_type> requires std::invocable<wrap_type&, payload_type&&> && std::convertible_to<std::invoke_result_t<wrap_type&, payload_type&&>, move_only_function<void()>> [[nodiscard]] delivery_result<payload_type, post_status, post_status::accepted> post_payload(payload_type payload, wrap_type wrap) const;` | 类型化负载投递 |
| `template <typename fn_type> requires move_only_function_target<void(), fn_type> [[nodiscard]] post_result<> post(fn_type&& fn) const;` | 已构建可调用对象的投递 |
| `void defer_resume(std::coroutine_handle<> continuation) const noexcept;` | 恢复通道；若无法分配恢复队列所需空间，触发 `std::terminate()`，不丢弃等待中的协程也不内联恢复 |
| `[[nodiscard]] bool enqueue_completion(worker_completion_node& node) const noexcept;` | 零分配侵入式完成通道：将调用方持有的 `node` 排入后续轮次执行 `node.run_(&node)`；不受队列满拒绝，空端点或上下文已脱离返回 `false`；**非空端点上 `node.run_ == nullptr` 立即触发 `std::terminate()`** |
| `void enqueue_completion_or_terminate(worker_completion_node& node) const noexcept;` | 同 `enqueue_completion()`，但 `node.run_ == nullptr`、空端点或上下文已脱离时一律触发 `std::terminate()` |
| `[[nodiscard]] bool defer_completion(move_only_function<void()> completion) const;` | 完成通道 |

- **`worker_shutdown_observer` 停机观察回调三要素**：
  - **持有者**：Worker 停机登记表以侵入式链表持有节点指针并仅持 `std::weak_ptr<void>`（不延长所有者寿命；节点反向持有派发器共享引用，支持任意线程析构安全摘链）。
  - **执行上下文**：**在首次触发该 Worker 停止的线程（stopping thread，可能是调用 `request_stop()` 的任意外部线程，也可能是因任务异常停机的 Worker 自身线程）上于登记表锁外同步调用**，不保证在绑定 Worker 线程运行；回调若需操作 Worker 亲和状态，须自行检查 `worker.is_current()` 或经完成通道投递。
  - **调用次数、顺序与约束**：至多一次两阶段通知——先按注册顺序对所有仍可 `weak_ptr::lock()` 的所有者执行第一遍 `worker_stopping()`，全部完成后再按注册顺序执行第二遍 `worker_stopping_complete()`；两阶段均要求 `noexcept`，且回调栈上禁止对所属 `worker_runtime` / `worker_group` / `event_loop_pool` 调用 `join()`（抛 `std::logic_error`）；若执行上下文未经正常停机直接强制脱离，节点静默解链不回调。
- **`post_factory` 准入**：进入函数后不再移动 `factory`，先预留准入槽位，再在调用线程同步调用工厂；仅产出的任务进入队列。拒绝（`queue_full`，或 `stopping`，空端点也是 `stopping`）时不调用工厂，不消费待包装的负载。
- **`post_factory` 失败**：空工厂在准入前（含空端点上）同步抛 `std::invalid_argument`；准入后工厂抛出或产出空可调用对象（`std::invalid_argument`）都会释放预留。
- **端点保活**：投递期间固定所选端点，工厂代码重入退役运行时并清空调用方 `worker_ref` 也安全。
- **执行保证**：`accepted` 不保证执行；运行时分离时放弃已准入回调并释放其拥有的输入。回调在 Worker 后续轮次执行，抛出异常的后果见 [2.5](#25-错误模型)。
- **`post_payload`**：只有准入后才以 `wrap` 把负载转为回调；拒绝时经结果退回原负载。
- **`post`**：拒绝时经 `post_result<>` 原样退回可调用对象，不在调用方线程销毁；空可调用对象在准入前（含空端点上）抛 `std::invalid_argument`。
- **`defer_resume`**：同线程与跨线程调用统一排入恢复环，在后续轮次恢复已准入操作中挂起的协程，从不内联、不建类型擦除回调、不受队列满拒绝；**传入空 `std::coroutine_handle<>`（`!continuation`）、空端点，或执行上下文已分离后（无论在自身线程还是跨线程）调用 `defer_resume`，均立即触发 `std::terminate()`**；顺序规则见 [2.3](#23-同线程延迟唤醒)。
- **`enqueue_completion` / `enqueue_completion_or_terminate`**：与 `defer_resume` / `defer_completion` 同属不受准入队列满拒绝的完成通道，总在后续轮次执行不内联；节点由调用方按固定地址持有，供等待原语与任务完成零分配复用。
- **`defer_completion`**：已准入操作的取消、清理或结果交付通道；空可调用对象在任意端点状态下一律先同步抛 `std::invalid_argument`。不受队列满拒绝，自身线程调用也在后续轮次执行。无需另取循环级清理租约；进入函数后先登记在途完成，再移动回调，即使移动时重入停机也会等待交付。执行上下文已分离或空端点时返回 `false` 并在调用线程销毁 `completion`。

<a id="api-worker-runtime-h"></a>
### 4.3 `worker_runtime.h`

源码：[../ruvia-core/include/ruvia/worker_runtime.h](../ruvia-core/include/ruvia/worker_runtime.h)。底层单 Worker 线程、两阶段启动、停机与 join 生命周期；`event_loop_pool` 与 `ruvia::web` 应用都由它组合。

- **Linux 线程栈**：`worker_runtime`（含未启动时新建的清理线程）和 [`blocking_pool`](#api-blocking-pool-h) 创建线程时显式请求 8 MiB 栈，不依赖应用的链接选项。不改变 [`event_loop_attachment`](#api-asio-bridge-h) 借用的宿主线程。

**枚举**

| 声明 | 成员 |
| --- | --- |
| `enum class worker_runtime_state : std::uint8_t` | `ready`（已构造未启动）、`running`、`stopping`、`stopped` |
| `enum class worker_io_policy : std::uint8_t` | `synchronized`（`ASIO_CONCURRENCY_HINT_DEFAULT`）、`single_owner`（`ASIO_CONCURRENCY_HINT_UNSAFE_IO`：I/O 对象只由拥有线程访问）；其他值在构造 `worker_runtime` 或 `event_loop_pool` 时抛 `std::invalid_argument` |

**`struct worker_runtime_options final`**

| 字段 | 默认值 | 契约 |
| --- | --- | --- |
| `std::size_t queue_capacity_` | `4096` | 有界准入队列；`0` 或超过 `SIZE_MAX / 2` 抛 `std::invalid_argument` |
| `worker_io_policy io_policy_` | `worker_io_policy::single_owner` | context 并发提示 |
| `blocking_pool* blocking_pool_` | `nullptr` | 只借用，须比运行时存活更久；空表示无阻塞池 |

**`struct worker_runtime_hooks final`**：全部字段类型为 `move_only_function`，默认值均为 `{}`（空，不调用）；除 `startup_` 与 `serve_` 外的四个收尾/失败钩子均在类型层面收紧为 `noexcept`。

| 字段 | 调用时机与契约 |
| --- | --- |
| `move_only_function<void()> startup_` | 拥有线程启动时调用一次；开始启动工作，完成后由拥有者调用 `mark_ready()` 发布就绪 |
| `move_only_function<void()> serve_` | 就绪后 `request_serve()` 时在拥有线程调用一次；返回即发布服务态，抛出使运行时失败 |
| `move_only_function<void() noexcept> stop_admission_` | 派发准入与停机通知关闭后在拥有线程运行；自定义策略须在外部生产者静默后调用 `finalize()`；为空时停止即 finalize |
| `move_only_function<void() noexcept> finalize_` | finalize 释放工作守卫时在拥有线程调用一次，退役领域资源；之后在途 I/O 与续体仍会排空；目标移动与析构可重入 `finalize()` |
| `move_only_function<void(std::exception_ptr) noexcept> failure_` | 只为首个失败调用一次，在报告线程上（逃逸失败为拥有线程，`fail()` 为调用方线程）锁外同步执行。回调捕获保活至调用结束；在非 Worker 线程中重入析构仍须满足 `join()` 的依赖约束。配置非空 `failure_` 时，首个失败在记录时即标记为已观察，析构不再重复上报 |
| `move_only_function<void() noexcept> shutdown_` | 在拥有线程执行终止清理：I/O 和已接收的完成处理器已排空，派发端点已分离。此时 `worker().is_current()` 仍为真，但 `worker().valid()` 已为假，不再接收完成投递 |

**`class worker_runtime final`**：Worker 线程、`io_context`、派发器与生命周期的唯一所有者；必须存活到 `join()`。

| 声明 | 契约 |
| --- | --- |
| `explicit worker_runtime(worker_runtime_options options = {});` | 状态 `ready` |
| `~worker_runtime();` | 请求停止并 `join()`（触发自 join 等依赖冲突时 `std::terminate()`）；未配置非空 `failure_` 钩子且未被 `observe_failure()` 接管的首个失败在析构时以 `"worker runtime"` 上报 |
| `worker_runtime(const worker_runtime&) = delete;`、`worker_runtime& operator=(const worker_runtime&) = delete;` | 固定地址 |
| `worker_runtime(worker_runtime&&) = delete;`、`worker_runtime& operator=(worker_runtime&&) = delete;` | 同上 |
| `void configure(worker_runtime_hooks hooks);` | 发布或启停前只配置一次，重复或启动后抛 `std::logic_error`；钩子目标移动可调用 `observe_failure()` |
| `[[nodiscard]] bool start();` | 启动拥有线程；启动前已被停止时返回 `false`；重复调用抛 `std::logic_error` |
| `void mark_ready() noexcept;` | 拥有者发布就绪 |
| `[[nodiscard]] bool wait_until_ready();` | 等待就绪；就绪前已停止返回 `false`；重抛首个失败；未启动，或拥有线程等待尚未完成的阶段时，抛 `std::logic_error` |
| `void request_serve();` | 须已就绪，否则抛 `std::logic_error`；在拥有线程运行 `serve_` |
| `[[nodiscard]] bool wait_until_serving();` | 规则同 `wait_until_ready()` |
| `void request_stop() noexcept;` | 先中止待定阶段，再派发停止通知；每次返回前关闭派发准入；重复或重入请求不等待胜出的停止派发结束 |
| `bool fail(std::exception_ptr failure) noexcept;` | 空 `failure` 直接返回 `false`（不请求停止也不调用 `failure_`）；非空时记录首个失败、唤醒阶段等待者并请求停止，只有胜出失败到达 `failure_` 并返回 `true`。Worker 组已开始汇总退役结果时不再接收成员失败，返回 `false` |
| `[[nodiscard]] bool post_control(move_only_function<void()> control) noexcept;` | 冷路径生命周期控制，仅在 `running` 态且工作守卫未释放时接受并返回 `true`。进入函数后先登记投递再移动回调，移动触发停机不撤销本次投递。启动前或停止开始后返回 `false`，不再移动回调。接受后若 `control` 为空触发 `std::terminate()`，执行抛异常使运行时失败。 |
| `void finalize() noexcept;` | 可靠的拥有线程二阶段控制，首次调用生效；不停止 `io_context` |
| `void join();` | 建立线程屏障：启动前即被停止时，先等待外部停止派发，再完成拥有者亲和的排空；并发 join 等待同一屏障；不重抛运行失败，所有者全部 join 后再检查或重抛；从拥有线程、`worker_shutdown_observer` 通知栈、正在当前线程执行的本运行时 `request_stop()` 派发栈（含通知所属 `worker_group` 期间重入）或持有本 Worker 未完成投递预留的调用栈调用时抛 `std::logic_error` |
| `[[nodiscard]] task<void> async_join(const worker_ref& caller) &;` | 创建冷任务时固定目标并复制 `caller`，不延长宿主寿命。**在 `co_await` 启动时**校验 `caller.is_current()`，原目标已析构则汇合已完成；否则检查与 `join()` 相同的依赖冲突（违约均抛 `std::logic_error`）。请求停机后由共享的后台线程完成原生汇合（冷运行时按需建排空线程），释放保活状态后经 `caller.defer_resume` 恢复；不阻塞 `caller` 事件循环，可与同步 `join()` 及随后的宿主析构并发 |
| `task<void> async_join(const worker_ref&) && = delete;` | 拒绝临时运行时 |
| `[[nodiscard]] std::exception_ptr observe_failure() noexcept;` | 接管首个失败的上报责任，析构不再上报；重复调用返回同一失败 |
| `[[nodiscard]] worker_runtime_state state() const noexcept;` | 当前状态 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;` | Worker 端点（底层 `asio::io_context&` 经 [`asio_context(runtime)`](#api-asio-bridge-h) 访问，保持本头零 Asio 依赖） |
| `[[nodiscard]] event_loop loop() & RUVIA_LIFETIMEBOUND;` | 首次调用时创建循环，用于 `submit`、`on_stop`、`defer_cleanup` 与 `report_failure`（使本运行时失败）；循环存在后，停止准入先等待其根任务、停机回调与清理排空，再运行 `stop_admission_` 或默认 finalize；循环借用运行时，任何副本不得比运行时活得久 |
| `const worker_ref& worker() const&& = delete;` | 只经具名运行时访问 |
| `event_loop loop() && = delete;` | 同上 |

**`class worker_group final`**：按一个生命周期编排一组借用的 `worker_runtime`。

| 声明 | 契约 |
| --- | --- |
| `worker_group() = default;`、`~worker_group();` | 析构移除并同步成员观察；仍需显式 `join()` 退役成员 |
| `worker_group(const worker_group&) = delete;`、`worker_group& operator=(const worker_group&) = delete;`<br>`worker_group(worker_group&&) = delete;`、`worker_group& operator=(worker_group&&) = delete;` | 不可复制、不可移动 |
| `void add(worker_runtime& member RUVIA_LIFETIME_CAPTURE_BY_THIS);` | 启动或停止前的冷配置（`member` 须活过组）；组已启动/已请求停止，或 `member` 非冷 `ready` 态、已有失败或已属于某个组时均抛 `std::logic_error` |
| `void launch();` | 启动全部成员但不等待就绪；与 `start()` 互斥且只能一次（重复或混调抛 `std::logic_error`）；线程创建失败时停止并 join 组后重抛 |
| `[[nodiscard]] bool start();` | 阶段一：启动并等待全部就绪（与 `launch()` 互斥且只能一次，重复或混调抛 `std::logic_error`）；组先被停止时返回 `false`；重抛首个成员失败；成员在就绪前自行停止抛 `std::runtime_error` |
| `[[nodiscard]] bool serve();` | 阶段二，须在 `start()` 成功返回 `true` 后调用一次（未调用 `start()`、仅调用过 `launch()`、`start()` 未返回 `true` 或重复调用均抛 `std::logic_error`）；其余结果规则同 `start()` |
| `void request_stop() noexcept;` | 返回前关闭全部成员的准入；组发出的停止不经成员回传递归派发 |
| `[[nodiscard]] bool stop_requested() const noexcept;` | 组是否已请求停止 |
| `[[nodiscard]] std::exception_ptr join(std::exception_ptr primary = nullptr) noexcept;` | 在组内 Worker 上、持有成员投递预留或派发成员停机通知时，或在当前 join 线程重入，均返回 `std::logic_error`，不请求停止；否则停止并 join 全部成员，返回 `primary`（若给定）或注册顺序中首个成员失败 |

- **失败传播**：成员失败关闭整个组的准入并唤醒阶段等待，保留原始异常；独立停止的成员中止组，组自身停止则使阶段调用返回 `false`。
- **上报**：`join` 返回的失败不在此上报；其余成员失败以 `"additional worker"` 上报，等价失败合并为一行并附计数；重复 join 返回首次结果，不重复退役与诊断。
- **线程**：除 `request_stop()` 与 `stop_requested()` 外，所有调用属于同一个生命周期线程。

**`void collect_thread_heap() noexcept;`**：使用 mimalloc 时，收集调用线程的线程堆并强制共享 arena 清理待回收范围，不影响存活分配；空闲 Worker 可在自身线程调用。使用系统分配器时无操作。Web 的空闲扫描调用时机见 [ruvia-web.md](ruvia-web.md)。

<a id="api-failure-report-h"></a>
### 4.4 `failure_report.h`

源码：[../ruvia-core/include/ruvia/failure_report.h](../ruvia-core/include/ruvia/failure_report.h)。UTF-8 错误文本与无主失败的最后诊断出口。

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] std::string error_code_text(const std::error_code& error);` | UTF-8 描述；Windows 上 `std::system_category()` 与 `asio::system_category()` 经 `FormatMessageW` 转 UTF-8，无系统消息时为 `<category>:<value>`（`value` 为带符号十进制）；其他类别与 POSIX 使用 `message()` |
| `[[nodiscard]] std::string system_error_text(const std::system_error& error);` | `what()` 以 `<what_arg>: <code().message()>` 结尾时替换为 `error_code_text(code())` 的文本；否则只返回 `error_code_text(code())` |
| `using unhandled_failure_sink = void (*)(std::string_view context, std::string_view detail) noexcept;` | `report_unhandled_failure()` 的进程级回调类型：接收原始 `context` 与格式化后的失败描述 `detail`（Windows 上 `std::system_error` 为 UTF-8，非 `std::exception` 为 `"unknown exception"`），不得抛异常 |
| `unhandled_failure_sink set_unhandled_failure_sink(unhandled_failure_sink sink) noexcept;` | 安装进程级无主失败出口并返回先前的 sink（`nullptr` 表示内置限流 stderr 上报器）；线程安全且无锁 |
| `[[nodiscard]] unhandled_failure_sink get_unhandled_failure_sink() noexcept;` | 返回当前安装的 sink；内置限流 stderr 上报器生效时返回 `nullptr` |
| `void report_unhandled_failure(std::string_view context_value, std::exception_ptr exception, std::size_t occurrences = 1) noexcept;` | 已安装进程级 sink 时直接回调（不经过内置 stderr 限流）；否则向 stderr 写一行 `ruvia: <context> failed: <what>`，上下文与异常文本中的 ASCII 控制字节转义为 `\xhh` |
| `[[nodiscard]] bool equivalent_failures(const std::exception_ptr& left, const std::exception_ptr& right) noexcept;` | 同一异常对象，或两个动态类型相同且 `what()` 相同的 `std::exception` 为真；空指针仅与空指针等价 |

- **上报用途**：分离任务或回调抛出、没有应用失败出口、也无调用方会重抛时使用；既不丢弃也不终止进程。
- **自定义 `unhandled_failure_sink` 回调三要素与借用期限**：由全局原子函数指针无锁持有，可在**任意报告线程上并发调用**（接收器须自行同步且 `noexcept`）；当 `occurrences > 1` 时传入的 `detail` **已拼接 `" (x<occurrences>)"` 后缀**（极端分配失败时回退原文本），且 `context` 与 `detail` **不做**内置 stderr 路径的 `\xhh` 控制字节转义与 `ruvia:` 前缀包装；两个 `std::string_view` 均借用调用栈临时缓冲或异常 `what()`，仅在本次回调返回前有效，严禁留存视图。
- **上报格式**：`occurrences > 1` 时追加 ` (x<occurrences>)`；默认 stderr 路径被限流丢弃的行数随下一条输出追加 ` (+<n> suppressed)`；`std::system_error` 经 `system_error_text` 保持 UTF-8；非 `std::exception` 写作 `unknown exception`；空 `exception` 或 `occurrences == 0` 不输出。
- **进程级出口与限流**：默认内置 stderr 上报器每 1 秒窗口最多输出 20 行；通过 `set_unhandled_failure_sink` 安装自定义出口后全部上报直接交由该 sink 处理，传 `nullptr` 恢复内置限流 stderr 上报。
- **尽力而为**：stderr 关闭、写满或重定向时写入可能失败，不再有其他出口。
- **重抛责任**：重抛多个失败之一的生命周期所有者只上报未重抛的部分，被重抛的由调用方负责。

---

## 5. 生命周期标注、投递结果与可调用包装

<a id="api-lifetimebound-h"></a>
### 5.1 `lifetimebound.h`

源码：[../ruvia-core/include/ruvia/lifetimebound.h](../ruvia-core/include/ruvia/lifetimebound.h)。返回借用视图或引用的参数/接收者生命周期诊断属性宏。

| 声明 | 契约 |
| --- | --- |
| `#define RUVIA_LIFETIMEBOUND ...` | 按 `clang::lifetimebound` → `msvc::lifetimebound` → `gnu::lifetimebound` 依次启用返回值借用参数/接收者的编译器悬垂诊断，均不支持时展开为空；预先定义的同名宏保持不变 |
| `#define RUVIA_LIFETIME_CAPTURE_BY_THIS ...` | 按 `clang::lifetime_capture_by_this`（`[[clang::lifetime_capture_by_this]]`）→ `clang::lifetime_capture_by`（`[[clang::lifetime_capture_by(this)]]`）依次探测启用，标注将参数引用存入 `*this` 的 `void` 返回方法（如 `add`、`bind`、`set_on_leave`），其余编译器展开为空；预先定义的同名宏保持不变 |

<a id="api-delivery-result-h"></a>
### 5.2 `delivery_result.h`

源码：[../ruvia-core/include/ruvia/delivery_result.h](../ruvia-core/include/ruvia/delivery_result.h)。post、send、complete、start 的统一有界投递结果。

**`template <typename T, typename status_type, status_type accepted_status, typename accepted_type = void> class delivery_result final`**：类别在构造时固定；只由投递原语产生，外部不可构造。

| 声明 | 契约 |
| --- | --- |
| `delivery_result(const delivery_result&) = delete;`、`delivery_result& operator=(const delivery_result&) = delete;` | 不可复制 |
| `delivery_result(delivery_result&& other) noexcept(std::is_nothrow_move_constructible_v<storage_type>);` | 转移内部存储并将源存储显式置空（移后源 `rejected() == nullptr`、`has_value() == false`，再次提取抛 `std::logic_error`，`status()` 不变）；`storage_type` 为 `noexcept` 可移动时为 `noexcept` |
| `delivery_result& operator=(delivery_result&&) = delete;` | 不可重新赋值；替换时用新局部变量或 `std::optional::emplace()` |
| `[[nodiscard]] status_type status() const noexcept;` | 投递状态 |
| `[[nodiscard]] bool accepted() const noexcept;` | `status() == accepted_status` |
| `[[nodiscard]] bool ok() const noexcept;` | 统一成功谓词，等价于 `accepted()` |
| `template <typename self_type = accepted_type> requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>) [[nodiscard]] bool has_value() const noexcept;` | 仅非 `void` 接受值可用：已接受且接受值尚未被 `take_value()` 或移动构造消费时为 `true` |
| `template <typename self_type = accepted_type> requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>) [[nodiscard]] const self_type& value() const& RUVIA_LIFETIMEBOUND;` | 借出 `const accepted_type&`；仅非 `void` 接受值可用，未接受或已提取/已移出抛 `std::logic_error` |
| `template <typename self_type = accepted_type> requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>) const self_type& value() const&& = delete;` | 右值只能提取 |
| `template <typename self_type = accepted_type> requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>) [[nodiscard]] self_type take_value() &&;` | 提取 `accepted_type` 并清空；仅非 `void` 接受值可用，未接受或已提取/已移出抛 `std::logic_error` |
| `[[nodiscard]] const T* rejected() const& noexcept RUVIA_LIFETIMEBOUND requires(!std::is_void_v<T>);` | 被拒负载指针（仅 `T != void` 可用）；无负载（已接受、已提取或已移出）时为 `nullptr` |
| `const T* rejected() const&& requires(!std::is_void_v<T>) = delete;` | 右值只能提取 |
| `[[nodiscard]] T take_rejected() && requires(!std::is_void_v<T>);` | 提取被拒负载（仅 `T != void` 可用）；已接受或无负载抛 `std::logic_error` |
| `[[nodiscard]] friend bool operator==(const delivery_result& outcome, status_type status) noexcept;`、`[[nodiscard]] friend bool operator==(status_type status, const delivery_result& outcome) noexcept;` | 与状态值直接比较（ADL） |

- **提取与移动语义**：`take_rejected()`、`take_value()` 成功后与移动构造都会消费源负载并将存储置空；`take_rejected()` / `take_value()` 的负载移动抛出时不额外销毁负载，内容遵循负载自身移动语义，可检查后重试；上述情况下 `status()` 均不变。

| 声明 | 契约 |
| --- | --- |
| `enum class post_status : std::uint8_t { accepted, queue_full, stopping };` | Worker 队列或阻塞池的准入；`stopping` 表示 Worker 或池不再接收 |
| `template <typename signature_type = void()> using post_result = delivery_result<move_only_function<signature_type>, post_status, post_status::accepted>;` | `worker_ref::post` 与 `blocking_pool::post` 的结果，拒绝时退回可调用对象 |

<a id="api-move-only-function-h"></a>
### 5.3 `move_only_function.h`

源码：[../ruvia-core/include/ruvia/move_only_function.h](../ruvia-core/include/ruvia/move_only_function.h)。带小对象内联的仅移动可调用包装。

| 声明 | 契约 |
| --- | --- |
| `inline constexpr std::size_t move_only_function_inline_size = 3 * sizeof(void*);` | 内联存储字节上限 |
| `inline constexpr std::size_t move_only_function_inline_alignment = alignof(std::max_align_t);` | 内联存储对齐保证 |
| `template <typename stored_type> inline constexpr bool move_only_function_fits_inline = sizeof(stored_type) <= move_only_function_inline_size && alignof(stored_type) <= move_only_function_inline_alignment && std::is_nothrow_move_constructible_v<stored_type>;` | 目标类型是否可无堆分配内联存放 |
| `template <typename signature_type, typename fn_type> concept move_only_function_target` | 约束合法签名（编译期排除返回引用的非 `const` `&&` 签名）及可构造/可调用目标；**无 `&` / `&&` 引用限定**的签名（如 `R(Args...) [const]`）要求目标同时可按左值 `[const] T&` 与右值 `[const] T` 调用（对齐 C++23 `std::move_only_function`） |
| `template <typename other_signature, typename signature_type> concept convertible_move_only_function_signature` | 平面签名相同且 cv / 引用 / `noexcept` 限定兼容的不同签名包装间可 O(1) 接管 |

**`template <typename signature_type> class move_only_function final`**：真正的单模板参数公开类（可直接匹配 `template <template <typename> class>`，无额外默认模板参数），支持对齐 C++23 `std::move_only_function` 的全部 12 种 cv / 引用 / `noexcept` 签名组合（`R(Args...)`、`const`、`&`、`const&`、`&&`、`const&&`，各自含与不含 `noexcept`；其中返回引用的非 `const` `&&` 签名在编译期禁用）。

| 声明 | 契约 |
| --- | --- |
| `move_only_function() noexcept = default;`、`move_only_function(std::nullptr_t) noexcept;` | 空包装 |
| `template <typename other_signature> requires convertible_move_only_function_signature<other_signature, signature_type> move_only_function(move_only_function<other_signature>&& other) noexcept;` | 兼容签名的 O(1) `noexcept` 跨签名移动接管（如 `void() noexcept` → `void()`、`void() const` → `void()`）：空源保持空包装，非空源直接转移底层内联或堆目标，零二次包装与零堆分配 |
| `template <typename fn_type> requires(!std::same_as<std::remove_cvref_t<fn_type>, move_only_function>) && move_only_function_target<signature_type, fn_type> move_only_function(fn_type&& fn) noexcept(move_only_function_fits_inline<std::decay_t<fn_type>> && std::is_nothrow_constructible_v<std::decay_t<fn_type>, fn_type&&>);` | 接受满足签名对应 cv / 引用 / `noexcept` 与返回规则的目标（`void` 签名接受任意可调用返回值并丢弃结果，引用签名规则见下）；`std::nullptr_t`、空函数/成员指针、空的 `move_only_function` / `function_ref` / `std::function`，以及递归包装了空可调用对象的 `std::reference_wrapper` 均得到空包装 |
| `~move_only_function() = default;` | 销毁目标 |
| `move_only_function(const move_only_function&) = delete;`、`move_only_function& operator=(const move_only_function&) = delete;` | 仅移动 |
| `move_only_function(move_only_function&& other) noexcept;` | 源变空 |
| `move_only_function& operator=(move_only_function&& other) noexcept;` | 先提取源并提交，再在独立存储销毁旧目标；旧目标可拥有源包装，旧目标析构中的重入赋值最终生效 |
| `move_only_function& operator=(std::nullptr_t) noexcept;` | 与移动赋值共用退役路径 |
| `[[nodiscard]] explicit operator bool() const noexcept;` | 是否持有目标 |
| `[[nodiscard]] friend bool operator==(const move_only_function& fn, std::nullptr_t) noexcept;` | 判空；C++20 改写同时提供 `nullptr == fn` 与 `!=` |
| `R operator()(Args... args) [const] [& \| &&] noexcept(is_noexcept);` | `const` 签名按 `const` 目标调用，非 `const` 签名不可在 `const` 包装上调用；`&` 仅绑定左值，`const&` 仍可绑定右值；`&&` 先移出并置空本包装再以右值一次性消费目标；`const&&` 按 `const&&` 调用目标；调用空包装 `std::terminate()` |

- **内联存储**：目标 `sizeof <= 3 * sizeof(void*)`、对齐不超过 `alignof(std::max_align_t)` 且可 `noexcept` 移动构造时内联存放，否则在堆上分配。
- **cv / 引用语义**：严格传递签名上的 `const` / `&` / `&&` 与 `noexcept` 限定；在 `const` 签名下对同一包装并发调用须由目标自行同步。
- **引用结果**：消费目标的非 `const` `&&` 签名不支持引用结果；目标会在调用返回前销毁。其余引用签名只接受直接返回兼容引用的目标（允许增加 cv 限定与派生到基类转换），不从返回值或转换临时量生成引用。需要自定义引用转换（含按值返回 `std::reference_wrapper`）时，用显式 `-> T&` / `-> const T&` 的适配 lambda 返回实际存活对象；包装不延长其寿命。

<a id="api-function-ref-h"></a>
### 5.4 `function_ref.h`

源码：[../ruvia-core/include/ruvia/function_ref.h](../ruvia-core/include/ruvia/function_ref.h)。2 指针大小、平凡可复制、零分配的非拥有型可调用视图，支持无引用限定的 4 种签名：`R(Args...)`、`R(Args...) noexcept`、`R(Args...) const` 与 `R(Args...) const noexcept`。

| 声明 | 契约 |
| --- | --- |
| `template <typename other_signature, typename signature_type> concept convertible_function_ref_signature` | 平面签名相同且 `const` / `noexcept` 兼容（去 `noexcept` 或 `const` → 非 `const`）的不同 `function_ref` 签名转换 |
| `template <typename owner_signature, typename signature_type> concept mutable_function_ref_owner_signature` | 从非常量左值 `move_only_function` 借用：平面签名相同、**两者均非 `const`**、`owner_signature` 非 `&&` 且 `noexcept` 兼容 |
| `template <typename owner_signature, typename signature_type> concept const_function_ref_owner_signature` | 从常量左值 `move_only_function` 借用：平面签名相同、`owner_signature` **为 `const`** 且非 `&&`、`noexcept` 兼容（`signature_type` 可 `const` 或非 `const`） |
| `template <typename signature_type, typename fn_type> concept function_ref_function_target` | 满足 `std::is_function_v<fn_type>` 且与 `signature_type` 调用/返回/`noexcept` 兼容的自由函数目标 |
| `template <typename signature_type, typename callable_type> concept function_ref_callable_target` | 排除 `function_ref`、`move_only_function`、函数指针与成员指针的左值对象可调用目标（`const` 签名按 `const` 左值检查） |
| `template <typename callable_type> concept function_ref_non_borrowing_rvalue` | 匹配非左值引用且非 `function_ref` / `nullptr_t` / 函数指针 / `move_only_function` 的右值临时对象，用于 `= delete` 阻断悬垂捕获 |
| `template <typename signature_type, auto function_value> concept function_ref_nontype_target` | 编译期非类型函数常量目标（显式拒绝成员指针） |

**`template <typename signature_type> class function_ref final`**：真正的单模板参数公开类（可直接匹配 `template <template <typename> class>`）。

| 声明 | 契约 |
| --- | --- |
| `using invoke_type = R (*)(void*, Args&&...) [noexcept];` | 底层类型擦除调用跳板函数指针类型（随 `signature_type` 带或不带 `noexcept`） |
| `constexpr function_ref() noexcept = default;`、`constexpr function_ref(std::nullptr_t) noexcept;` | 空视图 |
| `template <typename other_signature> requires convertible_function_ref_signature<other_signature, signature_type> constexpr function_ref(const function_ref<other_signature>& other) noexcept;` | 兼容签名的零开销视图转换 |
| `template <typename owner_signature> requires mutable_function_ref_owner_signature<owner_signature, signature_type> function_ref(move_only_function<owner_signature>& owner RUVIA_LIFETIMEBOUND) noexcept;`<br>`template <typename owner_signature> requires const_function_ref_owner_signature<owner_signature, signature_type> function_ref(const move_only_function<owner_signature>& owner RUVIA_LIFETIMEBOUND) noexcept;`<br>`template <typename owner_signature> function_ref(move_only_function<owner_signature>&&) = delete;`<br>`template <typename owner_signature> function_ref(const move_only_function<owner_signature>&&) = delete;` | 借用左值 `move_only_function`；显式删除右值重载 |
| `template <typename fn_type> requires function_ref_function_target<signature_type, fn_type> function_ref(fn_type* fn) noexcept;`<br>`template <typename fn_type> requires function_ref_function_target<signature_type, fn_type> function_ref(fn_type& fn) noexcept;` | 接受自由函数指针与函数引用；空函数指针得到空视图 |
| `template <typename callable_type> requires function_ref_callable_target<signature_type, callable_type> constexpr function_ref(callable_type& callable RUVIA_LIFETIMEBOUND) noexcept;`<br>`template <typename callable_type> requires function_ref_non_borrowing_rvalue<callable_type> function_ref(callable_type&&) = delete;` | 借用左值可调用对象（`void` 签名可丢弃返回值）；编译期拒绝非借用右值临时可调用对象 |
| `template <auto function_value> requires function_ref_nontype_target<signature_type, function_value> [[nodiscard]] static constexpr function_ref from_function() noexcept;` | 从编译期函数常量构造无捕获视图（`raw_target() == nullptr`） |
| `[[nodiscard]] static constexpr function_ref from_raw(void* target, invoke_type invoke) noexcept;` | 从原始目标指针与调用跳板构造；当 `invoke == nullptr` 时将 `target` 归一化为 `nullptr`，保证所有空视图在 `operator==` 下严格等价 |
| `[[nodiscard]] constexpr void* raw_target() const noexcept;`、`[[nodiscard]] constexpr invoke_type raw_invoke() const noexcept;` | 读取底层目标指针与调用跳板，与 `from_raw` 配对用于类型擦除桥接 |
| `[[nodiscard]] constexpr explicit operator bool() const noexcept;`<br>`[[nodiscard]] friend constexpr bool operator==(function_ref, function_ref) noexcept = default;`<br>`[[nodiscard]] friend constexpr bool operator==(function_ref value, std::nullptr_t) noexcept;` | 判空与相等比较：`operator==` 按 `{raw_target(), raw_invoke()}` 逐字段比较，所有空视图均相等，但 `from_function<fn>()`（`raw_target() == nullptr`）与函数指针构造 `function_ref(&fn)`（`raw_target()` 为函数地址）不相等 |
| `R operator()(Args... args) const noexcept(is_noexcept);` | 精确单次转发参数并调用目标；调用空视图触发 `std::terminate()` |

- **拥有型包装的借用**：包装须活过视图；从非空包装取得的视图调用包装当前的目标。清空包装不会清空视图，但在重新赋值前调用它会 `std::terminate()`；从空包装取得的视图始终为空。

---

## 6. 取消、时长、定时与操作中断

<a id="api-stop-token-h"></a>
### 6.1 `stop_token.h`

源码：[../ruvia-core/include/ruvia/stop_token.h](../ruvia-core/include/ruvia/stop_token.h)。可跨线程的取消状态、观察令牌、回调注册与多源组合。

**`class stop_registration final`**：一个回调注册，内嵌一个侵入式节点，注册不额外分配。

| 声明 | 契约 |
| --- | --- |
| `stop_registration() noexcept = default;` | 空注册 |
| `~stop_registration();` | 与 `reset()` 一样注销并等待在途调用，但旧回调析构时不能再向本注册挂入新回调；对已停止令牌的同步调用不受影响 |
| `stop_registration(const stop_registration&) = delete;`、`stop_registration& operator=(const stop_registration&) = delete;` | 节点地址固定 |
| `stop_registration(stop_registration&&) = delete;`、`stop_registration& operator=(stop_registration&&) = delete;` | 同上 |
| `void reset() noexcept;` | 注销当前注册，并等待其他线程在本次注销前已从该注册摘链的调用退出，即使注册槽已重用；回调注销自身时不等待自身或已被替换的调用；与进行中的注册竞争时标记撤销 |
| `[[nodiscard]] bool registered() const noexcept;` | 回调仍在等待触发。回调被摘链待执行时即返回 `false`；这不表示正在执行的回调已经退出。 |

**`class stop_token final`**：可复制的单一取消状态引用。

| 声明 | 契约 |
| --- | --- |
| `stop_token() noexcept = default;` | 未指定令牌：无状态、不可取消（`noexcept` 移动构造/移动赋值后的源亦回到此空状态：`has_state() == false`、`stoppable() == false`、`stop_requested() == false`，`register_callback` 安全无操作） |
| `[[nodiscard]] bool stop_requested() const noexcept;` | 已请求停止 |
| `[[nodiscard]] bool stoppable() const noexcept;` | 源仍存活或已请求停止 |
| `[[nodiscard]] bool has_state() const noexcept;` | 区分未指定令牌与源已退役的令牌 |
| `[[nodiscard]] friend bool operator==(const stop_token&, const stop_token&) noexcept = default;` | 引用同一状态时相等 |
| `[[nodiscard]] stop_registration register_callback(move_only_function<void() noexcept> callback_value) const noexcept;` | 返回自有注册（回调在类型层面要求 `noexcept`） |
| `void register_callback(stop_registration& registration, move_only_function<void() noexcept> callback_value) const noexcept;` | 用新 `noexcept` 回调替换调用方当前注册；供需在 `await_suspend` 发布 id / 代际后才能形成回调的等待物复用存储 |

- **注册结果**：空回调、无状态或不可取消的令牌不注册也不调用回调；源在回调构造期间未请求停止即退役时，注册返回前释放回调；已请求停止时回调在注册返回前同步执行；回调至多执行一次。
- **重入边界**：两种入口都先固定取消状态再移交回调或退役旧注册，之后不再读取令牌宿主；旧载荷析构可清空或销毁该令牌。
- **同一注册的重绑**：旧目标移动或移出源析构期间，同线程对活令牌的重绑延至旧槽可安全复用；暂存期间 `registered()` 为 `false`，后续重绑或 `reset()` 可覆盖或撤销。已停止的令牌仍同步调用；令牌在暂存期间停止，则在提交时调用。外线程若先撤销进行中的注册，或在旧回调移出期间先取得退役权，暂存重绑也随之取消，即使暂存令牌已请求停止。
- **回调线程**：回调在 `request_stop()` 的线程执行，跨线程影响 Worker 状态的规则见 [2.1](#21-worker-亲和与跨线程边界)。

**`class stop_source final`**：拥有一个停止状态并请求停止。

| 声明 | 契约 |
| --- | --- |
| `constexpr stop_source() noexcept = default;` | 零分配构造；共享 `stop_state` 推迟至首次调用 `token()` 时惰性分配（未观察令牌的源全程零堆分配） |
| `~stop_source();` | 退役源：已有令牌不悬空，未请求时 `stoppable()` 变为 `false` |
| `stop_source(const stop_source&) = delete;`、`stop_source& operator=(const stop_source&) = delete;` | 固定所有者 |
| `stop_source(stop_source&&) = delete;`、`stop_source& operator=(stop_source&&) = delete;` | 同上 |
| `bool request_stop() noexcept;` | 任意线程；首次转为已停止返回 `true`，已请求时幂等返回 `false`；回调在本线程于返回前执行，且可销毁本源 |
| `[[nodiscard]] bool stop_requested() const noexcept;` | 已请求停止 |
| `[[nodiscard]] stop_token token() const&;` | 观察令牌；首次调用时惰性分配共享 `stop_state`（可能抛 `std::bad_alloc`），后续返回同一状态 |
| `stop_token token() const&& = delete;` | 拒绝从临时源取令牌 |

**`class stop_group final`**：地址稳定的父注册与下游取消状态所有者。

| 声明 | 契约 |
| --- | --- |
| `explicit stop_group(std::span<const stop_token> parents);` | 组合任意数量父令牌（可含另一个组的 `token()`） |
| `stop_group(std::initializer_list<stop_token> parents);` | 同上，支持 `stop_group group{a.token(), b.token()}` |
| `~stop_group();` | 隐式默认析构：先注销父注册（等待其他线程上的回调），再退役自身取消源 |
| `stop_group(const stop_group&) = delete;`、`stop_group& operator=(const stop_group&) = delete;` | 必须存活到使用其 `token()` 的全部操作完成或 join |
| `stop_group(stop_group&&) = delete;`、`stop_group& operator=(stop_group&&) = delete;` | 同上 |
| `[[nodiscard]] stop_token token() const& noexcept;` | 组合令牌 |
| `stop_token token() const&& = delete;` | 拒绝从临时组取令牌 |

- **透传**：0 或 1 个不同的可取消父源，或**传入多个父令牌但构造时任一父令牌已 `stop_requested()`** 时，直接透传该令牌、零堆分配且不注册父回调。
- **组合**：多个父源共享一个下游状态，重复源与嵌套源只触发每个下游回调一次；前两个父注册内嵌，更多父注册按实际数量分配。
- **寿命**：令牌副本不延长组的父注册寿命；回调可注销自身，也可销毁正在转发的组。

<a id="api-timeout-duration-h"></a>
### 6.2 `timeout_duration.h`

源码：[../ruvia-core/include/ruvia/timeout_duration.h](../ruvia-core/include/ruvia/timeout_duration.h)。饱和时长换算与受检配置时长。

| 声明 | 契约 |
| --- | --- |
| `template <typename rep_type> concept duration_rep` | 允许的 chrono 计数表示类型：算术类型（支持标准整数与浮点表示，如 `1500ms`、`1.5s`），排除 `bool` 与全部字符类型（`char`、`wchar_t`、`char8_t`、`char16_t`、`char32_t`） |
| `template <typename target_type = std::chrono::steady_clock::duration, duration_rep rep_type, typename period_type> [[nodiscard]] constexpr target_type saturating_duration_cast(std::chrono::duration<rep_type, period_type> value) noexcept;` | 直接从原始计数域换算到目标 tick；目标 `rep` 须为有符号整数 |
| `template <duration_rep rep_type, typename period_type> [[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::steady_clock::time_point now, std::chrono::duration<rep_type, period_type> delay) noexcept;` | 非正延迟返回 `now`；正延迟向上取整到时钟 tick，仅在相加结果超出时钟上界时饱和 |
| `template <duration_rep rep_type, typename period_type> [[nodiscard]] inline std::chrono::steady_clock::time_point deadline_after(std::chrono::duration<rep_type, period_type> delay) noexcept;` | 以 `steady_clock::now()` 为起点 |
| `template <duration_rep rep_type, typename period_type> [[nodiscard]] constexpr std::chrono::milliseconds ceil_milliseconds(std::chrono::duration<rep_type, period_type> value) noexcept;` | 非正为零；正值向上取整到整毫秒并饱和 |

- **周期范围**：源时长和目标时长的周期各自须为有效的 `std::ratio`；即使两者的换算比例超出 `std::ratio` 的表示范围，也可以换算。
- **整数换算**：不宽于 `uintmax_t` 的整数计数按有理周期精确换算，正小数 tick 向上取整，负数向零截断，越界饱和。
- **浮点换算**：计数为整数且绝对值可用 `uintmax_t` 表示时，与整数输入一样精确换算，避免取整前丢失余数。其他计数经 `long double` 换算，乘法可能溢出时提前饱和。NaN 为零，无穷饱和；正值换算下溢时保留一个目标 tick。支持 C++20 常量求值。

**`class timeout_duration final`**：配置输入（超时、心跳间隔、流等待）的 `steady_clock::duration` 受检时长；保留 `steady_clock` tick 精度，可为零或负，由消费者决定策略（不提供无单位裸整数构造函数，调用方须显式使用 `std::chrono` 时长类型）。

| 声明 | 契约 |
| --- | --- |
| `using duration_type = std::chrono::steady_clock::duration;` | 底层时钟时长类型 |
| `constexpr timeout_duration() noexcept = default;` | 零时长 |
| `template <duration_rep rep_type, typename period_type> constexpr timeout_duration(std::chrono::duration<rep_type, period_type> value) noexcept;` | 隐式；接受满足 `duration_rep` 的整数或浮点 chrono 时长（拒绝 `bool` 与字符类型），按 `saturating_duration_cast` 换算为 `std::chrono::steady_clock::duration`，不先窄化源计数 |
| `[[nodiscard]] constexpr duration_type value() const noexcept;` | 显式解包为 `std::chrono::steady_clock::duration` |
| `template <typename left_type, typename right_type> requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration> [[nodiscard]] friend constexpr auto operator<=>(left_type&& left, right_type&& right) noexcept;`<br>`template <typename left_type, typename right_type> requires std::same_as<std::remove_cvref_t<left_type>, timeout_duration> && std::same_as<std::remove_cvref_t<right_type>, timeout_duration> [[nodiscard]] friend constexpr bool operator==(left_type&& left, right_type&& right) noexcept;` | 仅当两侧去除 cv 引用后均为 `timeout_duration` 时参与重载；与 chrono 时长的混合比较不可编译 |

<a id="api-operation-options-h"></a>
### 6.3 `operation_options.h`

源码：[../ruvia-core/include/ruvia/operation_options.h](../ruvia-core/include/ruvia/operation_options.h)。单次操作上限、操作入参、上限合并、链接取消与已解析截止期；使用规则见 [2.7](#27-超时与取消输入)。

**`class operation_timeout final`**：正的相对上限或绝对 `steady_clock` 截止期，构造即合法；无默认构造。

| 声明 | 契约 |
| --- | --- |
| `using clock_type = std::chrono::steady_clock;` | 时钟 |
| `template <duration_rep rep_type, typename period_type> operation_timeout(std::chrono::duration<rep_type, period_type> value);` | 隐式，支持 `{.timeout_ = 5s}` 与 `{.timeout_ = 1.5s}`（拒绝 `bool` 与字符类型）；保留 `steady_clock` tick 精度，更细正时长按 `saturating_duration_cast` 向上取整并饱和（至少 1 tick）；`!(count() > 0)`（含零、负值与浮点 NaN）抛 `std::invalid_argument` |
| `operation_timeout(timeout_duration value);` | 隐式；非正抛 `std::invalid_argument` |
| `explicit operation_timeout(clock_type::time_point deadline) noexcept;` | 绝对截止期，可已过去 |
| `template <duration_rep rep_type, typename period_type> [[nodiscard]] static std::optional<operation_timeout> try_from_value(std::chrono::duration<rep_type, period_type> value) noexcept;` | 容错入口：非正或浮点 NaN 返回 `std::nullopt` |
| `[[nodiscard]] static std::optional<operation_timeout> try_from_value(timeout_duration value) noexcept;` | 同上 |
| `[[nodiscard]] std::optional<clock_type::duration> duration() const noexcept;` | 相对形态有值（`std::chrono::steady_clock::duration`） |
| `[[nodiscard]] std::optional<clock_type::time_point> deadline() const noexcept;` | 绝对形态有值 |
| `[[nodiscard]] clock_type::time_point deadline_from(clock_type::time_point start) const noexcept;` | 以 `start` 解析截止期（相对值饱和相加） |
| `[[nodiscard]] friend bool operator==(const operation_timeout&, const operation_timeout&) noexcept = default;` | 形态与值均相同时相等 |

**`struct operation_options final`**：所有冷等待与出站操作的唯一单次入参。

| 字段 | 默认值 | 契约 |
| --- | --- | --- |
| `std::optional<operation_timeout> timeout_` | `std::nullopt` | 端到端上限；相对值自操作启动计时 |
| `stop_token stop_token_` | 空令牌 | 操作取消 |

**`[[nodiscard]] inline operation_options override_operation_options(const operation_options& base, operation_options overrides) noexcept;`**

- **令牌**：`overrides.stop_token_.has_state()` 时替换，否则继承。
- **上限**：只收紧不放宽：同为相对取较短；任一为绝对时把双方按合并时刻解析为绝对截止期，取较早者。

**`class linked_operation_options final`**：拥有一次操作的链接取消（`base.stop_token_` 加每个额外父令牌，同 .NET `CreateLinkedTokenSource`）。

| 声明 | 契约 |
| --- | --- |
| `template <typename... extra_type> requires(sizeof...(extra_type) >= 1 && (std::same_as<extra_type, stop_token> && ...)) explicit linked_operation_options(const operation_options& base, const extra_type&... extra);` | 至少一个额外参数且类型均为 `stop_token`；`timeout_` 原样复制 |
| `linked_operation_options(const linked_operation_options&) = delete;`、`linked_operation_options& operator=(const linked_operation_options&) = delete;` | 地址稳定，须存活到以 `options()` 启动的全部操作完成或 join |
| `linked_operation_options(linked_operation_options&&) = delete;`、`linked_operation_options& operator=(linked_operation_options&&) = delete;` | 同上 |
| `[[nodiscard]] const operation_options& options() const& noexcept RUVIA_LIFETIMEBOUND;` | 链接后的选项 |
| `const operation_options& options() const&& = delete;` | 拒绝从临时对象借出 |

- **分配**：0 或 1 个可取消父源时直接透传、不分配，其余规则同 [`stop_group`](#api-stop-token-h)。

**`class operation_deadline final`**：已启动操作解析后的截止期，在异步阶段间共享。

| 声明 | 契约 |
| --- | --- |
| `using clock_type = std::chrono::steady_clock;` | 时钟 |
| `operation_deadline() noexcept = default;` | 无上限 |
| `explicit operation_deadline(const std::optional<operation_timeout>& timeout) noexcept;` | 按当前时刻解析；空保持无上限 |
| `explicit operation_deadline(clock_type::time_point deadline) noexcept;` | 指定截止期 |
| `[[nodiscard]] std::optional<clock_type::time_point> deadline() const noexcept;` | 截止期 |
| `[[nodiscard]] std::optional<std::chrono::milliseconds> remaining() const noexcept;` | 过期为零；正余量向上取整到整毫秒，超出范围时饱和；无上限为 `std::nullopt` |
| `[[nodiscard]] bool expired() const noexcept;` | `now >= deadline` |
| `[[nodiscard]] operation_deadline constrained_by(const std::optional<operation_timeout>& timeout) const noexcept;` | 本截止期与 `timeout`（按当前时刻解析）中较早者 |
| `[[nodiscard]] std::optional<operation_timeout> timeout() const noexcept;` | 同一截止期的绝对 `operation_timeout`，交给嵌套操作；无上限为空 |

**`template <typename kind_type = std::monostate> requires(std::is_enum_v<kind_type> || std::is_same_v<kind_type, std::monostate>) class deadline_lifecycle final`**：分配无关的截止期状态，默认构造为未激活。它不读取时钟、不布置定时器，由调用方提供时刻。

| 声明 | 契约 |
| --- | --- |
| `using clock_type = std::chrono::steady_clock;` | 时钟 |
| `void arm(clock_type::time_point deadline_value, kind_type kind) noexcept;` | 进入激活态并记录类别 |
| `void arm(clock_type::time_point deadline_value) noexcept requires std::is_same_v<kind_type, std::monostate>;` | 仅 `std::monostate` 时可用 |
| `void reset() noexcept;` | 回到未激活 |
| `[[nodiscard]] bool expired() const noexcept;` | 处于过期态 |
| `[[nodiscard]] const kind_type* kind() const& noexcept RUVIA_LIFETIMEBOUND;` | 激活或过期时为类别指针，未激活为 `nullptr` |
| `const kind_type* kind() const&& = delete;` | 拒绝从临时对象借出 |
| `[[nodiscard]] std::optional<kind_type> expire(clock_type::time_point now) noexcept;` | 激活且截止期 `<= now` 时转为过期并返回类别；否则 `std::nullopt` |
| `[[nodiscard]] bool take_expired() noexcept;` | 回到未激活，返回此前是否过期 |

<a id="api-worker-timer-h"></a>
### 6.4 `worker_timer.h`

源码：[../ruvia-core/include/ruvia/worker_timer.h](../ruvia-core/include/ruvia/worker_timer.h)。单 Worker 侵入式定时器、等待截止期构件与协程睡眠。

**`class worker_timer_cancellation final`**：可跨线程取消一个已布置定时器的轻量句柄。

| 声明 | 契约 |
| --- | --- |
| `worker_timer_cancellation() noexcept = default;` | 无效句柄 |
| `void cancel() const noexcept;` | 任意线程请求取消对应代际。Worker 认领回调前收到的请求优先于到期，即使正在处理同一轮的其他定时器；重复请求只交付一次 `cancelled`。认领后请求无效，不等待回调退出 |
| `[[nodiscard]] bool valid() const noexcept;` | 弱引用的派发器仍存活且指向有效代际 |

- **借用与寿命**：句柄弱引用 Worker 派发器（不延长其寿命）；在停止回调中使用时，回调注销与之同步。

**`enum class worker_timer_status : std::uint8_t`**：`expired`；`cancelled`（`cancel_and_notify()`、`worker_timer_cancellation` 或 Worker 停机停止定时器队列）。

**`class worker_timer_registration final`**：定时器登记令牌，最近一次 `schedule()` 以弱引用绑定目标 Worker 派发器（不借用调用方的 `worker_ref` 对象，亦不延长 Worker 寿命）直到到期、取消或释放。

| 声明 | 契约 |
| --- | --- |
| `worker_timer_registration() noexcept = default;` | 未绑定 |
| `~worker_timer_registration();` | 等同于静默 `cancel()` |
| `worker_timer_registration(const worker_timer_registration&) = delete;`、`worker_timer_registration& operator=(const worker_timer_registration&) = delete;` | 地址固定 |
| `worker_timer_registration(worker_timer_registration&&) = delete;`、`worker_timer_registration& operator=(worker_timer_registration&&) = delete;` | 同上 |
| `[[nodiscard]] bool schedule(const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) &;` | 在 `worker` 上登记不可抛完成回调；同步校验顺序：空 `completion`（`std::invalid_argument`）→ 默认空 `worker_ref`（`std::invalid_argument`）→ 不在绑定 Worker 或已分离上下文（`std::logic_error`）→ 重入或仍处于待触发态（`std::logic_error`）；定时器队列已停止（含移入 `completion` 期间停止）时返回 `false`，不存储、不调用、保持未绑定 |
| `bool schedule(const worker_ref&, std::chrono::steady_clock::time_point, move_only_function<void(worker_timer_status) noexcept>) && = delete;` | 拒绝临时注册 |
| `void cancel() noexcept;` | 静默撤回尚未被 Worker 认领的回调，包括 `worker_timer_cancellation::cancel()` 请求的通知。在绑定 Worker 上立即释放（停机回调中也一样），跨线程由 Worker 异步释放；不等待已认领的回调退出，借用捕获须活到回调结束 |
| `void cancel_and_notify() noexcept;` | 解绑当前注册并请求交付 `cancelled`，在 Worker 自身线程上投递而不重入。之后销毁、取消或复用该注册均不撤回此次通知 |
| `[[nodiscard]] worker_timer_cancellation cancellation() const&;` | 跨线程取消句柄；未激活时抛 `std::logic_error` |
| `worker_timer_cancellation cancellation() const&& = delete;` | 拒绝从临时注册取句柄 |
| `[[nodiscard]] bool registered() const noexcept;` | 查询对应槽位当前是否仍在 Worker 队列中处于待触发状态（到期消耗、取消或派发器销毁后即返回 `false`，无需写回借用注册） |

- **完成线程**：完成回调在绑定 Worker 线程调用。
- **重入**：`schedule` 进入函数后先确定目标 Worker 并预留槽位，再移入完成对象。移动期间清空或改绑调用方的 `worker_ref` 不改变定时器归属；销毁注册对象则撤回本次登记，`schedule` 返回 `false`，不调用完成对象，也不影响在原址重建的注册。退役时先撤销旧定时器的活动代际，再移出完成对象；移出期间可复用同一注册或取消同一 Worker 上的其他定时器，原槽位在移出完成前不复用。
- **跨 Worker 复用**：到期或取消后可登记到另一个 Worker；该 Worker 以 acquire/release 次序观察释放，经完成得知到期的调用方即可复用。

**`class wait_bounds final`**：一次 Worker 绑定等待的截止期部分（启动时的 `operation_options`、启动时解析的截止期与结束它的定时器）。停止投递留给所有者：持锁内联或按 id 跳回 Worker。

| 声明 | 契约 |
| --- | --- |
| `explicit wait_bounds(operation_options options) noexcept;` | 冷状态 |
| `wait_bounds(wait_bounds&& other) noexcept;` | 仅冷状态可移动，已启动时 `std::terminate()` |
| `wait_bounds(const wait_bounds&) = delete;`、`wait_bounds& operator=(const wait_bounds&) = delete;`、`wait_bounds& operator=(wait_bounds&&) = delete;` | 已启动后被定时器引用 |
| `void start(const worker_ref& worker, const char* affinity_message) &;` | 所有者 `await_ready` 第一步；借用 `worker` 至析构；不在该 Worker 抛 `std::logic_error`（`affinity_message` 为空指针时回落默认消息），重复启动抛 `std::logic_error`；相对上限从此刻计时 |
| `void start(const worker_ref&, const char*) && = delete;` | 拒绝临时 `wait_bounds` |
| `void start(worker_ref&&, const char*) & = delete;`、`void start(const worker_ref&&, const char*) & = delete;` | 编译期拒绝临时 Worker 句柄 |
| `[[nodiscard]] const stop_token& token() const& noexcept RUVIA_LIFETIMEBOUND;`<br>`const stop_token& token() const&& = delete;` | 从左值借用操作令牌；显式删除右值重载 |
| `[[nodiscard]] bool stop_requested() const noexcept;` | 令牌已请求停止 |
| `[[nodiscard]] bool deadline_passed() const noexcept;` | 截止期已过 |
| `[[nodiscard]] std::optional<wait_status> ended() const noexcept;` | 依次报告 `cancelled`、`timed_out`；均未结束时为空 |
| `template <typename owner_type, void (owner_type::*end)(wait_status) noexcept> [[nodiscard]] bool arm_deadline(owner_type& owner) &;`<br>`template <typename owner_type, void (owner_type::*end)(wait_status) noexcept> bool arm_deadline(owner_type&) && = delete;` | 布置截止期定时器（拒绝临时 `wait_bounds`）：到期以 `timed_out`、定时器队列先停止以 `worker_stopping` 在 Worker 上调用 `(owner.*end)`；无截止期时不布置并返回 `true`；队列已停止返回 `false`，不存储、不调用 `end`；分配可抛出，由所有者回滚 |
| `void cancel_deadline() noexcept;` | 静默取消定时器 |
| `[[nodiscard]] worker_timer_cancellation deadline_cancellation() const&;` | 跨线程取消已布置定时器，`end` 随后以 `worker_stopping` 运行；未布置时抛 `std::logic_error` |
| `worker_timer_cancellation deadline_cancellation() const&& = delete;` | 拒绝从临时对象取句柄 |

- **成员次序**：`wait_bounds` 须声明在所有者末位的 `stop_registration` 之前；持有停止回调也会获取的锁的完成路径只调用 `cancel_deadline()`，不得重置停止注册（会 join 回调而死锁）。

**`enum class sleep_status : std::uint8_t`**：`elapsed`；`cancelled`（传入的 `stop_token` 已请求停止）；`worker_stopping`（Worker 正在停止定时器队列）。

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] sleep_operation sleep_for(const worker_ref& worker_value RUVIA_LIFETIMEBOUND, timeout_duration duration, stop_token stop_token_value = {}) noexcept;` | 睡眠 `duration`，等价于启动时刻的 `sleep_until(now + duration)` |
| `sleep_operation sleep_for(worker_ref&&, timeout_duration, stop_token = {}) = delete;`、`sleep_operation sleep_for(const worker_ref&&, timeout_duration, stop_token = {}) = delete;` | `worker` 被借用到操作完成或冷丢弃 |
| `[[nodiscard]] sleep_operation sleep_until(const worker_ref& worker_value RUVIA_LIFETIMEBOUND, std::chrono::steady_clock::time_point deadline, stop_token stop_token_value = {}) noexcept;` | 睡眠到 `deadline` |
| `sleep_operation sleep_until(worker_ref&&, std::chrono::steady_clock::time_point, stop_token = {}) = delete;`、`sleep_operation sleep_until(const worker_ref&&, std::chrono::steady_clock::time_point, stop_token = {}) = delete;` | 同上 |

- **目标语义**：非正时长与已过截止期不挂起；没有停止时返回 `elapsed`。时长饱和，`hours::max()` 等效于等待停止。
- **停止与取消**：启动时若 `stop_token` 已停止直接返回 `cancelled`；若 Worker 已停止定时器队列返回 `worker_stopping`（均不抛异常）。挂起期间令牌取消或 Worker 停机亦分别返回 `cancelled` 与 `worker_stopping`。
- **跨线程取消**：停止回调可能运行在其他线程，取消经 Worker 校验后执行；睡眠已结束后的迟到停止无效果。

**`class sleep_operation final`**：冷操作规则见 [2.2](#22-惰性任务与冷操作)。

| 声明 | 契约 |
| --- | --- |
| `sleep_operation(const sleep_operation&) = delete;`、`sleep_operation& operator=(const sleep_operation&) = delete;`、`sleep_operation& operator=(sleep_operation&&) = delete;` | 不可复制或赋值 |
| `sleep_operation(sleep_operation&& other) noexcept;` | 仅进入 `await_ready()` 前可移动（移后源析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；**一旦调用过 `await_ready()`（含非正时长未挂起同步完成），移动均经 `wait_bounds` 触发 `std::terminate()`** |
| `~sleep_operation();` | 已挂起但尚未进入 `await_resume()`（含定时器或取消已入恢复队列）即被销毁时触发 `std::terminate()` |
| `void operator&() const = delete;` | 不可取址 |
| `[[nodiscard]] bool await_ready();` | 须在绑定 Worker（否则 `std::logic_error`）；已停止或已到期时不挂起 |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 布置定时器；队列已停止时不挂起 |
| `[[nodiscard]] sleep_status await_resume() noexcept;` | 清除挂起守卫并返回完成时确定的结果：正常到期且未取消为 `elapsed`，令牌停止优先返回 `cancelled`，Worker 停止定时器队列返回 `worker_stopping`。已挂起的睡眠在后续 Worker 轮次恢复 |

<a id="api-worker-cancellation-h"></a>
### 6.5 `worker_cancellation.h`

源码：[../ruvia-core/include/ruvia/worker_cancellation.h](../ruvia-core/include/ruvia/worker_cancellation.h)。把任意线程上的停止请求按操作 id 投递回 Worker 校验的构件；`pool_lease_scheduler` 即由其组合。

所有者要求：`owner_type` 满足 `template <typename owner_type> concept worker_cancellation_owner = requires(owner_type& owner, std::uint64_t operation_id) { { owner.cancel_operation_by_id(operation_id) } noexcept; };`；所有者析构时调用 `target->detach(*this)`。

**`template <typename owner_type> class worker_cancellation_target final : public std::enable_shared_from_this<worker_cancellation_target<owner_type>>`**：只持有可分离的所有者指针与稳定 `worker_ref`；排队的投递保留目标，释放不依赖所有者寿命。

| 声明 | 契约 |
| --- | --- |
| `worker_cancellation_target(constructor_token, owner_type& owner_value, const worker_ref& worker_value) noexcept;` | 构造令牌为私有，只能经 `make_worker_cancellation_target` 创建 |
| `worker_cancellation_target(const worker_cancellation_target&) = delete;`、`worker_cancellation_target& operator=(const worker_cancellation_target&) = delete;` | 由 `shared_ptr` 持有 |
| `worker_cancellation_target(worker_cancellation_target&&) = delete;`、`worker_cancellation_target& operator=(worker_cancellation_target&&) = delete;` | 同上 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;`、`const worker_ref& worker() const&& = delete;` | 绑定 Worker |
| `[[nodiscard]] std::uint64_t next_operation_id();` | 分配非零操作 id（回绕时跳过 0）；不在绑定 Worker 线程调用抛 `std::logic_error` |
| `[[nodiscard]] std::shared_ptr<worker_cancellation_target> retain() noexcept;` | 取得共享所有权；对象不由 `shared_ptr` 持有时 `std::terminate()` |
| `void dispatch(std::uint64_t operation_id) noexcept;` | 所有者仍附着时调用其 `cancel_operation_by_id` |
| `void detach(owner_type& owner_value) noexcept;` | 分离所有者；已附着其他所有者时 `std::terminate()` |

| 声明 | 契约 |
| --- | --- |
| `template <worker_cancellation_owner owner_type> [[nodiscard]] inline std::shared_ptr<worker_cancellation_target<owner_type>> make_worker_cancellation_target(owner_type& owner_value, const worker_ref& worker_value);` | 创建目标 |
| `template <typename target_type> class worker_cancellation_dispatch final` | `worker_cancellation_dispatch(std::shared_ptr<target_type> target, std::uint64_t operation_id) noexcept;` 保留目标；`void operator()() noexcept;` 调用 `target->dispatch(id)` |
| `template <typename target_type> class worker_cancellation_post final` | `worker_cancellation_post(target_type* target, std::uint64_t operation_id) noexcept;`（空目标 `std::terminate()`）；`void operator()() noexcept;` 在绑定 Worker 线程上直接 `dispatch`，跨线程则 `retain()` 后经 `defer_completion` 投递 `worker_cancellation_dispatch`（上下文已分离时忽略；若 `defer_completion` 分配抛出 `std::bad_alloc`，以 `"worker cancellation dispatch"` 上报 `report_unhandled_failure` 并触发 `std::terminate()`） |
| `template <typename target_type> inline constexpr bool worker_cancellation_post_is_inline` | 投递与分派可调用对象都能放入 `move_only_function` 内联存储时为真 |

**`template <typename target_type> class worker_cancellation_registration final`**：要求 `worker_cancellation_post_is_inline<target_type>`（`static_assert`）。Worker 亲和，拥有所给身份直到 `reset()`。

| 声明 | 契约 |
| --- | --- |
| `worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND);` | 借用目标（不保留共享引用，零原子引用计数开销），分配新 id 并写入 `identity`；空目标抛 `std::invalid_argument`，不在绑定 Worker 线程调用抛 `std::logic_error` |
| `worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND, std::uint64_t operation_id);` | 借用目标（不保留共享引用），使用显式非零 `operation_id` 并写入 `identity`；空目标或 `operation_id == 0` 抛 `std::invalid_argument`，不在绑定 Worker 线程调用抛 `std::logic_error` |
| `worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&) = delete;`、`worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&) = delete;`<br>`worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;`、`worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;` | 目标须由调用方持续持有直到 `reset()` join 回调 |
| `worker_cancellation_registration(const worker_cancellation_registration&) = delete;`、`worker_cancellation_registration& operator=(const worker_cancellation_registration&) = delete;` | 固定地址 |
| `worker_cancellation_registration(worker_cancellation_registration&&) = delete;`、`worker_cancellation_registration& operator=(worker_cancellation_registration&&) = delete;` | 同上 |
| `~worker_cancellation_registration();` | 等同 `reset()` |
| `[[nodiscard]] std::uint64_t id() const noexcept;` | 本次操作 id |
| `void arm(const stop_token& token);` | 仅一次（重复或 `reset()` 后抛 `std::logic_error`）；可取消时注册 `worker_cancellation_post`；已请求的停止内联交付，因此须先绑定所有者状态再 `arm` |
| `void reset() noexcept;` | join 回调后清除身份（`identity` 仍为本 id 时置 0）；迟到的投递不会命中复用的槽位 |

<a id="api-operation-interrupt-h"></a>
### 6.6 `operation_interrupt.h`

源码：[../ruvia-core/include/ruvia/operation_interrupt.h](../ruvia-core/include/ruvia/operation_interrupt.h)。单通道互斥租约、宿主级链接取消与运行期 Worker 亲和 I/O 超时/取消中断构件。

**`class operation_lane_lease final`**

| 声明 | 契约 |
| --- | --- |
| `explicit operation_lane_lease(bool& active RUVIA_LIFETIMEBOUND) noexcept;` | `active == false` 时抢占通道并置 `active = true`；已被占用时不改动 `active` 且租约处于未获取态 |
| `operation_lane_lease(const operation_lane_lease&) = delete;`、`operation_lane_lease& operator=(const operation_lane_lease&) = delete;`、`operation_lane_lease& operator=(operation_lane_lease&&) = delete;` | 不可复制或赋值 |
| `operation_lane_lease(operation_lane_lease&& other) noexcept;` | 转移租约所有权；移后源 `static_cast<bool>(lease) == false`，析构不再修改 `active` |
| `~operation_lane_lease() noexcept;` | 持有租约时将 `active` 归零释放 |
| `[[nodiscard]] explicit operator bool() const noexcept;` | 是否持有有效通道租约 |

**自由函数、概念与枚举**

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] inline operation_lane_lease acquire_operation_lane(bool& active RUVIA_LIFETIMEBOUND, const char* in_progress_message);` | 获取通道互斥租约；已被占用时同步抛 `std::logic_error`（`in_progress_message == nullptr` 时回落 `"operation lane is already active"`） |
| `template <typename start_type> concept linked_operation_starter` | 约束按值传递的启动器：非引用、可移动构造、以 `(start_type&, const operation_options&)` 可调用且返回 `task<T>` |
| `template <linked_operation_starter start_type> [[nodiscard]] std::invoke_result_t<start_type&, const operation_options&> start_linked_operation(const operation_options& options, const stop_token& host_stop, start_type start);` | 将操作选项与宿主 `host_stop` 合并后启动（永不以用户令牌冲掉宿主停机）：任一侧不可停止或两侧相同时零包装帧直接调用 `start`，两侧独立可停止时分配轻量包装协程持有 `linked_operation_options` 直至操作完成 |
| `[[nodiscard]] inline operation_options bound_operation_options(const operation_options& options, const stop_token& host_stop) noexcept;` | 用户令牌可停止时保留 `options`，否则替换为 `host_stop`（仅当 `make_operation_link` 返回 `nullptr` 时足以单独表达完整取消输入） |
| `[[nodiscard]] inline std::unique_ptr<const linked_operation_options> make_operation_link(const operation_options& options, const stop_token& host_stop);` | 为跨调用存活的长寿命宿主资源（流、事务）按需堆分配链接取消；单源足够时返回 `nullptr` |
| `enum class operation_interrupt_cause : std::uint8_t { cancelled, timed_out, worker_stopping };` | 中断原因枚举（停止令牌取消、截止期到期、绑定 Worker 定时器队列停机） |

**`class operation_interrupt_source final`**：固定地址的宿主级运行中操作中断路由表（宿主须保活至其上全部操作完成）。

| 声明 | 契约 |
| --- | --- |
| `operation_interrupt_source() noexcept = default;` | 默认构造时尚未绑定任何 Worker；由首个通过参数与预取消/预过期检查的 `operation_interrupt` 永久绑定到当前 `worker_id`（之后在另一 Worker 上共用本 `source` 抛 `std::logic_error`） |
| `operation_interrupt_source(const operation_interrupt_source&) = delete;`、`operation_interrupt_source& operator=(const operation_interrupt_source&) = delete;`<br>`operation_interrupt_source(operation_interrupt_source&&) = delete;`、`operation_interrupt_source& operator=(operation_interrupt_source&&) = delete;` | 地址固定 |
| `~operation_interrupt_source();` | 自动分离内部 `worker_cancellation_target`，迟到跨线程取消不再触达宿主 |
| `void cancel_operation_by_id(std::uint64_t id) noexcept;` | 满足 `worker_cancellation_owner`：在绑定 Worker 线程按非零 `id` 定位在途 `operation_interrupt` 并触发 `cancelled` |

**`class operation_interrupt final`**：单个运行中操作的截止期定时器与停止令牌守卫。

| 声明 | 契约 |
| --- | --- |
| `using interrupt_type = void (*)(void*) noexcept;` | 无类型中断回调函数指针 |
| `operation_interrupt(operation_interrupt_source& source RUVIA_LIFETIMEBOUND, const worker_ref& worker_value RUVIA_LIFETIMEBOUND, const operation_options& options, void* target RUVIA_LIFETIMEBOUND, interrupt_type interrupt, const char* operation_name RUVIA_LIFETIMEBOUND);`<br>`operation_interrupt(operation_interrupt_source&&, const worker_ref&, const operation_options&, void*, interrupt_type, const char*) = delete;`<br>`operation_interrupt(operation_interrupt_source&, worker_ref&&, const operation_options&, void*, interrupt_type, const char*) = delete;`<br>`operation_interrupt(operation_interrupt_source&, const worker_ref&&, const operation_options&, void*, interrupt_type, const char*) = delete;` | 布置无类型中断守卫（显式删除右值 `source` 与右值 `worker_ref` 重载）；同步前置校验顺序见下方说明 |
| `template <typename fn_type, fn_type interrupt_fn, typename target_type> requires std::is_nothrow_invocable_v<fn_type, target_type&> operation_interrupt(operation_interrupt_source& source RUVIA_LIFETIMEBOUND, const worker_ref& worker_value RUVIA_LIFETIMEBOUND, const operation_options& options, target_type& target RUVIA_LIFETIMEBOUND, std::integral_constant<fn_type, interrupt_fn>, const char* operation_name RUVIA_LIFETIMEBOUND);`<br>（右值 `source&&`、`worker_ref&&`、`const worker_ref&&` 与非左值 `target_type&&` 共 4 个重载 `= delete`） | 编译期类型安全绑定构造，转发至无类型构造 |
| `template <auto interrupt_fn, typename target_type> requires std::is_nothrow_invocable_v<decltype(interrupt_fn), target_type&> [[nodiscard]] static operation_interrupt bind(operation_interrupt_source& source RUVIA_LIFETIMEBOUND, const worker_ref& worker_value RUVIA_LIFETIMEBOUND, const operation_options& options, target_type& target RUVIA_LIFETIMEBOUND, const char* operation_name RUVIA_LIFETIMEBOUND);`<br>（右值 `source&&`、`worker_ref&&`、`const worker_ref&&` 与非左值 `target_type&&` 共 4 个重载 `= delete`） | 编译期类型安全绑定静态工厂（共 11 个右值 `= delete` 重载防止悬垂借用） |
| `operation_interrupt(const operation_interrupt&) = delete;`、`operation_interrupt& operator=(const operation_interrupt&) = delete;`<br>`operation_interrupt(operation_interrupt&&) = delete;`、`operation_interrupt& operator=(operation_interrupt&&) = delete;` | 地址固定 |
| `~operation_interrupt();` | 先 `cancellation_.reset()` 汇合外线程停止回调并清零 `id_`，再从 `source` 摘链并静默取消定时器；析构返回后迟到投递不再触发回调 |
| `[[nodiscard]] bool interrupted() const noexcept;` | 是否已记录中断原因 |
| `[[nodiscard]] std::optional<operation_interrupt_cause> cause() const noexcept;` | 首次触发的中断原因 |
| `void throw_if_interrupted() const;` | 已中断时按 `cause()` 与 `operation_name_` 调用 `throw_cause` |
| `[[noreturn]] static void throw_cause(operation_interrupt_cause cause, const char* operation_name);` | `timed_out` 抛 `std::system_error(std::errc::timed_out, ...)`，`cancelled` 与 `worker_stopping` 均抛 `std::system_error(std::errc::operation_canceled, ...)`（`operation_name == nullptr` 回落 `"operation interrupted"`） |

- **构造期同步校验顺序与回调三要素**：构造时严格按序检查：① `!worker_value.is_current()` 抛 `std::logic_error` $\rightarrow$ ② `source` 已绑定其他 Worker 抛 `std::logic_error` $\rightarrow$ ③ `interrupt == nullptr || operation_name == nullptr` 抛 `std::invalid_argument` $\rightarrow$ ④ `options.stop_token_.stop_requested()` 抛 `std::system_error(operation_canceled)` $\rightarrow$ ⑤ 截止期 `<= now` 抛 `std::system_error(timed_out)` $\rightarrow$ ⑥ 首次绑定 `source` 并布置定时器，若定时器队列已停返回 `false` 抛 `std::system_error(operation_canceled)`。若在布置定时器后、`arm` 停止令牌前并发请求了停止，`arm` 在绑定 Worker 上内联触发一次 `interrupt` 并正常完成构造（此时 `interrupted() == true`）。中断回调由 `operation_interrupt` 无分配持有函数指针与 `target_`，始终在绑定 Worker 线程调用至多一次（`noexcept`）。

**`class operation_steps final`**：多阶段操作共享剩余截止期与同一 `stop_token`。

| 声明 | 契约 |
| --- | --- |
| `explicit operation_steps(operation_options operation) noexcept;` | 构造期即解析绝对截止期并移入 `stop_token_` |
| `[[nodiscard]] std::optional<operation_options> try_next() const noexcept;` | 生成携带同一绝对截止期与 `stop_token` 的下一步 `operation_options`；截止期已过时返回 `std::nullopt` |
| `[[nodiscard]] bool interrupted_by(operation_interrupt_cause cause) const noexcept;` | `timed_out` 返回 `deadline_.expired()`，`cancelled` 返回 `stop_.stop_requested()`，`worker_stopping` 返回 `false`（Worker 停机不归因于操作自身） |
| `[[nodiscard]] bool interrupted(const std::system_error& error) const noexcept;` | 判定 `std::errc::timed_out` 或 `std::errc::operation_canceled` 异常是否源于本操作自身的截止期或停止令牌 |

---

## 7. Worker 等待与槽位池原语

<a id="api-wait-result-h"></a>
### 7.1 `wait_result.h`

源码：[../ruvia-core/include/ruvia/wait_result.h](../ruvia-core/include/ruvia/wait_result.h)。Worker 绑定等待的五态结果。

**`enum class wait_status : std::uint8_t`**

| 成员 | 含义 |
| --- | --- |
| `value` | 持有值 |
| `closed` | 对端或接收端已关闭 |
| `worker_stopping` | 绑定 Worker 停机：停机通知到达，或有时限等待发现（或挂起时遇到）定时器队列停止 |
| `timed_out` | `operation_options::timeout_` 到期 |
| `cancelled` | `operation_options::stop_token_` 触发 |

**`template <typename T> class wait_result final`**：类别在构造后固定。

| 声明 | 契约 |
| --- | --- |
| `wait_result(const wait_result&) = default;`<br>`wait_result(wait_result&&) noexcept(std::is_void_v<T> \|\| std::is_nothrow_move_constructible_v<T>) = default;` | 跟随负载的复制/移动语义；移动构造或 `take_value()` 后源对象的 `status()` / `has_value()` / `ok()` 保持不变（区别于移后置空的 `delivery_result`），持值时源内 `T` 处于其自身的移动后状态 |
| `wait_result& operator=(const wait_result&) = delete;`、`wait_result& operator=(wait_result&&) = delete;` | 不可重新赋值；替换时用新局部变量或 `std::optional::emplace()` |
| `[[nodiscard]] wait_status status() const noexcept;` | 总是可用于穷举处理 |
| `[[nodiscard]] bool has_value() const noexcept;` | `status() == wait_status::value` |
| `[[nodiscard]] bool ok() const noexcept;` | 统一成功谓词，等价于 `has_value()` |
| `[[nodiscard]] std::add_lvalue_reference_t<const T> value() const& RUVIA_LIFETIMEBOUND requires(!std::is_void_v<T>);`<br>`void value() const& requires std::is_void_v<T>;` | 借出负载或校验单元完成；无值抛 `std::logic_error` |
| `std::add_lvalue_reference_t<const T> value() const&& requires(!std::is_void_v<T>) = delete;`<br>`void value() const&& requires std::is_void_v<T> = delete;` | 右值只能提取 |
| `[[nodiscard]] T take_value() && requires(!std::is_void_v<T>);`<br>`void take_value() && requires std::is_void_v<T>;` | 提取负载（`T = void` 时不带 `[[nodiscard]]`，校验完成并返回 `void`）；无值抛 `std::logic_error`；不改变源的类别 |
| `template <typename u_type> requires(!std::is_void_v<T> && std::constructible_from<T, u_type&&>) [[nodiscard]] static wait_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<T, u_type&&>);`<br>`[[nodiscard]] static wait_result from_value() noexcept requires std::is_void_v<T>;` | 供组合等待产生同类结果（统一主模板支持 `T` 与 `void`） |
| `[[nodiscard]] static wait_result from_status(wait_status status);` | 仅接受 `closed`、`worker_stopping`、`timed_out`、`cancelled`；`value` 或未定义的枚举值抛 `std::invalid_argument` |

- **异常安全**：负载构造或提取抛出不会使已有结果失去类别；通道与单次交付支持可抛异常的负载，不要求其移动为 `noexcept`。

<a id="api-channel-h"></a>
### 7.2 `channel.h`

源码：[../ruvia-core/include/ruvia/channel.h](../ruvia-core/include/ruvia/channel.h)。有界 MPSC 通道：多生产者跨线程发送，单接收端绑定一个 Worker（支持同 Worker 上多个并发挂起接收操作，按严格 FIFO 顺序交付）。

**`enum class channel_send_status : std::uint8_t`**

| 成员 | 含义 |
| --- | --- |
| `sent` | 已交付或入队 |
| `full` | 仅 `send()`：全部槽位暂被占用 |
| `closed` | 通道已关闭（或空发送端） |
| `worker_stopping` | 通道 Worker 停机；`send_wait` 还包括等待方 Worker 停机 |
| `timed_out` | 仅 `send_wait()`：上限到期 |
| `cancelled` | 仅 `send_wait()`：令牌触发 |

| 声明 | 契约 |
| --- | --- |
| `template <typename T> concept channel_object` / `template <typename T> concept channel_value` | `channel_object` 要求非 cv 对象类型（允许前置声明的自引用负载形成句柄类型）；`channel_value` 另要求 `std::move_constructible<T>` |
| `struct channel_options final { std::size_t capacity_{0}; };` | 限制缓冲值与正在构造的发送预留；`0` 抛 `std::invalid_argument`，`SIZE_MAX` 抛 `std::length_error`；另预分配一个交付槽，供已分配给接收方的值在缓冲重新填满时使用 |
| `template <channel_object T> using channel_send_result = delivery_result<T, channel_send_status, channel_send_status::sent>;` | 未交付时退回值 |
| `template <channel_value T> [[nodiscard]] std::pair<channel_sender<T>, channel_receiver<T>> make_channel(worker_ref worker_value, channel_options options);` | 返回配对的发送端和接收端；无效 Worker 抛 `std::invalid_argument`，Worker 已停止接收抛 `std::runtime_error` |

- **容量与 `full`**：所有槽位暂被接收或销毁操作占用时，`send()` 可在缓冲未满时也返回 `full`。

**`template <channel_object T> class channel_sender final`**：可复制，多生产者共享（类模板声明仅要求 `channel_object<T>` 以支持前置声明的自引用类型；默认构造、析构、`make_channel` 与 `send_wait` 要求完整的 `channel_value<T>`）。

| 声明 | 契约 |
| --- | --- |
| `channel_sender() noexcept;` | 空发送端（`valid() == false`，`send()` 返回 `closed`，`close()` 无操作） |
| `channel_sender(const channel_sender&) noexcept = default;`、`channel_sender& operator=(const channel_sender&) noexcept = default;`<br>`channel_sender(channel_sender&&) noexcept = default;`、`channel_sender& operator=(channel_sender&&) noexcept = default;`、`~channel_sender();` | 共享或转移通道发送权；移动构造/移动赋值后源成为空发送端（`valid() == false`） |
| `[[nodiscard]] bool valid() const noexcept;` | 关联通道 |
| `[[nodiscard]] channel_send_result<T> send(T&& value) const;` | 任意线程；有空槽立即投递，否则 `full`；关闭或停机退回值；从不返回 `timed_out` / `cancelled` |
| `[[nodiscard]] channel_send_result<T> send(const T& value) const requires std::copy_constructible<T>;` | 同上，复制负载 |
| `template <typename u_type = T> requires std::same_as<u_type, T> && channel_value<u_type> [[nodiscard]] channel_send_operation<T> send_wait(T&& value, operation_options options = {}) const noexcept(std::is_nothrow_move_constructible_v<u_type>);` | 等待式发送的冷操作；启动时先检查取消 / 截止期，再预留空槽；拒绝时退回负载 |
| `template <typename u_type = T> requires std::same_as<u_type, T> && channel_value<u_type> && std::copy_constructible<u_type> [[nodiscard]] channel_send_operation<T> send_wait(const T& value, operation_options options = {}) const noexcept(std::is_nothrow_copy_constructible_v<u_type>);` | 同上，复制负载 |
| `void close() const noexcept;` | 停止发送，接收方仍可取完缓冲值 |

- **调用期保活**：`send()` 调用期间（含负载移动与析构）调用者对象须存活；负载代码同步改绑该句柄不改变本次目标。
- **顺序**：并发发送按发布顺序交付；负载移动期间通道关闭时退回该值；负载移动抛出时归还预留并重抛。
- **关闭时的等待结果**：已挂起的收发等待若已取消或到期，关闭不覆盖其终止结果。发送端关闭仍允许接收方排空已缓冲的值。

**`template <channel_object T> class channel_send_operation final`**：一次 `send_wait()`；冷操作规则见 [2.2](#22-惰性任务与冷操作)。

| 声明 | 契约 |
| --- | --- |
| `channel_send_operation(const channel_send_operation&) = delete;`、`channel_send_operation& operator=(const channel_send_operation&) = delete;`、`channel_send_operation& operator=(channel_send_operation&&) = delete;` | 不可复制或赋值 |
| `channel_send_operation(channel_send_operation&& other) noexcept(std::is_nothrow_move_constructible_v<T>);` | 仅启动前可移动，已启动时 `std::terminate()`；负载移动抛出时，源操作保留通道和等待选项，负载状态由其移动构造决定 |
| `void operator&() const = delete;` | 不可取址 |
| `~channel_send_operation();` | 挂起后未消费即析构触发 `std::terminate()`；否则摘下等待节点并归还挂起前已预留未消费的槽位 |
| `[[nodiscard]] bool await_ready();` | 非空发送端须在某个 Worker 线程启动（否则 `std::logic_error`），不必是通道 Worker；重复启动或在成功移出的源操作上启动，抛 `std::logic_error`；空发送端直接 `closed`；其余先检查通道关闭 / 停机，再检查已取消 / 已过期 / 等待方 Worker 停机，最后尝试预留空槽；无空槽时若等待方为异 Worker 且未登记停机监听，先向该 Worker 注册停机观察，再排入 FIFO 发送等待队列 |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 为已排队的 FIFO 等待者布置截止期定时器并发布挂起状态（定时器队列已停止或等待方不再接收时以 `worker_stopping` 完成）；实际挂起时注册停止回调 |
| `[[nodiscard]] channel_send_result<T> await_resume();` | `sent` 时在等待方 Worker 上填入预留槽并发布；其余状态退回值 |

- **FIFO 预留**：接收方释放的空位按 FIFO 预留给队首等待者，等待者在自己的 Worker 上恢复后填入，不内联。
- **取消准入与退回**：启动时已停止的 `stop_token_` 或已过期的绝对截止期，即使存在空槽也分别报告 `cancelled` / `timed_out`，不预留槽位、不发布消息，完整退回待发送负载；与 [`run_blocking`](#api-blocking-pool-h) 的投递前检查一致。相对上限仍从 `co_await` 启动计时。准入后取消仍是协作式，不承诺撤回已预留或已投递的消息；`receive()` 的已有结果优先规则不变，仍可交付、排空已有值。
- **无上限等待**：没有上限与令牌时，等待持续到出现空位、通道关闭或任一 Worker 停机。
- **异 Worker 观察**：只在该 Worker 有排队发送者时订阅停机；最后一个等待者离队后解除订阅，通道不因已完成的发送而保活该 Worker。

**`template <channel_object T> class channel_receiver final`**：唯一接收端，绑定通道 Worker；允许同 Worker 上多个并发 `receive()` 等待并按严格 FIFO 交付。

| 声明 | 契约 |
| --- | --- |
| `using receive_operation = channel_receive_operation<T>;` | 顶层接收等待操作别名 |
| `channel_receiver() = delete;` | 只能由 `make_channel` 产生 |
| `channel_receiver(const channel_receiver&) = delete;`、`channel_receiver& operator=(const channel_receiver&) = delete;`、`channel_receiver& operator=(channel_receiver&&) = delete;` | 唯一所有者 |
| `channel_receiver(channel_receiver&&) noexcept = default;` | 转移接收端；移后源 `valid() == false`，析构与 `close()` 安全无操作，调 `worker()` 抛 `std::logic_error`，**调 `receive()` 返回空冷操作（冷丢弃安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）** |
| `~channel_receiver();` | 要求 `channel_value<T>`；等同 `close()` |
| `[[nodiscard]] bool valid() const noexcept;` | 持有状态 |
| `[[nodiscard]] receive_operation receive(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND;` | 冷接收（借用接收端）；已过的截止期在无缓冲值时报告 `timed_out` |
| `receive_operation receive(operation_options = {}) && = delete;` | 要求具名接收端，避免临时接收端析构把操作变成已关闭 |
| `[[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;` | 每次接收必须运行的 Worker；被移空的接收端（`!valid()`）调用时抛 `std::logic_error` |
| `const worker_ref& worker() const&& = delete;` | 拒绝从临时接收端借出 |
| `void close() noexcept;` | 退役接收侧：首次退役的调用线程销毁缓冲值，重入不会重复排空。之后接收报告 `closed`；Worker 停机保持 `worker_stopping` |

**`template <channel_object T> class channel_receive_operation final`**（亦即 `channel_receiver<T>::receive_operation`）：冷操作规则见 [2.2](#22-惰性任务与冷操作)；冷丢弃不影响通道。

| 声明 | 契约 |
| --- | --- |
| `channel_receive_operation(channel_receive_operation&& other) noexcept;` | 仅启动前可移动，已启动时 `std::terminate()` |
| `channel_receive_operation(const channel_receive_operation&) = delete;`、`channel_receive_operation& operator=(const channel_receive_operation&) = delete;`、`channel_receive_operation& operator=(channel_receive_operation&&) = delete;` | 不可复制或赋值 |
| `void operator&() const = delete;` | 不可取址 |
| `~channel_receive_operation();` | 挂起后未消费即析构触发 `std::terminate()`；否则摘下等待节点并归还挂起前已就绪未消费的槽位 |
| `[[nodiscard]] bool await_ready();` | 须在通道 Worker（否则 `std::logic_error`）；重复或移出后启动抛 `std::logic_error`；有缓冲值（且接收端未关闭）、已停机、已关闭、已取消或已过期时直接完成，否则排入多接收者 FIFO 等待队列 |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 为已排队的 FIFO 接收者布置截止期定时器并发布挂起状态（定时器队列已停止时以 `worker_stopping` 完成）；实际挂起时注册停止回调 |
| `[[nodiscard]] wait_result<T> await_resume();` | 取出值并归还槽位（同时按 FIFO 唤醒等待发送方），或返回终止状态。即使负载移动时销毁等待物，槽位也保留至结果构造成功或抛出后再回收 |

- **并发 FIFO 接收**：允许多个协程在同一通道 Worker 上并发 `co_await receiver.receive(...)`；发送发布时跳过队首已取消或已超时的等待者，直接将槽位交付给首个有效队首接收者，并归还空位给等待发送方。
- **交付状态保活**：`send()` 在移动负载前固定状态所有权；缓冲负载析构可关闭通道或销毁端点，接收端退役时以自身持有的状态完成排空。

<a id="api-one-shot-h"></a>
### 7.3 `one_shot.h`

源码：[../ruvia-core/include/ruvia/one_shot.h](../ruvia-core/include/ruvia/one_shot.h)。跨线程单次值交付。

**`enum class one_shot_complete_status : std::uint8_t`**

| 成员 | 含义 |
| --- | --- |
| `completed` | 值已交付或就绪 |
| `already_completed` | 已有值就绪或已被消费 |
| `in_progress` | 另一交付正在构造值 |
| `receiver_closed` | 接收端已关闭（或空 completion） |
| `worker_stopping` | 绑定 Worker 停机 |

| 声明 | 契约 |
| --- | --- |
| `template <typename T> concept one_shot_payload` / `template <typename T> concept one_shot_value` | `one_shot_payload` 允许 `void` 或非 cv 对象类型；`one_shot_value` 另要求非 `void` 时满足 `std::move_constructible<T>` |
| `template <one_shot_payload T> using one_shot_complete_result = delivery_result<T, one_shot_complete_status, one_shot_complete_status::completed>;` | 被拒时退回值（`T = void` 时无退回负载） |
| `template <one_shot_value T> [[nodiscard]] std::pair<one_shot_completion<T>, one_shot_receiver<T>> make_one_shot(worker_ref worker_value);` | 返回配对的一次性交付端和接收端（原生支持 `T = void`）；无效 Worker 抛 `std::invalid_argument`，Worker 已停止接收抛 `std::runtime_error` |

发送端和接收端的类型声明允许 `T` 尚不完整，例如负载类型自身包含一个 `one_shot_completion<T>`。创建交付对时，非 `void` 负载必须完整且可移动构造。

**`template <one_shot_payload T> class one_shot_completion final`**：移动唯一的线性交付句柄（不可复制，区别于多生产者可复制的 `channel_sender`）。

| 声明 | 契约 |
| --- | --- |
| `one_shot_completion() noexcept = default;` | 空句柄，`complete(...)` 返回 `receiver_closed` |
| `one_shot_completion(const one_shot_completion&) = delete;`、`one_shot_completion& operator=(const one_shot_completion&) = delete;` | 不可复制 |
| `one_shot_completion(one_shot_completion&&) noexcept = default;`、`one_shot_completion& operator=(one_shot_completion&&) noexcept = default;`、`~one_shot_completion() = default;` | 移动后源 `valid() == false`，`complete(...)` 返回 `receiver_closed` |
| `[[nodiscard]] bool valid() const noexcept;` | 关联交付 |
| `[[nodiscard]] one_shot_complete_result<T> complete(T&& value) const requires(!std::is_void_v<T> && one_shot_value<T>);` | 任意线程，移动交付；规则见下 |
| `[[nodiscard]] one_shot_complete_result<T> complete(const T& value) const requires(!std::is_void_v<T> && std::copy_constructible<T>);` | 任意线程，复制交付；规则见下 |
| `[[nodiscard]] one_shot_complete_result<void> complete() const requires std::is_void_v<T>;` | 任意线程，无负载单元完成交付；重复完成返回 `already_completed`，接收端关闭或停机分别返回 `receiver_closed` / `worker_stopping` |

- **构造竞争**：另一交付正在构造值时返回 `in_progress` 并退回值；值构造抛出时恢复为未完成并重抛，可重试。
- **构造期间终止**：构造期间接收端关闭或 Worker 停机时拒绝交付并退回值；直接从交付槽构造退回结果，不经中间负载。
- **过期等待者**：发布值时若当前等待者的截止期已到，先结束该等待并延迟交付 `timed_out`；值仍可由后续等待取得。
- **调用期保活**：调用期间（含值的移动与析构）completion 须存活；负载代码同步改绑句柄不改变本次目标。

**`template <one_shot_payload T> class one_shot_receiver final`**

| 声明 | 契约 |
| --- | --- |
| `one_shot_receiver() = delete;` | 只能由 `make_one_shot` 产生 |
| `one_shot_receiver(const one_shot_receiver&) = delete;`、`one_shot_receiver& operator=(const one_shot_receiver&) = delete;`、`one_shot_receiver& operator=(one_shot_receiver&&) = delete;` | 唯一所有者 |
| `one_shot_receiver(one_shot_receiver&&) noexcept = default;` | 转移接收端；移后源 `valid() == false`，析构与 `close()` 安全无操作，调 `worker()` 抛 `std::logic_error`，**调 `wait()` 返回空冷操作（冷丢弃安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）** |
| `~one_shot_receiver();` | 等同 `close()` |
| `[[nodiscard]] bool valid() const noexcept;` | 持有状态 |
| `[[nodiscard]] wait_operation wait(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND requires one_shot_value<T>;` | 冷等待（借用接收端）；已过的截止期在无就绪值时报告 `timed_out` |
| `wait_operation wait(operation_options = {}) && = delete;` | 要求具名接收端 |
| `[[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;` | 等待必须运行的 Worker；被移空的接收端（`!valid()`）调用时抛 `std::logic_error` |
| `const worker_ref& worker() const&& = delete;` | 拒绝从临时接收端借出 |
| `void close() noexcept;` | 返回前丢弃未消费值，并关闭接收端；待决等待若已取消或到期，保留 `cancelled` 或 `timed_out`，否则返回 `closed`。已提交给等待方的交付不会撤回。丢弃值的析构可重入本接收端或其 completion。 |

**`class one_shot_receiver<T>::wait_operation final`**：冷操作规则见 [2.2](#22-惰性任务与冷操作)；冷丢弃不影响交付。

| 声明 | 契约 |
| --- | --- |
| `wait_operation(wait_operation&&) noexcept = default;` | 仅进入 `await_ready()` 前可移动（移后源析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；已启动后移动触发 `std::terminate()` |
| `wait_operation(const wait_operation&) = delete;`、`wait_operation& operator=(const wait_operation&) = delete;`、`wait_operation& operator=(wait_operation&&) = delete;` | 不可复制或赋值 |
| `void operator&() const = delete;` | 不可取址 |
| `~wait_operation();` | 已挂起但尚未进入 `await_resume()`（含已完成排入恢复队列的窗口）即被销毁时触发 `std::terminate()`；挂起前已同步认领就绪值但未恢复即析构时自动重置清理该就绪值 |
| `[[nodiscard]] bool await_ready();` | 须在绑定 Worker（否则 `std::logic_error`）；值就绪、停机、已关闭或已消费（`closed`）、已取消或已过期时直接完成；已有挂起等待者抛 `std::logic_error("one-shot supports one pending receiver")` |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 挂起为唯一等待者 |
| `[[nodiscard]] wait_result<T> await_resume();` | 在锁外直接从交付槽构造最终结果；即使负载移动时销毁等待物，交付槽也保留至结果构造结束再清空。移动抛出时异常从 `co_await` 传出且值视为已消费 |

<a id="api-worker-signal-h"></a>
### 7.4 `worker_signal.h`

源码：[../ruvia-core/include/ruvia/worker_signal.h](../ruvia-core/include/ruvia/worker_signal.h)。同一 Worker 内的侵入式、无分配闩锁通知；等待者直接挂入调用方协程帧。

**`class worker_signal final`**

| 声明 | 契约 |
| --- | --- |
| `explicit worker_signal(const worker_ref& worker_value RUVIA_LIFETIMEBOUND);` | 借用 Worker；无效时抛 `std::invalid_argument` |
| `worker_signal(worker_ref&&) = delete;`、`worker_signal(const worker_ref&&) = delete;` | 拒绝临时 `worker_ref` |
| `~worker_signal();` | 仍有挂起、已调度或已创建未结束的等待时 `std::terminate()` |
| `worker_signal(const worker_signal&) = delete;`、`worker_signal& operator=(const worker_signal&) = delete;`、`worker_signal(worker_signal&&) = delete;`、`worker_signal& operator=(worker_signal&&) = delete;` | 地址固定 |
| `[[nodiscard]] wait_operation wait() & RUVIA_LIFETIMEBOUND;` | 须在绑定 Worker（否则 `std::logic_error`）；冷等待从创建起占用信号直到完成或析构 |
| `wait_operation wait() && = delete;` | 拒绝临时信号 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;` | 绑定 Worker |
| `const worker_ref& worker() const&& = delete;` | 拒绝从临时信号借出 |
| `void notify() &;` | 须在绑定 Worker（否则 `std::logic_error`）；按 FIFO 顺序经完成通道唤醒全部等待者，无人等待时留下一次待消费唤醒；摘下等待者后入队失败时 `std::terminate()` |
| `void notify() && = delete;` | 拒绝临时信号 |

- **合并**：多次无人等待的 `notify()` 只保留一次唤醒，下一个 `wait()` 消费它并不挂起。

**`class worker_signal::wait_operation final`**：不是 `task<void>`；冷操作规则见 [2.2](#22-惰性任务与冷操作)。

| 声明 | 契约 |
| --- | --- |
| `wait_operation(const wait_operation&) = delete;`、`wait_operation& operator=(const wait_operation&) = delete;`、`wait_operation& operator=(wait_operation&&) = delete;` | 不可复制或赋值 |
| `wait_operation(wait_operation&& other) noexcept;` | 仅进入 `await_ready()` 前可移动（移后源释放对信号的占用，析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；**一旦调用过 `await_ready()`（含消费待决唤醒未挂起同步完成），移动均触发 `std::terminate()`** |
| `void operator&() const = delete;` | 不可取址 |
| `~wait_operation();` | 已挂起或已调度未恢复时 `std::terminate()`；否则释放对信号的占用 |
| `[[nodiscard]] bool await_ready();` | 须在绑定 Worker（否则 `std::logic_error`）；有待消费唤醒时消费并不挂起；被移动或重复时抛 `std::logic_error` |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> value) noexcept;` | 链入 FIFO 等待队列 |
| `void await_resume() noexcept;` | 释放占用 |

- **完成义务**：已启动的等待只能由 `notify()` 完成，没有取消或超时；所有者须保证在销毁信号前通知并等待全部等待者恢复。

<a id="api-pool-lease-h"></a>
### 7.5 `pool_lease.h`

源码：[../ruvia-core/include/ruvia/pool_lease.h](../ruvia-core/include/ruvia/pool_lease.h)。单 Worker 连接 / 槽位池的租约调度器。

**`class pool_lease_scheduler final`**

| 声明 | 契约 |
| --- | --- |
| `pool_lease_scheduler(std::size_t pool_size, worker_ref worker_value);` | 槽位下标为 `0..pool_size-1`；按值接收并保留稳定的 Worker 端点；`pool_size == 0` 或无效 Worker 均抛 `std::invalid_argument` |
| `pool_lease_scheduler(const pool_lease_scheduler&) = delete;`、`pool_lease_scheduler& operator=(const pool_lease_scheduler&) = delete;` | 租约操作借用调度器 |
| `pool_lease_scheduler(pool_lease_scheduler&&) = delete;`、`pool_lease_scheduler& operator=(pool_lease_scheduler&&) = delete;` | 同上 |
| `~pool_lease_scheduler();` | 仍有存活的 `pool_lease_acquire_operation`（冷或已启动）或仍有未归还（泄漏）的已租出槽位时 `std::terminate()` |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;`、`const worker_ref& worker() const&& = delete;` | 借用调度器绑定的 Worker 端点 |
| `[[nodiscard]] pool_lease_acquire_operation acquire(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND;` | 冷获取，复制入参 |
| `pool_lease_acquire_operation acquire(operation_options = {}) && = delete;` | 拒绝临时调度器 |
| `[[nodiscard]] std::optional<std::size_t> try_acquire() noexcept;` | 单 Worker 无锁：在绑定 Worker 线程非阻塞尝试同步租出一个空闲槽位；已关闭或无空闲槽位时返回 `std::nullopt` |
| `void release(std::size_t slot) noexcept;` | 单 Worker 无锁：在绑定 Worker 线程归还调用方拥有的槽位；归还未租出或越界槽位触发 `std::terminate()` |
| `[[nodiscard]] bool close() noexcept;` | 单 Worker 无锁：在绑定 Worker 线程拒绝新获取并以 `closed` 完成全部排队者；已在关闭时返回 `false` |
| `[[nodiscard]] bool closed() const noexcept;` | 单 Worker 无锁：查询是否已关闭 |

- **交接**：`release()` 先以 `timed_out` 完成已到期的队首等待者，再把槽位提交给首个仍有效的等待者；无人等待时归还空闲槽位。协程在后续轮次恢复，之后的取消或 `close()` 不撤销已提交的获取。
- **关闭**：`close()` 先为全部排队者确定 `closed`，再同步通知离队、于后续轮次恢复等待者。离队回调中请求取消不会改写同批其他等待者的结果。Worker 停机以 `worker_stopping` 完成队列时同理。
- **销毁前**：不得把 `release()` 或 `close()` 的返回视为排队协程已完成；销毁调度器前须等待全部存活获取（含冷态与已启动）结束。

**`class pool_lease_acquire_operation final`**：冷构造起即占用调度器（见 [2.2](#22-惰性任务与冷操作)）。

| 声明 | 契约 |
| --- | --- |
| `pool_lease_acquire_operation(pool_lease_acquire_operation&& other) noexcept;` | 仅进入 `await_ready()` 前可移动（移后源释放对调度器的占用并将 `on_leave` 回调转移给目标，析构安全，对其 `co_await` 在 `await_ready()` 抛 `std::logic_error`）；已启动后移动触发 `std::terminate()` |
| `pool_lease_acquire_operation(const pool_lease_acquire_operation&) = delete;`、`pool_lease_acquire_operation& operator=(const pool_lease_acquire_operation&) = delete;`、`pool_lease_acquire_operation& operator=(pool_lease_acquire_operation&&) = delete;` | 不可复制或赋值 |
| `void operator&() const = delete;` | 不可取址 |
| `~pool_lease_acquire_operation();` | 挂起后未消费即析构触发 `std::terminate()`；否则释放对调度器的占用，排队中时撤销等待，挂起前已就绪未消费的槽位自动归还 |
| `[[nodiscard]] bool await_ready();` | 须在调度器 Worker（否则 `std::logic_error`）；依次检查 `closed`、`cancelled`、空闲槽位（同步租出）、`worker_stopping`、`timed_out` |
| `[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);` | 以原截止期再次按 `await_ready()` 的顺序检查；期间归还槽位或关闭池可直接完成，不排队、不触发离队通知。仍须等待时排队并布置截止期与取消 |
| `[[nodiscard]] wait_result<std::size_t> await_resume() noexcept;` | 槽位下标，或 `closed` / `worker_stopping` / `timed_out` / `cancelled` |
| `void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept;`<br>`template <auto fn, typename target_type> requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>) void set_on_leave(target_type& target RUVIA_LIFETIME_CAPTURE_BY_THIS) noexcept;`<br>`template <auto fn, typename target_type> requires(!std::is_lvalue_reference_v<target_type>) void set_on_leave(target_type&&) = delete;` | 回调三要素：由操作无分配持有函数指针与 `target` 地址，排队的等待者正常离队（成功交接、取消、超时、关闭或停机；外线程取消/停机先投递回绑定 Worker）时**始终在绑定 Worker 线程**上于投递协程恢复前同步调用至多一次（`noexcept`）；未排队直接完成、冷丢弃或建立等待时抛异常不通知 |

`set_on_leave<fn>(target)` 保留目标左值的 `const` 限定；对 `const` 目标，`fn` 须能通过 `const` 左值无异常调用。

- **停机**：Worker 停机通知到达或定时器队列停止后，排队中与新到的饱和获取以 `worker_stopping` 完成；空闲槽位仍同步租出；不为此抛异常。
- **超时**：超时的等待者不影响其他排队者；已过的截止期使饱和获取立即超时。
- **取消**：在绑定 Worker 上请求停止时直接摘下对应等待者，`request_stop()` 返回前提交 `cancelled`；跨线程请求仅投递队列和等待者 id，在 Worker 后续轮次匹配仍在等待的操作。已挂起的协程总在后续轮次恢复。

<a id="api-slot-pool-h"></a>
### 7.6 `slot_pool.h`

源码：[../ruvia-core/include/ruvia/slot_pool.h](../ruvia-core/include/ruvia/slot_pool.h)。Worker 亲和且地址固定的连接槽位池编排模板：组合 [`pool_lease_scheduler`](#api-pool-lease-h)、按操作 id 寻址的跨线程取消投递与每槽独立截止期定时器，供 HTTP 客户端、数据库连接池与 Redis 连接池统一复用。

| 声明 | 契约 |
| --- | --- |
| `enum class pool_slot_abort_reason : std::uint8_t { none, cancelled, closing };` | 槽位中止状态 |
| `template <typename policy_type> concept slot_pool_policy` | 提供成员类型 `owner_type`、`deadline_kind_type` 以及静态钩子 `throw_acquire_failure(const_owner, status)`、`throw_aborted(const_owner, reason)`、`expire_slot(owner, slot, kind) noexcept`、`cancel_slot(owner, slot) noexcept`；两个 `throw_*` 钩子须抛出领域异常，若正常返回则由池抛 `std::logic_error` |

**`template <slot_pool_policy policy_type> class slot_pool final`**（除构造与 `worker()` 查询外，全部槽位租约、取消与截止期成员均为绑定 Worker 单线程亲和接口）

| 声明 | 契约 |
| --- | --- |
| `using owner_type = typename policy_type::owner_type;`<br>`using deadline_kind_type = typename policy_type::deadline_kind_type;`<br>`using cancellation_target_type = worker_cancellation_target<slot_pool>;` | 宿主类型、截止期类别与取消目标类型 |
| `static constexpr unsigned slot_index_bits = 16;`<br>`static constexpr std::size_t max_slot_count = std::size_t{1} << slot_index_bits;`<br>`static constexpr std::uint64_t slot_index_mask = (std::uint64_t{1} << slot_index_bits) - 1;`<br>`static constexpr std::uint64_t max_cancellation_generation = (std::uint64_t{1} << (64 - slot_index_bits)) - 1;` | 16 位槽位索引（上限 `65536`）与 48 位单调取消代际编码常量 |
| `slot_pool(owner_type& owner_value RUVIA_LIFETIMEBOUND, std::size_t slot_count, worker_ref worker_value);` | 借用 `owner_value`、按值保留 `worker_value` 并一次性分配固定 `slot_count` 槽位；`slot_count == 0`、`slot_count > max_slot_count` 或无效 `worker_value` 抛 `std::invalid_argument` |
| `~slot_pool();` | 自动分离 `cancellation_target_`；**仍有未归还的已租出槽位，或仍有存活的 `acquire_awaiter`（冷态或已挂起）时触发 `std::terminate()`** |
| `slot_pool(const slot_pool&) = delete;`、`slot_pool& operator=(const slot_pool&) = delete;`<br>`slot_pool(slot_pool&&) = delete;`、`slot_pool& operator=(slot_pool&&) = delete;` | 地址固定 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;`<br>`const worker_ref& worker() const&& = delete;` | 借用绑定 Worker 端点（拒绝右值） |
| `[[nodiscard]] acquire_awaiter acquire(const operation_deadline& timeout, std::optional<operation_timeout> acquire_timeout, stop_token stop_token_value) & RUVIA_LIFETIMEBOUND;`<br>`acquire_awaiter acquire(const operation_deadline&, std::optional<operation_timeout>, stop_token) && = delete;` | 按 `timeout.constrained_by(acquire_timeout)` 收紧获取上限并返回冷等待物（无默认参数，拒绝右值池） |
| `[[nodiscard]] std::optional<std::size_t> try_acquire() noexcept;` | 单 Worker 无锁：同步尝试租出空闲槽位；已关闭或无空闲槽位返回 `std::nullopt` |
| `void release(std::size_t slot) noexcept;` | 单 Worker 无锁：归还已租出槽位；未租出或越界触发 `std::terminate()` |
| `[[nodiscard]] bool close() noexcept;` | 单 Worker 无锁：拒绝新租约并将所有 `none` 槽位标为永久 `closing`（首次关闭返回 `true`，宿主据此中止全部底层连接；已关闭返回 `false`） |
| `[[nodiscard]] bool closing() const noexcept;` | 单 Worker 无锁：池是否已关闭 |
| `void reset_abort(std::size_t slot) noexcept;` | 单 Worker 无锁：清除已租出槽位前次操作留下的 `cancelled`；若池已 `closing()` 则保持永久 `closing` |
| `void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;` | 满足 `worker_cancellation_owner`：在绑定 Worker 线程按 O(1) 槽位下标与代际匹配活动操作，非 `closing` 槽位标为 `cancelled` 并调用 `policy_type::cancel_slot(owner, index)` |
| `[[nodiscard]] bool aborted(std::size_t slot) const noexcept;` | 槽位中止状态是否为 `cancelled` 或 `closing` |
| `void throw_if_aborted(std::size_t slot) const;` | 槽位已中止时调用 `policy_type::throw_aborted(owner, reason)`（钩子未抛异常时抛 `std::logic_error`） |
| `[[nodiscard]] bool arm_deadline(std::size_t slot, std::optional<std::chrono::steady_clock::time_point> deadline, deadline_kind_type kind);` | 须在绑定 Worker 调用（否则抛 `std::logic_error`）：先取消旧截止期；`deadline == std::nullopt` 返回 `true`；`*deadline <= now` 不布置并返回 `false`；**若 Worker 定时器队列已停止，则重置截止期、将 `none` 槽位标为 `closing` 并直接经 `throw_if_aborted(slot)` 抛出中止异常**；到期在绑定 Worker 调 `policy_type::expire_slot(owner, slot, kind)`，定时器因停机取消则在绑定 Worker 将 `none` 槽位标为 `closing` 并调 `policy_type::cancel_slot(owner, slot)` |
| `[[nodiscard]] bool clear_deadline(std::size_t slot) noexcept;` | 取消槽位定时器并清除截止期状态，返回此前是否已过期 |
| `[[nodiscard]] bool poll_deadline(std::size_t slot) noexcept;` | 不等定时器轮次同步检查已布置截止期是否已过，已过时转为过期态并返回 `true` |
| `[[nodiscard]] const deadline_kind_type* deadline_kind(std::size_t slot) const& noexcept RUVIA_LIFETIMEBOUND;`<br>`const deadline_kind_type* deadline_kind(std::size_t) const&& = delete;` | 借用槽位已布置或已过期截止期的类别指针（未激活返回 `nullptr`，拒绝右值池） |

**公开嵌套类：`slot_pool::acquire_awaiter`、`slot_pool::lease_guard`、`slot_pool::cancellation_guard`**

| 声明 | 契约 |
| --- | --- |
| `acquire_awaiter(acquire_awaiter&&) noexcept = default;`<br>`acquire_awaiter(const acquire_awaiter&) = delete;`、`acquire_awaiter& operator=(const acquire_awaiter&) = delete;`、`acquire_awaiter& operator=(acquire_awaiter&&) = delete;`、`void operator&() const = delete;` | 冷构造起占用内部 `pool_lease_scheduler`；仅进入 `await_ready()` 前可移动（移后源 `co_await` 抛 `std::logic_error`，已启动移动或挂起未进 `await_resume()` 析构均 `std::terminate()`） |
| `[[nodiscard]] bool await_ready();`<br>`[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);`<br>`[[nodiscard]] std::size_t await_resume();` | 须在绑定 Worker `co_await`（否则 `std::logic_error`）；成功递增已租出计数并返回槽位下标，失败调用 `policy_type::throw_acquire_failure(owner, status)`（钩子未抛异常时抛 `std::logic_error`） |
| `void set_on_leave(void (*callback)(void*) noexcept, void* context) noexcept;`<br>`template <auto fn, typename target_type> requires(std::is_object_v<target_type> && std::is_nothrow_invocable_v<decltype(fn), target_type&>) void set_on_leave(target_type& target RUVIA_LIFETIME_CAPTURE_BY_THIS) noexcept;`<br>`template <auto fn, typename target_type> requires(!std::is_lvalue_reference_v<target_type>) void set_on_leave(target_type&&) = delete;` | 转发至内部 `pool_lease_acquire_operation::set_on_leave`（回调契约见 [7.5](#api-pool-lease-h)） |
| `lease_guard(slot_pool& pool RUVIA_LIFETIMEBOUND, std::size_t slot) noexcept;`、`~lease_guard();`<br>`lease_guard(const lease_guard&) = delete;`、`lease_guard& operator=(const lease_guard&) = delete;`、`lease_guard(lease_guard&&) = delete;`、`lease_guard& operator=(lease_guard&&) = delete;` | 不可复制、不可移动的槽位归还守卫，析构调用 `pool.release(slot)` |
| `cancellation_guard(slot_pool& pool RUVIA_LIFETIMEBOUND, std::size_t slot, const stop_token& stop_token_value);`、`~cancellation_guard();`<br>`cancellation_guard(const cancellation_guard&) = delete;`、`cancellation_guard& operator=(const cancellation_guard&) = delete;`、`cancellation_guard(cancellation_guard&&) = delete;`、`cancellation_guard& operator=(cancellation_guard&&) = delete;` | **须在绑定 Worker 线程构造（否则抛 `std::logic_error`）**；构造时分配带代际的取消 id、执行 `pool.reset_abort(slot)` 并 `arm` 令牌（令牌已停止时在构造返回前于绑定 Worker 内联触发 `policy_type::cancel_slot`）；析构调用 `finish()` |
| `void cancellation_guard::finish() noexcept;`<br>`[[nodiscard]] std::uint64_t cancellation_guard::id() const noexcept;` | `finish()` 汇合外线程停止回调并清零槽位 `cancellation_id_`（幂等）；`id()` 返回本次操作的 64 位取消身份 |

<a id="api-worker-wait-h"></a>
### 7.7 `worker_wait.h`

源码：[../ruvia-core/include/ruvia/worker_wait.h](../ruvia-core/include/ruvia/worker_wait.h)。单挂起等待者的 Worker 绑定等待构件与侵入式 FIFO 队列；`one_shot` 等待由 `worker_wait_slot` / `worker_single_wait_awaiter` 组合，`channel` 复用 `make_worker_wait_state` 与 `intrusive_waiter_fifo`，外部原语可按同一契约组合超时、取消与 `worker_stopping`。

**组合协议**：领域状态持有一个 `worker_wait_slot`，每个冷等待操作按值持有一个 `worker_single_wait_awaiter`：

| 等待步骤 | 调用 |
| --- | --- |
| `await_ready` | `start()`；再在 `lock_state()` 下以 `complete_ready()` 交付已有结果，或以 `complete_or_publish()` 成为挂起等待者 |
| `await_suspend` | `suspend()` |
| `await_resume` | `take_value()` |
| 领域事件 | 持同一锁调用 `auto wake = wait_slot().complete(...)`，释放锁后调用 `wake.wake()` |

| 声明 | 契约 |
| --- | --- |
| `template <typename state_type> concept worker_shutdown_registered` | 满足 [`worker_shutdown_observer`](#api-worker-ref-h)，且有类型为 [`worker_shutdown_registration`](#api-worker-ref-h)、名为 `shutdown_registration_` 的数据成员 |
| `template <typename T> concept worker_wait_token` | `void`，或平凡移动构造、平凡析构的非 cv 对象；若支持从 `const T&` 复制构造，复制也须为平凡操作 |
| `template <typename state_type, typename T> concept worker_wait_state` | `T` 满足 `worker_wait_token`；满足 `worker_shutdown_registered`；`const_state.worker()` 返回 `const worker_ref&`；`state.lock_state()` 可调用；`state.wait_slot()` 返回 `worker_wait_slot<T, state_type>&` |
| `template <typename state_type, typename... arg_types> requires worker_shutdown_registered<state_type> && requires(const state_type& state) { { state.worker() } -> std::same_as<const worker_ref&>; } [[nodiscard]] std::shared_ptr<state_type> make_worker_wait_state(arg_types&&... args);` | 以 `args` 构造状态（其构造须绑定 `worker()` 返回的 Worker），并把 `shutdown_registration_` 链入 Worker 停机登记；Worker 已停止接收抛 `std::runtime_error` |
| `template <typename waiter_type> class intrusive_waiter_fifo final` | 不分配的等待者 FIFO（`intrusive_waiter_fifo() noexcept = default;`，显式 `= delete` 复制与移动），经等待者自身的 `previous_` / `next_` / `queued_` 成员串链；成员为 `[[nodiscard]] waiter_type* front() const noexcept;`、`void push_back(waiter_type& waiter) noexcept;`、`[[nodiscard]] bool remove(waiter_type& waiter) noexcept;`（未在队列中返回 `false`）。全部调用由属主的锁保护，等待者析构前须先移除；私有链接成员的等待者类型须声明其为友元 |

- **停机路由**：状态的 `worker_stopping()` 应持锁以 `auto wake = wait_slot().complete(wait_status::worker_stopping)` 结束挂起等待并在锁外调用 `wake.wake()`；`shutdown_registration_` 应为状态首个数据成员，使其在其他成员析构后才摘链。

**`template <worker_wait_token T, typename state_type> class worker_wait_slot final`**：槽位成员在状态锁内调用，返回的 `deferred_wake::wake()` 须在释放状态锁后调用。在领域状态中持有实际负载，槽位仅交接指针、索引或状态；上层 `channel` / `one_shot` 的负载类型不受此限制。

| 声明 | 契约 |
| --- | --- |
| `using awaiter_type = worker_single_wait_awaiter<T, state_type>;` | 对应等待物 |
| `worker_wait_slot() noexcept = default;` | 空槽 |
| `worker_wait_slot(const worker_wait_slot&) = delete;`、`worker_wait_slot& operator=(const worker_wait_slot&) = delete;`<br>`worker_wait_slot(worker_wait_slot&&) = delete;`、`worker_wait_slot& operator=(worker_wait_slot&&) = delete;` | 地址固定 |
| `[[nodiscard]] bool occupied() const noexcept;` | 有挂起等待者 |
| `[[nodiscard]] deferred_wake complete(wait_result<T>&& result_value);` | 把结果转给等待者并摘链，返回待锁外调用的 `deferred_wake`；无等待者抛 `std::logic_error` |
| `[[nodiscard]] deferred_wake complete(wait_status status);` | 按 `wait_result::from_status` 校验，非法状态抛 `std::invalid_argument`，不摘除等待者。合法终止状态完成等待者并返回 `deferred_wake`；无等待者时返回空凭证 |
| `[[nodiscard]] deferred_wake complete_ended_wait() noexcept;` | 以 `wait_bounds::ended()` 报告的取消或超时状态完成已结束等待并返回 `deferred_wake`；未占用或不处于已结束状态时返回空凭证 |

**`class [[nodiscard]] worker_wait_slot<T, state_type>::deferred_wake final`**：移动唯一的线性唤醒凭证。

| 声明 | 契约 |
| --- | --- |
| `deferred_wake() noexcept = default;` | 空凭证 |
| `deferred_wake(const deferred_wake&) = delete;`、`deferred_wake& operator=(const deferred_wake&) = delete;` | 不可复制 |
| `deferred_wake(deferred_wake&& other) noexcept;`<br>`deferred_wake& operator=(deferred_wake&& other) noexcept;` | 将源置空（自移动安全）；**注意析构函数与移动赋值覆盖不会自动调用 `wake()`（直接丢弃未消费凭证会使挂起协程滞留并在等待物销毁时 `std::terminate()`），非空凭证必须在释放领域锁后显式调用 `wake()`** |
| `[[nodiscard]] explicit operator bool() const noexcept;` | 是否持有待唤醒的挂起等待者 |
| `void wake() noexcept;` | 单次消费待唤醒等待者（调用后变为空凭证，重复调用安全无操作），须在释放领域状态锁后调用；经目标 Worker 的 `enqueue_completion_or_terminate` 投递恢复（目标 Worker 执行上下文已脱离时触发 `std::terminate()`） |

**`template <worker_wait_token T, typename state_type> class worker_single_wait_awaiter final`**：`state_type` 满足 `worker_wait_state<state_type, T>`（构造时 `static_assert`）。

| 声明 | 契约 |
| --- | --- |
| `worker_single_wait_awaiter(std::shared_ptr<state_type> state_value, operation_options options) noexcept;` | 冷等待 |
| `worker_single_wait_awaiter(const worker_single_wait_awaiter&) = delete;`、`worker_single_wait_awaiter& operator=(const worker_single_wait_awaiter&) = delete;`、`worker_single_wait_awaiter& operator=(worker_single_wait_awaiter&&) = delete;` | 不可复制或赋值 |
| `worker_single_wait_awaiter(worker_single_wait_awaiter&& other) noexcept;` | 仅 `start()` 前可移动（**`start()` 之后移动经 `wait_bounds` 触发 `std::terminate()`**）；移后源无状态（析构与 `detach_ready_before_suspend()` 安全，调 `start()` 抛 `std::logic_error`，**禁止在移后源或空 `state_value` 上调用 `state()` / `complete_or_publish()` / `suspend()`**） |
| `void operator&() const = delete;` | 不可取址 |
| `~worker_single_wait_awaiter();` | 已进入真挂起但尚未调用 `take_value()` 消费结果（含已入恢复队列尚未恢复的窗口）时销毁触发 `std::terminate()`；挂起前则注销停止回调并持锁从 `wait_slot()` 安全摘除 |
| `void start(const char* affinity_message) &;`、`void start(const char*) && = delete;` | 每个领域 `await_ready` 的第一步；被移动后抛 `std::logic_error`；其余同 `wait_bounds::start`（`affinity_message` 为空指针时回落默认消息） |
| `[[nodiscard]] state_type& state() const& noexcept RUVIA_LIFETIMEBOUND;`、`state_type& state() const&& = delete;` | 从非空左值等待物借用领域状态（前置条件：持有非空状态，未移出） |
| `void complete_ready(wait_result<T>&& result_value) & noexcept;`、`void complete_ready(wait_result<T>&&) && = delete;`<br>`void complete_ready(wait_status status) &;`、`void complete_ready(wait_status) && = delete;` | 在挂起前以领域已有结果完成；状态重载按 `wait_result::from_status` 校验，非法状态抛 `std::invalid_argument` |
| `[[nodiscard]] bool complete_or_publish(const char* occupied_message) &;`、`bool complete_or_publish(const char*) && = delete;` | 持锁调用：已取消或已过期时完成并返回 `true`；槽位已占用抛 `std::logic_error`（`occupied_message` 为空指针时回落默认消息）；否则发布为挂起等待者并返回 `false` |
| `[[nodiscard]] bool suspend(std::coroutine_handle<> continuation) &;`、`bool suspend(std::coroutine_handle<>) && = delete;` | 锁外布置截止期定时器，再持锁发布续体；布置失败只在等待尚未完成时抛出；定时器队列已停止时以 `worker_stopping` 完成；确实挂起后才注册停止回调 |
| `[[nodiscard]] wait_result<T> take_value() & noexcept;`、`wait_result<T> take_value() && = delete;` | 从左值等待物取得结果 |
| `[[nodiscard]] std::optional<wait_result<T>> detach_ready_before_suspend() & noexcept;`、`std::optional<wait_result<T>> detach_ready_before_suspend() && = delete;` | 从左值等待物取走挂起前已就绪但尚未恢复消费的结果（析构回滚用）；若处于挂起后未消费状态则触发 `std::terminate()` |

- **唤醒**：等待者完成结果后经状态 Worker 的侵入式完成通道（`enqueue_completion_or_terminate`）在后续轮次恢复（见 [2.3](#23-同线程延迟唤醒)）。
- **取消顺序**：自 `await_ready` 以来已请求的停止在注册时内联运行，持锁提交 `cancelled` 并在锁外唤醒；因此同一调用栈随后发送的值会入队，而不会交给已取消的接收者。
- **锁约束**：停止回调自行获取状态锁，调用方须在锁外请求停止。

<a id="api-suspend-race-h"></a>
### 7.8 `suspend_race.h`

源码：[../ruvia-core/include/ruvia/suspend_race.h](../ruvia-core/include/ruvia/suspend_race.h)。“先完成后挂起 / 先挂起后完成”双向竞争的确定性状态机，供 `channel`、`pool_lease`、`worker_wait` 等等待物复用，防止同步完成回调在 `await_suspend` 返回前直接恢复并销毁当前帧。其状态本身不跨线程同步；使用方以同一 Worker 或同一锁串行化访问。

**`template <suspend_race_value T> class suspend_race_state final`**（`suspend_race_value<T>` 要求 `void` 或可移动构造的非 cv 对象类型；不可复制、不可移动，须由调用方单线程或持锁串行访问）

| 声明 | 契约 |
| --- | --- |
| `suspend_race_state() noexcept = default;` | 初始待决态 |
| `suspend_race_state(const suspend_race_state&) = delete;`、`suspend_race_state& operator=(const suspend_race_state&) = delete;`<br>`suspend_race_state(suspend_race_state&&) = delete;`、`suspend_race_state& operator=(suspend_race_state&&) = delete;` | 不可复制、不可移动 |
| `[[nodiscard]] bool suspend(std::coroutine_handle<> continuation) noexcept;` | 在发起异步操作后的 `await_suspend` 末尾调用：仍未完成时记录 `continuation` 并返回 `true`（挂起）；已同步完成时返回 `false`（不挂起，直接进 `await_resume`）；重复挂起或已消费后调用触发 `std::terminate()` |
| `template <typename u_type = T> requires(!std::is_void_v<u_type> && std::same_as<u_type, T>) [[nodiscard]] bool complete(u_type&& value) noexcept(std::is_nothrow_move_constructible_v<u_type>);`<br>`[[nodiscard]] bool complete() noexcept requires std::is_void_v<T>;` | 提交完成结果（非 `void` 移动异常时回滚原状态）：先于 `suspend` 到达时缓存结果并返回 `false`；后于 `suspend` 到达时保存结果并返回 `true`，由调用方唤醒续体；已完成或已消费状态下再次完成触发 `std::terminate()` |
| `[[nodiscard]] std::coroutine_handle<> continuation() const noexcept;` | 先挂起后完成路径下读取已登记的续体句柄；未处于挂起后完成状态时调用触发 `std::terminate()` |
| `[[nodiscard]] T take_value() & noexcept(std::is_nothrow_move_constructible_v<T>) requires(!std::is_void_v<T>);`<br>`void take_value() & noexcept requires std::is_void_v<T>;`<br>`T take_value() && = delete;` | 从左值提取完成结果并标记已消费（`T = void` 重载不带 `[[nodiscard]]`，禁止右值调用）；未就绪或重复提取触发 `std::terminate()` |
| `[[nodiscard]] bool unconsumed_after_suspend() const noexcept;` | 是否已进入挂起态（含挂起后已完成但尚未被 `take_value()` 消费），供等待物析构检测非法销毁挂起帧 |
| `[[nodiscard]] std::conditional_t<std::is_void_v<T>, bool, std::optional<T>> take_ready_before_suspend() & noexcept(std::is_void_v<T> \|\| std::is_nothrow_move_constructible_v<T>);`<br>`std::conditional_t<std::is_void_v<T>, bool, std::optional<T>> take_ready_before_suspend() && = delete;` | 仅消费挂起前已就绪的结果；`void` 用布尔值表示是否消费，其他类型返回可选结果（拒绝右值） |

---

## 8. 阻塞卸载

<a id="api-blocking-pool-options-h"></a>
### 8.1 `blocking_pool_options.h`

源码：[../ruvia-core/include/ruvia/blocking_pool_options.h](../ruvia-core/include/ruvia/blocking_pool_options.h)。独立的阻塞池配置叶子头，供 `event_loop.h`、`asio_bridge.h` 与 `blocking_pool.h` 共享，避免事件循环头拉入阻塞池协程与等待原语。

**`struct blocking_pool_options final`**

| 字段 | 默认值 | 契约 |
| --- | --- | --- |
| `std::size_t thread_count_` | `0` | `0` 选择 `std::clamp((std::thread::hardware_concurrency() + 1) / 2, 2, 8)`（奇数核向上取整减半并钳制到 `2..8`） |
| `std::size_t queue_capacity_` | `0` | 等待空闲线程的队列容量；`0` 选择 `thread_count * 64`；默认容量乘法溢出或 `thread_count + queue_capacity > SIZE_MAX` 时同步抛 `std::invalid_argument` |

<a id="api-blocking-pool-h"></a>
### 8.2 `blocking_pool.h`

源码：[../ruvia-core/include/ruvia/blocking_pool.h](../ruvia-core/include/ruvia/blocking_pool.h)（自动包含 `"ruvia/blocking_pool_options.h"`）。固定线程、有界队列的阻塞卸载池与 Worker 协程入口；跨线程边界见 [2.1](#21-worker-亲和与跨线程边界)。

- **用途**：哈希密码、同步第三方 SDK、模板渲染、慢文件访问等会冻结 Worker 上所有连接的调用。
- **闭包所有权**：闭包在外部线程运行，必须按值或移动拥有一切输入；Worker 停止时不等待运行中的闭包，借用请求或 Worker 状态的引用会悬垂。
- **禁止自等**：池任务不得等待同一池的其他任务，否则固定线程可能全部阻塞而死锁；只提交不等待是允许的。

**`struct blocking_pool_stats final`**

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `std::size_t queued_` | `0` | 等待空闲线程的任务数 |
| `std::size_t running_` | `0` | 已出队、尚未处理完的任务数 |
| `std::uint64_t completed_` | `0` | 已出队且处理完的任务数（包括跳过的任务和抛出异常的调用） |
| `std::uint64_t rejected_` | `0` | 因无空闲线程与队列槽位被拒的任务数；持续增长说明容量不足 |
| `std::uint64_t discarded_` | `0` | 因池停止而未运行的任务数（`request_stop()` 丢弃或其后投递），与过载分开计数 |

**`class blocking_pool final`**

| 声明 | 契约 |
| --- | --- |
| `explicit blocking_pool(blocking_pool_options options = {});` | 构造即启动线程 |
| `~blocking_pool();` | 停止接收、丢弃排队任务并全量 `join()` 等待所有池线程、在途投递与排队任务析构完成（不分离运行中的线程）；从池线程、持有该池投递槽位的调用栈或当前绑定到本池的 Worker 线程析构时触发 `std::terminate()` |
| `blocking_pool(const blocking_pool&) = delete;`、`blocking_pool& operator=(const blocking_pool&) = delete;` | 投递方持有引用 |
| `blocking_pool(blocking_pool&&) = delete;`、`blocking_pool& operator=(blocking_pool&&) = delete;` | 同上 |
| `[[nodiscard]] std::size_t thread_count() const noexcept;` | 解析后的线程数 |
| `[[nodiscard]] std::size_t queue_capacity() const noexcept;` | 解析后的队列容量 |
| `[[nodiscard]] blocking_pool_stats stats() const noexcept;` | 统计快照 |
| `[[nodiscard]] post_result<> post(move_only_function<void()> work);` | 任意线程；空可调用对象同步抛 `std::invalid_argument`。回调三要素：准入后由池队列节点独占持有，在任意空闲阻塞池工作线程上调用一次，返回后在队列锁外立即置空销毁；**若 `work()` 抛出异常，池线程捕获并以 `"blocking pool task"` 调用 `report_unhandled_failure`（任务仍计入 `completed_`，阻塞池不停止也不影响后续任务）** |
| `void request_stop() noexcept;` | 幂等、任意线程：停止接收，在锁外销毁未启动任务，唤醒线程；不中断运行中的调用 |
| `void join();` | 停止并等待所有池线程离开循环、在途投递与队列任务析构完成；命中 3 种自锁上下文（① 当前线程为本池工作线程；② 当前调用栈持有本池未完成的投递预留；③ 当前线程为正在运行的 Worker 线程且 `worker_ref::current().blocking_pool() == this`）时在修改池状态前同步抛 `std::logic_error`（`~blocking_pool()` 命中同一自锁上下文直接 `std::terminate()`；在任何 Worker 线程同步调用外部池 `join()` 亦会阻塞事件循环，禁止在 Worker 线程调用）；其余正常上下文与 `~blocking_pool()` 共用无抛汇合路径（底层系统 `thread::join` 异常上报 `"blocking pool join"` 后 `std::terminate()`）；非池排空线程重入时不等待自身析构 |

- **投递准入**：先取槽位再把可调用对象移入队列；`queue_full` 或 `stopping`（含移动期间停止）时经 `rejected()` / `take_rejected()` 原样退回，由调用方决定在何处销毁；准入计数包含移动尚未完成的投递。
- **重入**：可调用对象的移动与析构可调用 `stats()`、`post()` 或 `request_stop()`。

**`enum class blocking_status : std::uint8_t`** 与 **`[[nodiscard]] std::string_view describe_blocking_status(blocking_status status) noexcept;`**

| 成员 | 含义 | `describe_blocking_status` |
| --- | --- | --- |
| `completed` | 执行和结果交付成功 | `"completed"` |
| `failed` | 执行或结果交付抛出异常 | `"blocking operation failed"` |
| `queue_full` | 池队列已满，未运行 | `"blocking pool queue is full"` |
| `pool_stopped` | 线程取到任务前池已停止，未运行 | `"blocking pool is stopped"` |
| `worker_stopping` | 任务在途时 Worker 停止，无人接收结果；可调用对象可能已运行，结果在池线程丢弃 | `"worker is stopping"` |
| `cancelled` | 调用方令牌先触发；可调用对象可能仍在运行，结果被丢弃 | `"blocking operation was cancelled"` |
| `timed_out` | 截止期已到；已开始的可调用对象可能仍在运行，迟到结果被丢弃 | `"blocking operation timed out"` |
| `unavailable` | Worker 的事件循环没有阻塞池，未运行 | `"worker has no blocking pool"` |

**`class blocking_operation_rejected final : public std::runtime_error`**：阻塞操作没有产生自身结果（被池拒绝或 Worker 离开）时由 `blocking_result::value()` / `take_value()` 抛出；可调用对象自身的异常原样重抛，不包装。

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] blocking_status status() const noexcept;` | 拒绝状态；`what()` 为 `describe_blocking_status(status())` |

**`template <blocking_result_value T> class blocking_result final`**（`blocking_result_value<T>` 要求 `void` 或可移动构造的非 cv 对象类型）：阻塞操作的值、异常或执行前拒绝；类别在构造后固定。

| 声明 | 契约 |
| --- | --- |
| `blocking_result(const blocking_result&) = delete;`、`blocking_result& operator=(const blocking_result&) = delete;`、`blocking_result& operator=(blocking_result&&) = delete;` | 不可复制或重新赋值；替换时用新局部变量或 `std::optional::emplace()` |
| `blocking_result(blocking_result&& other) noexcept(std::is_void_v<T> \|\| std::is_nothrow_move_constructible_v<T>);` | 失败结果移动后源与目标保留同一异常；成功结果移动后源负载遵循自身移动语义，类别不变 |
| `[[nodiscard]] blocking_status status() const noexcept;` | 状态 |
| `[[nodiscard]] bool completed() const noexcept;` | 执行与结果交付都无错误完成 |
| `[[nodiscard]] bool ok() const noexcept;` | 统一成功谓词，等价于 `completed()` |
| `[[nodiscard]] bool failed() const noexcept;` | 执行或交付失败 |
| `[[nodiscard]] std::exception_ptr error() const noexcept;` | 按值返回保存的异常（非失败结果返回空指针） |
| `template <typename self_type = T> requires(std::same_as<self_type, T> && !std::is_void_v<self_type>) [[nodiscard]] const self_type& value() const& RUVIA_LIFETIMEBOUND;`<br>`void value() const& requires std::is_void_v<T>;` | 非 `void` 借出 `const T&`，`void` 校验成功完成；失败时重抛保存的异常，拒绝时抛 `blocking_operation_rejected` |
| `template <typename self_type = T> requires(std::same_as<self_type, T> && !std::is_void_v<self_type>) const self_type& value() const&& = delete;`<br>`void value() const&& requires std::is_void_v<T> = delete;` | 右值统一使用 `take_value()` |
| `[[nodiscard]] T take_value() && requires(!std::is_void_v<T>);`<br>`void take_value() && requires std::is_void_v<T>;` | 右值提取结果（`void` 重载无 `[[nodiscard]]`）；异常规则同 `value()` |
| `template <typename u_type> requires(!std::is_void_v<T> && std::constructible_from<T, u_type&&>) [[nodiscard]] static blocking_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<T, u_type&&>);` | 构造成功结果 |
| `[[nodiscard]] static blocking_result from_value() noexcept requires std::is_void_v<T>;` | 仅 `void` |
| `[[nodiscard]] static blocking_result from_error(std::exception_ptr error);` | 空异常抛 `std::invalid_argument` |
| `[[nodiscard]] static blocking_result from_status(blocking_status status);` | 仅接受拒绝状态；`completed`、`failed` 或未定义的枚举值抛 `std::invalid_argument` |

- **一致性**：`completed()`、`failed()` 与 `value()` 不会因结果替换或异常被移走而出现“成功但无值”；不要求负载移动为 `noexcept`。
- **组合**：`from_*` 构造与 `run_blocking` 相同的结果，供组合式卸载复用。

**`template <typename fn_type> concept blocking_callable`**（要求非引用、非 `std::reference_wrapper`、`std::move_constructible<fn_type>`、`std::invocable<fn_type&>` 且返回类型满足 `blocking_result_value`；顶层 `std::nullptr_t` 因不可调用自动在编译期被排除）

**`template <blocking_callable fn_type> [[nodiscard]] auto run_blocking(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>>;`**

**`template <blocking_callable fn_type> [[nodiscard]] auto run_blocking(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>>;`**

**`template <blocking_callable fn_type> [[nodiscard]] auto run_blocking_joined(worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>>;`**

**`template <blocking_callable fn_type> [[nodiscard]] auto run_blocking_joined(blocking_pool& pool, worker_ref worker_value, fn_type fn, operation_options options = {}) -> task<blocking_result<std::invoke_result_t<fn_type&>>>;`**

- **校验时机切分（调用期同步判空 vs `co_await` 启动期亲和校验）**：全部四个重载在**调用创建冷 `task` 前**同步判空可空可调用对象（`move_only_function`、`function_ref`、`std::function`、函数指针、成员指针），为空时立即同步抛 `std::invalid_argument`（不分配协程帧）；而 `!worker_value.is_current()` 推迟到 **`co_await` 启动返回的 `task` 时**校验，不在目标 Worker 线程启动时在投递 `fn` 前抛 `std::logic_error`。
- **预判**：启动后依次判定，命中即返回且不投递 `fn`：无池 → `unavailable`；令牌已停止 → `cancelled`；截止期已过 → `timed_out`；Worker 不再接收 → `worker_stopping`。
- **投递**：池先预留槽位，再把 `fn` 移入队列闭包。准入时队列已满或池已停止，不构造闭包，分别返回 `queue_full` 或 `pool_stopped`。预留后构造失败会释放槽位并传播异常；构造期间池停止则不发布闭包，返回 `pool_stopped`。
- **认领前**：池线程使用与等待端相同的停止令牌和绝对截止期。已取消、已到期或 Worker 已停止接收时不执行 `fn`，无需等待调用方先恢复。相对期限从任务启动时计。
- **认领后与 `run_blocking_joined` 返回契约**：无法中断已开始执行的 `fn`。`run_blocking` 在取消、超时或 Worker 停机后立即停止等待并以相应状态返回，迟到结果在池线程丢弃；**`run_blocking_joined` 中 `options.timeout_`、`options.stop_token_` 与 `worker_value` 停机仅在池线程认领 `fn` 之前能以 `timed_out` / `cancelled` / `worker_stopping` 结束调用——一旦池线程已认领开始执行 `fn`，即使等待期间发生超时、取消或 Worker 停机，调用方仍挂起等待 `fn` 执行完毕且其闭包捕获在池线程完全析构后再返回 `fn` 的实际执行结果（`completed` 持值或 `failed` 持异常），而非 `timed_out` / `cancelled` / `worker_stopping`**（仅当等待基础设施如定时器分配抛异常时，在排空已启动的 `fn` 及闭包析构后重抛该基础设施异常），从而防止调用方清理路径与运行中的 `fn` 并发访问独占文件、缓冲或租约。
- **结果**：从不为拒绝抛出，状态说明发生了什么；`fn` 的异常保存在结果中；结果在接收 Worker 上移动失败时以 `from_error` 返回。用 `std::move(result).take_value()` 把拒绝转为异常并重抛 `fn` 自身的异常。
- **池来源**：默认重载在任务启动时使用 `worker_ref::blocking_pool()`（见 [`event_loop_pool_options`](#api-event-loop-h)）。显式传入 `blocking_pool&` 时，创建冷任务即固定目标，不延长池寿命；通过上述预判后，原池已停止或析构则返回 `pool_stopped`，不改投 Worker 绑定池或同址新池。

---

## 9. 示例索引

| 示例 | 演示的 core API |
| --- | --- |
| [event_loop_backends.cpp](../examples/event_loop_backends.cpp) | 自管 `event_loop_pool`、`loop(index)`、`root_task` 结果收集 |
| [http_client_advanced.cpp](../examples/http_client_advanced.cpp) | `event_loop_pool` 承载独立出站客户端 |
| [websocket_client.cpp](../examples/websocket_client.cpp) | `event_loop_pool` 承载独立 WebSocket 会话 |
| [orm.cpp](../examples/orm.cpp) | `event_loop_attachment` 挂载外部 `io_context`、根任务结束时 `request_stop()` |
| [orm_relations.cpp](../examples/orm_relations.cpp) | `event_loop_attachment` |
| [orm_columns.cpp](../examples/orm_columns.cpp) | `event_loop_attachment`、`task_scope`、`sleep_for` |
| [websocket.cpp](../examples/websocket.cpp) | 请求内 `task_scope::spawn` / `join` 与 `sleep_for` |
| [streaming.cpp](../examples/streaming.cpp) | 带 `stop_token` 的 `sleep_for` 与 `sleep_status` |
| [workers_blocking.cpp](../examples/workers_blocking.cpp) | 阻塞卸载的 Web 封装（底层为 `run_blocking`） |
