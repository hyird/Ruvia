# AGENTS.md

默认中文沟通与文档，路径、命令、代码与标识符保留原文。
按重要性降序定义 Ruvia 专属的**核心准则**、**生命期与异步并发**、**C++20 边界与契约**、**工程构建**、**协议安全与数据契约**及**验证交付**；维护时将新规则并入对应主题，不按时间另设章节。

- **文档与 Skills 分工（零重复，冲突以本文件为准）**：
  - 通用 C++ Core Guidelines、现代 C++ 惯用法、API 防误用（sharp edges）、GoogleTest/CTest 流程与差异安全审查遵循已装 skills（`cpp-coding-standards`、`modern-cpp`、`sharp-edges`、`cpp-testing`、`differential-review`），本文件不复述通用条目。
  - **覆盖 skills 的项目铁律**：① 锁定 **C++20**（不用 C++23/26，用 `tl::expected`、CRTP 与声明宏，禁 Modules）；② 排版、命名、`#pragma once` 与错误形状以 [STYLE.md](STYLE.md) 为准（不用 `CamelCase`/`#ifndef`，库内禁 `<iostream>`）；③ 依赖与编译/硬化选项由 `vcpkg`、`cmake/ruvia_targets.cmake`、`cmake/release.cmake` 统一管理（不用 `FetchContent`/`gmock`/`gtest_discover_tests`）；④ 测试严守 §6 准入表；⑤ 差异审查报告不写入仓库源码树（需持久化时放会话 artifact）。
  - 入门见 [README.md](README.md)，跨库公开契约见 [doc/api-contract.md](doc/api-contract.md)，构建选项与接入见 [doc/README.md](doc/README.md)，逐头 API 见 `doc/`。

## 按任务查入口

| 任务 | 先读（再看调用方与测试，勿从示例反推未明示寿命） | 验证入口 |
| --- | --- | --- |
| 公开 API 设计/修改/审查 | [api-contract.md](doc/api-contract.md) | `tests/cmake/package_lookup.cmake` 及最低层契约单测 |
| 调度、取消或阻塞卸载 | [ruvia-core.md](doc/ruvia-core.md)、[workers_blocking.cpp](examples/workers_blocking.cpp) | `tests/core/` |
| 线格式、首部或协议状态机 | [ruvia-http.md](doc/ruvia-http.md) | `tests/http/` |
| 路由、连接、流式或 Model 值 | [ruvia-web.md](doc/ruvia-web.md)、[model_values.cpp](examples/model_values.cpp) | `tests/web/` 对应驱动与单测 |
| SQL、ORM 或 Redis | [ruvia-db.md](doc/ruvia-db.md) | `tests/web/db/`（启用对应后端） |

## 1. 核心准则与架构红线

- **优先级与现场**：**正确性与并发安全第一，其次长期可维护性，最后实测性能**；可推导时直接执行，仅实质性歧义问一必要问题；改前查 `git status` 保现场，禁回退或夹带无关修改。
- **少即是多与单一主链**：至少两处真实复用才抽象，禁无不变量透传壳、单字段薄封装、预设扩展点、单用法策略层、伪异步/伪事务及为假设扩展抽虚接口/工厂；优先值语义、具体类型与显式循环，禁滥用元编程、多层惰性 `views`、非必要堆分配/协程/`shared_ptr`/虚继承/`std::function` 或无实测证据无锁原子；同类能力共用唯一主链，禁平行分叉、兼容开关与内部代次后缀。
- **命名与注释**：命名直指职责动作（禁 `Manager`/`Helper`/`Processor`/`Util`/`Data`/`handle`），注释仅写意图、不变量、所有权与 RFC 条款。
- **四库单向分层与全量公开**：公开符号位于扁平 `namespace ruvia`，底层原语全量公开可组合；禁上层语义反向硬编码进通用下层（如 JWT/特定 DB 驱动逻辑渗入通用 Model/TLS 层）：
  - `ruvia::http`：Sans-I/O HTTP/1/2/3、`http_field_block`/Cookie/Multipart/压缩/WebSocket/Capsule；仅计算期借用产出纯值计划，公开依赖 `tl::expected`，零 `core`/Asio/时钟/OpenSSL/mimalloc。
  - `ruvia::core`：`task`/Asio/`steady_timer`/通道/租约/`blocking_pool`/mimalloc；零协议/Web 语义。
  - `ruvia::web`：路由/驱动/声明式 Model、JSON、Schema 与绑定校验/Session/JWT/客户端/OpenSSL 3.0+ TLS&QUIC；驱动 `http` 复用 `core`，零 DB/Redis 依赖与宏。
  - `ruvia::db`：可选 SQL/ORM/Redis；经 `host.install(...)` 挂载至 `web`。
