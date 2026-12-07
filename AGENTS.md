# AGENTS.md

默认中文沟通与文档，路径、命令、代码与标识符保留原文。
按重要性降序定义全局**核心准则**、**生命期与并发安全**、**设计规范与 C++20**、**工程构建**、**协议安全契约**及**验证交付**，不作记事本。入门见 `README.md`，API 与选项见 `doc/`，排版、Include 组序、错误形状与命名见 `STYLE.md`（跨文件零重复）。
维护本指南时，把新规则并入同一主题；调用示例紧跟对应契约，不按增补时间另设章节。

## 按任务查入口

从对应库的公开头找到签名，读一个真实调用方，再看验证该行为的测试。不要从示例反推未写明的生命周期保证。

| 任务 | 先读 | 在哪里验证 |
| --- | --- | --- |
| 调度、取消或阻塞卸载 | [Core 手册](doc/ruvia-core.md)、[阻塞卸载示例](examples/workers_blocking.cpp) | `tests/core/` |
| 线格式、状态机或 Model 值 | [HTTP 手册](doc/ruvia-http.md)、[Model 取值示例](examples/model_values.cpp) | `tests/http/` |
| 路由、连接或流式响应 | [Web 手册](doc/ruvia-web.md) | `tests/web/` 中对应的驱动 |
| SQL、ORM 或 Redis | [DB 手册](doc/ruvia-db.md) | `tests/web/db/`，启用对应后端 |

## 1. 核心准则与架构红线

- **优先级与改动纪律**：**正确性与并发安全第一，其次长期可维护性，最后实测性能**；可推导时直接执行，仅实质性歧义问一必要问题；改前查 `git status` 保现场，禁回退或夹带无关修改。
- **少即是多与单一主链**：至少两处真实复用才抽象，禁预设扩展点、单用法泛型/策略层、无状态包装及伪异步/伪事务；同类能力与状态机共用唯一主链，两端复用底层原语，禁平行分叉、兼容开关与内部代次后缀。
- **命名与注释**：命名直指职责动作（禁 `Manager`/`Helper`/`Processor`/`Util`/`Data`/`handle`），注释仅写意图、不变量、所有权与 RFC 条款。

```mermaid
flowchart TB
    db["ruvia::db (可选 SQL/ORM/Redis)"]
    web["ruvia::web (路由/驱动/OpenSSL 3.0+ TLS&QUIC, 零 DB/Redis)"]
    core["ruvia::core (task/Asio/steady_timer/通道/租约/blocking_pool/mimalloc)"]
    http["ruvia::http (Sans-I/O 协议/Model/JSON/编码/WebSocket/Capsule)"]
    db -->|".install(...)"| web
    web -->|"驱动读写与超时"| http
    web -->|"复用循环与调度"| core
```

