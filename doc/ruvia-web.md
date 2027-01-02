# `ruvia::web` 应用开发指南

从[最短接入](#web-quickstart)开始，或按任务查找下列章节。函数签名、重载和字段默认值见各节源码；通用规则见[公开 API 契约](api-contract.md)，构建与示例见 [README](README.md)。

## 目录

- [1. 定位、Target 与公开头](#web-overview)
- [2. 最短接入](#web-quickstart)
- [3. 生命周期、线程与错误模型](#web-lifecycle)
- [4. 应用与 Worker 运行时](#web-runtime)
- [5. 服务器、监听与 TLS](#web-server)
- [6. 路由与控制器](#web-routing)
- [7. 请求上下文、响应与 HTTP 错误](#web-context)
- [8. 中间件、安全、限流与会话](#web-middleware)
- [9. 请求流、流式响应、WebSocket 与隧道](#web-streaming)
- [10. 静态文件](#web-static)
- [11. 出站客户端与异步 DNS 解析](#web-client)
- [12. 声明式模型、JSON/Form 编解码、校验与请求绑定](#web-model)
- [13. JWT](#web-jwt)
- [14. 内存测试门面](#web-testing)
- [15. 密码学原语与签名 Cookie](#web-crypto)
- [16. 可选数据特性总览与宿主集成](#web-data)
- [17. 数据层共享基础契约](#db-data-common)
- [18. SQL 数据库、迁移、SQL 构建、缓存与 PostgreSQL 方言](#db-database)
- [19. 关系型 ORM](#db-orm)
- [20. Redis、RediSearch ORM 与 Redis Session](#db-redis)

<a id="web-overview"></a>

## 1. 定位、Target 与公开头

`ruvia::web` 在 [`ruvia::core`](ruvia-core.md) 的事件循环上驱动 [`ruvia::http`](ruvia-http.md) 协议引擎。应用、独立宿主、客户端与可选数据层共用一个 target，公开符号位于 `ruvia`。 `detail` 和 `RUVIA_DETAIL_*` 不属于公开接口。

<a id="web-cmake"></a>

### 1.1 CMake target 与条件编译

```cmake
find_package(ruvia REQUIRED COMPONENTS web)
target_link_libraries(my_service PRIVATE ruvia::web)
```

Web 依赖 OpenSSL 3.0+；HTTP/3 另需 `ngtcp2` 和 `ngtcp2_crypto_ossl`。路由由 `host.controller<T>()` 显式装配，普通静态库无需特殊链接标志。

<a id="web-headers"></a>

### 1.2 查找公开头

安装集合由 `PUBLIC_HEADERS` 决定：[基础层](../ruvia-web/src/sources.cmake)、[SQL](../ruvia-web/src/sql/sources.cmake)、[Redis](../ruvia-web/src/redis/sources.cmake)。未启用的驱动不安装对应头，也不引入原生客户端依赖。参见[构建选项](README.md#21-cmake-选项与条件编译宏)与[数据集成](#web-data)。

<a id="web-quickstart"></a>

## 2. 最短接入

```cpp
#include "ruvia/app.h"
#include "ruvia/routes.h"

#include <exception>
#include <iostream>

class hello_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/hello/:name", &hello_controller::hello);
    }

private:
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context& c) {
        co_return ruvia::response::text(c.request().param("name").value_or("world"));
    }
};

int main() {
    try {
        ruvia::app()
            .controller<hello_controller>()
            .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8080}})
            .set_workers({.process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
```

- **路由与控制器**：控制器是可默认构造的 `final` 类，只公开 `static void routes(ruvia::routes&)`，在其中用 `&hello_controller::hello` 这样的成员函数指针绑定本类私有非静态成员。所有宿主都只用 `host.controller<T>()` 装配路由，见 [6.1](#api-routes-h)。
- **配置**：`ruvia::app()` 的 setter 只接受左值宿主并在停止态生效，`run()` 阻塞到 `request_stop()` 后全部 Worker 退役（[4.1](#api-app-h)）。
- **监听**：`listen_config` 的字段与 TLS / HTTP/3 监听见 [5.1](#api-http-server-h)。
- **完整示例**：[http_server.cpp](../examples/http_server.cpp)（路由组、中间件、错误处理器、请求上下文与流式响应）、[runtime_ops.cpp](../examples/runtime_ops.cpp)（`.env`、压缩、CORS、TLS、运维探针与回调）、[testing.cpp](../examples/testing.cpp)（内存测试）；全部示例索引见 [README.md](README.md)。

<a id="web-lifecycle"></a>

## 3. 生命周期、线程与错误模型

<a id="web-threading"></a>

### 3.1 Worker 隔离与连接亲和

```mermaid
flowchart LR
    listener["监听<br/>POSIX: 每 Worker 自行 accept，macOS 共享 TCP 队列<br/>Windows: 单 Acceptor 线程 SO_EXCLUSIVEADDRUSE 派发"]
    subgraph worker ["业务 Worker（独占事件循环）"]
        conn["连接全生命周期<br/>TCP / TLS / HTTP 解析 / 路由 / 协议定时器"]
        local["Worker 局部：控制器与中间件实例、worker_state、HTTP 客户端、DB / Redis 连接池"]
    end
    pool["进程级 blocking_pool"]
    listener --> conn
    conn --> local
    conn <-->|"run_blocking：仅传自有数据"| pool
```

- **跨 Worker 通信**：经 `web_worker_ref::post`（[4.3](#api-web-worker-h)）或 core 的 [`worker_ref`](ruvia-core.md#api-worker-ref-h)；只传独立所有权数据或不可变快照。
- **阻塞卸载**：阻塞或 CPU 密集工作经 `run_blocking(...)` 卸载到 Worker 所用的阻塞池（应用经 `application::set_blocking_pool()` 配置，独立宿主由调用方循环提供）；闭包必须按值 / 移动持有全部数据，严禁在池线程访问 `context` 或任何 Worker 局部对象。

<a id="web-host-lifetime"></a>

### 3.2 宿主、配置与数据后端生命周期

| 宿主 | 配置时机 | 运行与停止 | 归属 |
| --- | --- | --- | --- |
| `application`（`ruvia::app()`） | setter 仅在停止态调用，运行中调用抛 `std::logic_error`；监听器运行期增删经 `listener_controls` | `run()` = 启动 + 等待；`request_stop()` 任意线程安全，直接断连、无排空阶段；返回后可再次 `run()` | [4.1](#api-app-h) |
| `http_server` / `http_server_group` | `start` 冷任务执行并封存配置前，且未请求停止；单 Worker 宿主在所属 Worker 配置，组可在启动前配置。运行期可增删监听器 | `co_await start()`（组传 `caller`）在各 Worker 上装配资源并启动暂存服务；`request_stop()` 任意线程；`co_await shutdown()`（组传 `caller`）断连并等待会话、托管能力和后台任务退役 | [5.1](#api-http-server-h) |
| `db_client` / `redis_client`（可选数据特性） | 构造时绑定一个 core `worker_ref` | `connect()` 惰性单次启动；`request_stop()` 任意线程；`co_await shutdown()` 在绑定 Worker 上 join 全部操作 | [18.1](#api-db-executor-h) / [20.1](#api-redis-executor-h) |
| `test_app` | 首次 `dispatch()` 前 | 无 socket，内存内分发 | [14.1](#api-test-app-h) |
| `router` | 所属 Worker 上 `freeze()` 前 | 显式 `dispatch(stream)`，不管理监听器或客户端生命周期 | [6.3](#api-router-h) |

- **宿主异步入口返回 `task<T>`**：请求上下文、请求流、流式读写、WebSocket、HTTP 隧道、原始连接、`router::dispatch` 与出站客户端的宿主绑定异步操作统一通过 [`capability_scope::attach`](ruvia-core.md#api-capability-scope-h) 注册到宿主操作域，返回单指针 `task<T>` 并在宿主退役时汇合。

<a id="web-borrowing"></a>

### 3.3 请求、响应与协程的借用期

- **请求视图**：`c.request()` 的 header / query / cookie / param / body 视图借用请求存储，仅在当前请求内有效；流式读取的分片只到下一次 `read()` 前有效（[7.1](#api-context-h)、[9.2](#api-streaming-h)）。

- **响应体所有权**：`outbound_bytes` 构造即复制视图输入、接管精确 `std::string&&` / `std::vector<std::byte>&&`，或用 [`shared_bytes`](ruvia-http.md#api-outbound-bytes-h) 共享不可变缓存及其切片，不复制正文；`static_text` / `static_bytes` 只借用静态存储。
- **异步入口拥有化**：返回冷 `task` 的出站写入、文件响应与客户端请求在返回前取得输入所有权；调用方缓冲区可在 `co_await` 前释放。

- **请求取消**：`c.stop_token()` 观察 Worker 停止、业务期限到期、子请求取消与流式响应的客户端离开；`ruvia::db(c)`、`ruvia::redis(c)`、`ruvia::http(c)`、`c.run_blocking()`、`c.run_blocking_joined()`、`response_stream_writer::sleep()`、`c.response().file()` 与 `c.response().static_file()` 均自动绑定该令牌及宿主 `capability_scope`。显式操作令牌不替换宿主取消。取消是协作式的，不抢占 CPU 工作，也不强制销毁协程。
- **业务期限**：设置 `server_config::handler_timeout_` 后，中间件、处理器及其子请求共用一个绝对截止时间。经请求宿主取得的 HTTP、SQL、Redis 执行器和默认阻塞任务继承剩余时间，各自的操作和阶段超时只能收紧它。SSE 成功提交、WebSocket 或隧道握手成功后，新操作不再继承业务期限；已取得的执行器和已创建的操作保留各自的选项快照。

<a id="web-errors"></a>

### 3.4 错误模型

本地配置错误、句柄失效、跨 Worker 调用、同通道并发等在调用点同步抛异常，即使返回类型是 `task`、`expected` 或 `optional`。解析失败看返回值；远端错误看 `http_client_failure` 或 `std::error_code`（TCP、WebSocket、隧道、DNS）；[数据层](#db-scoped-task-contract)抛类型化异常。在途销毁独占宿主或乱序解绑请求状态会触发 `std::terminate()`。

`c.response().respond_error(...)` 或中间件/处理器抛出的异常按下表转换为响应，再交给匹配前缀最长的 `on_error` 处理器（无处理器时直接写默认 `application/problem+json` 错误体，格式见 [7.3](#api-http-error-h)）：

| 失败来源 | 响应状态 | `code` | 附加行为 |
| --- | --- | --- | --- |
| `http_error_view` / `http_error_value` / `request_bind_error` | 其 `status()` | 其 `code()` | 携带校验 issues 与 `accepted_codings_`（`c.response().respond_error()` / `ruvia::response::error()`） |
| `http_protocol_error`（[ruvia-http.md](ruvia-http.md#api-http-protocol-h)） | 其 `status()` | 其 `code()` | `detail` 为 `what()` |
| 请求内容编码不受支持 | `415` | `unsupported_content_coding` | 写 `Accept-Encoding` |
| 限流拒绝（[8.3](#api-rate-limiting-h)） | `429` | `too_many_requests` | 写限流响应头 |
| 入站缓冲预算超限（框架内部两级预算 `std::bad_alloc` 派生错误） | `503` | `inbound_buffer_limit` | 普通分配失败不归为预算超限 |
| `blocking_operation_rejected`（[ruvia-core.md](ruvia-core.md#api-blocking-pool-h)） | `503` | `blocking_pool_unavailable` | — |
| 其他任何异常 | `500` | `internal_error` | 不回显 `what()`；`c.exception()` 保留原异常；未配置 `on_error` 时经 `report_unhandled_failure` 上报 |

- **处理器自身失败**：`on_error` 处理器再抛上表中的已知异常时，按同一规则写默认错误体与相应协议首部（包括 `415` 的 `Accept-Encoding` 和 `429` 的限流首部），不上报未处理故障；入站请求取消直接传播。其他异常上报并写 `500 error_handler_failed`，不递归调用处理器。
- **已提交输出**：流式响应或协议升级一经提交，后续异常不再改写响应，连接被关闭。
- **启动失败**：`application::run()` 把首个失败重抛给调用方（规则见 [4.1](#api-app-h)），调用方用 `exception_text()`（[7.3](#api-http-error-h)）打印。
- **后台故障**：脱离请求的未捕获异常经 core 的 `report_unhandled_failure`（[ruvia-core.md](ruvia-core.md#api-failure-report-h)）带限流上报。

<a id="web-runtime"></a>

## 4. 应用与 Worker 运行时

<a id="api-app-h"></a>

### 4.1 `app.h`：应用单例与启动主链

源码：[`app.h`](../ruvia-web/include/ruvia/app.h)

- **单例**：`ruvia::app()` 返回进程唯一的 `application&`；类不可构造、复制，所有配置入口均为左值限定（`&`）。
- **路由装配**：停机态通过 `app().controller<T>()` 注册控制器（可多次调用组合模块，`clear_routes()` 清空），不依赖全局静态初始化器；启用路由监听时才编译路由计划并按 `(host, worker, Controller)` 构造每 Worker 独立控制器实例。只服务连接或请求流时不构造控制器。首次动态加入路由监听与启动时使用相同的路由规则和每 Worker 实例隔离。
- **两类配置**：普通 setter 与继承自 `dispatch_configuration<application>` 的分发配置只接受停机态应用，运行中调用抛 `std::logic_error`；继承自 `listener_controls` 的运行期监听控制（[`"ruvia/http_server.h"`](#api-http-server-h)）只接受运行中的应用。
- **`run()` = start + wait**：绑定并服务到 `request_stop()`，所有 worker 退役后返回；可在返回后再次 `run()`。首个准备/启动/worker 失败重抛给调用方（由调用方打印）；被它取代的后续失败写到 stderr，同类 worker 失败合并成一行并附计数。
- **停止即断连**：`request_stop()` 任意线程可调；无排空阶段——停止准入（取消待决 accept 与 QUIC 接收）→ 立即关闭全部连接（HTTP/1、HTTP/2、WebSocket、隧道不发最终响应、`GOAWAY` 或关闭握手；HTTP/3 发送 `CONNECTION_CLOSE(H3_NO_ERROR)`）→ 处理器观察到 `context::stop_token()` → 停止 worker I/O 后 join 后台操作。停机态发出的请求锁存到下次 `run()`，该次直接返回不服务；启动期间请求立即回滚启动。
- **TLS 凭据加载时机**：`append_listener()` / `set_listeners()` 只拥有配置不读文件；`run()` 在启动 worker 前加载并校验 TLS 凭据，失败从 `run()` 传播。若已在停机态请求停止，本次 `run()` 只执行停止钩子，暂存凭据和继承 socket 留到下次启动。替换已暂存的监听配置会清除其秘密并关闭任何未被消费的继承 socket。
- **失败与重试**：加载暂存监听失败时，不保留该批的部分结果，之前已加载且未被替换的监听仍有效。凭据材料和继承句柄不能重复消费，修正加载失败的配置后须重新提交。整批加载成功后，即使后续启动失败，也可以用已加载定义再次运行。

```cpp
#include "ruvia/app.h"

int main() {
    ruvia::app()
        .load_dotenv()
        .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8080}})
        .set_workers({
            .worker_count_ = 4,
            .process_signal_handlers_ = ruvia::process_signal_handler_policy::install,
        })
        .add_start_hook([] { /* worker 已就绪、开始接入前 */ })
        .run();
}
```

- **钩子顺序**：worker 能力就绪 → `worker_refs()` 句柄发布 → 启动钩子（`add_start_hook`，在 `run()` 调用线程）→ 开放 TCP 准入；停止时准入关闭、连接正在关闭 → 停止钩子（`add_stop_hook`）→ join 运行时。任一启动钩子失败或停止请求回滚启动，停止钩子仍运行。
- **信号**：默认 `external_owner` 不安装信号处理；`install` 让 `run()` 安装 `SIGINT`/`SIGTERM` 处理并调用 `request_stop()`。

- **回调整体替换**：`set_callbacks()` 每次替换整组 [`http_server_callbacks`](#api-http-server-h)，未列出的成员随之清除；旧集合在释放应用配置锁后析构，目标析构函数可调用 `request_stop()` 或查询应用状态。`clear_start_hooks()` / `clear_stop_hooks()` 同样在解锁后析构旧钩子。

- 示例：[`runtime_ops.cpp`](../examples/runtime_ops.cpp)、[`workers_blocking.cpp`](../examples/workers_blocking.cpp)。

#### 启动前检查

- `set_listeners` 原子替换，空列表、重复端点或校验失败抛 `std::invalid_argument`，保留原配置；清空用 `clear_listeners`。默认 `load_dotenv()` 读可执行文件旁的 `.env`。
- 启停钩子按注册顺序在 `run()` 线程执行，跨运行保留至显式清除。空钩子注册时抛 `std::invalid_argument`，捕获的引用须始终有效。`add_background_task` 在启动钩子成功后、TCP 准入前启动 Worker 任务；停机时宿主等待任务退出，任务应观察 `stop_token()`。
- `worker_queue_capacity_` 必须在 `[1, SIZE_MAX / 2]`。Windows acceptor 优先交给连接最少的 Worker，队列满则关闭并计入 `connections_refused_`。`worker_refs()` 只在就绪至 `run()` 返回之间非空；`worker_for` 未就绪时给无效句柄，整数键取模，字符串键用 [稳定哈希](ruvia-core.md#api-worker-ref-h)。
- [阻塞池](ruvia-core.md#api-blocking-pool-options-h)默认启用，容量溢出在配置时抛 `std::invalid_argument`。关闭后 `run_blocking` 报 `unavailable`，大于 `sync_bytes_` 的缓冲响应退回 identity（不接受则 406），文件响应在发头前返回 503（Windows 明文 TCP 大于 16 KiB 的单范围文件仍走 `TransmitFile`）。自动刷新文档根或注册非 IP 客户端会使 `run()` 失败；TLS 和数据库原生准备在相应异步操作中失败，不回退到同步执行。

<a id="api-env-h"></a>

### 4.2 `env.h`：`.env` 与环境变量

源码：[`env.h`](../ruvia-web/include/ruvia/env.h)

- **不可变快照与实例隔离**：`env` 内部持有不可变透明哈希快照（`O(1)` `string_view` 查找），只加载到自身实例，从不修改进程环境；可通过 `env::from_process()` / `env::load()` 在启动期捕获进程环境变量快照，运行期读取绝不调用非线程安全的 `std::getenv()`。`app().env()`、`c.env()`（[`worker_services_access`](#api-worker-services-h)）与独立实例使用同一契约。
- **原子加载**：文件完整解析后才替换快照；被拒绝的文件不改变任何变量。格式错误抛 `std::invalid_argument`，消息含 `<path>:<line>`。
- **路径与实例状态**：`load_dotenv()` 不接受内嵌 NUL 的路径，即使允许文件缺失也不会按截断路径打开文件。独立实例与 `application` 都不能向已移出状态的 `env` 加载文件。
- **视图寿命**：`get()` 返回的视图借用实例当前快照；成功调用 `load_dotenv()` / `load_process()` / `set()` 或移动赋值可能使之前的视图失效。并发读取前完成加载。

**文件格式**

- 空行与 `#` 开头行忽略；首行 UTF-8 BOM 剥离；允许 `export ` 前缀；变量名须匹配 `[A-Za-z_][A-Za-z0-9_]*`。
- 未加引号的值去首尾空白，行首或空白后的 `#` 起为注释；单引号值按字面保留。
- 双引号值只识别 `\n`、`\r`、`\t`、`\"`、`\\`；其他字符前的反斜杠与该字符一起保留（`"\q"` 得 `\q`，同 POSIX sh）。
- 引号闭合后只允许空白或 `#` 注释；不支持多行值与变量展开。
- 同一文件重复赋值同一名称视为重复变量名错误；`existing_variables_` 只裁决与先前加载的冲突。
- 值须为合法 UTF-8 且不得包含 `'\0'`；值不合法时拒绝整个文件，不改变已有变量。

**类型化读取**：`get<T>(name)` 对缺失项返回 `std::nullopt`，对存在但无法解析为 `T` 的项抛 `std::invalid_argument`。`value_or()` 只为缺失项提供默认值。支持以下类型，其他类型在编译期拒绝：

- `std::string_view` 保留原文；`bool` 接受 `1`/`0` 及 ASCII 大小写无关的 `true`/`yes`/`on`、`false`/`no`/`off`。
- 整型与浮点分别用 [`parse_integer` 和 `parse_finite_float<T>`](ruvia-http.md#api-decimal-text-h)，须完整消费，拒绝 `NaN`、`Inf` 等非有限值。
- 时长使用非负整数和单位，如 `500ms`、`30s`、`5m`、`2h`、`7d`。`std::chrono::milliseconds` 接受毫秒精度；`std::chrono::seconds` 要求能精确换算成整秒；`timeout_duration` 接受正的毫秒值。

```cpp
ruvia::env variables;
variables.load_dotenv("deploy/.env", {.missing_file_ = ruvia::dotenv_missing_file_policy::require});
const auto port = variables.get<std::uint16_t>("PORT").value_or(8080);
```

`.env` 默认保留已有变量并忽略缺失文件；`override` 允许覆盖，`require` 要求文件存在。文件不可读或必需文件缺失抛 `std::runtime_error`。忽略缺失文件不改变 `loaded()`。

`load_process()` 和 `set()` 默认覆盖。策略非法、键为空或含 `=`、键值含 NUL 或非法 UTF-8 时抛 `std::invalid_argument`。移走后按空快照读取，重新赋值前不能修改。

<a id="api-web-worker-h"></a>

### 4.3 `web_worker.h`：跨线程任务投递

源码：[`web_worker.h`](../ruvia-web/include/ruvia/web_worker.h)

- **句柄**：`web_worker_ref` 由 `application::worker_refs()` / `worker_for()` 返回，持有稳定终端端点；服务器关闭时端点关闭，持有句柄不会延长服务器或其 io_context 寿命。默认构造为空句柄。
- **入口校验**：`post`、`submit`、`call` 都在构造回调前固定目标端点；构造期间清空原句柄不改变投递目标。空函数指针或空函数包装器一律同步抛 `std::invalid_argument`，即使句柄为空也不例外。
- **投递**：`post(fn)` 从任意线程把 `task<void>(web_worker_context&)` 投到该 worker；返回 `web_worker_post_result`（即 [`post_result<task<void>(web_worker_context&)>`](ruvia-core.md#api-delivery-result-h)，状态 `post_status::accepted` / `queue_full` / `stopping`，被拒时交还可调用对象）。空句柄以 `stopping` 拒绝。
- **等待终态**：`submit(fn)` 复用 `post(fn)` 的队列和退回规则，接纳时交付 [`root_task<void>`](ruvia-core.md#api-root-task-h)。只允许在其他线程等待。作业和上下文销毁后才发布终态；异常由 `take_value()` 原样重抛，不使 Worker 失败，未观察的异常记入诊断。停机丢弃未启动作业时，`take_value()` 抛 `std::system_error`（`operation_canceled`）；运行中的作业仍通过上下文的停止令牌协作收束。
- **作业上下文**：每个作业获得 `web_worker_context`，可访问 worker、该 worker 的停止令牌与 [`worker_services_access`](#api-worker-services-h) 资源；执行器与客户端绑定本作业独立的操作寿命，不计入请求 I/O 指标。

```cpp
for (const auto& worker : ruvia::app().worker_refs()) {
    auto outcome = worker.post([](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        ++ctx.worker_state<worker_metrics>().counter_;
        co_return;
    });
}
```

`post` 接纳后最多执行一次；停机丢弃排队作业时不计入完成或失败，运行中异常逃逸则触发 `worker_runtime::fail`。需要接收异常时用 `submit` 或 `call`。

**`call(fn, operation_options = {})`**：创建冷任务，在等待它的 Worker 上接收 `fn(web_worker_context&) -> task<T>` 的结果（含 `void`）或异常。未启动即丢弃不投递。与 `post` / `submit` 共用目标队列，即使在同一 Worker 上也要预留槽位。队列满时不把回调移入目标作业；等待注册或作业构造失败时释放预留。调用方在排队期间停止等待，目标不再启动回调。已启动的作业和上下文由目标 Worker 持有至任务结束，业务异常交还调用方，不使 Worker 失败。超时、取消和拒绝的错误码见 [`call_on`](ruvia-core.md#api-task-combinators-h)。停止等待不会撤销已开始的工作，回调不得借用可能先结束的请求或栈帧。

<a id="api-worker-services-h"></a>

### 4.4 `worker_services.h`：Worker 级资源访问

源码：[`worker_services.h`](../ruvia-web/include/ruvia/worker_services.h)

请求、升级会话、Worker 作业和独立能力运行时通过 `worker_services()` 借用本地资源。只读宿主只给只读状态；宿主未绑定环境时 `env()` 为空。客户端与阻塞卸载受宿主操作寿命、停止令牌与业务截止期约束。

- **worker 状态**：`worker_state<T>()` 借用本 worker 的实例，绝不交给其他 worker；未注册类型抛 `std::logic_error`；只在左值宿主提供（右值重载 `= delete`）。配方注册见 [`dispatch_configuration::use_worker_state`](#api-dispatch-configuration-h)（独立 `router` / `test_app` 也支持借入已有对象的 `bind_worker_state`）。

**`blocking_cancellation`**：`run_blocking` / `run_blocking_joined` 的取消继承策略：`inherit`（默认，继承业务期限并合并宿主 `stop_token()` 与 `options.stop_token_`）与 `worker_only`（仅响应 Worker 停机和显式操作选项，不继承单请求取消或期限，适合共享后台缓存刷新）。`run_blocking_joined` 中已经开工的任务仍须等它执行结束。`application::disable_blocking_pool()` 时操作返回 `blocking_status::unavailable`，不提交可调用对象。

```cpp
auto result = co_await c.run_blocking([path = std::string(path)] { return read_report(path); },
    {.timeout_ = std::chrono::seconds(5)});
if (result.failed()) { /* 处理执行异常 */ }
else if (!result.ok()) { /* 按状态处理未交付结果 */ }
```

`type_key<T>()` 无需 RTTI。`run_blocking_joined` 在超时或取消后仍等已启动的工作退出；非法 `blocking_cancellation` 同步抛 `std::invalid_argument`。

<a id="api-worker-capability-h"></a>

### 4.5 `worker_capability.h`：可插拔 Worker 能力扩展契约

源码：[`worker_capability.h`](../ruvia-web/include/ruvia/worker_capability.h)

`worker_capability_catalog` 按类型保存每 Worker 的构造工厂，可独立使用，也可通过 `application`、`http_server`、`http_server_group` 或 `test_app` 的 `capabilities()` 取得可单独编辑的快照。`provide<T, Providers...>(factory)` 注册或替换 `T`；`Providers...` 是显式依赖，顺序即工厂参数顺序。`compile()` 在调用任何工厂前拒绝缺失依赖、自依赖与环（`std::invalid_argument`），生成不可变的 `worker_capability_plan`；同时就绪的能力按注册顺序启动。复制或继续修改目录不改变已编译的计划。

```cpp
struct counters final {
    std::size_t completed{};
    bool closed{};
    void close_now() noexcept { closed = true; }
};

struct reporter final {
    counters& source;
    std::size_t& result;
    void close_now() noexcept { result = source.completed; }
};

ruvia::task<void> run_on_worker(ruvia::worker_ref worker, std::size_t& result) {
    ruvia::worker_capability_catalog catalog;
    catalog.provide<reporter, counters>([&result](const ruvia::worker_capability_context&, counters& source) {
        return std::make_unique<reporter>(source, result);
    });
    catalog.provide<counters>([](const ruvia::worker_capability_context&) {
        return std::make_unique<counters>();
    });
    ruvia::worker_capability_runtime runtime(worker, catalog.compile());
    co_await runtime.start();
    ++runtime.client_registries().capability_registry<counters>()->completed;
    co_await runtime.stop();
}
```

- **工厂与寿命**：目录拥有工厂，工厂应可作为 `const` 调用，返回非空 `std::unique_ptr<T>`。工厂收到的 `const worker_capability_context&` 及其 `worker_` 引用均可由实例借用至析构结束。实例可借用上游 `Providers&...` 至自身汇合完成。构造阶段只建立实例，不启动异步工作；构造失败时按逆序析构已建实例。
- **启动与停机**：`T` 提供 `void close_now() noexcept`，可选 `task<void> connect()`、`task<void> join()`（需先退休操作域时用 `join_after_operations()`）。在所属 Worker 上 `co_await runtime.start()`，按依赖顺序建连；失败或启动中调用 `close_now()` 时立即关闭所有能力，逆序汇合后传播启动错误。正常 `close_now()` 立即中断没有依赖方的能力；`co_await runtime.stop()` 等本运行时的操作域退休，逆序关闭并汇合，上游直到所有依赖方汇合后才关闭。`start()` 和 `stop()` 不可重叠；成功启动后必须在析构前完成 `stop()`，业务异常出口也一样。多次完成后的 `stop()` 不重复汇合。
- **组合后端**：目录与宿主共用 `.install(ruvia::use_http_client(...))`、`.install(ruvia::use_http_client_worker(...))`、`.install(ruvia::use_db(...))`、`.install(ruvia::use_redis(...))`，同类别名替换保留注册位置。SQL 查询缓存引用的 Redis 别名必须在 `compile()` 时存在，注册先后不限。移除或替换最后一个 Redis 缓存配置后不再依赖 Redis。独立运行时启动后用 `ruvia::http(runtime[, alias])`、`ruvia::db(runtime)`、`ruvia::redis(runtime)`，与请求共用执行器及操作域契约。
- **原子发布**：把一组变更写在 `host.install([](ruvia::worker_capability_catalog& next) { ... })` 中。上述四种宿主在快照副本上调用目录安装器，成功才发布；独立 `catalog.install(...)` 也在异常时保留原目录。连续两次 `install` 分两次发布。写入冲突时会在新快照上重放，所以目录安装器须可作为 `const` 调用且没有外部副作用。不可重放时用 `auto old = host.capabilities(); auto next = old;`，修改 `next` 后检查 `host.try_set_capabilities(old, std::move(next))`。快照已被替换时返回 `false`，不覆盖新配置；超出[宿主配置期](#api-dispatch-configuration-h)读取或发布均抛 `std::logic_error`。见[成组注册示例](../examples/redis_core.cpp)。
- **宿主安装器**：能直接接受宿主引用的安装器优先且只调用一次，不自动回滚它执行的多项宿主操作。需要目录发布语义时，显式写出 `worker_capability_catalog&` 参数，不用通用的 `auto&`。
- **借用客户端**：`router` 和 `test_app` 用 `.install(ruvia::bind_client(client))` 借入默认客户端，或用 `.install(ruvia::bind_client(client, "api"))` 指定别名。安装前借用别名，安装时复制别名，不复制客户端。客户端必须属于同一 Worker，且在全部相关请求结束前保持可用。空别名、跨 Worker、同一类型重复绑定同一别名均抛 `std::invalid_argument`。请求和子请求先查借用的类型与别名，未命中再查宿主；不同类型可同名。

默认别名为 `default`。`bind_client` 只借用左值客户端，要求 `worker()` 不抛且返回 `const worker_ref&`，别名不能借临时字符串。`worker_capability_runtime` 必须活过 `start()` / `stop()`；`close_now()` 只请求关闭。就绪前或关闭后的注册表视图不再连接客户端。

`named_capability_index` 移动后，源索引不再保留默认别名。复制赋值若因分配失败而抛出异常，目标索引原有的别名和注册顺序不变。

<a id="api-log-h"></a>

### 4.6 `log.h`：结构化日志

源码：[`log.h`](../ruvia-web/include/ruvia/log.h)

`logger` 是可复制的线程安全句柄。`logger_options` 指定 `min_level_`（默认 `info`）、`category_` 和 `sink_`。副本和 `with_category()` 创建的子记录器共享输出回调与级别过滤器。

- `set_level()` 修改过滤级别，`level()` 与 `enabled(level)` 查询当前设置。`log(level, message, fields)` 和 `trace`、`debug`、`info`、`warn`、`error` 接受 `log_field` 键值对；`off` 禁用输出。
- 未设置 `sink_` 时向标准错误写入带 UTC 时间的整行记录。自定义 `log_sink` 同步调用，可重入；多个线程可同时进入，须自行同步可变数据。即使回调内替换最后一个记录器句柄，当前回调及其分类仍存活至返回。消息和字段由调用方保证在回调期间有效。分配和回调异常传回调用方。

<a id="web-server"></a>

## 5. 服务器、监听与 TLS

<a id="api-http-server-h"></a>

### 5.1 `http_server.h`：服务器配置、监听控制与独立宿主

源码：[server_config.h](../ruvia-web/include/ruvia/server_config.h)（服务策略）、[listen_config.h](../ruvia-web/include/ruvia/listen_config.h)（监听与统计）、[http_server.h](../ruvia-web/include/ruvia/http_server.h)（监听控制与独立宿主）。

- **一份服务器配置**：`server_config` 由每个宿主整体校验并向所有 worker 发布相同的规范化值；`std::optional` 字段为空只禁用该项策略。worker 调度不在其中（`application` 用 [`application_worker_config`](#api-app-h)，独立宿主运行在调用方循环上）。
- **一个监听描述**：`listen_config` 以 `service_` 选择明文 HTTP、HTTPS、HTTP 与 HTTPS 混合服务或原始连接。HTTP/3 只能附属 HTTPS。
- **一套运行期控制**：三种入站宿主共用 `listener_controls<host_type>`。`application` 与 `http_server_group` 显式接收 `caller`；单循环 `http_server` 绑定自身 `worker()`，提供不带 `caller` 的同名成员。
- **停止即断连**：三种宿主都没有排空模式；`request_stop()` 直接断开连接，“先移除监听 → 等待连接结束 → 关闭”需用 `remove_listener` + `wait_connections_closed` 组合。

**连接收尾行为（`server_config` 所有宿主共同生效）**

- **关闭延迟（lingering close，RFC 9112 §9.6）**：关闭 HTTP/1 的最终响应与以 `GOAWAY` 结束的 HTTP/2 会话：TLS 发 `close_notify`，TCP 关闭发送侧，读取并丢弃对端输入直到其结束，最多 2 s 与 4 MiB（固定产品上限），再关闭 TCP；期间仍计为活动连接，worker 停止会关闭它。
- **超时关闭**：等待请求的连接因空闲或请求头超时关闭时发送 TLS `close_notify`（RFC 9112 §9.8）；写超时、传输错误与 `application::request_stop()` 立即关闭。
- **HTTP/2 优雅结束（RFC 9113 §6.8）**：达到 `max_requests_per_connection_` 或连接超时触发时，先发 `GOAWAY` + `PING`，`PING` 往返或 1 s（取先到者）后发最终 `GOAWAY`；超时引发的排空在最终 `GOAWAY` 处结束会话并取消仍打开的流，仍阻塞的写在超时后 2 s 关闭。HTTP/3 以 shutdown-notice 与最终 `GOAWAY` 同样处理（RFC 9114 §5.2）。
- **Linux 发送提示**：最终的缓冲明文响应可与 `FIN` 共用最后一个 TCP 段；可复用、流式与 TLS 输出不使用此提示。

```cpp
ruvia::app()
    .set_server_config({
        .idle_timeout_ = std::chrono::seconds(30),
        .max_connections_per_worker_ = 4096,
        .compression_ = ruvia::compression_config{},
    })
    .use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{
        .allowed_origins_ = ruvia::cors_origins{}.exact("https://app.example.com"),
    })
    .append_listener({
        .address_ = "0.0.0.0",
        .service_ = ruvia::mixed_http_service{
            .http_port_ = 8080,
            .https_ = {
                .port_ = 8443,
                .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {
                    .identity_ = {.source_ = ruvia::tls_identity_files{
                        .certificate_chain_file_ = "certs/server.crt",
                        .private_key_file_ = "certs/server.key",
                    }}}}},
#if defined(RUVIA_ENABLE_HTTP3)
                .transport_ = ruvia::http3_service{.port_ = 8443},
#endif
            },
            .auto_https_redirect_ = true,
        },
    })
    .set_trusted_proxies({.cidrs_ = {"10.0.0.0/8"}});
```

- **压缩**：`compression_` 只编码文本类媒体类型（`text/*`、JSON、XML 及 `+json`/`+xml` 后缀、JavaScript、WebAssembly、SVG、图标、未压缩字体）；缺失或其他 `Content-Type`、类型名含 zip 容器的保持 identity。文件响应（`c.response().file()`、`c.response().static_file()`）请求时从不编码，GET 与 HEAD 描述同一表示；静态文件使用文档根自己的预压缩阈值并优先已有的预压缩旁路文件。声明了 `Content-Length` 的流式响应遵循与缓冲体相同的 `min_bytes_`/`max_bytes_` 规则。
- **已编码响应**：应用设置 `Content-Encoding` 后，框架保留原编码，按请求的 `Accept-Encoding` 判断是否可接受，并为可携带正文的响应补充 `Vary: Accept-Encoding`。固定表示、分段正文和关闭自动压缩时也适用。
- **范围与缓存验证**：`206` 和 `304` 不做动态压缩。即使省略完整表示的媒体类型或编码，框架仍将 `Accept-Encoding` 合并到 `Vary`，保留应用设置的其他选择字段（[RFC 9110 §15.3.7](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.3.7)、[§15.4.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.4.5)）。
- **CORS**：全框架唯一的 CORS 机制是 [`cors_middleware`](#web-cors-middleware)（`ruvia_runs_on_unmatched_requests = true`，通过 `host.use<cors_middleware>(...)` 或 `host.use_at<cors_middleware>(...)` 挂载，同时覆盖命中路由、404/405/501、自动 `OPTIONS` 与静态文件响应）；字段契约见 [`"ruvia/http_cors.h"`](ruvia-http.md#api-http-cors-h)。
- **共享端口**：`mixed_http_service::http_port_` 与 `https_.port_` 同号时共享一个物理 TCP 监听：首字节 `0x16` 选 TLS，其余选明文（连接分发亦然）；探测共用 TLS 握手期限，TLS 失败不回退明文。开启 `auto_https_redirect_` 时只有明文连接重定向。
- **HTTP/3**：需要 `RUVIA_ENABLE_HTTP3` 构建；UDP 端口可与 HTTPS 端口同号（UDP 与 TCP 端口独立）。HTTPS 监听的每个 HTTP/1.1、HTTP/2 响应自动带 `Alt-Svc: h3=":<port>"; ma=<alt_svc_max_age_>`，除非应用自设 `Alt-Svc`。
- **PROXY 协议**：明文 HTTP 或原始连接设置 `proxy_protocol_ = true`，HTTPS 或混合 HTTP 设置 `transport_ = ruvia::proxy_protocol{}`，要求每条 TCP 连接以 HAProxy PROXY v1/v2 头开始，缺失或非法头在 TLS/HTTP 前关闭连接，仅在只有可信前置代理可达该端口时启用。
- **热交接**：POSIX 上旧进程以 `duplicate_listener_sockets()` 复制句柄，经 exec 传给新进程的 `listen_config::inherited_sockets_`。
- 示例：[`runtime_ops.cpp`](../examples/runtime_ops.cpp)、[`realtime_tunnels.cpp`](../examples/realtime_tunnels.cpp)。

<a id="api-server-config-h"></a>

#### `compression_config`

- `min_bytes_`：小于此值的缓冲内存响应保持 identity；请求拒绝 identity（如 `"gzip, identity;q=0"`）时任意大小都编码，而不回 406
- `sync_bytes_`：在 worker 上同步编码的上限；更大的正文在启用阻塞池时卸载编码，否则保持 identity（拒绝 identity 则 406）

响应首部已有 `Content-Digest`、`Repr-Digest`、`Content-MD5` 或 `Digest`，或 `Trailer` 声明了这些字段或 `ETag` 时，跳过自动压缩。直接对流式头调用 `finish()` 时，传入的摘要或强 `ETag` 也会阻止自动压缩。若自动压缩已开始，之后才提供的原始摘要和强 `ETag` 不再适用，写出时会省略；其他合法尾字段仍按分帧规则发送。

#### `server_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `idle_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(75)` | 连接不活动：keep-alive 等待下一请求，以及处理器（缓冲或流式）既不读也不写的时间（流式时为两次写之间）。无流的 HTTP/2 连接从最后一个流结束起算空闲，不开流的帧与本端写入不续期，到期以 `GOAWAY` 排空。WebSocket 与隧道使用各自期限（`websocket_lifecycle_options`、`http_tunnel_route_config::idle_timeout_`，见 [第 9 章](#web-streaming)） |
| `connection_scan_interval_` | [`timeout_duration`](ruvia-core.md#api-timeout-duration-h) | `std::chrono::seconds(1)` | 连接超时检查周期；超时在到期后至多约两个周期内触发；无连接的 worker 停止扫描 |
| `request_header_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(10)` | 请求头不活动；也约束 HTTP/2 连接前言与 SETTINGS 到达前的阶段（与 `header_completion_timeout_` 一起） |
| `request_body_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 请求体不活动期限。HTTP/2、HTTP/3 从各流收到请求头时起算，只有该流收到非空正文 DATA 才续期。超时仅重置该流（HTTP/2 `RST_STREAM(CANCEL)`，HTTP/3 `H3_REQUEST_CANCELLED`），不影响连接与其他流 |
| `header_completion_timeout_` | `timeout_duration` | `std::chrono::seconds(30)` | 绝对阶段期限，进度不续期；覆盖 PROXY 头、TLS/QUIC 握手、请求头与 HTTP/2 前言，始终生效，无“未设置” |
| `body_completion_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(120)` | 请求体绝对完成期限，收到正文也不续期。HTTP/2、HTTP/3 从各流收到请求头时起算，超时处理同 `request_body_timeout_` |
| `write_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 写入不活动：缓冲响应、流式单次写、WebSocket/CONNECT 隧道写、HTTP/2 帧输出；TCP/TLS 仅按原生传输的实际写进度续期，不等待整个 `SSL_write` 完成，与读侧状态和心跳无关，对端不读即关闭。多路复用流等待流控超时重置该流。文件单次读取（含原生异步读与阻塞池回退）同受此限；等待文件打开超时按 503 `file_read_unavailable` 处理；已提交后中断连接或流 |
| `write_completion_timeout_` | `std::optional<timeout_duration>` | `std::chrono::minutes(5)` | 单次写操作的绝对期限：一个缓冲响应（头与全部内存正文，分段或分批写出不重置期限）、一次流式或升级写、一片文件正文（头后至多 64 KiB）、一次 HTTP/2/HTTP/3 传输写，或一次跨流控等待的 HTTP/2/HTTP/3 流写（以 `CANCEL`/`H3_REQUEST_CANCELLED` 重置该流）。默认值约合单次 64 MiB 写 220 KiB/s |
| `handler_timeout_` | `std::optional<timeout_duration>` | `{}` | 从进入业务链起算，含中间件前后段、处理器和普通流式回调，不随 I/O 进度续期。到期触发请求取消：HTTP/1 断连，HTTP/2、HTTP/3 仅重置当前流（`CANCEL` / `H3_REQUEST_CANCELLED`），`test_app` 返回 503 `handler_timeout`。成功提交 SSE、建立 WebSocket 或隧道后解除，原连接取消、写超时和会话活性策略仍生效 |
| `max_connections_per_worker_` | `std::optional<std::size_t>` | `1024` | 每 worker 连接上限；满时新连接接替空闲最久的连接（等待下一请求的 HTTP/1 keep-alive 或无流的 HTTP/2），其 socket 立即关闭，`active_connections_` 可因此暂时超限；无空闲连接时新 socket 在 TLS/协议探测前关闭并计入 `connections_refused_` |
| `max_requests_per_connection_` | `std::optional<std::size_t>` | `1000` | 每连接累计请求上限；HTTP/2 优雅排空，最终 `GOAWAY` 前已发出的流仍被服务（最多超出 128）；HTTP/3 同样先发 shutdown-notice 再发最终 `GOAWAY` |
| `max_buffered_body_bytes_` | `std::size_t` | `default_max_buffered_body_bytes`（[`"ruvia/http_protocol.h"`](ruvia-http.md#api-http-protocol-h)，16 MiB） | 缓冲请求体上限 |
| `max_inbound_buffer_bytes_per_worker_` | `std::size_t` | `256 * 1024 * 1024` | 每 worker 活动入站缓冲分配预算：缓冲与流式请求体、CONNECT 隧道读（含处理器仍持有的块）、等待读者的 HTTP/3 隧道数据报、WebSocket 会话；含容量与重分配重叠，不可禁用。超限分配抛 `std::bad_alloc`（未处理时回 503）；HTTP/2/HTTP/3 隧道未读字节超限被重置，数据报被丢弃 |
| `max_inbound_buffer_bytes_per_connection_` | `std::size_t` | `64 * 1024 * 1024` | 每连接同类预算 |
| `max_stream_body_bytes_` | `std::optional<std::size_t>` | `{}` | 流式请求体上限；空为不限 |
| `max_websocket_message_bytes_` | `std::size_t` | `default_max_websocket_message_bytes`（16 MiB） | WebSocket 消息上限 |
| `compression_` | `std::optional<compression_config>` | `{}` | 响应压缩；有值时也启用索引预压缩静态变体的协商 |
| `request_target_policy_` | `http_request_target_policy`（[`"ruvia/http_uri.h"`](ruvia-http.md#api-http-uri-h)） | `http_request_target_policy::strict_rfc3986` | 入站 HTTP/1、HTTP/2 与 HTTP/3 请求目标校验策略 |

#### `trusted_proxy_config`

- `cidrs_`：规则同 [`http_client_ip_options::trusted_proxies_`](ruvia-http.md#api-http-client-ip-h)；`127.0.0.0/8` 与 `::ffff:127.0.0.0/104` 对应同一映射网段
- `forwarding_headers_`：按优先级排列的转发头；为空时等价 `{"X-Forwarded-For", "Forwarded"}`
- `trust_x_forwarded_proto_`：仅当每个可信代理都清洗并追加匹配的 `X-Forwarded-For`/`X-Forwarded-Proto` 时开启

可信代理同时豁免 [TLS 421 检查](#api-tls-config-h)。客户端判定规则见 [`application::set_trusted_proxies`](#api-app-h)。

<a id="api-listen-config-h"></a>

#### Socket 句柄、继承 socket 与分发方式

**`listener_sockets`** —— 一个 `listen_config` 各服务已绑定的 socket。POSIX 上非空向量按 worker 顺序每 worker 一个描述符，macOS 的 TCP 描述符可共享接入队列；Windows 上为 acceptor 线程拥有的一个 socket。`http_` 与 `https_` 同端口时只有一组 TCP socket，放在 `https_` 中，`http_` 须为空。

**`http_dispatch`**

| 枚举值 | 说明 |
| --- | --- |
| `routes` | 默认值。`application`、`http_server`、`http_server_group` 均使用宿主的路由、中间件、控制器和未命中处理 |
| `request_stream` | 每个 HTTP 请求（HTTP/1.1、HTTP/2、HTTP/3）以 `request_stream` 交给 `http_server_callbacks::request_stream_`（[`"ruvia/request_stream.h"`](#api-request-stream-h)） |

**动态端口**：`bind_ephemeral_tcp_listener(address, worker_count, ipv6_only)` 默认绑定 `127.0.0.1`、一个 Worker，由系统选择端口。返回的 `ephemeral_tcp_listener` 只可移动，用 `port()` 获取端口。将 `std::move(bound).take_http_sockets()` 或 `std::move(bound).take_https_sockets()` 的结果交给 `listen_config::inherited_sockets_`，无需关闭后重新绑定。未转移的 socket 在持有者析构时关闭。

#### `listen_config`

每个声明配置一个绑定地址和一种服务。暂存时先规范化整批地址、端口、分派、TLS 来源与 ALPN，检查端点冲突，再核对继承句柄；不读取凭据文件。启动或动态新增时按计划加载凭据并绑定。POSIX 要求 `SO_REUSEADDR` + `SO_REUSEPORT`（无 `SO_REUSEPORT` 的平台启动失败），各 worker 独立绑定，唯独 macOS 上的 TCP 监听共享接入队列；Windows 上 acceptor 线程独占绑定（`SO_EXCLUSIVEADDRUSE`）。

- `address_`：数字 IPv4/IPv6 绑定地址；调用时规范化
- `ipv6_only_`：未设置保留系统默认；显式值仅接受 IPv6 地址，绑定前同时作用于 TCP 与 QUIC UDP；继承 socket 必须已具有相同值
- `service_`：下表四种服务的 `std::variant`。所有启用的端口都是 [`port_number`](ruvia-http.md#api-ip-address-h)，收窄前检查，必须非零

| `service_` 取值 | 配置与行为 |
| --- | --- |
| `http_service` | 明文 `port_`、`http_dispatch dispatch_`（默认 `http_dispatch::routes`）、`bool proxy_protocol_`（默认 `false`） |
| `https_service` | TLS `port_`、[`server_tls_config tls_`](#api-tls-config-h)、`http_dispatch dispatch_`（默认 `http_dispatch::routes`）和 `transport_`。后者是互斥的 `std::variant`：默认 `std::monostate` 表示直接接入 TCP，`proxy_protocol{}` 强制 PROXY 前缀，或在启用 HTTP/3 的构建中指定 `http3_service` |
| `mixed_http_service` | 明文 `http_port_` 与 `https_service https_` 两端共用 `https_.dispatch_` 和 PROXY 策略。仅此类型提供 `bool auto_https_redirect_`（默认 `false`）：开启后只有明文连接重定向到 `https_.port_`，TLS 和配对 HTTP/3 正常服务。两端口同号时共享一个监听，否则分别绑定 |
| `connection_service` | `port_`、`std::optional<connection_tls> tls_`、`bool proxy_protocol_`（默认 `false`）。不解析 HTTP，每个连接以字节流 [`server_connection`](#api-server-connection-h) 交给 `http_server_callbacks::connection_`。无 `tls_` 时只服务明文；有则 `port_` 为 TLS 端口，握手完成后才交给回调。没有 HTTP 分派、重定向或 HTTP/3 选项 |

- **HTTP 分派与迁移**：`dispatch_` 不再是可选值。原先传 `std::nullopt` 的位置应省略该字段或填入具体枚举值。要调用 `request_stream_`，须在相应服务上显式写 `.dispatch_ = ruvia::http_dispatch::request_stream`，只提供回调不会切换分派。原始连接使用 `connection_service`。加载服务时缺少所需的 `request_stream_` 或 `connection_`，抛 `std::invalid_argument`，不回退到其他分派。
- **空路由表**：无论宿主类型、是否注册控制器，省略 `dispatch_` 与显式 `http_dispatch::routes` 等价。未登记路由或调用 `clear_routes()` 后仍走正常的未命中处理，可由静态根或 `on_not_found` / `on_not_found_at` 应答，默认返回 404。
- **分派与 Worker 资源**：同一宿主可提供不同分派的服务。显式请求流和原始连接不执行宿主路由、中间件、路由分发的限流、静态根或回退处理器。`use_worker_state` 和目录安装的能力属于整个 Worker，即使没有路由服务也随 Worker 装配和退役；请求流可直接通过 `stream.worker_state<T>()` 等接口使用它们。
- **`connection_tls`**：`config_` 是 `server_tls_config`；可选 `plaintext_port_` 同时启用明文，同号按首字节分流，异号各自绑定。仅这里提供 `std::vector<std::string> alpn_`：每项 1..255 字节，按服务器偏好排序，空列表默认 `h2`、`http/1.1`。客户端提供 ALPN 却无交集时以 `no_application_protocol` 失败；未提供则握手成功但不选择协议。
- **`http3_service`**（仅 `RUVIA_ENABLE_HTTP3`）：`port_` 指定 QUIC UDP 端口，复用 HTTPS 身份，仅用 TLS 1.3 与 ALPN `h3`。`std::chrono::seconds alt_svc_max_age_` 默认 24 小时，须为正。`bool early_data_` 启用可重放的 0-RTT（不安全方法返回 425）；`bool retry_` 要求无状态 Retry 地址验证，两者均默认 `false`。HTTP/3 与 PROXY 不能同时配置。
  - 无法识别的 Initial 令牌不证明客户端地址。启用 `retry_` 时，服务器会重新发起 Retry；可识别为 Retry 但验证失败的令牌仍按 `INVALID_TOKEN` 拒绝（[RFC 9000 勘误 7861](https://www.rfc-editor.org/errata/eid7861)）。
- **PROXY 头**：上限 4096 字节（v1 为 107 字节）；绝对期限取 `header_completion_timeout_` 与已设 `request_header_timeout_` 的较小值。PROXY 命令的源成为该连接对所有使用方的远端（准入、打开/关闭事件、`connection_info`、访问日志、限流、可信代理判定）；`LOCAL` 命令或无 IP 端点的地址族保留真实对端；本端保持 socket 的地址。

**HTTP/3 行为**：POSIX worker 各以 `SO_REUSEPORT` 绑定 UDP 端口，按连接 ID 把包导向所属 worker；Windows 上 acceptor 线程独占 UDP socket，按连接 ID 转包，新连接 Initial 按客户端所选 ID 的键控哈希选 worker（重传落到同一 worker），并经有界队列发送 worker 交回的数据报（超出即丢，同 UDP 可丢包）。支持主动客户端连接迁移与 NAT 重绑定、按需 0-RTT（`early_data_`）与 Retry（`retry_`）、对已退役服务端连接 ID 发送 Stateless Reset，以及 CONNECT、RFC 9220 WebSocket、RFC 9297/9298 CONNECT-UDP / HTTP Datagrams。服务器限制像 HTTP/2 一样逐请求流生效：`idle_timeout_` 管理空闲连接，通告的 QUIC `max_idle_timeout` 比它多两个 `connection_scan_interval_` 加 2 s 关闭宽限（对端通告更小值时仍以其为界，RFC 9000 §10.1）；`header_completion_timeout_` 约束握手；请求体或输出等待超时只以 `H3_REQUEST_CANCELLED` 重置该流。请求上限或连接超时发送 shutdown-notice `GOAWAY`，`min(1 s, 三个探测超时)` 后发最终 `GOAWAY`，所有已接纳流关闭后发 `CONNECTION_CLOSE(H3_NO_ERROR)`；`application::request_stop()` 立即发送 `CONNECTION_CLOSE(H3_NO_ERROR)`。

QUIC 服务端对达到 1200 字节门槛的未知版本数据报按版本无关格式处理 CID（最长 255 字节），不套用 v1/v2 的 20 字节上限；忽略收到的 Version Negotiation 包。向已退役 CID 回复的 Stateless Reset 至少 21 字节且短于触发包；触发包为 22 至 43 字节时回复恰少 1 字节（RFC 9000 §§10.3、17.2.1，RFC 9368 §2.1）。

**`inherited_sockets_` 契约**

- **要求**：每个句柄须已在 `address_` 与所配端口上服务其服务（`http_`/`https_` 为监听 TCP，`http3_` 为已绑定 UDP；通配 `address_` 匹配通配绑定）；非空向量要求对应服务已启用。空向量照常绑定。
- **所有权**：监听配置调用从调用起接管新句柄并设为 close-on-exec（Windows 不可继承）；句柄重复或检查失败抛 `std::invalid_argument`。失败只关闭该次调用新接管的句柄，不影响宿主已暂存的监听句柄。
- **消费**：下一次 `run()` 无论结果都消费它们，之后的运行重新绑定；`set_listeners(...)` 替换或 `clear_listeners()` 清空时关闭原来未消费的句柄；`append_listener(config)` 只追加。
- **POSIX**：向量须每 worker 一个，否则 `run()`（或 `add_listener()`）抛 `std::invalid_argument`；socket *i* 服务 worker *i*；`http3_` 的 socket *i* 须是其 `SO_REUSEPORT` 组的第 *i* 个成员（即 `duplicate_listener_sockets()` 返回顺序），否则 QUIC 包只能经用户态转交到达所属 worker。
- **Windows**：向量至多一个（否则 `std::invalid_argument`），acceptor 线程像自绑 socket 一样使用；已被其他进程关联 I/O 完成端口的 socket 不能接管，启动失败。
- **共享端口**：只接受 `https_` 中的 TCP 句柄；非空 `http_` 被拒绝。

#### 端点、移除、接管与统计类型

**`listener_endpoint`** —— 命名 `listen_config` 启用的一个 TCP 服务；配对 HTTP/3 经其 HTTPS 端点访问。

- `address_`：同 `listen_config::address_` 规范化

**`listener_remove_options`**

- `close_connections_`：`true` 时按稳定监听身份立即关闭该监听的全部既有连接（含 TLS、多路复用与升级）；默认只停止新接入。同端点后来新增的监听不受影响

**`adopt_options`** —— `adopt()` 接管他处 accept（可能已读过）的连接。

- `prefix_`：已从 socket 读出的字节，按序先于 socket 剩余字节被消费（PROXY 头、TLS 探测与 ClientHello、HTTP/1、HTTP/2 或连接回调输入）；`adopt()` 返回前复制（group 版本在其任务开始前）
- `remote_`：替代 socket 对端作为远端（如调用方已自行解析 PROXY 头）；服务自身解析的 PROXY 头仍优先

**`listener_stats`** —— 一个服务中或已移除但未退役监听的存活连接；配对 HTTP/3 的 QUIC 连接计入其 HTTPS 端点。

- `address_`：规范化地址

**`http_server_stats`** —— 健康检查与指标计数。自 worker 启动累计且不重置，`active_connections_` 与 `listeners_` 为瞬时量；宿主 `stats()` 跨 worker 求和，各字段独立采样，应视为一组仪表而非一致快照。

- `listeners_`：按监听顺序每监听一项；已移除的监听保留到最后一个连接结束
- `connections_refused_`：预算已满且无空闲连接可让位而在 accept 时关闭的连接（被驱逐的空闲连接不计）；持续上升表示正在降载
- `connection_failures_`：上报的独立连接故障次数，不是去重后的连接数。同一会话的主任务与写入或监视任务分别失败时，各计一次；对端复位、关闭及服务器取消的 I/O 不计。
- `accept_failures_`：失败的 accept 或会话启动（不含对端断开与本端取消）；致命监听失败也会停止 worker
- `worker_failures_`：逃逸到 worker io_context 并使其停止的失败
- `static_root_refresh_failures_`：宿主挂载的静态目录发布者累计刷新失败次数（共享发布者包含挂载前的失败）；旧快照保持生效，原因写入限速的未处理失败报告（stderr）

#### `prepared_listener`

一批已绑定但尚未接入的监听事务票据：TCP 握手可能完成但处理器不执行；准备成功时 TLS、QUIC 与全部 worker 资源已就绪。持票期间同宿主的其他监听控制等待该事务结束，因此多个端点须用一次 `prepare_listeners` 同批准备，持票时不得再 `await` 本宿主监听控制。推荐顺序：先发布业务配置，再 `activate()`。任一项失败、放弃票据、准备时的 caller worker 停止或宿主关闭，都会回滚尚未提交的整批事务。即使票据已移交其他线程，caller 停止也会触发回滚，不影响原有监听。

票据可跨线程移动；`activate()` 一次提交整批，`cancel()` 等待回滚，析构只请求回滚。

`activate()` / `cancel()` 须在 `prepare` 时的 caller worker 上等待；消耗型操作在调用时接管句柄，丢弃其冷任务同样请求回滚；caller 与宿主循环须驱动至操作完成。

```cpp
auto prepared = co_await ruvia::app().prepare_listeners(caller, configs);
publish_business_config();
co_await std::move(prepared).activate();
```

#### 运行中增删监听

`application` 与独立宿主只在首次启用路由服务时编译路由计划，所有 worker 共享该计划。若首次启用发生在运行期，编译使用 caller 的阻塞池，控制器和中间件在各自 worker 上构造。准备失败或取消时，各 worker 退役本批实例，原服务继续可用；重试会重新准备。提交后增删、替换监听复用已绑定的路由与限流状态。仅添加明文服务且无需编译路由时，不要求 caller 配置阻塞池。

`application` 和 `http_server_group` 公开继承该模板；`http_server` 绑定自己的 `worker()`。每个控制都在调用方 Worker 上等待并恢复，控制逐个生效。端点不是非零端口的数字地址，或无运行中监听服务该端点，抛 `std::invalid_argument`；宿主未运行，或在所有 Worker 接受控制前开始停止，抛 `std::logic_error`，不提交本次变更。

控制须从具名左值宿主调用。返回的冷任务持有宿主状态，不借用宿主对象；配置、继承 socket、TLS 秘密和端点文本在调用返回前即被接管或解析，秘密在任务完成或丢弃时清除。任务启动时才检查 Worker 和当前运行状态。销毁独立宿主仍会请求停机，保留冷任务不能延长服务。

- `replace_listener` 等所有 Worker、端点和 TLS 身份准备好才切换，失败保留旧监听和连接。绑定策略不变且未指定 socket 时复用队列。`remove_listener` 等 TCP 与配对 HTTP/3 停止接入，不等会话退出。两者默认保留现有连接，`close_connections_` 才立即关闭。
- `wait_connections_closed` 在先前控制之后选定当前或最近移除的一代监听，不阻塞后续控制；等全部 Worker 的 TCP/TLS、QUIC 同时归零。排队计入期限，超时或取消抛 `std::system_error`（`timed_out` / `operation_canceled`），不关闭连接或撤销变更。`close_connection` 的 ID 已失效则返回 `false`。
- `replace_tls_identities` 只换身份，其他策略不一致抛 `std::invalid_argument`。caller 阻塞池加载后用于后续 ClientHello，不改变现有身份、会话缓存或票据密钥。
- 非 Windows 可按 Worker 顺序复制 TCP 与 UDP socket；副本归调用方且未设置 close-on-exec，不迁移 QUIC 连接。

#### `http_server_callbacks`

一个宿主的全部观察与分发回调：`http_server` 构造参数、`http_server_group` 工厂的每成员结果、或 `application::set_callbacks()`。空成员不安装，相应路径不做观察工作。回调类型见 [`"ruvia/server_observation.h"`](#api-server-observation-h)、[`"ruvia/server_connection.h"`](#api-server-connection-h)、[`"ruvia/request_stream.h"`](#api-request-stream-h)。

- **回调寿命**：① **持有者**：`application` 将原型保存在宿主供各 Worker 共享，`http_server` 移动至单成员独占，`http_server_group` 由 `http_server_callbacks_factory` 在首次启动时于各成员 `worker_ref` 线程各生成一份并由该成员独占持有至 `shutdown()` 完成；② **执行上下文**：全部回调均在对应连接的所属单线程 Worker 事件循环上同步或协程调用，绝不跨线程并发调用同一成员的回调实例（`application` 多 Worker 共享同一函数对象时目标自身须线程安全）；③ **调用次数**：`access_` 每完成一次 HTTP 响应头提交调用一次，`connection_admission_` 每接入连接最多一次，`connection_open_` / `connection_close_` 每获准连接成对各一次，`tls_client_hello_` 每收到一条 TLS/QUIC ClientHello 握手消息调用一次，`connection_failure_` 每次逃逸会话的未处理连接故障调用一次。

`connection` 与 `request_stream` 分发分别见[原始连接](#api-server-connection-h)和[请求流](#api-request-stream-h)；日志、准入和协议回调见[观测](#api-server-observation-h)。

#### 独立宿主的启动和停止

`http_server` 与 `http_server_group` 直接公开继承此基类，取得启动前监听、可信代理配置和任意线程可调用的 `request_stop()`。两者还分别直接公开继承 [`dispatch_configuration<自身>`](#api-dispatch-configuration-h)，由它提供 `controller<T>()` / `clear_routes()` 等分发配置。

- **配置期限**：`http_server` 在所属循环上配置，`http_server_group` 可在任意线程配置。仅取得 `start()` / `start(caller)` 返回的冷任务不封存配置；任务实际执行并封存后或已请求停止后，配置、读取和条件发布能力目录均抛 `std::logic_error`。`shutdown` 不重新开放配置。
- **环境隔离**：`set_env()` 设置本宿主的环境快照，默认空。各成员上的 `context::env()` 和 `request_stream::env()` 读取该快照；共用同一 Worker 的不同宿主仍各自独立。
- **Worker 装配与收尾**：启动时在各成员 Worker 上创建本地状态和已安装的能力。启动失败先关闭并汇合已准备的资源再传播异常；正常退出时等待 `shutdown`，让会话、能力和托管刷新任务退役后再停止调用方的循环与阻塞池。仅调用 `request_stop()` 不等于已完成收尾。

在 `start()` 前配置监听、环境、可信代理、静态根与[能力目录](#api-worker-capability-h)。启动后修改抛 `std::logic_error`。`request_stop()` 任意线程可调用，只停止本宿主；循环必须继续驱动到退役完成。

#### 单循环 `http_server`

单循环 `http_server` 运行在调用方 Worker，限额也针对该 Worker。Windows 使用专用 acceptor。控制隐式绑定自身 `worker()`；关闭时在所属循环等待全部会话退役后释放回调。

`add_connection_service()` 只登记供 `adopt()` 使用的 TCP/TLS 服务，不绑定 socket，不受 `set_listeners` / `clear_listeners` 影响。`start()` 时才检查回调并加载凭据，失败先关闭并等待已准备的资源；也可空启动再添加。

在所属 Worker 启动后调用 `adopt()`，即使失败也接管并关闭 socket。Windows 上不能已关联其他 IOCP。预读字节先于 socket 输入；可覆盖远端。准入、PROXY、TLS、预算和超时与普通接入一致。

```cpp
ruvia::task<void> serve(ruvia::worker_ref worker, ruvia::stop_token stop) {
    ruvia::http_server server(worker, {.request_stream_ = &answer});
    server.append_listener({
        .address_ = "127.0.0.1",
        .service_ = ruvia::http_service{.port_ = 8080, .dispatch_ = ruvia::http_dispatch::request_stream},
    });
    co_await server.start();
    (void)co_await ruvia::sleep_until(server.worker(),
        std::chrono::steady_clock::time_point::max(), stop);
    co_await server.shutdown();
}
```

- **阻塞池**：上例的明文请求流服务本身不需要池。TLS 凭据、CA 与上下文准备、运行期首次编译路由以及[托管静态根](#api-static-root-h)的初始扫描需要所属 Worker 借用 `blocking_pool`；缺池或拒绝时传播失败，不退回 Worker 同步执行。安装的客户端还须满足各自的启动要求。
- **出站与状态**：可直接在 `server` 上用 `install` 注册 Worker 能力、用 `use_worker_state` 注册状态工厂。要借用已有客户端或状态，可在上例的请求流回调中显式分发到同 Worker 的 [`router`](#api-router-h)。

#### 多循环 `http_server_group`

空回调工厂同步抛 `std::invalid_argument`。

同一服务部署在调用方拥有的多个 Worker 上。同步配置无需驱动循环；异步控制挂起时不阻塞成员循环并在显式 caller worker（可为成员）恢复；须驱动存活循环直到 shutdown 完成。`request_stop()` 从不停止调用方循环；任一成员退役停止整组。只有 `start()` 会在准备监听前依次构造回调，并在返回或抛错前销毁工厂。每个成员须设置相同的回调成员（比较有无，不比较目标），否则抛 `std::invalid_argument`；共享的线程安全目标仍受支持。工厂抛出时启动失败并关闭全部成员，已构造的回调像 shutdown 时一样在会话后于各自 Worker 退役。同一监听的 TLS 票据密钥、QUIC secret 与 CID 目录在组内共享；Windows 共用一个原生 acceptor。

全部成员准备好后才开放准入。启动失败时，`start()` 等待全部成员关闭后重抛首个失败，回滚中的其他错误只作诊断，不覆盖原异常。`adopt` 显式指定目标，拒绝时也接管 socket。`worker(i)` 越界抛 `std::out_of_range`。

```cpp
ruvia::worker_pool runtime({.worker_count_ = 2});
const std::array workers{runtime.worker(0), runtime.worker(1)};
ruvia::http_server_group server(workers, [](const ruvia::worker_ref&) {
    return ruvia::http_server_callbacks{.request_stream_ = &answer};
});
server.append_listener({
    .address_ = "127.0.0.1",
    .service_ = ruvia::http_service{.port_ = 8080, .dispatch_ = ruvia::http_dispatch::request_stream},
});
runtime.start();
const auto startup = [&]() -> ruvia::task<void> { co_await server.start(workers[0]); };
workers[0].submit(startup()).take_value().take_value();  // 仅外部控制线程阻塞
// 服务结束时，保持成员循环运行，直到 shutdown 完成。
const auto shutdown = [&]() -> ruvia::task<void> { co_await server.shutdown(workers[0]); };
workers[0].submit(shutdown()).take_value().take_value();
```

**三种宿主的生命周期动词**

| 角色 | `application` | `http_server` | `http_server_group` |
| --- | --- | --- | --- |
| 绑定并开始服务 | `run()`（start + 阻塞，可重复） | `co_await start()` | `co_await start(caller)` |
| 请求停止（任意线程） | `request_stop()`（停机态锁存到下次 `run()`） | `request_stop()` | `request_stop()` |
| 等待完全退役 | `run()` 返回 | `co_await shutdown()` | `co_await shutdown(caller)` |

<a id="api-connection-transport-h"></a>

### 5.2 `connection_transport.h`：连接端点与传输事实

源码：[`connection_transport.h`](../ruvia-web/include/ruvia/connection_transport.h)

- **统一端点**：`connection_info`、`connection_event`、`tls_client_hello_record`、`server_connection` 各自持有 `connection_endpoints` 值，均可直接用 `connection_id()` / `local()` / `remote()` 读取单项。四种对象不继承端点类型，不能隐式当作端点值或端点引用；需保留或传递整组端点时，显式调用 `endpoint_snapshot()`。
- **连接 ID**：进程内跨 worker、宿主与重启唯一，退役 ID 永不复用；同一连接的请求与观察记录共享；服务中的连接永不为 0，`test_app` 请求为 0。
- **TLS 事实**：`tls_connection_transport` 的视图借用连接的 TLS 会话，会话活过该连接服务的每个请求与回调。

#### 端点快照

`endpoint_snapshot()` 返回独立值，可在回调、请求或连接结束后保留。地址类型见 [ip_address.h](ruvia-http.md#api-ip-address-h)。

#### `tls_connection_transport`

- `tls_connection_transport`：借用 TLS 文本，拒绝临时拥有型字符串及临时拥有型可选字符串
- `client_certificate_subject`：已验证客户端证书主题 DN；无值表示无证书，有值的空串是 Subject 为空的证书（RFC 5280 §4.1.2.6），并非未认证
- `alpn`：握手选定的应用协议（RFC 7301）；客户端未提供 ALPN 时为空
- `server_name`：客户端 `server_name` 中的 host_name（RFC 6066 §3）；未发送时为空
- `ktls_send`：该连接的出站 TLS 记录加密是否已卸载至 Linux 内核 `SOL_TLS`；非 Linux、显式关闭或回退用户态时为 `false`
- `ktls_recv`：该连接的入站 TLS 记录解密是否已卸载至 Linux 内核 `SOL_TLS`；非 Linux、显式关闭、存在未消费预读密文前缀或回退用户态时为 `false`

<a id="api-server-connection-h"></a>

### 5.3 `server_connection.h`：原始连接分发

源码：[`server_connection.h`](../ruvia-web/include/ruvia/server_connection.h)

- **字节流**：`connection_service` 监听把每个已接受连接交给宿主 `connection_` 回调：TLS 握手后的解密字节流，明文则为 socket 字节。同一应用可同时拥有 路由与原始连接监听。
- **借用**：对象由宿主拥有，仅在回调任务运行期间有效，全部成员在该回调的 worker 上运行；不可复制、不可移动。
- **单车道并发**：读写分离双单车道——最多 1 个读操作（`read` 或 `read_text`）与 1 个输出操作（`write` 或 `finish`）可并行；同一车道前序操作未完成前启动第二个操作立即同步抛 `std::logic_error`。
- **服务器限制**：占一个 `max_connections_per_worker_` 名额且从不被驱逐；读缓冲计入入站缓冲预算；`idle_timeout_` 在无读写完成时关闭，`write_timeout_` 在写无进度时关闭；宿主关闭立即关闭连接并请求 `stop_token()`。已关闭连接使待决及后续操作抛 `std::system_error`。
- **结束**：回调任务完成后服务器结束连接——处理器未 `finish`/`abort` 时 TLS 发 `close_notify`，再关闭 socket。任务抛出则中止连接，异常交给 `connection_failure_`，对端复位/关闭或服务器取消的 I/O（超时、宿主关闭）除外。

```cpp
ruvia::task<void> echo(ruvia::server_connection& connection) {
    while (auto chunk = co_await connection.read()) {
        co_await connection.write(*chunk);  // span<const std::byte> 在调用时被复制
    }
    co_await connection.finish();
}

ruvia::app()
    .append_listener({.address_ = "0.0.0.0",
        .service_ = ruvia::connection_service{
            .port_ = 7443,
            .tls_ = ruvia::connection_tls{
                .config_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {
                    .identity_ = {.source_ = ruvia::tls_identity_files{
                        .certificate_chain_file_ = "certs/server.crt",
                        .private_key_file_ = "certs/server.key",
                    }}}}},
                .alpn_ = {"echo/1"},
                .plaintext_port_ = 7000}}})
    .set_callbacks({.connection_ = &echo});
```

#### `server_connection`

可直接读取 `connection_id()`、`local()`、`remote()`；用 `endpoint_snapshot()` 按值保留端点（[5.2](#api-connection-transport-h)）。

- `connection_id`：进程内唯一连接 ID
- `remote`：对端端点（含 PROXY 协议源覆盖）
- `worker`：本回调借用的 worker，复制句柄以保留其调度器
- `connection_state`：`connection_open_` 返回的附加状态（共享所有权）；无则为空
- `read`：下一段至多 4 KiB 输入；对端结束发送方向（TCP FIN、TLS `close_notify`，或 TCP 关闭而无 `close_notify`）后为 `std::nullopt`；视图有效到下次读开始。超出入站预算抛 `std::bad_alloc`。`operation` 超时/停止只结束本次读并抛 `std::system_error`（`timed_out`/`operation_canceled`），不丢输入，可继续读；非正超时抛 `std::invalid_argument`
- `read_text`：同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验
- `write`：返回前拥有 `bytes`（[`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)；精确 `std::string` / `std::vector<std::byte>` 右值移动不复制），等待时发送。`operation` 超时/停止中止连接（部分写无法撤回）并抛 `std::system_error`；操作开始前已停止则不发送；`write_timeout_` 仍生效
- `finish`：结束发送方向（TCP 关闭发送侧，TLS 发 `close_notify`），仍可读到对端结束；之后写抛 `std::logic_error`。重复调用不再发送关闭信号，但仍检查本次操作的取消令牌和截止时间。
- `abort`：立即关闭，使运行中的操作失败
- 连接因空闲超时或停机关闭后，空写也不能成功。传输失败后，即使处理器捕获异常并正常返回，宿主也不会再隐式调用 `finish()`。

<a id="api-server-observation-h"></a>

### 5.4 `server_observation.h`：访问日志、连接失败与协议观察

源码：[`server_observation.h`](../ruvia-web/include/ruvia/server_observation.h)

- **只读同步**：观察回调在连接所属 worker 线程上同步调用；多个 worker 并发调用同一目标，目标须线程安全。记录及其全部视图只在回调期间有效。连接只借用无分配的 `callback_ref`。
- **一处配置**：所有回调都是 [`http_server_callbacks`](#api-http-server-h) 的成员；未设置的成员不构造记录。
- **`noexcept` 编译期约束**：访问日志、连接失败、准入、关闭与协议观察回调签名都是 `noexcept`，由 [`move_only_function`](ruvia-core.md#api-move-only-function-h) 在构造时强制。`access_log_callback` 的空函数指针构造空回调，未配置时不得调用；所有权与退役同 `move_only_function`，其余回调别名沿用此契约。
- **连接事件配对**：准入为 `false` 时在创建 TLS 或协议会话资源前静默拒绝，被拒连接无打开/关闭事件；每个获准连接恰有一次打开与一次关闭（含握手失败与被取消的冷任务）。打开返回的共享状态保留到关闭；`context`/`request_stream`/`server_connection::connection_state()` 复制其共享所有权；关闭回调只借用该 `shared_ptr`。关闭在 ID 退役后、锁外、服务器释放状态引用前运行。准入与关闭不得抛出；打开抛出时关闭仍以空状态运行一次，失败送往失败汇。QUIC 迁移不重复准入或打开。

```cpp
ruvia::app().set_callbacks({
    .access_ = [](const ruvia::access_log_record& r) noexcept {
        log(r.method(), r.path(), r.status(), r.duration_micros());
    },
    .tls_client_hello_ = [](const ruvia::tls_client_hello_record& hello) noexcept {
        fingerprint(hello.connection_id(), hello.message());
    },
    .connection_open_ = [](const ruvia::connection_event& e) -> std::shared_ptr<void> {
        return std::make_shared<conn_stats>(e.remote());
    },
});
```

- `request_io_metrics` 按类别累加出站耗时，最多 8 类；忽略空名与超额新类别。类别名须活过请求，未命中返回全零。`route_pattern()` 在未命中或绕过路由时为空；`set_log_attribute` 写入的属性视图只在日志回调中有效。
- SQL 和 Redis 的普通流水线按非空批次计量，不按命令数计量。空批次及重复关闭已结束的 SQL 结果流不计出站操作；Redis 空事务仍发送 `MULTI` / `EXEC`，计一次。
- 准入观察的是本跳端点，不采用代理头。连接失败记录的对端可能为空，异常指针不为空。ClientHello、HTTP/2 原始输入、帧及 HPACK/QPACK 观察按协议支持启用，解析事件按线上顺序报告。

一个因逃逸会话的异常而丢失的连接：响应不可撤回点之后的处理器缺陷、自身失败的错误处理器或资源耗尽。服务器关闭该连接并继续服务。响应提交前失败的请求经 `on_error` 以 5xx 回答，不到这里；唯一例外是在连接自身传输上写临时头或 `100 Continue` 失败，会结束连接并在此上报（对端复位/关闭或服务器取消的 I/O 除外）。

来自唯一的协议解析器/字段解码器的类型化事实，而非 TCP 读取边界；记录与解码字段视图只在回调期间有效。帧在处理最后一个负载片段前被观察；字段在解码器开始/字段/结束点、HTTP 校验前被观察。观察者不能改变输入、取消校验，观察也不意味着帧被接受。元数据字段契约见 [`"ruvia/http2_connection.h"`](ruvia-http.md#api-http2-connection-h)、[`"ruvia/http3_connection.h"`](ruvia-http.md#api-http3-connection-h)。

<a id="api-tls-config-h"></a>

### 5.5 `tls_config.h`：TLS 监听配置、信任源与身份来源

源码：[`tls_config.h`](../ruvia-web/include/ruvia/tls_config.h)

- **协议**：监听默认协商 TLS 1.2 或 1.3（可通过 `server_tls_config::minimum_version_` 收紧至 `tls_1_3`）；TLS 1.2 套件仅 ECDHE + AEAD，按服务器偏好；拒绝重协商。托管 HTTP 监听只在启用 HTTP/2 的构建中选择 ALPN `h2`，否则只协商 `http/1.1` 或 `http/1.0`。配对 HTTP/3 用相同身份，TLS 1.3 与 ALPN `h3`。
- **Linux kTLS 与零缓冲复制**：在非 Windows 平台，TCP TLS 直接在非阻塞套接字上驱动 OpenSSL 并释放空闲记录缓冲，消除中间内存 BIO 环形缓冲拷贝。`server_tls_config::ktls_` 默认 `true`：在 Linux 且运行内核与协商密码套件支持时自动激活内核 `SOL_TLS`（入站应用数据直读至调用方缓冲、出站 gather 直写及 HTTP/1 单文件响应走内核 `sendfile`，并继续严格执行 `max_outgoing_records_` 上限）；内核或套件不支持、接管连接仍有未消费内存密文前缀或非 Linux 平台自动无损回退至用户态 OpenSSL。设为 `false` 显式禁用。
- **会话**：会话在同一监听的各 worker 间恢复，且只在建立时的 `server_name`（ASCII 大小写无关）下恢复，跨 `replace_tls_identities()` 有效；票据密钥按单调时钟每两小时（会话寿命）轮换，最后一次用于新票据后一个周期销毁。轮换与重试截止时间超出时钟范围时饱和到最大时间点。
- **票据续发**：TLS 1.3 恢复成功后仍签发新票据，支持客户端单次消费票据后连续恢复；TLS 1.2 仅在旧密钥解密时续发。避免复用同一票据的隐私建议见 [RFC 9846 §C.4](https://www.rfc-editor.org/rfc/rfc9846.html#appendix-C.4)。
- **421 检查（RFC 9110 §7.4）**：目标为 `https` 资源的请求，若本连接出示的证书的 subjectAltName DNS/IP 项（仅整标签通配；忽略 subject CN）不含其主机，则回 421；HTTP/2 只拒绝该流。明文监听对 `https` 目标回 421。`trusted_proxy_config` 中的对端豁免两项检查。
- **身份三选一**：`identities_` 为固定身份、证书库中的一个 ID、或证书库上的每握手选择器。固定身份选择顺序：精确 `sni_` 主机 → 通配 `sni_` 主机 → `local_addresses_` 项 → `primary_`；未提供或不匹配 `server_name` 的客户端仍被服务（产品选择，不发 RFC 9325 §3.7 `unrecognized_name`）。
- **封闭变体信任源与身份源**：CA 信任源用封闭 `std::variant` `tls_trust_source`（`tls_system_trust` / `tls_ca_file` / `tls_ca_pem`），身份来源用封闭 `std::variant` `tls_identity_source`（`tls_identity_files` / `tls_identity_pem`），在类型层面杜绝文件与 PEM 混配。**文件与内存 PEM 均全栈通用**：HTTPS 监听、客户端证书验证、HTTP/TCP/Redis 出站客户端，以及原生 PostgreSQL（`libpq`）与 MariaDB（`libmariadb`）数据库驱动均支持内存 CA PEM 与内存客户端证书/私钥 PEM。非空口令解密私钥，二进制字节（含 NUL）保留。监听配置只暂存字节；启动/新增监听、替换身份与证书库更新在 worker 外解析一次并清除其拥有的口令/PEM 副本。

```cpp
ruvia::server_tls_config tls{
    .identities_ = ruvia::tls_fixed_identities{
        .primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{
            .certificate_chain_file_ = "certs/default.crt",
            .private_key_file_ = "certs/default.key",
        }}},
        .sni_ = {{
            .host_ = "*.example.com",
            .identity_ = {.identity_ = {.source_ = ruvia::tls_identity_files{
                .certificate_chain_file_ = "certs/wild.crt",
                .private_key_file_ = "certs/wild.key",
            }}},
        }},
    },
    .client_certificates_ = {
        .ca_ = ruvia::tls_ca_file{.path_ = "certs/clients-ca.pem"},
        .requirement_ = ruvia::tls_client_certificate_requirement::required,
    },
};
```

#### 配置信任和身份

| 类型 / 别名 | 字段 | 说明 |
| --- | --- | --- |
| `struct tls_system_trust final {}` | — | 使用操作系统/OpenSSL 默认信任存储 |
| `tls_ca_file` | `std::filesystem::path path_{}` | CA 证书包 PEM 文件路径（不得为空或含 NUL） |
| `tls_ca_pem` | `std::string pem_{}` | 内存 CA 证书包 PEM 文本 |
| `using tls_trust_source = std::variant<tls_system_trust, tls_ca_file, tls_ca_pem>;` | — | 封闭信任源（默认 `tls_system_trust{}`），服务端客户端证书验证与所有出站客户端共用 |
| `tls_identity_files` | `std::filesystem::path certificate_chain_file_{}`<br>`std::filesystem::path private_key_file_{}` | 证书链与私钥 PEM 文件路径 |
| `tls_identity_pem` | `std::string certificate_chain_pem_{}`<br>`std::string private_key_pem_{}` | 内存证书链与私钥 PEM 文本 |
| `using tls_identity_source = std::variant<tls_identity_files, tls_identity_pem>;` | — | 封闭证书/私钥身份源 |
| `tls_identity_config` | `tls_identity_source source_{}`<br>`std::string private_key_password_{}` | 通用 TLS 身份（用于出站客户端 mTLS、`tls_certificate_store` 与服务端身份基座）；非空口令解密私钥，二进制字节保留 |
| `tls_server_identity_config` | `tls_identity_config identity_{}`<br>`std::vector<std::byte> ocsp_response_{}` | 仅用于 HTTPS 监听身份（`primary_`、`sni_`、`local_addresses_`）：在通用身份上附带装订的 DER `OCSPResponse`（RFC 6960 §4.2.1；TLS 1.3 为叶 CertificateEntry 扩展），空则不装订；非法 DER 在身份加载时抛 `std::invalid_argument`；不抓取不刷新，续期经 `replace_tls_identities()` 安装 |

- 每连接的 `max_outgoing_records_` 默认且最多 $2^{23}$，计入握手、控制和 KeyUpdate，换密钥不清零，用尽关闭连接。
- 选择器返回空、抛异常或给出无效身份/策略均拒绝握手。TCP 可按连接覆盖最低版本、禁用 HTTP/2（原始连接也从 ALPN 排除 `h2`）；客户端提供 ALPN 却无交集则失败。QUIC 始终要求 TLS 1.3。
- 客户端证书即使可选，提供后仍须验证；设为必需时未提供即拒绝。

- SNI 比较忽略 ASCII 大小写，`*.example.com` 只覆盖最左一个完整标签。未命中时按实际目的地址选身份，通配监听也一样；地址必须是非未指定的数字地址，IPv4 映射 IPv6 按 IPv4 处理。

- 证书库不能为空，ID 不能为零，否则抛 `std::invalid_argument`。每次握手读当前快照，找不到 ID 则拒绝；更新不重建票据密钥和缓存。

托管 HTTP 服务自行协商 HTTP 版本。自定义 ALPN 属于原始连接的 [`connection_tls`](#api-listen-config-h)，更换 TLS 身份不改变 ALPN。

<a id="api-tls-certificate-store-h"></a>

### 5.6 `tls_certificate_store.h`：增量证书库

源码：[`tls_certificate_store.h`](../ruvia-web/include/ruvia/tls_certificate_store.h)

- **线程安全、可独立使用**：写操作串行化但不阻塞 worker；在 caller 的阻塞池上准备不可变快照，再在 caller 上原子发布。失败或被拒的更新不改变库。
- **快照语义**：握手在调用选择器前取得快照，替换或删除其所选 ID 不会使该握手失效；已建立连接保留其 OpenSSL 引用。冷任务保留库状态并拥有输入，即使本对象已销毁。
- **共享所有权**：不可复制；`server_tls_config` 经 `tls_stored_identity` / `tls_selected_identities` 的 `std::shared_ptr` 共享持有。
- **执行约束**：须在 `caller` 上 `co_await`，在别处等待抛 `std::logic_error`；caller 须附带 `blocking_pool` 用于解析或快照准备。池拒绝抛 `blocking_operation_rejected`；加载异常原样传播；停止中的 caller 无法发布——提交前/准备后抛 `std::runtime_error`，等待池时抛 `blocking_operation_rejected`。已开始的任务须被等待/join。无单次调用超时或令牌。
- **秘密处理**：返回冷任务前库把秘密复制到堆存储并清除传入副本（失败亦然）；丢弃冷任务清除其保留副本；任何分离的准备拥有并清除自身输入，从不发布。

```cpp
auto store = std::make_shared<ruvia::tls_certificate_store>();
co_await store->insert_or_assign(caller, 1, {.source_ = ruvia::tls_identity_files{
    .certificate_chain_file_ = "a.crt", .private_key_file_ = "a.key"}});
listen_cfg.tls_.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 1};
```

新增或替换身份时 ID 为零抛 `std::invalid_argument`。删除不存在的 ID 返回 `false`，不提交阻塞工作。

<a id="api-tls-client-hello-h"></a>

### 5.7 `tls_client_hello.h`：TLS ClientHello 握手解析与指纹

源码：[`tls_client_hello.h`](../ruvia-web/include/ruvia/tls_client_hello.h)

解析原始 TLS ClientHello 握手消息（自动过滤 RFC 8701 GREASE 值，支持裸握手消息或带单条 ContentType `0x16` 记录头的缓冲区），并基于 OpenSSL `EVP_MD_CTX` 计算 JA3、JA4（区分 TCP `t` 与 QUIC `q`）及 PeetPrint 指纹；可直接配合 [`tls_client_hello_callback`](#api-server-observation-h) 使用。

拒绝重复扩展类型、重复的 SNI 名称类型、规范要求非空的空列表、非零填充及长度不符的扩展向量。`pre_shared_key` 必须位于最后，具有对应的 `psk_key_exchange_modes`，且身份和 binder 数量一致；`early_data` 要求同时提供 `pre_shared_key`。这里只检查编码结构，binder 验证由握手层负责。声明支持 TLS 1.3 时，`legacy_version` 须为 `0x0303`，旧压缩方法列表须恰好含一个零字节。

带记录头时忽略记录层的版本号，每条明文记录的载荷最多为 16 KiB。这个限制不适用于从多条记录重组出的裸握手消息。

[JA4](https://github.com/FoxIO-LLC/ja4/blob/main/technical_details/JA4.md) 按是否存在 SNI 扩展选择 `d` 或 `i`。首个 ALPN 标识的首尾字节若有一个不是 ASCII 字母或数字，则取该标识完整十六进制表示的首尾字符。

`parse_tls_client_hello` 和 `compute_tls_client_hello_fingerprints` 处理完整 ClientHello；长度、类型不符或字段越界时返回 `std::nullopt`。

`record_size_limit` 必须为两字节，值至少为 64。若同时出现 `max_fragment_length`，忽略后者，不依赖扩展顺序；单独出现时，`max_fragment_length` 必须为单字节且取值 1–4（[RFC 8449 §§4–5](https://www.rfc-editor.org/rfc/rfc8449.html#section-4)）。

<a id="web-routing"></a>

## 6. 路由与控制器

<a id="api-routes-h"></a>

### 6.1 `routes.h`：Laravel 风格路由声明与普通控制器

源码：[`routes.h`](../ruvia-web/include/ruvia/routes.h)

示例：[`http_server.cpp`](../examples/http_server.cpp)

- **唯一装配入口**：[`application`](#api-app-h)、[`http_server`](#api-http-server-h)、[`http_server_group`](#api-http-server-h)、[`test_app`](#api-test-app-h) 和 [`router`](#api-router-h) 都只用 `host.controller<T>()`。`T` 是普通的、可默认构造的 `final` 类，只公开 `static void routes(ruvia::routes&)`，无需框架基类或路由宏。进入 `main()` 后在宿主上逐个装配模块，如 `host.controller<users_controller>().controller<items_controller>()`，不要在静态初始化中注册，也不要在一个控制器内调用另一个控制器的 `routes`。
- **只绑定本类成员**：在 `T::routes` 内，`ruvia::routes` 和 `route_group` 的 HTTP、流式响应、WebSocket、`connect`、`connect_protocol` 路由一律用 `&T::方法名` 绑定本类私有非静态成员。自由函数、静态函数、lambda 和函数对象不能作为路由处理器，编译期即拒绝。成员函数指针所属类不是本次注册的 `T` 时，注册抛 `std::invalid_argument`。C++ 成员指针类型不记录访问权限，框架也无法检查函数体里的任意调用；只公开 `routes`、处理器私有、不转调其他控制器是编写控制器时须遵守的约定。
- **迁移**：把路由声明移入本类 `routes`，处理逻辑移入对应私有成员。原先捕获的请求数据可由中间件写入 `c.state()`，Worker 局部依赖可经 `c.worker_state<T>()` 取得。模型绑定与校验不变；中间件、`where` 谓词、`group` 配置回调、`on_error`、`on_not_found` 和 `request_stream` 回调不是路由处理器，不受成员绑定限制。
- **实例与状态**：首次启用路由服务、`test_app` 首次 `dispatch()` 或 `router::freeze()` 时编译路由计划。每个 `(host, worker, T)` 默认构造一份控制器，在所属 Worker 上调用和销毁。同一控制器的所有路由（包括 `on()` / `all()` 的多个方法）共享该实例；请求可在挂起点交错，请求数据不要存在成员中。路由中间件按 Worker 和显式方法分别构造，隐式 `HEAD` 复用 `GET` 的中间件。
- **注册失败不留残项**：`on()` / `all()` 一次登记整组方法，失败不会留下部分路由。`host.controller<T>()` 仅在 `T::routes` 正常返回后发布本批声明；函数内捕获单次注册的异常后可以继续声明其他路由。`test_app` 在 `T::routes` 中禁止重入配置或 `dispatch()`，`router` 禁止重入配置或 `freeze()`，违约抛 `std::logic_error`。

- **路径规范形式**：路由模式与请求路径按同一规范形式比较（`ruvia::uri_paths_equivalent`）：以字面 `/` 切段，段内按百分号解码后的字节比较；`"/users/%61dmin"` 命中 `"/users/admin"`，十六进制大小写无关，`%2F` 留在段内。前缀作用域中间件、前缀错误处理器与解码后的路径参数使用同一形式；仅拼写不同的两个模式属于重复注册。
- **路径模式**：静态段 `/api/hello`；命名参数段 `/api/users/:id`（`c.request().param("id")`）；尾部通配 `/api/files/*`（`c.request().param("*")`）。反向生成用 [`context::url_for`](#api-context-h)，模式即路由身份。
- **隐式 HEAD**：`get` 路由（缓冲与响应流/SSE）同时应答 `HEAD`，同一处理器与中间件运行、正文省略；WebSocket 路由不提供隐式 `HEAD`，需显式 `head`。
- **自动 JSON Body 绑定**：在 `post` / `put` / `patch` 路由上，若未显式绑定请求体校验器（如 `json_body<T>` / `form_body<T>` / `body_model<T>` / `request_input<T>`），且处理器参数列表恰包含 1 个未绑定的 `const M&`（满足 `request_json_input<M>`），框架自动追加 `json_body<M>` 完成 JSON 解析与校验。
- **修饰符位置**：模板实参修饰符写在方法名之后（如 `r.post<auth_middleware>(...)`），按值传入的可拷贝修饰符（包括 `ruvia::body_limit(65536)`、`ruvia::where("id", pred)`、`ruvia::rate_limit(ruvia::rate_limit_rule::per_second(10))` 等纯值策略与中间件）写在 `handler` 之后作为尾随参数；升级路由（`websocket` / `connect` / `connect_protocol`）支持可选的单个配置对象（`websocket_route_config` / `http_tunnel_route_config`）与零或多个尾随修饰符。

```cpp
#include "ruvia/app.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/routes.h"

class auth_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (!c.request().header("Authorization")) {
            c.response().overrides().header("WWW-Authenticate", "Bearer");
            c.response().set(ruvia::response::error({.status_ = ruvia::http_status::unauthorized}));
            co_return;
        }
        co_await next_value();
    }
};

class users_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.group<auth_middleware>("/api", [](auto& api) {
            api.get("/users/:id", &users_controller::show);
            api.post("/users", &users_controller::create,
                ruvia::body_limit(65536),
                ruvia::rate_limit(ruvia::rate_limit_rule::per_second(10)));
            api.on({ruvia::http_known_method::put, ruvia::http_known_method::delete_}, "/items/:id", &users_controller::item);
            api.group("/admin", [](auto& admin) {
                admin.get("/status", &users_controller::status);
            });
        });
    }

private:
    ruvia::http_response show(ruvia::buffered_context& c) {
        return ruvia::response::text(std::string(c.request().param("id").value()));
    }
    ruvia::http_response create(ruvia::buffered_context&) {
        return ruvia::response::body({.status_ = ruvia::http_status::created});
    }
    ruvia::http_response item(ruvia::buffered_context&) {
        return ruvia::response::body();
    }
    ruvia::http_response status(ruvia::buffered_context&) const {
        return ruvia::response::text(ruvia::static_text("ok"));
    }
};
```

- **中间件顺序**：宿主 `use<T>()` / 命中的 `use_at<T>()` → 顶层 `routes::use(...)` → 外层到内层 `group(...)` 修饰符与 `route_group::use(...)` → 路由自身模板与尾随修饰符 →（可选自动 `json_body<M>`）→ 处理器。
- **匹配阶段约束**：例如 `r.group("/api/v1/:admin", ruvia::where("admin", is_admin_path), [](auto& g) { ... })`。返回 `false` 等价于该候选路由不存在，先于中间件、正文上限及升级端点选择；`HEAD` 回退、`405` 和自动 `OPTIONS` 也只考虑匹配的路由。
- **扩展方法**：`r.add(method, path, &T::handle, ...)` 按精确线上 token 路由（区分大小写）。非法 token 和 `CONNECT` 在注册时抛 `std::invalid_argument`；隧道须用 `connect()` 或 `connect_protocol()`。扩展方法只接受静态路径，405 与 `OPTIONS` 的 `Allow` 按 token 字典序列出该路径的扩展方法。
- **`QUERY`**：用 `r.add("QUERY", path, &T::query)` 注册。按 [RFC 10008 §§2–2.1](https://www.rfc-editor.org/rfc/rfc10008.html#section-2) 视为安全且幂等；即使请求体为空，缺失或无效的 `Content-Type`（包括 `multipart` 缺少合法 `boundary`）也在发送 `100 Continue` 或分派前按 `400` 拒绝。处理器负责检查资源是否支持该类型（不支持可回 `415`），并对内容与声明不一致的请求返回 `4xx`，不可猜测类型代替声明。
- **CONNECT 隧道**：`r.connect(authority, &T::handle_connect, ...)` **仅在顶层 `ruvia::routes` 上提供**（不在 `route_group` 上），先匹配 `host:port`，未命中才回退到 `"*"`，与声明顺序无关。匹配与检重都按规范主机和端口数值比较，例如 `EXAMPLE.test:0443` 与 `example.test:443` 等价。`r.connect_protocol(protocol, path, &T::handle_protocol, ...)` 按协议和路径匹配，协议须为非空 HTTP token，拒绝保留给 WebSocket 的 `websocket`。`websocket`、`connect-udp` 和 `connect-ip` 均不区分大小写；`connect-udp` 自动启用 HTTP Datagram。组前缀只作用于升级协议隧道路径；组级中间件总会运行。

#### 路由选择

`on` 的方法列表非空、不重复且不含 `CONNECT`；`all` 也不单独注册 `HEAD`。普通 `CONNECT` 只在顶层按 `host:port` 或 `*` 匹配。组内模型校验器在创建 `group` 时声明，不能再经 `use` 追加。

| 处理器类别 | 返回类型 | 参数与成员限定 |
| --- | --- | --- |
| 缓冲响应方法路由 | `http_response`、`Model`（`json_serializable<Model>`）或相应 `task<T>` | `(buffered_context&)` 或 `(buffered_context&, const Models&...)`；成员函数支持无引用限定、`&`、`const`、`const&` 与 `noexcept` |
| 流式响应方法路由 | `void` 或 `task<void>` | `(stream_context&)` 或 `(stream_context&, const Models&...)`；成员限定同上 |
| WebSocket（`websocket`） | `task<void>` | `(upgraded_context&, websocket&)` 或 `(upgraded_context&, websocket&, const Models&...)`；成员限定同上 |
| 隧道（`connect`、`connect_protocol`） | `task<void>` | `(upgraded_context&, http_tunnel&)` 或 `(upgraded_context&, http_tunnel&, const Models&...)`；成员限定同上 |

- **返回类型语义**：返回 `task<http_response>` / `http_response` 或 `task<Model>` / `Model`（自动经 `ruvia::response::json(model)` 序列化为 `200 application/json`）的路由为缓冲响应路由（同步返回形态在未挂起路径零额外用户协程帧分配）；返回 `task<void>` / `void` 的方法路由为响应流路由，处理器通过 [`c.response().stream()` / `stream_text()` / `stream_sse()` / `send()`](#api-context-h) 输出；WebSocket/隧道处理器在握手完成后运行，接收 `(upgraded_context&, websocket&)` 或 `(upgraded_context&, http_tunnel&)`（以及可选已校验模型）。

<a id="api-dispatch-configuration-h"></a>

### 6.2 `dispatch_configuration.h`：宿主共享分发配置

源码：[`dispatch_configuration.h`](../ruvia-web/include/ruvia/dispatch_configuration.h)

[`application`](#api-app-h)、[`http_server`、`http_server_group`](#api-http-server-h)、[`test_app`](#api-test-app-h) 和 [`router`](#api-router-h) 均以 CRTP 公开继承 `dispatch_configuration<host_type>`。五者共用路由装配、中间件、Worker 状态、静态根发布者、全局与前缀回退、限流和安装器入口。构造函数私有，仅宿主可构造。

- **生命周期守卫**：`application` 只在停机时接受配置；独立宿主只在 `start` 冷任务尚未封存配置且未请求停止时接受配置；`test_app` 须在首次 `dispatch()` 前配置，`router` 须在所属 Worker 上 `freeze()` 前配置。守卫拒绝时抛 `std::logic_error`。
- **安装范围**：除 `router` 外，四种宿主可安装能力目录变更。`router` 不托管客户端，只能借入同 Worker 客户端；`test_app` 同时支持托管和借入。`bind_client` 不修改宿主目录，也不转移客户端的启动与收尾责任。
- **清除与析构**：`clear_middlewares()`、`clear_worker_states()`、`clear_error_handler()` / `clear_error_handlers()`、`clear_not_found_handler()` / `clear_not_found_handlers()` 与 `clear_rate_limit()` 清除对应设置；被清除的处理器在宿主释放守卫后才销毁，其析构函数可重入宿主。
- `template<class T> host_type& controller() &` 要求 `T` 满足[控制器契约](#api-routes-h)。注册时同步调用 `T::routes`，不提前构造实例。返回宿主自身，可链式注册多个控制器。
- `host_type& clear_routes() &` 清空已声明的路由，不清中间件、回退、静态根或监听分发策略。
- `use_at` 按解码后的完整路径段匹配，忽略末尾斜杠；`/admin` 匹配 `/%61dmin/x` 而非 `/administrator`。`/` 不是有效作用域。`on_error_at` / `on_not_found_at` 取最深前缀，拒绝等价重复和空处理器。
- `use_worker_state<T>` 每种类型只能注册一次，空工厂或重复注册抛 `std::invalid_argument`。同一工厂可能由多个 Worker 并发调用；各自在本线程按注册顺序构造，允许直接返回不可移动对象。启动失败逆序销毁。
- `set_static_root` 可共享有效的[发布者](#api-static-root-h)，不重复刷新。除 `router` 外也可传配置，校验失败保留原值；`run()` / `start()` 时扫描，`test_app` 首次分发时扫描且不启动定时器。

<a id="api-router-h"></a>

### 6.3 `router.h`：显式路由器

源码：[`router.h`](../ruvia-web/include/ruvia/router.h)

- **独立路由引擎**：显式拥有、worker 本地，不依赖 `application`。公有继承 `dispatch_configuration<router>`，与其他四大宿主一致，**通过 `.controller<T>()` 装配路由并经 `.clear_routes()` 清空**，共享同一 `compiled_route_plan` 路由编译与分发引擎（参数、HEAD 回退、OPTIONS/405/501、single-shot 中间件、限流、错误处理、URL 生成、缓冲子请求）。
- **线程模型**：在所属 worker 上配置并 `freeze()`，再在同一 worker 的 `request_stream` 回调中 `co_await dispatch(stream)`。控制器与中间件实例属于本 router，并发请求只在该 worker 上交错；每个 worker 一个 router。
- **输出互斥**：文件发送已占用输出通道时，即使响应头尚未提交，也不能再对该请求调用 `dispatch(stream)`。重叠分发抛 `std::logic_error`，不接管原发送。
- **寿命**：router 保留其 worker；配置、封存以及最后一个所有者的析构都在该 worker 上执行。控制器与中间件借用的对象须覆盖全部分发。分发任务保留已封存状态，router 门面不必长于该任务，但请求必须长于它。
- **正文上限**：`dispatch(stream)` 接管前已读取的原始字节和已解码字节分别计入对应上限。已超限时直接按 `413` 处理；后续读取沿用收紧后的上限，不重置计数。
- **不可复制、不可移动**：拷贝/移动构造与赋值全部 `= delete`，按地址固定持有。

```cpp
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"

class items_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/items/:id", &items_controller::show);
        r.post("/items", &items_controller::create, ruvia::body_limit(4096));
        r.get("/health", &items_controller::health);
        r.websocket("/ws", &items_controller::echo);
    }

private:
    ruvia::http_response show(ruvia::buffered_context& c) {
        return ruvia::response::text(std::string(c.request().param("id").value()));
    }
    ruvia::http_response create(ruvia::buffered_context&) {
        return ruvia::response::body({.status_ = ruvia::http_status::created});
    }
    ruvia::task<void> health(ruvia::stream_context& c) {
        co_await c.response().stream().finish();
    }
    ruvia::task<void> echo(ruvia::upgraded_context&, ruvia::websocket& ws) {
        for (;;) {
            auto message = co_await ws.read();
            if (!message) {
                throw std::system_error(message.error(), "websocket read");
            }
            if (!*message) {
                co_return;
            }
            if (auto sent = co_await ws.send_borrowed(**message); !sent) {
                throw std::system_error(sent.error(), "websocket echo");
            }
        }
    }
};

// 复用 6.1 中的 users_controller。
// 位于所属 worker 的服务协程内；server.shutdown() 完成前保持 rt 存活。
ruvia::router rt(worker);
rt.set_rate_limit({.rule_ = ruvia::rate_limit_rule::per_second(100)});
rt.controller<users_controller>().controller<items_controller>();
rt.freeze();
ruvia::http_server server(worker,
    {.request_stream_ = [&](ruvia::request_stream& stream) { return rt.dispatch(stream); }});
server.append_listener({
    .address_ = "127.0.0.1",
    .service_ = ruvia::http_service{.port_ = 8080, .dispatch_ = ruvia::http_dispatch::request_stream},
});
```

- **注册与封存**：`controller<T>()` 与 `clear_routes()` 仅限所属 Worker 在 `freeze()` 前执行，否则抛 `std::logic_error`。`freeze()` 成功后配置封存为只读。
- **运行时路径约束**：`r.get("/:page", &pages_controller::show, ruvia::where("page", matches_page))` 与 `r.group("/:admin", ruvia::where("admin", matches_admin), ...)` 中的 `where` 谓词可用捕获配置的闭包。谓词被路由计划持有，须支持跨 Worker 并发只读调用，引用捕获必须覆盖分发寿命；不要在谓词中阻塞或保留传入的视图。
- **升级路由**：WebSocket/隧道路由的中间件链终端经 `request_stream::accept_websocket()` / `accept_tunnel()` 握手（CONNECT 回 `200`，HTTP/1.1 Upgrade 回 `101`），再以已协商上下文与会话对象运行处理器；握手被拒绝或请求未提供升级时回答 `400`，不运行处理器。见 [`request_stream.h`](#api-request-stream-h)。
- **借入客户端与状态**：`.install(ruvia::bind_client(client, alias))` 与 `bind_worker_state` 把调用方拥有的客户端/状态借给本 router 分发的请求，使 `ruvia::http(c, alias)`、`ruvia::db(c, alias)`、`ruvia::redis(c, alias)`、`c.worker_state<T>()` 以及 [`session_middleware`](#api-session-h) 等可用。同类客户端按别名、状态按类型优先选用 router 的显式绑定；未命中时回退到宿主注册。
- **借入约束**：客户端必须运行在本 router 的 worker 上（否则 `std::invalid_argument`）；同类别别名唯一，`"default"` 为无别名查找所指；客户端与状态须覆盖全部分发——在服务本 router 的宿主 shutdown 完成后才关闭或销毁。

`freeze()` 失败后仍可编辑配置，成功后重复冻结是逻辑错误。每个请求只能在选择响应前 `dispatch()` 一次；冷操作保留 router 状态，不能活过请求。

<a id="api-route-handler-h"></a>

### 6.4 `route_handler.h`：路由处理器返回类型约束

源码：[`route_handler.h`](../ruvia-web/include/ruvia/route_handler.h)

- `valid_http_handler_return<T>`：编译期检查 HTTP 处理器的返回类型：`void`、`http_response`、可在处理器返回后编码的拥有型 JSON 值，或这三类结果的 `task`。隐式 JSON 响应拒绝所有引用返回（包括 `const T&` 和 `T&&`），也拒绝视图及递归包含借用字段的模型、容器与联合体

调用方可只包含此头来约束路由处理器返回类型，无需创建宿主。路由按外层组到内层组再到路由的顺序合并模型校验器（及 `post` / `put` / `patch` 的自动 `json_body<M>`）；处理器可按此顺序接收模型的 `const&`，也可只执行校验而不接收模型。模型引用只在相应中间件的下游调用期间有效。

**响应寿命**：`return ruvia::response::json(view);` 在局部所有者销毁前同步完成编码，响应独立拥有正文。`std::string_view`、只读 `span`、`json_value_view` / `json_object_view` 和 `project_as` 借用视图（`model_projection_view`）都适用。`return model;` / `co_return model;` 则由框架稍后经 `ruvia::response::json(...)` 编码；按值返回拥有型 `RUVIA_MODEL`（含 SQL/Redis 实体与 `model_array<M>`）、`json_value` / `json_object` 或[拥有型投影 `project_as<Out>(std::move(rows))`](#api-model-json-h)。从动态视图提取独立结果可用 `view.get<ruvia::json_value>()`，须处理预算不足等导致的空值。

<a id="web-context"></a>

## 7. 请求上下文、响应与 HTTP 错误

<a id="api-context-h"></a>

### 7.1 `context.h`：正交分面请求上下文

源码：[`context.h`](../ruvia-web/include/ruvia/context.h)

示例：[`http_server.cpp`](../examples/http_server.cpp)

中间件用 `context`，路由按[处理器种类](#api-routes-h)接收 `buffered_context`、`stream_context` 或 `upgraded_context`。四者不能互转，只借用到请求结束。缓冲和流式路由都能流读请求体；握手后只交付升级上下文和会话。

`c.request()` 只读，`c.body()` 推进正文，`c.response()` 管理响应，`c.transport()` 操作连接。使用模型读取器时另含 [model_binding.h](#api-model-binding-h)，访问连接信息另含 [connection_info.h](#api-connection-info-h)。路由器优先用本地状态和客户端别名，缺失时回退宿主。

**读取请求**

```cpp
class records_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/records/:id", &records_controller::show);
        r.post("/records", &records_controller::create);
    }

private:
    ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c);
    ruvia::http_response create(ruvia::buffered_context&);
};

ruvia::task<ruvia::http_response> records_controller::show(ruvia::buffered_context& c) {
    const auto id = c.request().param<std::uint64_t>("id");
    if (!id) {
        co_return ruvia::response::error(id.error());
    }
    const auto verbose = c.request().query<bool>("verbose");
    if (!verbose) {
        co_return ruvia::response::error(verbose.error());
    }
    [[maybe_unused]] const auto lang = c.request().negotiate(ruvia::context_request::negotiable_field::language, {"en", "zh"});
    const auto body = co_await c.body().read_text();                    // 视图借用 context
    co_return ruvia::response::text(std::string(body), {.status_ = ruvia::http_status::ok});
}
```

- **类型化参数**：`param<T>` / `query<T>` 支持标准整数（`request_integer` / `standard_integer`）、`bool` 与浮点（`std::floating_point`），返回 `tl::expected<std::optional<T>, request_param_error>`；缺失为含 `std::nullopt` 的成功值，存在但非法或越界返回 `request_param_error`（可隐式转为 `http_error_view` 传入 `ruvia::response::error(...)` / `c.response().respond_error(...)`，状态 `400`）。
- **重复字段**：`header()` / `query()` / `cookie()` 取首个出现；会话 ID、CSRF 令牌等安全单值字段用 `unique_cookie()` / `unique_header()` / `unique_query()`，重复时返回 `repeated` 而不选取任何一个（[`http_unique_field_lookup`](ruvia-http.md#api-http-header-h)）。
- **正文读取**：`operation` 约束读取、解码、丢弃，命中缓存也检查截止期；服务器超时独立生效。非正超时或零配额抛 `std::invalid_argument`。超时或取消抛 `std::system_error`，保留已收字节供重试。

**构造与选择响应**

```cpp
ruvia::http_response records_controller::create(ruvia::buffered_context&) {
    const std::array headers{ruvia::http_header_view{"X-Custom", "value"}};
    const std::array cookies{
        ruvia::set_cookie_options{.name_ = "sid", .value_ = "v", .secret_ = "0123456789abcdef0123456789abcdef"},
        ruvia::set_cookie_options{.name_ = "legacy", .attributes_ = {.max_age_ = std::chrono::seconds{0}}},
    };
    std::string body("created\n");
    return ruvia::response::text(std::move(body), {.status_ = ruvia::http_status::created, .headers_ = headers, .cookies_ = cookies});
}
```

- **工厂只构造**：`ruvia::response::body` / `text` / `json` / `json_raw` / `html` / `redirect` / `error` / `health` / `readiness` 返回独立 `http_response`；由缓冲处理器 `co_return`，或在中间件中交给 `c.response().set(...)`。每次构造只带本次 `response_options`，不继承其他响应。
- **字段覆盖规则**：`headers_` 中某名称的首行替换工厂已有同名字段，其后同名行追加（ASCII 不区分大小写）；工厂自行决定的字段（`redirect` 的 `extra.status_` / `Location`，`error` 的 `extra.status_` / `Content-Type`，健康/就绪响应的 `extra.status_`）由调用方提供时抛 `std::invalid_argument`。
- **三种编辑面**：`c.response().set(http_response&&)` 替换选定响应（丢弃旧响应全部字段，仅中间件 `context`）；`c.response().edit()` 只修改当前已选响应（仅中间件 `context`）；`c.response().overrides()` 返回 `context_response_overrides` 跨替换策略（支持 `header` / `priority` / `remove_header` / `set_cookie`，**不含 `status()`**），在缓冲交付、流提交或升级握手时应用一次，同名字段覆盖处理器的值，**也作用于错误响应**。需要跨 `next()` 保留的字段写入 `c.response().overrides()`；`Content-Range`、`ETag` 等表示相关字段不要放入策略。
- **提交后**：响应头一旦提交（缓冲交付、流 commit、升级），任何 editor 修改、`c.response().set(...)` 替换都抛 `std::logic_error`。
- **Cookie**：`set_cookie_options::secret_` 非空写入 HMAC 签名值，由 `c.request().signed_cookie()` 读回；`attributes_.max_age_ = 0s` 删除 Cookie（写为 `Expires=cookie_deletion_expires`）。

**协议高级能力**

| 能力 | 用法 |
| --- | --- |
| 1xx 临时响应 | `co_await c.transport().inform(ruvia::http_interim_response_head(...))`，如 `103 Early Hints`；最终头提交后启动抛异常 |
| 响应优先级 | `response_options::priority_`、`c.response().edit().priority(...)`、`c.response().overrides().priority(...)`；客户端请求优先级读 `c.request().priority()` |
| Server Push | `c.transport().push(http_request_head_view)`（HTTP/2），成功只表示已排入推送承诺；在首次发送响应头时才占用对端并发额度 |
| ORIGIN / ALTSVC | `c.transport().advertise_origins(origins)`（HTTP/2、HTTP/3，需 TLS，返回 `bool`）、`c.transport().advertise_alternative_service(value)`（HTTP/2，返回 `bool`） |
| 0-RTT 来源 | `c.transport().early_data()` |
| 请求 trailer | 正文读到 EOF 后 `c.body().trailers()` / `c.body().trailer(name)`；trailer 不替换初始头、不影响路由选择 |

**请求级状态与子请求**

```cpp
class auth_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        current_user user{.id_ = "u_100"};
        const auto binding = c.state().bind(user);         // 按地址绑定，不复制
        co_await next_value();                             // 下游 c.state().get<current_user>() / try_get<current_user>()
    }                                                      // 此处解绑
};

auto sub = co_await c.dispatch({.method_ = "GET", .target_ = "/api/internal/profile"});
// sub.status(), sub.body(), sub.header("Content-Type")
```

- **请求状态**：绑定对象与返回句柄都须留在中间件协程帧内跨越 `co_await next_value()`；绑定临时对象编译期拒绝；同一类型一个槽，内层再次绑定遮蔽外层直到内层句柄销毁。处理器的[模型参数](#api-model-binding-h)只接受路由校验器产生的值。
- **子请求**：`dispatch()` 在当前 worker 重入不可变路由表，鉴权、校验与中间件在新 context 中运行；只接受 origin-form 目标与缓冲请求/响应正文，不查询宿主挂载的静态目录或 SPA 回退。输入在返回冷操作前复制。取消合并 `stop_token_` 与调用方 context 的 token；继承父请求的绝对截止时间，不会重新获得一整段 `handler_timeout_`。子请求自己的期限先到时返回 503 `handler_timeout`，不取消父请求。
- **继承边界**：最多嵌套 8 层。子请求沿用调用 `dispatch()` 时的路由表、Worker 资源及 router 覆盖，即使稍后才启动冷任务也不切换到外层路由。子请求继承连接身份（包括已解析的可信代理信息）、`early_data()` 与出站 I/O 计量。每层独立匹配路由并应用自己的正文上限，不继承父请求的参数、字段缓存、状态绑定、已校验模型、正文流、trailer、响应策略或升级通道。`worker_stop_token()` 仍只观察 Worker 停机。
- **子请求的 `406` 回退**：`dispatch()` 等待应用错误处理器完成；若它返回文件正文，抛 `std::logic_error`，不将文件当作缓冲正文交付。

<a id="api-context-dispatch-h"></a>

#### 子请求

源码：[ruvia/context_dispatch.h](../ruvia-web/include/ruvia/context_dispatch.h)

子请求在创建时保留父请求当时的绝对期限，即使到 SSE 提交后才启动也不会丢失。相对超时从任务启动起算，与该绝对期限取早者。路由匹配前已取消或已超时的子请求不执行 `where` 谓词；已取消时抛 `std::system_error`（`asio::error::operation_aborted`），仅超时时返回 `503 handler_timeout`。结果保留重复首部顺序，右值 `take_body()` 移出正文而不改状态与首部。

<a id="api-request-state-h"></a>

#### 请求状态

源码：[ruvia/request_state.h](../ruvia-web/include/ruvia/request_state.h)

`state().bind(value)` 返回作用域守卫。绑定对象要活过守卫，守卫须在状态栈销毁前逆序析构，否则 `std::terminate()`。未绑定时 `try_get<T>()` 返回空指针，`get<T>()` 抛 `std::logic_error`。独立构造的 `request_state` 不与请求共享。

<a id="api-context-response-h"></a>

#### 响应构造与覆盖

源码：[ruvia/context_response.h](../ruvia-web/include/ruvia/context_response.h)

- **选择与替换**：中间件 `set()` 替换整份缓冲响应，之后不能再启动 `next()`。`current()` 不含待应用的覆盖；无响应或已提交时 `edit()` 修改抛 `std::logic_error`。`overrides()` 跨替换保留，在缓冲交付、流提交或升级时应用一次，也作用于错误响应，不能改状态。`invoke_error` / `invoke_not_found` 只构造独立响应，`respond_*` 才在中间件中选中它。
- **元数据**：首部按序校验，`header` 默认替换，`append` 追加；显式 `forward` 保留端到端字段的接收语法。省略优先级保留 `Priority`，传空对象删除。`text` 默认 UTF-8 纯文本与 `nosniff`，保留已有设置。`body` 可接管[定长序列](ruvia-http.md#api-response-body-sequence)，不拼接成连续缓冲。
- **重定向**：保留 `%HH` 与首个 `#`，后续 `#` 编为 `%23`。拒绝 CR/LF 和 authority 中的反斜杠；HTTP(S) 与 `//` 引用须有主机且无用户信息。不能另传 `Location`。错误响应不能另传 `Content-Type`。重定向、错误和探针都拒绝 `extra.status_`；就绪探针按状态回 200 或 503。
- **文件**：静态根下传已解码相对路径，不二次解码；可覆盖预压缩协商。单文件路径含 NUL、文本路径非 UTF-8 或文件不可用回 404；阻塞池拒绝回 503。

- **转发与改写**：共用 `headers_`。先过滤源站 `Connection` 指名的字段，再按原顺序 `forward`。只改一行时用 `replace_at`，不要把整个集合重新标成生成或转发。转发的 `Set-Cookie` 保留同名行；`headers_` 中本地生成的 Cookie 名称区分大小写，重名即抛 `std::invalid_argument`，即使路径不同（[RFC 10025 §4.1.1](https://www.rfc-editor.org/rfc/rfc10025.html#section-4.1.1)）。另传 `cookies_` 则按 Cookie 名整体覆盖。

- **文件路径**：文本路径和原生路径都要有具名所有者，调用时复制原生形式（Windows 文本转 UTF-16）。

<a id="api-context-request-h"></a>

#### `ruvia::context_request`

源码：[ruvia/context_request.h](../ruvia-web/include/ruvia/context_request.h)

- `host()` 优先取 authority，否则取唯一 `Host`。`raw_query()` 不含 `?`，不解码 `%xx` 或 `+`。`param` 和 `query` 取首个已解码值，字段列表保留重复和原顺序。
- `negotiate` 按客户端权重选择，平局按服务器顺序，未提供字段取首项，无匹配返回空；结果借用候选文本。
- `signed_cookie` 用唯一值验签，成功返回原值视图。缺失、重复、值超过 64 KiB、格式或签名不符返回空。名称不是合法 token、超过 64 KiB 或本地密钥不合规同步抛 `std::invalid_argument`。签发和轮换见[签名 Cookie](#api-cookie-signing-h)。

<a id="api-response-send-h"></a>

#### `"ruvia/response_send.h"`：本地发送结果与进度

源码：[ruvia/response_send.h](../ruvia-web/include/ruvia/response_send.h)

**等待完整响应**：`buffered_context_response::file()` / `static_file()` 只构造响应。要在流式处理器或 `request_stream` 内获知发送结果，使用 `stream.response().send(...)`、`stream.response().send_file(...)` 或 `stream.response().send_static_file(...)`；每个请求只能提交一次。

```cpp
// 以下是供处理器或请求流回调调用的辅助函数，不直接绑定到路由。
ruvia::task<std::uint64_t> send_report(ruvia::stream_context& stream) {
    const auto sent = co_await stream.response().send_file({.path_ = "public/report.pdf"});
    // 本例只统计 200 的正文，不把 404 错误页或 206 范围计入完整下载。
    co_return sent.status_ == ruvia::http_status::ok ? sent.body_bytes_ : 0;
}

ruvia::task<void> cached(ruvia::request_stream& stream, ruvia::shared_bytes bytes) {
    auto resp = ruvia::response::body(std::move(bytes));
    (void)co_await stream.response().send(std::move(resp));
}

ruvia::task<void> bundle(ruvia::stream_context& stream, ruvia::shared_bytes title,
                         ruvia::shared_bytes payload) {
    ruvia::response_body_sequence body;
    body.append(std::move(title));
    body.append("\n");
    body.append(std::move(payload));
    (void)co_await stream.response().send(ruvia::response::body(std::move(body)));
}
```

- **结果**：`response_send_result::status_`（`http_status_code`）是最终写出的状态，包括缺失文件的 `404` 等错误响应；`body_bytes_`（`std::uint64_t`）为内容编码后的正文长度，多范围含边界和各段字段，不含响应头、传输分帧、TLS 或 QUIC 开销。HEAD、304 及其他无正文响应计零，不采用其声明的表示长度。
- **完成点**：HTTP/1 等待 TCP/TLS 写操作完成；HTTP/2 等待含本流 END_STREAM 的 socket 写批次完成；HTTP/3 等待携带本流最终偏移及 FIN 的报文完成本地 UDP 发送。均不代表对端确认或应用已读取。QUIC 仍可为重传保留共享数据，直到确认或流释放。
- **定长文件与分段正文**：HTTP/2 发送最后一块正文后，即使连接或流的可用窗口恰好归零，也无需对端再发 `WINDOW_UPDATE` 才能结束响应。HTTP/2、HTTP/3 在交付最后一块前仍会校验末尾的零长度文件区间；校验失败时重置已提交的流。
- **失败**：超时、停止或传输失败抛异常，不返回成功结果。启动前已停止不会提交；进行中的输出中断按 [9.2](#api-streaming-h) 处理。捕获异常后可用 `stream.response().send_progress()` 读取已经确认的前缀。文件短读或快照校验失败会中断发送；已提交后不能改发错误页。
- **文件 I/O**：打开及快照校验需要阻塞池。Linux 明文 HTTP/1 的定长单文件区间可用 `sendfile`。阻塞池排队、等待 socket 可写和重试共享写入无进展期限，只有实际写入才续期。取消后仍等待在途操作退出，`send_progress()` 计入已经写出的前缀。Windows 使用重叠 I/O 与 IOCP，明文 HTTP/1 的大单文件区间可走 `TransmitFile`。不支持原生发送时从尚未发送的偏移继续位置读。
- **缓存与文件**：`shared_bytes` 只免去应用交接与切片的正文复制，所有别名都必须保持字节不变。协议分帧、压缩、加密仍可能复制。静态索引文件在 `stream_context` 上直接用 `co_await stream.response().send_static_file(root, options)` 发送并等待本地写出完成。

**`response_send_progress`**：当前一次响应输出的值快照。`send()`、`send_file()` 和流式响应的准备开始时重新计时。`access_log_record::send_progress()` 也覆盖普通缓冲响应，不必改写处理器。

| 字段 | 类型 | 口径 |
| --- | --- | --- |
| `state_` | `response_send_state` | `idle` 尚未启动；`preparing` 准备响应；`sending` 正在写出或等待；`completed` 本地发送完成；`failed` 本次输出失败 |
| `expected_body_bytes_` | `std::optional<std::uint64_t>` | 已知的编码后正文长度；无正文为 0，尚未确定或不定长时为空 |
| `body_bytes_` | `std::uint64_t` | 已完成本地写入的正文前缀，口径同 `response_send_result`；不把排队、未确认的在途字节计为成功 |
| `prepare_micros_` / `send_micros_` | `std::uint64_t` | 准备与发送耗时（微秒），流式发送包括等待生产者的时间 |
| `first_body_micros_` | `std::optional<std::uint64_t>` | 从准备开始到首次确认非空正文写入；没有正文写出时为空 |
| `file_io_micros_` / `backpressure_micros_` | `std::uint64_t` | 文件源 I/O 及等待写入、额度或完成的分项耗时（微秒），已包含在上述阶段内，不再相加 |

- **文件响应与错误**：`file()`、`static_file()` 与 `send_file()` 均在调用点验证 `head`（非法状态或首部抛 `std::invalid_argument`）。`head.status_` 只决定完整文件响应的状态（缺省为 `200`）；条件和范围响应保留其状态。预条件失败返回 `412 precondition_failed`。这些请求与文件错误由 `on_error` 或默认处理器生成响应，不使用文件的 `head`；分配失败、回调等异常仍按接口边界传播。
- **文件条件请求**：`file()` 与 `static_file()` 按实际发布的 `ETag` / `Last-Modified` 处理预条件（RFC 9110 §13）。`Last-Modified`（包括 `head.headers_` 提供的值）晚于 `Date` 时取 `Date`；未指定 `Date` 时以生成响应的当前时间为上限（§8.8.2.1）。截取上限和比较条件日期均保留闰秒 `:60`，不把它当作前一秒或次日零点。
- **静态文件变体**：自动选中预压缩表示后，`static_file()` 用变体自己的 `ETag` 处理条件请求和续传，不沿用原文件的强标签；关闭自动验证器时不生成替代标签。显式弱标签可跨表示保留，但不能授权 `If-Range`（RFC 9110 §§8.8.3.3、13.1.5）。若 `head.headers_` 已指定 `Content-Encoding`，它描述原文件本身，不再选择额外的压缩变体。启用协商时，客户端不接受该编码则返回 `406`。
- **文件范围**：显式 `Content-Encoding` 和自动选择的预压缩表示共用分段规则。自动生成的单段 `206` 与 `416` 的 `Content-Range` 以选定表示为准，不由 `head.headers_` 覆盖；未编码的多范围响应仅在各段携带 `Content-Range`。已编码表示的多范围返回完整表示。
  - `If-Range` 命中后的 `206` 省略 `Last-Modified` 和 `Content-Language`；单段省略 `Content-Type`，保留实际编码；多段仍有外层 `multipart/byteranges` 和各段的媒体类型。`ETag`、`Content-Location` 等必需字段不受影响（RFC 9110 §15.3.7）。
  - 截取部分字节、生成多段响应、自动选择预压缩变体或返回 `416` 时，不沿用原文件的 `Content-Length`，由发送端按实际正文定长。
  - 空正文 `416` 不沿用文件的 `Content-Type`、`Content-Encoding`、`Content-Language`、`Content-Location` 或 `Content-Disposition`，`Content-Range` 仍使用所选表示的总长度。
- **文件摘要**：`head.headers_` 的摘要描述原文件。发送完整文件（含覆盖全部字节的单段范围）时保留；HEAD、截取部分字节或生成多段响应时移除 `Content-Digest` 和 `Content-MD5`，保留选定表示的 `Repr-Digest` 和 `Digest`（RFC 9530 §§2–3）。自动选择预压缩变体、生成 `304` 或 `416` 时不沿用这四个摘要。

#### 正文状态与传输控制

- 同时只能有一个消费者。`read_text` / `read_bytes` 复用解码缓存，`read_string` 返回副本。缓冲后启动流直接得 EOF，丢弃不清缓存；重复丢弃无操作。重叠消费、已丢弃未缓存正文或上次非中断失败后再读抛 `std::logic_error`。
- `discard_or_close` 有界丢弃，读到 EOF 才返回 `true`，失败标记不可复用。缓冲 multipart 可解码内容编码；流式 multipart 遇编码回 415，编码头非法回 400。到 EOF 后再取 trailer。
- `early_data()` 标记重放风险，既包括本跳 0-RTT，也包括任意 `Early-Data` 首部，子请求继承。`abort()` 断开整条连接；`reset_stream` 只终结当前流（HTTP/1 关闭连接），显式错误码必须匹配协议。
- `inform` 写失败直接抛 `std::system_error`。HTTP/2 推送被禁或无槽位返回 `false`，请求非法、`no-store` 或字段超限抛 `std::invalid_argument`；发首部时无额度只[取消推送流](ruvia-http.md#api-http2-connection-h)。HTTP/2 ALTSVC 无法排队返回 `false`，值非法或超帧上限抛 `std::invalid_argument`。

- `file`、`static_file`、`invoke_error`、`respond_error` 返回前保存输入，但任务不能活过请求或[原始回调](#api-request-stream-h)；作用域结束后启动抛 `std::logic_error`。

> 会话访问通过自由函数 [`ruvia::session(c)` / `ruvia::try_session(c)`](#api-session-h) 统一作用于全部四个上下文；命令式模型读取通过 [`"ruvia/model_binding.h"`](#api-model-binding-h) 中的自由函数 `ruvia::read_json<T>(c)`、`read_form<T>(c)`、`read_query<T>(c)` 等执行。

#### 升级后的取消

已协商 WebSocket 与 CONNECT / 扩展 CONNECT 隧道路由统一接收同级 `final` 上下文 `upgraded_context&`（配合 `websocket&` 或 `http_tunnel&`），仅保留升级后真实有效的只读请求元数据、状态绑定、日志属性与连接/Worker 服务，不暴露升级后已失效的缓冲响应或流式写入接口。继承 `worker_services_access<upgraded_context>`（以及 `ruvia::http(c)` / `ruvia::db(c)` / `ruvia::redis(c)` / `ruvia::session(c)` / `ruvia::try_session(c)`）。

`worker_stop_token()` 只观察 Worker 停止，`stop_token()` 也观察请求取消。

<a id="api-connection-info-h"></a>

### 7.2 `connection_info.h`：请求连接元数据

源码：[`connection_info.h`](../ruvia-web/include/ruvia/connection_info.h)

`connection_info`：来自服务器适配器的请求级连接元数据（不在 HTTP 消息字节中），由 `c.transport().connection()`、`stream.transport().connection()` 与 `upgraded_context::transport().connection()` 返回只读引用；`context.h` 仅前置声明 `connection_info`，需要读取其成员的调用方按需包含本头。可直接读取 `connection_id()`、`local()`、`remote()`，或用 `endpoint_snapshot()` 取得独立的 [`connection_endpoints`](#api-connection-transport-h) 值；该快照不包含转发后的 `client()` 或借用的 TLS 信息。`connection_info` 满足 `noexcept` 拷贝/移动构造与赋值，构造私有。

`remote()` 包含 PROXY 源覆盖。仅从可信对端采纳转发头，此时 `client()` 报告转发地址、端口 0；`scheme()` 可反映代理终止的 TLS，`tls()` 只描述本跳。跨请求保留端点用 `endpoint_snapshot()`。

<a id="api-http-error-h"></a>

### 7.3 `http_error.h`：应用错误值与错误处理器

源码：[`http_error.h`](../ruvia-web/include/ruvia/http_error.h)

- `http_error_view` 借用文本和诊断，跨异步边界用 `to_owned()`。`request_param_error` 与 `request_bind_error` 都能转为该视图。
- **异常到响应的分类**：底层未捕获异常或 `respond_error` 如何映射、`on_error` 自身抛错的回退等见 [错误模型](#web-errors)；本节只定义类型契约与默认正文。
- **规范化**：生成默认错误响应与调用错误处理器前，错误信息按下表规范化：

| 输入 | 规范化结果 |
| --- | --- |
| `status` 不是 4xx/5xx | 抛 `std::invalid_argument` |
| `status_text` 为空或不是合法头值 | 状态的标准原因短语；扩展状态无原因短语时为 `"HTTP Error"` |
| `code` 为空 | `default_error_code(status)` |
| `message` 为空 | 规范化后的 `status_text` |

- **默认正文**：`Content-Type: application/problem+json`，JSON 字段依次为 `type`（`"about:blank"`）、`title`（标准原因短语，缺失为 `"HTTP Error"`）、`status`、`detail`（message）、`code`；有校验 issues 时追加 `errors` 数组，元素为 `{field, code, message}`。

```cpp
// 缓冲路由：直接返回错误响应（或中间件中 co_await c.response().respond_error(...) 走 on_error 格式化）
co_return ruvia::response::error({.status_ = ruvia::http_status::not_found, .code_ = "user_not_found"});

// 流式路由或中间件中异步走 on_error：
co_await c.response().respond_error({.status_ = ruvia::http_status::bad_request, .code_ = "bad_input", .message_ = "name is required"});

app.on_error([](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
    c.response().overrides().header("X-Error", "true");
    co_return ruvia::response::error(error);
});
app.on_error_at({.prefix_ = "/api", .handler_ = &api_error});
```

未映射的 5xx 用 `internal_error`，其余用 `bad_request`。`exception_text` 返回 UTF-8；空异常返回空串，非标准异常返回 `non-standard exception`。

`validation_issue` 与 `validation_issue_options` 定义于 [`"ruvia/validation_issue.h"`](#api-validation-issue-h) 并被本头引入：每段文本仅保留不超过 `max_validation_text_bytes` 的最长合法 UTF-8 前缀，公开收集入口为 [`validator`](#api-model-rules-h)。

`http_error_view`：支持指定初始化的非拥有错误元数据视图（`borrowed_text`、`borrowed_span` 与 `borrowed_validation_issues` 自动拒绝临时拥有型字符串/容器）；提供 `status()`、`status_text()`、`code()`、`message()`、`details()`、`validation_issues()`、`accepted_codings()`、`allowed_methods()`、`has_allowed_methods()` 访问器及显式拥有化 `http_error_value to_owned() const`。

- `validation_issues_`：校验诊断
- `allowed_methods_`：`405` 的 `http_methods_view`，同时借用已注册的扩展方法并携带标准方法位掩码（含隐式 `HEAD`/`OPTIONS` 及静态文件支持的方法）。原先分传的位掩码与扩展列表改用 `{mask, extensions}`，手工构造可直接传 `http_methods` 左值。跨异步边界保留时使用 `to_owned()`。

`on_error` 可直接检查结构化 `error.allowed_methods().contains("PROPFIND")`、`error.allowed_methods().extensions()` 与 `error.has_allowed_methods()`，无需手拆字符串。无论是路由自动触发的 `405`，还是业务主动调用 `ruvia::response::error` / `c.response().respond_error` / `c.response().invoke_error` 传入携带允许方法集的 `405` `http_error_view`，只要最终响应仍为 `405` 且业务未自行设置 `Allow`，框架都会经 `http_response::allow_methods` 自动补齐规范的 `Allow` 头；若 `on_error` 将状态改为 `404` 等非 `405` 状态，自动补入的 `Allow` 会被移除（业务显式设置的 `Allow` 原样保留）。

手工构造 `405` 且没有提供方法集时，须显式设置 `Allow`（可用 `allow_methods({})` 表示暂不允许任何方法）。`401` 和 `407` 分别须提供 `WWW-Authenticate` 和 `Proxy-Authenticate` 质询。写出器不会猜测认证方案或允许的方法；缺少必需字段的响应头不能提交。

<a id="web-middleware"></a>

## 8. 中间件、安全、限流与会话

<a id="api-middleware-h"></a>

### 8.1 `middleware.h`：中间件协议与路由策略

源码：[`middleware.h`](../ruvia-web/include/ruvia/middleware.h)

示例：[`http_server.cpp`](../examples/http_server.cpp)

- **中间件**：任何 `final` 类，带公开成员 `task<void> invoke(context&, next&)`（可为 `const`），不继承任何基类。框架通过每类型入口组合它，并从静态成员读取路由属性。
- **单一响应路径**：自行产生响应的中间件在返回前调用 `c.response().set(...)`；否则必须 `co_await next_value()`。两者都没做时，分发以 `std::logic_error`（“context is not finalized”）失败。
- **实例与作用域**：每次 `use` / `use_at` 注册在每个 Worker 上各有一个实例，所有适用的请求共用它。组和路由中间件则按 Worker、路由和方法分别实例化；同一次 `on` 或 `all` 注册的不同方法也不共享实例。重复注册同一类型不会合并实例。
- **冷任务**：CORS、CSRF、安全响应头、限流、JWT 认证和模型绑定中间件的 `invoke()` 任务绑定当前请求。调用后移动中间件不改变已取得任务的策略；请求结束时，尚未启动的任务失效。仍须在当前中间件帧内等待 `next`。
- **按类型注册**：`use<T>(args...)` / `use_at<T>(opts, args...)` 在注册时保存衰减后的实参，Worker 装配路由时以这些值的 `const&` 构造 `T`。不能从这些常量引用构造 `T` 时编译失败。无参注册与路由模板修饰符要求类型可默认构造。
- **按值注册**：`use(mw)`、`use_at(opts, mw)` 和组、路由的值修饰符要求 `std::copy_constructible<M>`。注册时保存不可变原型，Worker 装配路由时拷贝构造各实例（安全/会话中间件底层以 `std::shared_ptr<const state>` 共享不可变状态，且含密钥状态在析构时自动以 `OPENSSL_cleanse` 清零）。即使类型没有数据成员，也不会改调用户定义的默认构造函数。用工厂构造后按值注册的 `session_middleware` 每次拷贝都会重新调用工厂，保持 `session_store` 隔离。
- **包含要求**：本头只前向声明 `context`（在中间件实现中操作 `context` 成员时按需包含 [`"ruvia/context.h"`](#api-context-h)）。调用 `use<T>()` / `use_at<T>()` 只需包含对应宿主头（`app.h`、`http_server.h`、`router.h` 或 `test_app.h`，均已包含 [`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)）；内置中间件头已带齐。

#### `next` 的调用状态

| 状态 | 触发 | 结果 |
| --- | --- | --- |
| 就绪 | 本帧首次调用 `next_value()` 且尚无响应 | 运行下游（后续中间件与处理器） |
| 重复 | 同一帧第二次调用 `next_value()`，或同一 awaitable 再次等待 | 不运行下游；以 `std::logic_error` 记为 `c.exception()`，选定 500 响应，code `next_called_multiple_times` |
| 已 `set` 后 | `c.response().set(...)` 之后调用 `next_value()` | 不运行下游；500，code `next_called_after_response` |
| 过期 | 内层中间件已经返回，仍在同一条链的外层后处理中调用该内层的 `next` | 立即完成，不运行下游，也不改变响应 |

`next` 与它返回的 awaitable 都是借用对象。只在本次中间件链执行期间有效，不能交给并发任务或带出请求。

- **下游失败被包含**：经 `next()` 运行的下游抛出异常时不会传播到中间件；若输出尚未提交，异常按 [错误模型](#web-errors) 经 `on_error` 转为选定响应，中间件在 `co_await next_value()` 之后可通过 `c.response().current()` 与 `c.exception()` 观察；若已提交，仅记录到 `c.exception()`。
- **后处理**：`co_await next_value()` 后用 `c.response().edit()` 修改当前缓冲响应；需跨替换（含错误响应、流式提交）保留的字段在 `next()` 之前写入 `c.response().overrides()`（见 [`context.h`](#api-context-h)）。
- **请求级状态**：中间件把计算结果传给下游用 `c.state().bind(value)`，见 [`context`](#api-context-h)。

```cpp
class timing_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        c.response().overrides().header("X-Policy", "retained"); // 跨替换、含错误响应
        co_await next_value();
        if (!c.response().committed() && c.response().current() != nullptr) {
            c.response().edit().header("X-Processed", "true");
        }
    }
};
```

#### 中间件可声明的静态属性

| 静态成员 | 类型 | 作用 |
| --- | --- | --- |
| `ruvia_runs_on_unmatched_requests` | `static constexpr bool` | `true` 时该中间件也包裹 404/405/501/自动 `OPTIONS`/静态文件终端（安全头、CORS、请求 ID 等）；支持 `use<T>()` 全局注册与 `use_at` 前缀作用域注册 |
| `ruvia_request_body_limit_bytes` | `static constexpr std::size_t` | 必须为正。只能在组或路由上声明，服务器在接收正文**之前**读取；与其他正文上限取最小值 |
| `ruvia_uses_route_rate_limit` | `static constexpr bool` | 标记使用路由级限流（[`rate_limit`](#api-rate-limiting-h) 使用） |

`body_limit` 必须为正，传给路由或组，不可经 `use` / `use_at` 安装。`where` 按声明顺序测试已解码的参数或尾部 `*`；空名、空回调、参数不存在或重名抛 `std::invalid_argument`。

路径仍按字面段、命名参数、尾部通配符的顺序匹配，约束未通过时继续回溯。相同方法和路径形状允许多个带约束的候选和至多一个无约束兜底。例如两个 `GET /:page` 可分别匹配当前后台和订阅路径。若同时命中多个带约束候选，则按歧义错误处理（默认 `500`），不依赖注册顺序，不执行任一处理器；谓词抛出的异常也走正常错误处理，不回退到静态文件。

<a id="api-security-middleware-h"></a>

### 8.2 `security_middleware.h`：CSRF、安全响应头与 CORS

源码：[`security_middleware.h`](../ruvia-web/include/ruvia/security_middleware.h)

示例：[`http_server.cpp`](../examples/http_server.cpp)（`csrf_middleware`）、[`runtime_ops.cpp`](../examples/runtime_ops.cpp)（`security_headers_middleware`）

#### `csrf_middleware`

- **机制**：无状态签名 double-submit-cookie（无需服务端存储，跨 `SO_REUSEPORT` worker 及会话创建/轮换可用）。签发格式为 `1a.<timestamp>.<nonce_hex>.<mac_base64url>` 的 HMAC-SHA256 时间戳令牌。安全方法（`GET`/`HEAD`/`OPTIONS`）在缺失、过期或验签失败时签发新 token Cookie（默认 `http_only_ = false`，JavaScript 可读供 SPA 回显；若设为 `true`，服务端模板或接口可通过 `try_csrf_token(c)` 获取当前令牌）；非安全方法先校验 Cookie 无重复，按 `verify_origin_` 校验 `Origin` / `Sec-Fetch-Site` 同源性（`403`，code `csrf_origin_mismatch` 或 `csrf_origin_missing`），再校验 Cookie 令牌 HMAC 与有效期及请求头中的常量时间匹配（缺失、过期或不匹配以 `403` `csrf_token_mismatch` 经 `on_error` 拒绝；Cookie 或头重复出现视同拒绝）。
- **注册位置**：挂在需要执行浏览器 XSRF 检查的控制器、组或路由上；需要构造参数时用 `use<csrf_middleware>(config)` / `use_at`。
- **边界**：依赖浏览器自定义请求头边界（Fetch CORS-safelisted 规则）与同源元数据校验；不认证用户，也不保护已被携带凭据 CORS 信任的源。部署方须保证代理不注入所选字段，且只向可信 origin 授予携带凭据的 CORS 权限。

- `cookie_name_`：token Cookie 名；禁止手工携带 `__Host-` 或 `__Secure-` 前缀
- `header_name_`：脚本主动提交 token 的自定义字段；构造时拒绝 CORS-safelisted、浏览器保留及已知自动生成/代理字段（如 `Accept`、`Content-Type`、`Origin`、`Host`、`Sec-*`、`X-Forwarded-*`，名称不区分大小写）
- `secret_`：**必填** HMAC-SHA256 签名密钥（`>= 32` 字节且 `<= hmac_max_input_size`，为空或不足 32 字节抛 `std::invalid_argument`）；单进程无需跨重启保留令牌时可显式调用 `csrf_config::generate_secret()` 生成一份共享于各 Worker 的 32 字节密钥
- `previous_secret_`：可选轮换过渡期旧 HMAC-SHA256 密钥（非空时须满足相同 `>= 32` 字节长度约束）
- `ttl_`：HMAC 令牌签发后的有效窗口（必须为正）
- `max_clock_skew_`：令牌时间戳允许的最大正时钟偏移（不可为负）
- `same_site_`：Cookie `SameSite` 属性（仅允许 `lax` 或 `strict`，拒绝 `none`）
- `http_only_`：是否为 CSRF Cookie 附加 `HttpOnly`；默认 `false` 以便脚本读取双提交，设为 `true` 时服务端可通过 `try_csrf_token(c)` 读取当前令牌
- `verify_origin_`：在非安全方法上启用 `Origin` 与 `Sec-Fetch-Site` 同源校验
- `require_origin_or_fetch_site_`：为 `true` 时，非安全请求既无 `Origin` 也无 `Sec-Fetch-Site` 直接拒绝（`csrf_origin_missing`），不退回仅凭令牌校验
- `trusted_origins_`：额外允许的跨源序列化 origin 列表（如 `"https://app.example.com"`，构造期校验格式）
- `host_prefix_on_https_` 默认启用 `__Host-` 前缀，附 `Secure`、`Path=/`，不带 `Domain`。

- `generate_secret`：使用 OpenSSL CSPRNG 生成 32 字节随机密钥（供应用在启动期生成一次后传入 `csrf_config::secret_`，避免多 Worker 模板构造各自生成互不兼容的密钥）
- `csrf_middleware`：唯一公开配置构造（无无参默认构造）；校验并复制配置，空/过短 `secret_`、非法字段名、TTL/偏移、SameSite 或 origin 抛 `std::invalid_argument`
- `csrf_middleware`：底层持有 `std::shared_ptr<const state>`（析构时自动以 `OPENSSL_cleanse` 清零 `secret_` 与 `previous_secret_`），可复制与移动构造，支持按值或经 `use<csrf_middleware>(config)` / `use_at` 注册到多 Worker 共享同一配置

#### `security_headers_middleware`

- **注册**：全局 `use<security_headers_middleware>()`（默认值）、`use<security_headers_middleware>(config)` 或前缀作用域 `use_at`。声明 `ruvia_runs_on_unmatched_requests`：作用域内 404/405 同样获得 CSP、frame 与 referrer 策略。
- **头**：`X-Content-Type-Options`、`X-Frame-Options`、`Strict-Transport-Security`（仅 TLS 请求，明文响应绝不携带）、`X-XSS-Protection: 0`、`Content-Security-Policy`、`Referrer-Policy`、`Permissions-Policy` 与自定义头；与已有响应头冲突时按 `existing_headers_` 处理。

| 枚举 | 值 | 含义 |
| --- | --- | --- |
| `xss_protection_header_policy : std::uint8_t` | `emit_disabled` | 发送 `X-XSS-Protection: 0` 关闭旧式过滤器 |
| | `omit` | 不发送该头 |
| `default_security_header_policy : std::uint8_t` | `omit` | 不发送 |
| | `emit_default` | 发送默认值 |
| `security_header_conflict_policy : std::uint8_t` | `preserve_existing` | 保留响应中已有同名头 |
| | `replace_existing` | 替换已有同名头 |

- `strict_transport_security_header_`：HSTS，仅 TLS 请求
- `custom_headers_`：附加头。构造中间件时按[响应首部](ruvia-http.md#api-http-response-headers-h)校验；名称、值非法或字段不得用于响应（如 `TE`）时抛 `std::invalid_argument`。

- `ruvia_runs_on_unmatched_requests`：也作用于未命中请求
- `security_headers_middleware`：默认配置
- `security_headers_middleware`：复制并校验不可变配置
- `security_headers_middleware`：底层持有 `std::shared_ptr<const state>`，支持按值复制到多 Worker 零冗余拷贝，不可赋值

<a id="web-cors-middleware"></a>

#### `cors_middleware`

用 `use` 全局注册在可能提前返回的中间件之前。以下两个示例分别使用纯静态规则、静态范围加动态回调：

```cpp
// 静态：只允许这个前端访问。
host.use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{
    .allowed_origins_ = ruvia::cors_origins{}.exact("https://app.example.com"),
    .allowed_methods_ = {"GET", "POST"},
    .allowed_headers_ = ruvia::cors_request_headers::named({"Content-Type"}),
});

// 动态：应用可以随时用 enabled->store(false) 停止向该源授权。
auto enabled = std::make_shared<std::atomic<bool>>(true);
other_host.use<ruvia::cors_middleware>(
    ruvia::http_cors_policy_options{
        .allowed_origins_ = ruvia::cors_origins{}.suffix("https://*.example.com:443"),
        .allowed_methods_ = {"GET", "POST"},
        .allowed_headers_ = ruvia::cors_request_headers::named({"Content-Type", "X-CSRF-Token"}),
        .expose_headers_ = {"X-Request-Id"},
        .allow_credentials_ = true,
    },
    [enabled](std::string_view origin) {
        return origin == "https://console.example.com" && enabled->load();
    });
```

- `cors_middleware`：每次请求用当前 `Origin` 判定；未设置静态源时只查回调，设置了精确源或尾缀时取**交集**。空回调、通配源与回调并用、通配源携带凭据均抛 `std::invalid_argument`
- `cors_middleware`：可按值注册；每个 Worker 复制独立的策略和回调，不可赋值
- `ruvia_runs_on_unmatched_requests`：覆盖全局或 `use_at` 作用域内的自动 `OPTIONS`、静态文件和未匹配响应
- `invoke`：先判定源，再运行下游；按最终响应应用[协议策略](ruvia-http.md#api-http-cors-h)，不替代路由、鉴权或 CSRF 检查

- 中间件只覆盖实际进入它的请求；直接处理 `request_stream` 的回调不会自动运行路由中间件。只有唯一、合法、符合静态限制的 `Origin` 才进入同步回调，每请求至多一次；输入为去除首尾空白的借用视图，包括协议允许的字面值 `"null"`。不要留存视图或阻塞 Worker；跨 Worker 共享的授权表由应用同步。回调抛异常时走中间件异常处理，不授予跨源权限。
- 两种注册方式都在最终响应（含流式提交）中接管六个受控 `Access-Control-*` 头，包括处理器和响应覆盖层已有的值，其他字段保留。响应替换沿用本请求的源判定；`c.dispatch()` 只继承宿主配置，不继承源或授权结果，子请求的中间件按自己的路由运行。缺失、重复、无效或拒绝的源均不发授权头；即使拒绝也按 `Origin` 合并 `Vary`。允许携带凭据时回显获准的具体源。CORS 只控制浏览器是否能读取响应，不阻止请求执行。
- CORS 不改变 404/405 等错误状态。获准的实际请求可读取错误响应；405 的 `Allow` 不会变成 `Access-Control-Allow-Methods`。自动 `OPTIONS` 要求资源确实支持所请求的方法；即使自定义未命中处理器返回 200，或另一个中间件扩大了 `Allow`，也不会额外授权。显式 `OPTIONS` 处理器或直接答复的 `request_stream` 回调可自行用 `Allow` 收窄许可。预检要求响应为 2xx、请求方法符合策略且符合最终响应所有 `Allow` 行合并后的方法列表（如有）、预检请求头全部获准；只返回本次请求的方法。`OPTIONS *` 不授予资源预检权限。所有 `OPTIONS` 的 `Vary` 还包含 `Access-Control-Request-Method` 和 `Access-Control-Request-Headers`。动态授权变化频繁时应谨慎设置 `max_age_` 和响应缓存时间，已缓存的答复不会触发新回调。
- `cors_middleware` 是框架唯一的 CORS 机制（底层以 `std::shared_ptr<const http_cors_policy>` 共享不可变策略）。不要在同一请求路径上叠加多个 `cors_middleware`：同一请求遇到多个策略时不合并授权，移除授权头并保留 `Vary`。

<a id="api-rate-limiting-h"></a>

### 8.3 `rate_limiting.h`：滑动窗口限流

源码：[`rate_limiting.h`](../ruvia-web/include/ruvia/rate_limiting.h)

示例：[`runtime_ops.cpp`](../examples/runtime_ops.cpp)

- **两级规则**：宿主级 [`set_rate_limit(rate_limit_config)`](#api-dispatch-configuration-h)（每个进入路由分发的请求，命中与否）与路由级纯值修饰器 `ruvia::rate_limit(rule, scope = rate_limit_scope::per_route)`（按值传入路由或分组）。两者同时生效，更严者为准；`rate_limit_scope::per_route` 为每个声明各自独立计数，`rate_limit_scope::shared` 让同一组内多个路由共享一个限流桶。
- **worker 本地**：每个 worker 独立计数，N 个 worker 最多放行 N 倍规则。
- **键**：解析后的客户端地址（[`connection_info::client()`](#api-context-h)，受可信代理配置决定）：IPv4 与 IPv4-mapped IPv6 共用点分 IPv4 键；无 scope 的 IPv6 按 `/64` 前缀（`"v6/<16 hex>"`）；有 scope 的 IPv6 按完整 128 位地址加数值 scope（`"v6s/<32 hex>/<scope>"`）；等价 IPv6 拼写不产生额外配额。
- **算法**：每个键的窗口从首个请求开始、首尾相接。请求在 `previous × 当前窗口未经过比例 + current < max_requests_` 时放行并计入 `current`；间隔两个及以上窗口时 `previous` 归零；被拒绝的请求不计数。上一窗口计数线性淡出，不能在边界两侧各用一份完整配额。
- **拒绝**：`429`（code `too_many_requests`）经应用错误处理器应答，发送 `Cache-Control: no-store`（RFC 6585 §4），并附 `Retry-After`（估计值重新放行的最早整秒）与 `X-RateLimit-Limit` / `X-RateLimit-Remaining` / `X-RateLimit-Reset`（估计值降到零的时刻）。
- **容量**：每 worker 预分配 `capacity_per_worker_` 个键槽。长度超过 64 字节的业务键使用每表独立随机密钥计算 HMAC-SHA256 摘要，不因键长直接触发溢出策略。每个键从哈希位置起只探测一段有界槽位；该段全被其他存活键占用时，即使表的其他部分空闲，也按 `overflow_policy_` 处理。最后一次放行所在窗口及其下一窗口结束后，计数归零，槽位可复用；被拒绝的请求不会延长占用。
- **独立使用**：`sliding_window_rate_limiter` 与宿主级、路由级限流共用同一套滑动窗口判定，可搭配 `format_rate_limit_address_key`、`apply_rate_limit_headers` 用于 `request_stream`、`server_connection` 或自定义维度。
- **跨 Worker 配额**：`keyed_sliding_window_rate_limiter` 可在多个 Worker 间共享同一张固定容量的计数表，按用户、租户等业务键限流。用 `rate_limit_config` 构造时可调用 `decide(key)`；只指定容量时用 `decide(key, rule, scope)` 显式传入规则。默认按取得锁的顺序读取 steady clock；显式传入 `now` 时，调用方应保证同一键和作用域的判定时刻不倒退。不同 `scope` 分开计数，`capacity()` 返回容量，`has_default_rule()` 判断是否有默认规则。

```cpp
// 在 health_controller::routes 中：
r.get("/ready", &health_controller::ready, ruvia::rate_limit(ruvia::rate_limit_rule::per_second(10)));

// 在 auth_controller::routes 中：
r.post("/login", &auth_controller::login, ruvia::rate_limit({
    .max_requests_ = 5,
    .window_ = std::chrono::minutes(1),
    .overflow_policy_ = ruvia::rate_limit_overflow_policy::allow,
}));

app.set_rate_limit({.rule_ = ruvia::rate_limit_rule::per_second(100)});

ruvia::sliding_window_rate_limiter limiter({.rule_ = ruvia::rate_limit_rule::per_second(20)});
if (const auto decision = limiter.decide(c.transport().connection().client().address()); !decision) {
    auto resp = ruvia::response::error({.status_ = ruvia::http_status::too_many_requests});
    ruvia::apply_rate_limit_headers(resp, decision);
}
```

`max_requests_` 与窗口须为正，非法溢出策略抛 `std::invalid_argument`；未配置默认规则却调用默认决策、使用移后对象均抛 `std::logic_error`。

- 每 Worker 默认 8192 个键槽。探测段满时按 `deny` / `allow` 拒绝或放行。`per_route` 按路由计数，`shared` 共享同一声明的桶。
- `format_rate_limit_address_key` 借用 48 字节缓冲，地址解析失败则借用输入。`retry_after` 和 `reset_after` 换算秒向上取整。`apply_rate_limit_headers` 仅在本次判定拒绝时写 `Retry-After`；只要当前响应状态为 `429`，即使由其他策略拒绝，也将 `Cache-Control` 设为 `no-store`。

- **更新规则**：同一 `scope` 和键沿用已有计数，按本次传入的规则计算放行、重试时间与槽位回收期限；需要独立预算时使用不同的 `scope`。
- **时钟**：显式传入的 `now` 使用 `steady_clock`。窗口按完整的时刻差计算，跨时钟纪元也不会提前重置计数或延长拒绝时间。

<a id="api-session-h"></a>

### 8.4 `session.h`：统一服务端会话

源码：[`session.h`](../ruvia-web/include/ruvia/session.h)

编译门槛：无条件安装，**零 Redis 依赖**（Redis 会话后端工厂与解析器 `make_redis_session_store` / `redis_session_store_resolver` 位于可选 Redis 特性 [`"ruvia/redis_session.h"`](#api-redis-session-h)，直接接入统一的 `session_middleware`）。

示例：[`redis_core.cpp`](../examples/redis_core.cpp)

- **唯一会话中间件**：`session_middleware` 统一支持共享存储实例（`std::shared_ptr<session_store>`）与按请求解析存储的 `session_store_resolver`（如 Redis 后端的 [`redis_session_store_resolver`](#api-redis-session-h)），底层经 `std::shared_ptr<const state>` 共享不可变状态并在析构时以 `OPENSSL_cleanse` 清零 HMAC 密钥。自定义存储虚函数按值接收拥有型 `std::string`，可直接实现为惰性协程而不悬垂视图。
- **加载**：`session_middleware` 只在 Cookie 中的 ID 恰为 48 个小写十六进制字符（本中间件铸造的固定长度）时读取，其他 ID 视为不存在且不触碰后端存储；会话 Cookie 重复出现视同缺失（不加载，写入时签发新 ID）。
- **提交**：在响应头（含流头、WebSocket/CONNECT 握手）发送前，按 TTL 持久化变更或删除会话；新会话铸造随机 ID 写入 HttpOnly Cookie。提交开始后 `set()`、`set_raw_payload()`、`remove()`、`clear()`、`regenerate()` 抛 `std::logic_error`，`payload()` 仍可读。
- **冲突**：替换已过期或已撤销的会话失败为 HTTP `409`（code `session_conflict`）。

```cpp
// 使用自定义 session_store（零 Redis 依赖）：
app.use<ruvia::session_middleware>(my_store, ruvia::session_config{.ttl_ = std::chrono::hours(2)});

// 或使用 Redis 后端（启用 RUVIA_ENABLE_REDIS 并包含 "ruvia/redis_session.h"）：
// app.use<ruvia::session_middleware>(
//     ruvia::redis_session_store_resolver("default", {.key_prefix_ = "sess:"}),
//     ruvia::session_config{.ttl_ = std::chrono::hours(2), .secret_ = session_secret});

class login_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/login", &login_controller::login);
    }

private:
    ruvia::http_response login(ruvia::buffered_context& c) {
        auto& sess = ruvia::session(c);  // 未绑定 session_middleware 抛 std::logic_error（可用 try_session(c) 判空）
        sess.set("user", "u_100");
        return ruvia::response::body();
    }
};

app.controller<login_controller>();
```

#### 状态提交与冲突

- `set_raw_payload` 传空等同 `clear()`，提交时销毁旧记录并删除 Cookie。普通更新保持 ID；认证或提权后用 `regenerate()`，有数据时立即换 ID，提交时原子轮换。发头后修改抛 `std::logic_error`。
- 会话 ID 为 48 位小写十六进制。TTL 必须为正且毫秒可表示；`Secure` 默认随 `scheme()`，但 `__Host-`、`__Secure-`、`SameSite=None` 或 `Partitioned` 要求显式 `secure_ = true`。配置[签名](#api-cookie-signing-h)后先验再查库；旧密钥不能单独设置。
- 自定义 `session_store`：过期视为不存在。`save` 只新增，`update` 只更新仍存在的记录并续期，`rotate` 原子要求旧 ID 存在且新 ID 空闲；条件失败返回 `false`，防止复活已撤销会话。`destroy` 只在实际删除时返回 `true`。
- `run_session` 返回前接管策略和存储或惰性解析器（如 [Redis](#api-redis-session-h)），空对象抛 `std::invalid_argument`；同一请求重复挂载抛 `std::logic_error`。

`session_cookie_policy` 也可单独用于 WebSocket 握手或 `request_stream`，与任意 `session_store` 组合。`cookie_attributes()` 和 `deletion_cookie_attributes()` 返回的 Path 和 Domain 借用策略，不能从临时策略获取。请先声明 `const ruvia::session_cookie_policy policy(config);`，再调用 `policy.cookie_attributes(scheme)`，保留 `policy` 至 Cookie 序列化完成。移走后的源策略名称为空、TTL 为零，验证、格式化或获取属性均抛 `std::invalid_argument`。

<a id="web-streaming"></a>

## 9. 请求流、流式响应、WebSocket 与隧道

<a id="api-request-stream-h"></a>

### 9.1 `request_stream.h`：请求流分发

源码：[`request_stream.h`](../ruvia-web/include/ruvia/request_stream.h)

- **入口**：选择 `http_dispatch::request_stream` 的 HTTP 服务把每个 HTTP/1.1、HTTP/2、HTTP/3 请求交给宿主的 `http_server_callbacks::request_stream_`（类型 `request_stream_callback`），不经过路由；监听与回调配置见 [`"ruvia/http_server.h"`](#api-http-server-h)。`app.h` 已包含本头。
- **保留的服务器语义**：分帧与校验、无法在本连接承载的目标回 `421`、不安全的早期请求回 `425`（含任意 HTTP 版本的 `Early-Data` 标记）、不支持的 `Expect` 回 `417`、声明正文超过 `server_config::max_stream_body_bytes_` 回 `413`、流控与服务器超时照常生效，这些回答使用框架默认错误表示。
- **宿主表示策略**：`server_config::compression_` 同样作用于回调选择的每个响应（CORS 经路由中间件 `cors_middleware` 挂载）。
- **跳过的应用层**：宿主路由、中间件、`static_root`、限流、`on_error` 和未命中回退不自动参与；回调可显式 `co_await router::dispatch(stream)` 应用自己冻结的路由与中间件（见 [`"ruvia/router.h"`](#api-router-h)）。两种路径都可使用宿主在本 Worker 上装配的状态与能力。
- **寿命**：对象由服务器拥有，不可复制或移动；只在回调任务运行期间有效，所有成员在该回调的 worker 上执行。多个 worker 可能共享同一回调目标（`application`）；`http_server_group` 为每个 worker 构建一个目标。
- `request()`、`body()` 与 `transport()` 沿用[上下文规则](#api-context-h)。`response()` 既能选择缓冲响应，也能直接发送或开启流；[Worker 资源](#api-worker-services-h)和日志属性仍可用。

- **选择且只选择一次**：回调必须在 `response().set(...)`、`response().send(...)` / `send_file(...)` / `send_static_file(...)`、`response().stream().commit()` / `finish()`、`accept_tunnel()`、`accept_websocket()`、终结性的 `transport().reset_stream()` / `transport().abort()` 中选择一种。`response().set(...)` 在回调返回后发送；[`send()` / `send_file()` / `send_static_file()`](#api-response-send-h) 在回调内等待本地写出。创建冷任务不预留选择权；已有响应后再启动选择操作抛 `std::logic_error`，不会覆盖已选响应。
- **未选择**：回调正常返回而未选择响应时回 `500`；已提交但未 `finish()` 的响应流在返回后被正常结束。
- **失败归属**：线面提交前，回调失败用框架错误回答替换所选响应并释放其文件/正文资源；线面提交后，回调异常中止该流（HTTP/1 为整条连接）并上报到 `connection_failure_`。显式重置或断连后，即使尚未提交响应，路由和回调的非取消异常也交给 `connection_failure_`，不再调用 `on_error` 生成响应。
- **隧道拒绝**：拒绝隧道请求时使用同一个 `response().stream()` writer 作答；成功的 CONNECT 2xx 或 `101` 只能经 `accept_tunnel()` 发送。
- **只取消读取**：`body().stream().read(operation)` 的超时/停止与 `transport().reset_stream()` 互相独立，读取中断后仍可发送拒绝响应。
- **握手归属**：WebSocket/隧道路由统一以 `(upgraded_context&, websocket&)` / `(upgraded_context&, http_tunnel&)` 接收已协商会话；`accept_websocket()` / `accept_tunnel()` 是请求流上的显式握手。

```cpp
ruvia::task<void> proxy(ruvia::request_stream& stream) {
    if (stream.tunnel_requested()) {
        auto accepted = co_await stream.accept_tunnel(
            stream.request().known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok
                                                                                 : ruvia::http_status::switching_protocols);
        auto& tunnel = accepted.tunnel();
        for (;;) {
            auto chunk = co_await tunnel.read();
            if (!chunk) {
                throw std::system_error(chunk.error(), "tunnel read");
            }
            if (!*chunk) {
                break;
            }
            if (auto sent = co_await tunnel.write(**chunk); !sent) {
                throw std::system_error(sent.error(), "tunnel echo");
            }
        }
        if (auto done = co_await tunnel.finish(); !done) {
            throw std::system_error(done.error(), "tunnel finish");
        }
        co_return;
    }
    const std::array head{ruvia::http_header_view{"content-type", "application/octet-stream"}};
    if (auto writer = co_await stream.response().stream({.headers_ = head}).commit()) {
        while (auto chunk = co_await stream.body().stream().read()) {
            co_await writer->write(*chunk);
        }
        co_await std::move(*writer).finish();
    }
}
```

#### `request_stream`（及分面 `request_stream_response`）

需要选择错误策略时，用 `response().prepare(options)`、`prepare(body, options)` 或 `prepare_stream(options)`。同步返回 `tl::expected`，失败不选中响应、不写网络。成功结果拥有只读响应，绑定本次请求，只能消费一次。请求结束后即使保留或移动了结果，也不能在后续请求中提交；重复或跨请求调用 `send()` / `commit()` 同步抛 `std::logic_error`，不选中响应。正文可以是 `outbound_bytes` 或移动的 `response_body_sequence`。

```cpp
ruvia::response_headers fields;
fields.forward("Expires", "@");
fields.set("Cache-Control", "max-age=60");
auto output = stream.response();
auto prepared = output.prepare_stream({.headers_ = fields});
if (prepared) {
    auto committed = co_await output.commit(std::move(*prepared));
    if (committed) {
        if (auto& writer = *committed) {
            co_await writer->write("payload");
            co_await std::move(*writer).finish();
        }
        co_return;
    }
}
(void)co_await output.send(ruvia::response::text("upstream error", {.status_ = ruvia::http_status::bad_gateway}));
```

`send(std::move(*prepared))`（一次性）与 `commit(std::move(*prepared))`（流式）也返回可检查结果：提交时对端限额等仍可拒绝未发布的头。成功的空 writer 表示 HEAD 等已完成的响应。`transport().try_inform(head)` 和 `try_accept_tunnel(options, config)` 在各自握手边界返回同一 `http_response_head_error`。校验失败可重新构造响应；超时、断连等传输异常不转成校验错误，不能再补发错误头。示例中的 502 是调用方策略。

基类：`worker_services_access<request_stream>`。`request_body_framing` 与 `request_body_state` 定义于 [`"ruvia/context.h"`](#api-context-h) 并经 `body().state()` 读取。

- `tunnel_requested`：CONNECT 或扩展 CONNECT（RFC 9110 §9.3.6、RFC 8441、RFC 9220），或无正文且提供 `Upgrade` 的 HTTP/1.1 请求（RFC 9110 §7.8）时为 `true`
- `websocket_requested`：判定是否为合法 WebSocket 升级请求（HTTP/1.1 Upgrade 或 HTTP/2 / HTTP/3 扩展 CONNECT `websocket`）
- `accept_tunnel`：提交成功头（含 `response().overrides()`）并返回 [`http_tunnel_accept_result`](#api-http-tunnel-h)（`accepted.tunnel()` 取得隧道引用）：CONNECT 须为 2xx，HTTP/1.1 Upgrade 须为 `101`；非隧道请求或已提交响应/隧道时抛 `std::logic_error`
- `accept_websocket`：调用时拥有配置（含子协议）；握手拒绝时 `session()` 为 `nullptr` 并选定错误响应；已选择响应/接受时抛 `std::logic_error`

宿主持有回调，返回的任务结束即请求结束。

<a id="api-streaming-h"></a>

### 9.2 `streaming.h`：流式请求体与流式响应

源码：[`streaming.h`](../ruvia-web/include/ruvia/streaming.h)

- **流式请求体**：任意路由在未触发缓冲加载前均可直接经 `c.body().stream()`（`body_reader&`）或 `c.body().multipart_stream()`（`multipart_reader`）按块拉取请求正文；可与缓冲响应处理器（`task<http_response>`）或流式响应处理器（`task<void>`）组合。
- **内容编码**：`c.body().stream()` 按增量流式方式解码支持的 `Content-Encoding`，`c.body().multipart_stream()` 对已编码正文回 `415`、对非法 `Content-Encoding` 回 `400`。
- **流式响应**：`c.response().stream()` / `c.response().stream_text()` 返回 `response_stream_head`，`c.response().stream_sse()` 返回 `sse_head`。头只能提交或直接结束空响应；`commit()` 返回非空 `optional` 才有正文写入器。
- **线性通道**：读取方向一次只运行一个读取；输出方向 `send` / `send_file` / `commit` / `wait_writable` / `write` / `writev` / `write_reusable` / `writeln` / `finish` 共用一条线性通道，并发启动抛 `std::logic_error`。未启动的冷任务可以共存。
- **多路复用分派**：HTTP/2 与 HTTP/3 先登记分派任务，再于所属 worker 的下一轮进入请求处理；沿用原任务与流的生命周期，不另建调度协程。
- **HTTP/2 DATA 信用**：单连接保留四份 16 KiB 正文信用，在途字节直至对应 socket 写完成才归还，流移除不视为已经写出。
- **信用竞争**：没有其他等待 DATA 信用的流时，可为同一流追加空闲槽；有竞争时，已持有信用的流不再追加，不抢占已提交的 DATA。
- **信用等待**：准入重试留在统一 DATA 写协程中，复用 `worker_signal` 的延迟唤醒，不在唤醒前预分配槽位。
- **逐次期限**：所有 I/O 末参数为 `operation_options operation = {}`（见 [`"ruvia/operation_options.h"`](ruvia-core.md#api-operation-options-h)），只收紧服务器既有超时，非正超时抛 `std::invalid_argument`。
- **客户端断开**：流式响应路由中客户端离开会停止 `c.stop_token()`；`db()`、`redis()`、`run_blocking()` 与 `sleep()` 已自动绑定该令牌，自定义等待须显式传入。

```cpp
class stream_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/upload", &stream_controller::upload_stream);
        r.get("/events", &stream_controller::stream_events);
    }

private:
    ruvia::task<ruvia::http_response> upload_stream(ruvia::buffered_context& c) {
        auto& reader = c.body().stream();
        std::size_t total = 0;
        while (auto chunk = co_await reader.read()) {
            total += chunk->size();
        }
        co_return ruvia::response::text(std::to_string(total));
    }

    ruvia::task<void> stream_events(ruvia::stream_context& c) {
        auto sse = co_await c.response().stream_sse().commit();
        if (!sse) {
            co_return;
        }
        co_await sse->write({.data_ = "hello", .event_ = "greeting", .id_ = "1"});
        co_await std::move(*sse).finish();
    }
};
```

- **读取中断**：`read()` 的超时或停止只结束本次等待并抛 `std::system_error`（`timed_out` / `operation_canceled`），不返回 EOF；已缓冲正文与读通道保留，可继续读取。
- **输出中断**：输出操作的超时或停止中止本请求流（HTTP/2、HTTP/3 重置流，HTTP/1 关闭连接，已写出部分无法撤回）并抛 `std::system_error`；启动前令牌已停止则不发出任何字节。
- **HTTP/1 分帧**：响应带合法 `Content-Length` 且无 `Transfer-Encoding` 时定长写出，非空定长头随首次正文写出；超长写入抛 `std::length_error` 且不发送超额字节，`finish()` 时不足抛 `std::invalid_argument`；未知长度时 HTTP/1.1 用 `chunked`，HTTP/1.0 以关闭连接界定；框架压缩生效时移除 `Content-Length` 并退回分块。
- **HTTP/2、HTTP/3 定长写入**：若一次 `write()` 超过剩余 `Content-Length`，在等待流控额度或发送该块的任何字节之前拒绝本次写入。
- **写入块所有权**：`write()` 返回冷任务前完成输入拥有化，统一输出操作持有正文直到写出结束；丢弃未启动操作释放该块且不占用输出通道。
- **流式压缩**：HTTP/1–3 共用分片编码与交付驱动；编码或写出失败由该驱动统一中止响应。
- **明文写出**：HTTP/1 缓冲、流式响应与 HTTP/2 复用非阻塞 gather 写原语，不额外拼接分帧和正文。
- **写出调度**：明文余量与 TLS 共用有界即时完成；可立即完成者在 worker 内联继续，未就绪或达到合作、嵌套上界时排队让出执行权。
- **TLS 分帧**：有界分块帧及较大的定长首块合并写出，小首块不新增拼接，大块保留 gather write；拼接空间只随当前流式响应存活，不随空闲连接保留。
- **出站转发**：上游 `http_client_response` 的正文可经 `pipe_to(writer)` 写入已提交的 writer（见 [`"ruvia/http_client.h"`](#api-http-client-h)）。
- **SSE 订阅**：把 `c.stop_token()` 传给订阅接收等待，取消后返回并释放订阅；不要停止整个 worker 来取消单个 SSE。示例见 [`http_server.cpp`](../examples/http_server.cpp)、[`redis_core.cpp`](../examples/redis_core.cpp)。

#### `body_reader`

经 `c.body().stream()` 或 `stream.body().stream()` 取得引用；无公开构造。

- `read`：读取下一块；视图借用连接读缓冲，只在下一次读取启动前有效；空 `optional` 为正文结束。同时只能运行一个读取，重叠启动抛异常。HTTP/1 仅在 `100 Continue` 待发时进入临时写操作。`operation` 超时/停止只结束本次等待（`timed_out` / `operation_canceled`），不取消响应方向、不放宽服务器正文超时；已启动任务须等待完成后再释放宿主
- `read_text`：同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验，块边界可能切开多字节字符
- `pipe_to`：同一 worker 内转发 `read()` 交付的正文（不改变内容编码语义），占用两端通道；当前块写完或传输驱动释放借用后才推进。`operation` 约束整次转发；写入时超时或取消会中止上传，读取时中断不撤回已转发字节。返回后由调用方决定 `finish()`、Trailer 和最终响应处理。

#### 流头：`response_stream_head` 与 `sse_head`

从 `stream_context` 或 `request_stream` 取得。头和写入器都只能移动构造，不可复制、赋值或自行构造。选择响应前可多次暂存选项，但所有头都指向同一响应，只有一次提交能成功。选定缓冲响应或已提交后，再暂存流头、启动旧头的 `commit()` / `finish()` 或完整发送任务均抛 `std::logic_error`，不改变先前响应。

- `commit`：提交响应头（含 session 持久化），返回字节写入器；提交前失败仍可由框架替换为缓冲错误响应
- `finish`：两种头都可直接提交并结束空正文，可附 Trailer；状态禁止 Trailer 时在发送头前拒绝非空 Trailer
- **尾字段输入**：普通流和 SSE 的头、写入器都可调用 `finish(trailers, operation)`。`borrowed_response_headers` 可直接借用已有的 `response_headers` 或 `http_header_view` 数组、`span`；`finish` 也接受花括号列表和临时视图容器。返回冷任务前即检查预算并复制字段名和值，保留顺序、重复项以及逐项的生成（`append`）或原样转发（`forward`）来源。转发仍须遵守尾字段禁用规则。

- **无正文**：HEAD、304、204 等正常完成返回 `std::nullopt`，不触发取消。此时无需再结束响应，也没有可用于写入或睡眠的句柄。
- **一次性操作**：`commit()` 和 `finish()` 仅接受右值；命名的头用 `std::move(head).commit()`。冷任务返回时即消费句柄，即使之后丢弃任务或启动失败也不恢复。移后、已消费或请求结束的句柄不能发起操作，否则同步抛 `std::logic_error`。已创建的任务绑定到请求而非局部句柄；请求结束时撤销未启动的任务，已启动的任务须在处理器返回前等待完成。

#### `response_stream_writer`

HTTP/2、HTTP/3 流重置后，即使写入空正文或压缩器暂未输出字节，写入也会报告流已终止。写入失败后不要继续写入或调用 `finish()`。

写入器只有正文操作，不能重复提交。例如：

```cpp
auto writer = co_await c.response().stream_text().commit();
if (!writer) {
    co_return;
}
co_await writer->writeln("hello");
ruvia::response_headers trailers;
trailers.append("X-Result", "success");
co_await std::move(*writer).finish(trailers);
```

- `write`：写正文；复制视图、接管拥有型右值，或用 `shared_bytes` 保活共享缓存（见 [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)）。遵循协议背压；逐块写入不等同于 `send()` 的完整响应写出确认
- `writev`：移入整批，忽略空段，保序写出，共用一次操作期限。定长越界在本批首段写出前拒绝。HTTP/1 可分批聚集写；压缩和多路复用按各自的分帧及额度处理，不保证单次系统调用或失败原子性
- `write_reusable`：移入 [`http_io_buffer`](ruvia-http.md#api-http-io-buffer-h)，只写可读窗口；成功后返回清空但保留容量的原缓冲。不要保留移动前的视图；失败不返还缓冲
- `write_file_some`：仅 `__linux__`：调用方在完成前保持 `fd` 有效；当 HTTP/1 定长响应头已落线、未启用内容压缩且底层为明文 TCP 或 kTLS 发送已激活时经内核 `sendfile` 发送文件切片，短写推进偏移，返回 `0` 表示需由调用方从同偏移回退缓冲写入
- `wait_writable`：等待底层可写，返回建议的下一块大小。HTTP/1 等待 socket，HTTP/2 检查流控窗口与连接额度，HTTP/3 检查输出预算。结果不预留额度；定长写足时返回 0，此时应结束响应
- `sleep`：挂起生产者：到期返回 `elapsed`，请求或 `stop` 取消时返回 `cancelled` / `worker_stopping`；`duration` 是睡眠目标而非操作时限。多路复用流被对端终止时报告传输错误
- `aborted`：句柄已失效或已观察到实际失败、取消时为 `true`；`false` 不保证对端仍连接
- `finish`：消费写入能力并结束正文。返回冷任务前检查字段数和字节预算，超限抛 `std::invalid_argument`，否则复制 Trailer。执行时校验尾段，`ETag` 只能出现一次，不能同时写在首部与尾段；直接在头上调用 `finish` 时也在发送前检查。HTTP/1.0 等无法承载的可选 Trailer 被省略

```cpp
if (auto writer = co_await c.response().stream().commit()) {
    std::vector<ruvia::outbound_bytes> parts;
    parts.emplace_back("label: ");
    parts.emplace_back(std::move(cached_bytes));  // shared_bytes
    co_await writer->writev(std::move(parts));
    ruvia::http_io_buffer buffer;
    for (const auto& line : lines) {
        (void)co_await writer->wait_writable();
        buffer.append(line);
        buffer.append("\n");
        buffer = co_await writer->write_reusable(std::move(buffer));
    }
    co_await std::move(*writer).finish();  // 等待本地最终写出
}
```

#### `sse_writer`

由 `sse_head::commit()` 交付。事件和注释格式见 [`sse_message` 与 `format_sse_comment`](ruvia-http.md#api-http-server-sent-events-h)。同一个写入器可以交替发送事件和保活注释。

- `write`：格式化并发送一条事件（多行 `data:` 切分与 UTF-8 校验）
- `aborted`：句柄失效（响应流寿命结束）或底层流已中止时为 `true`
- `co_await writer->write_comment()` 可保活，不触发客户端数据事件。

#### `multipart_reader`

在 `body_reader` 之上增量解析 `multipart/form-data`；通常经 `context::multipart_stream()` 或 `request_stream::multipart_stream()` 取得。分片类型 `multipart_stream_part` 与 `multipart_parse_options` 见 [`"ruvia/http_multipart.h"`](ruvia-http.md#api-http-multipart-h)。

- `multipart_reader`：绑定一个仍活动的 `body_reader`；读取器寿命已结束时构造出已失效的读取器
- `read`：返回当前分片的一个类型化块，空 `optional` 表示解析完成；返回的视图只在下一次读取启动、父 `body_reader` 失效或本读取器销毁前有效；`operation` 约束本次调用内的全部正文读取，超时/停止只结束本次调用，下次调用继续解析

<a id="api-websocket-h"></a>

### 9.3 `websocket.h`：WebSocket 会话

源码：[`websocket.h`](../ruvia-web/include/ruvia/websocket.h)

- **两种角色一个类型**：服务端路由处理器参数 `(upgraded_context&, websocket&)`、`request_stream::accept_websocket()` 与客户端 `http_client_websocket_request::connect()`（返回 `tl::expected<websocket, http_client_failure>`，见 [`"ruvia/http_client.h"`](#api-http-client-h)）都交付 `websocket`；服务端会话借用请求寿命，客户端返回拥有型句柄。
- **统一值错误**：所有异步 I/O 方法（`read` / `read_owned` / `text` / `binary` / `ping` / `pong` / `send_borrowed` / `close` 以及 `websocket_message_writer::write` / `finish`）统一返回 `task<tl::expected<..., std::error_code>>`，将远端 I/O、超时、取消、客户端未经 Close 的 EOF（`http_client_errc::websocket_eof_before_close`）等远端运行时失败以 `std::error_code` 值返回。移后空态等在调用时检查；通道冲突在占用通道时抛 `std::logic_error`，具体时机见下文。
- **协议承载**：服务端支持 HTTP/1.1 `Upgrade: websocket`、HTTP/2 扩展 CONNECT（RFC 8441）与 HTTP/3 扩展 CONNECT（RFC 9220），路由代码统一。
- **升级寿命**：服务端 WebSocket / CONNECT 的提交回调与会话由同一升级协程持有；异常上抛前先完成已建立会话的关闭与回收。
- **握手写出**：HTTP/1.1 直接散写协议计划的稳定首部切片，不额外拼接完整首部；需要 `100 Continue` 时先于 `101` 写出。
- **帧写出**：同一输出协程持有协议计划至写出结束；HTTP/1 使用 gather write，HTTP/2/3 按序写出协议输出与借用负载，仅末段携带结束标记。
- **协议核心类型**：`websocket_message`、`websocket_opcode`、`websocket_termination`、`websocket_close_code` / `websocket_close_status`、`websocket_server_deflate_options`、`websocket_client_deflate_offer` 见 [`"ruvia/websocket_protocol.h"`](ruvia-http.md#api-websocket-protocol-h)；`protocol_byte_limit` 见 [`"ruvia/http_protocol.h"`](ruvia-http.md#api-http-protocol-h)。
- **生命周期时限**：`websocket_lifecycle_options` 由服务端路由、`accept_websocket()` 与客户端 `lifecycle()` 共用；设置值必须为正，否则配置时抛 `std::invalid_argument`；超时中止传输（不发 Close），`termination()` 记为 `timeout`。
- **worker 亲和**：会话只能在所属 worker 上使用。

```cpp
class chat_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.websocket("/chat", &chat_controller::echo, ruvia::websocket_route_config{
            .subprotocols_ = {"chat.v1", "json.v1"},
            .require_subprotocol_ = true,
            .lifecycle_ = {
                .heartbeat_ = {.ping_interval_ = std::chrono::seconds(15), .pong_timeout_ = std::chrono::seconds(5)},
            },
            .max_message_bytes_ = ruvia::protocol_byte_limit::limited(256 * 1024),
        });
    }

private:
    ruvia::task<void> echo(ruvia::upgraded_context&, ruvia::websocket& ws);
};

ruvia::task<void> chat_controller::echo(ruvia::upgraded_context&, ruvia::websocket& ws) {
    for (;;) {
        auto message = co_await ws.read();
        if (!message) {
            throw std::system_error(message.error(), "websocket read");
        }
        if (!*message) {
            co_return;
        }
        if (auto sent = co_await ws.send_borrowed(**message); !sent) {
            throw std::system_error(sent.error(), "websocket echo");
        }
    }
}
```

- **通道与 `send_borrowed(websocket_message)` 同步锁读车道**：同一时刻最多一个读取与一个输出操作，同方向重叠启动抛 `std::logic_error`；读者可与写者重叠并在消息边界轮询控制帧。普通 `text()` / `binary()` 未启动的冷任务不占用通道，但 **`send_borrowed(message)` 因零拷贝借用底层读缓冲，在构造冷 `task` 返回前即同步锁定读车道**。直到该任务完成或销毁，启动 `read()` 或 `close()` 任务会抛 `std::logic_error`；已有挂起读取时调用 `send_borrowed()` 则在返回任务前同步抛出。
- **结束信号**：服务端会话（路由参数 `websocket&`、`accept_websocket()`）的 `read()` 返回含 `std::nullopt` 的成功 `tl::expected` 是正常结束：双方关闭握手完成、传输 EOF（未收到 Close 帧，`termination()` 为 `eof`）、拒收帧、`abort()`、心跳或关闭超时；原因由 `termination()` 区分，首个原因胜出。
- **读取取消与 EOF**：服务端 WebSocket、原始连接和隧道在交付 EOF 前若已收到本次读取的停止或超时信号，先报告读取中断。下一次读取仍能观察到 EOF。
- **客户端 EOF**：`http_client_websocket_request::connect()` 返回的会话在对端未发送 Close 帧即结束传输（`termination()` 为 `eof`）时，观察到该结束的 `read()` 与 `close()` 返回 `tl::unexpected(make_error_code(http_client_errc::websocket_eof_before_close))`（[客户端错误](#api-http-client-types-h)）。
- **客户端关闭**：WebSocket 传输层收到连接池关闭错误时保留 `http_client_errc::closing`，不将本地关闭归为对端 I/O 故障。
- **关闭期间的传输错误**：若挂起的 `read()` 在关闭握手期间因传输错误终止会话，并发的 `close()` 返回相同的错误码。例如 HTTP/2 客户端在收到对端 Close 前遇到 `RST_STREAM(CANCEL)`，两者均返回 `std::errc::io_error`。单次读取的本地取消或超时不传给 `close()`。
- **优雅关闭**：`close()` 只占写通道，可与挂起的 `read()` 并发——对端应答后该读取返回 `std::nullopt`（`local_close`），关闭握手超时则返回 `std::nullopt`（`timeout`）且 `close()` 返回 `tl::unexpected(std::make_error_code(std::errc::timed_out))`；无挂起读取时 `close()` 自己读到对端 Close，期间启动的 `read()` 抛 `std::logic_error`。
- **中止握手**：在等待对端 Close 时调用 `abort()`，进行中的 `close()` 返回 `std::errc::operation_canceled`，不视为握手成功。会话终止后再次调用 `close()` 仍是幂等操作。
- **单会话接收限额**：`max_message_bytes_` 只能收紧 `server_config::max_websocket_message_bytes_`；帧声明、分片累计与解压后增长都受限，超限发送 Close `1009`、记为 `message_too_large`。
- **入站预算**：服务端读缓冲、分片重组与解压输出计入 `server_config::max_inbound_buffer_bytes_per_connection_` / `_per_worker_`。
- **分片发送**：`begin_text()` / `begin_binary()` 返回 `websocket_message_writer`，适合按外部带宽预算发送大消息。`finish()` 消耗写入器；丢弃任务、取消或发送失败时中止会话，防止下一条消息被当成续帧（[RFC 6455 §5.4](https://www.rfc-editor.org/rfc/rfc6455.html#section-5.4)）。关闭握手开始或会话结束后，提交新帧返回 `std::errc::not_connected`，不计为发送成功。
- **计数口径**：`bytes_received()` / `bytes_sent()` 为 RFC 6455 帧线上字节（帧头、掩码键、负载，`permessage-deflate` 后），不含 HTTP 升级握手与 HTTP/2、HTTP/3 承载帧。写入失败或取消时，`bytes_sent()` 仍计入底层已确认写出的部分，不计未发送的剩余字节。
- 服务端会话在处理器退出后失效。移走后的源对象报告未连接，元数据为空、计数归零，`abort()` 无操作，取 Worker 或操作会话抛 `std::logic_error`。非空会话在其他 Worker 上调用 `noexcept` 观察器导致 `std::terminate()`。见[实时会话示例](../examples/realtime_tunnels.cpp)。

#### 心跳、超时与消息限制

`websocket_heartbeat_config`：

- `ping_interval_`：空闲达此间隔后发 Ping；缺省禁用心跳
- `pong_timeout_`：Ping 完整写出后等待 Pong 的时限；设置了 Ping 而未设置时在配置规范化中取 Ping 间隔

`websocket_lifecycle_options`：运行时活性策略（帧与关闭握手状态在 ruvia-http，计时器与传输中止策略属于 Web 运行时）。

- `close_handshake_timeout_`：本端发起 Close 起等待对端 Close 的时限，含写出 Close 帧；`nullopt` 关闭
- `idle_timeout_`：会话打开期间连续这么久未读/写任何帧字节即中止（`timeout`）；写入进行中不算空闲；心跳 Ping/Pong 计入；对端字节只在读取取出时计入
- `message_completion_timeout_`：一条消息从首个接收字节到最终分片的绝对时限，Ping/Pong 与后续分片不续期；只在有挂起读取时计时；到期中止会话（`timeout`）

`websocket_route_config`：服务端路由与 `accept_websocket()` 共用。

- `subprotocols_`：服务器偏好顺序；每项须为非空、唯一的 HTTP token
- `require_subprotocol_`：默认客户端未提供任一子协议仍接受且不回 `Sec-WebSocket-Protocol`（RFC 6455 §4.2.2）；为 `true` 时在任何中间件或处理器运行前以 `400` 拒绝，且 `subprotocols_` 必须非空
- `max_message_bytes_`：单会话接收消息上限（含解压后）；`unlimited` 继承服务器上限，只能收紧
- `max_send_message_bytes_`：单会话发送上限（按压缩前长度）；`unlimited` 继承服务器上限，显式值独立于接收上限

`websocket_send_options::compress_ = false` 绕过压缩，负载也不进入压缩字典。

`websocket_close_options`：

- `code_`：受检关闭码（拒绝隐式整数转换）
- `reason_`：关闭原因（[`borrowed_text`](ruvia-http.md#api-borrowed-text-h)）

#### 握手结果

`websocket_rejection`：服务器拒绝的握手；所选响应在请求回调返回后以该状态发送。

- `code_`：失败的握手检查，与错误响应的 code 相同：`invalid_websocket_handshake`、`unsupported_websocket_version` 或 `unsupported_websocket_subprotocol`

`websocket_accept_result`：构造时固定的接受结果。

- `session`：已建立的会话（借用至请求回调结束）；握手被拒绝时为 `nullptr`
- `rejection`：拒绝信息；会话已建立时为 `nullptr`

#### `websocket`

移动保留写入器与冷/运行中的操作，但不会延长服务端请求寿命；客户端拥有型会话析构时中止并收束在途 I/O。

- `websocket`：移动构造；保留写入器与冷/运行中的操作，不延长服务端请求寿命
- `read`：读取下一条完整数据消息（分片重组与控制帧自动处理）；`nullopt` 与客户端 EOF 错误码见使用指引；`operation` 超时/停止只结束本次读取并返回 `std::errc::operation_canceled` / `timed_out`，缓冲输入、读通道与会话保持可用。消息负载在下一次 `read()` 启动前有效
- `read_owned`：结束和取消语义同 `read()`，返回前复制负载。结果持有 `opcode_` 和 `payload_`，可跨后续读取保留或转交其他 Worker。`text()` 和 `bytes()` 借用该结果
- `text`：发送文本消息；接管构造时已拥有的负载（视图输入在构造时复制，精确 `std::string` 右值转移分配）；输出操作共用写通道，第二个并发启动抛 `std::logic_error`；`operation` 超时/停止中止会话并返回错误码，启动前已停止则不输出
- `send_borrowed`：以消息自身 opcode 零拷贝发送本连接 `read()` 返回的消息（直接传 `**message` 无需 `std::move`）；帧借用读存储，因此立即占用读通道直到操作完成或销毁，期间 `read()`、`close()` 抛 `std::logic_error`，有挂起读取时本调用抛 `std::logic_error`；用 `websocket_message::borrow` 构造的消息须保持源存储不变直至完成
- `close`：发起或完成关闭握手，只占写通道；行为见使用指引（含客户端 EOF）；握手超时返回 `std::errc::timed_out`；`operation` 像输出操作一样约束整个关闭
- `abort`：立即中止传输，不执行关闭握手
- `begin_text`：开始一条分片发送的文本消息；已有未完成的分片消息时抛 `std::logic_error`
- `subprotocol`：协商选中的子协议，未选中为空；客户端会话接管握手中的字符串存储
- `termination()` 记录首个结束原因，活动中为 `none`，`read()` 返回空后稳定可读。

#### `websocket_message_writer`

把一条数据消息拆成多帧发送（RFC 6455 §5.4）。

- **独占数据通道**：`finish()` 完成前 `text()`、`binary()`、`send_borrowed()` 与再次 `begin_*()` 抛 `std::logic_error`。先前创建的整条消息发送任务若在分片期间启动，或已结束消息的 `write()` / `finish()` 任务延迟到下一条消息才启动，也抛 `std::logic_error`，不写入当前消息。`ping()`、`pong()`、`close()` 与自动控制帧可插在分片之间，分片操作与它们共用写通道并接受相同的 `operation_options`。
- **压缩**：压缩消息的分片延续同一条 `permessage-deflate` 流。
- **未完成析构即断连**：销毁或显式 `abort()` 尚未 `finish()` 的 `websocket_message_writer` 会**立即 `abort()` 中止整条 `websocket` 传输连接**（因对端无法判定半截分片消息边界）；写入器借用 `websocket` 并随之失效。

- `finish`：消费写入器并发送最终帧（须以 `std::move(writer).finish()` 右值调用）

<a id="api-http-tunnel-h"></a>

### 9.4 `http_tunnel.h`：CONNECT 隧道、Capsule 与 HTTP Datagram

源码：[`http_tunnel.h`](../ruvia-web/include/ruvia/http_tunnel.h)

- **两种角色一个类型**：`http_tunnel` 是已建立的 CONNECT 字节流；服务端路由以 `(upgraded_context&, http_tunnel&)` 接收或经 `request_stream::accept_tunnel()` 返回的 `http_tunnel_accept_result::tunnel()` 取得，客户端经 `http_client_tunnel::stream()` 借到其拥有的隧道（见 [`"ruvia/http_client.h"`](#api-http-client-h)）。worker 亲和。
- **统一值错误**：`http_tunnel`、`http_capsule_stream` 与 `http_datagram_stream` 的全部异步 I/O 方法（`read` / `read_text` / `write` / `finish`）统一返回 `task<tl::expected<..., std::error_code>>`，将远端传输、超时、取消、协议错误与关闭以 `std::error_code` 值返回；本地前置违约同步抛异常。
- **承载**：普通 CONNECT（RFC 9110 §9.3.6、RFC 9114 §4.4）、扩展 CONNECT（RFC 8441、RFC 9220）、HTTP/1.1 Upgrade 与 CONNECT-UDP（RFC 9298）。路由注册（`connect` / `connect_protocol`）见 [`"ruvia/routes.h"`](#api-routes-h)。
- **适配器**：`capsules()` 返回 RFC 9297 可靠 Capsule 流；`datagrams()` 交换原始 HTTP Datagram 负载（保留协议自己的 Context ID）；`udp()` 交换 CONNECT-UDP 的 UDP 包（自动加/去 Context ID 0、静默丢弃未知 Context ID）。适配后原始隧道的 `read()` / `read_text()` / `write()` / `finish()` 均抛 `std::logic_error`，半关闭请改用适配器的 `finish()`。`http_capsule_options`、`http_datagram_mode` 见 [`"ruvia/http_capsule.h"`](ruvia-http.md#api-http-capsule-h)。
- **协商**：协议负责协商；未协商时三者抛 `std::logic_error` 且隧道保持可用。服务端路由声明 `http_tunnel_route_config::datagrams_` 即协商三者；客户端每个已接受隧道都可 `capsules()`，`datagrams()` 与 `udp()` 需要已接受的 CONNECT-UDP 隧道。Capsule Protocol 负载上限同时作用于原生数据报与可靠 DATAGRAM Capsule。
- **UDP 长度**：`udp()` 收到 Context ID 0 的 UDP 负载超过 65527 字节时中止对应流（RFC 9298 §5）。可靠 DATAGRAM Capsule 读完 ID 即可判定，无须先缓存整个负载；未知 ID 仍静默丢弃。
- **预算**：服务端隧道的入站队列与保留读缓冲计入连接级与 worker 级入站缓冲预算（`server_config::max_inbound_buffer_bytes_per_connection_` / `_per_worker_`），超出时读取抛 `std::bad_alloc`。客户端接收 Capsule 时，尚未收齐的负载、扩容时同时存活的新旧缓冲及交付后保留的负载均受 `http_client_result_budget_config::max_in_flight_bytes_` 约束。每次写入受 `http_client_tunnel_config::max_chunk_bytes_` 约束（`std::length_error`），传输失败、中断与已关闭隧道上的操作返回 `std::error_code`（`http_client_errc` 或 `std::errc`）。

以下使用 [实时会话示例](../examples/realtime_tunnels.cpp) 的 `require_io`：失败时保留错误码抛出 `std::system_error`，只有正常 EOF 才结束循环并调用 `finish()`。

```cpp
class tunnel_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.connect("echo.example:443", &tunnel_controller::handle_connect);
        r.connect_protocol("connect-udp", "/udp/:host/:port", &tunnel_controller::handle_udp);
    }

private:
    ruvia::task<void> handle_connect(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel);
    ruvia::task<void> handle_udp(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel);
};

ruvia::task<void> tunnel_controller::handle_connect(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    while (auto chunk = require_io(co_await tunnel.read(), "tunnel read")) {
        require_io(co_await tunnel.write(*chunk), "tunnel echo");
    }
    require_io(co_await tunnel.finish(), "tunnel finish");
}

ruvia::task<void> tunnel_controller::handle_udp(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    auto udp = tunnel.udp();
    while (auto datagram = require_io(co_await udp.read(), "datagram read")) {
        require_io(co_await udp.write(datagram->bytes()), "datagram echo");
    }
    require_io(co_await udp.finish(), "datagram finish");
}
```

- **通道**：一个读取与一个输出操作可并发；操作在启动时占用通道，未启动冷任务可共存。
- **读取中断**：`operation` 超时/停止只结束本次读取并返回 `std::errc::timed_out` / `operation_canceled`，不丢输入，半个 Capsule 留给下一次读取。客户端显式 `abort()` 则终止隧道，即使双方已发送 FIN，后续字节流、Capsule 和 Datagram 读取也返回中止错误，不再交付缓冲数据或正常 EOF。
- **输出中断**：`write()` / `finish()` 中的超时或停止中止隧道（部分写出无法撤回）并返回错误码；启动前已停止则不发送任何内容。
- **半关闭**：`finish()` 只关闭发送方向，读取继续到对端 EOF。隧道未中止时重复 `finish()` 不重复发送结束标记；服务端仍检查本次操作的取消令牌和截止时间，已取消或已过期分别返回 `std::errc::operation_canceled` 或 `std::errc::timed_out`。半关闭后调用 `abort()` 会唤醒挂起的读取，后续 `finish()` 返回中止错误，包括通过 Capsule 适配器调用时。HTTP/1 客户端仅收到对端 FIN 不会延长空闲期限。发送方向仍未结束时，若隧道因空闲超时中止，后续 `read()`、`write()` 和 `finish()` 均返回 `std::errc::timed_out`。此时即使 Capsule 或 Datagram 适配器的 `finish()` 已失败，再次读取仍返回该超时错误，而不是取消或 EOF。
- **原生数据报**：HTTP/3 在协商 `SETTINGS_H3_DATAGRAM` 与 QUIC DATAGRAM 且在路径上限内时使用原生数据报，否则使用可靠 DATAGRAM Capsule。正常 `finish()` 不会让 FIN 在本地越过该流已排队的数据报；原生数据报不重传，成功 `write()` 或 `finish()` 均不代表对端已收到。
- **畸形输入**：读取方不使用的 Capsule 类型被静默跳过；保留的 Capsule 超过上限、流在 Capsule 中途结束或 DATAGRAM 格式错误按畸形消息处理（RFC 9297 §3.3），只终止本隧道。
- **借用顺序**：适配器借用 `http_tunnel`，须先于路由处理器返回或客户端 `http_client_tunnel` 销毁而销毁；客户端适配器晚于拥有者存活即视为已关闭（操作抛 `std::logic_error`，`abort()` 无操作），已返回的 `http_capsule` / `http_datagram` 仍有效。`abort()` 唤醒挂起 I/O，销毁前须收束已启动操作。示例见 [`realtime_tunnels.cpp`](../examples/realtime_tunnels.cpp)。

#### `http_tunnel_route_config` 与 `http_tunnel_accept_result`

`http_tunnel_route_config`：服务端隧道路由与 `request_stream::accept_tunnel()` 共用。

- `idle_timeout_`：连接扫描器测得连续这么久无隧道字节读写即中止传输；写入进行中不算空闲（由服务器写超时约束）；`nullopt` 关闭，设置值须为正
- `peer_transport_fin_timeout_`：处理器返回后写出本端 FIN 并排空对端输入的时限；处理器自行半关闭后继续读取不受此时限约束
- `datagrams_`：为升级协议隧道声明 HTTP Datagram 语义：2xx 携带 `Capsule-Protocol: ?1`（RFC 9297 §3.4），处理器可用 `datagrams()`、`udp()`、`capsules()`；CONNECT-UDP 自动启用；普通 CONNECT 拒绝

`http_tunnel_accept_result`：`request_stream::accept_tunnel()` 返回的仅移动结果包装，提供 `http_tunnel& tunnel() const noexcept`（不可复制、不可移动赋值）。

#### `http_tunnel`

- `read`：读取下一块；视图借用本隧道直到下一次读取启动；`nullopt` 为 EOF，从不返回空块；非正超时抛 `std::invalid_argument`
- `read_text`：同一读通道，以字符视图返回，不解码、不校验字符集，多字节字符可能跨块
- `finish`：半关闭发送方向；隧道未中止时幂等
- `capsules`：独占借用为 Capsule 流
- `datagrams`：独占借用为原始 HTTP Datagram 通道
- `udp`：独占借用为 CONNECT-UDP 数据包通道

#### `http_capsule`

拥有一个 Capsule 负载；存储在后续读取、流销毁与连接退役后仍有效（即使仍有未读输入）。须在所属 worker 退役前在该 worker 上销毁。

- `take_text`：仅右值移出负载字符存储并清空源

#### `http_capsule_stream`

RFC 9297 可靠 Capsule Protocol。只能经 `http_tunnel::capsules()` 创建；远端中断与失败以 `std::error_code` 值返回。

- `read`：读取下一个 Capsule；`nullopt` 为 EOF；未知类型也交付，由协议使用方忽略不理解的类型。底层隧道已在本地中止时，Capsule 和 Datagram 读取返回 `operation_canceled`，不再交付缓存数据或旧 EOF。
- 发送前接管已拥有的负载，容量允许时直接前插帧头。

- **写入存储**：整帧直接移交传输；客户端超限帧由同一拥有型任务分片，每片独立持有发送存储。
- **分片期限**：全部片段共用同一绝对操作截止期，不按片刷新超时。

#### `http_datagram`

拥有一个不透明 HTTP Datagram 负载，在后续读取、流与连接退役、客户端停机后仍有效；须在所属 worker 退役前销毁。

#### `http_datagram_stream`

RFC 9297 数据报通道：可用时使用原生 QUIC DATAGRAM，否则回退可靠 DATAGRAM Capsule，读取同时接受两种表示；模式在创建时固定（`datagrams()` 或 `udp()`），其他 Capsule 类型被静默丢弃，畸形 DATAGRAM Capsule 只终止本隧道；任意 Capsule 流不能提升为本通道。空负载是数据，空 `optional` 是 EOF。`operation` 与借用规则同 `http_capsule_stream`。

<a id="web-static"></a>

## 10. 静态文件

本章覆盖不可变目录快照 `static_root_snapshot` 及其选项。单文件响应 `c.response().file()` 与目录响应 `c.response().static_file()` 的契约见 [`"ruvia/context.h"`](#api-context-h)；宿主挂载入口见 [`set_static_root`](#api-dispatch-configuration-h)，配置字段见 [`static_root_publisher_config`](#api-app-h)。

<a id="api-static-root-h"></a>

### 10.1 `static_root.h`：不可变目录索引与快照发布者

源码：[`static_root.h`](../ruvia-web/include/ruvia/static_root.h)

- **一次建索引**：构造函数扫描根目录，为每个条目记录大小、`ETag`、`Last-Modified` 与身份（设备、inode、修改时间）；服务请求时查索引，不再访问目录。相对 URL 键在所有平台使用通用 UTF-8 形式，文件系统 I/O 使用原生路径。
- **独立根不刷新**：独立 `static_root_snapshot` 永不刷新、不压缩。目录变化后：被修改的文件打开时身份校验失败、该请求出错（不以旧大小发送新内容）；新增文件不在索引中，回 `404`；删除的文件打开失败、请求出错；索引构建中任何文件系统操作失败即整体失败。这些状态持续到构造新的 `static_root_snapshot`。
- **路由优先**：请求未命中路由时才查询[挂载的目录](#api-dispatch-configuration-h)，先找真实文件，再考虑 SPA。只有没有方法冲突的 `GET` / `HEAD` 可回退到 SPA；SPA 不会给其他方法增加 `Allow`。静态请求在进入未命中中间件前固定快照，即使中间件挂起期间发布了新版，仍按原快照选择文件。
- **托管静态根**：`set_static_root(config)` 在 `application` 每次 `run()` 时扫描，在 `http_server` / `http_server_group` 启动时用 `start` 调用方的阻塞池扫描。`refresh_interval_` 默认每秒一次，设为 `std::nullopt` 只禁用周期刷新，不免除初始扫描。独立宿主只在首个成员 Worker 上运行一份周期刷新任务，使用该成员的阻塞池；`shutdown` 停止并等待任务结束。`test_app` 在首次 `dispatch()` 扫描，不启动定时器；`router` 不接受根配置。
- **外部发布者**：五种宿主都能 `set_static_root(publisher)`，均不代管刷新。由调用方执行 `refresh_now()` 或 `run_periodic_refresh()`，并自行停止、等待周期任务。重建成功后，同一发布者的所有挂载在下次查找时采用新版；失败时保留上一份完整快照。
- **驻留文件**：不超过 `resident_max_bytes_` 的文件字节按索引顺序驻留内存，总量不超过 `resident_budget_bytes_`；驻留文件在下一次快照前按索引内容服务，即使磁盘已修改。
- **发送生命周期**：驻留文件及内存预压缩版本的完整响应只保活选中的不可变缓冲，不持有整个快照；部分范围仍复制切片。
- **安全默认**：默认拒绝点文件；`static_file()` 的相对路径含 `.` / `..` 段、空中间段、绝对路径或 NUL 一律 `403`。Linux 在保留的根目录句柄之下打开条目（`openat2` 的 `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS`，不支持时逐段 `O_NOFOLLOW`），不会服务根目录之外的文件；Windows 以卷序列号与 FileId 身份校验。
- **HTTP 语义**：内置 `ETag` / `Last-Modified` 条件请求（`304`）、`Range`（`206`，多范围为 `multipart/byteranges`）与目录索引（按 `index_file_` 查找，路径末尾分隔符不影响选择）。

```cpp
using asset_snapshot = std::shared_ptr<const ruvia::static_root_snapshot>;

class assets_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/assets/*", &assets_controller::serve_asset);
    }

private:
    ruvia::task<ruvia::http_response> serve_asset(ruvia::buffered_context& c) {
        const auto& assets = c.worker_state<asset_snapshot>();
        return c.response().static_file(*assets, {.relative_path_ = c.request().param("*").value_or("")});
    }
};

// 在 main() 中、启动 Worker 前构建一次，所有 Worker 共享只读快照。
auto assets = std::make_shared<const ruvia::static_root_snapshot>(
    "public/", ruvia::static_root_options{.cache_control_ = "public, max-age=3600"});
ruvia::app().use_worker_state<asset_snapshot>([assets = std::move(assets)] { return assets; })
            .controller<assets_controller>();
```

- **借用与快照固定**：`static_file()` 在返回冷任务前同步固定 `static_root_snapshot` 的内部不可变快照；传入临时根的重载已删除。
- **扩展名白名单**：`file_types_` 为 `kind::only` 时必须给出非空 `extensions_`（可带或不带前导 `.`，大小写不敏感）；`defaults` 与 `all` 时 `extensions_` 必须为空，否则构造抛 `std::invalid_argument`。
- **MIME 覆盖**：`mime_types_` 中扩展名大小写不敏感、可省略前导 `.`，重复扩展名抛 `std::invalid_argument`；未覆盖的扩展名按内置猜测，猜测结果为 `application/octet-stream` 时改用 `default_content_type_`。
- **公开隐藏路径**：仅为有意发布隐藏路径的根（如 ACME 的 `.well-known/`）设置 `dotfiles_ = static_dotfile_policy::serve`。
- 示例：[`files_static.cpp`](../examples/files_static.cpp)。

#### 文件类型策略

嵌套 `kind`：

| 枚举值 | 说明 |
| --- | --- |
| `defaults` | 只服务内置默认扩展名集合 |
| `all` | 服务任意扩展名 |
| `only` | 只服务 `extensions_` 列出的扩展名 |

- `extensions_`：`only` 模式的白名单；其他模式必须为空

#### 策略枚举

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `static_range_request_policy` | `ignore`、`honor` | 是否处理 `Range` 请求 |
| `static_response_validator_policy` | `omit`、`emit` | 是否输出 `ETag` / `Last-Modified` 验证器 |
| `static_dotfile_policy` | `deny`、`serve` | 是否服务名称以 `.` 开头的文件与目录 |

#### `static_root_options`

静态文件配置会按响应头发送规则校验 `cache_control_`、默认媒体类型和自定义 MIME 映射。例如，`Cache-Control: max-age="60"` 应改为 `max-age=60`，不会等到第一次请求才报错。

- `index_file_`：目录索引文件名；空值禁用，拒绝 `.`、`..`、路径分隔符和 NUL
- `mime_types_`：扩展名到类型的覆盖表
- `response_validators_`：验证器策略
- `dotfiles_`：点文件策略；默认拒绝，避免暴露 `.env`、`.git/config`、`.htpasswd`
- `resident_max_bytes_`：单文件驻留上限（默认 64 KiB）；`std::nullopt` 禁用驻留，`0` 或大于 `resident_budget_bytes_` 抛 `std::invalid_argument`
- `resident_budget_bytes_`：驻留总预算（按索引顺序，默认 16 MiB）；`std::nullopt` 禁用驻留，`0` 抛 `std::invalid_argument`
- `spa_fallback_file_`：相对于根目录的单页应用入口；未匹配的 GET/HEAD 导航路径在末段无扩展名且未被排除时回退到此文件
- `spa_fallback_exclude_prefixes_`：与请求一样解码一次，按完整路径段排除；`/%61pi` 排除 `/api` 与 `/api/users`，不排除 `/apiary`。配置时拒绝非法转义、编码分隔符与无效路径

#### `static_file_metadata` 与 `static_root_snapshot`

`static_file_metadata`：索引条目的只读元数据快照，所有字符串视图借用所属 `static_root_snapshot`。

- `etag_`：预计算的强 `ETag`（未启用验证器时为空）

- `static_root_snapshot`：同步构建一次性索引；禁止在活跃 Worker 事件循环线程上调用（抛 `std::logic_error`，改用 `open_async`）；选项非法抛 `std::invalid_argument`，文件系统操作失败使构造失败
- `open_async`：调用时校验配置并拥有化 `options`。配置非法或显式 `worker` 无效时同步抛 `std::invalid_argument`；不带 `worker` 的重载要求当前线程为活跃 Worker，否则同步抛 `std::logic_error`。显式池在调用时固定，不延长其寿命；投递时原池已退役，`co_await` 抛 `blocking_operation_rejected`（`pool_stopped`）。目录不存在（`std::invalid_argument`）或遍历失败（`std::filesystem::filesystem_error`）也在等待时抛出
- `static_root_snapshot`、`operator=`：可移动；**移走后状态**：`valid() == false`、`path()` 返回空路径、`entry_count() == 0`、`find()` 与 `resolve()` 安全返回 `std::nullopt`，传给 `c.response().static_file(root, ...)` 同步抛 `std::logic_error`（移动前须确保无在途借用视图）
- `valid`：是否持有有效索引状态（移走后为 `false`）

#### 快照的发布与刷新

`static_root_publisher` 可跨线程共享，复制只共享状态。根路径不得为空或含 NUL。默认每秒刷新，`std::nullopt` 禁用周期刷新；失败保留旧快照并递增 `refresh_failures()`。单文件和总驻留上限默认 64 KiB / 16 MiB，`std::nullopt` 禁用，零非法。可预生成 gzip、br、zstd，默认大小范围 1–256 KiB。

`static_root_publisher`：

- `static_root_publisher`：同步构建初始完整快照并初始化发布者状态；**禁止在活跃 Worker 事件循环线程上调用（抛 `std::logic_error`，改用 `open_async`）**；相对根路径以初次构建时的工作目录为基准，刷新仍重新解析该路径上的符号链接。拷贝/移动均 `noexcept = default`（拷贝共享同一底层状态）
- `open_async`：返回冷任务前校验并复制借用文本。须在指定 `worker` 上等待，首次扫描与预压缩在其阻塞池执行；无效 Worker 同步抛 `std::invalid_argument`，池拒绝、超时或取消抛 `blocking_operation_rejected`
- `valid`：是否持有有效发布者状态（**移走后状态**：`valid() == false`、`refresh_interval()` 返回 `std::nullopt`、`refresh_failures() == 0`、`generation() == 0`；调用 `path()`、`snapshot()`、`refresh_now(...)`、`run_periodic_refresh(...)` 一律同步抛 `std::logic_error("static_root_publisher is empty")`）
- `refresh_failures`：累计刷新失败次数
- `generation`：单调快照代际（从 1 开始）；仅在重建发布变更后的新快照时递增
- `snapshot`：获取当前已发布的不可变快照；任意线程安全
- `refresh_now()`：在非 Worker 线程同步重建索引。在活跃 Worker 线程上调用抛 `std::logic_error`（不计入刷新失败，改用异步重载）
- `refresh_now(worker)`：将重建卸载到 `worker` 的阻塞池执行

两种刷新方式均在目录树变化时原子发布新快照并返回 `true`；无变化或普通扫描失败返回 `false`。重建时分配失败保留旧快照并抛出 `std::bad_alloc`。多个调用合并为一次重建时，共享结果或异常，失败只计一次。

自管运行时用 `run_periodic_refresh` 驱动；禁用周期刷新时立即返回，不设定时器。

<a id="web-client"></a>

## 11. 出站客户端与异步 DNS 解析

<a id="api-client-transport-config-h"></a>

### 11.1 `client_transport_config.h`：出站传输配置

源码：[`client_transport_config.h`](../ruvia-web/include/ruvia/client_transport_config.h)

- **共享形状**：HTTP、原始 TCP、Redis 与数据库客户端都用这两个结构配置 TLS 与 TCP 套接字策略。
- **TLS 总是认证对端**：默认 TLS 1.2 及以上，可经 `minimum_version_` 要求 TLS 1.3；TLS 1.2 只提供 ECDHE + AEAD 套件，所有版本拒绝重协商。
- **身份校验（RFC 9525）**：DNS 名匹配 DNS-ID，IP 字面量匹配 IP SAN，从不使用主题 Common Name，DNS 通配符只覆盖完整的最左标签。
- **异步准备**：HTTP、原始 TCP、Redis 与数据库的构造／注册只拥有配置并做纯校验，不读取凭据。凭据文件、默认 CA 与 TLS 上下文在 `connect()`、HTTP 首次请求或显式异步注册准备时经绑定的 `blocking_pool` 读取、解析及物化；缺池或拒绝传播失败，不回退到 worker 同步执行。准备计入同一次绝对预算与取消范围；调用方已启动的不可抢占工作必须先 join，再拒绝过期／已取消结果的发布，因此取消返回可能晚于截止期。
- **分配失败**：HTTP 客户端准备 TLS 凭据时发生的 `std::bad_alloc` 不会被缓存为配置错误。即使同时取消或超时，执行准备的调用仍传播该异常；后续请求可重新准备。
- **TCP 策略**：已启用的策略无法应用时建连失败。
- **信任快照**：HTTP、TCP 与 Redis 成功准备后共享／复用不可变凭据与默认 CA 快照，握手不再延迟读取 hash 目录；系统 CA 更新只在新建或重新准备配置后生效。TLS 会话的 `SSL_new` 在异步 prepare 完成后执行。数据库驱动的原生启动边界见 [`"ruvia/db_executor.h"`](#api-db-executor-h)。
- **共享准入**：HTTP、TCP 与 Redis 的同一 TLS 配置只保留一次在途解析；已就绪结果不再进入阻塞池。
- **等待取消**：只等待共享结果的调用方可独立取消或超时，不终止其他调用方的准备。
- `tls_version`、`tls_identity_config`、`max_outgoing_tls_records` 见 [`"ruvia/tls_config.h"`](#api-tls-config-h)。

#### 传输策略

`client_tls_mode`（供原始 TCP、SQL 与 Redis 客户端使用；编译期不含不安全跳过选项）：

| 枚举值 | 说明 |
| --- | --- |
| `verify_identity` | TLS 并验证对端身份 |
| `disabled` | 明文 |

`http_client_tls_mode`（仅 HTTP 客户端）：

| 枚举值 | 说明 |
| --- | --- |
| `verify_identity` | TLS 并验证对端身份 |
| `disabled` | 明文 |
| `insecure_skip_verify` | 仅 HTTP 客户端可显式跳过服务端身份验证，不能用于 `receive_origins_` 或学习 Alt-Svc |

`client_tls_options`（TLS 参数公共核心，由 `client_tls_config` 与 `http_client_tls_config` 共用；文件与内存 PEM 均全栈支持，包括原生 PostgreSQL 与 MariaDB 驱动）：

- `minimum_version_`：最低 TLS 版本；QUIC 另外要求 TLS 1.3，不会降低此值
- `trust_`：认证服务器的 CA 信任源（封闭 `std::variant`：`tls_system_trust` / `tls_ca_file` / `tls_ca_pem`；全栈支持内存 PEM）
- `server_name_`：SNI 与校验名（IP 字面量或 ASCII DNS 名）；`nullopt` 用配置的主机；IP 字面量匹配 IP SAN
- `max_outgoing_records_`：出站 TLS 记录数上限，取值 `1..max_outgoing_tls_records`；也适用于数据库连接
- `ktls_`：Linux 出站 TCP TLS 连接机会性启用内核 `SOL_TLS`（内核/套件不支持或非 Linux 平台自动回退用户态 OpenSSL；`false` 显式关闭；计入客户端 TLS 配置指纹）

`tcp_no_delay_policy` / `tcp_keep_alive_policy`：

| 枚举值 | 说明 |
| --- | --- |
| `system_default` | 保留系统默认 |
| `enable` | 启用 `TCP_NODELAY` / TCP keep-alive |

- `validate_client_tcp_config`：校验 `no_delay_` 与 `keep_alive_` 枚举值合法性；非法底层枚举值同步抛 `std::invalid_argument`

<a id="api-http-client-types-h"></a>

### 11.2 `http_client_types.h`：HTTP 客户端配置与值类型

源码：[`http_client_types.h`](../ruvia-web/include/ruvia/http_client_types.h)

- **alias 隔离**：每个 `http_client_config` 是一个具名 origin，独立拥有传输、TLS、Cookie 与连接上限；`http_client_worker_config` 由同一拥有者（或应用 worker）的全部 alias 共享，两级上限取更紧者。
- **按需建连**：连接按路由（拨号 host、拨号端口、TLS server name、ALPN 报价）按需创建，首个请求前不存在任何连接；Host / `:authority` 不入复用键。
- **拨号与身份分离**：`base_url_` 决定逻辑 origin、默认 SNI 与证书校验名；`dial_host_` / `dial_port_` 只改物理拨号；请求可经 `http_client_request_options` 逐请求覆盖。
- **无固定源站的出口 alias**：`base_url_` 只写 scheme（`"https://"` / `"http://"`）时每个请求必须给 `authority_`，构造期要求 `address_validator_`，并拒绝 Cookie 配置与 `tls_.options_.server_name_`。
- **错误模型**：`http_client` 全部远端 I/O 与协议失败以 `tl::expected<..., http_client_failure>` 返回（错误码为 `http_client_errc` 或超时/取消 `std::errc::timed_out` / `std::errc::operation_canceled`）；本地前置违约同步抛 `std::invalid_argument` / `std::logic_error`。

```cpp
ruvia::app().install(ruvia::use_http_client({
    .alias_ = "api",
    .base_url_ = "https://api.example.com",
    .request_timeout_ = std::chrono::seconds(10),
}));
```

- **注册与清除**：`use_http_client(http_client_config)`、`use_http_client_worker(http_client_worker_config)` 和 `clear_http_clients()` 返回 `http_client_installer`，用于所有 `capability_host` 宿主（`application`、`http_server`、`http_server_group`、`test_app`）或独立 `worker_capability_catalog` 的 `install()`。`http_client_config` 是全拥有型结构体，可直接按值构造与传递。
- **期限分层**：`acquire_timeout_` 只限制连接或流的准入等待，不截断新连接的 DNS、TCP/QUIC 拨号与 TLS 握手。建连用 `connect_timeout_`，写出用 `write_timeout_`，读取无活动用 `read_timeout_`；各阶段都受 `request_timeout_` 整体约束。`http_client_phase_timeouts` 逐请求收紧相应上限，`operation_options::timeout_` 收紧整体期限；不改变宿主取消。禁用配置上限须在 origin 配置中显式设为 `nullopt`。
- **多路复用准入**：HTTP/2、HTTP/3 等待对端开放流槽时，准入超时只结束等待中的请求，不关闭同一连接上已在工作的流。HTTP/3 上传在等待流槽时超时，排队中的写入和响应等待均返回 `timed_out`。
- **慢速上传**：最终响应头到达前，请求内容的写出进展同样重启读无活动预算。HTTP/2、HTTP/3 按当前流的写入进展续期，其他流的收发不能延长本流的写入期限。
- **流式上传重定向**：跨源跟随后，首个源站的连接池退役仍会取消尚未完成的重定向。已经交付的响应不受这次取消影响，目标源站的连接池也不会随之退役。
- **隧道空闲**：已接受的 CONNECT / Upgrade 隧道不再受 `read_timeout_` 约束，改用 `http_client_tunnel_config::idle_timeout_`。
- **SSRF 策略**：`address_validator_` 校验每个实际数值候选（含替代服务端点），被拒的候选不会拨号；与重定向 origin 策略分开配置。
- **DNS 刷新**：`dns_refresh_interval_` 每周期只重新解析仍有存活连接的拨号域名（IP 字面量不查询），地址集合变化时退役不再包含的地址上的连接。
- **重试次数与判断**：每次请求（重定向逐跳）最多自动重试一次，HTTP/1.1、HTTP/2 和 HTTP/3 共用这一次机会。重试重新获取连接或流，不延长原请求截止期；取消、放弃或超时后不再重试。提交请求头前因 Alt-Svc 建连失败或 WebSocket 扩展 CONNECT 不可用而改选协议，不算重发。`http_client_failure::request_written() == false` 保证尚未向传输提交本请求字节；没有协议保证时非幂等请求不得自动重试。
- **重放条件**：已提交的流式上传、隧道和已向回调交付 1xx 的请求不重放。其余请求须允许 `allow_replay_`，且满足以下条件之一：
  - 复用连接发生 I/O 故障，尚未收到响应，且方法幂等。只收到部分 HTTP/1.1 响应头或正在解码本流的 HTTP/2、HTTP/3 `HEADERS` 时也不重发；单流重置不算连接故障。
  - HTTP/2 `REFUSED_STREAM`、HTTP/3 `H3_REQUEST_REJECTED` 或 `GOAWAY` 明确排除本请求且没有处理迹象时，非幂等请求也可重发。HTTP/2 有效流级 ALTSVC、关联推送承诺或 HTTP/3 有效关联 Datagram 即使先于响应头到达，也会阻止这类重发。HTTP/3 一旦开始接收响应 HEADERS，即使字段节还不完整或被 QPACK 阻塞，也不再视为未处理。
  - HTTP/2 `HTTP_1_1_REQUIRED` 要求改用 HTTP/1.1，且本请求允许该版本。单独的流重置不保证未处理，只有幂等请求可据此重发；不改变其他请求的协议选择。
  - 本次 HTTP/3 请求实际使用 0-RTT，早期数据被拒或收到 `425` 时，握手后重发，不再使用早期数据。带有上游 `Early-Data` 标记的请求收到 `425` 时直接交付，不代为重发（RFC 8470 §5.2）。

#### 版本、Cookie 与超时收紧

`http_client_versions`：请求可用的 HTTP 版本集合，至少一个且须已编译进库（否则 `std::invalid_argument`）。https：TCP 连接的 TLS ALPN 报价 `http1_` / `http2_`；只有 `http3_` 时直连 QUIC；`http3_` 与 TCP 版本并存时，跟随同一路由已认证响应通告的 Alt-Svc `h3` 升级；无 `http3_` 时 Alt-Svc 从不升级请求。http：`http1_` 用 HTTP/1.1，只有 `http2_` 为 prior-knowledge h2c，`http3_` 需要 https。

- **替代服务**：缓存按逻辑源站（方案、主机、有效端口）和实际路由（拨号主机、拨号端口、TLS 校验名）隔离。不同源站即使复用同一连接，也不会共用或清除彼此的通告。响应通告的 `ma` 扣除响应的当前年龄（RFC 7838 §§2、3.1）。使用通告的端点时，请求携带该端点的 `Alt-Used`，不改变原始 `:authority`，也不覆盖调用方提供的 `Alt-Used`。调用方只能提供一行，值为主机和可选端口。HTTP/3 直连不自动添加该字段。
- **`421 Misdirected Request`**：忽略该响应的 `Alt-Svc`（包括 `clear`），不自动重发。若本次请求实际使用了替代服务，收到响应头时就移除该源站和路由下的对应候选，保留其他候选。调用方填写的 `Alt-Used` 不影响此判断（[RFC 7838 §6](https://www.rfc-editor.org/rfc/rfc7838.html#section-6)）。

`http_client_received_cookie_policy`：

| 枚举值 | 说明 |
| --- | --- |
| `ignore` | 忽略响应 `Set-Cookie` |
| `retain_and_send` | 保存到 alias 的 Cookie jar 并在后续请求发送 |

`http_client_phase_timeouts`：各字段为可选正时长，未设继承 origin；已设只收紧对应上限（如 `{.read_ = std::chrono::milliseconds(100)}`），非正值抛 `std::invalid_argument`。不能逐请求禁用配置阶段期限。

#### 回调

- 事件循环按线上顺序交付每个 1xx（不含成功升级的 101）。请求沿重定向链共用一个回调，字段只借到回调完成。异常终止交换，挂起仍计入总期限，取消或超时后不交付已到达的最终响应。HTTP/1 临时响应要求关闭，或 HTTP/1.0 临时响应带 `Transfer-Encoding` 时先停上传并关闭，仍调用回调，随后因无最终响应报 `io_error`。
- 重定向前每跳观察一次，同步判断返回 `false` 即交付当前响应。`address_validator_` 在拨号前同步检查 DNS 结果与字面量地址，共享给多个 Worker 时必须线程安全。校验期间发生的取消或超时仍生效，旧解析结果不会覆盖校验期间更新的地址快照。

#### `http_client_request_options`

只可移动（拥有 1xx 回调）。经 `configure()` 整体替换。

- `decode_content_`：`nullopt` 继承 origin；`false` 保留编码字节与原字段的原样流
- `field_source_`：`forwarded` 使用接收/转发语义，不套用自生成字段的发送方限制；分帧与歧义校验不放松
- `fresh_connection_`：使用独立物理连接，不借用也不归还业务复用池（仍计入 `max_open_`）
- `allow_replay_`：`false` 禁止自动重发已提交的请求（即使对端保证未处理），并禁用该请求的 HTTP/3 0-RTT；不禁止提交前重新准入或选路，不改变重定向策略
- `timeouts_`：只收紧 origin 的阶段超时上限
- `authority_`：逻辑 Host / `:authority`（`host[:port]`，无 userinfo）；不同于 alias authority 时不使用 Cookie jar，跨 origin 重定向丢弃全部覆盖；Alt-Svc 按逻辑源站和实际路由记录
- `server_name_`：TLS SNI 与证书校验名，默认取有效 authority 的 host（IP 字面量不发 SNI，按 IP SAN 校验）；HTTP/2/3 连接上发送其他 authority 时由调用方保证证书覆盖它（RFC 9113 §9.1.1、RFC 9114 §3.3）

未设字段继承 alias；scheme 始终来自 alias 的 `base_url_`。

#### 响应分帧与连接信息

`http_client_response_framing`：

| 枚举值 | 说明 |
| --- | --- |
| `none` | 无正文 |
| `fixed_length` | HTTP/1 `Content-Length` 定长 |
| `chunked` | HTTP/1 `chunked` |
| `close_delimited` | HTTP/1 以关闭连接界定 |
| `stream` | HTTP/2 / HTTP/3 流分帧 |
| `tunnel` | 已建立的 CONNECT 隧道 |
| `protocol_upgrade` | HTTP/1.1 `101` 协议升级 |

`http_client_connection_info`：

- `id_`：物理连接身份（非槽位）；重新拨号产生新 id，旧 id 不能关闭新连接
- `reused_`：是否复用连接
- `ktls_send_`：该物理连接的出站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文、QUIC、未启用或回退用户态时为 `false`）
- `ktls_recv_`：该物理连接的入站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文、QUIC、未启用或回退用户态时为 `false`）

#### `http_client_redirect_hop`

跟随重定向前传给 `on_redirect` 的逐跳观察。`source_target()` / `target()` 是不含片段的线上请求目标；`source_url()` / `target_url()` 按 RFC 5952 规范化 IPv6 字面量，保留 URL 片段，`location()` 仍返回原始字段值。`Location` 未指定片段时继承上一跳，显式 `#` 以空片段替换（RFC 9110 §10.2.2）。对象不可复制或移动；借用视图只在同步或异步回调完成前有效，需保留时在回调内复制。

- `cross_origin`：是否跨 origin

#### 扩展与预算配置

`dns_snapshot()` 与 `update_dns()` 直接使用 `ruvia-http` 的值类型 [`ip_endpoint`](ruvia-http.md#api-ip-address-h)。若 `address_validator_` 在校验期间调用 `update_dns()` 成功替换快照，外层更新不会覆盖新快照；尚未开始的拨号使用新地址。

`http_client_advertisement_config`：连接通告只是可选观察，不改变注册的 origin、连接合并、TLS 身份或缓存策略。

- `max_queued_advertisements_`：排队通告上限，超出计入 `dropped_advertisements_`
- `max_retained_bytes_`：保留字节上限，含调用方轮询后仍持有的观察

`http_client_push_config`（HTTP/2 Server Push）：

- `max_queued_pushes_`：排队推送上限
- `max_concurrent_pushes_`：并发推送上限
- `timeout_`：推送超时

`http_client_upload_config`（`upload()` 参数）：

- `content_length_`：已知长度必须恰好写满；HTTP/1 Trailer 需要 `chunked`，无 Trailer 时 HTTP/1 收尾使用定长线面存储
- `max_chunk_bytes_`：单次 `write()` 的块上限；更大的源须拆成顺序写入
- `continue_timeout_`：等待 `100 Continue` 的时限

`http_client_tunnel_config`（`open()` / `upgrade()` 参数，CONNECT、CONNECT-UDP 与 HTTP/1.1 Upgrade 共用）：

- `max_chunk_bytes_`：单次传输写入上限，独立于 Capsule 负载上限
- `idle_timeout_`：接受后任一方向无字节达此时长即以 timeout 关闭（非空时须为正值，否则抛 `std::invalid_argument`）；`read_timeout_` 不再适用；`nullopt` 仅受 `request_timeout_` 约束

`http_client_result_budget_config`：约束收集响应正文时可保留的字节——独立客户端按拥有者计，应用内按一个业务 worker 的全部 alias 计。

- `max_retained_bytes_`：同时持有的 `bytes()`、`json<T>()` 结果的正文总字节数上限（按收集到的未读正文计量，自动解码时按解码后的大小计量，不估算模型堆内存）。
- `max_in_flight_bytes_`：worker 本地共享的在途响应预算；含元数据、压缩输入、各层保留的中间缓冲和解码输出。解码缓冲扩容时，新旧两块同时占用预算

`http_client_worker_config`：由独立 `http_client` 的全部 alias（或经 `host.install(ruvia::use_http_client_worker(...))` 配置的一个应用 worker）共享；alias 的 `connection_limits_` 仍适用，取更紧者。

- `max_idle_http1_`：全部 alias 合计保留的空闲 HTTP/1 连接，超出关闭任一 alias 最久未用者
- `max_idle_multiplexed_`：无流的 HTTP/2、HTTP/3 连接合计上限

`http_client_http3_config`：

- `max_alt_svc_entries_`：跨路由 Alt-Svc 缓存容量。单批通告超出容量时优先保留靠前候选；跨路由最久未用先淘汰。重新通告时移动旧记录并保留失败退避。过期与退避均使用单调时钟，超出时钟范围时饱和到最大时间点
- `enable_early_data_`：启用 0-RTT；仅在首次尝试时，对允许重放、无正文、非上传、非隧道且未指定 `fresh_connection_` 的 `GET` / `HEAD` / `OPTIONS` / `TRACE` / `QUERY` 提前发送。`field_source_ == forwarded` 或带 `Early-Data` 字段时不提前发送
- `max_datagram_bytes_`：数据报大小上限
- `max_stream_output_bytes_`：每流待确认输出上限

`http_client_connection_limits`：

- `max_open_`：全部路由与协议的物理连接（含拨号中与空闲）；到达上限时关闭最久未用的空闲连接，否则在 `acquire_timeout_` 内等待。HTTP/3 路径迁移中的连接仍占槽位，但不阻止新拨号淘汰其他空闲连接。显式 `std::nullopt` 表示无上限。
- `max_idle_http1_`：跨路由保留的空闲 HTTP/1 连接，超出立即关闭最久未用者

#### `http_client_config`（全拥有型配置）

- `base_url_` 只写 scheme 时为无固定源站的出口别名。
- `dial_host_`：仅覆盖物理拨号主机
- `dial_port_`：仅覆盖物理拨号端口
- `address_validator_`：数值候选校验器；配置可复制并被多个 worker 共享，因此共享同一目标
- `decode_content_`：自动解码 `Content-Encoding`
- `connection_limits_`：连接上限
- `max_buffered_requests_`：等待连接的请求上限
- `max_cookies_`：Cookie jar 条目上限
- `max_cookie_bytes_`：Cookie jar 字节上限
- `connect_timeout_`：每次准入后开始的建连时限；`nullopt` 时只受请求总期限和逐请求 `connect_` 约束
- `write_timeout_`：每次传输写入的时限；普通 HTTP/1 请求头与即时正文共享一次写入
- `read_timeout_`：响应读取无活动时限，每次收到字节重启；最终响应头到达前，发送请求正文、末块或尾字段以及完成上传也会重启该时限，但不延长请求总期限。等待调用方消费缓冲正文时不算无活动；WebSocket 仅约束握手响应，不约束已建立会话等待下一条消息
- `request_timeout_`：一次交换的总期限（准入、建连、请求传输、响应头与完整正文，含等待慢消费者）；到期以 timeout 失败并丢弃连接；操作自身超时只能收紧它；已接受 WebSocket 无隐式总寿命
- `acquire_timeout_`：等待连接或流准入的时限，不含建连与握手；`request_timeout_` 为 `nullopt` 时也生效
- `idle_timeout_`：池化 HTTP/1 连接或无流 HTTP/2 连接空闲这么久即关闭；空闲 HTTP/1 直接等待 socket 就绪，对端结束或发送字节即关闭
- `http2_ping_interval_`：HTTP/2 无输入达此间隔发 PING，再过一个间隔仍无输入以 timeout 失败；`nullopt` 不发 PING
- `max_response_bytes_`：响应缓冲正文上限
- `max_decompression_ratio_`：流式 `Content-Encoding`（gzip/deflate/br/zstd）解压炸弹比率上限；解码输出超过 1 MiB 后按级增量校验
- `max_decompressed_response_bytes_`：单个响应增量解压后的最大总字节数上限
- `versions_`：alias 请求默认版本
- `tls_`：https 使用；`http_client_tls_mode::disabled` 被拒绝（改用 http）
- `request_target_policy_`：出站请求目标语法校验策略（[`"ruvia/http_uri.h"`](ruvia-http.md#api-http-uri-h)）
- `user_agent_`：请求或握手未带 `User-Agent` 时发送；调用方字段替换它，空配置不发送。非空配置须符合产品和注释语法，例如 `tool/1.0 (linux)`，否则构造时抛 `std::invalid_argument`（RFC 9110 §10.1.5）
- `cookies_`：预置拥有型 Cookie，与保留 Cookie 同样存储：从不随 TRACE（RFC 9110 §9.3.8）或到其他 authority 的隧道（RFC 10025 §5.8）发送；同名预置项后者替换前者；受 `max_cookies_` / `max_cookie_bytes_` 约束。调用方显式 `Cookie` 按顺序合并，忽略空片段；收到的无名 Cookie 只回发值。新生成的 TRACE 拒绝显式 `Cookie`、`Authorization`、`Proxy-Authorization`

#### 错误类型（`http_client_errc` 与 `http_client_failure`）

`http_client_errc`（`std::is_error_code_enum<ruvia::http_client_errc>` 特化为 `std::true_type`，可隐式构造 `std::error_code`）：

| 枚举值 | 值 | 说明 |
| --- | --- | --- |
| `not_configured` | `1` | alias 未配置 |
| `invalid_request` | `2` | 请求非法 |
| `resolve_failed` | `3` | DNS 解析失败 |
| `connect_failed` | `4` | 建连失败 |
| `tls_failed` | `5` | TLS 失败 |
| `protocol_unavailable` | `6` | 所选版本集合或对端协议能力不满足请求（如 HTTP/2 或 HTTP/3 对端未启用扩展 CONNECT 且没有其他可用版本）。HTTP/3 握手未协商出 ALPN `h3` 时，客户端以 QUIC `0x0178` 关闭连接，不在该连接上写入新请求。 |
| `io_error` | `7` | 传输 I/O 错误 |
| `protocol_error` | `8` | 协议错误（含畸形 `Content-Encoding`） |
| `response_too_large` | `9` | 响应超过上限 |
| `queue_full` | `10` | 等待队列满 |
| `closing` | `11` | 客户端或连接正在关闭 |
| `result_budget_exceeded` | `12` | 结果预算耗尽 |
| `handshake_rejected` | `13` | WebSocket 握手被拒，`status()` 给出拒绝状态 |
| `message_too_large` | `14` | 消息超过上限 |
| `websocket_eof_before_close` | `15` | WebSocket 客户端会话的对端未发送 Close 帧即结束传输（见 [WebSocket 关闭](#api-websocket-h)）；按错误码识别，不匹配异常文本 |
| `invalid_json` | `16` | 响应正文无法解析或校验为目标 JSON 模型 |

远端和交换失败由 `http_client_failure` 返回，错误码为 `http_client_errc` 或 `std::errc::timed_out` / `operation_canceled`。

- `request_written`：`false` 保证尚未向传输提交任何字节（排队、拨号、TLS 阶段）；`true` 表示可能已有字节到达对端，超时与取消同样保留
- `redirect_hops()` 返回已跟随的重定向次数，`followed_redirect()` 表示是否至少跟随了一跳。响应交付后，读取正文、解析 JSON 或调整优先级失败时仍保留跳数，`connection_info()` 指向最终响应的连接快照。

#### `http_client_stats`

- `buffered_requests_`：等待连接的请求（`max_open_` 槽位、协商中的同路由连接、HTTP/2/3 流容量或 HTTP/1 串行交换），受 `max_buffered_requests_` 约束
- `failed_requests_`：失败请求
- `plaintext_bytes_sent_`：在 HTTP/隧道边界完成的明文应用字节（含 I/O 错误时已完成的前缀与 HTTP 分帧、隧道负载；不含 TLS 开销与解码膨胀）
- `idle_connections_with_pending_input_`：空闲期间收到传输字节或缓冲 TLS 记录而退役的 HTTP/1 连接
- `open_connections_`：全部路由与协议的连接对象（拨号中、使用中、空闲或关闭但仍有请求在收束）
- `dropped_advertisements_`：因队列或字节上限丢弃的通告
- `rejected_pushes_`：拒绝的推送

<a id="api-http-client-h"></a>

### 11.3 `http_client.h`：HTTP 客户端、请求与响应

源码：[`http_client.h`](../ruvia-web/include/ruvia/http_client.h)

- **两种拥有者**：独立 `http_client(worker_ref, ...)` 可直接用于其他项目，不要求 `application`、路由或 `context`；应用或独立服务器内用 `.install(ruvia::use_http_client(config))` / `.install(ruvia::use_http_client_worker(worker_config))` 注册，处理器经纯能力自由函数 `ruvia::http(c)` / `ruvia::http(c, alias)` 借用，独立拥有者经 `executor()` / `executor(alias)` 借用。两者都返回 `http_executor` 句柄。
- **句柄作用域**：请求中的 `http_executor` 受请求作用域约束，不能跨请求保存；`with_options(operation_options)` 附加用户取消与更紧期限，但不能替换请求宿主取消。
- **单次消费构建器**：`http_client_request`、`http_client_tunnel_request`、`http_client_websocket_request` 的终结方法为 `&&` 限定，设置方法保持值类别，具名构建器须用 `std::move(builder).send()` 等右值形式消费。三者与 `test_request` 共用[请求首部集合](#api-request-headers-h)。构建器在返回冷任务前拥有全部输入。允许重定向时，各跳共享超出字符串内联容量的不可变缓冲正文；丢弃正文时也移除 `Last-Modified` 等正文相关首部（RFC 9110 §15.4），在途驱动仍持有自己的正文份额。
- **请求认证**：`.basic_auth(username, password)` 和 `.bearer_auth(token)` 设置 `Authorization` 请求头。Basic 用户名不能含 `:`，用户名和密码都不能含 ASCII 控制字节（`0x00`–`0x1F`、`0x7F`）；密码允许 `:`（RFC 7617 §2）。Bearer 须符合 RFC 6750 §2.1 的 `b64token` 语法。非法输入抛 `std::invalid_argument`，不替换已有凭据。使用验证对端身份的 HTTPS 连接传输凭据。
- **来源字段**：明文 HTTP 请求若自生成的 `Referer` 指向 `https:` 或 `wss:`，客户端在写出请求前返回 `invalid_request`。自动跟随跨源重定向时移除自生成的 `Referer`，即使回调允许降级也不携带。`field_source_ = forwarded` 保留原值（[RFC 9110 §§10.1.3、15.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-10.1.3)）。
- **终结动词**：`send()` 一次 HTTP 交换；`upload()` 流式上传交换；`proxy_to()` 双向流式转发；`upgrade()` 建立 HTTP/1.1 Upgrade 隧道；`open()` 建立 `CONNECT` / `CONNECT-UDP` 隧道；`connect()` 建立客户端 WebSocket。
- **线性正文**：`bytes()`、`json<T>()`、`body()` 消费同一条线性正文流，不缓存可重读副本；收集同时受 `max_bytes`、alias `max_response_bytes_` 与 worker 结果预算约束。
- **逐次操作期限**：出站流式与会话 I/O 的末参数为 `operation_options operation = {}`（见 [core](ruvia-core.md#api-operation-options-h)），从操作启动起计时，非正超时在调用处抛 `std::invalid_argument`；请求自身期限与宿主取消仍约束整个交换。
- **就绪读取**：单次明文读取的已就绪完成在等待器挂起前消费，不额外排队；未就绪读取仍在所属 worker 上恢复，TLS 组合读取保持异步驱动。
- **失败阶段**：后续正文失败不撤销已校验的终态头，正文接口保留并返回原失败（`http_client_failure`）；信息回调与必需内容解码失败仍阻断头交付。
- **重连筛选**：已连接或仍有 HTTP/1 操作的槽位不做 HTTP/2 存活查询；其余槽位继续校验会话与流占用，路由隔离与空闲复用顺序不变。
- **worker 亲和**：响应、隧道、推送与通告是 worker 亲和的独立拥有对象，可在客户端停机后存活，但须在所属 `worker_ref` 退役前销毁。
- **按需包含模型 JSON 头**：`"ruvia/http_client.h"` 仅包含轻量 `"ruvia/validation_issue.h"`（不包含 `"ruvia/json_value.h"` 或 `"ruvia/model_json.h"`）；调用 `http_client_request::json(value)` 或 `http_client_response::json<T>()` 时，按目标类型包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 [`"ruvia/json_value.h"`](#api-json-value-h)。

```cpp
auto client = ruvia::http(c, "api");
auto sent = co_await client.get("/users")
    .query("name", "Ada Lovelace")
    .set_header("Accept", "application/json")
    .send();
if (!sent || !sent->ok()) {
    co_return ruvia::response::text("upstream failed", {.status_ = ruvia::http_status::bad_gateway});
}
auto body = co_await sent->bytes();
if (!body) {
    co_return ruvia::response::text("upstream read failed", {.status_ = ruvia::http_status::bad_gateway});
}
co_return ruvia::response::text(std::move(*body).take_text());
```

| 入口 | 超时或取消时 |
| --- | --- |
| 正文 `read()` / `read_text()`、`bytes()` / `json<T>()` | 只结束本次等待，返回 `http_client_failure`（`timed_out` / `operation_canceled`）；已缓冲正文与读通道保留 |
| 隧道 `read()` / `read_text()` | 只结束本次等待，返回 `tl::unexpected(std::error_code)`（`timed_out` / `operation_canceled`） |
| `http_client_exchange::response()`、`http_client_push::response()` | 只结束本次等待响应头，之后可再次调用。上传交换已启动的重定向仍按请求总期限继续，重试等待不会重放请求或回调；回调捕获的对象须保持有效至回调结束 |
| 上传 `write()` / `finish()`（返回 `http_client_failure`），隧道 `write()` / `finish()`（返回 `std::error_code`） | 中止该交换或隧道（已写出部分无法撤回）；启动前已停止则不排队任何内容 |
| `body().pipe_to(*writer)`、`pipe_to(c)` / `pipe_to(stream)` | 约束整次转发，返回 `http_client_failure`。全文转发已提交头后中止下游；仅转发正文时，若只是本次等待上游被中断且上游仍可读，可续传，若下游写入被中断则中止下游 |

- **重定向**：默认最多 5 跳，只跟随同一 origin 或当前拥有者已注册的其他 origin，未知 origin 或 HTTPS → HTTP 降级返回原响应。跟随后仍为 `OPTIONS` 时，空路径且无查询的目标发送 `OPTIONS *`，显式 `/` 发送 `OPTIONS /`，带查询的空路径发送 `OPTIONS /?...`；`303` 改写为 `GET` 后不使用 `*`（RFC 9110 §4.2.3、RFC 9112 §3.2.4）。`on_redirect` 可在每一跳观察实际目标与保留片段的 URL 并停止；后续跳的期限与首跳共用同一绝对截止期。
- **跨源选池**：按 scheme、URI 主机和有效端口匹配固定 origin；IPv6 按地址比较，主机名忽略 ASCII 大小写，未保留字符的百分号编码与原字符等价。多个 alias 匹配时，HTTPS 优先沿用当前 TLS 配置，再按注册先后选择；原地替换保留顺序，删除后重新注册排在末尾。
- **全文转发**：`response.pipe_to(c)` 与 `response.pipe_to(request_stream)` 共用提交、正文消费与结束主链；转发状态、端到端字段、未读正文与 Trailer，移除逐跳与 `Connection` 命名字段。不转发仅限请求的 `Forwarded` 和 `Early-Data`（RFC 7239 §4、RFC 8470 §5.1），`Trailer` 声明只保留可转发的字段名。
- **转发日期**：保留上游的 `Date`；上游未提供时，以收到最终响应头的时刻补写，替换下游预设的日期，不以开始转发的时刻重新计时（[RFC 9110 §6.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-6.6.1)）。
- **上游字段**：转发 `Allow`、`Vary`、`Accept-Ranges`、`Content-Encoding` 及认证质询时，校验忽略列表空成员，不放宽非空成员语法。`Allow` 和 `WWW-Authenticate` 保留原字段值；质询参数 `=` 两侧的空白只在解析时忽略。保留上游 `Authentication-Info` 头或尾部字段的原值，不转发逐跳的 `Proxy-Authentication-Info`。本地生成字段仍用严格语法，合并 `Vary` 时去除空成员（RFC 9110 §§5.6.1、5.6.3、10.2.1、11.6.1、11.6.3、11.7.3）。
- **双向代理**：`co_await ruvia::http(c).post("/upload").proxy_to(c)` 在同一 Worker 上并发上传下游剩余正文、按全文转发规则回送上游最终响应。方法、目标和普通字段由构建器指定；除网关管理的 `Via` 和 `Max-Forwards` 外，不自动复制请求头或请求 Trailer，不可同时设置缓冲正文。共享调用方、请求宿主和下游的取消信号与最早期限。上游响应提前结束会停止剩余上传，但不会把同时发生的正文读取错误当作取消。返回前回收子任务并释放读取通道。提交前失败可另选响应，提交后失败中断下游，不追加错误页。见 [网关示例](../examples/http_client.cpp)。
- **早期数据**：`proxy_to()` 不假设上游能识别 `Early-Data` 和正确返回 `425`。下游请求的 `transport().early_data()` 为真时，即使方法安全，也在本跳直接回 `425`，不打开上游交换（[RFC 8470 §6.1](https://www.rfc-editor.org/rfc/rfc8470.html#section-6.1)）。
- **转发次数**：下游方法为 `OPTIONS` 或 `TRACE` 时，`proxy_to()` 以收到的 `Max-Forwards` 为准，覆盖构建器设置。缺席则不发送；正数减一，上限为 `UINT64_MAX`。值为零时本跳回答 `OPTIONS`（204），拒绝自动回显 `TRACE`（403）；字段重复或非法时回答 400。以上本地答复不打开上游交换，成功写出即返回成功。其他方法不改写该字段。代理无正文的请求可显式指定 `{.content_length_ = http_content_length(0)}`，避免按未知长度发起上传（[RFC 9110 §7.6.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.2)、§§9.3.7–8）。
- **网关标识**：`proxy_to()` 在构建器已有的 `Via` 之后追加本跳，全文 `response.pipe_to()` 在可转发的上游 `Via` 之后追加本跳。使用接收消息时的 HTTP 版本和化名 `ruvia`，例如把 HTTP/2 响应转给 HTTP/1.1 客户端时追加 `Via: 2.0 ruvia`。普通 `send()`、`upload()` 和仅复制正文的 `body().pipe_to()` 不生成该字段（[RFC 9110 §7.6.3](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.3)）。
- **透明中继**：上游有 `Cache-Control: no-transform` 时，完整 `pipe_to()` 不得把自动解码后的正文或读走部分字节后的剩余正文作为原响应转发（[RFC 9110 §7.7](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.7)）。即使已取出响应头，也会在提交下游前抛 `std::logic_error`。要原样转发，请设置上游请求 `decode_content_ = false` 并保留完整正文；普通客户端读取仍按配置解码。
- **转发校验元数据**：`pipe_to()` 按实际发出的内容与选定表示处理头、尾字段和 `Trailer` 声明。解码时丢弃原摘要并弱化强 `ETag`；调用方已消费部分或全部正文时丢弃原正文和表示的摘要及 `ETag`。把上游正文响应转发给 HEAD 时仅移除不再适用的正文摘要；把上游 HEAD 转发成空正文时，不把原表示的摘要或 `ETag` 用于空正文（RFC 9110 §8.8.3.3、RFC 9530 §§2–3）。
- **转发准入**：元数据在冷任务启动后、目标输出通道内从本响应当前的 `headers()` 准备，不留存冷任务构造时的响应头引用；目标已提交时抛 `std::logic_error`。
- **编码与范围转发**：已消费部分或全部正文，或把上游 HEAD 转成普通正文响应时，剩余内容不能再作为完整的编码流或 `206` 范围响应发送。若仍带有实际内容编码或状态为 `206`，完整 `pipe_to()` 在提交前抛 `std::logic_error`（RFC 9110 §8.4、§15.3.7）。应用可通过仅转发正文的入口，自行选择适用的状态与元数据。
- **`Connection` 字段非法或超限**：上游 `Connection` 提名字段集不为 `http_connection_fields_status::valid`（状态与上限见 [ruvia-http 8.3.3](ruvia-http.md#api-http-proxy-forwarding-h)）时以 `http_client_failure`（`code()` 为 `http_client_errc::protocol_error`）报告。准备转发头时检出：目标头未改动、仍未提交；正文结束、有 Trailer 需要转发时检出：已提交下游被中止，不发送结束与 Trailer。
- **转发长度**：冷任务启动时按累计成功消费量重建未读 `Content-Length`，覆盖目标原有分帧字段；仅当上游字段中仍有未被 `Connection` 提名的 `Content-Length`、没有 `Transfer-Encoding` 且分帧为 `fixed_length` / `none` / `stream` 时才写出，否则由目标按流式分帧；解码后不沿用原始线面长度；上游 HEAD 转成普通正文响应时长度为零，HEAD / 304 的表示长度元数据仍按无正文规则处理。
- **`take_headers()` 之后转发**：字段数组已移出，`pipe_to(c)` / `pipe_to(request_stream)` 只转发状态、未读正文与 Trailer：不转发任何上游字段，也不再按上游 `Content-Length` 重建长度（即使 `content_length()` 仍返回解析值；仅上游 HEAD 的零长度规则仍适用），Trailer 只按固定逐跳名单过滤（已无 `Connection` 提名可用）。
- **转发 Trailer**：重新声明允许转发的尾部字段；`Connection` 提名的字段不出现在声明或尾部。HTTP/1.1 在长度未知、声明或收到 Trailer、或多路复用上游尚可能产生尾部字段时使用 `chunked`；HTTP/1.0 省略可选 Trailer。
- **仅转发正文**：先设置目标元数据并 `commit()`，仅在 `writer` 非空时调用 `body().pipe_to(*writer)`；此入口不提交或结束目标。分块在下游接受后才推进消费，写出失败不预先丢弃未消费正文。
- **上游正文截断**：即使处理器收到 `pipe_to()` 返回的错误后正常返回，已提交的下游也不会被正常结束。HTTP/1 关闭连接，不发送终止块；HTTP/2、HTTP/3 重置该流，不影响其他流。提交前的转发错误不妨碍处理器另选响应。
- **SSE 上游**：把 `body().read()` 的分块交给 `sse_parser`（见 [`"ruvia/http_server_sent_events.h"`](ruvia-http.md#api-http-server-sent-events-h)）。
- **通用 Upgrade**：`request.upgrade()` 总在 HTTP/1.1 上进行（复用 HTTP/1.1 空闲连接或新建只报价 `http/1.1` 的连接），校验 HTTP 切换协定并交付 101 之后的原始字节。显式提供 `connect-udp` 或 `connect-ip` 时也检查无正文 GET、实际选中的协议及 Capsule Protocol 字段约束。非 101 保留为普通 HTTP 响应，拒绝这两种升级后连接不回池。普通 `send()` 不接受意外的 101。
- **HTTP/1.1 CONNECT-UDP**：`connect_udp(...).open()` 只在 `101` 满足 CONNECT-UDP 和 Capsule Protocol 握手要求时交付隧道；不合规的切换返回 `protocol_error`。非 `101` 最终响应保留状态、字段与正文，连接不回池（RFC 9298 §3.3）。
- **HTTP/2 与 HTTP/3 的 MASQUE 隧道**：`protocol(...)` 不区分大小写识别 `connect-udp` / `connect-ip`，发送注册的小写拼写。收到非 2xx 最终响应时保留状态和响应头，立即取消该请求，不继续读取拒绝正文。普通 CONNECT 和其他 Capsule 扩展的拒绝响应仍可正常读取（RFC 9298 §§3.4–3.5、RFC 9484 §§4.4–4.5）。
- **放弃上传**：`exchange.body().abandon()` 只停止发送；HTTP/1 读完响应后关闭连接，HTTP/2 / HTTP/3 只结束发送方向。据 `writable()` 停止泵送正文。
- **WebSocket 客户端**：协议选择以请求的有效 `versions_` 为准。HTTP/2 和 HTTP/3 只有在对端通告 `SETTINGS_ENABLE_CONNECT_PROTOCOL=1` 后才发送扩展 CONNECT（[RFC 8441 §3](https://www.rfc-editor.org/rfc/rfc8441.html#section-3)、[RFC 9220 §3](https://www.rfc-editor.org/rfc/rfc9220.html#section-3)）。收到的 SETTINGS 中该项缺失或为 `0` 时：
  - HTTP/3 改按原路由允许的 TCP 版本协商，不将 Alt-Svc 标记为失效；HTTP/2 则改用另一条 HTTP/1.1 连接进行 Upgrade。没有允许的后续版本时返回 `protocol_unavailable`，`request_written()` 为 `false`。
  - 重新选路只发生在提交握手前，沿用原 TLS 校验和握手截止期，不改变其他请求的协议偏好。已发出的握手遭拒不会换协议重发；`handshake_rejected` 时 `status()` 为拒绝状态。会话契约见 [`"ruvia/websocket.h"`](#api-websocket-h)。
- **独立拥有者收尾**：结束前 `co_await owner.shutdown()`，并在事件循环退役前收束所有已启动任务、销毁响应。
- 示例：[`http_client.cpp`](../examples/http_client.cpp)、[`realtime_tunnels.cpp`](../examples/realtime_tunnels.cpp)。

#### `http_client` 与能力解析自由函数 `ruvia::http(...)`

绑定一个 Ruvia [`worker_ref`](ruvia-core.md#api-worker-ref-h) 的出站 origin 集合，可在所属 worker 动态更新；构造不创建线程，`send()` 按需建连。

- `executor`：选择唯一配置，或集合中的 `"default"`
- `upsert`：worker 本地发布：调用时拥有配置，`co_await` 时在 `blocking_pool` 准备 TLS 后原子替换（TLS 默认 CA 物化同样需要池；纯明文且无其他准备工作时不需要）；取消或准备失败不改变既有 alias；已启动不可抢占准备须 join 后才返回取消；旧池取消并 join，最后一个旧句柄/冷操作释放后回收；其他 alias 不变
- `request_stop`：幂等、任意线程可调用，只请求立即停机
- `shutdown`：取消并 join 全部准备、退休任务、客户端生产者与发送操作，再在绑定循环上退役传输借用；响应正文消费者不归它管
- `use_http_client`、`use_http_client_worker`、`clear_http_clients`、`bind_http_client`：宿主安装器，经 `host.install(...)` 配置每 Worker 出站 HTTP 客户端、共享 Worker 策略或借用外部 `http_client`

#### `http_executor`

携带的 `operation_options` 默认空令牌。

- 执行器不可跨请求留存；作用域失效、跨 Worker 或未配置固定拨号主机却调用无参 DNS 操作抛 `std::logic_error`。`configure()` 拒绝非法 authority、拨号主机、SNI 或非正期限。无固定源且缺 `authority_`、明文路由设 SNI 或只开 H3，在任务启动选路时抛 `std::invalid_argument`。普通请求方法、目标或首部语法错误则返回 `invalid_request`，池关闭返回 `closing`。

- `with_options`：派生句柄：提供的令牌替换用户取消，超时只能收紧；累积用 `linked_operation_options`；请求宿主取消独立且不可替换
- `migrate`：只迁移已认证的 HTTP/3 会话，不重连、不重放；取消与操作/建连期限中更紧者覆盖握手确认、CID 可用与路径验证。若轮到某个会话时期限已过，返回超时，不关闭尚未开始迁移的会话。
- `dns_snapshot`、`update_dns`、`refresh_dns`：分别读取快照、同步校验并发布外部快照、主动解析并淘汰地址已变的连接。快照按拨号主机与端口匹配，任一由请求决定时同步抛 `std::logic_error`。
- `resolve_dns`：非破坏性解析 alias 的固定拨号主机，无需固定端口；返回排序去重的地址，不退役现有连接或 WebSocket
- `resolve_dns`：同上，解析指定主机（空/非法主机名同步抛 `std::invalid_argument`）
- `close_connection`：按物理连接 id 关闭（旧 id 不命中新连接）；共享多路复用连接上的流一并终止

<a id="api-request-headers-h"></a>

#### `request_headers.h`：请求首部集合

源码：[`request_headers.h`](../ruvia-web/include/ruvia/request_headers.h)（`http_client.h` 和 `test_app.h` 均已包含）

```cpp
ruvia::request_headers headers;
headers.set("Accept", "application/json");
headers.append("X-Tag", "a");
headers.append("X-Tag", "b");
auto result = co_await ruvia::http(c).get("/users").headers(std::move(headers)).send();
```

- `headers(std::move(fields))` 接管整个集合，**替换**构建器此前设置的所有请求首部，包括认证、Cookie 和正文类型；传集合左值则复制。空集合清空这些字段。客户端配置与协议自动生成的字段不受此操作影响。
- `.headers(source)` 也可直接传首部列表、`http_header_view` 数组、`std::vector<http_header>` 或其他 [`http_header_range_view`](ruvia-http.md#api-http-header-views-h) 支持的来源。调用时即复制，不要求借用对象存活到发送或测试派发时。
- `set(name, value)` 在首条同名行的位置写入新名称和值，并移除其余同名行（ASCII 大小写不敏感）；不存在则追加。`append(name, value)` 追加新行，不合并同名字段。构建器的 `.set_header()` 和 `.append_header()` 分别提供相同的单项操作。
- `append(field)` 和 `append(source)` 按原顺序保留重复行与每行的 `forwarded()` 标记；按名称和值写入的新行则标为生成。逐行标记不会切换出站请求的 `field_source_`，也不放宽发送校验。集合支持 `size()` 和只读遍历，修改后应重新取得迭代器。
- 迁移批量追加时，不要把多次追加改成多次 `.headers()`：先在同一个 `request_headers` 上依次 `append(source)`，最后一次性交给构建器。

#### `http_client_request`

设置方法的 `&` 版本返回 `http_client_request&`，`&&` 版本返回 `http_client_request&&`（`std::move` 自身），值类别保持。

- `headers`、`set_header`、`append_header`：整体替换或逐项编辑[请求首部](#api-request-headers-h)
- `cookie`：校验 RFC 10025 Cookie 名称/值语法后向唯一 `Cookie` 请求头追加 `"name=value"`（非法 token/cookie-octet 同步抛 `std::invalid_argument`）
- `form`：设置原始或由 `RUVIA_MODEL` 序列化的 `application/x-www-form-urlencoded` 正文（模型版需按需包含 [`"ruvia/model_form.h"`](#api-model-form-h)）并设置 `Content-Type`
- `on_redirect`：每跳（同源与跨源）跟随前回调，返回 `false` 停止并返回重定向响应
- `json`：序列化满足 `json_serializable` 的模型、数组、JSON 值或实体为 `application/json` 正文并调用 `set_header("Content-Type", "application/json")`（见 [`"ruvia/model_json.h"`](#api-model-json-h)）
- `redirects`：最大重定向次数（默认 5）
- `send`：一次交换（传输与协议错误通过 `http_client_failure` 返回）；仅右值消费，具名构建器须写 `std::move(builder).send()`
- `upload`：流式上传交换（仅右值消费）
- `proxy_to`：双向代理，遵循 `upload()` 的配置校验。上游错误及超时、取消通过 `http_client_failure` 返回；下游断连等驱动异常继续传播
- `proxy_to`：同上；隧道请求抛 `std::logic_error`
- `upgrade`：带 `Connection: Upgrade` / `Upgrade` 的 HTTP/1.1 升级为字节隧道（仅右值消费）；非 101 保留为普通响应；`config.idle_timeout_` 非正值同步抛 `std::invalid_argument`

#### `http_client_tunnel_request`

由 `connect(authority)` 或 `connect_udp(path)` 构建；设置方法同样保持值类别。

- `headers`、`set_header`、`append_header`：整体替换或逐项编辑[请求首部](#api-request-headers-h)
- `basic_auth`、`bearer_auth`、`cookie`：与 `http_client_request` 共享的认证与 Cookie 构建器方法
- `target`：覆盖请求目标
- `open`：建立隧道（仅右值消费；`config.idle_timeout_` 非正值同步抛 `std::invalid_argument`）

#### `http_client_websocket_request`

`connect()` 返回冷任务前拥有全部输入并消费构建器；应用首部始终是普通应用字段，不得覆盖 WebSocket 握手保留字段。

同一客户端拥有者在同一 Worker 上的所有 alias 共用握手限制：同一 IP 和端口一次只允许一个 WebSocket 处于建连与握手阶段（[RFC 6455 §4.1 勘误 3473](https://www.rfc-editor.org/errata/eid3473)）。新连接按实际拨号候选地址协调，复用连接按对端地址协调；IPv4 映射地址视为对应 IPv4 地址。等待计入握手期限，可被取消。握手成功或失败后释放名额，不等已建立的会话关闭；普通 HTTP 请求不受此限制。

- `headers`、`set_header`、`append_header`：整体替换或逐项编辑[应用请求首部](#api-request-headers-h)
- `basic_auth`、`bearer_auth`、`cookie`：与 `http_client_request` 共享的认证与 Cookie 构建器方法
- `deflate`：`permessage-deflate` 提议（[ruvia-http](ruvia-http.md#api-websocket-protocol-h)）
- `lifecycle`：活性策略（见 [`"ruvia/websocket.h"`](#api-websocket-h)）；Pong 过期只在接收能观察时运行，阻塞写保留独立活性界限；无 Ping 间隔则不探测
- `max_message_bytes`：接收消息与提交的应用帧上限（默认 `default_max_websocket_message_bytes`）；0 非法
- `connect`：握手并返回拥有型 `websocket`（仅右值消费；失败返回 `http_client_failure`）；建连与请求期限、`with_options()` 的超时和用户取消令牌只约束打开过程

握手成功后，HTTP 池的 `read_timeout_` 与逐请求 `timeouts_.read_` 不再限制消息读取。同一客户端可保留普通 HTTP 请求的读保护。用 `lifecycle()` 控制心跳、空闲、消息接收完成与关闭握手；需要限制等待下一条业务消息的时间时，单独给 `read()` 传 `operation_options`。单次读超时返回 `tl::unexpected(std::make_error_code(std::errc::timed_out))`，不关闭会话。

#### `http_client_response`

拥有 worker 亲和的响应存储，独立于客户端传输；元数据视图借用本响应，正文块在下一次正文操作启动前有效。**移后空态**：`http_client_response` 被移走后，在源对象（或其 `body()` 门面）上调用任何方法一律同步抛 `std::logic_error`。

- 收到 600–999 时 `status()` 按 500 处理，`received_status()` 保留[原始状态](ruvia-http.md#api-http-status-h)。
- `http_client_response`：移动构造；正文操作绑定地址稳定的状态，冷/运行中操作不失效
- `informational_responses`：按线序保留的 1xx 头（无条数上限，受字段字节与在途预算约束）
- `content_length`：已解析的长度元数据（不等于解码后字节数）
- `reprioritize`：对仍在传输的 HTTP/2 或 HTTP/3 响应排队 RFC 9218 `PRIORITY_UPDATE`；对端已完成则不变；传输已退役或协议不支持优先级更新时返回 `http_client_failure`（`closing` / `protocol_unavailable` / `protocol_error`）；移后空态或跨 Worker 调用同步抛 `std::logic_error`
- `take_headers`：移交原字段数组，不逐条复制；此后 `headers()`、`header()`、`unique_header()` 看到空字段集，既有字段视图失效；`status()`、`framing()`、`content_length()` 等已解析元数据不变；对转发的影响见[转发规则](#api-http-client-h)
- `trailers`：借用响应尾字段块；字段顺序与重复字段保留
- `take_trailers`：移出完整尾字段块，不逐条复制；移出后响应的尾字段为空
- `unique_header`：报告重复字段而不择一（[ruvia-http](ruvia-http.md#api-http-header-h)）
- `bytes`：收集并独立拥有 `body()` 的未读正文（`http_client_response_bytes`，左值通过 `.bytes()` / `.text()` 取视图，右值通过 `.take_bytes()` / `.take_text()` 提取拥有容器并释放保留预算）。确认超过 `max_bytes` 即报 `response_too_large`，不等待正文结束；消费前仍检查截止期。调用方超限或操作中断时保留未读字节，可改用流式读取或提高上限重试。客户端配置的传输及解码上限独立生效。
- `json`：调用处按需包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 `"ruvia/json_value.h"`。与 `bytes()` 共用读通道、限额及截止期，并按 `parse_options`（如 `coerce_scalars_`、`reject_unknown_fields_`；`0` 配额同步抛 `std::invalid_argument`）解析。成功返回只移动的模型拥有者，左值 `.value()` 借出只读引用，右值 `.take_value()` 移出模型并释放保留预算。传输、预算与 JSON 校验错误统一返回 `http_client_failure`（校验错误为 `invalid_json`，附 `issues()`）。
- `pipe_to`：同时绑定上游响应正文的能力作用域与下游 `output` 的 `capability_scope`（任一已关闭同步抛 `std::logic_error`），且保活底层响应状态。上游读取或 `Connection` 协议失败、本次操作取消或超时（包括等待下游写出）返回 `tl::unexpected<http_client_failure>`；若已提交下游头则中止下游流。非本次操作中断引起的下游写出失败与转发不变量违约（目标已提交、已部分消费的 `206`、对 `Cache-Control: no-transform` 转发已解码或已部分消费的正文）抛异常；其余规则见[转发规则](#api-http-client-h)

#### `http_client_response_body`

嵌入 `http_client_response` 的借用门面，不能独立销毁（析构函数私有）。受支持的 `Content-Encoding` 栈（gzip、deflate、br、zstd）随读取增量解码；交付响应头时移除 `Content-Encoding` 与编码后的 `Content-Length`（RFC 9110 §8.4）。`206`、含未知编码的栈及 `decode_content(false)` 原样交付正文并保留字段。

解码读取须等到 HTTP 正文及全部编码层结束才返回 EOF。编码栈畸形或过深、压缩流截断、编码内容带无效尾部均以 `protocol_error` 失败；HTTP/1 **正文边界之外**多收的字节则随连接退役丢弃，不使该响应失败。传输中途失败不使上一次已交付的视图提前失效。

- `read`：下一块；视图在下一次正文操作启动前有效；空 `optional` 是唯一结束信号，从不返回空块；读取线性，并发操作被拒；传输/预算/中止返回 `http_client_failure`。正文因错误终止后再次读取，仍返回原失败详情，不把失败当作 EOF。
- `read_text`：同一读通道，以字符视图返回，不解码或校验字符集
- `pipe_to`：以自然背压转发正文，同时绑定上下游 `capability_scope`（任一已关闭同步抛 `std::logic_error`）；仅接受 `commit()` 返回的有效正文写入器。上游读取/解码失败、本次操作取消或超时（包括等待下游写出）返回 `tl::unexpected<http_client_failure>`。仅上游等待被本次操作中断时保留游标，可续传；上游硬失败或中断导致下游写出失败时，下游流中止。其他下游写出失败抛异常
- `verify_complete`：尚有未读正文或接收未终止时返回 `false`；耗尽后仅正常完成返回 `true`；传输、解码或提前关闭失败返回 `unexpected(http_client_failure)`；独立上传失败不影响已完整接收的响应；移后空态或跨 Worker 调用同步抛 `std::logic_error`

#### `http_client_informational_response`

由 `http_client_response` 保留的不可变 1xx 元数据；HTTP/1、HTTP/2、HTTP/3 均转移协议解析已拥有的字段存储，不重复复制。

#### `http_client_response_bytes`

独立拥有的正文收集结果，可移交至其他线程或在客户端与 worker 退出后保留。移动不复制字节，源结果变空，原视图继续指向移交后的字节。存储与保留字节预算一同移交，销毁或替换结果时归还预算；空结果不占用预算。

`http_client_response_json<T>`：`json<T>()` 的成功结果，把已解码模型与输入正文所占的结果预算租约绑在一起；持有期间无需保留原响应或客户端，最后的拥有者析构后归还预算。

- `http_client_response_json`：移动构造（若 `T` 移动构造抛异常，源对象保留其预算预留）；拷贝构造、拷贝赋值与移动赋值均隐式删除（不可复制、不可重赋值）
- `value`：借用结果中的模型只读引用
- `take_value`：提取拥有型模型值并立即释放本对象的保留结果字节预算

#### 上传：`http_client_exchange` 与 `http_client_request_body_writer`

`http_client_exchange`：在一个 worker 上拥有流式请求及其最终响应；移动保留操作（状态地址稳定）；析构放弃未完成上传；客户端停机唤醒并 join 其生产者。

- `response`：等待最终响应头；超时/停止只结束本次等待，之后可重试，上传通道不受影响。若首跳已完成但仍需启动重定向，客户端停机后返回 `http_client_errc::closing`，不再发起下一跳。

`http_client_request_body_writer`：嵌入交换的上传通道（析构私有）。每个块/Trailer 在返回前拥有化；`write()` 完成表示本地传输已接受整块，不表示对端已经读取。HTTP/3 的上传和隧道写入均以本流对应报文完成本地 UDP 发送为准，不等待对端 ACK；QUIC 为重传保留的数据仍计入流输出预算，预算耗尽时后续写入须等待额度。相同通道同一时刻只能运行一个 `write` / `finish`，冷操作可共存；块大小受 `max_chunk_bytes_` 约束。HTTP/1 传输写失败不丢弃对端已到达的完整最终响应，`response()` 仍可消费，失败上传独立报告且连接不复用。

- `write`：写一块；超时/停止中止交换并报告 `http_client_failure`。HTTP/1 已收完最终响应时，取消仍会打断阻塞的上传写入；已确定的上传长度错误不会改报取消。上传失败导致断连时，即使提前到达的响应正文已填满队列，也无需先读完正文才能释放连接槽。
- `writable`：`write()` / `finish()` 是否仍可启动：内容已结束或 `finish()` 已开始、`abandon()` 之后、交换自行停止上传（提前收到完成交换的最终响应或失败）时为 `false`；`false` 从不让之后的响应变为失败
- HTTP/1 持久连接上，提前收到未带 `Location` 的 303 不会因重定向而停止上传。继续写完并 `finish()`，读完响应后连接才可复用。
- `abandon`：停止发送而不使交换失败：HTTP/1 响应后关闭连接，HTTP/2、HTTP/3 只结束发送方向（RFC 9113 §8.1、RFC 9114 §4.1）；运行中的 `write()` / `finish()` 以 `operation_canceled` 完成；幂等，`complete()` 后无操作

#### 隧道：`http_client_tunnel` 与 `http_client_tunnel_result`

`http_client_tunnel`：在客户端 worker 上拥有已建立的隧道——2xx 响应元数据（借用本拥有者）与连接租约；`stream()` 即与服务端相同的 [`http_tunnel`](#api-http-tunnel-h)。字节流与其 Capsule / Datagram 适配器绑定地址稳定的状态，移动拥有者保留它们，随拥有者失效（晚于拥有者的适配器视为已关闭）。析构中止双向，`shutdown` 收束传输驱动。流操作的远端失败与中断以 `tl::expected<..., std::error_code>` 返回；在已关闭隧道或已关闭发送方向上写入在调用时抛出 `std::logic_error`；成功的 `finish` 在传输退役后仍幂等。

- `stream`：隧道字节流；拥有者已被移出时抛 `std::logic_error`

`http_client_tunnel_result`：被拒绝的 CONNECT 保留普通 HTTP 状态、字段与响应正文，只有成功握手暴露隧道。

- `take_tunnel`：右值提取已建立隧道（否则 `std::nullopt`）
- `response`：拒绝响应，成功时为 `nullptr`（右值重载已删除）
- `take_response`：右值提取拒绝响应（否则 `std::nullopt`）

#### 连接通告与 Server Push

`http_client_advertisement`：worker 亲和的独立观察，其元数据在客户端停机与后续观察后仍有效，随本对象失效；须在 `worker_ref` 退役前销毁。槽位标识观察连接在池中的位置而非持久连接，回收后会被复用。通告类型见 [`"ruvia/http_connection_advertisement.h"`](ruvia-http.md#api-http-connection-advertisement-h)。

`http_client_push`：已接受的推送承诺，在客户端 worker 上拥有复制的请求与响应存储；析构取消未完成推送；可在客户端停机后存活但须先于 `worker_ref` 退役。`http2_push_request` 见 [`"ruvia/http2_push.h"`](ruvia-http.md#api-http2-push-h)。

- 固定源客户端收到异源推送：只以 `PROTOCOL_ERROR` 复位承诺流，关联请求继续；容量不足时使用 `CANCEL`
- `~http_client_push`：析构；取消未完成推送
- `response`：操作启动时一次性转移响应；承诺元数据仍可经本对象读取；超时/停止只结束本次等待，之后可重试

<a id="api-tcp-client-h"></a>

### 11.4 `tcp_client.h`：原始 TCP/TLS 出站

源码：[`tcp_client.h`](../ruvia-web/include/ruvia/tcp_client.h)

- **字节流拥有者**：地址稳定，持有一条出站字节流，不解析 HTTP、不创建线程；复用共享的 DNS、Happy Eyeballs、TCP 策略与 SAN 认证的 TLS / mTLS 传输。
- **线程**：操作在 `worker()` 上运行；构造、`request_stop()` 与析构可在其他线程执行。
- **一次连接**：只 `connect()` 一次；读与写可并发，同方向重叠抛 `std::logic_error`。
- **期限**：在等待开始时起算；每次调用的 `operation` 只能收紧配置期限。
- **统一值错误**：取消或 I/O 失败关闭双向，不复用部分发送的 TLS 记录；`connect` / `read` / `read_text` / `write` / `writev` / `finish` 统一返回 `task<tl::expected<..., std::error_code>>`（期限/取消为 `std::errc::timed_out` / `operation_canceled`）；本地前置违约同步抛异常。
- **冷任务**：保留输入与拥有者；停机与循环停止使未启动读写失效，并在退役传输前 join 运行中的操作。

```cpp
ruvia::tcp_client client(worker, {.host_ = "example.com", .port_ = ruvia::port_number(443), .alpn_ = {"http/1.1"}});
auto result = co_await client.connect();
if (result) {
    std::vector<ruvia::outbound_bytes> parts;
    parts.emplace_back("GET / HTTP/1.1\r\n");
    parts.emplace_back("Host: example.com\r\nConnection: close\r\n\r\n");
    result = co_await client.writev(std::move(parts));
}
while (result) {
    auto bytes = co_await client.read();
    if (!bytes) {
        result = tl::unexpected(bytes.error());
        break;
    }
    if (!*bytes) {
        break;
    }
    // **bytes 借用至下一次 read 启动
}
co_await client.shutdown();
if (!result) {
    throw std::system_error(result.error(), "TCP exchange");
}
```

- **明文**：TLS 默认验证身份；明文须显式设置 `tls_.mode_ = client_tls_mode::disabled`，此时 `alpn_` 必须为空。
- **DNS**：主机名解析与 TLS 准备要求绑定事件循环带有 `blocking_pool`；构造不读取凭据，准备及其取消／join 规则见 [11.1](#api-client-transport-config-h)。

#### `tcp_client_config`

配置在构造返回前被拥有化。

- `alpn_`：RFC 7301 不透明协议名，按偏好顺序；每项 1..255 字节，编码总长至多 65535；非空要求 TLS
- `connect_timeout_`：建连期限
- `read_timeout_`：读取期限
- `write_timeout_`：写入期限

#### `tcp_client`

- `connect`：异步准备凭据与默认 CA 后建立连接（含 TLS 握手）；全程共用建连预算与取消范围
- `read`：至多 4 KiB；`nullopt` 为 EOF（TCP FIN、TLS `close_notify` 或截断）；字节在下一次读取启动或 `shutdown` join 前有效；EOF 不结束写方向
- `read_text`：同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验
- `write`：返回冷任务前拥有输入（精确 `std::string` / `std::vector<std::byte>` 右值不复制），全部写完后完成；失败可能已发出前缀并总会退役流
- `write`：借用切片在返回冷任务前逐段复制，再按序写出；无需调用方维持输入寿命
- `writev`：Scatter/gather 发送：移入拥有型分段或 `shared_bytes` 切片，不将正文拼成连续缓冲。忽略空段，整批占用一次写通道、共用一个期限。明文 TCP 与 Linux kTLS 发送可分批聚集写，用户态 TLS 按记录加密；不保证单次系统调用或失败原子性
- `finish`：结束发送方向（TCP FIN 或 TLS 出站 `close_notify`），仍可 `read()` 直至对端 EOF；后续 `write()` / `writev()` 抛 `std::logic_error`。重复调用不再发送关闭信号，但仍检查本次操作的取消令牌和截止时间。
- `request_stop`：立即拆除整条连接（不是发送半关闭）；TLS 先尽力有界发送 `close_notify`
- `shutdown`：中止并等待操作与套接字退役；不是 TLS 优雅关闭或半关闭；须在 `worker()` 上运行

<a id="api-dns-h"></a>

### 11.5 `dns.h`：独立异步 DNS 解析

源码：[`dns.h`](../ruvia-web/include/ruvia/dns.h)

- `resolve_dns`：绑定 `worker` 的非破坏性异步 DNS 解析，返回排序去重的数值 [`ip_address`](ruvia-http.md#api-ip-address-h) 列表。本地 `!worker.valid()`、`host` 为空/含 `'\0'`/语法非法、非 IP 字面量主机名但 `worker` 未绑定 `blocking_pool`、或非正 `options.timeout_` 在调用点同步抛 `std::invalid_argument`；远端解析失败、阻塞池满、超时（`std::errc::timed_out`）与取消（`std::errc::operation_canceled`）通过 `tl::unexpected<std::error_code>` 返回

<a id="web-model"></a>

## 12. 声明式模型、JSON/Form 编解码、校验与请求绑定

[`RUVIA_MODEL`](#api-model-schema-h) 同时描述 HTTP 数据、[SQL 实体](#api-db-entity-h)和 [Redis 实体](#api-redis-entity-h)，字段名使用 [`fixed_string`](ruvia-http.md#api-fixed-string-h)。
可运行示例：[`models.cpp`](../examples/models.cpp)。

<a id="api-model-scalars-h"></a>

### 12.1 `model_scalars.h`

源码：[`model_scalars.h`](../ruvia-web/include/ruvia/model_scalars.h)

| 值类型 / 宏 / 概念 | JSON / Form 表示与核心契约 |
| --- | --- |
| 原生 C++ 标量：`bool`、`std::int8_t..std::int64_t`、`std::uint8_t..std::uint64_t`、`float`、`double` | JSON 布尔/数字（范围与有限值校验，NaN/±Inf 序列化为 `null`）；Form 支持 `true`/`1`/`false`/`0` 与十进制数值；`std::int64_t` / `std::uint64_t` 另可配 `RUVIA_STRINGIFY_INT64` 以十进制字符串或数字双输入序列化为字符串（防 JS `Number.MAX_SAFE_INTEGER` 精度丢失） |
| `std::string` | 拥有型 UTF-8 文本字段：直接使用标准 `std::string`，JSON/Form 解析强制合法 UTF-8 且拒绝内嵌 `'\0'`，无需自定义包装类 |
| `ruvia::model_string_view` | 仅供输出的借用文本。`set<"name">(source)` 接受字面量、`std::string` 左值和 `std::string_view`，拒绝临时拥有型字符串。复制、移动和 `.clone()` 均不延长原文寿命。调用方须保持外部存储有效且地址稳定，直到序列化结束；不要借用同一模型内可移动的字段或 `append_json` 目标缓冲。JSON 转义与 `std::string` 相同。 |
| `std::span<const T>`、`std::span<const T, N>` | 仅供输出的只读数组，可作字段、容器元素或 JSON 根值。`T` 可以是任意合法模型字段类型（含另一层只读 `span`）或 `std::string_view`。`std::string_view` 只作为视图元素使用，不是独立模型字段。固定长度类型含逗号，传给字段宏时先用 `using` 起别名。 |
| `std::vector<std::byte>` + `enum class bytes_encoding : std::uint8_t { base64, base64url, hex }` | 拥有型二进制序列：直接使用标准 `std::vector<std::byte>`，默认标准填充 Base64，字段可配 `RUVIA_BYTES_BASE64`、`RUVIA_BYTES_BASE64URL` 或 `RUVIA_BYTES_HEX` |
| `uuid` | 默认全零。接受 16 字节或 36 字符规范文本（不区分大小写），JSON/Form 统一写小写规范文本。格式或长度不符时构造抛 `std::invalid_argument`，`try_parse` / `try_from_value` 返回空。 |
| `ruvia::decimal` | 128 位定点十进制值类型（`max_digits = 28`、`max_text_size = 31`，标度 `0..28`）：`explicit decimal(std::string_view)`（语法非法或有效位数/小数位超过 28 时抛 `std::invalid_argument`）/ `decimal::try_parse(text) noexcept`、`template <standard_integer integer_type> explicit constexpr decimal(integer_type) noexcept`、`from_scaled(unscaled, scale)` / `decimal::try_from_scaled(unscaled, scale) noexcept`（`!std::in_range<std::int64_t>(unscaled)`、有符号负标度 **`scale < 0`** 或 `scale > 28` 时 `from_scaled` 抛 `std::out_of_range`、`try_from_scaled` 返回 `std::nullopt`）、`is_zero()`、`is_negative()`、`scale()`、`format_to(span<char>)`、`append_to(std::string&) const`、`to_string()`、`<=>` / `==`（比较时正规化尾随零，`-0.00 == 0`、`1.20 == 1.2`）；JSON 输出规范十进制字符串（可选 `RUVIA_DECIMAL_NUMBER` 输出数字）并同时接受 JSON 字符串或无精度损失的 JSON 数字字面量，Form 接受十进制字符串 |
| `civil_date`（`std::chrono::year_month_day`）、`utc_seconds`、`utc_milliseconds`、`utc_microseconds`（`std::chrono::sys_time<...>`） | RFC 3339 / ISO-8601 日期（`YYYY-MM-DD`）与 UTC 时间戳。Model 的日期及按偏移换算后的 UTC 年份须在 `0000..9999` 内：超界输入在 JSON/Form 解析时拒绝；**序列化（`to_json` / `append_json`）时若 `civil_date` 不满足 `ymd.ok()` 或年份不在 `0000..9999`、或 `utc_*` 时间戳 UTC 年份不在 `0000..9999`，同步抛 `std::invalid_argument`**。时间戳序列化固定以 `Z` 结尾；小数秒位数不限，解析时向下截断至目标精度。已公布的正闰秒按 [`parse_rfc3339_utc`](ruvia-http.md#api-http-date-h) 映射到次日 UTC 零点前目标精度能表示的最后一刻 |
| `template <typename E> struct enum_entry final { E value_; std::string_view name_; };`<br>`RUVIA_ENUM(enum_type, RUVIA_ENUM_VALUE(enum_type::val, "wire"), ...);` | 非侵入式 ADL 枚举字符串映射（调用点加末尾 `;`，与 `RUVIA_MODEL` 一致；编译期 `consteval` 强制**至少包含 1 个 `RUVIA_ENUM_VALUE`**、映射名非空、`is_valid_utf8(name_)` 且枚举值与映射名均互不重复）：满足公开概念 `enum_model<E>`，提供 `try_parse_enum<E>(text) noexcept`、`try_format_enum(val) noexcept`（未映射值返回 `std::nullopt`）；JSON、Form、SQL ORM 与 Redis ORM 统一按映射名读写，**序列化未在 `RUVIA_ENUM` 中映射的枚举值时同步抛 `std::invalid_argument("unmapped RUVIA_ENUM value")`** |
| `concept ruvia_model`、`concept model_field_type`、`concept model_input_field` | 声明式模型与合法模型字段值类型的开放概念（容器与动态 JSON 类型分别在 `model_containers.h` 与 `json_value.h` 中扩展对应 trait）；`model_input_field` 递归排除仅供输出的类型。只供输出不等于借用：`model_string_view`、只读 `span`、`json_value_view` 和 `json_object_view` 借用外部数据；实体、行集及 `project_as` 的结果持有数据 |
| `static uuid uuid::generate_v7()` | 生成 UUIDv7：前 48 位为 Unix 毫秒时间戳，另有 74 个随机位；同一毫秒内不保证生成顺序。随机源失败抛 `std::runtime_error`（[RFC 9562 §5.7](https://www.rfc-editor.org/rfc/rfc9562.html#section-5.7)） |

```cpp
RUVIA_MODEL(list_response, RUVIA_REQUIRED_FIELD(data, std::span<const std::string>));

const std::vector<std::string> names{"Ada", "Lin"};
list_response response;
response.set<"data">(names);
const auto body = ruvia::to_json(response);  // {"data":["Ada","Lin"]}
```

`set`、`get_or` 的回退值、初值与默认值函数的返回值以及模型容器的插入接口只接受可隐式转换为目标 `span` 的连续存储左值或借用范围（如已构造的 `span`），拒绝临时 `vector` / `array`。原先传入临时容器的调用须改为传入寿命足够长的左值；固定长度字段可直接传入长度匹配的 `std::array` 左值。`.clone()`、移动和 `take` 只复制视图，不复制元素，也不会把其中的动态 JSON 转为拥有型。调用方必须保证数组、元素及其借用的数据在所有视图使用完之前有效，不能在此期间使存储重新分配。不要从临时容器自行构造 `span`，也不要借用同一模型内可能搬移的字段。若需要在源销毁后使用结果，先调用 `to_json` 或 `json_value::from` 保存序列化结果。

<a id="api-model-containers-h"></a>

### 12.2 `model_containers.h`

源码：[`model_containers.h`](../ruvia-web/include/ruvia/model_containers.h)

| 容器类型 | 契约说明 |
| --- | --- |
| `ruvia::model_array<T>`、`ruvia::model_boxed_array<T>` | 仅移动（提供 `.clone()` 与事务性移动赋值，检测到源树拥有目标节点自包含移动时**同步抛 `std::invalid_argument("model move source owns its destination")`** 防 UB）：非 `bool` `model_array<T>` 支持 `std::vector<T>&&` O(1) 零拷贝接管、`data()` 与 `take_items() &&`；`model_array<bool>` 显式全特化为 `std::unique_ptr<bool[]>` 真实连续存储（提供 `data()`、真实 `bool&` / `const bool&` 与 `std::span<const bool>`，无位代理引用泄露；从 `std::vector<bool>&&` 构造/`assign` 逐元素复制并清空源向量，`take_items() &&` 重新打包返回 `std::vector<bool>`）；`model_array<std::optional<T>>` 支持含空元素的数组字段（如 PostgreSQL 可空元素数组列与含 `null` 元素的 JSON 数组）；SQL 与 Redis ORM 的多行实体查询直接返回 `model_array<T>`。`model_boxed_array<T>` 支持未完成类型的自引用递归模型并提供随机访问 `iterator` / `const_iterator`；Form / Query / Header / Cookie 中标量 `model_array<T>` 自动按出现顺序聚合同名重复键 |
| `ruvia::model_map<V>` | 保留插入顺序的唯一键映射，仅移动，提供 `.clone()`（自包含移动同样抛 `std::invalid_argument`）。公开嵌套只读键包装 `entry_key`（`model_map_key`，由 `std::string` 承载）与元素 `entry_type`（`entry_key key_`、`V value_`）及按插入顺序遍历的随机访问 `iterator` / `const_iterator`；增删键用 `insert_or_assign(key, args...) &`、`erase(key) &`，查找用 `find(key)`、`at(key)`（未命中抛 `std::out_of_range`）、`contains(key)`，支持 `reserve()`、`clear()`（借用访问器删除 `const&&` 重载，修改器为 `&` 限定）；**`operator==` 按键值集合相等比较（与插入顺序无关）** |

`json_value` 和 `json_object` 在解析时就持有原文。容器移动、扩容、缩短或删除元素不会把显式视图转为拥有型值；不要让视图借用同一容器或模型里可能搬移、修改或销毁的字段。连续存储扩容后须重新获取迭代器、引用和视图；`model_map` 删除后须重新获取删除位置及其后的借用。

把已有元素移到数组末尾或 `model_map` 的新键时，容器先为新元素和索引分配空间，再移走源值。分配失败时不追加元素，原值仍可用于重试。

模型容器写入数值时按目标元素类型检查范围，不先窄化再检查。浮点数写入整数元素时必须有限、无小数部分且在目标范围内，否则抛 `std::out_of_range`，不会截断写入。`utc_seconds`、`utc_milliseconds` 提升到更高精度时也先检查目标计数范围，越界时抛 `std::out_of_range`。

<a id="api-json-codec-h"></a>

### 12.3 `json_codec.h`

源码：[`json_codec.h`](../ruvia-web/include/ruvia/json_codec.h)

- `consume_json_char` / `consume_json_literal` 匹配成功才消费前导空白。`parse_json_number_value` 成功保留后续分隔符，失败不改输入或目标；整数不接受小数或指数。跳过值、数组或对象失败时输入不动，已扣预算不退，键预算回调异常原样传播。
- 字符串未转义时借用原文。需解码到 `decoded` 而它与输入重叠时，写入前抛 `std::invalid_argument`。`json_string_text` 返回的视图借用输入或解码缓冲。
- 追加字符串时非法 UTF-8 替换为 `U+FFFD`，键名非法则返回 `false` 并保留输出。字符串或键可借用目标字符串，分配失败不改变它。自定义输出只在完整编码键后收到一次 `append`，须同步消费。

<a id="api-json-value-h"></a>

### 12.4 `json_value.h`

接收 JSON 文档时允许开头有一个 UTF-8 BOM，返回的 JSON 视图与重新生成的内容不含 BOM；原始 JSON 发送校验不接受 BOM。

源码：[`json_value.h`](../ruvia-web/include/ruvia/json_value.h)

- `json_node_kind`：动态 JSON 节点类别枚举（注意空值枚举名为 `null`）
- `tagged_case`：`tagged_variant` 的编译期分支描述符（`tag`、`type`；定义于本头，配合 `model_json.h` 中的 `tagged_variant` 使用）
- `concept ruvia_tagged_variant`、`concept json_object_model`：可辨识联合体与 JSON 对象模型概念（`ruvia_model` 与 `model_field_type` 定义于 [`"ruvia/model_scalars.h"`](#api-model-scalars-h)）
- `json_field_lookup`：三态字段查找结果（`status()` 返回 `unique_lookup_status`，`value() const&` / `take_value() &&` 返回 `std::optional<T>`）
- `json_value`、`json_object`：仅移动。`parse(std::string_view | std::string&&, json_parse_options = {})` 复制或接管根令牌，不含首尾空白。可从 `json_object_model` 构造。`clone() const` 深复制；`take_string() &&` 取出原文，独占完整根时可接管缓冲，否则复制当前切片
- `json_value_view`、`json_object_view`：`parse(borrowed_text, json_parse_options = {})` 保留输入的首尾空白，拒绝临时拥有型字符串。视图可复制，副本共享索引，不延长输入寿命。原文须保持有效、地址稳定且内容不变，直到最后一次使用
- `for_each_field`、`for_each_element`、`visit_pointer`：四类令牌均可遍历对象字段；仅 `json_value` 和 `json_value_view` 支持数组遍历与 RFC 6901 指针访问。访问者接收 `const json_value&` 或 `const json_value_view&`，与来源的所有权一致。回调参数引用只在调用期间有效
- `from`：直接构造拥有数据的动态 JSON。接受 `model_field_type`、文本（含字符串字面量、`std::string` 和 `std::string_view`）、`nullptr` 及上述值的 `std::optional<T>`。空可选值和 `nullptr` 生成 `null`；文本始终生成字符串，不把内容当作 JSON 解析
- `get`：严格读取根或字段。`T` 须满足 `model_input_field`（`std::string` 直接作为合法模型字段类型）
- `get_coerced`：读取目标与 `get` 相同，仅本次读取开启标量转换，也适用于模型和容器中的标量。两种读取都只接受左值，沿用来源预算和模型校验
- `append_json`、`to_json`：四类令牌均满足 `json_serializable`；只有拥有型满足 `json_parsable`，可用 `parse_json<json_value>` / `parse_json<json_object>`

拥有型 `parse` 与 `parse_json` 对文本视图和右值字符串采用相同的 `limits_.max_representation_bytes_` 预算。若接管缓冲会因多余容量超出预算，则只复制令牌。视图不复制原文，但索引与读取仍受预算约束。`get<json_value>()` / `get<json_object>()` 和对应的字段读取总是返回拥有型结果：拥有型来源可共享不可变文档，视图来源复制所选子树；类型不符或预算不足时值为空。

仅包含本头即可读取标量、`std::string`、`std::vector<std::byte>`、`uuid`、`decimal`、时间和动态令牌。使用模型容器时包含 [`"ruvia/model_containers.h"`](#api-model-containers-h)；使用 `RUVIA_MODEL`、`RUVIA_ENUM` 或 `tagged_variant` 时包含 [`"ruvia/model_json.h"`](#api-model-json-h)。`json_value::from` 同理。

`json_value::from` 与模型构造函数都在序列化时建立索引，无需先 `to_json` 再 `parse`。序列化使用正式字段名而非输入别名，遵循 `RUVIA_STRINGIFY_INT64`、`RUVIA_OMIT_EMPTY`、`RUVIA_EMIT_NULL` 等字段策略；非有限浮点数写为 `null`。必填字段未赋值抛 `std::logic_error`，枚举值未映射或日期年份越界抛 `std::invalid_argument`，超过索引深度或偏移范围抛 `std::length_error`。

**`get_coerced<T>` 转换表**（列为输入 JSON 类型）：

| 目标 `T` | 字符串 | 数字 | 布尔值 |
| --- | --- | --- | --- |
| `std::string` | 解码后的原文 | 保留数字原文，包括指数、尾零和负号 | `"true"` / `"false"` |
| 有符号或无符号整数 | 完整十进制整数 | 仅整数写法，不截断小数、不展开指数 | `1` / `0` |
| `float` / `double` | 完整十进制数，可含小数和指数 | 按目标精度解析 | 不转换 |
| `bool` | 仅 `"true"`、`"false"`、`"1"`、`"0"` | 仅原文 `1` 或 `0` | 原值 |

数值文本不裁剪空白，不接受前导 `+`、残缺或多余字符；无符号整数不接受负号。越界、非有限数以及将 `null`、对象或数组读成表中标量均返回 `std::nullopt`。其他目标类型仍按各自的 JSON 规则读取。字段读取用 `status()` 区分 `absent`、`repeated` 和 `found`，找到但转换失败时为 `found` 且值为空。

```cpp
#include "ruvia/model_json.h"

RUVIA_MODEL(order_summary,
    RUVIA_REQUIRED_FIELD(id, std::uint64_t, RUVIA_STRINGIFY_INT64));

int main() {
    order_summary order;
    order.set<"id">(9007199254740993ULL);
    const auto token = ruvia::json_value::from(order);
    const auto id = token.get_coerced<std::uint64_t>("id").take_value();  // 9007199254740993
    const auto strict_id = token.get<std::uint64_t>("id").take_value();   // std::nullopt

    const auto flag = ruvia::json_value::from("0");  // JSON 字符串
    const auto enabled = flag.get_coerced<bool>();   // 含 false 的 std::optional<bool>
    return id == 9007199254740993ULL && !strict_id && enabled == false ? 0 : 1;
}
```

<a id="api-model-rules-h"></a>

### 12.5 `model_rules.h`

源码：[`model_rules.h`](../ruvia-web/include/ruvia/model_rules.h)

**Model 声明数据，`validate` 声明规则，路由声明来源，控制器处理业务。** 以下以 [`POST /websites`](../examples/website) 为例。

```cpp
// model.h
#include "ruvia/model_schema.h"

namespace website {
RUVIA_MODEL(create_input, ruvia::validated,
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(port, int),
    RUVIA_OPTIONAL_FIELD(description, std::string));

void validate(const create_input&, ruvia::validator&);
}

// validation.cpp 包含 model.h
namespace website {
void validate(const create_input& m, ruvia::validator& v) {
    v.field<"name">(m).not_empty("网站名称不能为空").max_chars(128, "网站名称不能超过128个字符");
    v.field<"port">(m).between(1, 65535, "端口必须在1至65535之间");
    v.field<"description">(m).max_chars(1024, "描述不能超过1024个字符");
}
}
```

- `ruvia::validated` 只声明必须校验；没有业务规则时省略，不写空函数。未标记的父模型也会递归校验子模型。不要在字段中声明业务规则。
- **语言约束**：实例化校验路径时，ADL 必须能用 `const M&`、`ruvia::validator&` 调用返回 `void` 的 `validate`。缺声明、歧义、错误返回、按值复制校验器等编译失败；缺定义通常在链接时报错。字段用源名，拼错或规则与字段类型不符时编译失败。
- **静态检查约定**：只在模型所在命名空间声明一个精确的非模板重载，禁止附加默认参数、可变参数或宽泛模板。跨翻译单元使用的模型和函数声明放在同一头文件、首次实例化前，所有使用者和实现文件都包含该头；定义只放一个 `.cpp`，或在头文件中 `inline` 定义。ADL 也搜索参数关联的其他命名空间，调用表达式不能证明声明的文件、命名空间或完整函数类型。不要在不同翻译单元通过条件编译改变重载集。
- `json_body<create_input>` 等绑定自动执行校验。失败按路由设置返回错误，不调用控制器。数据库查询、权限和异步检查放在业务层。
- 非路由对象用 `auto result = ruvia::validate_model(m);`。`result.ok()` 表示无错误；`result.issues()` 按子模型在前、同层规则调用顺序返回 `field()`、`code()`、`message()`。字段路径使用规范线面名、数组下标与映射键，不使用输入别名。不要直接调用 `validate` 代替递归校验。

`v.field<"字段源名">(m)` 借用字段，`v.value(value, "path")` 可对独立值应用同样的规则。链式对象只在输入和校验器存活期间使用。缺值和 `null` 跳过值规则；`required()` 要求有非空指针指向的值，`not_empty()` 则检查已有值的长度。用 `is_present`、`is_null` 和 `has_value` 区分来源与状态。规则最后一个参数可自定义错误消息。

| 对象 | 规则 |
|---|---|
| 数值、`decimal` | `min`、`max`、`between`（含边界）、`gt`、`lt` |
| 文本 | `not_empty`、`min_chars` / `max_chars`（UTF-8 码点）、`min_bytes` / `max_bytes`、`email()`、`uuid()`、`one_of({"a", "b"})`、`pattern<"^[a-z]+$">()` |
| 字节向量、数组、只读 span、映射 | `not_empty`、`min` / `max` / `between`（元素数）；字节向量也可用 `min_bytes` / `max_bytes` |
| 数组、只读 span、映射 | `each([](auto& item) { item.min(1); })`，按原下标或键定位；模型元素自身的校验不需 `each` |
| 同步业务条件 | `custom(predicate, "消息")`；跨字段用普通 `if`，再用 `.error("code", "消息")` 无条件报告到该字段，或 `v.add("", "code", "消息")` 报告到当前模型 |

#### 业务模块：创建网站

按业务归档七个文件。调用方只引入 `website/controller.h`，在已安装默认数据库的宿主上调用 `host.controller<website::controller>()`。将三个 `.cpp` 一起编译链接；不需要服务基类、注册表、仓储包装或独立的路由文件。

| 文件 | 职责 |
|---|---|
| [entity.h](../examples/website/entity.h) | 用 `site` 映射 `websites` 表；`name` 为主键，`description` 可为 SQL NULL |
| [model.h](../examples/website/model.h) | `request_headers`、`create_input`、`create_output` 及输入校验声明 |
| [validation.cpp](../examples/website/validation.cpp) | 只做同步输入校验；不查库、不做权限判断 |
| [service.h](../examples/website/service.h) | 声明 `service::create(db_executor, const create_input&)` |
| [service.cpp](../examples/website/service.cpp) | 构造实体，缺少描述时写 SQL NULL，用 `db.repository<site>().insert` 写入，投影为响应 |
| [controller.h](../examples/website/controller.h) | `controller` 只公开静态装配函数 `routes`，处理函数 `create` 为私有成员 |
| [controller.cpp](../examples/website/controller.cpp) | 路由装配、请求参数接收、调用服务、映射 HTTP 状态 |

```cpp
void website::controller::routes(ruvia::routes& r) {
    r.post("/websites", &controller::create,
        ruvia::header_model<request_headers>{},
        ruvia::json_body<create_input>{});
}
```

先绑定必填请求头 `X-Request-ID`，再解析 JSON、检查结构、填默认值并执行 `validate`。失败时框架直接返回校验错误（默认 400），控制器不运行。成功时控制器借用两个强类型参数，直接 `co_await service::create(ruvia::db(c), body)`，返回 201 和仅含 `name`、`port` 的 JSON。服务借用请求模型，不可把冷任务留到请求结束后执行。

唯一性由数据库主键保证，不先查询再插入。此表只有一个唯一约束，因此控制器将 `db_error_kind::unique_violation` 映射到 409，其他数据库错误继续抛出。若表有多个唯一约束，需区分冲突来源。见 [MariaDB / PostgreSQL 运行用例](../tests/db/website.cpp)。

应用显式组合模块，无需创建控制器或注册服务、校验器：

```cpp
ruvia::app()
    .controller<website::controller>()
    .controller<user::controller>()
    .controller<account::controller>();
```

```http
POST /websites HTTP/1.1
Host: example.com
Content-Type: application/json
Content-Length: 57
X-Request-ID: req-001

{"name":"Ruvia","port":8080,"description":"官方网站"}
```

成功返回 `201 Created` 和 `{"name":"Ruvia","port":8080}`。`description` 缺省时跳过长度检查，入库为 SQL NULL。缺少请求头、缺少必填字段或违反同步规则均返回 400；名称重复返回 409 和“网站名称已存在”。

非路由场景，例如从本地配置构造输入：

```cpp
website::create_input m;
m.set<"name">("Ruvia").set<"port">(8080);
auto result = ruvia::validate_model(m);
if (!result.ok()) {
    for (const auto& issue : result.issues()) {
        // 使用 issue.field()、issue.code()、issue.message()。
    }
}
```

<a id="api-model-schema-h"></a>

### 12.6 `model_schema.h`

源码：[`model_schema.h`](../ruvia-web/include/ruvia/model_schema.h)

```cpp
struct signup final : ruvia::model_base<signup, ruvia::validated,
    ruvia::required_field<"email", std::string, ruvia::field_wire_name<"emailAddress">>,
    ruvia::optional_field<"tags", ruvia::model_array<std::string>>> {};

void validate(const signup& m, ruvia::validator& v) {
    v.field<"email">(m).email("bad email");
    v.field<"tags">(m).each([](auto& tag) { tag.min_bytes(2, "too short"); });
}
```

- **模板模型**：在 `template <typename T>` 后用 `RUVIA_TEMPLATE_MODEL(name, name<T>, ...)` 声明模型模板；第二个实参是完整的派生类型，后续字段声明与 `RUVIA_MODEL` 相同。
- **常量与函数默认值/初值**：`RUVIA_DEFAULT_VALUE("ok")` / `RUVIA_DEFAULT_FN(fn)`（以及 `RUVIA_DEFAULT(expr)`）在解析时补齐缺失字段；`RUVIA_INITIAL_VALUE(3U)` / `RUVIA_INITIAL_FN(fn)`（以及 `RUVIA_INITIAL(expr)`）在默认构造时提供初值。`*_VALUE` 支持标量、枚举、`nullptr` 和字符串字面量，无 lambda 唯一类型问题，适用于多个翻译单元共用的模型头。
- **解析顺序**：JSON 文本、动态 JSON 提取、表单与请求字段都先检查完整输入的语法、配额、字段类型、重复、未知字段策略和必填结构。任一处失败，连已经读完的子模型也不会调用默认值函数或业务校验器。通过后，先对缺席字段各补一次默认值，再执行字段和模型级规则；显式 `null` 不回填，默认值不标脏。默认值函数返回的模型按现有对象校验，不递归生成更多默认值。`validate_model` 只检查现有对象，不补默认值；若子树缺少保证可读的字段，跳过依赖该子树的模型级校验器。
- **线面字段名**：`RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...)` 与 `RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...)` 分别声明必填、可选字段，并显式指定线面名（`field_wire_name`）。
- **取值**：必填、可选和可空字段的读取规则相同。缺失或为 null 时 `get<"f">()`、`take<"f">()` 抛 `std::logic_error`，`try_get` 返回空指针，`try_take` 返回 `std::nullopt`，`get_or` 用回退值。`get_or` 仅在需要回退时转换参数；数值转换遵循 `set` 的范围检查，越界抛 `std::out_of_range`。请传入类型匹配且可表示的回退值，不要依赖隐式截断。
- **浮点窄化**：模型数值转换拒绝将非零浮点数舍入为零。可表示的非零次正规数不因数值小而被拒绝。

  - 其余成员：`.clone()`、事务性移动（自包含移动抛 `std::invalid_argument`）、`operator==`（只读 `span` 按元素比较）、`is_present<"f">()`、`is_null<"f">()`、`has_value<"f">()`、`set<"f">(v)`、`set_null<"f">()` / `set<"f">(nullptr)`（编译期要求 `RUVIA_NULLABLE`；`json_object` 非可空字段设置 JSON `null` 同步抛 `std::invalid_argument`，而通用 `json_value` 字段本身可承载任意 JSON 节点故允许持有 JSON `null` 令牌）、`ensure<"f">()`（编译期禁止用于 `json_value`、动态 JSON 视图、只读 `span` 和投影视图字段）、`reset<"f">()`（编译期仅限 `!required` 可选字段）。
  - **脏追踪（Dirty Tracking）**：`model_base` 内建按字段位图脏追踪，供 ORM 增量 `UPDATE` 与业务侧变更检测共用：`is_dirty() const noexcept`、`is_dirty<"f">() const noexcept`、`mark_dirty<"f">() & noexcept`、`clear_dirty() & noexcept`、`clear_dirty<"f">() & noexcept`。`set<"f">`、`set_null<"f">`、`ensure<"f">` 与 `reset<"f">` 会将对应字段标脏；数据库水合完成后清除脏位。
  - **`RUVIA_DEFAULT` vs `RUVIA_INITIAL` 与取值契约**：`RUVIA_DEFAULT` 仅在解析缺失线面字段时回填，默认构造时不填充；`RUVIA_INITIAL` 在默认构造时填入初值（`has_value() == true`），但解析缺失线面字段时不触发 `RUVIA_INITIAL`。所有字段的 `get<"f">()` / `take<"f">()` 均按统一契约在有值时返回 `const T&` / `T`、无值或 `null` 时抛 `std::logic_error`（需要非抛探测时一律使用 `try_get<"f">()` / `get_or<"f">(fb)` / `try_take<"f">()`）。序列化未赋值的必填非空字段同样抛 `std::logic_error`。
  - **显式出现性（`is_present`）**：`is_present<"f">()` 是全库统一的字段出现性谓词（HTTP 模型、SQL 实体/投影与 Redis 实体共用），表示该字段是否被输入解析、数据库水合或业务代码显式赋值（含显式 `null`）：线面解析命中、`set<"f">(...)`、`set_null<"f">()` 与 `ensure<"f">()` 在成功后将 `is_present<"f">()` 置为 `true`；`reset<"f">()` 将值与 `is_present<"f">()` 一并清除；`RUVIA_DEFAULT` 与 `RUVIA_INITIAL` 仅填充默认值而不置位 `is_present<"f">()`（使 [`apply_patch`](#api-model-json-h) 能精确应用线面输入与业务侧 `.set` 补充字段，同时绝不把缺席字段的 schema 默认值回填覆盖到目标模型或数据库实体）。`has_value<"f">()` 表示当前有非 `null` 值。
  - **取出字段的所有权**：`std::move(m).take<"f">()` / `try_take<"f">()` 移出拥有型值；对视图只移出视图，不复制外部数据或延长其寿命。
- **字段选项**：同一字段每种选项仅一次。`RUVIA_DEFAULT` 不能配必填或 `RUVIA_INITIAL`，`RUVIA_EMIT_NULL` 与 `RUVIA_OMIT_EMPTY` 互斥。只读字段不参与补丁，`RUVIA_RAW_JSON` 按原始片段处理字符串。
- **类型限制**：`RUVIA_STRINGIFY_INT64` 仅限有符号或无符号 64 位整数，`RUVIA_DECIMAL_NUMBER` 仅限 `decimal`。`RUVIA_BYTES_*` 支持字节向量、以它为元素的模型数组（元素可空）或只读 span。动态 JSON 字段不接受字段级校验。
- **命名与模型校验**：有效字段名和 `RUVIA_ALIAS` 必须是非空 UTF-8，模型内唯一。`RUVIA_MODEL_NAMING` 和 `ruvia::validated` 各最多一个。

<a id="api-model-json-h"></a>

### 12.7 `model_json.h`

模型解析与动态 JSON 一样，仅在文档起始处兼容一个 UTF-8 BOM（RFC 8259 §8.1）。

源码：[`model_json.h`](../ruvia-web/include/ruvia/model_json.h)

- `tagged_variant` 默认构造首分支，按内嵌鉴别器选择模型，编码时自动注入鉴别器。鉴别器之前的数组元素也计入解析配额；匹配分支后重新解析这些字段不会重复计费，未知标签也不会退还已用配额。自包含移动或模型同名字段与当前分支标记不符抛 `std::invalid_argument`。
- `to_json`、`append_json`：序列化任意 `model_field_type`（模型、`tagged_variant`、标量、富值类型、`model_array`、`model_boxed_array`、只读 `span`、`model_map`、动态 JSON 令牌及视图）以及下文 `project_as` 返回的投影包装；未赋值必填字段抛 `std::logic_error`，未映射 `RUVIA_ENUM`、越界年份 `civil_date` / `utc_*` 或 `model_map` 键含非法 UTF-8 时抛 `std::invalid_argument`。构造动态 JSON 令牌同样拒绝非法键，避免替换字符使不同键变成同名。
- `parse_json`：拥有型解析：本地 `options.limits_` 含 `0` 配额同步抛 `std::invalid_argument`；否则返回 `tl::expected<T, model_parse_error>`（未知字段拒绝模式收集对象内**全部**未知字段路径；遇到 JSON 语法错误或耗尽解析预算时返回 `invalid_format` 且不返回中途结构诊断）
- `from_json`：从 `json_value`、`json_object` 或其视图解析任意满足 `model_input_field<T>` 的拥有型值（标量、容器、`RUVIA_MODEL`、`tagged_variant` 等）。单参重载完整继承令牌的剩余解析预算与 `coerce_scalars_` 等解析选项；双参重载同步校验 `options.limits_`（`0` 配额抛 `std::invalid_argument`）并与剩余预算按**只紧不松（`min` / `||`）**合并
- `project_fields`：按同名字段将源 `RUVIA_MODEL`（含 SQL/Redis 实体）拷贝或移动投影为目标 `RUVIA_MODEL`。从只读 `span` 投影到拥有型数组时复制元素，即使源模型为右值也不移走借用的元素。源模型未声明的字段保留目标初始值；未初始化的必填可空字段补为 `null`。目标非可空必填字段在源端未声明、未赋值或为 `null` 时，按编译期或运行期契约拒绝。
- `project_fields_view`：从左值模型投影。只读 `span` 字段可借用源数组或源 `span` 的元素，底层存储须在使用期间保持有效。目标为固定长度且元素数不符时抛 `std::out_of_range`。
- `apply_patch`：只应用 `patch` 中 `is_present<"f">() == true` 的同名字段，跳过 `RUVIA_READ_ONLY` 和生成列，不用缺席字段的默认值覆盖 `target`。更新的字段标脏，可用于 ORM 局部 `UPDATE`。即使传入右值，若补丁是目标自身或其子对象，也先按只读方式暂存，转换失败不改变目标。反过来，若移动的补丁拥有目标，则抛 `std::invalid_argument`。
- `project_as`：左值或 `span` 返回借用的 `model_projection_view<Target, Source>`，非 `const` 右值模型或 `model_array<M>` 返回持有源对象的 `model_projection<Target, Source>`。移动源对象不会延长其内部视图所借数据的寿命。源类型含借用字段时，不能直接把投影作为路由返回值交给框架延迟编码；请用 `project_fields<Out>` 转成拥有型模型，或在数据仍有效时同步调用 `ruvia::response::json(ruvia::project_as<Out>(rows))`。
- `json_model_codec<T>`（`model_field_type<T>`）：支持序列化；仅 `model_input_field<T>` 支持解析。仅供输出的视图（如 `model_string_view`、只读 `span`、动态 JSON 视图与 `model_projection_view`）以及递归含有它们的模型、容器或 `tagged_variant` 不能作为 `parse_json`、`from_json`、`get<T>` / `get_coerced<T>`、表单解析或请求绑定的目标。

`RUVIA_RAW_JSON` 的 `std::string` 保存一个完整 JSON 值的原文，不含外围空白。字符串值保留引号和转义；非可空字段把 JSON `null` 保存为四个字符，可空字段则进入显式空状态。片段受输入配额和 `reject_duplicate_keys_` 约束。文本、动态 JSON、`mutable_json` 和类型化 JWT 声明按 JSON 值嵌入片段，非法片段抛 `std::invalid_argument`。

`model_array<std::optional<T>>` 中的 `null` 保留原下标。`each` 跳过空元素，对其余元素按 `T` 校验；例如 `[null,0]` 的第二项不满足 `min(1)` 时，路径以 `[1]` 结尾。

<a id="api-model-form-h"></a>

### 12.8 `model_form.h`

发送表单时，文本必须是合法 UTF-8 且不含 NUL；二进制字段可包含零字节。空格编码为 `+`，`*` 保留，`~` 编为 `%7E`。这与通用 URI 组件编码的保留字符集合不同。

声明式模型 `RUVIA_MODEL` 的 `application/x-www-form-urlencoded` 表单编解码与校验入口。源码：[`model_form.h`](../ruvia-web/include/ruvia/model_form.h)

- `parse_form`：拥有型 URL 表单解析：按 `url_decode_mode::form` 解码键值，施加 `options.limits_` 的元素总数、扫描键值对与表示字节配额（`0` 配额抛 `std::invalid_argument`），强制 `std::string` 为合法 UTF-8 且不含内嵌 `'\0'`，支持标量、`std::vector<std::byte>`（按字段 `RUVIA_BYTES_*` 编码，默认 Base64）、`model_array<T>` 和 `model_boxed_array<T>` 按重复键收集扁平元素、`options.limits_.reject_unknown_fields_` 未知字段拒绝、可选 `options.bracket_notation_`（`qs`/PHP/Express 风格嵌套方括号，如 `filter[0][key]=email`、`group_id[]=1`、`tls[sni]=a.com`，受深度/元素/字节配额与路径冲突保护）、默认值回填与全部声明式校验规则
- `append_form`、`to_form`、`form_serializable`：将扁平 `RUVIA_MODEL`（标量、`std::vector<std::byte>`、标量数组/只读 `span`）编码为 `application/x-www-form-urlencoded` 文本。`std::span<const std::string_view>` 按元素顺序输出同名键，空字符串保留为 `key=`。跳过未设置与 `null` 字段；未赋值必填字段抛 `std::logic_error`，含嵌套对象/动态 JSON 等非扁平字段的模型不满足 `form_serializable`。

开启 `bracket_notation_` 时按字段类型解释路径：数组接受 `[]` 追加或无前导零的非负十进制下标，稀疏下标的空洞也计入元素配额。重复键收集为数组时，先检查元素总数，再转换各项；首项格式错误不会掩盖超限。`model_map` 的非空键一律按字符串处理，`meta[0]`、`meta[01]` 和 `meta[name]` 可按任意顺序混用。别名和正式字段名指向同一字段。表单里的二进制值只做指定的 Base64、Base64URL 或十六进制编码和 URL 转义，不含 JSON 双引号。

<a id="api-validation-issue-h"></a>

### 12.9 `validation_issue.h`

源码：[`validation_issue.h`](../ruvia-web/include/ruvia/validation_issue.h)

`validation_issue` 构造时复制并截断借用文本。解析预算限制数组元素、表示字节数和扫描 token；任一数值为零抛 `std::invalid_argument`。JSON 可按解码后的成员名逐层拒绝重复键，标量转换失败仍为 `invalid_type`。Form 和查询的 `bracket_notation_` 开启嵌套键；`body_parse_options` 可分别取 JSON 与 Form 选项。

<a id="api-model-binding-h"></a>

### 12.10 `model_binding.h`：请求媒体类型判定与模型绑定中间件

源码：[`model_binding.h`](../ruvia-web/include/ruvia/model_binding.h)

- **绑定来源**：在控制器的 `routes` 内，通过 `ruvia::routes` 或路由组声明模型校验器，独立 `router` 也一样。`post` / `put` / `patch` 对 `(buffered_context&, const T&)` 等签名还支持[自动 JSON Body 绑定](#api-routes-h)。校验成功后，私有成员处理器在 `buffered_context&`、`stream_context&` 或升级路由的上下文和会话参数后，以 `const T&` 借用模型，引用在本次处理器调用期间有效。
- **编译期匹配**：有多个模型时，参数顺序按外层组、内层组、路由排列，同层按中间件书写顺序排列。每个模型类型在这条链上只能绑定一次；即使来源、选项不同，或处理器省略全部模型参数，重复绑定也会编译失败。例如组上已有 `query_model<T>`，路由就不能再加 `json_body<T>`，需要分别声明两种输入类型。
- **输入类型**：声明式绑定器与手动自由函数读取器均要求 `T` 为无 cv 限定、非引用的 `model_input_field`，不允许含 `model_string_view` 或只读 `span` 等仅输出字段。`json_body<T>` 和 `read_json<T>(c)` 可解析标量、数组等 JSON 根值；其他来源均要求 `RUVIA_MODEL`。条件读取函数（`*_if`）沿用对应来源的类型约束。
- **正文优先，空正文才取查询**：`request_input<T, options, status>` 与 `ruvia::read_input<T>(c, operation, parse_options)` 先沿用 `c.body().read_text_view()` 的正文读取、解码、缓存和大小限制。成功读到的解码后正文为零字节时，不论 `Content-Type` 是否匹配，都只绑定查询；没有查询时按空字段集应用默认值和必填校验。非空正文（包括空白、`{}`）只按 `Content-Type` 解析 JSON 或表单，不用查询补字段；读取、解码、超限、媒体类型、语法或校验错误均不改用查询。不要在它之前流式消费正文，已消费的字节不会重放。只需查询时用 `query_model<T, options, status>` 或 `ruvia::read_query<T>(c)`，它不读正文；只接受正文时用 `body_model<T, options, status>` 或 `ruvia::read_body_model<T>(c)`。
- 默认忽略未知字段，`limits_.reject_unknown_fields_ = true` 时收集并拒绝它们。严格请求目标下嵌套查询的方括号须写 `%5B` 和 `%5D`；读取原文用 `c.request().raw_query()`。
- **传输失败不是绑定错误**：请求断连、流重置和读取取消继续抛异常，不作为 `request_bind_error` 或 400 交给错误处理器。
- **媒体类型与字符集**：`is_json_media_type` 接受 `application/json` 与 `application/*+json`（如 `application/problem+json`）；`is_form_urlencoded_media_type` 接受 `application/x-www-form-urlencoded`。两者均要求合法 `Content-Type` 语法。显式 `charset` 接受 `csUTF8` 和 [WHATWG UTF-8 标签](https://encoding.spec.whatwg.org/#names-and-labels)（包括 `utf-8`、`utf8`、`unicode-1-1-utf-8`，大小写不敏感），不匹配时报告 `415`（`request_bind_error_code::unsupported_media_type`）。
- **强类型校验状态码**：NTTP `validation_error_status` 仅接受 4xx/5xx `http_status_code`（编译期 `consteval` 拦截非错误状态码），默认 `http_status::bad_request`。结构、字段与规则校验失败可改为 `http_status::unprocessable_content`（422）；无校验问题的格式错误仍为 400，正文超限仍为 413，不支持的媒体类型或内容编码仍为 415。绑定中间件经 `co_await c.response().respond_error(...)` 将 [`request_bind_error`](#api-http-error-h) 及其 `validation_issues` 交付错误处理器。

```cpp
#include "ruvia/model_binding.h"
#include "ruvia/routes.h"

RUVIA_MODEL(create_user_req, ruvia::validated,
    RUVIA_REQUIRED_FIELD(username, std::string),
    RUVIA_OPTIONAL_FIELD(age, std::uint16_t));

void validate(const create_user_req& m, ruvia::validator& v) {
    v.field<"username">(m).min_chars(3, "too short").max_bytes(64, "too long");
    v.field<"age">(m).min(13, "underage");
}

RUVIA_MODEL(page_query, ruvia::validated,
    RUVIA_OPTIONAL_FIELD(limit, std::uint32_t, RUVIA_DEFAULT_VALUE(20U)),
    RUVIA_OPTIONAL_FIELD(ids, ruvia::model_array<std::uint32_t>));

void validate(const page_query& m, ruvia::validator& v) {
    v.field<"limit">(m).max(100, "max 100");
}

constexpr ruvia::json_parse_options create_options{.limits_ = {.reject_unknown_fields_ = true}};
constexpr ruvia::form_parse_options query_options{
    .limits_ = {.reject_unknown_fields_ = true},
    .bracket_notation_ = true,
};
constexpr ruvia::body_parse_options input_options{
    .limits_ = {.reject_unknown_fields_ = true},
    .coerce_scalars_ = true,
    .bracket_notation_ = true,
};

class user_api_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post<ruvia::json_body<create_user_req, create_options, ruvia::http_status::unprocessable_content>>("/users", &user_api_controller::create);
        r.get<ruvia::query_model<page_query, query_options, ruvia::http_status::unprocessable_content>>("/users", &user_api_controller::list);
        r.post<ruvia::request_input<page_query, input_options, ruvia::http_status::unprocessable_content>>("/users/search", &user_api_controller::list);
    }

private:
    ruvia::http_response create(ruvia::buffered_context&, const create_user_req& body) {
        return ruvia::response::json(body, {.status_ = ruvia::http_status::created});
    }
    ruvia::http_response list(ruvia::buffered_context&, const page_query& q) {
        return ruvia::response::json(q);
    }
};
```

例如，空正文 `POST /users/search?limit=5&ids%5B%5D=7&ids%5B%5D=8` 绑定为 `{"limit":5,"ids":[7,8]}`。同一 URL 若携带 JSON 正文 `{"limit":"10"}`，则绑定为 `{"limit":10}`，不合并查询里的 `ids`；若正文为 `{"limit":101}`，则触发上限校验，返回 422。

若改由处理器手动解析，移除该路由的 `request_input` 和对应模型参数，直接调用 `"ruvia/model_binding.h"` 中的自由函数读取器并使用同一组选项：

```cpp
auto page = co_await ruvia::read_input<page_query>(c, {}, {
    .parse_ = input_options,
    .validation_error_status_ = ruvia::http_status::unprocessable_content,
});
if (!page) {
    co_return ruvia::response::error(page.error());
}
co_return ruvia::response::json(*page);
```

- `body_model` 只按媒体类型解析 JSON（含 `application/*+json`）或 URL 编码表单，其他类型返回 415。`read_*_if` 类型不符返回空且不消费正文。隧道中调用正文读取器抛 `std::logic_error`。
- 查询、路径、头和 Cookie 同步读取，不碰正文。`header_model` / `read_headers` 对顶层字段及别名忽略 ASCII 大小写；折叠后指向不同字段的模型编译失败，同字段别名不受限。校验失败状态须为 4xx 或 5xx。

<a id="api-json-builder-h"></a>

### 12.11 `json_builder.h`：可变 JSON 与合并补丁

源码：[`json_builder.h`](../ruvia-web/include/ruvia/json_builder.h)

- **仅移动构造与就地编辑**：`mutable_json` 为仅移动类型（显式 `.clone()` 深复制），其对象存储类型 `using object_type = model_map<mutable_json>`（O(1) 哈希查找、保留插入顺序并自动键去重），数组存储类型 `using array_type = std::vector<mutable_json>`。`mutable_json::object()` 和 `mutable_json::array()` 创建拥有数据的对象与数组；构造函数直接支持标量、`std::string` / `std::string_view` / `const char*`、动态 JSON 令牌/视图（`json_value`、`json_object`、`json_value_view`、`json_object_view`）以及任意 `json_object_model`（`RUVIA_MODEL` / `tagged_variant`），并将对象与数组节点物化为可直接就地编辑的容器（保留原始数值令牌的文本精度）。非有限浮点、空 C 字符串或非法 UTF-8 键/值在构造或修改时同步抛 `std::invalid_argument`。对象用 `set()`、`set_null()`、`erase()` 修改，`contains()`、`find()`、`as_object()` 访问；数组用 `push_back()`、`as_array()` 修改与访问。
- **对象键**：`set()` 和 `as_object().insert_or_assign()` 都要求键是合法 UTF-8。非法键在接管值之前抛 `std::invalid_argument`，对象和传入值均不变。
- **对象插入**：把对象容器移入 `mutable_json` 时，若分配对象节点失败，源容器仍可用于重试。
- **节点移动**：可以用后代节点移动赋值给祖先。反向移动会形成环，移动赋值、`set()`、`push_back()` 和 `as_object().insert_or_assign()` 在接管前抛 `std::invalid_argument`，原树不变。向对象插入时，即使传入的是祖先的对象或数组容器，也遵守此规则。直接操作 `as_array()` 返回的 `std::vector` 时，调用者须自行避免把数组或其祖先移入数组。
- **输出**：`to_json_string()` 返回字符串，`append_to(output)` 追加到已有缓冲，也可以使用 `to_json()` 与 `append_json()`。`to_json_value()` 与 `to_json_object()`（无参）生成可读取的动态 JSON。
- **合并补丁**：`json_merge_patch(target, patch, json_parse_options = {})` 接受同一根类别的一对令牌，拥有型与视图可混用，返回拥有型 `json_value` 或 `json_object`。对象递归合并，值为 `null` 的成员删除对应键，数组等非对象补丁整体替换目标（[RFC 7396 §2](https://www.rfc-editor.org/rfc/rfc7396.html#section-2)）。补丁键重复、目标中待修改的键不唯一或结果超出预算时抛 `std::runtime_error`。完整替换和空补丁也检查预算。宽松模式保留未修改的重复键，严格模式见 [`json_parse_options`](#api-validation-issue-h)。

<a id="web-jwt"></a>

## 13. JWT

<a id="api-jwt-h"></a>

### 13.1 `jwt.h`：JWT 签发与验证（HMAC / 非对称与多密钥轮换）

`iss`、`sub` 和每个 `aud` 值遵循 [RFC 7519 §2](https://www.rfc-editor.org/rfc/rfc7519.html#section-2) 的 `StringOrURI` 规则：不含冒号时可用普通字符串；含冒号时须是合法 URI，例如 `urn:example:customer:42`。匹配时区分大小写，不做 URI 归一化。`jti` 不受此限制。

源码：[`jwt.h`](../ruvia-web/include/ruvia/jwt.h)
无条件安装（仅依赖 `"ruvia/borrowed_text.h"`、`"ruvia/crypto.h"` 与 `"ruvia/validation_issue.h"`，不引入声明式模型 schema；结构化 `RUVIA_MODEL` 声明见 [13.2 `"ruvia/jwt_model.h"`](#api-jwt-model-h)）。
示例：[`auth_jwt.cpp`](../examples/auth_jwt.cpp)。

- **算法与封闭凭据**：支持对称 HMAC（`hmac_digest`：`sha256`、`sha384`、`sha512`，对应 JOSE `"HS256"` / `"HS384"` / `"HS512"`）与非对称 PEM 签名（`asymmetric_signature_algorithm`：`rs256`、`es256`、`eddsa`）。签发凭据 `jwt_signing_key`（`std::variant<jwt_hmac_key, jwt_asymmetric_private_key>`）、单条验证密钥 `jwt_verification_key`（`std::variant<jwt_hmac_key, jwt_asymmetric_public_key>` + `key_id_`）与验证器 `jwt_verifier`（`std::variant<jwt_hmac_key, jwt_asymmetric_public_key, borrowed_span<jwt_verification_key>>`）全部使用封闭 `std::variant` 建模，从类型系统根除对称/非对称/多密钥字段并列混用与算法混淆攻击。
- **密钥要求与多密钥轮换**：HMAC 密钥遵循 RFC 7518 §3.2（HS256 ≥ 32、HS384 ≥ 48、HS512 ≥ 64 字节）；非对称签发/验签分别使用 PEM 编码私钥/公钥（RSA ≥ 2048 bit、ES256 限 P-256、EdDSA 为 Ed25519）。`jwt_verifier::key_set(keys)` 按 JOSE `"kid"` 路由验证凭据（`key_id_` 须在集合内互不重复）。
- **验签前大小防线**：`jwt_verify_options::max_token_bytes_` 与 `decode_jwt_unverified(..., max_token_bytes)` 默认限制完整线上令牌不超过 `default_max_jwt_token_bytes`（16 KiB；传入 `0` 同步抛 `std::invalid_argument`），并在调用 OpenSSL 验签或 Base64url 解码前校验 JOSE Header 上界（`max_jwt_header_bytes = 4 KiB`）与定长算法签名段字节数。
- **错误分流**：`sign_jwt` 直接返回 `std::string`（本地选项、密钥或声明非法抛 `std::invalid_argument`，OpenSSL 内部故障抛 `std::runtime_error`）；`verify_jwt` / `decode_jwt_unverified` 均返回 `tl::expected<jwt_payload, jwt_error>`，不可信外部令牌的格式、签名与声明错误以 `jwt_error` 值返回（本地配置非法如 `max_token_bytes == 0` 抛 `std::invalid_argument`，内存分配失败传播 `std::bad_alloc`）。
- **精确时间**：`exp` / `nbf` / `iat` 以 `jwt_numeric_date` 精确十进制保存，验证直接比较 NumericDate 与当前时间，不经宿主时间点转换。
- **自有载荷**：`jwt_payload` 与 `jwt_numeric_date` 独立拥有解码内容（含解析出的 `algorithm()` 与 `key_id()`），不借用输入 token；其视图与指针不能跨越 payload 的移动或销毁。

```cpp
#include "ruvia/jwt.h"

// 签发：直接返回 std::string；本地选项/密钥非法抛 std::invalid_argument，OpenSSL 失败抛 std::runtime_error
inline constexpr std::array<ruvia::jwt_claim_view, 1> custom_claims{{
    {.name_ = "role", .value_ = "admin"},
}};
auto signed_token = ruvia::sign_jwt({
    .key_ = ruvia::jwt_signing_key::hs256(secret_key), // ≥ 32 字节（非对称可用 ::rs256 / ::es256 / ::eddsa）
    .issuer_ = "ruvia-auth",
    .subject_ = "user-42",
    .audience_ = "ruvia-api",
    .expires_in_ = std::chrono::hours(1),
    .claims_ = custom_claims,
});

// 验证：远端令牌错误返回 tl::unexpected<jwt_error>；本地配置/密钥错误抛 std::invalid_argument
const auto authorization = c.request().header("Authorization").value_or("");
if (const auto bearer = ruvia::extract_bearer_token(authorization)) {
    auto verified = ruvia::verify_jwt({
        .token_ = *bearer,
        .key_ = ruvia::jwt_verifier::hs256(secret_key),
        .issuer_ = "ruvia-auth",
        .audience_ = "ruvia-api",
    });
    if (verified) {
        ruvia::jwt_payload payload = std::move(*verified);
        std::string_view user_id = payload.subject();
        std::optional<std::string_view> role = payload.claim("role");
    } else {
        // verified.error().code() 为 jwt_error_code
    }
}
```

**签发规则（`sign_jwt`）**

- **注册声明**：`iss` / `sub` / `aud` / `jti` 仅在对应选项非空时写入（`audience_` 与 `audiences_` 互斥）；`iat` 总是写入；`exp` 在 `expires_in_` 有值时写入（默认 1 小时，置 `std::nullopt` 则不写）；`nbf` 在 `not_before_delay_` 有值时写入。
- **取整与本地异常**：偏移为零（含 `iat`）时当前时间向下取整到整秒；正偏移时 `当前时间 + 偏移` 向上取整到整秒；负偏移、密钥非法、自定义声明名非法/重复/保留或 `key_id_` 非法 UTF-8 **同步抛 `std::invalid_argument`**，OpenSSL 密码服务故障抛 `std::runtime_error`。
- **自定义声明与 `kid`**：自定义声明值写为 JSON 字符串；名称须非空、合法 UTF-8、互不重复，且不得为注册声明名（`iss`、`sub`、`aud`、`jti`、`exp`、`nbf`、`iat`）；`key_id_` 若非空亦须为合法 UTF-8。

**验证顺序与错误码（`verify_jwt`）**

| 步骤 | 失败时的返回 / 异常 |
| --- | --- |
| 1. 本地边界、密钥与选项校验：`max_token_bytes_ == 0`、`leeway_` 为负、`expiration_claim_` 非法、`audience_` 与 `audiences_` 同时非空、`key_` 凭据非法、多密钥 `jwt_verifier::key_set` 为空或 `key_id` 非良构/重复 | **同步抛 `std::invalid_argument`**（OpenSSL 内部故障抛 `std::runtime_error`） |
| 2. 令牌总长不超过 `max_token_bytes_`、三段式结构（两处 `.` 分隔）与签名段 Base64url 解码；JOSE Header 编码长度不超过 `max_jwt_header_bytes`（4 KiB）；定长 HMAC / ES256 / EdDSA 或 RS256 签名段字节数合法 | 超 `max_token_bytes_` / 非三段式 / Base64url 解码失败 / HMAC 输入超 `hmac_max_input_size` → `malformed_token`；JOSE Header 超 `max_jwt_header_bytes` → **`invalid_header`**；签名段字节长度不符 → **`signature_mismatch`** |
| 3. 签名与 JOSE Header 验证：单密钥模式先验签（HMAC 常数时间比较或非对称 PEM 验签）再解析 Header 校验 `"alg"`、唯一键、非空 `"kid"`；多密钥模式（`jwt_verifier::key_set`）先解码校验 Header、按 `"kid"` 查表匹配密钥、强制 `"alg"` 与条目绑定凭据算法一致后再验签。两种模式都拒绝 `"crit"`、`"b64"` 和声明嵌套 JWT 的 `"cty"` | `malformed_token` / `invalid_header` / `unknown_key_id` / `algorithm_mismatch` / `signature_mismatch` |
| 4. 载荷：Base64url 解码 | `malformed_token` |
| 5. 载荷：JSON 语法、声明名唯一、注册声明类型正确 | `invalid_payload` |
| 6. `expiration_claim_ = require` 且无 `exp` | `missing_claim` |
| 7. `exp <= now - leeway_`（RFC 7519 §4.1.4：相等即已过期） | `expired` |
| 8. `nbf > now + leeway_`（§4.1.5：相等即已生效） | `not_yet_valid` |
| 9. `issuer_` 非空且与 `iss` 不等 | `claim_mismatch` |
| 10. `subject_` 非空且与 `sub` 不等 | `claim_mismatch` |
| 11. 受众：`audience_` 或 `audiences_` 非空时令牌 `aud` 须命中其中至少一项；两者均为空时携带 `aud` 的令牌一律拒绝（RFC 7519 §4.1.3） | `claim_mismatch` |

- **时钟容差**：`leeway_` 仅用于补偿实际时钟偏差，通常不超过几分钟；负值同步抛 `std::invalid_argument`。
- **非字符串自定义声明**：数字、布尔、`null`、数组与对象形式的自定义声明随载荷一起做语法与唯一性检查，然后按 RFC 7519 §4 忽略，不导致拒绝；仅字符串值经 `claims()` / `claim(name)` 暴露。
- **无签名解码**：`decode_jwt_unverified` 仅执行三段分割、Header 解析（`"alg"` 任意非空字符串、可选非空 `"kid"`、拒绝 `"crit"`/`"b64"`）与载荷解析，不校验签名、算法与时间声明；结果不可作为认证依据。

**Bearer 提取（`extract_bearer_token`）**：方案名大小写不敏感，后跟一个或多个空格；令牌须符合 RFC 6750 §2.1 `b64token`（`1*( ALPHA / DIGIT / "-" / "." / "_" / "~" / "+" / "/" ) *"="`）。其他方案或含该语法以外字符（如空格、逗号）的令牌返回 `std::nullopt`。返回值借用实参。

#### 枚举与常量

- **`inline constexpr std::size_t default_max_jwt_token_bytes = 16 * 1024;`** / **`max_jwt_header_bytes = 4 * 1024;`**：默认线上令牌字节上限与 JOSE Header 字节上限。
- **算法枚举复用 [`"ruvia/crypto.h"`](#api-crypto-h)**：对称 HMAC 使用 `hmac_digest`（`sha256` / `sha384` / `sha512`，对应 Header `"HS256"` ≥ 32 字节、`"HS384"` ≥ 48 字节、`"HS512"` ≥ 64 字节），非对称使用 `asymmetric_signature_algorithm`（`rs256` RSA ≥ 2048 bit、`es256` EC P-256 IEEE P1363 64 字节、`eddsa` Ed25519 64 字节）。

**`jwt_expiration_claim_policy`**

| 枚举值 | 说明 |
| --- | --- |
| `require` | 默认：令牌必须携带 `exp`，缺失为 `missing_claim` |
| `allow_missing` | 允许无 `exp`；有 `exp` 时仍校验 |

#### 错误码 `jwt_error_code`

仅涵盖不可信远端令牌验证错误（本地配置/密钥违约直接抛 `std::invalid_argument`，OpenSSL 内部错误抛 `std::runtime_error`）。

**`jwt_error_code`**

| 枚举值 | 说明 |
| --- | --- |
| `malformed_token` | 完整令牌超过 `max_token_bytes_`、非三段式、Base64url 解码失败或 HMAC 签名输入超过 `hmac_max_input_size` |
| `invalid_header` | JOSE Header 编码长度超过 `max_jwt_header_bytes`（4 KiB）、不是合法 JSON 对象、键重复、`"alg"` 缺失或非非空字符串、`"kid"` 非非空字符串、含 `"crit"` / `"b64"` |
| `invalid_payload` | 载荷 JSON 非法、声明名重复或注册声明类型不符 |
| `signature_mismatch` | 定长 HMAC / ES256 / EdDSA 或 RS256 签名段字节长度不符，或密码学验签不通过 |
| `algorithm_mismatch` | Header `"alg"` 与期望算法（或匹配 `kid` 绑定算法）不同 |
| `expired` | `exp` 已过（计入 `leeway_`） |
| `not_yet_valid` | `nbf` 未到（计入 `leeway_`） |
| `missing_claim` | 要求 `exp`（或模型必填声明）但缺失 |
| `claim_mismatch` | `iss`、`sub` 或 `aud` 不符 |
| `unknown_key_id` | 多密钥 `jwt_verifier::key_set` 模式下未找到与令牌 `"kid"` 匹配的验证密钥 |

#### 凭据类型、选项与认证中间件配置

签发凭据借用 HMAC 密钥或非对称私钥；验签凭据借用 HMAC 密钥、公钥或密钥集。默认凭据为空，使用时抛 `std::invalid_argument`。轮换集合的 `jwt_verification_key` 拥有密钥与 `kid`，每条只绑定一种算法；`jwt_verifier::key_set` 借用整个集合。

**`jwt_sign_options`**

- `key_id_`：可选 JOSE Header `"kid"`（非空时须为合法 UTF-8）
- `expires_in_`：`exp` 偏移；`std::nullopt` 不写；负值抛 `std::invalid_argument`
- `not_before_delay_`：`nbf` 偏移；无值不写；负值抛 `std::invalid_argument`
- `claims_`：自定义字符串声明；拒绝临时容器与 `std::initializer_list`
- `audience_` 与 `audiences_` 互斥，单受众为空时省略。

**`jwt_verify_options`**

- `token_`：待验证令牌
- `key_`：封闭验证凭据（单 HMAC 密钥、单非对称 PEM 公钥或按 `"kid"` 路由的 `jwt_verification_key` 集合）
- `issuer_`：非空时要求 `iss` 相等
- `subject_`：非空时要求 `sub` 相等
- `audience_`：本验证方的单个受众标识（不能与非空 `audiences_` 同时设置，否则抛 `std::invalid_argument`）
- `audiences_`：本验证方允许的多个受众标识集合；`audience_` 或 `audiences_` 非空时令牌 `aud` 须命中其中至少一项；两者均为空时拒绝任何携带 `aud` 的令牌
- `leeway_`：时钟偏差容忍；负值抛 `std::invalid_argument`
- `expiration_claim_`：`exp` 缺失策略；非法值抛 `std::invalid_argument`
- `max_token_bytes_`：验签前线上令牌最大字节数；传入 `0` 抛 `std::invalid_argument`，超限立即返回 `malformed_token`

**`jwt_auth_config`** —— `jwt_auth_middleware` 拥有型配置（定义于 `jwt.h`）：`std::vector<jwt_verification_key> keys_{}`、`issuer_`、`subject_`、`audience_`、`std::vector<std::string> audiences_{}`、`leeway_{0}`、`expiration_claim_{require}`、`max_token_bytes_{default_max_jwt_token_bytes}`、`header_name_{"Authorization"}`、`scheme_{"Bearer"}`、`realm_{}`、`bool allow_query_token_{false}`、`query_param_name_{"access_token"}`。构造中间件时使用 `std::shared_ptr<const state>` 共享不可变状态并在析构时通过 `OPENSSL_cleanse` 清零对称密钥。

`audience()` 取首个 `aud`。`take_*` 移出对应字段并清空源。`jwt_numeric_date` 保留小数和指数文本，移后为数学零；`to_time_point` 超范围或不能精确表示时返回空，不舍入也不饱和。验证不依赖此转换。

`jwt_error` 可直接与 `jwt_error_code` 比较。诊断视图借用错误值，跨作用域保留时用 `take_issues()`。

#### 函数与基础认证中间件

- `sign_jwt`：签发令牌；规则见 [签发与验证](#api-jwt-h)；本地选项/密钥非法抛 `std::invalid_argument`，OpenSSL 失败抛 `std::runtime_error`
- `verify_jwt`：验证签名、Header、载荷与声明；本地选项/密钥非法抛 `std::invalid_argument`，OpenSSL 失败抛 `std::runtime_error`，仅远端令牌验证失败返回 `jwt_error`
- `decode_jwt_unverified`：校验长度预算、三段式结构、JOSE Header 与载荷声明，不校验签名与时间声明；`max_token_bytes == 0` 抛 `std::invalid_argument`，其余远端令牌格式错误以 `jwt_error` 返回
- `extract_bearer_token`：从 `Authorization` 字段值提取 Bearer `b64token`；结果借用 `authorization`，`borrowed_text` 编译期拒绝拥有型字符串临时对象
- `jwt_auth_middleware`：可复用 Bearer JWT 认证中间件：仅包含 `"ruvia/jwt.h"` 即可使用 `jwt_auth_middleware<>` / `jwt_auth_middleware<void>`（绑定标准 `jwt_payload`，由 `std::shared_ptr<const state>` 共享不可变凭据并在析构时 `OPENSSL_cleanse` 密钥）；需要类型化 `RUVIA_MODEL` 声明时另含 [`"ruvia/jwt_model.h"`](#api-jwt-model-h)
- `try_jwt_payload`：在下游处理器/中间件中读取已绑定的标准 `jwt_payload`（四类上下文全覆盖，删除右值重载）

<a id="api-jwt-model-h"></a>

### 13.2 `jwt_model.h`：基于 `RUVIA_MODEL` 的结构化声明

源码：[`jwt_model.h`](../ruvia-web/include/ruvia/jwt_model.h)

**`jwt_auth_middleware<M>(jwt_auth_config, json_parse_options = {})`**：基于 [`"ruvia/jwt.h"`](#api-jwt-h) 的 `jwt_auth_middleware<void>` 扩展结构化 `RUVIA_MODEL` 声明支持。构造时拥有配置与解析选项（`audience_` 单受众与 `audiences_` 多受众互斥），校验声明策略、令牌大小、非负时钟容差、密钥、唯一键 ID 与 `parse_options.limits_`。命中后同时向 `c.state()` 绑定 `jwt_claims_value<M>` 与标准 `jwt_payload`，下游（覆盖 `context`、`buffered_context`、`stream_context` 与 `upgraded_context`）既可调用 `try_jwt_claims<M>(c)` 读取结构化声明，也可由通用审计/日志中间件调用 `try_jwt_payload(c)` 读取标准注册声明。

默认提取 `Authorization: Bearer <token>`，与 `extract_bearer_token` 使用相同的分隔符规则：一个或多个空格，不接受制表符。可配置 `header_name_`、`scheme_`、`realm_`。查询参数仅在 `allow_query_token_` 开启时参与认证，默认名为 `access_token`。Bearer 质询始终带 `realm`（可为 `""`）：缺少凭据返回 `401`，无效令牌返回 `401` 和 `invalid_token`，重复、双来源或空查询令牌返回 `400` 和 `invalid_request`。HTTP 解析器已拒绝的重复 `Authorization` 仍为 `400`。本地配置或密码服务故障不作为令牌错误返回 `401`。

`allow_query_token_` 仅用于兼容旧客户端。[RFC 9700 §4.3](https://www.rfc-editor.org/rfc/rfc9700.html#section-4.3) 禁止 OAuth 客户端在查询参数中传递访问令牌。服务端通过查询参数接受 Bearer 令牌后，若应用未设置 `Cache-Control`，2xx 响应默认带 `Cache-Control: private`。

含 `model_string_view` 的模型可用于同步 `sign_jwt_claims`，来源须在签发完成前保持有效。验证、认证中间件以及 `try_jwt_claims` 读取要求 `M` 同时满足 `ruvia_model` 和 `model_input_field`，不能从临时载荷中借用字符串。

- `sign_jwt_claims`：将 `RUVIA_MODEL`（支持数值、布尔、数组、嵌套对象、枚举、UUID 等任意 JSON 类型）中已设置的字段与 `options` 标准声明合并签发，直接返回签发后的 JWT 字符串；若 `custom_claims` 存在未赋值的必填非空字段抛 `std::logic_error`，未映射 `RUVIA_ENUM`、越界年份、声明名冲突或选项/密钥非法同步抛 `std::invalid_argument`，OpenSSL 失败抛 `std::runtime_error`
- `verify_jwt_claims`：先完成完整签名与注册声明验证，再按 `parse_options` 将载荷解析校验为 `claims_type`（`parse_options.limits_` 含 `0` 配额或本地选项/密钥非法抛 `std::invalid_argument`；开启 `reject_unknown_fields_` 时在顶层白名单豁免 RFC 7519 的 7 个标准注册声明 `iss`/`sub`/`aud`/`exp`/`nbf`/`iat`/`jti`，嵌套对象仍严格拒绝未知字段）；自定义必填字段缺失返回 `jwt_error_code::missing_claim`，类型/未知字段/校验规则失败返回 `jwt_error_code::invalid_payload`，并在 `jwt_error::issues()` 中完整保留结构化 `validation_issue`
- `try_jwt_claims`：读取已绑定的类型化 JWT 声明（四类上下文全覆盖，删除右值重载）

<a id="web-testing"></a>

## 14. 内存测试门面

`test_app` 不打开 socket，在单线程内同步驱动一个真实 Ruvia worker，让请求走与运行中服务器相同的缓冲请求链；适合控制器、中间件、校验、错误处理与限流的单元测试。

<a id="api-test-app-h"></a>

### 14.1 `test_app.h`：内存测试应用与请求构造器

源码：[`test_app.h`](../ruvia-web/include/ruvia/test_app.h)

- **真实链路**：只服务通过 `.controller<T>()` 显式装配的路由（默认为空），以与 `application::run()` 相同的路由计划编译并定型生产路由表；请求经过请求准入（正文上限、限流）、路由、组/路由/全局中间件、校验器、前缀与应用级 `not_found`/`on_error` 兜底、`url_for`、worker 状态与响应尾段（CORS、内容编码、错误恢复），行为与运行中服务器一致。私有 worker 由与服务器 worker 相同的能力链启动和退役。
- **默认服务器配置**：未调用 `set_server_config()` 时使用默认 [`server_config`](#api-http-server-h)。
- **范围**：仅缓冲响应路由（含 404/405/501/`OPTIONS` 兜底）；流式/SSE/WebSocket 路由请改用真实回环服务器测试。测试需要访问出站 HTTP、数据库或 Redis 时，可在 `app.worker()` 上构造独立的 `http_client` / `db_client` / `redis_client` 并经 `.install(ruvia::bind_client(client, alias))`（或专用 `.install(ruvia::bind_http_client(...))` / `.install(ruvia::bind_db(...))` / `.install(ruvia::bind_redis(...))`）借入 `test_app`。
- **隔离环境变量**：`test_app` 默认持空 `ruvia::env{}`，与宿主机环境变量隔离，按需经 `set_env(...)` 注入测试配置。
- **配置时机**：首次 `dispatch()` 按 `(host, worker, Controller)` 实例化控制器并封存路由表，此前配置调用顺序任意；首次 `dispatch()` 后再配置抛 `std::logic_error`。`T::routes` 内只能通过传入的 `routes&` 声明路由；重入同一 `test_app` 的配置或 `dispatch()` 抛 `std::logic_error`。`T::routes` 抛出时本批声明作废，宿主仍可配置。
- **启动失败**：首次 `dispatch()` 启动失败时，先逆序销毁已构造的 Worker 状态、中间件和控制器实例，停止并等待自有 Worker 和阻塞池退出，再把异常交给调用方。借用的 Worker 不受影响。后续 `dispatch()` 重抛原异常，不重试启动。
- **线程**：非线程安全；由一个非 Worker 线程驱动。`dispatch()` 需要同步等待，在 Worker 上调用会在封存配置或投递请求前抛 `std::logic_error`。
- **隔离**：同一进程内各 `test_app` 的路由集合互不影响；重复注册冲突路由时首次 `dispatch()` 失败，消息为 `duplicate route registration`。`application` 也同样只服务自身 `.controller<T>()` 显式装配的路由。
- **连接 ID**：`test_app` 请求没有传输连接，`c.transport().connection().connection_id()` 为 0，本端为空、端口为 0。

```cpp
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

// 复用 6.1 中的 users_controller。
ruvia::test_app app;
app.controller<users_controller>();

auto res = app.dispatch(
    ruvia::test_request::post("/api/users")
        .set_header("Authorization", "Bearer example")
        .json(R"({"username":"ada","email":"ada@example.com"})"));
// res.status() == ruvia::http_status::created
```

- **固定到达时刻**：`arrival(instant)` 让应用级与路由级限流按该时刻计算窗口，测试可精确落在窗口边界前后而无需 `sleep`；未固定时与服务器一样读 steady clock。同一客户端的时刻不得倒退。
- **分发配置**：`controller<T>()` / `clear_routes`、中间件、Worker 状态、回退处理器、静态根、限流及 `install` 继承自 [`dispatch_configuration<test_app>`](#api-dispatch-configuration-h)，在首次 `dispatch()` 前接受。
- 示例：[`testing.cpp`](../examples/testing.cpp)。

`test_request` 拥有输入，副本可独立复用。默认远端为 `127.0.0.1:0`。`headers` 整体替换[请求首部](#api-request-headers-h)，`set_header` 替换首行并删除大小写无关的重复项，`append_header` 保留重复；连续调用 `cookie` 合并成一行，查询名和值分别百分号编码。`json` / `form` 同时替换 Content-Type。

默认 `test_app` 独占 Worker 和阻塞池；借用外部 [Worker](ruvia-core.md#api-worker-ref-h) 或[池](ruvia-core.md#api-worker-pool-h)时，调用方须已在另一线程启动并保证其活过测试应用，应用不停止或 join 它。无效句柄或空池抛 `std::invalid_argument`。

**返回值 `dispatch_response`**：拥有状态、响应头与正文；借用与转移契约见 [`"ruvia/context.h"`](#api-context-h)。

<a id="web-crypto"></a>

## 15. 密码学字节原语与签名 Cookie

<a id="api-crypto-h"></a>

### 15.1 `crypto.h`：常量时间比较、SHA-256、HMAC、非对称签名与 CSPRNG

源码：[`crypto.h`](../ruvia-web/include/ruvia/crypto.h)

公开头 `"ruvia/crypto.h"` 属于 `ruvia::web`，统一采用 [`byte_view` / `mutable_byte_view`](ruvia-http.md#api-byte-view-h)（`std::span<const std::byte>` / `std::span<std::byte>`），不向协议层引入 OpenSSL 依赖。

- `constant_time_bytes_equal` 对等长内容做常量时间比较，两空相等；长度不同立即返回 `false`，长度不保密。
- `compute_sha256` 失败返回 `false`，目标内容未指定；`sha256_of` 抛 `std::runtime_error`。增量摘要完成或失败后，须 `reset()` 才能再更新或结束，否则抛 `std::logic_error`。`update_u64_le` 固定写 8 字节小端。
- `compute_hmac` 拒绝非法算法、密钥或消息超长、输出不足；OpenSSL 失败同样返回 `false`。`fill_random_bytes` 失败返回 `false`；生成密钥或令牌失败抛 `std::runtime_error`，零长度密钥抛 `std::invalid_argument`。48 位小写十六进制令牌视图借用调用方缓冲。
- 签名用未加密 PEM 私钥，验签用 PEM 公钥。RSA 至少 2048 位，ES256 为 P-256 的 64 字节 `r||s`，EdDSA 为 Ed25519 原始 64 字节。密钥或算法不符抛 `std::invalid_argument`，OpenSSL 失败抛 `std::runtime_error`。远端签名格式或长度错误返回 `invalid_signature`，验签不通过返回 `verification_failed`。

<a id="api-cookie-signing-h"></a>

### 15.2 `cookie_signing.h`：签名 Cookie 与零停机密钥轮换

源码：[`cookie_signing.h`](../ruvia-web/include/ruvia/cookie_signing.h)

- `cookie_signature_size`：签名 Cookie 的无填充 Base64URL(HMAC-SHA256) 字符宽度（43 字节，符合 [RFC 10025 §4.1.1](https://www.rfc-editor.org/rfc/rfc10025.html#section-4.1.1) 的 `cookie-octet` 语法）
- `write_cookie_signature`：计算带长度分帧的 `(name, value)` HMAC-SHA256 签名并写入 43 字节 `output`（绑定 Cookie 名防跨名替换）。`secret` 长度小于 [`min_hmac_sha256_secret_bytes`](#api-crypto-h)（32 字节）或超过 `hmac_max_input_size`、`name` 非合法 Cookie token，或分帧签名输入（`4 + name.size() + value.size()`）超过 `hmac_max_input_size` 时**同步抛 `std::invalid_argument`**；OpenSSL 失败抛 `std::runtime_error`
- `sign_cookie_value`：生成绑定 Cookie `name` 的 `"<value>.<signature>"` 签名字符串：**本函数只做 HMAC 签名拼接，不校验 `cookie-value` 语法或名称与签名后值合计 4096 字节的上限**（由 HTTP 层 `set_cookie_plan` / `set_cookie` 校验，见 [RFC 10025 §5.6](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.6)）；本地参数违约同步抛 `std::invalid_argument`，OpenSSL 失败抛 `std::runtime_error`
- `verify_signed_cookie_value`：常量时间验证 `"<value>.<signature>"`：优先用 `secret` 验证；若不匹配且 `previous_secret` 非空，再以 `previous_secret` 验证以支持零停机密钥轮换。`secret`（或非空 `previous_secret`）小于 `min_hmac_sha256_secret_bytes` / 超过 `hmac_max_input_size` 或 `name` 非合法 token（或超 64 KiB）**同步抛 `std::invalid_argument`**；对不可信 `signed_value` 施加 `max_http_header_bytes`（64 KiB）上界，为空、超界、无 `.` 分隔或签名不匹配均返回 `std::nullopt`（`borrowed_text` 编译期拒绝临时拥有型字符串）

<a id="web-data"></a>

<a id="db-overview"></a>

## 16. 可选数据特性总览与宿主集成

<a id="db-architecture"></a>

<a id="db-cmake-options"></a>

### 16.1 架构分层、条件编译与宿主集成边界

```mermaid
flowchart TB
    subgraph web ["ruvia-web (ruvia::web) — Web 框架、I/O 驱动与编译期可选数据特性"]
        w_core["Web 核心: 服务器 / 路由 / 上下文 / 中间件 / 统一 RUVIA_MODEL / 客户端 / JWT"]
        d_sql["可选 SQL: 连接池 / 事务 / 迁移 / 跨方言 AST & DDL / 关系型 ORM / 查询缓存 (RUVIA_ENABLE_DATABASE)"]
        d_pg["可选 PostgreSQL: ruvia/db_pg_*.h 方言 / 批量写入 / 通知订阅 / PL/pgSQL / TimescaleDB (RUVIA_ENABLE_POSTGRESQL)"]
        d_redis["可选 Redis: 连接池 / 批处理 / Pub/Sub / RediSearch ORM / redis_session_store_resolver (RUVIA_ENABLE_REDIS)"]
        d_host["宿主集成: .install(use_db / use_redis / bind_client / bind_db / bind_redis) / db(host) / redis(host)"]
    end
    drivers["可选原生驱动: PostgreSQL (libpq) / MariaDB (libmariadb) / Redis (hiredis) + OpenSSL 3.0+"]

    web -->|"PRIVATE 链接，按需启用"| drivers
```

- **同源编译期裁剪**：SQL（PostgreSQL / MariaDB）与 Redis 均属于 `ruvia::web` 的编译期可选数据特性（开关 `RUVIA_ENABLE_MARIADB`、`RUVIA_ENABLE_POSTGRESQL`、`RUVIA_ENABLE_REDIS` 与派生宏 `RUVIA_ENABLE_DATABASE`，详见 [1.1 CMake target 与条件编译](#web-cmake) 与 [README.md](README.md#21-cmake-选项与条件编译宏)）。未启用对应开关时，`ruvia::web` 零数据库 / Redis 依赖与条件宏；完整 93 个公开头索引见 [1.2 公开头索引](#web-headers)。
- **Worker-Local Share-Nothing 连接池**：每个 Worker 独占本地数据库与 Redis 连接池，无跨线程共享连接锁竞争；数据库与 Redis 句柄均为 Worker 亲和能力对象，通过 `capability_scope` 绑定宿主生命周期。
- **宿主集成**：`application`、`http_server`、`http_server_group`、`test_app` 与独立的 [`worker_capability_catalog`](#api-worker-capability-h) 通过 `.install(ruvia::use_db(...))` / `.install(ruvia::use_redis(...))` 注册连接池，传入 `clear_db()` / `clear_redis()` 清空对应配置。只有 `router` 和 `test_app` 可通过 `.install(ruvia::bind_client(client, alias))` 借用同一 Worker 上的独立客户端。
- **连接启动**：SQL 与 Redis 各自按别名有界并发建连，连接池内的槽位也有并发上限。首次失败或取消后停止启动新任务，取消并汇合已启动的尝试，断开本批连接，不能获得部分可用的注册表。Redis 阻塞池仍在首次使用时建连。
- **编译期方言隔离**：[SQL 构建器](#api-db-query-h)、[DDL](#api-db-schema-h)、[实体](#api-db-entity-h)、[关系与 Repository](#api-db-repository-h) 和[执行器](#api-db-executor-h) 提供 PostgreSQL 与 MariaDB 共同支持的可移植接口。[PostgreSQL 专有头](#api-db-pg-h)负责方言表达式、批量写入、通知订阅、服务端游标、咨询锁、ORM 扩展、PL/pgSQL 与 TimescaleDB。

<a id="db-host-integration"></a>

<a id="db-app-integration"></a>

### 16.2 宿主托管模式：`use_db` / `use_redis` / `db(host)` / `redis(host)`

在[宿主配置期](#api-dispatch-configuration-h)通过 `host.install(ruvia::use_db(...))` / `host.install(ruvia::use_redis(...))` 注册命名连接池。独立宿主在 `start` 启动各 Worker 的能力，在 `shutdown` 等待它们退役，不需要调用方逐个关闭连接池。`ruvia::db(host)` / `ruvia::redis(host)` 接受 [`worker_services_access`](#api-worker-services-h) 左值宿主：`context`、`upgraded_context`、`request_stream`、`web_worker_context` 或已启动的 [`worker_capability_runtime`](#api-worker-capability-h)。

```cpp
#include "ruvia/app.h"
#include "ruvia/db_installer.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_session.h"
#include "ruvia/routes.h"

class account_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto accounts = r.group("/accounts");
        accounts.get("/:id", &account_controller::show);
    }

private:
    ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
        const auto db = ruvia::db(c);                    // 默认别名 "default"
        const auto cache = ruvia::redis(c, "cache");     // 命名别名 "cache"
        const auto rows = co_await db.query(
            "SELECT name FROM users WHERE id = $1",
            c.request().param("id").value_or(""));
        const auto name = rows.empty() ? std::string_view{} : rows[0][0].raw_text().value_or("");
        (void)co_await cache.set("last_seen", rows.empty() ? "miss" : name);
        co_return ruvia::response::text(rows.empty() ? "not found" : name);
    }
};

int main() {
    ruvia::app()
        .controller<account_controller>()
        .install(ruvia::use_redis(ruvia::redis_registration_config{
            .alias_ = "cache",
            .config_ = {.host_ = "127.0.0.1", .port_ = ruvia::port_number{6379}},
        }))
        .install(ruvia::use_db(ruvia::db_registration_config{
            .alias_ = "default",
            .config_ = {.driver_ = ruvia::db_driver::postgresql, .host_ = "127.0.0.1", .database_ = "app"},
            .query_cache_ = ruvia::db_query_cache_registration{.backend_ = "cache"},
        }))
        .use_at<ruvia::session_middleware>(
            {.prefix_ = "/accounts"},
            ruvia::session_config{.secret_ = "replace-with-32+-byte-strong-secret!!"},
            ruvia::redis_session_store_resolver("cache"))
        .append_listener({.service_ = ruvia::http_service{.port_ = 8080}})
        .run();
}
```

从请求中取得的 `db(c)` / `redis(c)` 同时继承请求取消和 `server_config::handler_timeout_` 设定的绝对截止时间，无论连接池是注册的还是借用的。中间件、子请求及等待池槽已经花掉的时间不会重新计时。`with_options()` 可以缩短期限，不能延长或清除它；显式令牌只替换用户取消源，不替换请求取消。Worker 任务和独立 `client.executor()` 不继承请求期限。

| 自由函数 / 安装器 | 头文件 | 作用 |
| :--- | :--- | :--- |
| `use_db(db_registration_config / db_config) -> db_installer`<br>`clear_db() -> db_installer` | `"ruvia/db_installer.h"` | 生成 `db_installer`，可直接应用于 `worker_capability_catalog`，或经 `host.install(...)` 注册数据库池别名；`clear_db()` 清空已注册数据库别名 |
| `use_redis(redis_registration_config / redis_config) -> redis_installer`<br>`clear_redis() -> redis_installer` | `"ruvia/redis_installer.h"` | 生成 `redis_installer`，可直接应用于 `worker_capability_catalog`，或经 `host.install(...)` 注册 Redis 池别名；`clear_redis()` 清空已注册 Redis 别名 |
| `bind_client(client [, alias]) -> borrowed_client_installer` | `"ruvia/worker_capability.h"` | [按类型和别名借用](#api-worker-capability-h)同 Worker 的独立客户端，供 `router` / `test_app` 使用 |
| `db(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/db_installer.h"` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 解析 Worker 本地 `db_executor`（默认 `"default"`；右值宿主 `= delete`） |
| `redis(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/redis_installer.h"` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 解析 Worker 本地 `redis_executor`（默认 `"default"`；右值宿主 `= delete`） |

<a id="db-standalone-integration"></a>

### 16.3 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_client`

无需启动 HTTP `application` 时，可直接在任意 `ruvia::worker_ref` 上构造 `db_client` / `redis_client`。独立客户端分别包含 `"ruvia/db_client.h"` 与 `"ruvia/redis_client.h"`，通用借用挂载用 `"ruvia/worker_capability.h"`（`bind_client`），专用借用挂载或从宿主解析执行器用 `"ruvia/db_installer.h"` / `"ruvia/redis_installer.h"`。

- 调用 `co_await client.connect()` 在绑定 Worker 上懒惰建连；调用 `client.executor()` 获取能力句柄（`db_executor` / `redis_executor`）；退出前调用 `co_await client.shutdown()` 取消并汇合所有在途操作。
- 用 `app_or_router.install(ruvia::bind_client(client))` 将已连接的 `db_client` / `redis_client` 借给 `test_app` 或独立 `router`，业务控制器继续使用 `ruvia::db(c)` / `ruvia::redis(c)`。

<a id="db-scoped-task-contract"></a>

### 16.4 通用运行与错误契约

#### 错误与操作寿命

- 缺行、nil、正常 EOF 或 WATCH 冲突按入口返回空值或状态；后端错误抛 `db_error` / `redis_error`，转换失败抛 `conversion_error`。配置和调用错误见[错误模型](#web-errors)。
- 命令在返回冷任务前校验、编译并取得参数所有权。宿主作用域关闭后再启动抛 `std::logic_error`。事务与独占连接的派生句柄、仓储和流水线不延长租约；`flush()` 接管批次。
- 每次 SQL 事务尝试和 Redis WATCH 回调有独立的操作作用域。SQL 提交或回滚、WATCH 开始执行 `exec()` 或 `discard()` 后，先前取得但尚未启动的命令失效，再启动抛 `std::logic_error`。订阅退出后也不能再启动其任务；`abort()` 只中止订阅连接，宿主仍有效时未启动的读返回空，控制命令报订阅关闭。
- 同一事务、独占连接、结果流或 WATCH 会话只能有一个在途操作。订阅允许一读并行一个控制命令。冷任务可并存，重叠启动同类操作抛 `std::logic_error`，不打断前者。
- 普通值移后不保证为空；`take_*` 只取指定字段，如取走扫描条目不清游标。执行无参数的 `redis_compiled_command` 抛 `std::invalid_argument`。有状态句柄移走或消费后不能再发起业务操作。

#### 连接池共享自动流水线 vs 独占租约与异常淘汰

- **准入顺序**：同一 Worker 的同一连接池中，共享命令和独占租约按等待顺序获得连接。归还连接时跳过已取消或已到期的请求，不必等待取消或定时回调。已有流水线腾出容量时，只接纳排在首个有效独占请求之前的共享命令。
- **独占槽位交接**：获得槽位后、开始使用连接前再次检查取消和总截止时间。此时已取消或到期的操作不发送命令，也不淘汰尚未使用的健康连接。
- **共享自动流水线**：事务外的 `db_executor::query/execute` 与 `redis_executor` 非阻塞单命令走 Worker 本地有界共享自动流水线。流水线组处于 `stalled` 时不再接纳新成员；全组成员均取消或超时则直接断连。SQL 交付已缓冲的结果前仍检查取消和截止期，不必等 Worker 执行取消回调。MariaDB 发送后续命令前也重检取消状态。Redis 组装写入批次时跳过已取消或已超时的命令并释放名额。已发出的命令不能撤回，后继读者按序吸收孤儿回复；交付最后一个有效回复后若只剩已取消的尾部请求，则断连而不等待这些回复。
- **独占槽位与专用连接**：`in_transaction()`、`in_connection()`、`db_stream_result`、池化 `db_pipeline::flush()`、`redis_pipeline`、`redis_transaction`、`in_watched_transaction` 独占常规池槽位；Redis 阻塞命令走独立懒连接 `blocking_pool_size_per_worker_` 池（不受 `command_timeout_` 截断）；`redis_subscription` 使用池外专用连接。
- **超时/取消/异常立即断连淘汰**：除服务端已完整排空响应、连接回到干净空闲态的应用层命令拒绝（SQL `backend_error_code::command_failed` / 调用方结果形状 `std::invalid_argument`，或 Redis 普通错误回复）外，**任何超时（含 `db_config::transaction_timeout_` 空闲超时）、取消、I/O 错误、协议错误或半途退出，均在归还池槽位前立即关闭并淘汰该物理连接**。`in_transaction()` 回调异常或未提交退出时，仅在连接干净空闲时执行 `ROLLBACK` 回收，否则直接断连淘汰；`in_connection()` 退出时始终关闭该物理连接再归还槽位。

#### 事务与远程网络 I/O / 查询缓存隔离

- **避免死锁**：持有 `db_transaction` 或 `db_connection` 独占槽位期间，不得在回调内 `co_await` 外部远程网络 I/O（HTTP、Redis、外部 RPC）或重入同一数据库别名的外层池化 `db_executor`（同 Worker 池满时重入外层 `db_executor` 将造成确定性自死锁）。
- **结果缓存**：只有池化 `db_executor` 提供 `with_cache(...)`。`db_query` / `pg_query` 只描述 SQL，同一个查询可交给不同执行器。`db_transaction`、`db_connection` 及其 ORM 均不提供结果缓存或流式读取；`db_pipeline` 只接收未绑定执行策略的 SQL 和查询。
- **先释放槽位再远程失效缓存**：普通池化写、含写入的 `query_stream()`（在流建连失败、读尽 EOF、`close()` 或析构时）、池化 `db_pipeline::flush()`、`tx.commit()`、MariaDB 事务内发生隐式 DDL 提交后的失败/回滚/析构，以及 `tx.commit()` 因非 `command_failed` 异常导致提交结果未知（`commit_outcome_ambiguous`）时，一律**先释放或关闭数据库池槽位**，再以 `db_cache_config::invalidation_timeout_`（默认 `5s`，忽略调用方取消令牌）独立预算远程递增缓存表代际。
- 写入可能已经提交但无法完整收集失效标签时，释放槽位后改为全局失效，并保留首个异常。调用方不能据此假定写入已回滚。
- **停机顺序**：先停止普通缓存操作，再收回数据库池连接；已提交或可能已提交的写入仍在独立预算内完成缓存失效，包括在途操作及事务退役时移交的失效。宿主正常停机时，托管 Redis 保持可用至借用它的 SQL 能力汇合。失效命令排队、按主机名重连及脚本回退共用这笔预算，不重新开放普通请求准入。独立 `db_client` 的外部缓存存储由调用方保活至 `shutdown()` 完成。

命令列表优先传具名容器或 `span`；选项里的借用字段要活到调用返回。AST / DDL 的 `argument_list` 同步复制，允许花括号列表。

<a id="db-data-common"></a>

## 17. 数据层共享公共类型

<a id="api-data-common-h"></a>

### 17.1 `data_common.h`：错误码、排序方向、`RUVIA_PK`、转换异常、受检行数与文本标量

源码：[`data_common.h`](../ruvia-web/include/ruvia/data_common.h)

- **共享错误分类**：`db_error`（[`"ruvia/db_result.h"`](#api-db-executor-h)）与 `redis_error`（[`"ruvia/redis_value.h"`](#api-redis-value-h)）都继承 `std::system_error`，继承的 `code()` 返回 `const std::error_code&`；可直接与 `backend_error_code` 比较，也可用一个 `std::system_error` 处理器处理两者。不得把 `code()` 当枚举做 `switch`。
- **排序方向与主键选项唯一来源**：SQL 构建器、ORM Builder 与 RediSearch 查询使用同一 `order_direction`；SQL 实体与 Redis 实体共用本头定义的 `field_primary_key`（宏 `RUVIA_PK`）。
- **文本转换失败**：数据库字段、Redis 回复、实体解码在值无法变成目标类型时统一抛 `conversion_error`；Redis 回复“形状”错误仍属 `redis_error(protocol_error)`，不在此类。
- **文本标量语法**：数据库结果与 Redis 回复共用同一文本→标量规则：布尔接受 `1`/`t`/`true`/`TRUE` 与 `0`/`f`/`false`/`FALSE`；整数为严格十进制（`std::from_chars`，不允许空白或前导 `+`）；浮点须为有限值；另统一支持 `std::string`、`std::string_view`、`std::vector<std::byte>`、RFC 9562 [`uuid`](#api-model-scalars-h)、精确十进制 [`decimal`](#api-model-scalars-h)、ISO 8601 / SQL 日期与时间戳（`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`）与 [`RUVIA_ENUM`](#api-model-scalars-h) 线面名称。语法完整但不可表示的数为 `out_of_range`，其余拒绝（含非有限浮点）为 `invalid_format`。
- **行数与偏移**：SQL `limit`/`offset`、窗口边界偏移、SQL 与 Redis Repository 的 `offset_`/`limit_` 统一使用 `query_row_count`，构造前检查 `0..INT64_MAX`，负整数不会回绕成巨大计数。
- **统一模型集合**：SQL 与 Redis ORM 的多行结果统一返回 [`model_array<T>`](#api-model-containers-h)（仅移动，显式 `.clone()` 深拷贝，临时集合上借用访问被编译期拒绝）。
- **零 JSON / Schema 依赖**：本头不包含 `"ruvia/json_codec.h"`、`"ruvia/json_value.h"` 或 `"ruvia/model_schema.h"`；对 `RUVIA_MODEL` 实体或 `model_array<M>` 进行 JSON 序列化、字段投影或补丁应用时直接包含 [`"ruvia/model_json.h"`](#api-model-json-h)。

```cpp
#include "ruvia/db_repository.h"

ruvia::task<void> list_page(ruvia::db_executor db) {
    auto repo = db.repository<device>();
    try {
        auto rows = co_await repo.find({.offset_ = 20, .limit_ = 10});  // model_array<device>；整数直接转为 query_row_count
        for (const auto& d : rows) {                                     // rows 为具名左值
            (void)d.get<"name">();
        }
    } catch (const ruvia::db_error& error) {
        if (error.code() == std::errc::timed_out) { /* 重试或降级 */ }
    } catch (const ruvia::conversion_error& error) {
        if (error.code() == ruvia::conversion_error::code_type::missing_column) { /* 投影缺列 */ }
    }
}
```

- **集合访问**：先把 `co_await` 结果保存为具名变量再迭代或取元素；`(co_await repo.find()).front()` 这类临时集合访问编译失败。
- **行数输入**：合法整数可直接赋给 `query_row_count` / `std::optional<query_row_count>`；负数或超出 `INT64_MAX` 抛 `std::invalid_argument`；无异常探测与解包接口见 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)。

#### 枚举与主键标记 `RUVIA_PK`

**`backend_error_code`** —— `db_error` 与 `redis_error` 共用的失败类别；值依次为 `1..8`，没有零值成功项。

| 枚举值 | 说明 |
| --- | --- |
| `not_configured` | 请求的后端或别名未配置 |
| `connect_failed` | DNS 解析、TCP/TLS 建立或启动握手（认证、选库）失败 |
| `io_error` | 连接读写失败 |
| `protocol_error` | 协议数据不合法 |
| `command_failed` | 服务端拒绝单条语句或命令 |
| `timeout` | 操作超时；映射为 generic `std::errc::timed_out` |
| `cancelled` | 操作被取消；映射为 generic `std::errc::operation_canceled` |
| `closing` | 拥有者正在关闭 |

超时与取消映射到 `std::errc::timed_out` 和 `operation_canceled`，其余错误保留枚举数值，类别为 `ruvia.backend`。`RUVIA_PK` 同时用于 SQL 和 Redis 模型。

#### 转换失败

数据库字段或 Redis 回复无法转换为请求类型时抛出。

- `code`：返回失败类别

**转换失败原因**

| 枚举值 | 说明 |
| --- | --- |
| `invalid_format` | 文本不符合目标类型语法（含非有限浮点、非法数组文本、结果中需要映射的列重名） |
| `out_of_range` | 数值语法完整但超出目标类型范围 |
| `unexpected_null` | 非空目标收到 SQL `NULL`（含关系查询中根主键或复合主键部分为 `NULL`） |
| `missing_column` | 结果缺少需要映射的列 |
| `unexpected_row_count` | 结果行数不符合入口要求（如单行入口得到多行、to-one 关系返回多个目标） |

#### 受检行数 `query_row_count`

**`class query_row_count final : public checked_integer<query_row_count, std::uint64_t, /*policy*/>`** —— SQL 与 RediSearch 共用的非负行数或偏移，取值 `0..9223372036854775807`（`INT64_MAX`）。

- `using checked_integer::checked_integer;`：继承 `checked_integer` 的全部构造函数；策略允许整数隐式转换
- 默认值：`0`
- 校验：构造前对整数做 `>= 0` 且落在 `std::int64_t` 范围的检查，失败抛 `std::invalid_argument`，消息 `"query row count must be in 0..9223372036854775807"`
- 布局：`std::is_trivially_copyable_v<query_row_count>`，`sizeof(query_row_count) == sizeof(std::uint64_t)`（头内 `static_assert` 保证）

`value()`、`try_from_value()`、`is_valid_value()`、比较等继承成员的完整契约见 `ruvia::http` 的 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)。`db_config::pool_size_per_worker_` 与 `redis_config` 容量字段使用的受检正容量类型 [`positive_size`](ruvia-http.md#api-checked-integer-h) 定义于 `ruvia::http` 的 `"ruvia/checked_integer.h"`（本头与 `"ruvia/db_config.h"`、`"ruvia/redis_config.h"` 均包含该头）。两者均不隐式接受 `bool`、字符、浮点或枚举。

#### 文本标量概念 `text_scalar`

- `template <typename t_type> concept text_scalar`：支持与数据库结果 / Redis 标量按统一文本标量语法互转的值类型（`bool`、非字符整数、浮点、`std::string`、`std::string_view`、`std::vector<std::byte>`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds` 与 `enum_model`）

<a id="db-database"></a>

## 18. SQL 数据库、迁移、SQL 构建与 PostgreSQL 方言

示例：[`sql_core.cpp`](../examples/sql_core.cpp)。

<a id="api-db-executor-h"></a>

### 18.1 SQL 执行 API：查询结果、编译期 SQL 校验、执行器、独占连接、事务、流水线与流式查询

按使用点选择公开头：独立客户端用 [`db_client.h`](../ruvia-web/include/ruvia/db_client.h)，宿主集成用 [`db_installer.h`](../ruvia-web/include/ruvia/db_installer.h)，池化执行器用 [`db_executor.h`](../ruvia-web/include/ruvia/db_executor.h)。接收独占非事务连接、事务、流水线或流式结果的函数可分别包含 [`db_connection.h`](../ruvia-web/include/ruvia/db_connection.h)、[`db_transaction.h`](../ruvia-web/include/ruvia/db_transaction.h)、[`db_pipeline.h`](../ruvia-web/include/ruvia/db_pipeline.h)、[`db_stream_result.h`](../ruvia-web/include/ruvia/db_stream_result.h)。查询结果类型见 [`db_result.h`](../ruvia-web/include/ruvia/db_result.h)。

编译门槛：启用 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 中的任一个即定义 `RUVIA_ENABLE_DATABASE`。配置见 [`"ruvia/db_config.h"`](#api-db-config-h)，使用内存缓存或实现自定义存储需单独包含 [`"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。`db_query_result_cache`、`db_executor::query_result_cache()` 与 `db_client` 接受 `db_query_cache_store` 的构造重载随 `RUVIA_ENABLE_DATABASE` 始终可用；`db_client` 直接借用 `redis_executor` 的缓存构造重载需 `RUVIA_ENABLE_REDIS`。

- **池模型**：每个 Worker 每个别名持有固定池，总连接数 = `worker_count * pool_size_per_worker_`；事务、独占连接与流式结果在完成或释放前独占一条连接。
- **共享连接与显式流水线**：普通 `query()` / `execute()` 在同一 Worker 上共享连接（PostgreSQL 管线模式与 MariaDB 多在途语句队列，各自隐式事务；遇独占等待者停止并入以防饥饿）。需要原子提交用 `in_transaction()`，临时表、会话级锁或 `SET` 用 `in_connection()`，不要在共享连接上自行 `BEGIN`。池化执行器、事务与独占连接均可用 `pipeline()` 批量排队并 `flush()`。
- **二进制协议与语句策略**：MariaDB 含参语句（含 `query_stream` 非缓冲参数化流）一律经原生 `MYSQL_STMT` 二进制协议绑定与取回（`db_statement_policy::cached` 首次命中即缓存，`db_statement_policy::unnamed_one_shot` 执行完毕立即 `COM_STMT_CLOSE`），不做客户端 SQL 文本拼接。PostgreSQL 对强类型标量、`BYTEA`、`UUID`、`DATE` 和 `NUMERIC` 采用二进制绑定；文本、超出 `int64_t` 的整数，以及构建器中由 SQL 上下文定型的整数与布尔值不指定参数 OID，交由服务器解析。UTC 时间戳同样不指定 OID，以带 `Z` 的 ISO 文本传入：绑定为 `timestamp` 时保留 UTC 钟面值，绑定为 `timestamptz` 时保留同一瞬间，不受会话时区影响。
- PostgreSQL 的 `cached` 策略按 SQL **及参数 OID 签名**二次命中才 prepare，随后复用，每连接维护代际 LRU；无类型 `NULL` 与原生 `UUID` 等有类型参数不共用准入计数或缓存项。动态高基数 SQL 可选 `unnamed_one_shot`（匿名语句不占连接预处理槽位）。`db_config::statement_policy_` 设置默认策略；用 `db.with_statement_policy(policy).query(...)` 等派生句柄覆盖，不改变原句柄。只有 `db_pipeline` 可在同一批中逐条指定策略。流式查询在 PostgreSQL 上使用匿名语句，在 MariaDB 上支持无参 `mysql_use_result` 与含参非缓冲 `MYSQL_STMT`（>256B 宽列按需拉取，>64 KiB 缓冲用后收缩）。
- **MariaDB 列变更**：预处理查询返回本次执行的列名。结构变更导致旧语句的列名失效时，当前结果仍可读取，下一次调用才重新准备；不会重放本次 SQL。若列数变更导致驱动拒绝当前结果，则返回命令错误，下一次调用重新准备。
- **执行选项**：请求绑定的 `db_executor` 继承请求取消和业务截止时间。`with_options(operation_options)` 可收紧超时或设置用户取消源，规则见 [`operation_options.h`](ruvia-core.md#api-operation-options-h)；语句缓存策略经 `with_statement_policy(db_statement_policy)` 派生。
- **唯一可复制命令面**：`db_executor`、`db_transaction` 与 `db_connection` 均为轻量可复制句柄，共用 `db_command_set<surface_type>` 上的同一套 `const` 成员方法（span、参数包、编译期 `fixed_string` 与 `db_query` 形式）。
- **参数寿命**：每个入口在返回冷任务前校验 SQL 并把参数克隆进语句，实参临时量只需活过调用表达式，不必活到 `co_await`。
- **独占槽位交接**：批处理、流、事务或独占会话在等待连接期间取消或到期，即使槽位已获批也不会发出 SQL。尚未使用的健康连接可交给下一位等待者；已开始 I/O 的操作仍按连接淘汰规则处理。
- **专有入口**：`query_stream`、`in_transaction`（支持内置 Full-Jitter 退避重试）、`in_connection`、`query_result_cache` 仅 `db_executor`；提交、回滚、保存点仅 `db_transaction`。PostgreSQL 专属 `NOTIFY`、咨询锁与服务端游标以自由函数形式定义于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h)（`pg_notify` / `pg_advisory_*` / `pg_*_cursor`）。
- **raw 借用路线**：`db_field::raw_text()`、`raw_bytes()` 与 `as<std::string_view>()` / `try_as<std::string_view>()` 只在所属行存储存活期间有效；需要独立结果时用 `as<std::string>()` / `as<std::vector<std::byte>>()`。ORM 映射入口要求 `db_mapped_value`。
- **按列名与按位置取值**：`row.find(name)` 不抛异常，返回 `db_field_lookup`（`unique_lookup<db_field>`）：缺列报告 `absent`，重名列报告 `repeated` 而不择一，仅 `found` 时 `value_` 按值持有所需的 `db_field`；便捷读取 `row.at(name)` 缺列抛 `std::out_of_range`、重名抛 `std::invalid_argument`；按位置取值用 `row[index]` 或 `row.at(index)`。
- **错误分类**：`db_error` 继承 `std::system_error`，`code()` 为 `std::error_code`，可与 [`backend_error_code`](#api-data-common-h) 或标准中断错误码比较；同时携带结构化 `db_error_kind`（13 类跨方言语义分类）、`driver()`、`vendor_code()`、`sqlstate()`、`server_message()`、`constraint_name()`、`table_name()`、`column_name()`。SQL 执行失败时不将 `server_message_` 拼入 `what()`，避免通用异常日志泄露行数据。文本转换失败抛 `conversion_error`。
- **连接与 TLS 准备**：构造／注册只拥有配置并做纯校验，不读取凭据。`connect()` 的绝对预算与取消范围覆盖 DNS 解析、在绑定 `blocking_pool` 上一次性准备不可变内存 TLS 快照，以及在所属 Worker 循环上的非阻塞原生握手（`PQconnectStartParams`/`PQconnectPoll`、`mysql_real_connect_start`/`mysql_real_connect_cont`）；已启动的不可抢占准备步骤须 join 后才返回超时／取消，过期结果不发布。PostgreSQL 与 MariaDB 统一经由 `native_tls_context_scope` 在原生 OpenSSL `SSL_CTX` 上应用内存 PEM、客户端证书与加密私钥（含口令回调）、TLS 版本/套件策略，以及 `server_name_`（SNI）与主机名校验（含 MariaDB），不落临时凭据文件。
- **租约截止期与事务外部 I/O 红线**：`transaction_timeout_` 覆盖事务（从持有连接、`BEGIN` 之前起至 `commit()` / `rollback()`）与流（`query_stream()` 至读尽或关闭），操作之间的空闲时间也计入；每条语句取自身期限、`command_timeout_` 与租约剩余时间中最早者。语句执行中到期：该语句以 `timeout` 失败并结束事务/流；空闲时到期：立即关闭连接（服务端回滚并释放锁），下一次操作（含 `commit()`）以 `timeout` 失败。到期连接永不归还连接池。**事务回调持有 Worker 本地连接池独占槽位，严禁在事务内等待外部远程网络 I/O（HTTP、Redis、RPC）或重入同一别名的外层池化 `db_executor`**（单连接池下会造成槽位自死锁，高并发下会阻塞整池）。

```cpp
#include "ruvia/db_executor.h"

ruvia::task<void> handler(ruvia::db_executor db, std::int64_t id) {
    auto fast = db.with_options({.timeout_ = std::chrono::milliseconds(200)});

    // 运行期 SQL + 参数包（高基数动态 SQL 可指定 unnamed_one_shot）
    auto rows = co_await fast.with_statement_policy(ruvia::db_statement_policy::unnamed_one_shot)
        .query("SELECT id, name FROM users WHERE id = $1", id);
    for (const auto& row : rows) {
        if (const auto name = row.find("name"); name.status_ == ruvia::unique_lookup_status::found) {
            auto text = name.value_.as<std::string>();
        }
    }

    // 编译期校验占位符数量（$n → PostgreSQL）
    auto active = co_await db.query<"SELECT id FROM users WHERE active = $1 AND score >= $2">(true, 100);

    // 显式批量流水线
    auto batch = co_await db.pipeline()
        .query("SELECT id FROM users WHERE id = $1", id)
        .execute("UPDATE users SET seen = seen + 1 WHERE id = $1", id)
        .flush();

    // 流式读取
    auto stream = co_await db.query_stream("SELECT id FROM events");
    while (auto row = co_await stream.read()) {
        // 使用 *row；字段只借用到下一次 read()/close()
    }
    co_await stream.close();

    // 事务作用域、保存点与内置可重试冲突退避（正常返回自动 commit，异常自动尽力 rollback）
    co_await db.in_transaction([](ruvia::db_transaction& tx) -> ruvia::task<void> {
        co_await tx.execute("UPDATE accounts SET balance = balance - 100 WHERE id = $1", 1);
        co_await tx.savepoint("sp_bonus");
        co_await tx.execute("UPDATE accounts SET balance = balance + 100 WHERE id = $1", 2);
    }, {.isolation_ = ruvia::db_transaction_isolation::repeatable_read, .max_retries_ = 3});
}
```

- **编译期 SQL**：`query<"...">(args...)` / `execute<"...">` / `query_stream<"...">` 在编译期检查占位符数等于实参数、SQL 不含 NUL；`driver` 缺省 `db_driver::unspecified` 时按占位符推断方言（`?` 为 MariaDB，`$n` 为 PostgreSQL，二者混用必须显式指定 `driver`），与连接驱动不符时运行期抛 `std::invalid_argument`。PostgreSQL 重复引用同一 `$n` 绑定同一值，占位符数取最大编号；PostgreSQL 下 `?` 是运算符。
- **流式结果**：PostgreSQL 驱动在 `query_stream()` 阶段即拉取首个 `PGresult`，若 SQL 报错或为不返回结果集的纯 DML（`returns_rows_ == false`），直接在 `query_stream()` 调用上立即报告错误，而不是推迟到首次 `read()`。持续 `read()` 到返回 `std::nullopt` 才算消费完（空结果也需读一次），之后 `close()` 可重复调用。`read` / `close` 的 `operation` 只能收紧本次超时，提供的令牌替换继承令牌；非正超时在调用处抛 `std::invalid_argument`；已停止的令牌抛 `db_error(cancelled)` 且流仍可用；运行中超时或取消关闭连接（中途中断的池连接不复用）并以 `timeout` / `cancelled` 结束流。
- **流的生命周期**：未启动的 `read()` 和 `close()` 不占用连接，也不延长流的生命周期。销毁流后再启动这些任务会抛 `std::logic_error`。已启动的操作须在销毁流之前结束。
- **MariaDB 多结果集**：流式 `CALL` 只支持一个行结果集。若 `read()` 读到末尾或 `close()` 提前结束时发现额外结果集，排空后抛 `std::invalid_argument`，连接仍可复用。未排空、超时或取消的连接不复用。
- **流式写入与缓存**：`db_executor::query_stream` 将写表标签绑定至 `db_stream_result`。读尽、`close()` 或析构时，先释放或关闭数据库池槽位，再使已提交或可能已提交的写入所涉及的缓存失效。准入时已取消或服务端明确拒绝的写入不触发失效。PostgreSQL 的 `RETURNING` 行不代表提交成功；继续 `read()` 才能获知延迟约束错误。提前 `close()` 会断开连接，提交结果未知，仍使缓存失效。
- **事务启动**：若 `BEGIN` 或 `START TRANSACTION` 返回成功，但服务端状态未确认事务可用，`in_transaction()` 抛出 `db_error`（`backend_error_code::protocol_error`），淘汰连接且不调用业务回调。
- **事务与可复制句柄**：`db_executor::in_transaction(...)` 为唯一公开事务入口，底层连接租约由 `in_transaction()` 独占并在回调退出时自动提交或回滚回收（异常连接直接关闭淘汰）；回调收到的 `db_transaction` 为轻量可复制句柄，`tx.with_options(options)` 与 `tx.with_statement_policy(policy)` 直接返回携带收紧选项/新策略的派生 `db_transaction` 副本，均弱引用同一事务租约并在事务结束后自动失效（抛 `std::logic_error`）。语句与完成操作都是惰性的；冷操作可在语句运行时准备，只有“启动重叠操作”抛 `std::logic_error`，且被拒绝的操作不中止已持有事务的语句。
- **PostgreSQL 专属执行扩展**：`NOTIFY`、事务级/会话级咨询锁与服务端游标以自由函数形式定义于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h)（`pg_notify`、`pg_advisory_xact_lock`、`pg_advisory_lock`、`pg_declare_cursor` 等），直接接受 `const db_executor&`、`const db_transaction&` 或 `const db_connection&`（MariaDB 连接上抛 `std::invalid_argument`）。
- **查询结果缓存**：[`db_query_cache_registration`](#api-db-config-h) 可直接接入 [`make_memory_query_cache_store()`](#api-db-query-cache-store-h)、自定义存储或已注册的 Redis 别名（需 `RUVIA_ENABLE_REDIS`）。用 `db.with_cache(options).query(q)` 或 `db.with_cache(options).repository<E>()` 选择池化查询结果缓存，不改变 `db` 和 `q`。同一 Worker 上同键并发未命中只执行一次数据库查询；等待者使用各自的超时和停止令牌。条目超过存储上限时照常返回结果，不写入缓存。普通提交与隐式 DDL 提交均在**释放/关闭数据库连接池槽位之后**再执行缓存失效。读写标签与失效时机见下文 `db_query_result_cache`。

- **SQL 词法跳读（内部实现）**：参数占位符计数与迁移单语句校验共享方言词法跳读，跳过字符串字面量、引号标识符与普通注释（MariaDB 遵循 `NO_BACKSLASH_ESCAPES` 与 `--` 后接空白规则，PostgreSQL 支持双写定界符、`E'...'`、`$$...$$`/`$tag$` 美元引号及嵌套 `/* */` 注释），其中的 `?`、`$1`、`;` 不计为语法。

#### 事务与错误分类

- **可重试错误**：`is_retryable_db_error(error)` 仅在错误码为 `backend_error_code::command_failed` 且错误类别为 `serialization_failure` 或 `deadlock_detected` 时返回 `true`（如 PostgreSQL SQLSTATE `40001`/`40P01`、MariaDB 原生码 `1213` 或 SQLSTATE `40001`）。连接断开或客户端超时即使附带这些诊断码也不重试。锁等待超时与唯一键冲突同样不自动重试。
- **内置事务退避重试与同步校验边界**：`db_executor::in_transaction(...)` 是唯一公开事务入口，通过 [`db_transaction_options`](#api-db-config-h) 的 `max_retries_`（默认 `0` 不重试）、`retry_base_delay_`（默认 `5 ms`）与 `retry_max_delay_`（默认 `200 ms`）内置 Full-Jitter 指数退避重试。在**返回冷任务前**同步校验宿主活跃态以及 `retry_base_delay_` / `retry_max_delay_`（`retry_max_delay_ < retry_base_delay_` 立即同步抛 `std::invalid_argument`）；`isolation_` / `access_mode_` 非法枚举底层值则在协程启动生成 `BEGIN` / `START TRANSACTION` 计划时抛 `std::invalid_argument`。协程入口锁定单一 `operation_deadline`，贯穿 `BEGIN`、业务回调 `fn(tx)`、`COMMIT`、失败 `ROLLBACK` 及冲突重试退避睡眠（退避睡眠受该剩余截止期截断，不超预算盲睡）。每次尝试新开事务并在失败且事务仍活跃时先尽力 `rollback()`。仅当错误满足 `is_retryable_db_error`、未超过 `max_retries_` 且本次尝试未发生已确认或结果不明的提交时，才按 `[0, min(retry_max_delay_, retry_base_delay_ * 2^attempt)]` 随机抖动退避后重跑回调 `fn(tx)`。例如，`tx.commit()` 成功后或驱动检测到 MariaDB 隐式提交后，回调再抛出冲突错误也不会重试。MariaDB 可执行注释、存储过程和动态 SQL 可能在内部提交并重新开启事务；此时即便连接仍处于事务中，也按可能已提交处理，不重放回调，并在释放槽位后失效相关缓存。**回调内严禁执行不可重放的外部副作用、等待外部远程网络 I/O 或重入同数据库别名的外层池化 `db_executor`。**

```cpp
co_await db.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = stop}).in_transaction(
    [](ruvia::db_transaction& tx) -> ruvia::task<void> {
        (void)co_await tx.execute("UPDATE counters SET value = value + 1 WHERE id = 1");
    },
    {.max_retries_ = 3, .retry_base_delay_ = std::chrono::milliseconds(10), .retry_max_delay_ = std::chrono::milliseconds(200)});
```

#### 参数值 `db_value` 与 `db_mapped_value`

**`template <typename t_type> concept db_mapped_value`**：独立于 `db_rows` 拥有文本或字节的映射值类型——原生整数/浮点、`bool`、`std::string`、`std::vector<std::byte>`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`，以及它们的一维 `std::vector` / `model_array`；`std::optional` 包装（含可空数组元素）保持成立；`std::string_view`、`byte_view`、引用与嵌套数组不满足。ORM 映射结果使用此约束。

**`db_value`**：一个 SQL 参数值。文本与字节形态借用源缓冲，直到数据库操作同步克隆参数；读取与存储形态不同的取值函数抛 `std::bad_variant_access`，从不隐式转换。

`db_value::owned` 接管容器或复制视图（空字符指针映射 SQL `NULL`），适合跨表达式存储。命令入口可直接接收右值容器。命名枚举绑定线面名，整数保留符号，有限浮点超出 `double` 范围抛 `std::out_of_range`。

#### 结果转换与流式读取

PostgreSQL 预备语句的二进制 `inet` / `cidr` 结果按服务器格式压缩 IPv6 文本，兼容地址使用点分十进制尾部，前缀长度仍按 IPv6 计算。`TIME` 支持 `00:00:00` 至 `24:00:00`。MariaDB `GEOMETRY` 在普通查询和预备语句中都按二进制读取，保留 SRID 和 WKB。

PostgreSQL 预备语句保留可重新绑定的扩展年份时间戳文本，包括公元前日期和超过四位数的年份。内部类型 `"char"` 使用服务器文本表示，零字节对应空字符串，区别于 SQL `NULL`。

`db_field` 借用行存储。`try_as` 用结果值报告转换失败，`as` 抛 `conversion_error`。`raw_bytes` 也可读取 UUID 的原始 16 字节。

PostgreSQL 的 ISO `DATE` 在 `civil_date` 可表示的年份内返回原生日期，更大的年份保留为文本。`0001-… BC` 对应天文纪年的 `0000` 年。时间戳转换为 `utc_*` 时，无时区时间戳按 UTC 解释；`timestamptz` 的历史偏移可精确到秒，会话显示年份可为 `BC` 或五位年份，只要换算后的 UTC 年份仍在 `0000..9999`。

转换为 `decimal` 时，合法 NUMERIC 超出精度或标度范围报告 `out_of_range`；`NaN` 和不符合十进制语法的文本仍报告 `invalid_format`。

- `try_get` 对越界、缺列、NULL 返回空，重名抛 `std::invalid_argument`，转换失败抛 `conversion_error`。`get_or` 只为空值回退，返回视图时还要保持回退源存活。
- `query_stream()` 即使零行也提供列名，直到流销毁。行借用到下一次 `read()` 或 `close()`；单次读期限含 EOF 与尾部排空。即使首行已缓冲或无需等待网络，活动流的 `read()` / `close()` 也遵守绝对截止时间，超时结束流并淘汰连接。可重复关闭，使用独立期限。移动构造不打断在途读取，未读完析构先断开再还槽。

#### SQL 校验与缓存读

`query_and_count` 要求两条语句均返回行，并在同一截止期内依次执行；池中分别取连接，独占租约共用连接。计数结果须恰好一行，唯一的 `count` 列非空且能转为 `std::uint64_t`。缺列或重名时抛 `conversion_error`，错误码分别为 `missing_column`、`invalid_format`。

编译期校验的诊断：SQL 含 NUL、`?` 与 `$n` 混用而 `driver` 为 `unspecified`、`$0` / 溢出等非法编号、占位符数与实参数不符，均为 `static_assert` 失败；方言与连接驱动不符在运行期抛 `std::invalid_argument`。校验只检查绑定契约，不检查语法或 schema。

普通命令不读结果缓存。未配置缓存时 `with_cache` 抛 `db_error(not_configured)`。使用缓存执行器时，结构化查询含写入 CTE 或显式行锁会抛 `std::invalid_argument`。PostgreSQL 表函数的依赖无法确定，或原始 SQL 片段中的子查询需要行锁时，每次都执行 SQL，不读写缓存条目。`query_and_count` 分别判断命中。

`with_cache` 复制 ID 和标签并校验有效期，继承执行器的作用域、取消、超时和语句策略。

```cpp
ruvia::db_query q;
q.select(ruvia::db_selection::star()).from("users");
auto direct = co_await db.query(q);
auto cached = db.with_cache({.duration_ = std::chrono::seconds(30)});
auto rows = co_await cached.query(q);
auto page = co_await cached.repository<user>().find_and_count({.limit_ = 20});
```

缓存视图不提供原始 SQL、事务、流水线或流式读取入口。`id_` 为空时按 SQL 与参数区分条目；非空时同一别名下的相同 id 按行集、单行、存在性、计数分别缓存，**同一形状不再区分 SQL 和参数**。请勿在不同用户、权限、筛选条件或分页之间复用同一个显式 id。`remove(id)` 一次移除全部形状。

#### 独占租约与保存点

事务的总期限包含命令之间的空闲时间。局部命令的取消令牌与事务的取消令牌同时生效，不能替代外层取消。命令之间收到外层取消时，Worker 关闭物理连接以释放服务端锁，不等待回调返回，也不复用该连接。

- [`db_transaction`](../ruvia-web/include/ruvia/db_transaction.h) 与 [`db_connection`](../ruvia-web/include/ruvia/db_connection.h) 的所有副本都只弱引用租约，回调退出或事务结束后操作抛 `std::logic_error`。`in_connection` 不开启事务，可用临时表、会话锁与 `SET`；退出时一律关闭物理连接再还槽。
- 事务流水线即使没有待发送命令，刷新时也会检查租约和截止期；过期连接不会回到可复用池。
- 保存点入口同步检查事务和名称；空名、NUL、超长或非法字符抛 `std::invalid_argument`。`in_savepoint` 从建立到释放共用截止期，内部查询、流水线和嵌套保存点继承各层截止期与取消令牌。局部失败但外层仍活跃时，按外层预算回滚至保存点并释放；成功可继续外层事务，恢复失败则报告恢复异常、淘汰连接并中止租约。两者都重抛原异常。
- 嵌套 `in_savepoint` 必须从内到外退出。外层回调返回前须等待子命令和子保存点结束；乱序退出会中止事务并淘汰连接，不能继续使用外层事务。
- 保存点恢复成功后，未执行或被数据库拒绝的写入不会触发查询缓存失效。此前已执行的写入仍保留失效记录。
- `COMMIT AND CHAIN` 和 `ROLLBACK AND CHAIN` 都会结束当前事务，新事务不继承旧保存点。即使连接仍处于事务中，也不能用旧保存点恢复。MariaDB 完整回滚会丢弃本事务未提交写入的缓存失效记录，不撤销先前已提交写入的失效。
- MariaDB 的存储过程、动态 SQL 和可执行注释可能在内部结束并重开事务。单条语句和流水线遇到这类无法确认事务连续性的操作后，不再依赖此前的保存点恢复。
- `pipeline()` 创建时继承选项，`flush()` 按入队顺序给结果；空批返回空数组。语句是否返回行须与 `query` / `execute` 匹配。作用域回收时丢弃未提交的命令和参数；过期的流水线即使为空也不能再 `flush()`，不会回退到池。
- 移动 `db_rows` 后，源结果集不再含有行，`empty()` 为 `true`。移动前取得的行和字段视图不能继续使用。

#### 缓存失效

`remove`、`invalidate_tags` 返回前复制输入；空集合仍查取消和期限但不访问存储。标签忽略 ASCII 大小写、去空去重；丢弃冷任务不改缓存。

- **读依赖**：回填前以 `compare_and_set` 校验全局代际和所有依赖标签。依赖包括 `FROM` / `JOIN` 读取的表（含 CTE 定义中的实际表，不含 CTE 别名）和 `db_cache_options::tags_`。例如 PostgreSQL 的 `FROM a AS set, b` 同时依赖 `a` 和 `b`，更新任一表都会使缓存失效。
- **写入与失效（先释槽位再失效）**：所有自动缓存代际失效一律在**释放或关闭数据库池槽位之后**，使用 `db_cache_config::invalidation_timeout_`（默认 `5s`，不因调用方 `stop_token_` 取消而跳过）独立预算执行。单条池化写、池化 `db_pipeline::flush()` 即使因结果形状或转换错误不能交付，也会失效已提交的写入；确定未执行的语句不失效，断连等导致提交结果不明时保守失效，不替换原错误。`clear()` 和无法精确定位写表的失效都会推进全局代际。普通事务在 `commit()` 后（以及 `COMMIT` 遭遇结果未知的 I/O/超时/取消失败时）先释/关槽位再失效，纯回滚不失效；MariaDB 事务内发生隐式 DDL 提交后，即使后续失败或显式 `rollback()`，也在释放/关闭槽位后推进已隐式提交表的代际。
- 若事务租约在 `COMMIT` 发出前已过期，尚未提交的写入不触发缓存失效；提交结果未知时仍保守失效。
- PostgreSQL 自动提交或回滚时，命令结果须与连接返回的事务状态一致。若二者矛盾，框架报告协议错误并淘汰连接，不把未结束的事务归还池中。
- PostgreSQL 事务回调内若直接执行 SQL `COMMIT` 或 `ROLLBACK` 提前结束事务，之后自动提交的写入仍会使对应表的缓存失效，外层 `rollback()` 不会撤销这些写入。
- **写表范围**：可确定写表的结构化 `db_query` 在普通执行、事务和流水线中使用相同的失效范围。例如 PostgreSQL `DELETE FROM target USING source` 只写入 `target`，不会因读取 `source` 而使它的缓存失效。原始 SQL 或含不透明 SQL 片段的查询按 SQL 文本保守判定。MariaDB `ALTER TABLE … EXCHANGE PARTITION … WITH TABLE …` 会使分区表和交换表的缓存同时失效。
- **显式失效**：`remove()`、`invalidate_tags()` 和 `clear()` 的任务在执行时才生效。存储错误不是代际失配，且显式失效始终上报存储错误（不受 `ignore_errors_` 吞没）。

#### `db_client`（`RUVIA_ENABLE_DATABASE`）

`db_client`：绑定到一个 Ruvia Worker 的单池独立客户端，是 Worker 资源 `db(host)` 的独立对应物。

客户端可接入同 Worker 的自定义缓存存储或已启用的 Redis 客户端。`request_stop()` 可跨线程且幂等，`shutdown()` 在绑定 Worker 上等待操作和清理完成。即使 `with_options()` 指定了独立的取消令牌，关闭客户端也会中断事务重试退避，不必等到下一次尝试。

```cpp
ruvia::worker_pool workers({.worker_count_ = 1});
auto worker = workers.worker(0);
ruvia::db_client client(worker, config);
// 在 worker 上运行：
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
auto rows = co_await db.query("SELECT 1");
co_await client.shutdown();
```

<a id="api-db-migration-h"></a>

### 18.2 `db_migration.h`：启动期迁移

源码：[`db_migration.h`](../ruvia-web/include/ruvia/db_migration.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

- **有序迁移**：`db_migrator` 在调用方 Worker 上开一条独立连接（不属于任何池，与 `pool_size_per_worker_` 无关），持后端锁（MariaDB `GET_LOCK`、PostgreSQL 会话级咨询锁）串行化并发部署者，按顺序执行未应用的迁移并记入迁移表（默认 `ruvia_schema_migrations`）。
- **锁作用域**：PostgreSQL 以实际连接的数据库名确定锁键。同一数据库的迁移共用这把锁，即使历史表名不同。
- **单语句与多语句跨方言迁移**：每个 `db_migration` 可通过 `sql_` 指定单条语句，或通过 `statements_` 指定多条按顺序执行的语句（两者互斥；每条均允许尾随 `;` 及方言空白），从而让 `db_schema::compile(id)` 在 PostgreSQL 与 MariaDB 上都产出**相同的单个迁移 `id`**。
- **id**：在 schema 生命周期内标识一次已应用迁移；首尾不得有 ASCII 空白。按迁移表排序规则比较，因此仅 ASCII 字母大小写不同的 id 直接拒绝。
- **原子性**：PostgreSQL 默认把迁移与其记录行放在同一事务（`transactional`，受 `transaction_timeout_` 约束）；`CREATE INDEX CONCURRENTLY`、`VACUUM` 等不能在事务块中的语句用 `unwrapped`。MariaDB 的专用迁移会话启用自动提交；DDL 与记录是独立语句，中断可能留下“已应用未记录”，迁移须可重跑（如 `CREATE TABLE IF NOT EXISTS`）。
- **摘要与只追加校验**：执行前，非空计划须包含全部已应用 id，且不得在它们之前插入新迁移；每个已应用 id 的 SHA-256 摘要必须与计划一致。历史表不记录已应用项的相对顺序，部署者不得重排。空计划只检查历史表结构。摘要列缺失、`NULL`、空或不符时拒绝执行，不从当前源码补记。
- **期限**：`db_config` 的各超时作用于每一步；无 `connect_timeout_` / `command_timeout_` 时，停滞的后端会无限阻塞，除非运行自身的 `operation_options` 限定。超时关闭客户端连接，不等于服务端已取消 SQL；MariaDB 自动提交迁移可能在超时后仍成功却未记录，重试前须核对。
- **会话不可替换**：锁归属会话，迁移器连接中断后不重连，后续迁移以 `db_error(io_error)` 失败；失败时关闭会话使锁释放。
- **生成迁移**：DDL 可由 [`db_schema::compile(id)`](#api-db-schema-h) 生成 `std::vector<db_migration>`。

```cpp
const std::array<ruvia::db_migration, 1> migrations{
    ruvia::db_migration({
        .id_ = "0001_create_users",
        .sql_ = "CREATE TABLE IF NOT EXISTS users (id BIGINT PRIMARY KEY, name TEXT NOT NULL)",
    }),
};
// 宿主线程启动期：
auto report = ruvia::db_migrator::run(config, migrations);
// 或 Worker 内：
// const ruvia::db_migrator migrator(worker, config);
// auto report = co_await migrator.migrate(migrations);
```

`db_migration` 拥有输入，`sql_` 和 `statements_` 二选一。`transactional` 仅 PostgreSQL 把迁移和记录放进同一事务；不能入事务的语句用 `unwrapped`。锁等待须为正，MariaDB 向上取整至秒，PostgreSQL 不接受超过 int32 毫秒。

`migrate` 返回前校验并复制列表，在绑定 Worker 执行。无效 Worker 或 DNS 主机缺阻塞池抛 `std::invalid_argument`。期限含建连，取消或超时关闭专用连接释放锁，保留已提交记录。同步启动入口不得在 Worker 上调用。

<a id="api-db-query-h"></a>

### 18.3 `db_expr.h` / `db_query.h`：跨方言表达式与 SQL AST 构建器

源码：[`db_expr.h`](../ruvia-web/include/ruvia/db_expr.h)、[`db_query.h`](../ruvia-web/include/ruvia/db_query.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

- **同步 AST**：`db_query` 不连接数据库；每个入口在返回前导入 `db_expr` 实参并复制值、标识符与嵌套查询，源对象之后可销毁。`compile(driver, mode)` 是唯一生成 SQL 与分配参数位置的地方。
- **执行**：`auto stmt = query.compile(driver); co_await db.query(stmt.sql(), stmt.params());`。外部项目也可把 `db_statement` 交给自己的驱动，`params()` 元素按 `db_value::type()` 读取。
- **表达式**：`db_expr` 是直接 Query、ORM Builder 与 [`db_schema`](#api-db-schema-h) 共用的唯一表达式工厂；条件为 `db_predicate`（`&&`、`||`、`!` 组合）。`expr.expression(query)` 把表达式绑定为本 Query 的节点句柄 `db_expression`，同一节点（及其绑定值的 `$n`）可在多个子句复用；其他 Query 的句柄会被复制导入。
- **借用选项**：`db_source_options`、`db_cte_options`、`db_window_options`、`db_conflict_columns`、`db_conflict_update`、`db_any_unique_key` 的集合使用 [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h)，用具名 `const std::array`、C 数组或左值容器保存元素；单独保存选项时，数组与文本（包括约束名）须保持有效且内容不变，直到入口同步消费完成。列表参数 `argument_list<T>` 接受花括号列表、span、数组或连续容器（含临时量），入口返回前消费完毕。
- **组合与所有权**：`from` / `join` / `with` / `combine` / `insert_from` 的 `const db_query&` 重载复制输入；`db_query&&` 重载直接接管，实参变为 moved-from（传入自身时按复制）。校验或分配失败不消费源查询、不改变目标；`select` / `group_by` / `returning` / `lock` / `set` 批量替换失败时保留旧子句。
- **集合运算**：连续调用 `combine(db_set_operation::union_all, ...)` 时，简单 `SELECT` 分支直接生成 `A UNION ALL B UNION ALL C`，保留重复行和参数顺序。主查询的排序、分页作用于整个结果；要限制单个分支，请在传给 `combine` 的查询上设置。带局部 `WITH`、排序、分页或行锁的分支、右侧嵌套的集合查询以及混合运算的分组会保留括号。是否使用临时表仍取决于数据库的执行计划。
- **语句类型切换**：`insert_into`、`update`、`delete_from` 仅在 Query 只持有 `WHERE` 与 `WITH` 时切换语句种类，否则抛 `std::invalid_argument`（避免残留 `FROM` 静默扩大目标）；PostgreSQL 的 `UPDATE ... FROM` / `DELETE ... USING` 与表函数来源见 [`"ruvia/db_pg_query.h"`](#api-db-pg-h) 中的 `pg_query`。
- **标识符**：`FROM` / `JOIN` 别名、写入目标别名、CTE 名、锁目标都是不含 `.` 的单个标识符（表名本身可带 schema 限定）。
- **原始 SQL**：`db_expr::raw_sql` 片段是可信语法，值必须经 `value()` 参数传入；`parts.size() == args.size() + 1`。PostgreSQL 绑定模式下片段不得包含 `$1` 式位置参数（抛 `std::invalid_argument`）。
- **PostgreSQL 绑定类型**：绑定值在上下文能定型处（另一操作数、目标列、函数 / 运算符重载、布尔上下文、显式 `cast()`）不带类型；无法定型处（`json_build_object`、`concat`、`array_agg` 等多态参数，两个值的算术运算〔含与 `NULL` 运算〕，一元 `-` / `~`，`IS [NOT] NULL`，只含绑定值的 `GREATEST` 等）按 C++ 类别标注：有符号 `$n::int8`、无符号 `$n::numeric`、`double` `::float8`、`bool` `::bool`、文本 `::text`；整数位运算及 `bit_and`、`bit_or`、`bit_xor` 的裸整数参数缺少定型上下文时使用 `bigint`；仅接受 int4 的内置参数（`left()`、`round(x, n)`、`jsonb -> n`）渲染为 `$n::int4`。`SUM`、`AVG`、`MIN` 和 `MAX` 的数值绑定按 C++ 类别选定重载，SQL 列及显式转换不受影响。
- **上限**：PostgreSQL 绑定模式每个参数节点只编号一次，单语句超过 65535 个参数时 `compile()` 抛 `std::length_error`。直接执行原始 SQL 也受该上限约束，流水线在发送前逐条预检。表达式与子查询嵌套上限 256 层，同一运算符的 `AND` / `OR` 链只算一层。
- **NULL 比较**：`expr == nullptr` / `expr != nullptr` 绑定 `NULL` 值；判空请用 `is_null()` / `is_not_null()`。
- **LIKE 字面量**：`std::string escape_like_pattern(std::string_view input)` 按默认反斜杠规则转义输入中的 `\`、`%`、`_`，不加 SQL 引号或通配符。子串搜索可用 `column.like("%" + escape_like_pattern(keyword) + "%")`，PostgreSQL 不区分大小写匹配可用 `pg_expr::ilike(...)`（[`"ruvia/db_pg_query.h"`](#api-db-pg-h)）。结果仍须作为参数绑定，不拼入 SQL 语句。
- **编译期方言隔离**：`db_expr` 与 `db_query` 仅暴露 PostgreSQL 与 MariaDB 共同支持的可移植子集；PostgreSQL 专有表达式（`ilike` / `regex` / JSONB / 数组 / 具名参数 / `FILTER` / `WITHIN GROUP` / `AT TIME ZONE`）与专有子句（`DISTINCT ON` / `from_function` / `join_function` / `update_from` / `delete_using`）均定义于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h)（`pg_expr` / `pg_query`）。
- **RETURNING**：MariaDB 需 ≥ 10.5 才支持 `INSERT ... RETURNING` 与 `DELETE ... RETURNING`；`UPDATE ... RETURNING` 仅 PostgreSQL。
- **Upsert**：`db_conflict_options` 是 `std::variant<db_do_update, db_do_nothing, db_any_unique_key>`，必须明确选一种动作。PostgreSQL 的 `db_do_update` 必须指定列或约束，`db_do_nothing` 可省略目标且不能携带更新字段。`db_query` 编译到 MariaDB 时只接受 `db_any_unique_key`（`ON DUPLICATE KEY UPDATE`），其中 `db_expr::excluded(col)` 编译为 `VALUES(col)`。

```cpp
#include "ruvia/db_query.h"

using ruvia::db_expr;
ruvia::db_query q;
q.select({"id", "name", db_expr::count().over({}).as("total")})
    .from("users", "u")
    .where(db_expr::table_column("u", "active") == true)
    .and_where(db_expr::table_column("u", "score") >= 100)
    .order_by(db_expr::table_column("u", "id"), ruvia::order_direction::desc)
    .limit(20);
auto stmt = q.compile(ruvia::db_driver::postgresql);
auto rows = co_await db.query(stmt.sql(), stmt.params());

ruvia::db_query ins;
const std::array<ruvia::borrowed_text, 1> target{"email"};
ruvia::db_updates updates;
updates.excluded("name").set("updated_at", db_expr::now());
ins.insert_into("users", {"email", "name"})
    .values({db_expr::value(email), db_expr::value(name)})
    .on_conflict(ruvia::db_do_update{ruvia::db_conflict_columns{target}, {.updates_ = updates}})
    .returning({"id"});
```

#### 构建表达式与写入

- `db_expr` 复制字面量与嵌套查询，导入空表达式、用空条件组合谓词均抛 `std::invalid_argument`。`table_column` 按表、列传参。PostgreSQL 的 `call` 会引用函数名；无 schema 的 `COALESCE`、`NULLIF`、`GREATEST`、`LEAST` 必须改用专用工厂。纯数值绑定的 `CASE` 分支保留数值语义。
- `escape_like_pattern` 转义反斜杠、`%` 和 `_`，不加引号或通配符，结果仍应绑定为参数。PostgreSQL 15+ 允许 `numeric` 小数位大于精度。
- `db_values_builder` 要求非空列名列表、每行等宽。`insert_rows` 按行排列，值数等于列数乘行数，按列名并集补 `DEFAULT`；多行全默认也须至少一个具名列。已有位置行不可更换列列表重解释。批量 `set` 全部准备好才发布，重名取最后一项。
- `has_writes()` 只看当前语句和生效的 CTE、集合运算；含写入 CTE 的集合不能用作只读来源。分页用 [`query_row_count`](#api-data-common-h)，`std::nullopt` 清除。临时链不延长宿主寿命。

#### 处理写入冲突

`db_conflict_target` 是 `std::variant<db_conflict_columns, db_conflict_constraint>`，不能同时指定列和约束：

- `db_conflict_columns{columns, index_predicate}` 使用非空 `borrowed_span<borrowed_text>`；第二个参数是可省略的 `db_predicate`，用于部分唯一索引 `WHERE`。分别由 `columns()` 和 `index_predicate()` 读取。
- `db_conflict_constraint{"users_email_key"}` 使用非空 `borrowed_text`，生成 `ON CONSTRAINT`；`name()` 返回约束名。不接受索引谓词。
- `db_query` 不会推导更新列；更新动作至少要有一列赋值。`db_do_nothing{}`、`db_do_nothing{db_conflict_columns{target}}` 和 `db_do_nothing{db_conflict_constraint{"users_email_key"}}` 分别表示省略目标、按列和按约束忽略冲突。

`db_conflict_update` 和 `db_any_unique_key` 统一用 `updates_` 保留赋值顺序。原先分别提供的插入值列和表达式赋值，改为在同一个 `db_updates` 上调用 `excluded(name)` 和 `set(name, expr)`。前者取同名插入值，后者使用指定表达式。入口拒绝空表达式和重复显式列（包括两种操作混用同一列），抛 `std::invalid_argument`。`updates_` 借用具名 `db_updates` 或 `db_updates::entry` 数组、连续容器；集合、列名和表达式借用的对象在入口返回前须保持有效且不变，不能传临时集合。

MariaDB 的 `db_any_unique_key` 匹配任一唯一键，不接受条件或 `DO NOTHING`；`pg_query` 在编译期排除此分支。

ORM 仓储的 `upsert` / `on_conflict` 也消费 `db_conflict_options`。未调用 `excluded()` 时，ORM 在显式 `set()` 之后按实体列顺序补齐已插入的可更新列，跳过冲突目标列和已显式赋值的列。批量写入时，自动推导的列须在各行一致设置。只要有一个 `excluded()`，就不再补齐默认列；两种模式都会按[生命周期规则](#api-db-repository-h)补充未显式赋值的更新时间和版本。没有可更新列时，PostgreSQL 改为 `DO NOTHING`，但若显式指定 `update_where_` 则抛 `std::invalid_argument`；MariaDB 无可更新列时始终抛 `std::invalid_argument`。

简单列名直接投影该列，具名表达式生成 `expression AS name`。`db_query` 允许无名表达式，ORM 投影必须有名称。

<a id="api-db-schema-h"></a>

### 18.4 `db_schema.h`：跨方言 DDL 构建器

源码：[`db_schema.h`](../ruvia-web/include/ruvia/db_schema.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

- **显式、版本化、跨方言**：`db_schema` 仅承载 PostgreSQL 与 MariaDB 共同支持的显式 DDL，不连接数据库，也不同步运行中应用的 schema；每个操作同步消费表达式。`compile(id)` 产出 [`db_migration`](#api-db-migration-h) 列表交给 `db_migrator`。
- **PostgreSQL 专有 DDL 隔离**：枚举、扩展、物化视图、`CONCURRENTLY` 索引、`DEFERRABLE` / `NOT VALID` 约束、`CASCADE` 删除、`UNLOGGED` 表、`ALTER COLUMN TYPE` / `SET NOT NULL`、PL/pgSQL 过程/函数/触发器、表/库选项、显式表锁及 TimescaleDB 扩展全部隔离于 [`"ruvia/db_pg_schema.h"`](#api-db-pg-h)（`pg_schema` / `pg_procedure` / `pg_timescale`）。
- **批次规则**：PostgreSQL 与 MariaDB 的普通批次均编译为**单个迁移 `id`**（PostgreSQL 合成单条原子 `DO` 块，MariaDB 产出带 `statements_` 的单条多语句迁移），使跨驱动迁移表历史 ID 完全一致；非事务操作必须是批次唯一操作，否则 `compile` 抛 `std::invalid_argument`。`id` 为空抛 `std::invalid_argument`。
- **实体建表**：`create_table<Entity>()` 从实体描述生成列、主键与拥有方外键 / 一对一唯一约束，`create_relation_tables<Entity>()` 生成多对多关系表（实体声明见 [`db_entity.h`](#api-db-entity-h)）。约束名使用去掉 schema 前缀的表名：`<表>_pkey`、`<表>_<关系>_fkey`、`<表>_<关系>_key`；关系表为 `<表>_owner_fkey`、`<表>_inverse_fkey`、`<表>_pkey`。实体列的 `default_expression`、`create_date` / `update_date`（`now()`）、`version`（`1`）、`identity_` 自动成为默认值或标识列；`db_entity_table_options` 可补充默认值、生成列表达式与额外约束（含实体 `enum_name` 列时须为 PostgreSQL 方言）。
- **标识符长度**：自动生成的约束名在超出方言长度限制时缩短并保留区分后缀；显式名称不改写。
- **列类型**：MariaDB 单精度声明为 `FLOAT`，`DECIMAL` 小数位最多 38；PostgreSQL 的 `NUMERIC` 见 [`db_type_definition`](#api-db-query-h)。

```cpp
#include "ruvia/db_schema.h"

ruvia::db_schema schema({.driver_ = ruvia::db_driver::postgresql});
schema.create_table({
    .name_ = "users",
    .columns_ = {
        {.name_ = "id", .type_ = {.data_type_ = ruvia::db_data_type::big_int}, .primary_key_ = true, .identity_ = true},
        {.name_ = "email", .type_ = {.data_type_ = ruvia::db_data_type::text}, .unique_ = true},
    },
    .if_not_exists_ = true,
});
schema.create_index({.name_ = "users_email_idx", .table_ = "users", .keys_ = {{.column_ = "email"}}});
auto migrations = schema.compile("0001_users");
auto report = ruvia::db_migrator::run(config, migrations);
```

`borrowed_text` 字段在调用时同步消费，表列必填且名称唯一。方言表选项不能混用（MariaDB 引擎、字符集和排序规则；PostgreSQL `unlogged`）。含 `enum_name` 列的实体仅能在 PostgreSQL 建表。`execute` 拒绝返回行的语句。

<a id="api-db-pg-h"></a>

### 18.5 PostgreSQL 专有类型、查询、批量写入、通知订阅、ORM 扩展、DDL、PL/pgSQL 与 TimescaleDB

源码：[db_pg_types.h](../ruvia-web/include/ruvia/db_pg_types.h)、[db_pg_query.h](../ruvia-web/include/ruvia/db_pg_query.h)、[db_pg_listener.h](../ruvia-web/include/ruvia/db_pg_listener.h)、[db_pg_schema.h](../ruvia-web/include/ruvia/db_pg_schema.h)、[db_pg_repository.h](../ruvia-web/include/ruvia/db_pg_repository.h)

编译门槛：`RUVIA_ENABLE_POSTGRESQL`（纯 SQL/DDL 生成无需运行时连接；`pg_notify` / `pg_advisory_*` / `pg_*_cursor` / `pg_listen` 运行时要求目标池驱动为 `db_driver::postgresql`）。按职责选择公开头：
- `"ruvia/db_pg_types.h"`：纯同步叶子头（`pg_*` 枚举、`pg_cursor_count`、查询/游标/冲突选项结构）；
- `"ruvia/db_pg_query.h"`：`pg_expr`、`pg_field_reference`（继承 `db_field_reference`） / `pg_column`、`pg_query`、PostgreSQL 执行自由函数（`pg_notify`、`pg_advisory_xact_lock`、`pg_try_advisory_xact_lock`、`pg_advisory_lock`、`pg_try_advisory_lock`、`pg_advisory_unlock`、`pg_advisory_unlock_all`、`pg_declare_cursor`、`pg_fetch_cursor`、`pg_close_cursor`）与 `pg_unnest_batch` / `pg_unnest_insert_options`；批量列须等长，追加失败不留下半列。日期按 PostgreSQL 标量规则编码，支持 BC 和扩展年份，非法日期抛 `std::invalid_argument`；
- `"ruvia/db_pg_listener.h"`：`pg_listener(worker, config)` 与自由函数 `pg_listen(const db_executor& db, operation_options = {})` 持有池外专用连接。按顺序等待 `connect()`、`listen(channel)`、`receive()`，退订用 `unlisten(channel)` / `unlisten_all()`。任务必须在所属 Worker 上启动，同一时刻只能有一个在途操作；
  - `receive()` 返回的 `pg_notification` 包含 `channel_`、`payload_` 和 `backend_pid_`。任意线程调用 `close()`、Worker 停止、能力作用域失效或订阅绑定的令牌取消时，接收返回 `std::nullopt`。订阅与单次接收共用令牌时，取消也按订阅结束处理。
  - 仅取消单次接收或等待通知超时时抛 `db_error`，保留订阅且不消费已排队的通知。传输失败或中断已发送但尚未收完结果的订阅命令会断开连接，须重新连接并订阅。
- `"ruvia/db_pg_schema.h"`：DDL/过程/TimescaleDB 选项结构、`pg_procedure`、`pg_timescale`、`pg_schema`（零 `db_pg_query.h` / `db_executor.h` 依赖）；
- `"ruvia/db_pg_repository.h"`：`pg_query_builder<E>`、`pg_write_query_builder<E>`。

`receive(options)` 返回 `std::optional<pg_notification>`（`channel_`、`payload_`、`backend_pid_`）。关闭或 Worker 停止返回空；取消和过期优先于已排队的通知，不消费它。每次等待读取还受 `read_timeout_` 限制。接收超时或取消抛 `db_error` 并保留订阅；传输故障或已发送、尚未排空的订阅命令中断则断开，须重新连接并订阅。`close()` 幂等，可跨线程调用。析构后先前取得的冷任务不再访问原对象：接收返回空，建连或订阅报告 `backend_error_code::closing`。

#### 方言隔离

- **真编译期隔离**：全部 PostgreSQL 独占能力与跨方言核心（`db_expr` / `db_field_reference` / `db_query` / `db_query_builder` / `db_write_query_builder` / `db_executor` / `db_transaction` / `db_schema`）分离，集中定义于本节四个 PostgreSQL 专有头中，在类型系统层面杜绝 MariaDB 路径误用 PostgreSQL 专有谓词、子句、行锁、物化 CTE、游标或咨询锁。
- **零平行分叉与自由组合**：
  - `pg_expr` 与 `pg_field_reference`（继承 `db_field_reference`，`pg_column(...)`）产出标准 `db_expr` / `db_predicate`，同时具备全部可移植列操作与 PostgreSQL 专属谓词，完整保留实体列编译期类型约束（如数组列 `is_std_vector`/`model_array` 检查）；
  - `pg_query` 包装 `db_query`（支持隐式转为 `const db_query&` 或 `take_query()`）并固定编译至 `db_driver::postgresql`；
  - `pg_query_builder<entity_type>` 与 `pg_write_query_builder<entity_type>` 以零拷贝非拥有适配器借用既有 ORM Builder 左值（右值 `= delete`），无需复制第二套 Builder 状态；
  - PostgreSQL 运行时专有操作（`NOTIFY`、事务级/会话级咨询锁、服务端游标、独立 `LISTEN/NOTIFY` 连接）直接作为接受 `const db_executor&` / `const db_transaction&` / `const db_connection&` 的自由函数暴露（`pg_notify`、`pg_advisory_xact_lock`、`pg_try_advisory_xact_lock`、`pg_advisory_lock`、`pg_try_advisory_lock`、`pg_advisory_unlock`、`pg_advisory_unlock_all`、`pg_declare_cursor`、`pg_fetch_cursor`、`pg_close_cursor`、`pg_listen`），无需包装壳类型；
  - `pg_schema` 包装 `db_schema`，同时暴露可移植 DDL 与全部 PostgreSQL 独占 DDL；`pg_timescale` 以轻量借用视图组合于宿主 `pg_schema`（`schema.timescale()` 仅左值可用，且 `pg_timescale` 构造函数删除右值重载）。
- **PL/pgSQL 事务安全**：`pg_procedure` 结构化构建迁移 `DO` 块或触发器/函数体；`begin_block()` 与 `apply(pg_schema)` 失败时保持原正文与控制栈不变，支持捕获分配失败后重试。

```cpp
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_schema.h"

ruvia::pg_query q;
q.select({"id", ruvia::pg_expr::json_get_text(ruvia::db_expr::column("meta"), "role").as("role")})
    .distinct_on({ruvia::db_expr::column("tenant_id")})
    .from("users")
    .where(ruvia::pg_expr::ilike(ruvia::db_expr::column("email"), "%@example.com"));
auto stmt = q.compile();

ruvia::pg_schema schema;
schema.create_extension("timescaledb", {.if_not_exists_ = true});
schema.create_table({
    .name_ = "metrics",
    .columns_ = {
        {.name_ = "ts", .type_ = {.data_type_ = ruvia::db_data_type::timestamp_tz}},
        {.name_ = "device_id", .type_ = {.data_type_ = ruvia::db_data_type::big_int}},
        {.name_ = "value", .type_ = {.data_type_ = ruvia::db_data_type::double_}},
    },
    .if_not_exists_ = true,
});
schema.timescale().create_hypertable({
    .table_ = "metrics",
    .time_column_ = "ts",
    .chunk_interval_ = ruvia::pg_expr::interval("1 day"),
    .if_not_exists_ = true,
});
auto migrations = schema.compile("0002_metrics");
```

#### PostgreSQL 表达式与查询

- `pg_expr::filter` 不接受空谓词。数组仅含数值或仅含布尔绑定时保留对应类型，均可含 NULL；有定型元素或显式数组转换时由服务器定型。`pg_column` 的数组包含、被包含和重叠谓词要求一维 `std::vector<T>` 列，并携带列的元素类型、长度、精度和小数位。
- `from_function` 更换查询源，空别名沿用根别名，不可与关系装配混用。`distinct_on` 会重写实体限定名。

PostgreSQL 16 起，可通过 `db_expr::aggregate` 调用 `any_value`、`json_agg_strict`、`jsonb_agg_strict`，以及 `json_object_agg` / `jsonb_object_agg` 的 `_strict`、`_unique` 和 `_unique_strict` 变体。直接绑定的实参按值类别定型，无需手写类型转换。

`abs` 保持直接绑定整数的精确值。`ceil`、`ceiling`、`floor`、`round` 和 `trunc` 对直接传入的整数使用 `NUMERIC`。`round(value, scale)`、`trunc(value, scale)` 的 `value` 和 `log(base, value)` 的两个参数均使用 `NUMERIC` 重载，直接传入浮点实参无需手写转换；单参数 `log(value)` 的重载选择不变。

`mod`、`gcd` 和 `lcm` 的直接绑定整数按其类别定型，另一实参须同为直接绑定的整数或 `NULL`；有列或显式类型转换时，仍由 PostgreSQL 根据该类型选择重载。`gcd` 和 `lcm` 需要 PostgreSQL 13 或更新版本。

`power` 和 `pow` 对两个直接传入的整数使用 `NUMERIC` 重载，绑定和内联模式均不经双精度浮点数；显式类型转换和浮点实参仍按 PostgreSQL 的规则选择重载。

`width_bucket(value, lower, upper, count)` 的值与两个边界均为直接传入的整数时，使用 `NUMERIC` 比较，避免在分桶边界附近因浮点舍入落错桶。阈值数组形式和显式数值类型保持原有语义。

`to_char(value, format)` 按直接绑定数值的类别选择 PostgreSQL 数值重载，格式化大整数时不丢失精度；日期、时间戳和区间仍由表达式的 SQL 类型选择重载。

`generate_series(start, stop [, step])` 在所有实参均为直接绑定的整数时按各自类别定型，支持精确的有符号和无符号大整数。已定型的实参（包括显式转换的步长和时间戳）仍由 PostgreSQL 决定重载。

PostgreSQL 15 起，`regexp_replace` 的起始位置和匹配序号可直接绑定整数；第四个实参为文本时，仍按原有 `flags` 重载处理。

#### 专用连接、批量写入和 DDL

`pg_query_builder` 与 `pg_write_query_builder` 是非拥有适配器，最终读取、执行和编译需取回 `builder()`。

所有执行自由函数直接复用传入句柄（`db_executor` / `db_transaction` / `db_connection`）上通过 `with_options(...)` 配置的超时与取消源，并在调用期校验目标驱动为 `db_driver::postgresql`（MariaDB 上抛 `std::invalid_argument`）。

- `pg_notify` 在事务提交时交付；事务咨询锁与会话咨询锁分别用事务和独占连接。`pg_listen(db)` 使用[池外专用连接](../ruvia-web/include/ruvia/db_pg_listener.h)，沿用别名配置与能力作用域。
- `pg_unnest_batch` 按列追加，每列行数相同且非零，失败不留半列。传 PostgreSQL 元素标量名（如 `bigint`），按列顺序绑定生成的数组文本参数。`DO UPDATE` 仅在 `updates_` 为空时自动更新冲突目标列之外的插入列；非空时严格按给定顺序赋值。
- 临时表与 `unlogged` 互斥。`NOT VALID` 约束稍后用 `validate_constraint` 验证。`pg_procedure::body()` 有未闭合控制块时抛 `std::invalid_argument`；删除函数按参数类型匹配。`ALTER DATABASE` 非事务，须独占批次。`timescale()` 视图借用原构建器。

<a id="api-db-config-h"></a>

### 18.6 `db_config.h`：数据库与查询缓存配置叶子头

源码：[`db_config.h`](../ruvia-web/include/ruvia/db_config.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（[`"ruvia/db_executor.h"`](#api-db-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器）。

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `db_driver` | `unspecified`, `mariadb`, `postgresql` | 驱动 / SQL 方言；`unspecified` 用于“按占位符推断”与未指定配置 |
| `db_transaction_isolation` | `default_`, `read_uncommitted`, `read_committed`, `repeatable_read`, `serializable` | 事务隔离级别；`default_` 沿用服务端默认 |
| `db_transaction_access_mode` | `default_`, `read_write`, `read_only` | 事务读写模式 |
| `db_statement_policy` | `cached`, `unnamed_one_shot` | 预处理语句策略：`cached` 维护连接级有界命名语句缓存；`unnamed_one_shot` 走匿名/即时关闭语句，适合高基数动态 SQL |

**`db_transaction_options`**

- `max_retries_`：遇到 `is_retryable_db_error`（`serialization_failure` / `deadlock_detected`）时的最大自动重试次数；`0` 不重试
- `retry_base_delay_`：Full-Jitter 指数退避基数；必须为正（否则 `in_transaction` 在返回冷任务前同步抛 `std::invalid_argument`）
- `retry_max_delay_`：Full-Jitter 指数退避上限；须 `>= retry_base_delay_`

**`db_config`**

- `driver_`：必须选定 `mariadb` 或 `postgresql`
- `port_`：缺省取驱动标准端口 3306 / 5432；显式值先检查再窄化且必须非零。无 `tcp_` 策略（驱动库自行建 socket）。`port_number` 见 [`ip_address.h`](ruvia-http.md#api-ip-address-h)
- `tls_`：出站 TLS 配置，见 [`client_transport_config.h`](#api-client-transport-config-h)；PostgreSQL 与 MariaDB 支持内存 PEM、加密私钥及 `server_name_` / 主机名校验，拒绝 `insecure_skip_verify`
- `pool_size_per_worker_`：启动时打开；强类型保证 `>= 1`（传入 `0` 抛 `std::invalid_argument`）
- `connect_timeout_`：启动时 TLS 凭据准备与全部池连接共用一个建连期限，后续单槽重连单独计时；`std::nullopt` 关闭。整数 chrono 输入向上取整为毫秒并在窄化前饱和（以下各超时同）。`timeout_duration` 见 [`timeout_duration.h`](ruvia-core.md#api-timeout-duration-h)
- `read_timeout_`：单次 socket 可读等待上限（毫秒精度，含独占事务与流），两种驱动均适用
- `write_timeout_`：单次 socket 可写等待上限
- `command_timeout_`：单条语句期限
- `acquire_timeout_`：等待池中空闲连接的期限
- `transaction_timeout_`：单次连接租约（事务 / 流）的整体截止期，语义见 [执行与超时](#api-db-executor-h)；`db_migrator` 对事务型迁移同样适用
- `statement_policy_`：连接池默认预处理语句策略；可由 `with_statement_policy(policy)` 覆盖，`db_pipeline` 还可按命令覆盖

**`db_cache_config`**

- `duration_`：默认缓存时长（必须为正）
- `invalidation_timeout_`：写操作释放数据库连接池槽位后执行远程缓存代际失效的独立超时预算（必须为正）
- `ignore_errors_`：缓存读写错误是否被忽略（取消/关闭与分配失败始终传播）
- `key_prefix_`：键命名空间前缀；缓存层内部以 `(key_prefix_, config.driver_, config.host_, port, config.database_)` 的 SHA-256 摘要派生实际存储前缀，不同驱动、主机、端口或数据库即使共享默认前缀也天然隔离

- `policy_`：缓存策略

`db_query_cache_backend` 是 `std::variant<std::string, std::shared_ptr<db_query_cache_store>>`。字符串必须为非空 Redis 别名；`compile()` 发现该别名未注册就抛 `std::invalid_argument`，不会等到 Worker 建连。借入客户端不能满足此依赖。传入非空[内存或自定义存储](#api-db-query-cache-store-h)则不依赖 Redis。空指针不会回退到默认别名，注册时抛 `std::invalid_argument`。

**`db_cache_options`**（`db_executor::with_cache` 的输入选项）

- `id_`：空时按 SQL 与参数派生键；非空时按 id 存储，`remove(id)` 可整体失效。`borrowed_text` 见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h)
- `duration_`：空取 `db_cache_config::duration_`；显式值必须为正
- `tags_`：额外失效标签（借用切片，拒绝右值临时容器；与 SQL 自动提取的读表标签合并，供 `invalidate_tags()` 与代际 CAS 校验）

缓存注册和别名选择见[宿主安装](#db-host-integration)。

- `query_cache_`：查询结果缓存注册；未启用 Redis 时，开启此项必须在 `backend_` 中提供内存或自定义存储

<a id="api-db-query-cache-store-h"></a>

### 18.7 `db_query_cache_store.h`：可插拔数据库查询缓存存储

源码：[`db_query_cache_store.h`](../ruvia-web/include/ruvia/db_query_cache_store.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`；请显式包含 `"ruvia/db_query_cache_store.h"`。`make_redis_query_cache_store` 另需 `RUVIA_ENABLE_REDIS`。

**进程内查询缓存**：`std::shared_ptr<db_query_cache_store> make_memory_query_cache_store(db_memory_query_cache_options options = {})`。同一实例可由多个 Worker 和客户端并发使用，无 Redis 依赖。不同实例、不同进程之间不传播失效；绕过本存储的写入需要业务侧显式失效，或等待 TTL 到期。

```cpp
#include "ruvia/db_installer.h"
#include "ruvia/db_query_cache_store.h"

// host 为宿主，config 为 db_config。
auto store = ruvia::make_memory_query_cache_store({
    .capacity_ = 8192, .shard_count_ = 16, .max_entry_bytes_ = 256 * 1024});
host.install(ruvia::use_db(ruvia::db_registration_config{
    .config_ = config,
    .query_cache_ = ruvia::db_query_cache_registration{
        .backend_ = store, .policy_ = {.duration_ = std::chrono::seconds(30)}}}));
```

独立客户端可用 `ruvia::db_client client(worker, config, store, policy);`。`db.with_cache(...)` 的普通查询、查询加计数与 ORM 仓储共用相同的读取规则：调用仍返回冷任务，启动后命中内存时同步校验快照，不创建额外的缓存协程。返回的 `db_rows` 共享缓存帧中的文本和二进制数据，淘汰或失效不影响已取得的结果；列信息、单元格描述和 ORM 的拥有型字段仍按需解码。

**`db_memory_query_cache_options`**：四个字段均为 [`positive_size`](ruvia-http.md#api-checked-integer-h)，非正数抛 `std::invalid_argument`。

- `capacity_`：实例可保留的最大条目数，均分至各分片，余数分摊给前面的分片
- `shard_count_`：实际分片数不超过 `capacity_`；各片独立按最近最少使用（LRU）淘汰，热点分片可能先满
- `max_entry_bytes_`：单条编码结果的字节上限（含标签和行元数据）。超过时 `compare_and_set` 返回 `false`，不覆盖已有值
- `max_generation_keys_`：代际映射表的有界键数上限。当新增代际键超出该上限时，将 `floor_epoch_` 整体推进至当前峰值 `+ 1` 并清空代际映射表，在保持单调性的同时使所有旧缓存条目与在途 CAS 失效，杜绝高基数标签/id 导致内存无限增长

内存条目使用单调时钟，读取不续期，到期即未命中并惰性回收；非正 TTL 抛 `std::invalid_argument`。容量不含外部仍持有的快照或行集。常规代际计数不参与 LRU 淘汰，也不被 `clear_prefix` 删除，以免迟到的回填重新匹配旧代数；超出 `max_generation_keys_` 时经上述纪元推进机制安全回收。

**`db_cache_snapshot`**：`value_` 为 `std::shared_ptr<const std::string>`，指向不可变的原始字节；未命中或只查代数时为空指针。`generations_` 为 `std::vector<std::uint64_t>`，与请求代际键一一对应（含重复键，缺席为当前纪元基线）。条目和代数取自同一个原子快照，原始字节的依赖代数仍须与当前值比较。

**`db_cache_generation_expectation`**（传递给 `compare_and_set` 的单条代际期望）：

- `generation_key_`：拥有型代际键名（由缓存层按前缀与表/标签名派生）
- `expected_generation_`：期望当前代际号（缺席视为 `0`）

`class db_query_cache_store`：数据库查询结果缓存的可插拔存储抽象基类（不可拷贝、不可移动）。同步 `get_shared` 以 `std::string_view` / `std::span` 零拷贝借用查询参数；所有异步虚方法统一按值接收拥有型 `std::string` 与 `std::vector`，自定义存储可直接实现为惰性 `co_await` 协程而不会产生悬垂视图。所有缓存写入统一经 `compare_and_set` 完成（不提供无条件覆写的 `set(...)` 入口，根除竞态脏写）。取消、关闭和分配失败始终传播；查询时其他存储错误遵循 `db_cache_config::ignore_errors_`。

同步 `get_shared` 和异步 `get` 使用同一个 `db_cache_snapshot` 契约。两者均可传 `key = std::nullopt` 只读取代际。查询仅在 `get_shared` 返回 `std::nullopt`（不支持同步读取）时调用 `get`，未命中或条目过期不会触发二次读取。回填时用本次快照的代际执行 CAS；拿不到有效代际时不回填。内置 Redis 存储在一次原子脚本中逐键 `GET` 条目和所有代际，非字符串类型报错，不视为键缺失。写入前按包含代际的完整回复估算 `max_reply_bytes_`。

- `backend_name`：标识后端类型（`"memory"`、`"redis"` 或默认 `"custom"`）
- `get_shared`：同步快照，不进行远程 I/O；默认返回 `std::nullopt`。支持的存储在未命中时仍返回包含代际的快照
- `get`：任务启动时读取快照；未命中时 `value_` 为空指针，代际仍有效
- `remove`：删除指定缓存键
- `remove_many`：批量删除多个缓存键。内存存储逐键检查取消和超时，已删除的键不会回滚。
- `clear_prefix`：按字面前缀删除缓存条目。Redis 存储在每次扫描和删除后检查取消和超时，整个操作共用一个时限；失败不撤销已完成的删除。
- `accepts_entry_size`：判断存储能否安全写入并连同 `generation_count` 个代际读回 `size` 字节条目，返回 `false` 时跳过写入但不使查询失败
- `compare_and_set`：唯一的缓存写入虚方法：仅当全部 `expected_generations` 与存储当前代际号一致时原子写入；失配返回 `false`
- `make_redis_query_cache_store`：仅 `RUVIA_ENABLE_REDIS`：创建内置 Redis 查询缓存存储，借用所属 Worker 上的 `redis`。批量递增前先检查所有代际值及重复键的累计增量，避免遇到无效值或整数溢出时只更新部分标签。默认持久模式（`std::nullopt`）在递增时清除遗留 TTL，Redis ACL 需允许 `PERSIST`。仅在明确需要不活跃标签过期时才传入显式 `generation_ttl`。

<a id="db-orm"></a>

## 19. 关系型 ORM

示例：[`sql_orm.cpp`](../examples/sql_orm.cpp)。

<a id="api-db-entity-h"></a>

### 19.1 `db_entity.h`：统一 `RUVIA_MODEL` SQL 实体、关系、投影与字段引用

源码：[`db_entity.h`](../ruvia-web/include/ruvia/db_entity.h)

- **单一 `RUVIA_MODEL` 统一模型体系**：SQL 实体与 SQL 投影不再拥有独立宏或独立基类，全部直接由 [`RUVIA_MODEL`](#api-model-schema-h)（`model_base`）声明。带 `RUVIA_DB_TABLE("table")` 且所有字段满足 SQL 列契约的 `RUVIA_MODEL` 满足 `db_entity<E>`；任意全部字段满足 SQL 列契约的 `RUVIA_MODEL` 满足 `db_projection<P>`。同一类型可直接用于 HTTP JSON/Form 序列化、跨模型投影/补丁（[`"ruvia/model_json.h"`](#api-model-json-h)）与 SQL ORM，无需维护平行 DTO。
- **字段状态与统一谓词 `is_present`**：所有列继承 `model_base` 的三态语义（未出现 / `null` / 有值）与字段级脏位图追踪：用 `is_present<"f">()` 判断是否被水合或显式赋值（含显式 `null`），用 `is_null<"f">()` / `has_value<"f">()` / `get<"f">()` / `try_get<"f">()` / `get_or<"f">(fallback)` / `take<"f">()` / `try_take<"f">()` 读取；关系通过 `model_base` 模型级扩展槽挂载，共享同一套统一访问器及 `ensure<"rel">()` / `set_null<"rel">()` / `reset<"rel">()`。
- **声明即约束**：`valid_db_column_options<T>(options)` 与 `db_entity` / `db_projection` 概念在编译期拦截非法列选项组合；特别地，**`RUVIA_DB_DELETED_AT` 必须与 `RUVIA_NULLABLE` 成对声明**（`(!options.delete_date_ || options.nullable_)`），不再隐式改写可空标志。
- **映射值与数组支持**：列类型受 [`db_mapped_value`](#api-db-executor-h) 与 `model_schema` 约束：原生整数/浮点、`bool`、`std::string`、`std::vector<std::byte>`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM` 及一维 `model_array<T>` / `model_array<std::optional<T>>`（以及 `std::vector<T>` / `std::vector<std::optional<T>>`，支持含空元素的 PostgreSQL 数组列）。顶层字段禁止写 `std::optional<T>`，可空列一律使用 `RUVIA_NULLABLE`。
- **只移不拷与显式克隆**：`RUVIA_MODEL` 实体与投影禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`（同步克隆脏位图与已加载关系子树）；集合结果为 [`model_array<E>`](#api-model-containers-h)。同一投影 `P` 可以通过 `db_rows::for_each_borrowed<P>` 同步读取，回调中的 `db_projection_view<P>` 不能移动或克隆。
- **自由辅助函数**：使用 `ruvia::db_table_name<E>()`、`ruvia::db_column<E, "col">(alias = {})`、`ruvia::db_relation<E, "a.b">()` 与 PostgreSQL 扩展 `ruvia::pg_column<E, "col">(alias = {})`（取代旧式成员静态方法），零侵入扩展任意 `RUVIA_MODEL`。

```cpp
#include "ruvia/db_pg_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/model_containers.h"

struct employee;

RUVIA_MODEL(department,
    RUVIA_DB_TABLE("departments"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_DB_ONE_TO_MANY(employees, employee, department));

RUVIA_MODEL(employee,
    RUVIA_DB_TABLE("employees"),
    RUVIA_OPTIONAL_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_DB_IDENTITY),
    RUVIA_REQUIRED_FIELD(department_id, std::int64_t),
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_OPTIONAL_FIELD(notes, std::string, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::optional<std::string>>),
    RUVIA_OPTIONAL_FIELD(deleted_at, ruvia::utc_microseconds, RUVIA_DB_DELETED_AT, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(revision, std::int32_t, RUVIA_DB_VERSION, RUVIA_DB_DEFAULT("1")),
    RUVIA_DB_MANY_TO_ONE(department, department, RUVIA_DB_JOIN_COLUMN(department_id, id)));

// 任意列合法的 RUVIA_MODEL 即可作为 SQL 投影（无需 RUVIA_DB_TABLE）
RUVIA_MODEL(employee_summary,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(label, std::string));

employee e;
e.set<"department_id">(1).set<"name">("Ada").set_null<"notes">();

auto where = ruvia::db_column<employee, "department_id">() == 1
    && ruvia::db_column<employee, "name">().like("A%")
    && ruvia::pg_column<employee, "tags">().array_contains({"oncall"});
auto bump = ruvia::db_column<employee, "revision">().increment(1); // db_assignment，不修改任何对象
auto order = ruvia::db_column<employee, "id">().desc(ruvia::db_nulls_order::last);
constexpr auto rel = ruvia::db_relation<employee, "department">();  // 编译期校验的关系路径引用
constexpr auto tbl = ruvia::db_table_name<employee>();              // "employees"
```

- **宏参数与结尾**：字段名、关系名、`RUVIA_DB_JOIN_COLUMN` 的两列名与 `RUVIA_DB_ONE_TO_MANY` / `RUVIA_DB_INVERSE` 的反向关系名都写裸标识符；表名（`RUVIA_DB_TABLE`、`RUVIA_DB_JOIN_TABLE`）与自定义列名（`RUVIA_DB_COLUMN("col_name")`）写字符串字面量，表名可带 schema 前缀（如 `"app.users"`）。`RUVIA_MODEL(...)` 调用处统一写尾随 `;`。
- **关系方向（直接作为 `RUVIA_MODEL` 模型级选项书写）**：
  - 多对一（拥有方）：`RUVIA_DB_MANY_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(local_fk, target_pk), ...)`，可列多个连接列构成复合外键。
  - 一对多（反向方）：`RUVIA_DB_ONE_TO_MANY(field, Target, inverse_field)`，`inverse_field` 必须是 `Target` 上指回本实体的拥有方多对一关系。
  - 一对一：拥有方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(...)...)`（或一个 `RUVIA_DB_JOIN_COLUMNS(...)`）；反向方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_INVERSE(owner_field))`，`owner_field` 须为拥有方一对一。
  - 多对多：拥有方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_JOIN_TABLE("join_table", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(owner_fk, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(target_fk, id))))`；反向方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_INVERSE(owner_field))`。
- **关系值访问与构造**：关系槽由 `model_base` 扩展槽统一承载，既可由预加载（[`"ruvia/db_repository.h"`](#api-db-repository-h) 的 `preload<>()` / `preload(db_relation<E, "a.b">())` / `preload({...})` Select-IN 批预加载或 `*_join_and_select` 单查询 JOIN 装配）填充，也可通过 `e.ensure<"rel">()`、`e.set_null<"rel">()`（to-one）、`e.get<"rel">()`、`e.try_get<"rel">()`、`e.is_present<"rel">()`、`e.is_null<"rel">()`、`e.has_value<"rel">()`、`std::move(e).take<"rel">()`、`std::move(e).try_take<"rel">()` 与 `e.reset<"rel">()` 访问与构造；`get<"rel">()` 对 to-one 返回只读目标实体引用，对集合返回 `const model_array<Target>&`，未加载时抛 `std::logic_error`。
- **生命周期列**：每个实体至多一个 `RUVIA_DB_CREATED_AT`、`RUVIA_DB_UPDATED_AT`、`RUVIA_DB_DELETED_AT`、`RUVIA_DB_VERSION` 列。`RUVIA_DB_CREATED_AT` 只选择 Schema 默认值；`RUVIA_DB_UPDATED_AT` 写 `now()`、`RUVIA_DB_VERSION` 加 1 由 Repository 生成的 `UPDATE` 与冲突更新统一盖章（同语句显式赋值该列时以显式值为准）；**`RUVIA_DB_DELETED_AT` 启用软删除过滤与 `soft_delete` / `restore`，且必须在字段上同时声明 `RUVIA_NULLABLE`**（否则编译期校验失败）。
- **计算列与只读列**：`RUVIA_DB_GENERATED(db_generated_type::stored / virtual_ [, "expr"])` 与 `RUVIA_READ_ONLY` 列不进入 ORM 生成的 `INSERT` / `UPDATE`（亦被 [`apply_patch`](#api-model-json-h) 自动跳过），字段引用上的 `set` / `increment` 等写入成员对它们编译失败；计算列值经 `RETURNING` 回填。`RUVIA_DB_IDENTITY`（自增标识）列仍可写：未赋值时 `INSERT` 不写该列，由数据库生成。

#### 列选项与类型推断

| 宏 | 展开类型 | 作用域与约束说明 |
| --- | --- | --- |
| `RUVIA_DB_TABLE("table")` | `db_table_option<fixed_string{"table"}>` | 模型级：将 `RUVIA_MODEL` 绑定至 SQL 表（非空，可含 schema 前缀）；同一模型最多声明一次 |
| `RUVIA_DB_COLUMN("name")` | `db_column_name_option<fixed_string{"name"}>` | 字段级：显式覆盖该字段映射的 SQL 列名（非空；未设置时默认沿用字段名）；每字段最多声明一次 |
| `RUVIA_PK` | `field_primary_key`（定义于 [`data_common.h`](#api-data-common-h)） | 字段级：主键成员；不能 `RUVIA_NULLABLE`，不能与 `RUVIA_DB_DELETED_AT` 同用 |
| `RUVIA_NULLABLE` | `field_nullable`（定义于 `model_schema.h`） | 字段级：允许 SQL `NULL`，启用 `set_null<"f">()` |
| `RUVIA_READ_ONLY` | `field_read_only`（定义于 `model_schema.h`） | 字段级：只读列，不参与写入与 `apply_patch`；不能与 `RUVIA_DB_IDENTITY` 或计算列同用 |
| `RUVIA_RAW_JSON` | `field_raw_json`（定义于 `model_schema.h`） | 字段级：字符串字段按原始 JSON 值嵌入序列化 |
| `RUVIA_DB_IDENTITY` | `db_column_identity_option` | 字段级：数据库自增标识；要求非数组非空整数列；与计算列、`RUVIA_READ_ONLY` 互斥 |
| `RUVIA_DB_CREATED_AT` | `db_column_create_date_option` | 字段级：创建时间列（仅选择 Schema 默认值） |
| `RUVIA_DB_UPDATED_AT` | `db_column_update_date_option` | 字段级：更新时间列，ORM 更新时写 `now()`；须可写 |
| `RUVIA_DB_DELETED_AT` | `db_column_delete_date_option` | 字段级：软删除列，**必须同时声明 `RUVIA_NULLABLE`**；须可写，不能为主键 |
| `RUVIA_DB_VERSION` | `db_column_version_option` | 字段级：乐观锁版本列，ORM 更新时加 1；要求非数组非空整数列且可写 |
| `RUVIA_DB_TYPE(t)` | `db_column_data_type_option<t>` | 字段级：显式 SQL [`db_data_type`](#api-db-query-h)；未指定时按 C++ 类型推断 |
| `RUVIA_DB_LENGTH(n)` | `db_column_length_option<n>` | 字段级：类型长度（如 `varchar(n)`） |
| `RUVIA_DB_PRECISION(p[, s])` | `db_column_precision_option<p[, s]>` | 字段级：数值精度与可选小数位 |
| `RUVIA_DB_ENUM("name")` | `db_column_enum_option<fixed_string{"name"}>` | 字段级：数据库枚举类型名；仅可与未显式指定或 `array` 类型同用 |
| `RUVIA_DB_DEFAULT("expr")` | `db_column_default_option<fixed_string{"expr"}>` | 字段级：Schema 默认值 SQL 表达式文本 |
| `RUVIA_DB_GENERATED(kind [, "expr"])` | `db_column_generated_option<kind [, fixed_string{"expr"}]>` | 字段级：计算列（`db_generated_type::stored` / `virtual_`），可选直接附带生成列表达式文本，不可写且跳过 `apply_patch` |

**组合规则**（经公开编译期谓词 `valid_db_column_options<t_type>(options)` 校验）：`identity_` 与计算列互斥；`read_only_` 不与 `identity_` / 计算列同用；`enum_name_` 只配 `inferred` / `array`；`identity_`、`version_` 要求非空整数；主键非空且非 `delete_date_`；**`delete_date_` 要求 `nullable_ == true`**；每列至多一个生命周期角色；每实体 `create_date_`、`update_date_`、`delete_date_`、`version_` 各至多一列；`update_date_` / `delete_date_` / `version_` 列必须可写。

**类型推断映射**：`bool` → `boolean`；`std::int8_t` / `std::uint8_t` / `std::int16_t` → `small_int`；`std::uint16_t` / `std::int32_t` → `integer`；`std::uint32_t` / `std::int64_t` → `big_int`；`std::uint64_t` / `decimal` → `numeric`；`float` → `real`；`double` → `double_`；`std::string` / `RUVIA_ENUM` → `text`；`std::vector<std::byte>` → `bytea`；`uuid` → `uuid`；`civil_date` → `date`；`utc_seconds` / `utc_milliseconds` / `utc_microseconds` → `timestamp_tz`；`model_array<T>` / `std::vector<T>` → `array`；其他类型保持 `inferred`。

#### 关联校验

预加载或生成 Schema 时检查关系：
- 一对多的反向关系必须是目标实体上指回源实体的拥有方多对一；反向一对一须指向拥有方一对一；反向多对多须指向带 `db_join_table` 的拥有方多对多，且目标实体为源实体。
- 直接关系的连接列非空，本侧与被引用列名各自不重复，且分别是源、目标实体的列。
- 中间表两侧列组均非空、各自唯一、两组间中间表列名互不相同，被引用列分别存在于源与目标实体。
- 关系预加载要求根实体及路径上每个目标实体都声明主键，否则抛 `std::invalid_argument`。

`db_column` 按实体和字段名在编译期检查列。可移植列用于投影、谓词和赋值；数组谓词用 [`pg_column`](#api-db-pg-h)。可空列才能赋 `nullptr`；`db_relation<E, "a.b">()` 的每一段都须是有效关系。

<a id="api-db-entity-codec-h"></a>

### 19.2 `db_entity_codec.h`：独立字段与行映射

源码：[`db_entity_codec.h`](../ruvia-web/include/ruvia/db_entity_codec.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

- **不依赖 Repository**：把直接查询或流式查询得到的 `db_field` / `db_row` / `db_rows`（见 [`"ruvia/db_result.h"`](#api-db-executor-h)）映射为拥有型值、实体或投影。
- **保留结果或就地消费**：`decode_db_*` 拥有文本与数组元素，解码结果可脱离原 `db_rows` 存活；只需在回调中读取时，用 `db_rows::for_each_borrowed` 直接借用结果中的文本。
- **形状规则**：`decode_db_rows` 和 `for_each_borrowed` 都先校验结果列，再处理行。即使零行，映射类型声明的每一列也必须存在且唯一；允许乱序，忽略额外列。需要子集时声明普通 `RUVIA_MODEL`（满足 `db_projection`）。结果列名恰好按声明顺序排列时直接按位置映射。
- **错误**：缺列 `conversion_error::missing_column`；需要映射的列重名 `invalid_format`；非空列遇 `NULL` `unexpected_null`；数值越界 `out_of_range`；语法错误 `invalid_format`（见 [`"ruvia/data_common.h"`](#api-data-common-h)）。
- **PostgreSQL 数组**：接受一维数组文本及可选的 `[upper]=` 或 `[lower:upper]=` 前缀；保留元素顺序、丢弃下界。边界允许正负号，声明的长度先受实际文本长度约束再预留容量。忽略 `=` 和元素周围的语法空白，保留引号内、转义及元素内部的空白。解码 `bytea` 元素的十六进制形式时，允许在完整字节之间放置空白，不允许拆分一对十六进制数字。未引用、未转义的 `NULL`（不区分大小写）只允许映射到 `std::optional` 元素（如 `model_array<std::optional<T>>`）；多维或畸形文本抛 `conversion_error(invalid_format)`。

```cpp
auto raw = co_await db.query("SELECT id, label FROM employees");
auto rows = ruvia::decode_db_rows<employee_summary>(raw);        // model_array<employee_summary>
auto first_id = ruvia::decode_db_field<std::int64_t>(raw.front()[0]);  // 按位置：SELECT 的第一列

auto stream = co_await db.query_stream("SELECT id, label FROM employees");
while (auto row = co_await stream.read()) {
    auto item = ruvia::decode_db_row<employee_summary>(*row);   // 每行读取后立即解码
}
```

#### 函数

- `decode_db_field`：解码单字段：标量、`std::string`、`std::vector<std::byte>`、一维数组；`value_type` 为 `std::optional<T>` 时 SQL `NULL` 得 `std::nullopt`，否则抛 `conversion_error(unexpected_null)`。SQL 空数组不是 `NULL`
- `decode_db_row`：映射一行为实体或投影；可空列 `NULL` 置 null 态，非空列 `NULL` 抛 `unexpected_null`；关系成员保持未加载，解码完成后自动调用 `clear_dirty()` 保持干净基态
- `decode_db_rows`：批量映射，按结果集绑定一次列名。零行且列校验通过时返回空 `model_array`
- `decode_db_rows`：右值便捷重载：直接转调 `decode_db_rows<entity_type>(std::as_const(rows))` 批量映射（接受临时 `db_rows` 右值；若对左值调用 `std::move(rows)` 传入，**不会移空或提前释放调用方左值 `db_rows`**）

#### 同步借用投影

```cpp
#include "ruvia/db_entity_codec.h"
#include "ruvia/decimal_text.h"

RUVIA_MODEL(user_csv,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(uuid, std::string),
    RUVIA_REQUIRED_FIELD(speed_limit, std::uint32_t),
    RUVIA_OPTIONAL_FIELD(device_limit, std::uint16_t, RUVIA_NULLABLE));

// 在协程中；uuid 是只含标准 UUID 字符的文本列。
auto rows = co_await users.query_builder().select({"uuid", "id", "speed_limit", "device_limit"}).get_raw_many();
// 直接 co_await db.query(...) 得到的 db_rows 也适用。
std::string csv;
rows.for_each_borrowed<user_csv>([&csv](const ruvia::db_projection_view<user_csv>& user) {
    ruvia::append_decimal(csv, user.get<"id">());
    csv.push_back(',');
    csv.append(user.get<"uuid">());
    csv.push_back(',');
    ruvia::append_decimal(csv, user.get<"speed_limit">());
    csv.push_back(',');
    if (const auto* limit = user.try_get<"device_limit">()) {
        ruvia::append_decimal(csv, *limit);
    }
    csv.push_back('\n');
});
```

- **借用范围**：只在 `db_rows` 左值上调用；从开始遍历到返回或抛异常，调用方和回调都不得移动、修改或销毁结果集。每次回调收到栈上只读投影的 `const&`；投影及其字段引用、指针仅当次有效。按值取出的 `std::string_view` 与对应 `db_field::raw_text()` 共用地址，不能超过原结果存储寿命。回调必须返回 `void`，不接受返回 `task` 的协程；需要异步保留时改用拥有型投影。
- **列与取值**：每次遍历只绑定一次列名，空结果也校验列；允许乱序，忽略未声明列。缺列报 `missing_column`，映射列同名多次报 `invalid_format`。`get<"x">()` 要求非空；可空列可用 `is_null` / `has_value` 判断，或用 `try_get` 在 `NULL` 时取 `nullptr`。空文本是有值的零长度视图。
- **类型**：复用普通 `RUVIA_MODEL` 投影，`std::string` 列在视图中自动变为 `std::string_view`；标准整数、`bool`、`float`、`double`、`uuid`、`decimal`、日期、时间戳和 `RUVIA_ENUM` 保持原类型。数组和字节列不适用。文本只借用已有切片；原生数值、二进制 UUID 等没有 `raw_text()` 的字段不能借为 `std::string_view`（`invalid_format`），可在 SQL 中显式转成文本。标量沿用 `db_field::as<T>()` 的转换与范围检查。结果集本身仍是缓冲查询。
- **停止与错误**：非空列收到 `NULL`、类型不匹配或越界时抛 `conversion_error`，不对出错行调用回调；回调异常原样传播。两者都立即停止，之前写入的内容不回滚。需要独立结果时以同一个 `user_csv` 调用 `get_many<user_csv>()` 或 `decode_db_rows<user_csv>(rows)`，不要把 `db_projection_view<user_csv>` 传给拥有型入口。

<a id="api-db-repository-h"></a>

### 19.3 `db_relations.h` / `db_repository.h`：关联预加载、Repository 与读写 Builder

源码：[`db_relations.h`](../ruvia-web/include/ruvia/db_relations.h)、[`db_repository.h`](../ruvia-web/include/ruvia/db_repository.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`；查询结果缓存（`db.with_cache(options).repository<E>()`）支持[进程内或自定义存储](#api-db-query-cache-store-h)，使用 Redis 后端需 `RUVIA_ENABLE_REDIS`，配置见 [`"ruvia/db_config.h"`](#api-db-config-h)。

- **分页**：`repo.page(page_number, page_size, options)` 以 1 起算，覆盖 `options` 的偏移和行数。页码或页大小为零、偏移乘法溢出均抛 `std::invalid_argument`。`db_page<E>` 含 `model_array<E> items_`、`total_`、`page_`、`page_size_`，可调用 `total_pages()`、`has_next()`、`has_prev()`。与 `find_and_count` 一样，返回的冷任务绑定执行器的 Worker 和能力作用域。

- **单一统一仓储与读 Builder 类型**：`db_repository<E>` 与 `db_query_builder<E>` 仅按实体类型参数化（不再携带第二 `executor_type` 模板参数），统一接受 `db_executor`、`db_cached_executor`、`db_transaction` 或 `db_connection` 构造，使业务服务函数可以直接接收 `db_repository<E>` 而不被调用方是否在事务或缓存视图内绑定。在缓存视图 `db.with_cache(...).repository<E>()` 上发起写操作（或非普通池化执行器上调用 `stream()`）时在运行期同步抛 `std::logic_error`。`E` 须满足 `db_entity`（带 `RUVIA_DB_TABLE` 的 `RUVIA_MODEL`）。
- **执行目标生命周期**：事务/连接仓储与 Builder 弱引用底层连接租约，不延长租约；租约结束后发起命令抛 `std::logic_error`。子查询只组合 SQL，不继承来源 Builder 的缓存策略；写入仍按提交结果失效缓存。
- **冷任务**：所有执行入口返回 [`task<T>`](ruvia-core.md#api-task-h)。返回前编译主查询及计数查询、拥有参数并固定关系计划。Select-IN 子查询在取得上一级连接键后按批生成，不使用根查询的结果缓存。
- **软删除**：实体满足 `db_soft_deletable_entity<entity_type>`（有 `RUVIA_DB_DELETED_AT` 列）时，`find*` / `count` / `exists` 与读 Builder 的执行入口自动追加 `delete_date IS NULL`，且 `left_join_and_select` / `inner_join_and_select` 关联目标若带 `delete_date_` 列也会在 `JOIN ... ON` 中自动追加 `<alias>.<delete_date> IS NULL`；`with_deleted_` / `with_deleted(db_soft_delete_filter::include_deleted)`（无论在 `*_join_and_select` 前后调用）统一关闭该过滤。读 Builder 作为子查询、`exists`、`join`、`combine`、`with(name, qb)` CTE 来源（含 `db_query_builder`、`db_write_query_builder`、`pg_query_builder`、`pg_write_query_builder`），或写 Builder（及 [`pg_write_query_builder`](#api-db-pg-h)）的 `update_from` / `delete_using` / `insert_from` 来源时均自动带软删除过滤（读 Builder 不暴露绕过过滤的裸 `query()`）。
- **编译期方言隔离**：`db_query_builder` 与 `db_write_query_builder` 仅暴露双后端可移植子句；PostgreSQL 专有子句（`from_function` / `join_function` / `distinct_on` / `update_from` / `delete_using` / `FULL JOIN` / `MATERIALIZED` CTE 等）通过轻量非拥有适配器 `pg_query_builder` / `pg_write_query_builder`（[`"ruvia/db_pg_repository.h"`](#api-db-pg-h)）提供。
- **脏追踪增量更新与显式冲突 Upsert**：解码出的实体自动 `clear_dirty()`；`repo.update(entity)` 按全部主键生成仅含已变脏可写非键列的增量 `UPDATE`（无脏列时直接短路返 `0` 不访问数据库），`update(predicate, changes)` 与 `update_builder().set(changes)` 同样只写入 `changes` 中变脏的可写列。`upsert(...)` 更新时显式选择列目标、PostgreSQL 约束或 MariaDB `db_any_unique_key`。仅 `db_do_nothing` 可省略目标。
- **两套关联预加载路线**：关联查询统一使用读 Builder。`preload<"rel">()` / `preload(ruvia::db_relation<E, "a.b">())` / `preload({...})` 采用 **Select-IN 批预加载**（将 `with(...)` 留给 SQL CTE，主查询无 JOIN 行膨胀，每级关联按连接键以最多 500 键分块 `IN` 批查并递归支持嵌套路径与 `with_deleted(...)`）；需要单条 SQL 关联过滤或单往返时仍可使用 `left_join_and_select` / `inner_join_and_select`（按主查询 JOIN 装配）。
- **生命周期盖章**：`update_builder()` 创建即写入 `update_date_ = now()` 与 `version_ = version_ + 1`；之后对同列 `set` 覆盖盖章。`update(entity)`（存在脏列时）、`update(predicate, ...)`、`soft_delete`、`restore` 沿用此规则；`upsert()` 与 `on_conflict()` 的 `DO UPDATE` 仅在至少更新一个其他列时盖章，`db_do_nothing` 不盖章；直接 `db_query` 不盖章。
- **写安全**：`UPDATE` / `DELETE` 必须有非空条件，否则执行或借出视图时抛 `std::invalid_argument`。
- **借用参数**：`db_find_options` 的 `borrowed_span` 字段及其元素文本均为借用，入口同步复制；独立保存 options 时数组与文本 owner 必须存活到入口返回。
- **Builder 只可移动构造**：读写 Builder 不可拷贝、不可赋值；写 Builder 的 `query()` 只能在左值上调用，借出的 `const db_query&` 是零拷贝视图，不延长 Builder 寿命。

```cpp
auto repo = ruvia::db(c).repository<employee>();

// 普通查询使用仓储快捷入口；关联预加载、分页与总数在同一个 Builder 上组合。
auto first = co_await repo.find_by_id(7);
auto [page, total] = co_await repo.query_builder()
    .preload<"department">()
    .where(ruvia::db_column<employee, "department_id">() == 1)
    .order_by(ruvia::db_column<employee, "id">())
    .limit(20)
    .get_many_and_count();

// 写入：INSERT / 脏字段增量 UPDATE / 显式冲突目标 Upsert
employee e;
e.set<"department_id">(1).set<"name">("Ada").set<"tags">(ruvia::model_array<std::optional<std::string>>{});
auto saved = (co_await repo.insert_builder(e).returning(ruvia::db_selection::star()).get_first()).value(); // 解码后为干净态
saved.set<"name">("Ada L.");                                                                               // 仅 name 列变脏
co_await repo.update(saved);                                                                               // 仅 UPDATE name + 生命周期盖章
co_await repo.upsert(e, "id", {.skip_update_if_no_values_changed_ = true});

// 写 Builder + RETURNING 映射到投影
auto w = repo.update_builder();
w.set(ruvia::db_column<employee, "name">().set("X"))
    .where(ruvia::db_column<employee, "id">() == 7)
    .returning({{"id"}, ruvia::db_column<employee, "name">().as("label")});
auto changed = co_await w.get_first<employee_summary>();
```

- **CTE 组合**：写 Builder 的 `query()` 或读 Builder 本身可直接作为外层 `with()` 的来源，消费者在返回前克隆输入；DTO 映射（`get_many<P>()` / `get_first<P>()`）要求显式投影且不能带关系预加载。
- **关系路径与互斥规则**：`preload<>()` / `preload(db_relation_reference...)` / `preload(argument_list<std::string_view>)` 与 `*_join_and_select` 均接受点分路径（`"department.employees"`）。Select-IN 批预加载不改写主查询 `FROM`/`JOIN` 与分页行数，可与显式 `select()` 共用（须包含关联键与主键列）；`*_join_and_select` 与显式 `select()` 互斥（抛 `std::invalid_argument`），且路径首段若同时是关系名又是根别名或已加载关系的别名时抛 `std::invalid_argument`，同一路径以不同别名、连接种类或附加条件重复加载被拒绝。两类关系预加载均与子查询、`combine`、写入 CTE 互斥（抛 `std::invalid_argument`）。
- **关系解码错误**：映射列缺失 `missing_column`，投影名重复 `invalid_format`，根主键或复合主键部分为 `NULL` `unexpected_null`，to-one 返回多个目标或单实体查询返回多个根 `unexpected_row_count`。
- **部分与通配投影**：`select()` / `returning()` 按结果列名映射。只选部分列时，未选择的字段保持 unset；含 `db_selection::star(...)` 时，通配未返回的字段保持 unset，额外列留在 raw rows。映射类型中声明的具名项是必需列。`get_many` / `get_first` 即使零行也检查必需列缺失和映射列重名，校验通过才返回空 `model_array` / `std::nullopt`。

#### 查询与预加载的边界

- `*_join_and_select` 要求非空别名，不可与显式投影并用。`preload` 的运行时路径列表整批生效，错误路径不登记有效前缀。含写入 CTE 时禁止预加载与 `get_many_and_count`。
- `get_first` 和 `get_scalar` 保留偏移及 `LIMIT 0`，否则至多取一行；无行或标量为 NULL 时返回空。`get_scalars` 遇 NULL 或缺列抛 `conversion_error`。计数忽略排序、锁和分页，JOIN 装配按根主键去重。

#### 插入、更新与返回行

- 批量插入按首次出现顺序合并可写列；未设置补 `DEFAULT`，显式 null 写 `NULL`。空批或非法批次不改既有 SQL。`insert_from` 目标须可写，非通配投影需列数一致。
- `remove` 和 `update(entity)` 要求主键完整且非空。后者还要求所有版本列有值并参与条件；版本不符影响零行，版本列由框架递增。按条件更新时若既无脏列也无盖章列，或传空赋值列表，抛 `std::invalid_argument`。软删设删除时间，恢复写 NULL。
- 读取写入结果前须调用 `returning`，空列表代表全部实体列。MariaDB 要求 10.5+，`UPDATE ... RETURNING` 仅 PostgreSQL。

<a id="db-redis"></a>

## 20. Redis、RediSearch ORM 与 Redis Session

<a id="api-redis-executor-h"></a>

### 20.1 Redis 执行 API：命令表、批处理、执行器、独立客户端与宿主绑定

源码：[redis_pipeline.h](../ruvia-web/include/ruvia/redis_pipeline.h)、[redis_executor.h](../ruvia-web/include/ruvia/redis_executor.h)、[redis_client.h](../ruvia-web/include/ruvia/redis_client.h)、[redis_installer.h](../ruvia-web/include/ruvia/redis_installer.h)

示例：[`redis_core.cpp`](../examples/redis_core.cpp)。

- **两层连接池与共享自动流水线**：每个 worker 每个别名维护 `pool_size_per_worker_` 条常规连接（同 Worker 并发普通命令在符合条件时经有界自动流水线共享池化连接、FIFO 派发回复并静默吸收中间取消成员的孤儿回复；显式 `pipeline()`、`multi()` `MULTI/EXEC` 批次与 `in_watched_transaction()` 乐观锁事务各自独占一条常规池连接租约）与 `blocking_pool_size_per_worker_` 条按需建连的阻塞连接；阻塞命令只走阻塞池，不占用常规连接。
- **唯一命令表**：类型化命令只声明于 `redis_command_set<surface_type>`；`redis_executor` 与 `redis_watch_session` 继承后逐条 `co_await` 并解码，`redis_pipeline` / `redis_transaction` 与 `redis_watch_queue` 继承后入队并返回自身。
- **执行器专有**：`command<T>`（原始命令与无中间树直通流式解码，另亦提供于 `redis_watch_session`）、`in_watched_transaction`、`blpop`、`brpop`、`xread`、`xread_group`、`pipeline`、`multi`、`subscription`、`repository`、`with_options`、`worker` 只在 `redis_executor` 上；阻塞读与订阅不进入批处理。
- **参数所有权**：每个命令入口在返回前把全部参数编码进操作或批处理自有存储；`std::string_view` / span 只需活过调用本身。
- **发送存储**：单条预编码命令（含订阅命令）直接移交连接写缓冲；写出完成后按水位回收。
- **结果自有**：类型化结果使用标准字符串与容器，独立于句柄、客户端与回复缓冲；唯一例外是 `redis_pubsub_event` 的文本，借用订阅的当前回复。
- **能力作用域**：`redis_executor`、`redis_pipeline`、`redis_transaction`、`redis_watch_session`、`redis_subscription`、`redis_repository` 都是绑定 worker 与专属操作作用域的能力；作用域结束后再使用（含对逃逸冷任务 `co_await`）确定性抛 `std::logic_error`。

**注册与获取句柄**

```cpp
#include "ruvia/app.h"
#include "ruvia/redis_installer.h"

ruvia::redis_config config{
    .host_ = "127.0.0.1",
    .port_ = 6379,
    .blocking_pool_size_per_worker_ = 2,
};
auto& app = ruvia::app();
app.install(ruvia::use_redis(ruvia::redis_registration_config{.config_ = config}));                    // 别名 "default"
app.install(ruvia::use_redis(ruvia::redis_registration_config{.alias_ = "cache", .config_ = config})); // 命名别名

// 处理函数内：
auto value = co_await ruvia::redis(c).get("user:42");                 // std::optional<std::string>
auto hits = co_await ruvia::redis(c, "cache").incr("hits");           // std::int64_t
co_await ruvia::redis(c).with_options({.timeout_ = std::chrono::seconds(2)}).ping();
```

- **取句柄**：`ruvia::redis(host)` / `ruvia::redis(host, alias)` 接受任意 [`worker_services_access`](#api-worker-services-h) 宿主（`context`、`upgraded_context`、`request_stream`、`web_worker_context`、`worker_capability_runtime`）；别名未注册抛 `redis_error(not_configured)`。
- **请求绑定**：每个操作都继承请求取消和业务截止时间，包括阻塞池命令。`with_options()` 的超时只能收紧，空令牌继承，提供的令牌只替换用户取消源；累积多个来源用 [`linked_operation_options`](ruvia-core.md#api-operation-options-h)。
- **复用句柄**：每次 `redis()` 调用登记一个能力；一串命令应复用同一句柄。
- **回复类型**：`PING message`、`SCRIPT LOAD` 只接受批量字符串，`TYPE` 只接受简单字符串；`INFO` 也支持 RESP3 的逐字字符串。命令返回错误与回复类型不符分别按 `command_failed` 和 `protocol_error` 处理。

**有界等待规则**

| 场景 | 要求 | 违例 |
| --- | --- | --- |
| `redis_block_wait::indefinitely()`（`blpop` / `brpop` / `xread` / `xread_group`） | 句柄的 `operation_options` 有有限 `timeout_` 或可停止的 `stop_token_`（请求句柄自带请求取消） | 调用处抛 `std::invalid_argument` |
| 原始 `command()` 中的阻塞命令（`BLPOP`、`BRPOP`、`BRPOPLPUSH`、`BLMOVE`、`BLMPOP`、`BZMPOP`、`BZPOPMIN`、`BZPOPMAX`、含 `BLOCK` 的 `XREAD` / `XREADGROUP`） | 同上；自动走阻塞池 | 同上 |
| `subscription()` | 同上 | 同上 |
| pipeline 中的 `WAIT` / `WAITAOF` | 继承的选项有 `timeout_` 或可停止令牌 | 同上 |
| 有限阻塞等待 | 回复期限 = Redis 等待时长 + 1 秒宽限，自命令写出时起算；取池槽（`acquire_timeout_`）与懒建连（`connect_timeout_`）不消耗该窗口；阻塞池不继承 `command_timeout_` | — |

阻塞命令、含屏障的流水线和订阅读取在冷任务启动时也检查等待边界。若等待只依赖取消令牌，须保持取消源存活到操作结束；若启动前最后一个取消源已销毁且未请求取消，等待又没有独立期限，`co_await` 抛 `std::invalid_argument`。

**原始命令的拒绝规则**

- **连接状态命令**：`AUTH`、`EXEC`、`QUIT`、`SYNC`、`HELLO`、`MULTI`、`PSYNC`、`RESET`、`WATCH`、`ASKING`、`CLIENT`、`SELECT`、`DISCARD`、`MONITOR`、`UNWATCH`、`READONLY`、`REPLCONF`、`READWRITE`、`SUBSCRIBE`、`PSUBSCRIBE`、`SSUBSCRIBE`、`UNSUBSCRIBE`、`PUNSUBSCRIBE`、`SUNSUBSCRIBE` 同步抛 `std::invalid_argument`（大小写不敏感）。
- **单次屏障**：`redis_executor::command("WAIT", …)` / `command("WAITAOF", …)` 同步抛 `std::invalid_argument`——单次租约没有可依赖的前序写入历史。
- **XREAD / XREADGROUP 语法**：`STREAMS` 之前只接受 `COUNT n`、`MAXCOUNT n`、`MAXSIZE n`、`BLOCK ms`，以及仅 `XREADGROUP` 的 `GROUP g c`、`CLAIM min-idle-time`（Redis 8.4+）与 `NOACK`；其他选项、缺参数或 `STREAMS` 后键/ID 数不成对同步抛 `std::invalid_argument`，不会被猜测为非阻塞命令。依据 [XREADGROUP](https://redis.io/docs/latest/commands/xreadgroup/)。
- **批处理中的阻塞命令**：任何阻塞命令进入 pipeline / transaction 均同步抛 `std::invalid_argument`。
- **空命令**：空参数列表或空命令名抛 `std::invalid_argument`。

**批处理与写入屏障**

```cpp
auto batch = ruvia::redis(c).with_options({
    .timeout_ = std::chrono::seconds(2),
    .stop_token_ = c.stop_token(),
}).pipeline();
batch.set("session:42", "value").command("WAIT", "1", "1000");
const auto replies = co_await std::move(batch).exec();
for (const auto& reply : replies) {
    if (reply.is_error()) {
        throw ruvia::redis_error(ruvia::backend_error_code::command_failed, reply.error());
    }
}
if (replies[1].integer() < 1) {
    throw std::runtime_error("未达到要求的副本确认数量");
}
```

- **链式与具名**：临时 batch 可直接 `co_await redis.pipeline().set("k", "v").get("k").exec()`；具名 batch 用 `co_await std::move(batch).exec()`。
- **exec 语义**：`exec() &&` 同步消费 builder 后返回冷任务，任务独立拥有全部命令。移动或消费后，源批次的 `size()` 为零，`empty()` 为 `true`。结果按入队顺序为原始 `redis_value`，每个元素与执行器上同名命令解码前的回复一致。
- **pipeline 驱动**：仅在链接两个不同且可停止的取消源时保留包装协程；其他情况直接进入连接池任务。
- **pipeline 错误**：整批共用普通池一次租约与同一连接；命令级错误回复保留在对应 `redis_value`（`kind_type::error_reply`），其余回复照常读取。
- **回复边界**：共享流水线已收齐当前批次的回复后，若缓冲区仍有不属于任何在途命令的输入，立即淘汰连接，不把它交给下一批命令。`WATCH` 成功回复后若发现多余输入，也会淘汰连接，不调用事务回调。
- **transaction 错误**：`MULTI` / 排队 / `EXEC` 阶段的错误回复抛 `redis_error(command_failed)`。普通事务与 WATCH 事务的排队错误都按用户命令从 0 编号，不计 `MULTI`。`EXEC` 返回数组时，执行期错误仍以 `kind_type::error_reply` 元素出现。
- **冲突与协议错误**：只有符合协商协议的 `EXEC` 空回复才表示 `WATCH` 冲突。比如 RESP2 用空值数组 `*-1` 表示冲突；空值字符串 `$-1` 是协议错误，客户端淘汰连接，不重试事务回调。
- **屏障范围**：`WAIT` / `WAITAOF` 只保护同一 pipeline 中位于其前的写入，不保护此前独立调用的写入；`WAITAOF` 写作 `.command("WAITAOF", "1", "1", "1000")`，检查返回数组的本地与副本 fsync 计数。
- **屏障超时**：整批继承 `operation_options` 的总超时与取消；普通池 `command_timeout_` 仍约束整批写出与全部回复，不因屏障停用或逐条重启；Redis 参数里的 `0` 只表示服务端无限等待，不绕过客户端限制。
- **屏障结果**：服务端超时仍返回计数（可能小于目标），不抛超时；先检查写入回复，再检查计数。
- **事务内屏障**：`redis_transaction` 拒绝 `WAIT` / `WAITAOF`（Redis 在 `MULTI` 内不阻塞等待）。
- **一致性边界**：`WAIT` / `WAITAOF` 提升持久性，不使 Redis 成为强一致存储；参见 [WAIT](https://redis.io/docs/latest/commands/wait/)、[WAITAOF](https://redis.io/docs/latest/commands/waitaof/)。
- **失败处理**：超时、取消、传输或协议失败关闭该连接并释放租约，残留回复不交给后续操作；已完成写入不回滚。

**`command<T>()` / `eval_script<T>()` 直通流式解码与乐观锁事务 `in_watched_transaction`**

```cpp
// 跳过中间 redis_value 树，直接从 RESP 流解包为强类型容器或标量
auto score_map = co_await ruvia::redis(c).command<std::unordered_map<std::string, double>>(
    "ZRANGE", "leaderboard", "0", "9", "WITHSCORES");

// WATCH + 读后判条件 + MULTI ... EXEC 乐观锁事务（支持冲突自动重试、显式 exec/exec_as/exec_each/discard）
auto updated = co_await ruvia::redis(c).in_watched_transaction("wallet:42",
    [](ruvia::redis_watch_session& tx) -> ruvia::task<std::int64_t> {
        const auto raw = co_await tx.get("wallet:42");
        const auto next = (raw ? std::stoll(*raw) : 0) + 10;
        tx.queue().set("wallet:42", std::to_string(next));
        co_return next;
    },
    {.max_retries_ = 3, .retry_delay_ = std::chrono::milliseconds(5)});
```

- **直通流式解码**：`command<T>(...)` 与 `eval_script<T>(...)` 在显式指定 `T != redis_value`（满足公开概念 `redis_direct_unpackable<T>`：`void`、拥有型 `text_scalar`、`std::pair`、`redis_key_value`、`redis_scored_value`、`std::vector`、关联映射及顶层 `std::optional`）时，直接从 RESP 线流逐 token 解码到目标类型，不分配中间 `redis_value` 树；遇到服务端错误回复抛 `redis_error(command_failed)`，回复形状不符（或非 `std::optional` 遇到 `nil`）抛 `redis_error(protocol_error)`，**标量文本格式非法、整数/浮点溢出目标类型范围或布尔整数非 `0`/`1` 抛 `conversion_error`（`invalid_format` / `out_of_range`）**；浮点直通解包（`command<float/double>()` 及其容器元素）支持 `"inf"`、`"+inf"`、`"-inf"`、`"nan"`。
- **独占连接归还**：单命令、流水线、`MULTI` 和 `WATCH` 在释放独占槽位前检查连接。若已检测到对端半关闭或仍有未消费的输入，立即断连，不等下一次借用。
- **乐观锁事务**：`in_watched_transaction(keys, fn, options = {})` 在返回冷任务前同步拒绝空 `keys` 和负的 `retry_delay_`（`std::invalid_argument`）。会话命令不得包含连接状态控制命令、阻塞命令或 `WAIT`/`WAITAOF`，违例抛 `std::invalid_argument`。
  - 每次尝试独占一条常规池连接，建立独立子 `capability_scope`，先发 `WATCH <keys...>`，再运行 `fn(tx)`。`tx.get(...)` / `tx.command<T>(...)` 在该连接上即时执行，同会话并发启动多条在途命令抛 `std::logic_error`。回调退出时先 `tx.invalidate()` 再 `co_await scope.close_and_join()`；之后启动逃逸的冷任务会抛 `std::logic_error`。
  - `co_await tx.exec()` / `exec_as<...>()` / `exec_each<T>()` 以 `MULTI ... EXEC` 提交并取得各条回复（冲突返回 `std::nullopt`）。`co_await tx.discard()` 清空队列并发送 `UNWATCH`，放弃提交且不重试，返回 `false`/`std::nullopt`。若回调正常返回且未调用 `exec*()` 或 `discard()`，则自动提交 `tx.queue()`；空队列只发 `UNWATCH`。成功时无返回值版返回 `true`，有返回值版返回 `std::optional<R>`。
  - 仅 `EXEC` 因监视键冲突返回 `nil` 时重试，最多 `max_retries_` 次，不含首次尝试。`retry_delay_` 默认 `5ms`，零表示立即重试。第 `n` 次重试（从 1 起）先释放池槽位，再从 `[0, min(retry_delay_ × 2^(n−1), max(200ms, retry_delay_))]` 随机选取等待时间。重试耗尽后，`task<void>` 回调返回 `false`，`task<R>` 回调返回 `std::nullopt`。
  - 显式 `exec*()` 或 `discard()` 返回后，直到回调及已启动的会话操作全部结束，取消和截止时间仍然生效。此时取消或超时会淘汰连接，但不会回滚已执行的写入。
  - 回调或执行抛异常时，仅在 `WATCH` 已激活且连接仍干净空闲时尝试发 `UNWATCH` 回收连接。一旦 `UNWATCH` 失败、超时、取消、I/O 异常或连接已污染，**立即断连淘汰后再释放池槽位**并重抛原异常。

**阻塞读与 Streams**

```cpp
auto redis = ruvia::redis(c).with_options({.timeout_ = std::chrono::seconds(2)});
auto popped = co_await redis.blpop("jobs", ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(500)));
if (popped) { /* popped->key(), popped->value() */ }

const std::array<ruvia::redis_stream_read_view, 1> streams{{{"events", ">"}}};
auto batches = co_await redis.xread_group("workers", "consumer-1", streams, {
    .count_ = 10,
    .block_ = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(500)),
});
if (batches) {
    for (const auto& stream : *batches) {
        for (const auto& entry : stream.entries()) {
            co_await redis.command("XACK", stream.stream(), "workers", entry.id());
        }
    }
}
```

- **Streams 写入与管理**：`xread`、`xread_group` 提供类型化读取；`XADD`、`XGROUP`、`XACK` 等写入与管理命令经原始 `command()` 发送。
- **读取选项**：未设 `block_` 时走常规池；设置后发送 `BLOCK` 并走阻塞池。`std::nullopt` 表示服务端 nil。

**独立客户端**

```cpp
ruvia::redis_client client(worker, config);   // 同步校验并拥有配置，不发起 I/O
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto redis = client.executor();               // 复用该句柄执行一串命令
co_await redis.set("k", "v");
client.request_stop();
co_await client.shutdown();
```

- **建连预算**：`connect(options)` 在调用处拥有选项，返回 lazy、单次启动、worker 亲和的任务；相对预算从被等待时开始，覆盖全部常规连接的 DNS、凭据／默认 CA 准备、TCP/TLS、`AUTH`、`HELLO`（若配置 `protocol_version_`）与 `SELECT`；配置超时仍生效。构造／注册不读取凭据；成功后复用不可变 TLS 快照，已启动准备须 join 后才返回超时／取消，详见 [11.1](#api-client-transport-config-h)。
- **就绪前置**：`executor()` 须在绑定事件循环上、`connect()` 完成后调用，否则抛 `std::logic_error`。
- **默认取消**：`executor()` 返回的句柄不带操作选项，但以客户端生命周期令牌作为默认取消，因此无限阻塞与订阅无需额外令牌；`with_options()` 提供的令牌会替换它，客户端关闭仍独立取消全部池与订阅，并中断 `WATCH` 冲突后的重试等待。
- **停止与回收**：`request_stop()` 立即、非阻塞、线程安全，socket I/O 只在绑定循环上执行；在绑定循环上 `co_await shutdown()` 取消并等待全部已启动操作与能力作用域退休。
- **结果寿命**：命令结果可跨客户端退休与销毁保存；`redis_pubsub_event` 文本除外。
- **借给路由与测试**：`target.install(ruvia::bind_client(client, alias))`（见 [4.5](#api-worker-capability-h)）把同 Worker 的独立客户端按别名借给独立 [`router`](#api-router-h) 或 [`test_app`](#api-test-app-h)；客户端须活过全部相关请求。

**建连握手顺序、ACL `nopass`、凭据擦除与错误脱敏**：每条新连接固定按 **`TCP 建连` $\rightarrow$ `可选 TLS 握手（无 ALPN）` $\rightarrow$ `AUTH` $\rightarrow$ `HELLO 2/3` $\rightarrow$ `SELECT`** 顺序完成握手：
1. 只要 `username_` 或 `password_` **任一非空**即发送 `AUTH`：`username_` 为空发 `AUTH <password>`；`username_` 非空（**含 `password_` 为空的 ACL `nopass` 用户**）发 `AUTH <username> <password>`，绝不静默退回 `default` 用户，并确保开启保护或 ACL 的 Redis 6+ 服务端不会以 `NOAUTH` 拒绝后续 `HELLO`。序列化后的认证请求在写出完毕（含异常栈展开）后立即经 **`OPENSSL_cleanse` 清零擦除发送缓冲中的凭据明文**；
2. 配置了 `redis_config::protocol_version_`（构造/注册期同步校验属于 `{resp2, resp3}`，非法枚举底层值立即抛 `std::invalid_argument`）时，在 `AUTH` 之后发送 `HELLO 2` 或 `HELLO 3`。前者要求键值交替的数组，后者要求映射；唯一的 `proto` 必须是与请求版本一致的整数。未设置时不发送 `HELLO`（保持与不支持 `HELLO` 命令的服务端兼容）；
3. `database_ != 0` 时发送 `SELECT <database_>`。
`AUTH`、`HELLO`、`SELECT` 任一步收到服务端错误回复时，**统一脱敏为固定消息 `"Redis connection setup command was rejected"`** 并抛 `redis_error(backend_error_code::connect_failed)`（不泄露服务端原始认证/ACL 错误详情）；收到非预期回复形状抛 `redis_error(backend_error_code::protocol_error)`；握手期传输层 `io_error` 统一归一为 `backend_error_code::connect_failed`，且任何握手失败均立即关闭底层连接。

**错误模型**

| `redis_error::code()`（`std::error_code` 比较值） | 典型来源 |
| --- | --- |
| `backend_error_code::not_configured` | 按别名取句柄时该别名未注册 |
| `backend_error_code::connect_failed` | DNS、TCP/TLS 建连、`HELLO`、`AUTH` 或 `SELECT` 失败 |
| `backend_error_code::io_error` | 传输失败；服务端关闭订阅连接 |
| `backend_error_code::protocol_error` | 回复类型或形状与命令不符；字符串数组中出现 nil；畸形推送；ORM 存储数据不一致 |
| `backend_error_code::command_failed` | 类型化命令或 `command<T>()`（`T != redis_value`）收到错误回复；事务排队/`EXEC` 阶段错误；订阅命令被拒；ORM 脚本错误 |
| `std::errc::timed_out` | 建连、取池槽、`command_timeout_`、操作超时、阻塞回复期限、订阅探活无应答 |
| `std::errc::operation_canceled` | 操作或订阅读取被 `stop_token` 取消 |
| `backend_error_code::closing` | 池、客户端或订阅正在关闭 |

- **原始回复不抛**：默认 `redis_executor::command()`、`eval_script()`（返回 `redis_value`）、`eval`、`eval_sha` 与 batch `exec()` 把服务端错误保留为 `kind_type::error_reply` 的 `redis_value`，由调用方检查；显式指定 `command<T>()` / `eval_script<T>()`（`T != redis_value`）时服务端错误直接抛 `redis_error(command_failed)`。
- **参数误用**：各命令条目标注的参数误用（空键/字段列表、非正 TTL、NaN 分数、非法枚举值）在调用处同步抛 `std::invalid_argument`。

#### 选择命令执行方式

`redis_executor` 返回拥有参数的冷任务。`redis_watch_session` 在独占连接上立即执行，`queue()` 才加入事务；两者仅接受可变左值。`redis_pipeline` / `redis_transaction` 可链式入队，继承创建时的执行选项。

- **batch 回复**：batch 上不解码；`exec()` 结果中对应元素是该命令的原始 `redis_value`。
- **结果为 `void`**：执行器与乐观锁事务返回 `task<void>`，`OK` / `PONG` 以外的状态回复抛 `redis_error(command_failed)`。
- **类型化解码失败**：错误回复抛 `redis_error(command_failed)`；种类或形状不符、字符串数组中出现 nil、布尔回复不是 `0`/`1` 抛 `redis_error(protocol_error)`。可空字符串只接受 bulk string 或 nil，后者用空 `std::optional` 表示；状态回复不作为字符串数据返回。

- 多键、多成员和字段列表不能为空，传可变参数或具名容器转 `span`，不接受 `mget({...})` 等花括号列表。临时字符串在返回前复制。`mset` / `hset` 奇数个配对参数编译失败；`MGET`、`HMGET` 保持输入位置，缺项为空。`MGET`、`HMGET` 和 `SCRIPT EXISTS` 的类型化解码要求每个参数（含重复项）各对应一个有序回复元素，数量不符抛 `redis_error(protocol_error)`。
- `expire` / `pexpire` 要求正时长，分别向上取整至秒 / 毫秒，`expire_at` 用毫秒绝对时间。`redis_incr_with_expire` 仅在无有效过期时间时设 TTL，返回精确有符号 64 位整数。`ZADD` 拒绝 NaN，无穷编码为 `+inf` / `-inf`，`ZCOUNT` 用闭区间。

#### 批量执行与 WATCH

- `exec` 按入队顺序返回原始回复。`exec_as` / `exec_each` 分别解码异构元组和同构数组；`void` 映射 `std::monostate`，`redis_value` 保留原始槽位。数量或类型不符同步抛 `std::invalid_argument`，原批次不变。
- 只有流水线支持 `WAIT`、`WAITAOF` 与 `eval_script`。后者在入队位置直接发 `EVAL`，不依赖缓存，也不在批末补发；错误留在原槽位。

- **消费后不可用**：`exec()` / `exec_as()` / `exec_each()` 成功消费之后（或能力过期后）再追加命令或再次执行抛 `std::logic_error`。

WATCH 回调正常返回且未显式提交或丢弃时自动提交。WATCH 冲突时会话 `exec*` 返回 `std::nullopt`。`discard` 清空队列并发送 `UNWATCH`，外层返回 `false`，不重试。回调退出时，外层先等待已启动的会话操作结束，再决定是否需要清理以及连接能否复用。

`BLPOP` / `BRPOP` 拒绝空键列表，等待超时返回空。`XREAD` 要求非空流列表和非空 ID，`XREADGROUP` 还要求非空组名与消费者名。

<a id="api-redis-value-h"></a>

### 20.2 `redis_value.h`：Redis 同步值、命令选项、脚本与错误叶子头

源码：[`redis_value.h`](../ruvia-web/include/ruvia/redis_value.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，不引入 `task.h`、`worker_ref.h`、`capability_scope.h`、`stop_token.h` 或 `redis_executor.h`；[`"ruvia/redis_executor.h"`](#api-redis-executor-h)、[`"ruvia/redis_subscription.h"`](#api-redis-subscription-h) 与 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 均公开包含本头）。

#### 阻塞、过期与游标

- 有限阻塞时长必须为正，小数毫秒向上取整，超范围饱和；发送上限为 `INT64_MAX / 2` 毫秒。`redis_positive_count` 在窄化前拒绝零、负数和越界。消费组默认进入待确认列表，须 `XACK`；`NOACK` 不登记。
- `SET` 可按键是否存在选择 `NX` / `XX`，正时长用 `PX` 向上取整至毫秒，`KEEPTTL` 保留过期时间。仅要求返回旧值时 `previous()` 才可能有值；不存在与空串不同。不要求旧值时，只有条件写入允许返回 nil；要求旧值时，回复必须是批量字符串或 nil，不能把状态 `OK` 当成旧值。TTL 的 -2、-1 分别表示键不存在和永久有效，`ttl` / `pttl` 精度为秒 / 毫秒。
- SCAN 从游标 0 开始，空页不代表结束，按 `next_cursor()` 续扫。`COUNT` 仅是提示；`match_ = ""` 只匹配空名，清除过滤用 `std::nullopt`。

```cpp
ruvia::redis_scan_options options{.match_ = "user:*", .count_ = 100};
for (;;) {
    auto page = co_await redis.scan(options);
    for (const auto& key : page.entries()) { /* … */ }
    if (page.done()) break;
    options.cursor_ = page.next_cursor();
}
```

#### 原始回复和脚本

`redis_value` 拥有字符串和嵌套值，视图借用它。按种类直接取值，类型不符抛 `std::logic_error`；`as` 转换失败抛 [`conversion_error`](#api-data-common-h)，`try_as` 用结果表示：

- nil 返回空；布尔只能转 `bool`，整数可转受检整数、浮点或 `bool`（仅 0/1）。双精度只能转浮点，保留非有限值；转 `float` 时，有限值超出范围或非零值舍入为零均报告 `out_of_range`。
- 大数和字符串按共享文本语法转换，或借用原始字节。类型或格式错误为 `invalid_format`，溢出为 `out_of_range`。

`redis_script` 拥有源码并计算 SHA-1，摘要失败抛 `std::runtime_error`。复制共享存储，移后读取源码、摘要或执行抛 `std::logic_error`。`eval_script` 在返回前共享脚本并复制键与实参。

`eval_script<T>()` 仅在 `EVALSHA` 的顶层错误为 `NOSCRIPT` 时改发 `EVAL`。数组内的 `NOSCRIPT` 是脚本执行结果，不触发重试，以免重复写入。

<a id="api-redis-subscription-h"></a>

### 20.3 `redis_subscription.h`：Redis Pub/Sub 独占订阅会话

源码：[`redis_subscription.h`](../ruvia-web/include/ruvia/redis_subscription.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不反向依赖 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)；创建会话仍经 `redis_executor::subscription()`）。
示例：[`redis_core.cpp`](../examples/redis_core.cpp)。

**Pub/Sub**

```cpp
#include "ruvia/redis_executor.h"
#include "ruvia/redis_subscription.h"

auto sub = ruvia::redis(c).subscription();          // 请求句柄自带请求取消，满足有界要求
co_await sub.subscribe("news", "alerts");
co_await sub.psubscribe("user:*");
while (auto event = co_await sub.read()) {
    if (const auto* message = event->message()) {
        // message->channel()、message->payload()、message->pattern()（有值即模式投递）
    } else if (const auto* confirmation = event->confirmation()) {
        // confirmation->kind()、confirmation->name()、confirmation->subscription_count()
    }
}
```

- **独占连接**：每个 `redis_subscription` 拥有一条专用连接，首次在控制命令启动时打开。关闭后不重连；Redis Pub/Sub 至多一次投递，关闭期间的消息不会回放。
- **写读分离**：订阅命令只写出；确认按线上顺序与消息交错经 `read()` 返回；同一时刻最多一个命令与一个读取在途（第二个抛 `std::logic_error`），未启动的操作可并存。
- **先订阅后读取**：未完成任何 `subscribe` / `psubscribe` 就 `read()` 抛 `std::logic_error`。
- **错误回复**：顶层命令错误由 `read()` 报告 `command_failed`；推送数组内的错误值不是命令回复，报告 `protocol_error` 并关闭订阅。
- **借用边界**：事件中的频道、模式、名称与正文借用订阅句柄持有的当前回复，下一次 `read()` 开始或订阅销毁后失效；宿主停机本身不使已交付的视图失效。需长期保留时复制。
- **空闲探活**：`redis_config::subscription_ping_interval_` 在 `read()` 等待期间计时（起点为本次 `read()` 开始，收到任何字节都重置）；一个间隔无输入且没有在途用户命令时发送 `PING`，有在途命令则以其回复作存活证明；再满一个间隔仍无输入则关闭订阅，等待中的 `read()` 抛 `redis_error(timeout)`。`PING` 回复在内部消费，从不作为事件返回；启用 ACL 时订阅用户须允许 `PING`，否则其错误回复以 `redis_error(command_failed)` 出现在 `read()`，此时应关闭探活。
- **整次截止期**：探活与 `operation_options::timeout_` 相互独立；需要整次读取截止期时仍设置超时。即使回复已在缓冲区，交付事件前仍检查订阅取消与本次读取的截止期。
- **Worker 亲和与独立作用域**：`redis_subscription` 内置自身专属的 `capability_scope`（与父级句柄作用域联动）。须在所属 worker 上使用与销毁，并早于父级句柄作用域结束；带在途操作销毁会调用 `std::terminate()` 终止进程，而未启动的残留冷任务在订阅销毁后再 `co_await` 确定性抛 `std::logic_error`。

#### Pub/Sub 事件类型与 `redis_subscription`

订阅成功确认必须带频道或模式名，且活动订阅数为正。空字符串是合法名称，与退订时的空值不同。退订确认允许活动数为零。

`redis_pubsub_event` 按事件种类访问确认或消息。

线上 `message` / `pmessage` 与确认格式见 [Redis Pub/Sub 推送格式](https://redis.io/docs/latest/develop/pubsub/#format-of-pushed-messages)。

**`redis_subscription`** —— 一条专用 Pub/Sub 连接，由 `redis_executor::subscription()` 创建；频道与模式在其上多路复用。

- `~redis_subscription`：关闭连接并清理订阅专属 `capability_scope`（失效未启动冷任务）；带已启动在途写命令或 `read()` 销毁、或跨非所属 Worker 线程析构会直接调用 `std::terminate()` 终止进程
- `subscribe`：`SUBSCRIBE`；名称列表须非空、二进制安全。写完即完成，确认由 `read()` 读取（仅可变左值可调用）
- `psubscribe`：`PSUBSCRIBE`；列表须非空（仅可变左值可调用）
- `unsubscribe`：`UNSUBSCRIBE`；空列表退订该连接的全部频道（仅可变左值可调用）
- `punsubscribe`：`PUNSUBSCRIBE`；空列表退订全部模式（仅可变左值可调用）
- `subscribe`：至少 1 个、每个可转 `std::string_view`；转调 span 重载（仅可变左值可调用）
- `psubscribe`、`unsubscribe`、`punsubscribe`：同上约束（仅可变左值可调用）
- `read`：读取下一个确认或消息（仅可变左值可调用）。如果首个 `SUBSCRIBE` 或 `PSUBSCRIBE` 尚未写完，启动读取时抛 `std::logic_error`；建连或仅写出退订命令不开放读取。
- `abort`：立即关闭连接（须在所属 Worker 线程调用，跨线程调用触发 `std::terminate()`）；等待中的 `read()` 以 `std::nullopt` 完成

`read()` 结果与失败：

| 情形 | 结果 |
| --- | --- |
| 收到确认或消息 | 返回事件 |
| 订阅被 `abort()`、自身令牌或 worker 关闭结束 | `std::nullopt`，包括在途读取与订阅令牌同时取消 |
| 尚未完成任何订阅 | 抛 `std::logic_error` |
| 服务端关闭连接 | 抛 `redis_error(io_error)` |
| 错误回复（如频道被拒） | 抛 `redis_error(command_failed)`，连接保持打开 |
| 畸形推送 | 关闭连接，抛 `redis_error(protocol_error)` |
| 空闲探活无应答 | 关闭连接，抛 `redis_error(timeout)` |
| `operation.timeout_` 非正 | 调用处抛 `std::invalid_argument` |
| `operation.stop_token_` 启动前已停止 | 抛 `redis_error(cancelled)`，订阅保持打开 |
| 启动后读取超时或仅本次读取令牌取消 | 关闭连接（中途中断的 Redis 连接不复用），抛 `redis_error(timeout)` / `redis_error(cancelled)` |

- **逐次选项**：`operation` 只约束本次读取，超时只能收紧订阅自身超时；其令牌只取消本次读取，订阅自身令牌仍以 `std::nullopt` 结束事件流。
- **关闭后**：订阅关闭后 `read()` 返回 `std::nullopt`，订阅命令抛 `redis_error(closing)`。

<a id="api-redis-entity-h"></a>

### 20.4 `redis_entity.h`：RediSearch HASH 实体、列、谓词与排序叶子头

源码：[`redis_entity.h`](../ruvia-web/include/ruvia/redis_entity.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，公开包含 [`"ruvia/data_common.h"`](#api-data-common-h) 与 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不引入 `redis_executor.h`、`task.h`、`worker_ref.h` 或 `capability_scope.h`；实体头仅需包含本头，仓储与索引操作再包含 [`"ruvia/redis_repository.h"`](#api-redis-repository-h)）。
示例：[`redis_orm.cpp`](../examples/redis_orm.cpp)。

#### 统一 `RUVIA_MODEL` Redis 实体与声明式 RediSearch 选项宏

Redis 实体使用统一的 [`RUVIA_MODEL`](#api-model-schema-h)（`model_base`）声明，键前缀、索引名、物理 HASH 字段名与 RediSearch 索引元数据全部在编译期直接声明于模型上（无需独立运行期映射对象）：

- **模型级选项宏**：
  - `RUVIA_REDIS_PREFIX("prefix")`：展开为 `::ruvia::redis_prefix_option<::ruvia::fixed_string{"prefix"}>`（编译期要求非空且不含 NUL，同一模型必有且至多声明一次）；
  - `RUVIA_REDIS_INDEX("name")`：展开为 `::ruvia::redis_index_name_option<::ruvia::fixed_string{"name"}>`（可选，覆盖默认索引名 `"<prefix>:idx"`；编译期要求非空且不含 NUL，至多声明一次）。
- **字段级选项宏**（与 [`RUVIA_PK`](#api-data-common-h)、[`RUVIA_NULLABLE`](#api-model-schema-h) 组合使用于 `RUVIA_REQUIRED_FIELD` / `RUVIA_OPTIONAL_FIELD`）：
  - `RUVIA_REDIS_TAG`（`::ruvia::redis_field_tag_option`）：声明为 RediSearch `TAG` 精确匹配索引列；
  - `RUVIA_REDIS_TEXT`（`::ruvia::redis_field_text_option`）：声明为 RediSearch `TEXT` 全文索引列；
  - `RUVIA_REDIS_NUMERIC`（`::ruvia::redis_field_numeric_option`）：声明为 RediSearch `NUMERIC` 数值索引列；
  - `RUVIA_REDIS_SORTABLE`（`::ruvia::redis_field_sortable_option`）：允许按该索引列 `SORTBY`（须搭配上述三种索引种类之一）；
  - `RUVIA_REDIS_FIELD("hash_field")`（`::ruvia::redis_field_name_option<...>`）：覆盖物理 HASH 字段名（默认与模型字段名一致，编译期要求非空、无 NUL、在实体内唯一且不以 `__ruvia_` 开头）。
- **索引种类枚举**：`enum class redis_index_kind : std::uint8_t { none, tag, text, numeric }` 定义于本头。
- 索引名默认 `<prefix>:idx`，`RUVIA_REDIS_INDEX` 可覆盖。用 `redis_column` 在编译期检查谓词和排序列。

- **编译期组合约束**：满足 `ruvia_model`，含 `RUVIA_REDIS_PREFIX`，恰好一个非空主键列（`RUVIA_PK` 且非 `RUVIA_NULLABLE`，类型为 `std::string`、`uuid`、`RUVIA_ENUM` 或非字符整数），所有字段均为支持的 Redis 标量，物理字段名唯一且不以 `__ruvia_` 开头，每列至多一个索引种类，`RUVIA_REDIS_SORTABLE` 必配索引，且所有索引列的物理字段名仅含 `[A-Za-z0-9_]` 并与列类型相容。
- 谓词中的空字符指针抛 `std::invalid_argument`。字段出现性、脏位与[模型规则](#api-model-schema-h)一致。

#### 列值类型与编码规则

- **允许的值类型**：`std::string`、`std::vector<std::byte>`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符类整数、`float`、`double`。
- **主键约束**：主键列须声明 `RUVIA_PK`、不可设 `RUVIA_NULLABLE`，且类型为 `std::string`、`uuid`、`RUVIA_ENUM` 或非字符整数。
- **线上编码**：`bool` 存 `"1"` / `"0"`；整数为十进制；浮点以 `max_digits10` 有效位通用格式编码，非有限值抛 `std::invalid_argument`；`uuid` / `decimal` / 日期时间戳 / `RUVIA_ENUM` 以规范文本编码，`std::vector<std::byte>` 原样存储二进制安全字节。

#### 查询约束

按[索引种类](#api-redis-repository-h)选谓词。NUMERIC 的 `between` 使用闭区间，端点不可为 null；TEXT 词元、中缀和前缀匹配自动转义，拒绝空白查询。`not_in` 还要求字段存在。

<a id="api-redis-repository-h"></a>

### 20.5 `redis_repository.h`：RediSearch 索引编译、`redis_page<T>` 与 `redis_repository<T>`

源码：[`redis_repository.h`](../ruvia-web/include/ruvia/redis_repository.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 与 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)）。
示例：[`redis_orm.cpp`](../examples/redis_orm.cpp)。

- **全编译期声明式 Schema**：实体前缀（`RUVIA_REDIS_PREFIX`）、索引名（`RUVIA_REDIS_INDEX`，默认 `"<prefix>:idx"`）、物理 HASH 字段名（`RUVIA_REDIS_FIELD`）与 RediSearch 索引列（`RUVIA_REDIS_TAG` / `RUVIA_REDIS_TEXT` / `RUVIA_REDIS_NUMERIC` / `RUVIA_REDIS_SORTABLE`）均直接从 `RUVIA_MODEL` 在编译期推导，不再需要运行期映射配置对象；可选经 `redis_repository_options{.index_name_ = ...}` 在运行期覆盖索引名（例如多租户或灰度索引切换）。
- **可拷贝仓储与 `db_repository<E>` 对齐**：`redis_repository<entity_type>` 支持拷贝与移动构造，可直接经 `ruvia::redis(c).repository<Entity>()` 或 `ruvia::redis(c).repository<Entity>(options)` 打开；`repository.key_prefix()` 返回物理存储前缀（如 `"user:"`），`repository.index_name()` 返回生效索引名，`repository.entity_key(id)` 返回完整物理键。
- **存储布局与零额外元数据字段**：HASH 键为 `<转义前缀>:<主键>`。前缀中每个 `:` 编为 `%3A`，每个 `%` 编为 `%25`，只在末尾附加一个分隔符 `:`；主键字节原样保留。各实体的 HASH 命名空间互不包含，按主键操作与 RediSearch 的 `PREFIX` 使用同一前缀；不额外写入实体类型或列存在性标记字段（空值查询由 RediSearch `INDEXMISSING` + `ismissing(@...)` 与 NUMERIC `-@col:[-inf +inf]` 原生支持）。
- **TAG 精确匹配按需影子字段与独立排序别名**：HASH 始终保留原始列值供读取与 `RETURN <col>` 投影返回原字节。由于 RediSearch 对 TAG token 存在 4096 字节截断、按逗号拆分、裁剪空白与 NUL 截断限制，ORM 写入**仅为声明了 `RUVIA_REDIS_TAG` 的列**原子维护 2000 字节分块十六进制影子字段 `__ruvia_tag_<列名>`（未索引列或 `RUVIA_REDIS_NUMERIC` / `RUVIA_REDIS_TEXT` 列不写影子字段，避免冗余存储开销；首块 `x<hex>[z]`、后续块 `p<pos>x<hex>[z]`，逗号分隔；空串编码为 `x`；null 则删除影子字段；实体物理字段名禁止以 `__ruvia_` 开头）。当 TAG 列同时声明 `RUVIA_REDIS_SORTABLE` 时，`FT.CREATE` 另声明 `<列名> AS __ruvia_sort_<列名> TAG SORTABLE NOINDEX`，`SORTBY` 使用 `__ruvia_sort_<列名>`，从而保证 `RETURN <列名>` 始终返回未规范化的原始字节。外部直接对 HASH 执行 `HSET` / `HDEL` 不会维护影子字段，单独 `create_index()` 也不会补写影子字段；请统一经 `redis_repository<Entity>` 写入方法更新实体。
- **显式建索引**：获取 repository 从不建索引；`create_index()` 须显式调用（通常启动时一次），已存在时由 Redis 报错；未声明任何索引列的实体调用 `create_index()` 或 `compile_redis_create_index<Entity>()` 抛 `std::invalid_argument`。
- **脚本写入**：`insert` / `upsert` / `update` / 删除由原子 Lua 脚本执行，先发 `EVALSHA`，收到 `NOSCRIPT` 后在同一操作超时与取消边界内以 `EVAL` 正文重试；脚本先校验后写入。
- **分页**：FT.SEARCH 总是分页；`find()` / `find_and_count()` 未设 `limit_` 时返回 `offset_` 之后 `redis_find_default_limit`（100）条；1-based 分页可直接调用 `page(page_number, page_size, options)` 返回 `redis_page<Entity>`。见 [FT.SEARCH](https://redis.io/docs/latest/commands/ft.search/)。
- **数值精度**：RediSearch NUMERIC 字段是 double；谓词字面量与写入 NUMERIC 索引列的值必须有限且绝对值不超过 2^53−1（`9007199254740991`），否则抛 `std::invalid_argument`。写入和查询都先将 `float` 精确提升为 `double`，不窄化 `double`。

```cpp
#include "ruvia/redis_entity.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_repository.h"

RUVIA_MODEL(cached_user,
    RUVIA_REDIS_PREFIX("user"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(role, std::string, RUVIA_REDIS_TAG),
    RUVIA_REQUIRED_FIELD(score, std::int64_t, RUVIA_REDIS_NUMERIC, RUVIA_REDIS_SORTABLE),
    RUVIA_OPTIONAL_FIELD(bio, std::string, RUVIA_NULLABLE, RUVIA_REDIS_TEXT));

auto repo = ruvia::redis(c).repository<cached_user>();
co_await repo.create_index();                                   // 启动时一次

cached_user user;
user.set<"id">("42").set<"role">("admin").set<"score">(90).set_null<"bio">();
co_await repo.insert(user, {.ttl_ = std::chrono::minutes(10)});

// 过滤、TEXT 全文谓词、列投影（FT.SEARCH RETURN）与 1-based 分页
const std::array<ruvia::borrowed_text, 2> projection{"id", "role"};
auto page = co_await repo.page(1, 20, {
    .select_ = projection,
    .where_ = (ruvia::redis_column<cached_user, "role">() == "admin")
        && (ruvia::redis_column<cached_user, "score">() >= 80)
        && ruvia::redis_column<cached_user, "bio">().starts_with("eng"),
    .order_ = ruvia::redis_column<cached_user, "score">().desc(),
});

// 按主键直读（未投影与列投影统一使用 HMGET，仅拉取声明列，跳过 __ruvia_tag_* 影子字段）
auto one = co_await repo.find_by_id("42");
auto brief = co_await repo.find_by_id("42", {"role", "score"});

// 脏追踪增量更新：解码后实体为干净态，仅改动的列进入写脚本
if (one) {
    one->set<"score">(95);
    co_await repo.update(*one);
}
```

- **主键直达与列投影（`HMGET`）**：未投影的 `find_by_id(id)` 与带 `select_fields` 的 `find_by_id(id, select_fields)`（以及主键直达的 `find_first`）统一发送 `HMGET`：未投影时按实体声明的全部列名精确拉取（不拉取 `__ruvia_tag_*` 影子字段或外部无关字段），列投影时仅拉取所选列并自动补取主键校验归属（未选中列保持未出现）。带 `select_` 的 `find` / `find_and_count` / `page` 生成 `FT.SEARCH ... RETURN <n> <fields...>`。`find_first` / `exists` 在无 `order_` / `offset_` / `limit_` 且 `where_` 恰为 `主键 == 字面量` 时同样不经索引直达。`update_by_id`、`delete_by_id`、`expire_by_id`、`ttl_by_id`、`find_by_id`、`entity_key` 直接接收满足 `redis_primary_key_id` 的主键值（主键列支持 `std::string`、`uuid`、`RUVIA_ENUM` 与有符号/无符号原生整数）：**字符串主键 ID 二进制安全，允许包含内嵌 NUL 字节**，仅拒绝空字符串 `""` 或空指针 `const char* == nullptr`（抛 `std::invalid_argument`，注意实体前缀 `RUVIA_REDIS_PREFIX` 仍禁止含 NUL）；**整数主键 ID 按 `!std::in_range<pk_value_type>(id)` 在 `pk_value_type` 全范围（上下界）校验**，任何越界整数均同步抛 `std::invalid_argument`。
- **离线编译**：自由函数 `compile_redis_find<Entity>(options, mode, index_override)` / `compile_redis_create_index<Entity>(index_override)` / `compile_redis_drop_index<Entity>(index_override)`（以及仓储同名成员）无需连接即可产出 `redis_compiled_command`，可交 `redis_executor::command(command)` 执行，或用 `arguments()` / `take_arguments()` 交给其他驱动。

```cpp
auto command = ruvia::compile_redis_find<cached_user>({.where_ = ruvia::redis_column<cached_user, "role">() == "admin"});
auto reply = co_await redis.command(command);
```

**谓词与索引种类**

| 索引种类 | 允许的列类型 | 支持的谓词 | 排序 |
| --- | --- | --- | --- |
| `RUVIA_REDIS_TAG`（`tag`） | `std::string`、`std::vector<std::byte>`、`uuid`、`decimal`、`civil_date`、`utc_*`、`RUVIA_ENUM`、`bool`、整数（含超 $2^{53}-1$ 的 64 位整数） | `==`、`!=`、`in`、`not_in`、`is_null`、`is_not_null`；按完整字节串比较，区分大小写，不按逗号拆分或忽略首尾空白；空串不同于缺失；字面量类型须与列相容 | 叠加 `RUVIA_REDIS_SORTABLE` 时按独立 `__ruvia_sort_<col>` 排序，保持原字段字节不变 |
| `RUVIA_REDIS_NUMERIC`（`numeric`） | 整数、`float`、`double` | `==`、`!=`、`<`、`<=`、`>`、`>=`、`between`（闭区间）、`in`、`not_in`、`is_null`、`is_not_null` | 叠加 `RUVIA_REDIS_SORTABLE` 时可排序 |
| `RUVIA_REDIS_TEXT`（`text`） | 文本标量列 | `==`、`!=`、`in`、`not_in`（短语匹配）、`matches`（词元查询 `@col:(tokens)`）、`contains`（中缀通配 `@col:*tokens*`）、`starts_with`（前缀通配 `@col:tokens*`）、`is_null`、`is_not_null`（`ismissing(@<field>)`）；`matches` / `contains` / `starts_with` 空串或全空白抛 `std::invalid_argument` | 叠加 `RUVIA_REDIS_SORTABLE` 时可排序 |
| 未索引列 | — | 除主键直达外抛 `std::invalid_argument` | 不可排序 |

- **组合**：`&&` / `||` / `!` 与 `and_where` / `or_where` 组合；嵌套深度上限 64，超出抛 `std::invalid_argument`。
- **空值语义**：`!=` 与 `not_in` 只匹配该列存在的实体（列为 null 的实体不匹配）；`in({})` 不匹配任何实体，`not_in({})` 匹配该列存在的全部实体；`in` / `not_in` 列表中的 `nullptr` 抛 `std::invalid_argument`。
- **主键空值**：比较中空字符串主键或 `nullptr` 主键抛 `std::invalid_argument`。
- **实体隔离**：谓词绑定其实体前缀；用于其他实体仓储或编译入口时抛 `std::invalid_argument`。
- **排序要求**：`order_` 列须声明 `RUVIA_REDIS_SORTABLE`，否则抛 `std::invalid_argument`；`count` 模式仍校验排序列但不排序。

**写入语义**

| 方法 | 键不存在 | 键已存在 | `affected_entities()` |
| --- | --- | --- | --- |
| `insert` | 创建；全部非空列必须已设置 | 不写入，也不检查未设置的必填列 | 创建为 `1`，已存在为 `0` |
| `upsert` | 创建；全部非空列必须已设置 | 只写入已设置的列；未设置的非空列须已存在于 HASH | `1` |
| `update` / `update_by_id` | 不写入 | 仅写入变脏且已设置的非主键列 | 存在并执行写入为 `1`，否则 `0` |
| `delete_by_id` / `remove` | — | `DEL` | 删除为 `1`，不存在为 `0` |

- **列状态**：已设置为值的列写入；已设置为 null 的可空列删除该字段；未设置（unset）或 `update` 路径下未变脏的列保持不变。
- **主键不可改**：`update_by_id` 的 `changes` 若设置了主键且与参数主键不同，抛 `std::invalid_argument`。
- **类型与必需列保护**：目标键不是 HASH 时脚本拒绝，抛 `redis_error(command_failed)`；缺少必需列同样以 `redis_error(command_failed)` 报告。
- **TTL**：`redis_write_options::ttl_` 在写入后 `PEXPIRE`；`persist_` 在写入后 `PERSIST`；两者都缺省时保留现有 TTL（新实体为持久）；未发生写入（如 `insert` 遇已存在）时不改变 TTL。

**读取解码**：解码完成的实体自动调用 `clear_dirty()` 保持干净基态。键前缀不匹配、字段重复、必需列缺失（非投影路径）、存储主键与键不符抛 `redis_error(protocol_error)`；标量文本无法转换抛 [`conversion_error`](#api-data-common-h)；`find` 在索引匹配与加载之间过期的文档被跳过，因此一页可能少于 `limit`。

RESP3 搜索响应中的重复结果字段、与返回文档数矛盾的总数，以及仅计数查询中返回的文档，均按协议错误处理。

#### 分页、过期与离线编译

- 未投影列保持 unset，排序列必须声明 `RUVIA_REDIS_SORTABLE`。`offset_`、`limit_` 使用 [`query_row_count`](#api-data-common-h)；rows 模式默认 100，first 封顶 1，count 校验选项但忽略分页。`page` 从 1 起，页码或页大小为零、偏移溢出均非法。
- `ttl_` 向上取整到毫秒，必须为正且不超过 $2^{53}-1$，不可与 `persist_` 同用。`expire_by_id` 按秒向上取整，键不存在返回 `false`。
- `compile_redis_find`、`compile_redis_create_index` 等无需连接即可生成命令；仓储的 `compile_*` 使用当前索引名。建、删索引仅接受简单字符串 `OK` 作为成功回复，同内容的批量字符串会触发 `redis_error(protocol_error)`。建索引遇已存在等服务端错误抛 `redis_error(command_failed)`；删索引保留文档。

<a id="api-redis-config-h"></a>

### 20.6 `redis_config.h`：Redis 连接池配置叶子头

源码：[`redis_config.h`](../ruvia-web/include/ruvia/redis_config.h)

编译门槛：仅 `RUVIA_ENABLE_REDIS`（[`"ruvia/redis_executor.h"`](#api-redis-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器与命令表）。

**枚举**

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `redis_protocol_version` | `resp2 = 2`, `resp3 = 3` | 建连阶段 `HELLO` 协商的 RESP 协议版本 |

**`redis_config`**

- `host_`：经校验的不带方括号的传输主机；DNS 名可保留一个结尾点；非 IP 字面量在事件循环阻塞池上解析
- `port_`：窄化前检查范围；必须非零
- `username_`：ACL 用户名；非空时连接建立后首先发送 `AUTH username password`
- `password_`：口令；非空时连接建立后首先发送 `AUTH [username] password`
- `tls_`：TLS 必须验证服务端身份；显式明文用 `disabled`，`insecure_skip_verify` 在配置时抛 `std::invalid_argument`
- `database_`：逻辑库编号；非零时在 `AUTH` 与可选 `HELLO` 之后发送 `SELECT`
- `pool_size_per_worker_`：每 worker 常规连接数（强类型保证 `>= 1`）；普通命令符合条件时通过有界自动流水线共享池连接，显式 `pipeline()`、`multi()` 与 `in_watched_transaction()` 各自独占一条池连接租约
- `blocking_pool_size_per_worker_`：每 worker 阻塞池连接数（同别名下独立、懒建连；设为 `0` 时禁用阻塞池，阻塞命令返回 `backend_error_code::not_configured`）
- `connect_timeout_`：一个截止期统一覆盖 DNS、凭据／默认 CA 准备、TCP/TLS 建立、`AUTH`、`HELLO` 与 `SELECT`；`std::nullopt` 关闭
- `command_timeout_`：常规池上整条逻辑命令或整个 pipeline（写出与全部回复读取）的总期限，不按 I/O 等待重启；启动命令取两者较早者；阻塞池不继承；`std::nullopt` 关闭
- `acquire_timeout_`：获取连接槽的期限；`std::nullopt` 关闭
- `max_reply_bytes_`：单个回复字节上限；`std::nullopt` 关闭；强类型保证配置值 `>= 1`
- `max_array_depth_`：回复数组嵌套深度上限；强类型保证 `>= 1`
- `tcp_`：TCP 选项（默认开启保活）
- `subscription_ping_interval_`：订阅连接在 `read()` 等待期间的空闲探活间隔（语义见 [20.3.1 Pub/Sub](#api-redis-subscription-h)）；`std::nullopt` 关闭；配置值必须大于零
- `protocol_version_`：可选建连阶段在 `AUTH` 之后、`SELECT` 之前经 `HELLO 2` / `HELLO 3` 协商 RESP 版本（严格校验属于 `{resp2, resp3}`）；未设置时不发送 `HELLO`
- 建连和事务命令的 `OK`、`QUEUED` 确认必须是 RESP 简单字符串，同内容的批量字符串不算成功。按位置对应命令的回复须为数组，不能用 RESP3 集合或推送替代。

- **校验时机**：构造 `redis_client` 或注册别名时校验；端口为零、池大小/字节上限/深度为零（`positive_size` 构造处拦截）、配置的超时/探活间隔非正或非法 `protocol_version_` 枚举值均抛 `std::invalid_argument`。
- **超时类型**：`timeout_duration` 见 [`"ruvia/timeout_duration.h"`](ruvia-core.md#api-timeout-duration-h)。

**`redis_registration_config`**（传给 `host.install(ruvia::use_redis(config))`）

<a id="api-redis-session-h"></a>

### 20.7 `redis_session.h`：Redis Session 存储工厂与解析器

源码：[`redis_session.h`](../ruvia-web/include/ruvia/redis_session.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/session.h"`](#api-session-h)）。
示例：[`redis_core.cpp`](../examples/redis_core.cpp)。

- **唯一会话中间件主链**：[`"ruvia/session.h"`](#api-session-h) 不含任何 Redis 依赖，提供统一的 `session_store`、`session_store_resolver`、`run_session` 与 `session_middleware`；本头不再定义平行中间件，仅提供开箱即用的 Redis 存储工厂 `make_redis_session_store` 与按需解析 Worker Redis 能力的 `redis_session_store_resolver`，直接接入 `session_middleware` / `run_session`。
- **per-worker 绑定**：`redis_session_store_resolver(redis_alias, config)` 在每个请求上按需调用 `ruvia::redis(c, redis_alias)` 解析当前 Worker 本地 Redis 连接池，适用于路由修饰器与任意宿主上的 `use<session_middleware>(...)` / `use_at<session_middleware>(...)`。

```cpp
#include "ruvia/app.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_session.h"
#include "ruvia/routes.h"
#include "ruvia/session.h"

class session_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/session", &session_controller::read);
    }

private:
    ruvia::http_response read(ruvia::buffered_context& c) {
        return ruvia::response::text(ruvia::session(c).payload());
    }
};

// 启动前挂载统一 session_middleware + Redis store 解析器：
app.controller<session_controller>()
    .use_at<ruvia::session_middleware>(
        {.prefix_ = "/session"},
        ruvia::session_config{.secret_ = session_secret},
        ruvia::redis_session_store_resolver("default", {.key_prefix_ = "sess:"}));
```

#### 配置、工厂与解析器

**`redis_session_store_config`**

- `key_prefix_`：Redis 键前缀（不得为空）

**工厂函数与解析器函数**

- `make_redis_session_store`：创建借用所属 Worker `redis` 能力的内置 Redis `session_store`；`key_prefix` 为空抛 `std::invalid_argument`，`redis` 能力过期后调用存储方法抛 `std::logic_error`
- `redis_session_store_resolver`：创建供 `session_middleware` 与 `run_session` 使用的 `session_store_resolver`，按请求解析 Worker 上 `redis_alias` 对应的 Redis 连接池；`redis_alias` 或 `config.key_prefix_` 为空抛 `std::invalid_argument`