- **宿主、单例、CRTP 与宏铁律**：`application` 为唯一进程单例（`ruvia::app()`，禁移除或改多实例），除此外禁非 `const` 全局或跨 TU 可变静态状态；独立宿主（`http_server`/`http_server_group`/`test_app`）跑于调用方循环共用 `server_config` 与分发契约；跨宿主配置用 CRTP（`dispatch_configuration<host_type>`，非模板成员库内实例化）；`final` 控制器经 `RUVIA_ROUTES_*` 自动注册，模型/实体经宏注册编译期 Schema（薄封装于 `model_base`/`*_entity_base`，禁废宏或手工挂载；静态注册禁依赖跨 TU 动态初始化，路由封存排序判冲，`[basic.start.dynamic]`）。
- **三阶段前移**：编译期静态查表、命名转换与 Schema/SQL 校验；启动期原子校验、别名去重、路由编译与预分配后封存只读（运行态改配置抛 `std::logic_error`）；运行期动态索引后台建不可变快照、请求间隙无锁切换。

## 2. 生命期、所有权与异步并发

- **所有权与生存期特例**：`std::shared_ptr` 仅限跨异步共享状态块、`shared_ptr<const T>` 不可变快照与可插拔存储；禁非拥有观察改智能指针或用 `optional<reference_wrapper<T>>`；裸 `new`/`delete` 仅限侵入计数、无锁交接、协程帧前缀与 SBO 原语。在途 I/O 宿主禁拷移，可移动句柄绑稳定状态块；`commit`/`flush`/`join` 不藏析构。大小对齐!=开始生存，SBO 存构造返回指针不强转首字节；联合体访问前须在生存期，原位替换禁先析构再抛错留计入 `size()` 空槽。
- **移动与借用边界**：底层不抛移动标（条件）`noexcept`；输入借用目标存储先构独立缓冲再替换，同数组用索引/偏移（禁跨对象 `uintptr_t` 作差）；禁同调用既移走又读移前状态。借用传参按 [api-contract.md](doc/api-contract.md) 三分（`argument_list` / `borrowed_text` & `borrowed_span` / `span`），宿主借用访问器限左值删右值，临时等待物删一元 `operator&`。C++20 范围循环若 `view()` 返回借用，须先绑定拥有者 `for (auto owner = make_owner(); auto x : owner.view())`（`[stmt.ranged]`）；跨边界看底层拥有者（如 [workers_blocking.cpp](examples/workers_blocking.cpp)）。
- **异步模型与协程克制**：Share-Nothing 单线程事件循环（POSIX `SO_REUSEPORT` / Windows Acceptor `SO_EXCLUSIVEADDRUSE` 派发至连接亲和 Worker，每 Worker 持有界准入队列 2x 与独立取消/恢复通道）+ 单指针冷协程 `ruvia::task<T>`（`sizeof == sizeof(void*)`）+ `task_scope`/`operation_scope` + `stop_group` + `blocking_pool`；跨异步/线程仅传拥有值、不可变快照或显式受控句柄。仅真异步挂起返 `task<T>`，纯计算/解析/校验同步；透传直接 `return inner();`，**禁无意义 `co_return co_await`**；可同步就绪优先快路径或直返 awaitable；`co_await` 不卸载阻塞；禁依赖 HALO 或必调帧分配器。
- **协程寿命、防重入与 `await_suspend`**：成员协程不延 `*this` 寿命且引用参数不变拥有者，可留存冷任务返回前须拥有化或绑 `operation_scope`；挂起协程 lambda 禁读短命捕获，逃逸 lambda 禁默认捕获 `[&]`/`[=]`。并发子任务经 `task_scope` 退出前 `co_await join()`；共用收尾（停准入按需取消 $\rightarrow$ `close_and_join()` $\rightarrow$ 释资源，**禁析构内阻塞 Worker**）；`stop_group` 经 `operation_id/generation` 代理跨线程取消。回调契约见 [api-contract.md](doc/api-contract.md)（一次性回调调用前摘槽；取消不等于回调已退出）；重置先 `std::exchange` 置空再析构；终结回调前栈上快照、调用后禁访 `this`；成员按析构逆序声明（取消解链放末位）。进入 `await_suspend` 后协程已挂起：先备妥投递状态，交接后禁访等待物、禁抛、禁返 `false`；同步/异步竞态用 `suspend_race_state`（不替代跨线程同步，`[expr.await]`）。
- **Worker 局部等待资源线程归属**：等待物持有的 Worker 局部资源（如 `worker_timer_registration`/`wait_bounds`）归属绑定 Worker 线程；跨线程唤醒路径只入队完成节点，禁在外部线程无锁并发调用 `cancel_deadline()` 等非原子状态变更，取消统一下沉到 Worker 线程收尾或受唯一所有权/锁保护。
- **同步特例与有界投递**：共享非原子须明示 happens-before（`relaxed` 限纯计数，标志须 `release`/`acquire` 配对）；锁内仅换指针/摘链，**回调、移动与析构严禁持锁**，同线程唤醒延至下轮循环防栈递归；**线程互斥锁在可能挂起的 `co_await` 前释放**，跨挂起租约由协程持有至完成/取消清理；条件变量共用超时预算先算截止点用 `wait_until`（`[thread.condition.condvar]`）；有界投递先快照句柄取准入槽位再调同步工厂，被拒退回完整负载。
- **连接池、启停机与预算防 DoS**：预分配槽位，共享流水线遇更早独占/`stalled` 停并防饥饿，无进展超时跨读者连续计量，非读者取消由后继读者吸收孤儿结果；**超时、取消、I/O 异常、半关闭或未捕获退出须在还租前立即关断淘汰连接**。两阶段启动：`start()` 绑端拒重 $\rightarrow$ barrier 后 `serve()` accept；直接断连停机（无排空）：`停接入` $\rightarrow$ `断全连接` $\rightarrow$ `停 I/O 后 join()`（`join()` 前检非目标 Worker 防自锁，清理钩子禁抛）。时长容量用饱和算术或 `limit - used < delta`，正延迟低精度向上取整 ceil，超时限流用 `steady_clock`。静态 `mimalloc` 全局接管（关 Asio 小块与帧缓存，禁 `pmr`/Arena/`mi_heap_t`/Worker/空闲块池及隐式 `thread_local` 池）；挂起前释临时源容器，空消息零分配；短数据与回调用 SBO，长连接缓冲按水位线 `trim`、`consume()` 摊销前移；入站留存入单连接 + Worker 两级 `inbound_buffer_account`/`inbound_buffer_budget`（超限 `bad_alloc` $\rightarrow$ `503`）。超时分无活动与绝对完成截止期，流式 EOF 唯一 `nullopt` 且单次操作独立计截止期；外部声明长度受上界与底线（如 64 KiB）约束按到达几何扩容（禁一次预分配）；嵌套配额只紧不松，多级限流独立叠加。