- **单向依赖与全量公开**：公开符号位于扁平 `namespace ruvia`，底层原语全量公开可组合（不因仓内少用收回）；`ruvia-http` 仅计算期借用产出纯值计划，零 `core`/Asio/时钟/OpenSSL/mimalloc 依赖；`ruvia-core` 零协议/Web 语义；`ruvia-web` 零 DB/Redis 依赖与宏。
- **宿主、CRTP 与宏铁律**：`application` 为进程单例（`ruvia::app()`，禁移除或改多实例），独立宿主（`http_server`/`http_server_group`/`test_app`）跑于调用方循环并共用 `server_config` 与分发契约；跨宿主配置用零开销 CRTP（`dispatch_configuration<host_type>`，非模板成员库内实例化，禁虚继承或重复包装）；`final` 控制器经 `RUVIA_ROUTES_*` 自动注册，模型/实体经宏注册编译期 Schema（薄封装于 `model_base`、`*_entity_base` 等公开描述符，禁废宏或手工挂载；静态注册禁依赖跨 TU 动态初始化，路由封存按规则排序判冲，见 [basic.start.dynamic](https://timsong-cpp.github.io/cppwp/n4861/basic.start.dynamic)）。
- **三阶段前移**：编译期静态查表、命名转换与 Schema/SQL 校验；启动期配置原子校验、别名去重、路由编译与预分配后封存只读（运行态改配置抛 `std::logic_error`）；运行期动态索引后台建不可变快照、请求间隙无锁切换。

## 2. 生命期、并发与内存安全

### 资源所有权、借用与视图

- **资源接管与析构**：优先 Rule of Zero（自定义/删除其一时核对其余）；在下一次可能失败操作前将资源交标准容器、`unique_ptr` 或守卫（可移动独占句柄移后置空，保多步构造中途抛错逆序回滚）；在途 I/O 宿主禁拷移，可移动句柄绑稳定状态块；`commit`/`flush`/`join` 显式执行，不藏析构。
- **指针、引用与对象生存期**：禁裸 `new`/`delete`（侵入计数、无锁交接、协程帧前缀与 SBO 原语除外）；`shared_ptr` 限跨异步共享状态块、`shared_ptr<const T>` 快照与可插拔存储，**禁非拥有观察指针改 `shared_ptr`/`weak_ptr`**；不可空不重绑用引用，仅可空、置空、解绑、值句柄、侵入链表或 C 边界用裸指针（禁 `optional<reference_wrapper<T>>`）。大小对齐!=开始生存，C 数组用 `vector`/`array`，SBO 存构造返回指针不强转首字节；联合体访问前须在生存期，原位替换禁先析构再抛错留计入 `size()` 空槽。
- **自别名与移动顺序**：输入借用目标存储先构独立缓冲再替换，嵌套移动测自包含，同数组用索引/偏移（跨对象 `uintptr_t` 作差非可移植保证）；转发才用 `std::forward` 不重复消费，NRVO 写 `return value;`，禁同调用既移走又读移前状态。
- **视图与范围**：只读连续用 `string_view`/`byte_view`/`span<const T>`；序列操作用带投影 `ranges`；热路径禁多层惰性 `views` 隐藏拷贝或重复求值。
- **借用期限**：返回/保存 `span`/`string_view`/迭代器须明示拥有者与失效操作（`borrowed_range` 不保活，扩容/擦除后重取）；可留存 `borrowed_text`/`borrowed_span` 拒临时容器与 `initializer_list`（同步消费可），宿主借用访问器限左值删右值，临时等待物删一元 `operator&`（`RUVIA_LIFETIMEBOUND` 与删拷移不阻纯右值直构返回成员）。
- **范围循环先绑定拥有者**：在 C++20 中，若 `view()` 返回借用，`for (auto x : make_owner().view())` 不会因遍历该视图而延长宿主寿命。用初始化语句 `for (auto owner = make_owner(); auto x : owner.view())`；若工厂直接返回拥有元素的容器，则可直接遍历返回值。见 [stmt.ranged](https://timsong-cpp.github.io/cppwp/n4861/stmt.ranged)。
- 判断借用能否跨边界时，看数据的拥有者，而不是包装类型。在[阻塞卸载示例](examples/workers_blocking.cpp)中，投递前把请求参数复制为 `std::string`，工作项不再依赖请求缓冲；同步消费同一参数时则不需要这次复制。

### 协程、回调与取消

- **协程**：仅真异步挂起返 `task<T>`；纯透传同型任务直接 `return` 省帧（确认无局部借用且异常/取消不变）；纯计算/解析同步；`co_await` 不卸载阻塞（改异步或 `blocking_pool`）；禁依赖 HALO/必调帧分配器。
- **协程帧与宿主寿命**：**成员协程不延 `*this` 寿命且引用参数不变拥有者**，可留存冷任务返回前须拥有化或绑 `operation_scope`；挂起协程 lambda 禁读短命闭包捕获（即使按值，优先按值接参具名协程）。
- **结构化协程与异步收尾**：`ruvia::task<T>` 固定 `sizeof(void*)` 仅右值 `co_await`（移至宿主标运行态，`suspend_race_state` 裁决，交付前回收帧，弃 `root_task` 未消费异常入 failure sink，挂防重入与析构守卫）；并发子任务用 `task_scope` 退出前 `co_await join()`；可留存操作经 `operation_scope::attach()` 跟踪（先清冷任务，在途退清再失效句柄；不依赖帧分配器调用；不逃逸可省）；共用收尾（停准入按需取消 $\rightarrow$ `close_and_join()` $\rightarrow$ 释资源，**禁析构内阻塞 Worker**）；`stop_group` 经带 `operation_id/generation` 代理跨线程取消，等待槽锁内转移结果、清零代际解链并唤醒。
- 新增回调入口时写清三件事：由谁持有、在哪个执行上下文调用、调用一次还是持续订阅。一次性回调在调用用户代码前从槽位摘下；持久订阅则明确解除注册后，已排队的回调是否仍会交付。取消请求不等于回调已退出，观察对象须活到最后一次可能访问结束。
- **防重入与终结回调**：重置包装先 `std::exchange` 置空再析构；终结回调前栈上快照，调用后禁访 `this`，成员按析构逆序声明（取消解链放末位）。
- **`await_suspend` 的最后一次访问**：进入 `await_suspend` 时协程已挂起。一旦把句柄交给可能立即恢复它的一方，等待物就可能在 `await_suspend` 返回前析构。先准备好投递所需状态；成功交接后不再访问等待物、不抛异常，也不再返回 `false` 触发第二次恢复。同步完成与稍后完成复用既有 `suspend_race_state` 裁决；它不替代跨线程同步。见 [expr.await](https://timsong-cpp.github.io/cppwp/n4861/expr.await#5.1)。

### Worker、同步与投递

```mermaid
flowchart LR
    acc["接入: POSIX SO_REUSEPORT / Win Acceptor (SO_EXCLUSIVEADDRUSE)"]
    subgraph w ["Share-Nothing Worker (独占循环)"]
        q["有界准入队列(2x) + 独立取消/恢复通道"]
        c["连接亲和 + 本地池"]
    end
    bp["blocking_pool"]
    acc --> c
    q -->|"不受队列满阻塞"| c
    c <-->|"卸载阻塞/CPU"| bp
```

- **Share-Nothing 与锁外执行**：`core` 独占循环与线程，跨线程/`blocking_pool` 仅传独立所有权或不可变快照；共享非原子须明示 happens-before（`relaxed` 限纯计数，原子标志交接须配对同步）；锁内仅换指针/摘链，**回调、移动与析构严禁持锁**，同线程唤醒延至下轮循环防栈递归。
- **跨挂起的锁与租约**：**线程互斥锁在可能挂起的 `co_await` 前释放**，跨挂起租约由执行协程持有至完成/取消清理。
- **条件变量等待状态，不等待通知**：阻塞池等候工作时，用同一把互斥锁修改和读取队列及停机谓词，调用 `cv.wait(lock, pred)`。通知不保存，唤醒也不等于已有工作。若多次等待共用一个超时预算，先算截止点，再用 `wait_until`；不要让每次虚假唤醒都重置整段预算。见 [thread.condition.condvar](https://timsong-cpp.github.io/cppwp/n4861/thread.condition.condvar)。
- **有界投递**：有界投递先快照句柄取准入槽位再调同步工厂，被拒退回完整负载。

### 连接池、预算与截止期

- **连接池与启停机**：预分配槽位，共享流水线遇更早独占/`stalled` 停并防饥饿，无进展超时跨读者连续计量，非读者取消由后继读者吸收孤儿结果；**超时、取消、I/O 异常、半关闭或未捕获退出须在还租前立即关断淘汰连接**。两阶段启动：`start()` 绑端拒重 $\rightarrow$ barrier 后 `serve()` accept；直接断连停机（无排空等待）：`停接入` $\rightarrow$ `断全连接` $\rightarrow$ `停 I/O 后 join()`（`join()` 前校验非目标 Worker 防自锁，清理钩子禁抛）。
- **时钟与饱和算术**：时长容量用饱和算术或 `limit - used < delta`，正延迟低精度转换向上取整 ceil，超时限流用 `steady_clock`。
- **零额外池层与防 DoS**：静态 `mimalloc` 全局接管（关 Asio 小块与帧缓存，禁 `pmr`/Arena/`mi_heap_t`/Worker/空闲块池及隐式 `thread_local` 池）；挂起前释临时源容器，空消息零分配；短数据与回调用 SBO，长连接缓冲按水位线 `trim`、`consume()` 摊销前移；留存入站首部与正文入单连接 + Worker 两级 `inbound_buffer_account`/`inbound_buffer_budget`（超限抛 `bad_alloc` $\rightarrow$ `503`）。超时分无活动与绝对完成截止期，流式 EOF 唯一 `nullopt` 且单次操作独立计截止期；外部声明长度受上界与底线（如 64 KiB）约束按到达几何扩容（禁一次预分配）；嵌套配额只紧不松，多级限流独立叠加。

## 3. 设计规范、C++20 特性与错误处理

- **C++20 判据**：以 ISO/IEC 14882:2020（[n4861](https://timsong-cpp.github.io/cppwp/n4861/)）为准，区分 UB、未指定、实现定义与约定（依赖 ABI/扩展须写明条件并隔离）；参考 [Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines)、[CTR51-CPP](https://wiki.sei.cmu.edu/confluence/display/cplusplus/CTR51-CPP.+Use+valid+references%2C+pointers%2C+and+iterators+to+reference+elements+of+a+container)。

### 值类型、多态与泛型

| 多态场景 | 优先机制 | 核心约束 |
| :--- | :--- | :--- |
| 业务类、控制器、强类型、配置 | 具体值类型 / `final` 类 | 默认 `final`，禁深层继承 |
| 编译期多态、静态混入 | `concept` + CRTP | 优先值语义与聚合，按需显式实例化成员 |
| 封闭状态 / 结果 | `std::variant` | 构造定类并 `= delete` 赋值，部分失败携错误码与进度 |
| 同步非拥有回调 | `function_ref<Sig>` | 双指针零分配，禁留存右值临时对象 |
| 独占留存 / 跨 Worker 工厂 | `move_only_function<Sig>` / `std::function` | 独占用 SBO `move_only_function`；跨 Worker 工厂许 `std::function` |
| 开放运行期存储插件 | 纯虚接口（`session_store`、`db_query_cache_store`） | 限真实可插拔边界，禁内部解耦 |

| C++20 特性 | 推荐与准入用法 | 禁止与受限边界 |
| :--- | :--- | :--- |
| **Concepts 与泛型** | `concept`/`requires` 代 `enable_if`；约束与条件 `noexcept` 查真实表达式；`T`/`void` 任务经 `result()` 保单一主模板 | 禁“能编译”代语义（如严格弱序）；转发构造排除 `same_as<remove_cvref_t<U>, Self>` |
| **常量求值与 NTTP** | 双栖纯函数 `constexpr`（`is_constant_evaluated()` 分流运行期 `memcpy`）；纯编译期 `consteval` + `fixed_string`；避动态初始化 `constinit` | 禁运行期可调用函数标 `consteval`；`constinit` 不使变量只读 |
| **比较、聚合与属性** | 默认/友元 `==` 与显式 `<=>`；多字段指定初始化 `{.field_ = ...}`；显式底层 `enum class`；查询/工厂/`try_*`/结果/等待物标 `[[nodiscard]]`，空状态 `[[no_unique_address]]`，实测极端分支标 `[[likely]]`/`[[unlikely]]` | 禁残缺比较或裸 `enum`；禁依赖 `[[no_unique_address]]` 在 MSVC 缩 `sizeof` |
| **显式禁用** | 用 `variant`/静态分派、手写单遍状态机、`using`、`static_cast`/`bit_cast` | 禁 C++20 Modules、编译器扩展、业务 `dynamic_cast`（`typeid` 限异常归并）、`<regex>`、库内 `<iostream>`、`typedef`、C 强转、VLA/`alloca` |

- **线性类型与流状态**：流控信用、池租约与 `one_shot_completion`/`one_shot_receiver` 为移动唯一线性类型；流处理器持 `active/finished/failed` 仅经 `reset()` 复用。
- **哈希必须服从键的相等语义**：凡 `equal(a, b)` 为真，两个键的哈希必须相同，异构查找也一样。例如按 ASCII 忽略大小写比较，就不能按原字节区分大小写来哈希。用 `string_view` 作驻留键时，底层字节在键留在表内期间不仅要存活，还不能被改写；否则指针仍有效，查找却可能落入错误的桶。见 [unord.req](https://timsong-cpp.github.io/cppwp/n4861/unord.req#5)。

### 从调用方审查公开 API

- **配置、强类型与三分离**：多参数配置用含默认值 `final` 聚合整块校验，`optional<T>` 专表关闭/未配置；链式 setter 限左值（`&` + `RUVIA_LIFETIMEBOUND`）删右值，`nullptr` 清除在释宿主守卫后析构旧值；标量用强类型（`checked_integer`/`timeout_duration`）禁隐式退化（边界 `.value()`）；信任边界转换/解析为唯一双入口（抛错构造 + `noexcept` `try_from_value`/`try_parse`，见 `STYLE.md`）；容器分离 `value() &`/`view() const&`、右值 `take_value() &&` 与 `same_as<T>` 零拷贝接管；唯一查找返 `absent/found/repeated`。
- 对改变状态的接口，先写出调用方实际使用的一行代码：`options.set_x(x)` 是修改现有对象，返回新值的操作则应让丢弃结果可诊断。不要让同一家族的链式调用一部分修改自身、另一部分悄悄返回副本。
- 审查重载时用现有的左值、`const` 左值和临时对象调用点推演：新增转发重载会不会抢走复制构造、把同步借用变成留存，或改变失败发生的时机？修复约束或所有权表达，不在被调方用判空、查界或 `catch (...)` 掩盖契约变化。

### 数值转换与流式解析

- **数值转换**：整数窄化/转无符号前原始域校验（`in_range` 限标准整数），浮点窄化前比原值上下界（不用 `isfinite` 代）保字面量精度，掩码单项验 2 的幂。
- **区分数值前缀与完整字段**：`std::from_chars` 解析 `"12x"` 可以成功并停在 `x`。要求整字段为数字时，同时检查 `ptr == last` 和 `ec`；有分隔符的组合语法则从 `ptr` 继续。`result_out_of_range` 不更新目标值：是拒绝还是像 `Max-Forwards` 那样饱和，由字段契约决定。见 [charconv.from.chars](https://timsong-cpp.github.io/cppwp/n4861/charconv.from.chars)。
- **线格式**：外部格式按字段宽度/字节序/编码序列化且禁写填充（`trivially_copyable` 不可直写，`bit_cast` 不转格式，`memcmp` 不代比较）。
- **流式解析**：复杂流提具名函数/协程，单遍词法转义扫描（禁二次遍历/格式再解析），跨行流式折叠，`need_input` 存偏移防 $O(N^2)$，未转义零拷贝、按需 Copy-on-Unescape。

### 前置条件、错误与异常保证

- **C++20 业务代码以契约为准**：调用方保证指针有效、索引合法时，被调方直接使用，不重复判空或检查边界；仅在共享状态需要同步时加锁，仅在能恢复或须履行异常边界契约时写 `try`/`catch`。外部输入仍在信任边界校验。
- **错误与异常边界**（四级分流与形状见 `STYLE.md`）：外部输入错误返回值禁吞 `bad_alloc`；异常禁作控制流，仅能恢复/补上下文/履行契约层捕获（禁逐层重抛或转空值）；DLL 与 C 回调禁穿透 C++ 异常，`catch (...)` 仅顶层/`exception_ptr`/C 边界兜底并 `report_unhandled_failure` 上报（禁吞取消/停机）。至少基本异常保证，关键变更两阶段强保证，不可回滚状态机（`nghttp2`/`nghttp3`/HPACK）失败置毒至 `reset()`/断连；析构/释放/停止回调禁外抛（清理错误内部消化/上报，防成员传染 `noexcept(false)`）；底层不抛的移动构造/移动赋值标（条件）`noexcept` 保容器扩容与两阶段提交强保证；可能分配或外抛的函数禁盲标 `noexcept`（逸出即 `std::terminate()` 且不保证栈展开，见 [except.terminate](https://timsong-cpp.github.io/cppwp/n4861/except.terminate)；禁旧 `throw(...)`）。
- **多步变更的异常保证**：多步变更行 **Prepare-Commit-Cancel**（候选校验预留、零业务副作用后 `noexcept` 提交，`const` 不保无副作用）。
- 交付异步结果时，区分「工作已完成」与「业务成功」。例如 `run_blocking` 返回后，若调用方要区分拒绝与执行失败，就按结果分支处理；若契约要求失败上抛，直接 `take_value()`。不要先无条件判错，再捕获并重新抛出同一错误。

## 4. C++ 工程、构建与模块演进

### 实现隔离与下游影响

- **模块组织与文件演进**：一文件一内聚职责，四库同尺度不设行数阈值（巨文件与碎片壳文件同罪）；名实冲突先改名，拆分须同时命中信号、可独立验证且消真实依赖传染/无关扩散，否则保原状；仅当承载多套独立角色/状态机/依赖集、跨两子模块复用传染依赖或常规改必跨无关区时，按端/策略/编解码拆完整类型族（零散常量/单辅助并入宿主，头与 `.cpp` 不强制配对）；总共同改零散文件合并，共享声明两 `.cpp` 复用才下沉内部头；未经允许不改公开契约（迁公开符号须确认），拆合改名须一次迁全部符号、调用方、测试、文档与构建清单并删净旧入口。
- **头文件与编译防火墙**：统一 `#pragma once`；公开头单层放 `include/ruvia/*.h`（非 `detail` 与 `src/` 隔离，跨库私有放根 `internal/` 属 `ruvia::detail` 不导出）；公开头无 PCH 独立自包含并最小 `#include`，指针/引用与 `detail::*_state` 前置声明，第三方 C 头（`nghttp2`/`ngtcp2`/`nghttp3`/`libpq`/`mysql`/`hiredis`）下沉 `src/`；`src/pch.h` 仅加速库内 `.cpp`，`.inl` 自包含，头文件与全局禁 `using namespace`。
- 公开类型已有 `detail::*_state` 时，平台或第三方句柄优先留在现有状态块，不为隐藏一个字段再套一层 Pimpl。若用 `unique_ptr` 独占前置声明的不完整类型，把需要调用删除器的特殊成员定义放到能看到完整类型的 `.cpp`。
- 评估改动不只看函数签名：公开类型的布局影响按值存储它的下游；默认参数、模板和 `inline` 函数体编译进调用方。说明是否需要重新编译使用方，不以库本身能够链接代替下游验证，也不擅自承诺稳定 ABI。

### 构建、平台与 C API 边界

- **ODR、宏卫生与静态链接**：头内非模板函数/变量标 `inline`/`constexpr`，`.cpp` 私有入匿名命名空间（协程夹具例外见 `STYLE.md`）；影响公开布局、模板或 `inline` 定义的宏须由 CMake `PUBLIC` 导出防 ODR 违约（[basic.def.odr](https://timsong-cpp.github.io/cppwp/n4861/basic.def.odr)）；公开宏统一 `RUVIA_`、`__VA_OPT__` 与 `::ruvia::`。CMake 禁 `GLOB`，源码/头与开关同源裁剪，`ruvia_find_package` 与 `ruviaConfig.cmake` 同源生成；静态库控制器经 `ruvia_link_controllers`（`WHOLE_ARCHIVE`/`OBJECT_LIBRARY`）防剥离；非 Windows `ruvia-core` 默认 `WHOLE_ARCHIVE` 链 `mimalloc-static`（Sanitizer 退回普通链接），Windows 用 MSVC 静态 CRT。
- **跨平台编译与零警告**：锁定 C++20（`CMAKE_CXX_EXTENSIONS=OFF`），兼容 Linux（GCC/Clang，glibc/musl）与 Windows x64（MSVC `/utf-8` `/Zc:preprocessor` `/permissive-`），`(std::max)` 加括号防宏污染，ASCII 转换先转 `unsigned char`；`-Wall -Wextra -Wpedantic`（GCC `-Wshadow=local`）与 MSVC `/W4` 在 `-Werror` 及 CI Release LTO/LTCG 零警告，禁大范围 `#pragma` 压制告警。
- Linux 与 Windows 的系统调用不同，不代表公开 API 应分叉。优先在已有平台实现中消化句柄、编码和系统错误的差异；只有共同契约无法表达真实差异时，才提出公开接口变更。
- **原生 API 错误与句柄**：`memcpy`/`memcmp`/`string_view(const char*)` 零长须非空指针，C 句柄立即 RAII 接管，系统调用失败紧邻读 `errno`/`WSAGetLastError()`/`GetLastError()` 转 `error_code`。
- **文本切片不是 C 字符串**：`string_view::data()` 不保证视图末尾有 `'\0'`，即使底层来自 `std::string`，子串也可能在原串中间结束。C API 支持长度时传指针和长度；只收零结尾字符串时，复用满足契约的 `c_str()`，否则在边界构造拥有副本。若嵌入 NUL 会改变字段含义，在首次接收外部文本时拒绝；复制不会消除截断。见 [string.view.access](https://timsong-cpp.github.io/cppwp/n4861/string.view.access#14)。

## 5. 安全、协议与数据访问契约

### 协议依据与 HTTP 线格式

- **RFC 适用范围**：严守现行 RFC（HTTP 9110–9114、QUIC 9000、TLS 1.3 9846）及勘误，区分 MUST/SHOULD/MAY 与收发/代理义务（不以发送限制作拒收、不以主观“更严格”代标准），借鉴 Pingora。
- **HTTP/1.x、编码与首部**：HTTP/1.x 强绑 `Host` 至 `target.authority_`、拒裸 `LF`、`chunked` 消费终止零块、`Upgrade`+`100-continue` 先发 `100`、客户端交换与请求存储解耦、非 `HEAD` `205` 消费分帧无正文、无定长 `HEAD` 省 `Content-Length`；传输解压逆序零暂存并限层数与块上限（Zstd 8 MiB 窗口），应用编码弱化强 `ETag` 合 `Vary`，`Range` 单遍归并（多段遇编码回退完整），`Set-Cookie` 按 `(name, domain, path, partitioned)` 原地去重。
- **HTTP/2、HTTP/3 与全双工会话**：HTTP/2 `DATA` 先预留再扣窗、丢弃归还、移流待清债务（`take_window_debt`），内置 `PING/SETTINGS`、Rapid-Reset 净差（防 CVE-2023-44487）、畸形/空闲流防洪与双缓冲入站账本；HPACK 由 `nghttp2` 维护（拒收仍解完当前块保动态表同步、异常置毒至 `reset()`、敏感头 `never-indexed`）；HTTP/3 与 QUIC 经公开 QUIC TLS 原语驱动 Retry、无状态重置、迁移与 0-RTT 防重放（非安全方法拒早期数据），共享终止与信用回收契约；WebSocket/SSE/Capsule 共用 `websocket_session` 与 `duplex_byte_transport`，读写心跳关闭单向互斥（写于完整消息边界轮询控制帧，`permessage-deflate` 禁单帧压缩绕过字典更新），出错协同唤醒排空，`CONNECT-UDP` 强制 `Capsule-Protocol: ?1` 零缓冲跳过未知 Capsule。

### Web、安全与代理

- **安全与代理基线**：歧义输入 Fail-Closed（拒无根路径、点段逃逸、空字节、二次编码及非 `http(s)`；失配 origin 返 `421`；跨源重定向剥凭据、非目标 Cookie 与无正文请求体）；严分 `nullopt` 未配置与非法/篡改配置（立即抛错），缓存键隔离资源/表示/协议/身份；转发头仅可信代理下右向左取首不可信跳，Auto-HTTPS 308 标 `Cache-Control: private`，CORS 拒多值 `Origin` 补 `Vary`。
- **TLS、编码与凭据**：TLS 强检 SAN（禁 CN 与降级）、限连接记录数（RFC 9846 §5.5）、轮换擦除 Ticket 密钥；合法 UTF-8（Windows 严格宽化与 `FormatMessageW`）、日志脱敏、凭据常量时间比对。
- **静态文件与 TOCTOU**：静态文件构造期索引校验 `device/inode/mtime`，驱动复用已验证句柄（小文件写出前二次校验，阻塞池复制独立 `fd`）。
- **Web 路由与中间件**：`final` 中间件三态 `next` single-shot，`use_at` 归一化完整段匹配，`controller`/中间件/`use_worker_state` 保持 per-worker；HSTS 限 `https`，`session` commit 轮换 ID，流式/升级提交后下游异常重抛断连。
- **失败上报与过载**：未捕获异常限流归并经 `report_unhandled_failure` 上报，阻塞池满返 `503`。

### Model、ORM 与数据访问

- **Model 字段**：Model 必填/可选/可空/默认/清空正交，。
- **ORM 查询与结果**：ORM 与直接查询独立且结果递归拥有，分页关联经根主键子查询复用外层 `WITH`。
- **SQL 事务与 Redis 缓存**：**严禁持 DB 事务或锁等远程网络 I/O**；建连前异步预解析（PG 平行 `host/hostaddr`），MariaDB 含参走 `MYSQL_STMT` 二进制（禁 `LOCAL INFILE`、释 >64 KiB 宽列缓冲），PG 与无参二次命中 prepare 并代际 LRU 淘汰且 `PQflush` 同步 `PQconsumeInput` 防死锁；事务独占连接禁读写查询缓存，流式四出口精确归还一次，迁移单语句只追加；Redis 常规池流水线与阻塞池隔离、ORM Lua 写前校验；`RUVIAQC` 八元组 SHA-256 保类型编码按形状分键失效（取消/停机立即上抛）。

## 6. 验证、测试准入与交付

| 验证维度 | 规范与门槛 |
| :--- | :--- |
| **本地构建与 E2E** | 复用根 `build/`（禁本地 LTO），`cmake --build build --config Debug -j <cores>` 过单测与 E2E |
| **公开头独立编译** | 变更安装头用下游可见 target 在无 PCH 独立 C++20 TU 单编，覆盖开关组合 |
| **临时产物** | 禁占 `/tmp`（防 OOM），临时文件统一放根 `build/` 并于验证后即清 |
| **C++ 合规审查** | 误用报告需给触发条件、条款/前置条件与后果；按风险选静态断言、ASan/UBSan 或 TSan |
| **格式与 CI 门槛** | LF 行尾，源码过 `clang-format --dry-run --Werror`；仅 CI 开 LTO，Musl 与 MSVC `Release` + `-Werror` 全过 |
| **文档与性能** | 纯文档只做文档校验；性能须专用机同条件交错实测，微基准不代端到端吞吐 |

### 从根目录验证一个 C++ 改动

首次配置需要 CMake 3.28+、C++20 编译器及已引导的 `VCPKG_ROOT`。依赖由 [vcpkg.json](vcpkg.json) 与[构建选项](doc/README.md)选择；已有 `build/` 时复用其工具链、生成器和功能开关，不为运行一个测试清缓存。以下以 Linux 单配置 Debug 的 `task_scope` 为例：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DRUVIA_BUILD_TESTS=ON
cmake --build build --config Debug --target ruvia_core_unit_tests --parallel
GTEST_FILTER='Ruvia.task_scope_failure_cancels_and_joins_suspended_sibling' ctest --test-dir build -C Debug -R '^ruvia_core_unit_tests$' --no-tests=error --output-on-failure
```

[tests/CMakeLists.txt](tests/CMakeLists.txt) 以测试程序为单位注册 CTest：`-R` 选择程序，`GTEST_FILTER` 选择程序中的用例。按实际改动替换两者；要跑整个目标就去掉 `GTEST_FILTER`。多配置生成器保持构建的 `--config` 与测试的 `-C` 一致，发布配置见 [CI](.github/workflows/build.yml)。

### 测试准入

仅经公开 API 断言可观察契约，确定且内存隔离，同契约只在所属最低层留一处（枚举仅对应独立分支或 RFC 条款各留一例）；未列入下表禁增。**明令禁止**：内部实现、源码文本、单纯转发/接线、mock 回声、同义反复、偶然默认值、仅断言不抛或长度增长、跨层/跨文件重复及固定可变细节类型断言（精确 `decltype`、`is_trivially_copyable`、偶然重载可构造性）。

- 重构缺少测试的旧实现，先找需要保留的可观察行为：同样的输入应得到什么结果、何时失败、资源何时归还。已有断言足以区分新旧行为就复用；确有缺口才按下表 补公开契约测试，不把实现中的偶然顺序固化为新 API。

| 允许类别 | 范围与门槛 |
| :--- | :--- |
| **协议单测**（`ruvia-http`） | RFC 边界、状态转换、错误语义、线面配额、置毒与 `reset()`、借用期限 |
| **运行时单测**（`ruvia-core`） | 调度、取消、超时、所有权交接；生命周期改动覆成功、异常、取消与内存回收 |
| **驱动 E2E**（`ruvia-web`） | 真实 socket/TLS/QUIC 集成：每驱动 1 端到端用例加特有故障，不复测协议细则 |
| **真实后端**（`ruvia-db`） | SQL、迁移与 Redis 在真实后端验证（含回滚）；方言不同路径才分测 |
| **缺陷回归** | 先复现后验证，以公开 API 回归固定 |
| **编译期契约断言** | 限已文档化契约：借用拒临时、删右值访问、结果禁赋值、`task` 大小、路由签名、规定 `noexcept` |
| **专用进程测试** | 单例宿主隔离、分配失败置毒、安装包查找等无法共享二进制场景 |

### 文档与交付

- **文档与交付**：单一事实、图表优先、正文不复述、单点成条；Git 用仓库账户与简短英文提交，每轮验证后仅提交推送本任务改动（禁强推或擅动 Tag/Release），推送后不等待 CI（未取结果标“CI 未核对”）。
