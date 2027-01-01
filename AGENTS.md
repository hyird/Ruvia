# AGENTS.md

- 默认中文沟通与文档，路径、命令、代码与标识符保留原文。
- 改前查 `git status` 保现场，禁回退或夹带无关改动。
- 可推导时直接执行，仅实质性歧义提问。

## 1. 核心架构与设计

- **优先级与少即是多**
  - 优先级：**正确性与并发安全 > 长期可维护性 > 实测性能**。
  - **架构收敛与 API 简化**：以减少调用者要理解的概念、隐式行为和重复实现为目标，不以代码行数为指标。不得为缩短调用链隐藏所有权、生命周期、错误或协议边界。
  - 显式装配优于隐式注册，组合优于继承。标准类型能完整表达契约时直接使用；需要约束合法状态或区分易混语义时使用强类型。
  - **保持业务 API 稳定**：新增公开入口前先判断现有原语能否组合满足需求。避免仅为风格偏好破坏调用方式；确需破坏性变更时，说明原因与迁移方式，同步迁移仓内调用、示例和文档。
  - **单一职责原则**：每个模块、类型或函数只承担一项职责。按变更原因划分边界，将因同一原因变化的逻辑放在一起，将独立变化的逻辑分开。
  - 至少两处真实复用才抽象，优先值语义与具体类型。
  - 禁无不变量透传壳、预设扩展点、伪异步/伪事务及为假设扩展抽虚接口。
  - 同类能力共用唯一主链，禁平行分叉与兼容开关。
  - **统一入口，逐项语义由值承载**：同一批数据中可逐项变化的来源、策略或属性随值表达，用明确的操作名区分意图（如响应头 `append()` 生成、`forward()` 原样转发），不拆成平行参数、容器或布尔开关。保留输入顺序与各项校验规则；不同输入形式优先通过借用视图接入同一主链，不强制调用者构造中间容器。
- **三库严格单向分层**（公开符号扁平置于 `namespace ruvia`，底层原语全量公开可组合，禁上层语义渗入下层）
  - `ruvia::http`：纯 Sans-I/O 协议与值计划；公开仅依赖 `tl::expected`，零 `core`/Asio/时钟/OpenSSL/mimalloc。
  - `ruvia::core`：协程、事件循环、通道、租约、`blocking_pool` 与 `mimalloc`；零协议/Web 语义。
  - `ruvia::web`：路由、驱动、统一 `RUVIA_MODEL`/JSON/Form/Schema、Session/JWT、客户端、OpenSSL 3.0+ TLS/QUIC，以及按编译期开关同源裁剪的可选 SQL/ORM/Redis 数据能力（`RUVIA_ENABLE_MARIADB`/`RUVIA_ENABLE_POSTGRESQL`/`RUVIA_ENABLE_REDIS`，推导 `RUVIA_ENABLE_DATABASE`）；驱动 `http` 复用 `core`，出站 HTTP 客户端与数据能力经 `host.install(...)` 挂载；未启用数据开关时零 DB/Redis 依赖与宏。
- **宿主、路由装配与声明式模型**
  - `application`（`ruvia::app()`）为唯一进程单例，除此外禁非 `const` 全局或跨 TU 可变静态状态。
  - 独立宿主（`http_server`/`http_server_group`/`test_app`/`router`）与 `application` 经 CRTP（`dispatch_configuration`）共用配置，共享 `compiled_route_plan` 与 `capability_host` 能力挂载。
  - **路由与控制器彻底分离**：路由经 `ruvia::routes` / `route_group` 在 `host.routes(fn)` 中集中声明（全宿主共用唯一主链）；控制器为普通 `final` 可默认构造类（不继承框架基类、不用路由宏、无 `main()` 前静态注册副作用、普通静态库链接即可），框架按 `(host, worker, Controller)` 唯一实例化。
  - 模型、SQL 实体/投影与 Redis 实体统一经 `RUVIA_MODEL` 声明（叠加 `RUVIA_DB_TABLE`/`RUVIA_REDIS_PREFIX`/`RUVIA_REDIS_INDEX` 及列/关系选项），枚举经 `RUVIA_ENUM` 声明，禁废模型声明宏或平行实体体系。