## 3. C++20 边界、契约与错误处理

- **多态选择**：业务类/控制器/强类型/配置默认 `final` 值类型；编译期混用 `concept` + CRTP（按需显式实例化）；封闭状态/结果用 `std::variant`（构造定类 `= delete` 赋值，部分失败携错误码与进度）；同步非拥有回调 `function_ref<Sig>`；独占留存 SBO `move_only_function<Sig>`（跨 Worker 工厂许 `std::function`）；纯虚接口限存储插件（`session_store`、`db_query_cache_store`）。
- **C++20 禁用与细则**：锁定 ISO/IEC 14882:2020（n4861，参考 CTR51-CPP）。**显式禁用**：C++20 Modules、编译器扩展、虚继承、业务 `dynamic_cast`（`typeid` 限异常归并）、`<regex>`、库内 `<iostream>`、`reinterpret_cast` 类型双关、VLA/`alloca`、污染 `namespace std`（标准定制点除外）、依赖 `[[no_unique_address]]` 在 MSVC 缩 `sizeof`。重载分派用 concept 偏序，约束与条件 `noexcept` 检真实表达式；`T`/`void` 经 `result()` 保持单一主模板；转发构造排除 `same_as<remove_cvref_t<U>, Self>`；双栖 `constexpr` 可用 `is_constant_evaluated()` 分流 `memcpy`，禁运行期函数标 `consteval`；防范 `views` 右值 `dangling`/单遍 `input_range`/有状态视图并发误用，热路径禁多层惰性 `views`；公开返回类型明写不靠 `auto` 漂移。
- **线性类型与哈希**：流控信用、池租约与 `one_shot_completion`/`one_shot_receiver` 为移动唯一线性类型；流处理器持 `active/finished/failed` 仅经 `reset()` 复用；哈希须服从相等语义（含异构查找），`string_view` 驻留键底层字节存活且不可变（`[unord.req]`）。
- **公开 API、解析与错误策略**（详纲见 [api-contract.md](doc/api-contract.md) 与 [STYLE.md](STYLE.md)）：
  - 入口/构造/封存边界单检一次固化强类型（`checked_integer`/`timeout_duration`）或类不变量，内部主链直信前置条件（禁跨层重复校验或独立校验器壳）；配置用 `optional<T>` 表关闭；链式 setter 限左值（`&` + `RUVIA_LIFETIMEBOUND`）删右值，`nullptr` 清除在释宿主守卫后析构旧值；同家族链式调用统一改自身或返新值（返新值标 `[[nodiscard]]`）；新增转发重载须推演左值/`const` 左值/临时调用点。
  - 浮点窄化比原值上下界，掩码验 2 的幂，外部整数先验合法集再转 `enum class`，纯 ASCII 禁依赖 `std::locale`；`std::from_chars` 整字段解析同时检 `ptr == last` 与 `ec`，`result_out_of_range` 不更新目标值（`[charconv.from.chars]`）。线格式与跨模块序列化按显式字段/宽度/字节序读写（禁写填充、禁 `memcpy` 假设对象成员布局，`bit_cast` 不转格式，`memcmp` 不代比较）；流式解析单遍扫描、跨行折叠、`need_input` 存偏移防 $O(N^2)$、按需 Copy-on-Unescape。
  - 跨线程/协程错误用 `std::exception_ptr`；DLL/C 回调禁穿透 C++ 异常，`catch (...)` 仅顶层/`exception_ptr`/C 边界兜底并 `report_unhandled_failure`（禁吞取消/停机）；关键多步变更行 **Prepare-Commit-Cancel** 强保证，不可回滚状态机失败置毒至 `reset()`/断连；可能分配或外抛的函数禁盲标 `noexcept`（`[except.terminate]`）；异步结果（如 `run_blocking`）区分「已完成」与「业务成功」。

