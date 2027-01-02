# Ruvia 公开 API 契约规范

完整声明见安装头。具体用法和例外见 [Core](ruvia-core.md)、[HTTP](ruvia-http.md)、[Web](ruvia-web.md)；代码风格见 [STYLE.md](../STYLE.md)。

## 1. 公开边界、单向分层与编译契约

| 维度 | 契约保证 |
| --- | --- |
| 公开入口 | `PUBLIC_HEADERS` 安装的 `include/ruvia/*.h`。不要依赖 `detail`、`RUVIA_DETAIL_*` 或 `src/` 实现。符号位于 `ruvia`，含 `http_status`、`websocket_close_status` 等常量域。 |
| 编译 | 链接对应 target 后，每个头可独立用 C++20 编译，不依赖 PCH，不暴露第三方 C 头。Windows 支持未定义 `NOMINMAX` 且先包含 `<winsock2.h>`、`<windows.h>`。 |
| 分层 | `http` 纯 Sans-I/O，公开依赖仅 `tl::expected`，不依赖时钟或运行时。`core` 提供运行时，不含协议。`web` 组合两者与 OpenSSL，通过 `host.install(...)` 挂载可选数据能力；未启用时无对应依赖和宏。可移植 SQL/ORM 与 [PostgreSQL 方言](ruvia-web.md#api-db-pg-h) 编译期隔离。 |
| ABI | 版本、编译器、构建类型或 `RUVIA_ENABLE_*` 变化后重新编译全部下游目标。 |

## 2. 契约明界与边界单检

- **编译期**：用类型、概念和删除重载约束借用、选项、整数和 ORM 列。`RUVIA_LIFETIMEBOUND` 只辅助诊断，不延长寿命。
- **外部输入**：在入口校验一次。[受检整数](ruvia-http.md#api-checked-integer-h) 构造失败抛 `std::invalid_argument`，`try_from_value` 不抛，失败返回 `nullopt`。文本可用 `try_parse`；[decimal](ruvia-web.md#api-model-scalars-h) 提供 `from_scaled` / `try_from_scaled`。受检值不隐式转回标量。
- **配置**：宿主在配置或启动时校验并封存。之后修改抛 `std::logic_error`，明确支持运行期更新的接口除外。可缺省项用 `optional`；按字段判断 `0` 或空列表是否合法，非法值不能当成缺省、关闭或放行。
- **内部调用**：信任类型约束、已解析消息和已封存配置。不重复校验，不捕获无法处理的异常，不另设平行的 `try_*`、`unchecked_*` 或独立校验层。

## 3. 所有权、借用期限、集合传参与移动后状态契约

### 3.1 字节、文本与容器取值命名契约

视图失效前须用完或复制数据。以下是命名约定，并非每个类型都提供全部操作。

| 操作 | 所有权 |
| --- | --- |
| `bytes()`、`text()`、`view()` | 左值借用 `byte_view` 或 `std::string_view`，文本不保证以 NUL 结尾；可缺席时用 `optional`。 |
| `take_bytes()`、`take_text()`、模型或 JSON 的 `take_string()` | 右值取出自有容器。表示匹配时可移动，转换时可能复制或分配，例如 `outbound_bytes` 从字节取文本。 |
| `clone()` | 独立深拷贝，不代表类型可直接复制。 |
| `unique_header(name)` 等唯一查找 | 区分 `absent`、`found`、`repeated`。 |

### 3.2 集合与切片形参三分契约

| 调用期寿命特征 | 标准形参类型 | 契约与编译期防线 |
| --- | --- | --- |
| **同步消费、不留存**（如监听列表） | [`argument_list<T>`](ruvia-http.md#api-borrowed-text-h) | 可接收花括号列表和兼容的连续容器、视图；被调方只在调用期间借用。 |
| **在选项中留存借用** | [`borrowed_text`](ruvia-http.md#api-borrowed-text-h) / [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h) | 拒绝直接从临时拥有容器构造，`borrowed_span` 也拒绝 `initializer_list`；底层存储须活到消费接口最后一次读取。已包装成视图的临时存储不会被类型系统自动保活。 |
| **返回冷任务前已拥有化的切片**（如 SQL 参数） | `std::span<const T>`；一些入口删除 `std::initializer_list<T>` 重载 | 调用点可以在文档明确同步复制或编码时释放原始参数；仅看见 `span` 不能推导复制时机。 |

### 3.3 移动后状态与一次性消费

移后对象可析构，支持赋值时可重赋值。不要假定它为空或继续使用一定会抛异常。`take_*()` 只按接口约定提取内容，不等于移动整个对象。独占句柄通常转移能力；`http_executor` 没有移动构造，`std::move(exec)` 构造新句柄仍是复制。

## 4. 协程、冷等待物与作用域生命期契约

**`task<T>`** 只占一个指针，调用时不执行协程体。只能等待右值：`co_await std::move(t)`。非 `void` 的 `await_resume()` 标记 `[[nodiscard]]`。移动或销毁已启动但未完成的任务，或在其他 Worker 线程销毁仍挂在活跃 `capability_scope` 上的冷任务，都会触发 `std::terminate()`。

**实参与宿主分别保活**。文件响应的 `file()`、`static_file()`、`send_file()`、`send_static_file()` 在调用时接管选项，静态文件还固定目录快照，但任务仍绑定请求。左值限定不能保证宿主跨挂起存活。只有明确绑定 `capability_scope` 的入口享有作用域清理保证；域失效后启动已撤销任务抛 `std::logic_error`。

**[Core 冷等待物](ruvia-core.md#22-惰性任务与冷操作)**（如 [`value_or_task`](ruvia-core.md#api-value-or-task-h)、定时、汇合和租约等待）：

- 只能尝试启动一次。亲和错误不消耗通知、槽位或汇合权，但不可重试原等待物。重复等待或等待移后源抛 `std::logic_error`。
- 仅在尝试前可移动；`asio_completion_awaiter` 和 [`async_event::wait_operation`](ruvia-core.md#api-async-event-h) 始终不可移动。均禁用一元 `operator&`。
- 从实际挂起到进入 `await_resume()` 前，销毁等待物触发 `std::terminate()`。通知入队、续体派发都不等于已观察结果。

**[槽位租约](ruvia-core.md#api-pool-lease-h)** 只能移动。`slot()` 下标没有归还权；在绑定 Worker 析构或 `release()` 才归还。调度器须比等待物和租约活得久。

## 5. Worker 亲和、单车道并发与回调契约

Worker 共享配置和不可变快照，不共享事件循环、连接、控制器、中间件实例或局部连接池。句柄有效、仍接受投递、`worker.is_current()` 是三个不同条件。可复制不代表可跨线程；只使用明确支持的跨线程入口。

- **阻塞工作**交给 [`blocking_pool`](ruvia-core.md#api-blocking-pool-h)。工作项自有输入，不访问 `context` 或 Worker 局部对象。
- **并发限制**按接口判断。`db_transaction` 串行；`redis_subscription` 在同一 Worker 可一读一写。后者启动读取协程时占用读车道，`websocket::send_borrowed(websocket_message)` 则在返回前就保留读车道。
- **回调归属**：[`function_ref`](ruvia-core.md#api-function-ref-h) 同步借用，[`move_only_function`](ruvia-core.md#api-move-only-function-h) 独占留存。能否为空、跨 Worker 工厂是否复制由入口决定。
- **回调线程**：已请求停止时，`stop_token::register_callback()` 在返回前同步调用，否则可由请求停止的线程调用。Worker 停机观察者由发起停机的线程分阶段通知。
- **取消**不保证在途回调已退出。按入口确认调用次数、重入限制和解绑后排队通知的处置。`noexcept` 停止回调不得抛异常。

## 6. 四级错误分流、超时取消与失败原子性契约

### 6.1 四级错误与报告时机

| 情形 | 报告方式 |
| --- | --- |
| 正常推进、缺席或结束（含背压、EOF、`WATCH` 冲突） | 状态、`decode_step`、`nullopt` 或 `bool`，不用异常。 |
| 输入错误或远端故障 | 依接口返回 `optional`、`expected`、HTTP 错误响应或抛有类型的异常。 |
| 配置、句柄、亲和、并发违约或资源失败 | 抛 `invalid_argument`、`logic_error`、`out_of_range` 或 `bad_alloc` 等。Web 入站缓冲超限可转为 `503`。 |
| 无法安全撤回的异步生命期违约 | 仅在类型明确规定时触发 `std::terminate()`，见第 4 节。 |

同步校验在调用点报错，协程体或等待物启动校验在等待时报告。仅凭返回 `task<T>` 无法判断。

数据库和 Redis 执行失败抛 `db_error` / `redis_error`（`std::system_error`）；转换失败抛 `conversion_error`（`std::runtime_error`）。`try_as<T>()` 用 `expected` 报告转换失败，不保证 `noexcept`。

### 6.2 超时截止期、协同取消与连接淘汰契约

- 无活动超时看实际进展；绝对截止期限制全程。`db_executor::in_transaction` 等共享截止期的操作逐步扣减预算。保存点失败后的回滚与取消见 [Web 手册](ruvia-web.md)。
- 协议状态不明、I/O 未结算或已断开的连接不可归池。尚未读写时的取消和可单独退役的多路复用流，按各接口处理。
- 持有数据库事务或槽位时，不等待外部 HTTP、Redis、RPC 等 I/O；事务内不得重入同别名的外层 `db_executor`。仅池执行器提供 `with_cache(...)`。释放或关闭槽位后再使远程缓存失效，包括隐式 DDL 提交和结果未知的 `COMMIT`。

### 6.3 失败原子性与状态机置毒恢复

只有明确承诺强异常保证的操作（如 `editable_http_headers::transact()`）才可依赖失败回滚。可恢复的流错误不等于连接失败。状态机置毒后停止使用，按接口 `reset()` 或关闭连接。

## 7. 声明式宏、宿主配置与文档完备性契约

- 配置用 `add_*` / `append_*` 追加、`set_*` 覆盖、`clear_*` / `disable_*` 清空或禁用。不要借用临时宿主。
- `application`、`http_server`、`http_server_group` 用 `append_listener`、`set_listeners`、`clear_listeners` 管理监听。HTTP 和 HTTPS 默认按路由分发，混合服务共用 `https_.dispatch_`。未命中默认 `404`。请求流须选 `http_dispatch::request_stream`，原始连接选 `connection_service`；缺少回调抛 `std::invalid_argument`，不自动切换。
- 上述宿主与 `test_app`、`router` 共享[路由配置](ruvia-web.md#api-dispatch-configuration-h)。唯一装配入口 `host.controller<T>()` 同步调用 `T::routes`，正常返回才发布本批路由。多个模块在宿主上逐个注册，不转调其他控制器的 `routes`，不在 `main()` 前注册。`clear_routes()` 清空所有路由声明。
- [控制器](ruvia-web.md#api-routes-h) `T` 须为可默认构造的 `final` 类，只公开 `static void routes(ruvia::routes&)`。HTTP、流式响应及升级路由只绑定本类私有非静态成员 `&T::方法名`。编译期要求成员函数指针；注册时若所属类不是 `T`，抛 `std::invalid_argument`。同一宿主同一 Worker 上的这些路由共享一个 `T` 实例。
- 按值注册的中间件须满足 `std::copy_constructible`。请求流和原始连接绕过路由、中间件、限流与回退，不影响 Worker 状态和已安装能力。
- 除 `router` 外均支持静态根、`install(...)` 与[能力快照](ruvia-web.md#api-worker-capability-h)读写。只有 `router` 和 `test_app` 可用 `bind_client` 借用同 Worker 客户端。独立宿主在 `start` 开始执行并封存配置后或请求停止后拒绝修改。`shutdown` 等待会话、托管能力和静态根刷新任务退出，不停止调用方循环。外部发布者由调用方刷新。
- `RUVIA_MODEL(...);` 和 `RUVIA_ENUM(...);` 的分号由调用方书写。SQL 实体、投影和 Redis 实体都用 `RUVIA_MODEL` 声明。

手册按头记录前置条件、校验时机、借用和移动、亲和与并发、回调及错误分支。签名以安装头为准，不从通用规则推断复杂度或异常保证。