- **三阶段前移**
  - 编译期：静态校验与 Schema/SQL 生成。
  - 启动期：原子校验、路由编译、预分配并封存只读（运行态改配置抛 `std::logic_error`）。
  - 运行期：动态索引后台建不可变快照，无锁切换。
- **异步与内存模型**
  - **生命周期正确优先，避免不必要的拷贝**：只读且能保证借用期间对象存活、视图有效、访问安全时优先借用；转移所有权时优先移动，返回局部值时保留拷贝消除机会。跨挂起点、排队或异步留存时，若无法保证借用有效至最后一次访问，须持有所有权；无法转移或需要独立快照时再拷贝。
  - Share-Nothing 单线程连接亲和 Worker + 单指针冷协程 `ruvia::task<T>`（`sizeof == sizeof(void*)`）+ `task_group`/`capability_scope` + `stop_group` + `blocking_pool`。
  - 两阶段启动（`start()` 绑端 → `serve()` 接入），直接断连停机（无排空）。
  - 静态 `mimalloc` 全局接管（关 Asio 小块与帧缓存），**禁 `pmr`/Arena/`mi_heap_t`/空闲块池及隐式 `thread_local` 池**。
  - 入站留存入单连接 + Worker 两级预算（超限 `bad_alloc` → `503`），外部声明长度受上界约束按到达几何扩容。

## 2. 并发、安全与工程红线

- **协程与锁**
  - 仅真异步挂起返 `task<T>`，禁无意义 `co_return co_await` 与依赖 HALO。
  - 成员协程不延 `*this` 寿命，可留存冷任务须拥有化或绑 `capability_scope`。
  - 逃逸 lambda 禁默认捕获 `[&]`/`[=]`。
  - 并发子任务经 `task_group` 退出前 `co_await join()`，**禁析构阻塞 Worker**。
  - **线程互斥锁须在可能挂起的 `co_await` 前释放**，锁内禁回调、移动与析构。
  - `await_suspend` 交接后禁访等待物、禁抛、禁返 `false`。
  - Worker 局部等待资源归属绑定 Worker，跨线程唤醒仅入队完成节点。
  - **等待必须有进展来源**：只在状态变化、资源释放或外部事件可能使等待条件成立时通知，唤醒后重检条件。`would_block` 本身不是进展；禁止等待者直接自唤醒或经其他协程互相催醒形成空转，禁用 `yield()` / `sleep()` 掩盖。
  - **关闭与取消须幂等**：在状态切换时发起关断，退场循环只等待未完成操作结束，不重复发起关断。覆盖超时、取消及无进展时同一 Worker 上其他任务仍能运行的场景。
- **所有权与连接**
  - `shared_ptr` 仅限跨异步共享状态、不可变快照与可插拔存储。
  - **超时、取消、I/O 异常或半关闭还租前必立即关断淘汰连接**。
- **协议、安全与数据**
  - HTTP/1/2/3、QUIC、TLS 1.3、WebSocket/SSE/Capsule 严守现行 RFC，歧义输入 Fail-Closed。
  - 转发头仅可信代理下解析，TLS 强检 SAN（禁 CN 与降级），凭据常量时间比对，阻塞池满返 `503`。
  - **严禁持 DB 事务或锁等待远程网络 I/O**。
  - 事务独占连接且禁读写查询缓存，缓存失效在释放槽位后执行。
  - 流式查询各出口精确归还连接一次，Redis 流水线池与阻塞池隔离。
- **工程与构建**
  - 公开头单层放 `include/ruvia/*.h`，跨库私有头放归属库 `include/ruvia/detail/*.h`（属 `ruvia::detail`，禁建顶层 `internal/` 目录），单库私有头放各自 `src/`；无 PCH 独立自包含且最小 `#include`。
  - 第三方 C 头仅在 `src/` 包含，纯非模板实现下沉 `.cpp`。
  - 影响公开布局/模板/`inline` 的宏由 CMake `PUBLIC` 导出，公开宏统一 `RUVIA_`、`__VA_OPT__` 与 `::ruvia::`。
  - 依赖与编译选项由 `vcpkg` 与仓库 CMake 统一管理，禁 `FetchContent`、`GLOB`、`gmock`、`gtest_discover_tests`。
  - `RUVIA_ENABLE_*` 同源裁剪，不承诺跨版本或开关 ABI 稳定。
  - Linux（glibc/musl）与 Windows x64（MSVC）在 `-Werror` 及 Release LTO/LTCG 零警告，禁大范围 `#pragma` 压制。