## 4. C++ 工程、构建与模块演进

- **拆合与头文件编译税**：一文件一内聚职责，不设行数阈值（巨文件与碎片壳同罪）；承载多套独立状态机/依赖集或常规改动跨无关区时按职责拆完整类型族，常同改零散文件合并，两 `.cpp` 复用才下沉内部头；未经允许不改公开契约，拆合改名一次迁净符号/调用方/测试/文档/构建清单。**严控公开头与高扇出内部头体量**：纯非模板实现优先下沉 `.cpp`，轻量配置/基础类型头禁拉入重型模板或无关子系统头；已有 `detail::*_state` 时平台/第三方句柄留原状态块（不为单字段再套 Pimpl）；`unique_ptr` 独占前置声明类型时，触发删除器的特殊成员放可见完整类型的 `.cpp`。
- **防火墙、ODR 与构建**：公开头单层放 `include/ruvia/*.h`（跨库私有放根 `internal/` 属 `ruvia::detail` 且确有跨库复用），无 PCH 独立自包含并最小 `#include`，第三方 C 头（`nghttp2`/`ngtcp2`/`nghttp3`/`libpq`/`mysql`/`hiredis`）下沉 `src/`；`src/pch.h` 仅加速库内 `.cpp`，`.inl` 自包含；头内禁匿名命名空间。非模板头定义标 `inline`/`constexpr`，`.cpp` 私有入匿名命名空间（协程夹具例外见 [STYLE.md](STYLE.md)）；影响公开布局/模板/`inline` 的宏由 CMake `PUBLIC` 导出（`[basic.def.odr]`）；公开宏统一 `RUVIA_`、`__VA_OPT__` 与 `::ruvia::`。CMake 禁 `GLOB`，`RUVIA_ENABLE_*` 的源码、安装头、宏守卫与依赖同源裁剪（未启用不安装对应头），`ruvia_find_package` 与 `ruviaConfig.cmake` 同源生成；静态库控制器经 `ruvia_link_controllers` 防剥离；评估改动须说明下游重编译影响，不承诺跨版本/开关 ABI 稳定。
- **跨平台零警告与 C 边界**：兼容 Linux（GCC/Clang，glibc/musl）与 Windows x64（MSVC `/utf-8` `/Zc:preprocessor` `/permissive-`）；`(std::max)` 防宏污染，ASCII 转换先转 `unsigned char`；`-Wall -Wextra -Wpedantic`（GCC `-Wshadow=local`）与 MSVC `/W4` 在 `-Werror` 及 CI Release LTO/LTCG 零警告，禁大范围 `#pragma` 压制；平台差异在实现内消化。`memcpy`/`memcmp`/`string_view(const char*)` 零长须非空指针，C 句柄立即 RAII 接管，系统调用失败紧邻读 `errno`/`WSAGetLastError()`/`GetLastError()` 转 `error_code`；只收零结尾的 C API 复用 `c_str()` 或边界拷贝，嵌入 NUL 在首次接收外部文本时拒绝（`[string.view.access]`）。

