# Ruvia 公开 API 契约规范

本文件是 Ruvia 三库（`ruvia::core`、`ruvia::http`、`ruvia::web`）跨模块共享的**公开 API 契约单一事实来源**。任何公开接口的设计、实现、调用与审查均须遵守本契约；各头文件的具体签名与类型特有规则维护在对应 Target 手册（[ruvia-core.md](ruvia-core.md)、[ruvia-http.md](ruvia-http.md)、[ruvia-web.md](ruvia-web.md)），代码排版、Include 组序、错误返回形状与命名拼写见 [`../STYLE.md`](../STYLE.md)，跨文件不重复维护同一规则。

---

## 1. 公开边界、单向分层与编译契约

| 维度 | 契约保证 |
| --- | --- |
| **公开范围** | 各组件 `src/sources.cmake` 功能组中以 `PUBLIC_HEADERS` 声明且安装的顶层头文件（`include/ruvia/*.h`）定义公开入口；`include/ruvia/detail/*.h`、`detail` 声明、`RUVIA_DETAIL_*` 宏与 `src/` 头不属于公开契约。安装头可用 `detail` 实现模板或表达约束；调用方不应显式命名或依赖这些实现符号。 |
| **命名空间** | 公开 C++ 符号位于 `ruvia`，包括 `ruvia::http_status`、`ruvia::websocket_close_status` 等常量域。 |
| **独立无 PCH 自包含** | 已安装头须能在独立 C++20 翻译单元中通过所属的 `ruvia::<component>` target 编译，不依赖 PCH 或调用方先包含其他头。Windows 的安装包检查另外在未定义 `NOMINMAX` 时先包含 `<winsock2.h>` 和 `<windows.h>`，检验 `min`/`max` 宏兼容。公开头不向下游引入协议、压缩、TLS 或数据库的第三方 C 头。 |
| **三库严格单向分层** | `ruvia::http` 纯 Sans-I/O 协议与值计划（公开仅依赖 `tl::expected`，零 `core`/Asio/时钟/OpenSSL/mimalloc）；`ruvia::core` 纯协程/事件循环/同步/阻塞卸载（零协议/Web 语义）；`ruvia::web` 驱动 `http` + `core` + OpenSSL，并按编译期开关同源包含可选 SQL/ORM/Redis 数据特性（仅经 `host.install(...)` 挂载，未启用开关时零 DB/Redis 依赖与宏；可移植 SQL/ORM 头与 [`"ruvia/db_pg_*.h"`](ruvia-web.md#api-db-pg-h) 执行真编译期方言隔离）。 |
| **重编译与 ABI 边界** | 提供源码级契约，不承诺跨版本、跨编译器、跨构建类型或跨功能开关（`RUVIA_ENABLE_*`）的二进制 ABI 兼容；升级或更改构建开关后须重新编译全部下游目标。 |

---

## 2. 契约明界与边界单检

Ruvia 遵循 **Parse, don't validate（三阶段前移，信任边界单次校验）**——外部输入与配置在入口单次校验定型，内部主链按契约直信类型与前置条件不变量：

1. **第一阶段：编译期定界（能编译期排除的绝不拖到运行期）**
   - 借用防悬垂、强类型选项、整数取值域约束、ORM 列可写性和类型匹配，在能静态判断时用类型、概念和删除重载表达。`RUVIA_LIFETIMEBOUND` 供编译器诊断，不保活对象，也不替代调用方对借用期限的管理。
   - **禁止**为编译期类型约束或 `= delete` 已排除的调用形态再编写运行时死分支校验。
2. **第二阶段：信任边界与启动期单次原子校验**
   - **受检值区分本地构造与外部解析**：[`checked_integer`](ruvia-http.md#api-checked-integer-h) 构造时拒绝非法值并抛 `std::invalid_argument`，`try_from_value(...)` 则返回 `std::nullopt` 且不抛。文本类型按其头文件提供 `try_parse(...)` 等入口；含多个输入表示的类型可以有各自的入口，例如 [`decimal`](ruvia-web.md#api-model-scalars-h) 的 `from_scaled(...)` / `try_from_scaled(...)`。受检数值不隐式退化为原始标量；显式取值方式见各类型。
   - **启动期配置封存**：宿主在配置入口或启动时校验并封存相应配置；修改已封存的启动期配置抛 `std::logic_error`。明确提供的运行期更新接口不受此限制。
   - **区分未配置与非法值**：用 `std::optional<T>` 表示确实允许缺省的选项。`0`、空列表等是否有效，由字段契约决定；不得将已判定为非法的输入静默解释为关闭、放行或回退默认值。
3. **第三阶段：内部主链与热路径零重复校验（反过度校验红线）**
   - **禁止层层重复防御**：值一旦进入受检强类型、已解析消息头或已封存配置，接收该强类型的下游与内部主链**直接信任其不变量**，严禁重复判空、重复验界、重复扫描 UTF-8/token 语法或套无恢复能力的 `try`/`catch`。
   - **禁止过度设计校验抽象**：非信任边界 API **严禁**增设平行 `try_*` + 抛错版 + `unchecked_*` 多入口分叉，**严禁**脱离具体类型不变量单独包装 `*_validator` 策略类、预检器壳或层层回调式校验钩子。

---

## 3. 所有权、借用期限、集合传参与移动后状态契约

### 3.1 字节、文本与容器取值命名契约

这些命名描述访问形态，不要求每个类型提供全部访问器。复杂度、异常说明和借用失效点以所属头文件的契约为准。

| 访问形态 | 统一命名与限定 | 返回类型与所有权契约 |
| --- | --- | --- |
| 只读字节借用 | `bytes() const&` | `byte_view`（`std::span<const std::byte>`）；不复制，不保活底层存储。 |
| 只读文本借用 | `text() const&`、`view() const&` | `std::string_view`；可缺席的文本借用用 `std::optional` 包装。视图不保证末尾 `'\0'`。对依赖宿主存储的访问器，使用左值宿主并遵守其失效规则。 |
| 右值字节接管 | `take_bytes() &&` | 返回拥有型字节容器。表示匹配时可移出原有缓冲；转换存储表示时可能复制、分配。 |
| 右值文本接管 | `take_text() &&`；模型/JSON 的相应接口可为 `take_string() &&` | 返回拥有型文本；例如 `outbound_bytes` 从字节存储取文本时会复制，从文本存储取文本时走 `std::string` 移动。 |
| 显式深拷贝 | `clone() const` | 对明确提供 `clone()` 的类型获取独立副本；是否也支持直接拷贝由类型决定。 |
| 唯一键查找 | 如 `unique_header(name)` | `unique_lookup_result<T>` 区分 `absent`、`found`、`repeated`；其他查找接口不必具有这一语义。 |

借用有效期取决于实际所有者；所有者析构或操作使底层存储失效后不能使用旧视图。结果留存前，应先保活所有者或复制数据。

### 3.2 集合与切片形参三分契约

| 调用期寿命特征 | 标准形参类型 | 契约与编译期防线 |
| --- | --- | --- |
| **同步消费、不留存**（如监听列表） | [`argument_list<T>`](ruvia-http.md#api-borrowed-text-h) | 可接收花括号列表和兼容的连续容器、视图；被调方只在调用期间借用。 |
| **在选项中留存借用** | [`borrowed_text`](ruvia-http.md#api-borrowed-text-h) / [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h) | 拒绝直接从临时拥有容器构造，`borrowed_span` 也拒绝 `initializer_list`；底层存储须活到消费接口最后一次读取。已包装成视图的临时存储不会被类型系统自动保活。 |
| **返回冷任务前已拥有化的切片**（如 SQL 参数） | `std::span<const T>`；一些入口删除 `std::initializer_list<T>` 重载 | 调用点可以在文档明确同步复制或编码时释放原始参数；仅看见 `span` 不能推导复制时机。 |

### 3.3 移动后状态与一次性消费

移动后对象至少可安全析构，若支持赋值亦可重赋值。除非类型明确保证空状态，不要假定移后对象为空，也不要假定所有操作统一抛 `std::logic_error`。一次性 `take_*()` 与移动整个对象是不同操作，按各自契约使用。

独占操作或会话句柄通常转移能力；判空接口、误用错误和报错时点见所属手册。`http_executor` 则是可拷贝执行句柄，没有独立的移动构造；`std::move(exec)` 用于构造另一句柄时不会让原句柄变空。

---

## 4. 协程、冷等待物与作用域生命期契约

1. **单指针惰性协程 `task<T>`**：
   - `sizeof(task<T>) == sizeof(void*)`；调用协程函数不执行函数体。只允许对任务右值使用 `co_await`；具名任务用 `co_await std::move(t)`。非 `void` 的 `await_resume()` 标记 `[[nodiscard]]`，供编译器诊断。
   - 已启动且未完成的任务不得由调用方移动或销毁。仍链入活跃 `capability_scope` 的冷任务也不得在非绑定 Worker 线程销毁。这些生命期违约触发 `std::terminate()`。
2. **冷任务的输入与宿主寿命**：
   - 分别核对**实参**是否在返回前被复制、编码或接管，以及任务是否仍**借用宿主**。例如 `buffered_context_response::file()` / `static_file()` 与 `stream_context_response::send_file()` / `send_static_file()` 在调用时拥有化选项，静态文件入口还固定不可变目录索引快照；两者仍绑定请求作用域。
   - 只在入口明确使用 `capability_scope` 时依赖该域的收尾保证；域失效后启动已撤销的冷任务会抛 `std::logic_error`。左值限定不能保证宿主跨挂起存活。在途操作何时必须完成、哪些误用会终止进程，见具体宿主或等待物的契约。
3. **Core 冷操作等待物**（如 [`value_or_task<T>`](ruvia-core.md#api-value-or-task-h)、`sleep_operation`、作用域 `join_operation`、`pool_lease_acquire_operation` 和 `asio_completion_awaiter`）：
   - 只有一次启动机会。即使因 Worker 亲和错误而失败，也不能重试同一等待物；失败不消费宿主的待决通知、租约槽位或汇合权。重复等待或等待移后源抛 `std::logic_error`。
   - 可移动等待物仅在未尝试启动时可移动；`asio_completion_awaiter` 和 [`async_event::wait_operation`](ruvia-core.md#api-async-event-h) 不可移动。各等待物均删除一元 `operator&`。
   - 真正挂起后，直到进入 `await_resume()` 前都不得销毁等待物，否则触发 `std::terminate()`。通知入队或续体被派发均不代表结果已被观察。具体启动点和宿主寿命见 [Core 手册](ruvia-core.md#22-惰性任务与冷操作)。
4. **槽位租约**：`try_acquire()` 和 `co_await acquire()` 成功时交付只能移动的 [`pool_lease`](ruvia-core.md#api-pool-lease-h)。`slot()` 的下标不携带归还权；在绑定 Worker 上析构租约或显式 `release()` 归还。调度器须比等待物和租约都长寿。

---

## 5. Worker 亲和、单车道并发与回调契约

1. **Share-Nothing Worker 亲和**：
   - 同构 Worker 可以共享配置和不可变快照，但各自拥有事件循环和 Worker 局部状态；连接、控制器、中间件实例与所属连接池遵守其 Worker 亲和。跨线程只使用明确支持的句柄、投递和取消入口。
   - 区分句柄有效性、Worker 是否仍准入以及 `worker.is_current()`。亲和检查可能在同步调用点，也可能在冷任务启动时；作用域的销毁要求见 [Core 手册](ruvia-core.md)，不从句柄是否可拷贝推导。
   - **阻塞卸载隔离**：不要在 Worker 上同步执行阻塞 I/O 或耗时计算；需要卸载时用 [`blocking_pool`](ruvia-core.md#api-blocking-pool-h)，工作项拥有自己的输入，不访问 `context` 或其他 Worker 局部对象。
2. **独占会话与流单车道（Single-Lane）并发契约**：
   - 某些会话串行执行所有操作（如 `db_transaction`），另一些允许同一 Worker 上一读一写（如 `redis_subscription`）。车道可能在同步入口保留，也可能在启动冷任务时取得：`websocket::send_borrowed(websocket_message)` 在返回前保留读车道，而 Redis 订阅读取在协程启动后取得读车道。按具体接口约定避免重叠，并区分调用点与等待时报告的错误。
3. **回调三要素契约**：
   - 每个公开回调入口由所属头手册明确声明三项契约：
     1. **持有者与所有权**：同步借用回调可用 [`function_ref<Sig>`](ruvia-core.md#api-function-ref-h)；独占留存回调用 [`move_only_function<Sig>`](ruvia-core.md#api-move-only-function-h)。是否允许空回调由入口决定；跨 Worker 工厂可按宿主要求拷贝。
     2. **执行上下文**：区分调用线程、停止线程和绑定 Worker。`stop_token::register_callback()` 若发现已请求停止，会在注册返回前同步调用；否则可在请求停止的线程执行。Worker 停机观察者在发起 Worker 停机的线程按约定阶段通知。
     3. **次数、解绑与异常**：说明是一次性回调还是持续订阅、解绑如何处理已排队通知，以及是否允许重入。`noexcept` 停止回调不得抛异常；取消请求本身不代表在途回调已退出。

---

## 6. 四级错误分流、超时取消与失败原子性契约

### 6.1 四级错误与报告时机

| 层级 | 适用场景 | 契约表达 |
| --- | --- | --- |
| **1. 正常推进 / 业务缺席 / 流结束** | 需更多输入、发送背压、流读取正常 EOF、首行未命中、乐观锁 `WATCH` 冲突 | 状态枚举 / `decode_step`、`std::nullopt`、`bool`（绝不用异常表达正常分支） |
| **2. 外部输入或远端故障** | 线面格式、配额、DNS/TCP/TLS、数据库或 Redis 命令失败 | 具体 API 可用 `optional`、`expected`、HTTP 错误响应或有类型的异常；不能由所属组件推断采用哪一种。DB/Redis 执行失败用 `db_error` / `redis_error`（派生自 `std::system_error`）；字段或回复转换失败用 `conversion_error`（派生自 `std::runtime_error`）。提供 `try_as<T>()` 的提取入口用 `expected` 报告转换失败，不保证 `noexcept`。 |
| **3. 程序违约与资源失败** | 非法配置、过期句柄、亲和违约、同车道重叠、内存分配失败 | 入口按契约抛异常，如 `std::invalid_argument`、`std::logic_error`、`std::out_of_range` 或 `std::bad_alloc`。同步前置校验在调用点报错；协程体或等待物启动校验在等待时报告，不能只凭返回 `task<T>` 推断。Web 入站缓冲超限在其 HTTP 边界可结算为 `503`。 |
| **4. 不可安全撤回的异步生命期违约** | 如销毁已启动未完成的 `task`、真挂起且尚未 `await_resume()` 的 Core 等待物 | 当所属类型明确规定无法安全继续时，调用 `std::terminate()`；不要将此规则外推到普通过期引用或所有异步宿主。 |

### 6.2 超时截止期、协同取消与连接淘汰契约

- **无活动超时与绝对截止期**：无活动超时按实际进展计量；绝对截止期限制整个操作，即使操作仍有进展。由多步组成的调用若承诺共享截止期（如 `db_executor::in_transaction`），其各步使用剩余预算，不为每一步重新计时。保存点失败后的回滚与取消预算见 [Web/数据手册](ruvia-web.md)。
- **连接归还要求**：不能将协议状态不确定、仍有未结算 I/O 或已断开的物理连接作为可复用连接归还。区分 I/O 已开始后的失败、尚未读写的取消，以及可在不关闭整个连接的情况下独立退役的多路复用流。
- **严禁持 DB 事务或槽位等待远程网络 I/O**：`db_transaction` 存活期内严禁等待外部远程 I/O（HTTP、Redis、RPC）或重入同一数据库别名的外层 `db_executor`；仅池执行器提供 `with_cache(...)`，事务、事务选项视图和流水线不提供结果缓存入口；所有远程查询缓存失效（含隐式 DDL 提交与结果未知 `COMMIT`）一律在释放或关闭 DB 池槽位之后执行。

### 6.3 失败原子性与状态机置毒恢复

- **失败原子性**：若接口承诺强异常保证，先完成可失败的校验与分配，再提交；例如 `editable_http_headers::transact()`。不要从类型或操作名称推断所有修改都有同样的回滚保证。
- **不可回滚协议状态**：`http2_connection`、`http3_connection` 及流式编解码器的错误要按流和连接区分。只在 API 明确标记状态机失败或置毒后停止继续使用；按接口约定 `reset()` 或关闭连接。可恢复的流级错误不等同于整条连接失败。

---

## 7. 声明式宏、宿主配置与文档完备性契约

1. **宿主链式配置唯一主链**：
   - 留存配置的链式 setter 遵循各宿主声明的值类别限制；不要在临时宿主上建立借用。宿主配置区分追加（`add_*` / `append_*`）、覆盖（`set_*`）与清空或禁用（`clear_*` / `disable_*`）。
   - 三种监听宿主（`application`、`http_server`、`http_server_group`）用 `.append_listener(cfg)` 追加暂存监听、`.set_listeners(argument_list)` 整表替换、`.clear_listeners()` 清空。`http_service` / `https_service` 的 `dispatch_` 是 `http_dispatch`，默认 `routes`，混合服务两端共用 `https_.dispatch_`。未注册或清空路由仍走未命中处理，默认 404。使用 `request_stream_` 必须显式选 `http_dispatch::request_stream`；原始连接另选 `connection_service`。缺少所需回调抛 `std::invalid_argument`，不切换分发方式。
   - 上述三种宿主、`test_app` 和 `router` 均公开继承 [`dispatch_configuration<自身>`](ruvia-web.md#api-dispatch-configuration-h)，用 `routes(fn)` / `clear_routes()` 装配或清空路由并共享路由编译计划，共用中间件、Worker 状态、全局与前缀回退、限流和静态根发布者。控制器为普通 `final` 可默认构造类，按 `(host, worker, Controller)` 唯一实例化。按值注册中间件要求 `std::copy_constructible`。显式请求流和原始连接绕过宿主路由、中间件、限流与回退；Worker 状态和已安装能力不以启用路由为前提。
   - 除 `router` 外，四种宿主都接受静态根配置，支持 `install(...)` 安装[能力目录](ruvia-web.md#api-worker-capability-h)变更及 `capabilities() const` / `try_set_capabilities(...)` 快照读写。仅 `router` / `test_app` 可用 `bind_client(client, alias)` 借用同 Worker 客户端。独立宿主在 `start` 冷任务开始执行并封存配置后或请求停止后拒绝配置；`shutdown` 等待会话、托管能力及静态根刷新任务退役，不停止调用方的循环。外部发布者由调用方刷新。
2. **声明式宏尾随分号与命名卫生**：
   - 类型级声明宏 `RUVIA_MODEL(...);` 与 `RUVIA_ENUM(...);` 展开末尾均不自带分号，**调用点统一在末尾书写 `;`**（`-Wpedantic -Wextra-semi` 零警告）。SQL 实体（`RUVIA_DB_TABLE`）、SQL 投影与 Redis 实体（`RUVIA_REDIS_PREFIX` / `RUVIA_REDIS_INDEX`）均统一声明于 `RUVIA_MODEL`。
3. **Target 手册逐头契约完备性要求**：
   - 三份 Target 手册按头维护。以安装头的声明为准；手册补足声明不能表达的前置条件、校验时机、借用期限、移后可用操作、Worker 亲和、并发车道、回调和错误分支。不要从本文件的通用形状推导某个接口的精确签名、复杂度或异常保证。