## 3. C++20 契约、错误分流与验证交付

- **C++20 与契约**
  - 锁定 **C++20**（不用 C++23/26），禁 Modules、编译器扩展、虚继承、业务 `dynamic_cast`、VLA/`alloca`。
  - 禁 `<regex>`、库内 `<iostream>`、`reinterpret_cast` 类型双关、污染 `namespace std`（标准定制点除外）、依赖 `[[no_unique_address]]` 在 MSVC 缩 `sizeof`。
  - 默认 `final` 值类型，编译期 `concept` + CRTP，封闭结果 `std::variant`，纯虚接口仅限存储插件（`session_store`/`db_query_cache_store`）。
  - 外部输入与配置在信任/启动边界单检一次固化强类型或不变量，内部主链直信前置条件。
- **错误分流**
  - 正常进度/缺席：返回值或状态枚举。
  - 外部输入与远端故障：按契约返回值（`optional`/`tl::expected`/variant）或带类型错误（不吞 `std::bad_alloc`）。
  - 异步 I/O 与测试夹具须先检查 `tl::expected` 再取值；禁对未检查的结果直接 `.value()`、解引用或访问 `.error()`，非致命断言不替代分支。必须成功的 HTTP 操作在测试中复用 `check_client` / `unwrap_client`，保留原始错误码与上下文。
  - `expected<optional<T>, E>` 区分数据、正常 EOF 与读取失败；仅在明确预期的路径按错误码处理取消、超时或断连，失败后不再写入或 `finish()`。其余错误须传播或使测试失败，禁统一当作 EOF 或屏蔽日志。
  - 程序/配置违约与分配失败：抛异常。
  - 破坏已启动异步生命期契约：`std::terminate()`。
  - C/DLL 边界禁穿透异常，不可回滚状态机失败置毒至 `reset()`/断连，可能分配或外抛的函数禁盲标 `noexcept`。
- **验证**
  - 复用根 `build/`（禁本地 LTO），Debug 跑单测与 E2E，DB/Redis 用例在真实后端运行。
  - ASan/TSan 对最终测试目标开 `RUVIA_CORE_USE_SYSTEM_ALLOCATOR=ON`。
  - 改公开头须无 PCH 独立 C++20 单编。
  - 临时文件禁占 `/tmp`，放根 `build/` 并即清；审查报告不写入源码树。
  - LF 行尾并过 `clang-format --dry-run --Werror`，仅 CI 开 LTO，满足全平台 `Release` + `-Werror`。
  - 纯文档只做文档校验；性能结论须专用机同条件交错实测。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DRUVIA_BUILD_TESTS=ON
cmake --build build --config Debug --target ruvia_core_unit_tests --parallel
GTEST_FILTER='Ruvia.*' ctest --test-dir build -C Debug -R '^ruvia_core_unit_tests$' --no-tests=error --output-on-failure
```

- **测试准入**
  - 仅经公开 API 断言可观察契约，确定且内存隔离，同契约只在最低层留一处。
  - 禁测内部实现、源码文本、单纯转发、mock 回声、同义反复、偶然默认值、仅断言不抛/长度增长、跨层重复及易变实现细节。
  - 仅允许：协议单测（`ruvia-http`）、运行时单测（`ruvia-core`）、驱动 E2E 与真实数据后端（`ruvia-web`）、公开 API 缺陷回归、已文档化编译期契约断言、专用进程测试。
- **交付**
  - Git 用仓库账户与简短英文提交，每轮验证后仅提交推送本任务改动（禁强推或擅动 Tag/Release）。
  - 推送后不等待 CI（未取结果标“CI 未核对”）。