## 5. 安全、协议与数据访问契约

- **HTTP 线格式与多路复用**：严守现行 RFC（HTTP 9110–9114、QUIC 9000、TLS 1.3 9846）及勘误，区分 MUST/SHOULD/MAY 与收发/代理义务，借鉴 Pingora。HTTP/1.x 强绑 `Host` 至 `target.authority_`、拒裸 `LF`、`chunked` 消费终止零块、`Upgrade`+`100-continue` 先发 `100`、客户端交换与请求存储解耦、非 `HEAD` `205` 消费分帧无正文、无定长 `HEAD` 省 `Content-Length`；传输解压逆序零暂存并限层数与块上限（Zstd 8 MiB 窗口），应用编码弱化强 `ETag` 合 `Vary`，`Range` 单遍归并（多段遇编码回退完整），`Set-Cookie` 按 `(name, domain, path, partitioned)` 原地去重。HTTP/2 `DATA` 先预留再扣窗、丢弃归还、移流待清债务（`take_window_debt`），内置 `PING/SETTINGS`、Rapid-Reset 净差（CVE-2023-44487）、畸形/空闲流防洪与双缓冲入站账本；HPACK 由 `nghttp2` 维护（拒收仍解完当前块保动态表同步、异常置毒至 `reset()`、敏感头 `never-indexed`）；HTTP/3 与 QUIC 经公开 QUIC TLS 原语驱动 Retry/无状态重置/迁移与 0-RTT 防重放（非安全方法拒早期数据），共享终止与信用回收；WebSocket/SSE/Capsule 共用 `websocket_session` 与 `duplex_byte_transport`，读写心跳关闭单向互斥（写于完整消息边界轮询控制帧，`permessage-deflate` 禁单帧压缩绕过字典更新），出错协同唤醒排空，`CONNECT-UDP` 强制 `Capsule-Protocol: ?1` 零缓冲跳过未知 Capsule。
- **Web、安全与代理**：歧义输入 Fail-Closed（拒无根路径、点段逃逸、空字节、二次编码及非 `http(s)`；失配 origin 返 `421`；跨源重定向剥凭据、非目标 Cookie 与无正文请求体）；严分 `nullopt` 与非法配置，缓存键隔离资源/表示/协议/身份；转发头仅可信代理下右向左取首不可信跳，Auto-HTTPS 308 标 `Cache-Control: private`，CORS 拒多值 `Origin` 补 `Vary`。TLS 强检 SAN（禁 CN 与降级）、限连接记录数（RFC 9846 §5.5）、轮换擦除 Ticket 密钥；合法 UTF-8（Windows 严格宽化与 `FormatMessageW`）、日志脱敏、凭据常量时间比对。静态文件构造期校验 `device/inode/mtime`，驱动复用已验证句柄（小文件写出前二次校验，阻塞池复制独立 `fd`）。`final` 中间件三态 `next` single-shot，`use_at` 归一化完整段匹配，`controller`/中间件/`use_worker_state` 保持 per-worker；HSTS 限 `https`，`session` commit 轮换 ID，流式/升级提交后下游异常重抛断连；未捕获异常限流归并经 `report_unhandled_failure` 上报，阻塞池满返 `503`。
- **Model、ORM 与数据访问**：Model 必填/可选/可空/默认/清空正交；ORM 与直接查询独立且结果递归拥有，分页关联经根主键子查询复用外层 `WITH`。**严禁持 DB 事务或锁等远程网络 I/O**；建连前异步预解析（PG 平行 `host/hostaddr`），MariaDB 含参走 `MYSQL_STMT` 二进制（禁 `LOCAL INFILE`、释 >64 KiB 宽列缓冲），PG 与无参二次命中 prepare 并代际 LRU 淘汰且 `PQflush` 同步 `PQconsumeInput` 防死锁；事务独占连接禁读写查询缓存，流式四出口精确归还一次，迁移单语句只追加；Redis 常规池流水线与阻塞池隔离、ORM Lua 写前校验；`RUVIAQC` 八元组 SHA-256 保类型编码按形状分键失效（取消/停机立即上抛）。

## 6. 验证、测试准入与交付

| 验证维度 | 规范与门槛 |
| :--- | :--- |
| **本地构建与 E2E** | 复用根 `build/`（禁本地 LTO），`cmake --build build --config Debug -j <cores>` 过单测与 E2E；DB/Redis 用例需启用对应 `RUVIA_ENABLE_*` 并在真实后端运行 |
| **Sanitizer 分配器** | 启用 ASan/TSan 时对最终测试/可执行目标开 `RUVIA_CORE_USE_SYSTEM_ALLOCATOR=ON`（[doc/README.md](doc/README.md)），避与静态 `mimalloc` 冲突 |
| **公开头独立编译** | 变更安装头用下游可见 target 在无 PCH 独立 C++20 TU 单编，覆盖功能开关组合 |
| **临时产物** | 禁占 `/tmp`（防 OOM），临时文件统一放根 `build/` 并于验证后即清 |
| **格式与 CI 门槛** | LF 行尾，源码过 `clang-format --dry-run --Werror`（[STYLE.md](STYLE.md)）；仅 CI 开 LTO，Musl 与 MSVC `Release` + `-Werror` 全过（[build.yml](.github/workflows/build.yml)） |
| **文档与性能** | 纯文档只做文档校验；性能须专用机同条件交错实测，微基准不代端到端吞吐 |

本地单测（按测试程序注册 CTest，见 [tests/CMakeLists.txt](tests/CMakeLists.txt)）：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DRUVIA_BUILD_TESTS=ON
cmake --build build --config Debug --target ruvia_core_unit_tests --parallel
GTEST_FILTER='Ruvia.*' ctest --test-dir build -C Debug -R '^ruvia_core_unit_tests$' --no-tests=error --output-on-failure
```

### 测试准入

仅经公开 API 断言可观察契约，确定且内存隔离，同契约只在所属最低层留一处（枚举仅对应独立分支或 RFC 条款各留一例）；未列入下表禁增。**明令禁止**：内部实现、源码文本、单纯转发/接线、mock 回声、同义反复、偶然默认值、仅断言不抛或长度增长、跨层/跨文件重复及固定可变细节类型断言（精确 `decltype`、`is_trivially_copyable`、偶然重载可构造性）。

| 允许类别 | 范围与门槛 |
| :--- | :--- |
| **协议单测**（`ruvia-http`） | RFC 边界、状态转换、错误语义、线面配额、置毒与 `reset()`、借用期限 |
| **运行时单测**（`ruvia-core`） | 调度、取消、超时、所有权交接；生命周期改动覆成功、异常、取消与内存回收 |
| **驱动 E2E**（`ruvia-web`） | 真实 socket/TLS/QUIC 集成：每驱动 1 端到端用例加特有故障，不复测协议细则 |
| **真实后端**（`ruvia-db`） | SQL、迁移与 Redis 在真实后端验证（含回滚）；方言不同路径才分测 |
| **缺陷回归** | 先复现后验证，以公开 API 回归固定 |
| **编译期契约断言** | 限已文档化契约：借用拒临时、删右值访问、结果禁赋值、`task` 大小、路由签名、规定 `noexcept` |
| **专用进程测试** | 单例宿主隔离、分配失败置毒、安装包查找等无法共享二进制场景 |

- **交付**：单一事实、表文精炼、正文不复述；Git 用仓库账户与简短英文提交，每轮验证后仅提交推送本任务改动（禁强推或擅动 Tag/Release），推送后不等待 CI（未取结果标“CI 未核对”）。
