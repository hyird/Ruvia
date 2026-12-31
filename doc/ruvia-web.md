# `ruvia::web` 应用框架使用指南与 API 参考

`ruvia-web`（CMake target `ruvia::web`）是 Ruvia 的应用框架与异步 I/O 驱动层，建立在 [`ruvia::core`](ruvia-core.md) 运行时与 [`ruvia::http`](ruvia-http.md) Sans-I/O 协议引擎之上。本手册以 `ruvia-web/src/sources.cmake` 中 `PUBLIC_HEADERS` 的安装集合为唯一范围，逐头列出全部非 `detail` 公开 API；跨模块共享的公开契约总则见 [全局公开 API 契约规范](api-contract.md)，构建接入与示例索引见 [README.md](README.md)。

## 目录

- [1. 定位、Target 与公开头](#web-overview)
- [2. 最短接入](#web-quickstart)
- [3. 生命周期、线程与错误模型](#web-lifecycle)
- [4. 应用与 Worker 运行时](#web-runtime)：`"ruvia/app.h"`、`"ruvia/env.h"`、`"ruvia/web_worker.h"`、`"ruvia/worker_services.h"`、`"ruvia/worker_capability.h"`、`"ruvia/log.h"`
- [5. 服务器、监听、TLS、端点桥接与入站预算](#web-server)：`"ruvia/server_config.h"`、`"ruvia/listen_config.h"`、`"ruvia/http_server.h"`、`"ruvia/connection_transport.h"`、`"ruvia/server_connection.h"`、`"ruvia/server_observation.h"`、`"ruvia/tls_config.h"`、`"ruvia/tls_certificate_store.h"`、`"ruvia/asio_ip_endpoint.h"`、`"ruvia/inbound_buffer.h"`、`"ruvia/tls_client_hello.h"`、`"ruvia/http3_quic_tls.h"`、`"ruvia/quic_connection_id.h"`
- [6. 路由与控制器](#web-routing)：`"ruvia/controller.h"`、`"ruvia/dispatch_configuration.h"`、`"ruvia/router.h"`、`"ruvia/route_handler.h"`
- [7. 请求上下文、响应与 HTTP 错误](#web-context)：`"ruvia/context.h"`、`"ruvia/context_request.h"`、`"ruvia/request_state.h"`、`"ruvia/context_dispatch.h"`、`"ruvia/context_response.h"`、`"ruvia/request_exchange.h"`、`"ruvia/response_send.h"`、`"ruvia/connection_info.h"`、`"ruvia/http_error.h"`
- [8. 中间件、安全、限流与会话](#web-middleware)：`"ruvia/middleware.h"`、`"ruvia/security_middleware.h"`、`"ruvia/rate_limiting.h"`、`"ruvia/session.h"`
- [9. 请求流、流式响应、WebSocket 与隧道](#web-streaming)：`"ruvia/request_stream.h"`、`"ruvia/streaming.h"`、`"ruvia/websocket.h"`、`"ruvia/http_tunnel.h"`、`"ruvia/duplex_byte_transport.h"`、`"ruvia/websocket_runtime.h"`
- [10. 静态文件](#web-static)：`"ruvia/static_root.h"`
- [11. 出站客户端与异步拨号](#web-client)：`"ruvia/client_transport_config.h"`、`"ruvia/http_client_types.h"`、`"ruvia/http_client.h"`、`"ruvia/tcp_client.h"`、`"ruvia/dns_resolver.h"`、`"ruvia/client_tls.h"`、`"ruvia/client_tcp_transport.h"`
- [12. 声明式模型、JSON/Form 编解码、校验与请求绑定](#web-model)：`"ruvia/model_scalars.h"`、`"ruvia/model_containers.h"`、`"ruvia/json_codec.h"`、`"ruvia/json_value.h"`、`"ruvia/model_rules.h"`、`"ruvia/model_schema.h"`、`"ruvia/model_json.h"`、`"ruvia/model_form.h"`、`"ruvia/validation_issue.h"`、`"ruvia/model_binding.h"`、`"ruvia/json_builder.h"`
- [13. JWT](#web-jwt)：`"ruvia/jwt.h"`、`"ruvia/jwt_model.h"`
- [14. 内存测试门面](#web-testing)：`"ruvia/test_app.h"`
- [15. 密码学字节原语](#web-crypto)：`"ruvia/crypto.h"`

> 数据库、SQL/DDL/PostgreSQL 方言、关系型 ORM、查询缓存、Redis、RediSearch ORM 与 Redis Session 位于可选 target [`ruvia::db`](ruvia-db.md)。

---

<a id="web-overview"></a>

## 1. 定位、Target 与公开头

- **定位**：`ruvia::web` 是 Ruvia 的纯 Web 应用框架与异步 I/O 驱动层：服务器与监听、路由与控制器、中间件、声明式请求绑定、静态文件、限流、会话抽象、TLS / QUIC、出站 HTTP / TCP 客户端、JWT 与密码学原语；**零数据库 / Redis 依赖与零 DB / Redis 条件宏**（数据访问层独立位于可选 target [`ruvia::db`](ruvia-db.md)）。
- **依赖方向**：公开链接 [`ruvia::core`](ruvia-core.md)（协程、事件循环、阻塞池、停止令牌）与 [`ruvia::http`](ruvia-http.md)（Sans-I/O 协议引擎）；本手册只描述 `ruvia-web/include/ruvia/` 安装头（含声明式模型 / JSON / Form / 校验原语）中的非 `detail` 公开 API，来自其他 target 的类型只链接到其所有者文档。
- **命名空间**：全部公开符号位于 `namespace ruvia`；`detail` 命名空间与 `RUVIA_DETAIL_*` 宏不是公开契约。

<a id="web-cmake"></a>

### 1.1 CMake target 与条件编译

```cmake
find_package(ruvia REQUIRED COMPONENTS web)   # 纯 Web，零 DB/Redis 依赖
target_link_libraries(my_service PRIVATE ruvia::web)
```

- **构建选项**：见[公开编译定义与选项](README.md#21-cmake-选项与条件编译宏)。Web 依赖 OpenSSL 3.0+（`SSL`、`Crypto`），启用 HTTP/3 时还依赖 ngtcp2 的 OpenSSL QUIC 适配层。SQL 与 Redis 驱动仅影响 [`ruvia::db`](ruvia-db.md)。
- **安装条件**：下表按功能宏标注，具体安装集合由 [`ruvia-web/src/sources.cmake`](../ruvia-web/src/sources.cmake) 的 `PUBLIC_HEADERS` 决定。
- **静态库控制器**：用 `ruvia_link_controllers` 保留静态注册所需的目标文件；接入方式与示例见[控制器链接说明](README.md#ruvia-link-controllers)。

<a id="web-headers"></a>

### 1.2 公开头索引

| 公开头（`ruvia-web/include/ruvia/`） | 章节 | 门槛 | 主题 |
| --- | --- | --- | --- |
| `"ruvia/app.h"` | [4.1](#api-app-h) | — | 进程单例 `application`、Worker 与文档根配置、启动 / 停止 |
| `"ruvia/env.h"` | [4.2](#api-env-h) | — | `.env` 加载与类型化环境变量（含时长解析 `parse_duration_ms` 与 `std::chrono` 特化） |
| `"ruvia/web_worker.h"` | [4.3](#api-web-worker-h) | — | Worker 句柄、跨 Worker 投递与 `call(...)` 跨 Worker RPC |
| `"ruvia/worker_services.h"` | [4.4](#api-worker-services-h) | — | `type_key<T>()`、Worker 资源视图（`const_worker_services`、`worker_services`、`worker_client_registry_view`）与 CRTP `worker_services_access` |
| `"ruvia/worker_capability.h"` | [4.5](#api-worker-capability-h) | — | Worker 能力目录、依赖计划、运行时与命名能力索引 |
| `"ruvia/log.h"` | [4.6](#api-log-h) | — | 值语义结构化日志记录器（`log_level`、`log_field`、`logger`） |
| `"ruvia/server_config.h"` | [5.1.1–5.1.3](#api-server-config-h) | — | 压缩策略、服务器配置与可信代理 |
| `"ruvia/listen_config.h"` | [5.1.4–5.1.6](#api-listen-config-h) | — | 监听配置、套接字、端点、接管与统计 |
| `"ruvia/http_server.h"` | [5.1](#api-http-server-h) | — | 监听控制、回调与独立入站宿主（`standalone_host_configuration` / `http_server` / `http_server_group`） |
| `"ruvia/connection_transport.h"` | [5.2](#api-connection-transport-h) | — | 连接端点与传输事实 |
| `"ruvia/server_connection.h"` | [5.3](#api-server-connection-h) | — | 原始连接分发 |
| `"ruvia/server_observation.h"` | [5.4](#api-server-observation-h) | — | 连接与协议观测钩子、请求出站 I/O 分类指标（`request_io_metrics`） |
| `"ruvia/tls_config.h"` | [5.5](#api-tls-config-h) | — | TLS 配置（文件与内存 PEM 身份） |
| `"ruvia/tls_certificate_store.h"` | [5.6](#api-tls-certificate-store-h) | — | 增量证书库 |
| `"ruvia/asio_ip_endpoint.h"` | [5.7](#api-asio-ip-endpoint-h) | — | `ip_address` / `ip_endpoint` 与 Asio 端点桥接、IP 字面量严格解析与 `close_socket` |
| `"ruvia/inbound_buffer.h"` | [5.8](#api-inbound-buffer-h) | — | Worker 级与连接级两级实时入站缓冲预算与 RAII 预留 |
| `"ruvia/tls_client_hello.h"` | [5.9](#api-tls-client-hello-h) | — | TLS ClientHello 握手解析与 JA3 / JA4 / PeetPrint 指纹 |
| `"ruvia/http3_quic_tls.h"` | [5.10](#api-http3-quic-tls-h) | `RUVIA_ENABLE_HTTP3` | QUIC-TLS 适配器：HTTP/3 的 TLS 上下文、单连接 TLS 会话与 ngtcp2 密码学回调 |
| `"ruvia/quic_connection_id.h"` | [5.11](#api-quic-connection-id-h) | `RUVIA_ENABLE_HTTP3` | 按 worker 自路由的 QUIC 连接 ID 与无状态重置令牌 |
| `"ruvia/controller.h"` | [6.1](#api-controller-h) | — | 控制器与路由宏 |
| `"ruvia/dispatch_configuration.h"` | [6.2](#api-dispatch-configuration-h) | — | 宿主共享分发配置 `dispatch_configuration`（中间件、Worker 状态、回退处理器、限流与 `.install(...)`） |
| `"ruvia/router.h"` | [6.3](#api-router-h) | — | 显式路由组合与控制器挂载 |
| `"ruvia/route_handler.h"` | [6.4](#api-route-handler-h) | — | 拥有型路由处理器、返回类型约束与校验模型签名 |
| `"ruvia/context.h"` | [7.1](#api-context-h) | — | 请求上下文、请求 / 响应门面（零模型编解码与 `<filesystem>` 头传染） |
| `"ruvia/context_request.h"` | [7.1.4](#api-context-request-h) | — | 只读请求视图、字段列表与带类型的参数读取 |
| `"ruvia/request_state.h"` | [7.1.3](#api-request-state-h) | — | 请求级类型化状态与作用域绑定 |
| `"ruvia/context_dispatch.h"` | [7.1.3](#api-context-dispatch-h) | — | 子请求输入与拥有型结果 |
| `"ruvia/context_response.h"` | [7.1.3](#api-context-response-h) | — | 响应选项、元数据编辑与健康探针 |
| `"ruvia/request_exchange.h"` | [7.1.5](#api-request-exchange-h) | — | 共用请求交换接口与流式宿主的发送接口 |
| `"ruvia/response_send.h"` | [7.1.5](#api-response-send-h) | — | 本地发送结果、进度与阶段耗时 |
| `"ruvia/connection_info.h"` | [7.2](#api-connection-info-h) | — | 请求级连接元数据 `connection_info`（端点快照、可信代理 `client()` / `scheme()` 与本跳传输事实） |
| `"ruvia/http_error.h"` | [7.3](#api-http-error-h) | — | 应用错误视图与值（`http_error_view` / `http_error_value`、`request_param_error`、`request_bind_error`）与错误处理器 |
| `"ruvia/middleware.h"` | [8.1](#api-middleware-h) | — | 中间件与 `next` |
| `"ruvia/security_middleware.h"` | [8.2](#api-security-middleware-h) | — | 安全响应头、CSRF 与 CORS |
| `"ruvia/rate_limiting.h"` | [8.3](#api-rate-limiting-h) | — | 限流 |
| `"ruvia/session.h"` | [8.4](#api-session-h) | — | 零 Redis 依赖的服务端会话中间件（`request_session`）、抽象 `session_store`、`run_session` 与 `session_cookie_policy` |
| `"ruvia/request_stream.h"` | [9.1](#api-request-stream-h) | — | 请求流分发 |
| `"ruvia/streaming.h"` | [9.2](#api-streaming-h) | — | 流式请求体、流式响应、SSE |
| `"ruvia/websocket.h"` | [9.3](#api-websocket-h) | — | WebSocket 会话 |
| `"ruvia/http_tunnel.h"` | [9.4](#api-http-tunnel-h) | — | `CONNECT` / `CONNECT-UDP` 隧道 |
| `"ruvia/duplex_byte_transport.h"` | [9.5](#api-duplex-byte-transport-h) | — | WebSocket 与隧道会话之下的全双工字节传输契约、Asio 流与协程传输适配器 |
| `"ruvia/websocket_runtime.h"` | [9.6](#api-websocket-runtime-h) | — | 任意字节传输上的 WebSocket 会话驱动（读写通道、心跳、关闭握手与收尾） |
| `"ruvia/static_root.h"` | [10.1](#api-static-root-h) | — | 静态文件快照、直接索引查询与独立 `static_root_publisher` |
| `"ruvia/client_transport_config.h"` | [11.1](#api-client-transport-config-h) | — | 出站传输 / TLS 配置（含内存 CA PEM） |
| `"ruvia/http_client_types.h"` | [11.2](#api-http-client-types-h) | — | HTTP 客户端值类型与配置 |
| `"ruvia/http_client.h"` | [11.3](#api-http-client-h) | — | HTTP 客户端（零模型编解码头传染） |
| `"ruvia/tcp_client.h"` | [11.4](#api-tcp-client-h) | — | 原始 TCP / TLS 出站（含端点查询、scatter-gather 与半关闭） |
| `"ruvia/dns_resolver.h"` | [11.5](#api-dns-resolver-h) | — | 异步 DNS 解析器与 RFC 8305 Happy Eyeballs v2 拨号器 |
| `"ruvia/client_tls.h"` | [11.6](#api-client-tls-h) | — | 出站客户端 TLS 策略、信任库/身份预解析与原生驱动 `SSL_CTX` 守卫 |
| `"ruvia/client_tcp_transport.h"` | [11.7](#api-client-tcp-transport-h) | — | 出站客户端单 Worker TCP/TLS 双通道有界截止期传输 |
| `"ruvia/model_scalars.h"` | [12.1](#api-model-scalars-h) | — | 模型与 ORM 标量/富值叶子头（`model_string`、`model_string_view`、`model_bytes`、`uuid`、`decimal`、时间、`RUVIA_ENUM` / `enum_model`、`ruvia_model` / `model_field_type` / `model_input_field`） |
| `"ruvia/model_containers.h"` | [12.2](#api-model-containers-h) | — | 模型仅移动容器（`model_array`、`model_boxed_array`、`model_map`） |
| `"ruvia/json_codec.h"` | [12.3](#api-json-codec-h) | — | RFC 8259 JSON 词法扫描、转义与单遍对象/数组遍历 |
| `"ruvia/json_value.h"` | [12.4](#api-json-value-h) | — | 动态 JSON（`json_value`、`json_object`、`json_value_view`、`json_object_view`、`visit_pointer`、`json_field_lookup`、`tagged_case`）与轻量 JSON 序列化入口（零容器与 schema 依赖） |
| `"ruvia/model_rules.h"` | [12.5](#api-model-rules-h) | — | 声明式与命令式校验规则原语（`validation_rule`、15 种 `*_rule`、`rules<...>`、`RUVIA_MIN..RUVIA_EACH`、`is_email_like`、`matches_pattern`、`model_issue_sink`、`validator`） |
| `"ruvia/model_schema.h"` | [12.6](#api-model-schema-h) | — | 声明式模型 schema 构件（`model_base`、`field_descriptor`、`required_field` / `optional_field`、`visit_model_fields`、`validate_model`；零 JSON/Form 依赖） |
| `"ruvia/model_json.h"` | [12.7](#api-model-json-h) | — | `tagged_variant` 与声明式模型 JSON 编解码（`to_json`、`append_json`、`parse_json`、`from_json` 及 `json_value`/`json_object::get<T>`） |
| `"ruvia/model_form.h"` | [12.8](#api-model-form-h) | — | 声明式模型 URL 表单解析（`parse_form`） |
| `"ruvia/validation_issue.h"` | [12.9](#api-validation-issue-h) | — | 纯值领域校验诊断与模型解析配额/概念叶子头（`validation_issue`、`model_parse_options` / `model_parse_error`、`json_serializable` / `json_parsable`） |
| `"ruvia/model_binding.h"` | [12.10](#api-model-binding-h) | — | 请求来源绑定、校验中间件与 `context::read_json` / `read_form` / `read_body_model` / `read_input` 及条件读取定义 |
| `"ruvia/json_builder.h"` | [12.11](#api-json-builder-h) | — | 可变 JSON 构建器 `mutable_json` 与合并补丁 `json_merge_patch` |
| `"ruvia/jwt.h"` | [13.1](#api-jwt-h) | — | 轻量 HMAC 与非对称（RS256/ES256/EdDSA）JWT 签发与多密钥 `kid` 验证（零模型 schema 依赖） |
| `"ruvia/jwt_model.h"` | [13.2](#api-jwt-model-h) | — | 面向 `RUVIA_MODEL` 的声明载荷签发与验证（`jwt_claims_value`、`sign_jwt_claims`、`verify_jwt_claims`） |
| `"ruvia/test_app.h"` | [14.1](#api-test-app-h) | — | 内存测试门面（含私有或复用外部循环与能力扩展接入） |
| `"ruvia/crypto.h"` | [15.1](#api-crypto-h) | — | SHA-256、HMAC、非对称签名（RS256/ES256/EdDSA）、常量时间比较、CSPRNG 与签名 Cookie 原语 |

<a id="web-quickstart"></a>

## 2. 最短接入

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"

#include <exception>
#include <iostream>

class hello_controller final {
public:
    RUVIA_ROUTES_BEGIN(hello_controller)
    RUVIA_GET("/hello/:name", hello);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context& c) {
        co_return c.text(c.request().param("name").value_or("world"));
    }
};

int main() {
    try {
        ruvia::app()
            .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8080}})
            .set_workers({.process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
```

- **注册**：控制器宏在静态初始化期向 `application` 登记控制器，启用路由时才编译路由计划。控制器位于静态库时须确保对应目标文件参与链接，见 [6.1](#api-controller-h)。
- **配置**：`ruvia::app()` 的 setter 只接受左值宿主并在停止态生效，`run()` 阻塞到 `request_stop()` 后全部 Worker 退役（[4.1](#api-app-h)）。
- **监听**：`listen_config` 的字段与 TLS / HTTP/3 监听见 [5.1](#api-http-server-h)。
- **完整示例**：[http_server.cpp](../examples/http_server.cpp)（路由组、中间件、错误处理器、请求上下文与流式响应）、[runtime_ops.cpp](../examples/runtime_ops.cpp)（`.env`、压缩、CORS、TLS、运维探针与回调）、[testing.cpp](../examples/testing.cpp)（内存测试）；全部示例索引见 [README.md](README.md)。

<a id="web-lifecycle"></a>

## 3. 生命周期、线程与错误模型

本章给出跨头共享的运行模型（跨四库通用不变量见 [全局公开 API 契约规范](api-contract.md)）；每项 API 的完整契约在其所有者小节。

<a id="web-threading"></a>

### 3.1 Share-Nothing Worker 与连接亲和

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

- **生产单例**：生产应用是进程单例 `ruvia::app()`，按 `application_worker_config::worker_count_` 启动同构 Worker（[4.1](#api-app-h)）。
- **连接亲和**：连接一经某 Worker 接纳，其 I/O、协议状态机、路由执行与定时器全程留在该 Worker；Worker 局部对象无需加锁。
- **Per-Worker 实例**：控制器、中间件、`use_worker_state<T>()` 状态、已注册的 HTTP 客户端与 DB / Redis 连接池每个 Worker 各一份（[6.1](#api-controller-h)、[6.2](#api-dispatch-configuration-h)、[4.4](#api-worker-services-h)）。
- **跨 Worker 通信**：经 `web_worker_ref::post`（[4.3](#api-web-worker-h)）或 core 的 [`worker_ref`](ruvia-core.md#api-worker-ref-h)；只传独立所有权数据或不可变快照。
- **阻塞卸载**：阻塞或 CPU 密集工作经 `run_blocking(...)` 卸载到进程级阻塞池（`application::set_blocking_pool()` 配置）；闭包必须按值 / 移动持有全部数据，严禁在池线程访问 `context` 或任何 Worker 局部对象。
- **独立宿主**：不使用 `application` 时，[`http_server`](#api-http-server-h) 系列宿主运行在调用方提供的 core 事件循环上，没有 `application_worker_config` 对应物。

<a id="web-host-lifetime"></a>

### 3.2 宿主、配置与数据后端生命周期

| 宿主 | 配置时机 | 运行与停止 | 归属 |
| --- | --- | --- | --- |
| `application`（`ruvia::app()`） | setter 仅在停止态调用，运行中调用抛 `std::logic_error`；监听器运行期增删经 `listener_controls` | `run()` = 启动 + 等待；`request_stop()` 任意线程安全，直接断连、无排空阶段；返回后可再次 `run()` | [4.1](#api-app-h) |
| `http_server` / `http_server_group` | 在所属事件循环上、`start()` 前暂存配置；运行期增删监听器 | `co_await start()` 启动全部暂存服务；`request_stop()` 任意线程；`co_await shutdown()` 停止接纳、直接关闭连接并 join 会话 | [5.1](#api-http-server-h) |
| `db_client` / `redis_client`（`ruvia::db`） | 构造时绑定一个 core `event_loop_ref` | `connect()` 惰性单次启动；`request_stop()` 任意线程；`co_await shutdown()` 在绑定循环上 join 全部操作 | [`ruvia-db.md`](ruvia-db.md#api-db-executor-h) |
| `test_app` | 构造即可用 | 无 socket，内存内分发 | [14.1](#api-test-app-h) |

- **左值宿主**：配置 setter 均为 `&` 限定，返回借用视图或执行器句柄的访问器采用 `const&`（或 `&`）限定并删除右值重载，防止在临时宿主上配置或借出悬垂句柄。
- **宿主异步入口返回 `task<T>`**：请求上下文、请求流、流式读写、WebSocket、HTTP 隧道、原始连接、`router::dispatch` 与出站客户端的宿主绑定异步操作统一通过 [`capability_scope::attach`](ruvia-core.md#api-capability-scope-h) 注册到宿主操作域，返回单指针 `task<T>` 并在宿主退役时汇合。
- **可选数据后端与能力扩展**：链接 [`ruvia::db`](ruvia-db.md) 后，可通过 `.install(ruvia::use_db(...))` / `.install(ruvia::use_redis(...))` 在 `application` / `test_app` 上注册 Worker 本地连接池，并在请求中经 `ruvia::db(c)` / `ruvia::redis(c)` 获取执行器句柄；已有 `db_client` / `redis_client` 可经 `.install(ruvia::bind_db(...))` / `.install(ruvia::bind_redis(...))` 借用挂载。也可在独立 [`worker_capability_catalog`](#api-worker-capability-h) 上组合后端、HTTP 与自定义能力，无需启动服务器。
- **钩子**：`add_start_hook` / `add_stop_hook` 的运行时机与失败语义见 [4.1](#api-app-h)。
- **配置值**：配置结构体字段以 `_` 结尾、支持指定初始化器；`borrowed_text` / `borrowed_span` 字段借用调用方存储，各入口复制所借内容的时机在其所有者小节注明。
- **配置交接**：HTTP/Redis 已拥有的内部配置在注册项与连接池之间移动；跨 Worker 所需的独立副本保留。

<a id="web-borrowing"></a>

### 3.3 请求、响应与协程的借用期

- **请求视图**：`c.request()` 的 header / query / cookie / param / body 视图借用请求存储，仅在当前请求内有效；流式读取的分片只到下一次 `read()` 前有效（[7.1](#api-context-h)、[9.2](#api-streaming-h)）。
- **编译期借用防线**：返回借用视图的成员标注 `RUVIA_LIFETIMEBOUND` 并删除右值宿主重载；`borrowed_text` / `borrowed_span` 参数拒绝右值拥有容器与 `std::initializer_list`（契约见 [ruvia-http.md](ruvia-http.md#api-borrowed-text-h)）。
- **响应体所有权**：`outbound_bytes` 构造即复制视图输入、接管精确 `std::string&&` / `std::vector<std::byte>&&` / `ruvia::model_bytes&&`，或用 [`shared_bytes`](ruvia-http.md#api-outbound-bytes-h) 共享不可变缓存及其切片，不复制正文；`static_text` / `static_bytes` 只借用静态存储。
- **异步入口拥有化**：返回冷 `task` 的出站写入、文件响应与客户端请求在返回前取得输入所有权；调用方缓冲区可在 `co_await` 前释放。
- **源缓冲释放**：事务失败语句的 SQL/参数在回滚 I/O 前释放；缓存命令拥有参数后，写入/删除的源缓冲在 Redis I/O 前释放。
- **协程契约**：`task<T>` 惰性、仅右值 `co_await`，已启动任务必须等待完成（[ruvia-core.md](ruvia-core.md#api-task-h)）；`operation_options` 的超时与停止令牌规则见 [ruvia-core.md](ruvia-core.md#api-operation-options-h)。
- **请求取消**：`c.stop_token()` 观察 Worker 停止、业务期限到期、子请求取消与流式响应的客户端离开；`ruvia::db(c)`、`ruvia::redis(c)`、`c.http_client()`、`c.run_blocking()`、`c.run_blocking_joined()`、`response_stream_writer::sleep()`、`c.file()` 与 `c.static_file()` 均自动绑定该令牌及宿主 `capability_scope`。显式操作令牌不替换宿主取消。取消是协作式的，不抢占 CPU 工作，也不强制销毁协程。
- **业务期限**：设置 `server_config::handler_timeout_` 后，中间件、处理器及其子请求共用一个绝对截止时间。经请求宿主取得的 HTTP、SQL、Redis 执行器和默认阻塞任务继承剩余时间，各自的操作和阶段超时只能收紧它。SSE 成功提交、WebSocket 或隧道握手成功后，新操作不再继承业务期限；已取得的执行器和已创建的操作保留各自的选项快照。

<a id="web-errors"></a>

### 3.4 错误模型

| 结果 | 形状 | 示例 |
| --- | --- | --- |
| 正常推进 / 背压 | 状态枚举或结果类型 | `web_worker_post_result`、`blocking_result::status()`、WebSocket / 流读写状态 |
| 不可信输入的数据错误 | `tl::expected`、领域结果、`std::optional` 或状态值 | `parse_json<T>` / `parse_form<T>` 的 `tl::expected<T, model_parse_error>`、`verify_jwt` 的 `tl::expected<jwt_payload, jwt_error>`、`query<T>` / `param<T>` 的 `tl::expected<std::optional<T>, request_param_error>`、`read_json<T>` / `read_form<T>` 的 `tl::expected<T, request_bind_error>`、流读取 EOF 的 `std::nullopt`（客户端 WebSocket 未经 Close 的 EOF 例外，见 [9.3.2](#api-websocket-h)） |
| 本地配置 / 编程契约违约 | 同步抛出异常（`std::invalid_argument`、`std::logic_error`、`std::out_of_range`） | 非法 CIDR、`0` 配额、空密钥、非正超时、运行中改配置、未注册的 `worker_state<T>`、已失效/移后空壳句柄、跨 Worker 亲和违约、同车道并发重入 |
| 后端与客户端失败 | `tl::expected<T, http_client_failure>` 或类型化异常 | `http_client` 交换/读取/转发/迁移/DNS 解析返回 `http_client_failure`；`db_error`、`redis_error` 继承 `std::system_error`（见 [ruvia-db `"ruvia/entity_storage.h"`](ruvia-db.md#api-entity-storage-h)）；文本转换失败为 `conversion_error` |
| 请求处理失败 | 调用 `c.error_response(...)` / `co_await c.respond_error(...)`（[7.3](#api-http-error-h)）、`c.file()` / `c.static_file()` 结算错误 `http_response`，或抛由框架映射的异常 | 见下表 |
| 生命周期违约 | `std::terminate()` | 析构已启动未完成的 `task`、在途 I/O 期销毁独占宿主、违反 LIFO 顺序解绑 `request_state_binding` |

- **同步前置异常 vs 值错误 / 错误响应分界铁律**：即使在返回 `tl::expected`、`std::optional` 或 `task<http_response>` 的 API（如 `http_executor`、`resolve_dns`、`parse_json`、`parse_form`、`json_value::parse`、`from_json`、`c.read_json*`、`c.read_form*`、`sign_jwt*`、`verify_jwt*`、`decode_jwt_unverified`、`verify_signed_cookie_value`、`c.request().signed_cookie`、`c.file`、`c.static_file`）上，**本地程序前置条件违约**（如 `0` 配额、非正 `timeout_duration`、空或超长本地密钥、非 4xx/5xx `validation_error_status_`、未映射枚举序列化、句柄过期或移后空壳、跨 Worker 亲和违约、单车道并发重入）**一律在调用点同步抛 `std::invalid_argument` 或 `std::logic_error`**（分配失败原样传播 `std::bad_alloc`）；**仅不可信外部输入、线面协议畸形、对端拒绝或远端运行时故障**以 `tl::expected`、`std::nullopt` 返回，或由 `c.file()` / `c.static_file()` 结算为错误 `http_response`（经 `on_error` 渲染）。

`c.respond_error(...)` 或中间件/处理器抛出的异常按下表转换为响应，再交给匹配前缀最长的 `on_error` 处理器（无处理器时直接写默认 `application/problem+json` 错误体，格式见 [7.3](#api-http-error-h)）：

| 失败来源 | 响应状态 | `code` | 附加行为 |
| --- | --- | --- | --- |
| `http_error_view` / `http_error_value` / `request_bind_error` | 其 `status()` | 其 `code()` | 携带校验 issues 与 `accepted_codings_`（`respond_error()` / `error_response()`） |
| `http_protocol_error`（[ruvia-http.md](ruvia-http.md#api-http-protocol-h)） | 其 `status()` | 其 `code()` | `detail` 为 `what()` |
| 请求内容编码不受支持 | `415` | `unsupported_content_coding` | 写 `Accept-Encoding` |
| 限流拒绝（[8.3](#api-rate-limiting-h)） | `429` | `too_many_requests` | 写限流响应头 |
| 入站缓冲预算超限（`inbound_buffer_limit_error`，派生自 `std::bad_alloc`） | `503` | `inbound_buffer_limit` | 普通分配失败不归为预算超限 |
| `blocking_operation_rejected`（[ruvia-core.md](ruvia-core.md#api-blocking-pool-h)） | `503` | `blocking_pool_unavailable` | — |
| 其他任何异常 | `500` | `internal_error` | 不回显 `what()`；`c.exception()` 保留原异常；未配置 `on_error` 时经 `report_unhandled_failure` 上报 |

- **处理器自身失败**：`on_error` 处理器再抛上表中的已知异常时，按同一规则写默认错误体与相应协议首部（包括 `415` 的 `Accept-Encoding` 和 `429` 的限流首部），不上报未处理故障；入站请求取消直接传播。其他异常上报并写 `500 error_handler_failed`，不递归调用处理器。
- **已提交输出**：流式响应或协议升级一经提交，后续异常不再改写响应，连接被关闭。
- **启动失败**：`application::run()` 把首个失败重抛给调用方（规则见 [4.1](#api-app-h)），调用方用 `exception_text()`（[7.3](#api-http-error-h)）打印。
- **后台故障**：脱离请求的未捕获异常经 core 的 `report_unhandled_failure`（[ruvia-core.md](ruvia-core.md#api-failure-report-h)）带限流上报。

---

<a id="web-runtime"></a>

## 4. 应用与 Worker 运行时

`application` 是框架模式的进程级入口：持有配置、业务 worker、生命周期钩子与注册客户端。本章覆盖应用配置面、环境变量、跨 worker 投递与 worker 级资源访问；监听/服务器配置聚合见 [第 5 章](#web-server)，分发配置（中间件、错误处理器、限流）见 [`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)。

<a id="api-app-h"></a>

### 4.1 `"ruvia/app.h"` —— 应用单例与启动主链

源码：[../ruvia-web/include/ruvia/app.h](../ruvia-web/include/ruvia/app.h)

**定位要点**

- **单例**：`ruvia::app()` 返回进程唯一的 `application&`；类不可构造、复制，所有配置入口均为左值限定（`&`）。
- **控制器发现**：声明宏登记在唯一应用上，不触发进程环境读取或 TLS 初始化。首次启用路由时封存控制器集合；只服务连接或请求流时不构造全局控制器。首次动态加入路由监听与启动时使用相同的路由规则和每 Worker 实例隔离。
- **两类配置**：普通 setter 与继承自 `dispatch_configuration<application>` 的分发配置只接受停机态应用，运行中调用抛 `std::logic_error`；继承自 `listener_controls` 的运行期监听控制（[`"ruvia/http_server.h"`](#api-http-server-h)）只接受运行中的应用。
- **`run()` = start + wait**：绑定并服务到 `request_stop()`，所有 worker 退役后返回；可在返回后再次 `run()`。首个准备/启动/worker 失败重抛给调用方（由调用方打印）；被它取代的后续失败写到 stderr，同类 worker 失败合并成一行并附计数。
- **停止即断连**：`request_stop()` 任意线程可调；无排空阶段——停止准入（取消待决 accept 与 QUIC 接收）→ 立即关闭全部连接（HTTP/1、HTTP/2、WebSocket、隧道不发最终响应、`GOAWAY` 或关闭握手；HTTP/3 发送 `CONNECTION_CLOSE(H3_NO_ERROR)`）→ 处理器观察到 `context::stop_token()` → 停止 worker I/O 后 join 后台操作。停机态发出的请求锁存到下次 `run()`，该次直接返回不服务；启动期间请求立即回滚启动。
- **TLS 凭据加载时机**：`append_listener()` / `set_listeners()` 只拥有配置不读文件；`run()` 在启动 worker 前加载并校验 TLS 凭据，失败从 `run()` 传播。替换已暂存的监听配置会清除其秘密并关闭任何未被消费的继承 socket。
- **失败与重试**：加载暂存监听失败时，不保留该批的部分结果，之前已加载且未被替换的监听仍有效。凭据材料和继承句柄不能重复消费，修正加载失败的配置后须重新提交。整批加载成功后，即使后续启动失败，也可以用已加载定义再次运行。

**使用指引**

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
- **注册别名位置**：`app.install(ruvia::use_http_client(config))` 直接取 `http_client_config`，其 `alias_` 也是独立多 origin `http_client` 的选择键；SQL 数据库与 Redis 连接池注册位于 `ruvia::db`，经 `app.install(ruvia::use_db(...))`（[ruvia-db.md](ruvia-db.md#api-db-executor-h)）/ `app.install(ruvia::use_redis(...))`（[ruvia-db.md](ruvia-db.md#api-redis-executor-h)）挂载。
- **回调整体替换**：`set_callbacks()` 每次替换整组 [`http_server_callbacks`](#api-http-server-h)，未列出的成员随之清除；旧集合在释放应用配置锁后析构，目标析构函数可调用 `request_stop()` 或查询应用状态。`clear_start_hooks()` / `clear_stop_hooks()` 同样在解锁后析构旧钩子。
- **错误处理器**：全局与前缀作用域 `on_error` / `on_error_at` / `on_not_found` / `on_not_found_at` 来自 `dispatch_configuration`（[`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)），处理器类型与 `http_error_view` / `http_error_value` 契约见 [`"ruvia/http_error.h"`](#api-http-error-h)。
- 示例：[../examples/runtime_ops.cpp](../examples/runtime_ops.cpp)、[../examples/workers_blocking.cpp](../examples/workers_blocking.cpp)。

#### 4.1.1 配置类型

**`enum class process_signal_handler_policy : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `external_owner` | 默认；应用不安装信号处理，由外部负责 |
| `install` | `run()` 安装 `SIGINT`/`SIGTERM` 处理器，触发 `request_stop()` |

**`application_worker_config`** —— `application::run()` 拥有的 worker；独立宿主（`http_server`、`http_server_group`）运行在调用方循环上，无对应配置。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `worker_count_` | `std::size_t` | `(std::max)(1U, std::thread::hardware_concurrency())` | 业务 worker 数，各有事件循环，连接固定在接收它的 worker。POSIX：每个 worker 在自身循环 accept，macOS 共享 TCP 接入队列，其他平台各自绑定；Windows：每个应用一个 acceptor 线程独占全部监听（`SO_EXCLUSIVEADDRUSE`），把 socket 交给连接最少的 worker，队列放不下则关闭并计入 `connections_refused_` |
| `process_signal_handlers_` | `process_signal_handler_policy` | `process_signal_handler_policy::external_owner` | 见上 |
| `worker_queue_capacity_` | `std::size_t` | `1024` | 每个 worker 跨线程任务队列上限；`0` 或超过 `SIZE_MAX / 2` 时，`set_workers()` 抛 `std::invalid_argument` |

**`static_root_publisher_config`**（定义于 [`"ruvia/static_root.h"`](#api-static-root-h)）—— `application::set_static_root` 与独立 `static_root_publisher` 共用的文档根配置；默认按 `refresh_interval_` 后台周期性重建索引并向所有 worker 发布共享快照，设为 `std::nullopt` 时关闭定时刷新（独立 [`static_root_snapshot`](#api-static-root-h) 无刷新器，保持不可变）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `root_` | `std::filesystem::path` | `{}` | 根目录，不能为空；与 `static_root_snapshot` 一样，路径含 NUL 时同步抛 `std::invalid_argument` |
| `static_options_` | `static_root_options`（[`"ruvia/static_root.h"`](#api-static-root-h)） | `{}` | 索引选项 |
| `refresh_interval_` | `std::optional<timeout_duration>` | `std::chrono::seconds(1)` | 刷新间隔（`std::nullopt` 禁用周期刷新）；失败计入 `http_server_stats::document_root_refresh_failures_`，旧快照保持生效 |
| `precompress_gzip_` | `bool` | `false` | 预生成 gzip 变体 |
| `precompress_brotli_` | `bool` | `false` | 预生成 br 变体 |
| `precompress_zstd_` | `bool` | `false` | 预生成 zstd 变体 |
| `precompress_min_bytes_` | `std::size_t` | `1024` | 预压缩下限 |
| `precompress_max_bytes_` | `std::size_t` | `std::size_t{256} * 1024` | 预压缩上限 |

**`using app_hook = move_only_function<void()>;`** —— 自包含的启动/停止回调，在 `run()` 调用线程执行；钩子值拥有可调用对象，其捕获的引用须活过注册的钩子。调用空钩子是编程错误，抛 `std::logic_error`；空函数指针与目标析构重入契约同 `access_log_callback`（[`"ruvia/server_observation.h"`](#api-server-observation-h)）。

#### 4.1.2 `class application final : public listener_controls, public dispatch_configuration<application>`

继承成员：`listener_controls` 的 `prepare_listeners`、`add_listener`、`remove_listener`、`wait_connections_closed`、`replace_tls_identities`、`close_connection`、`duplicate_listener_sockets`（非 Windows）、`stats`，见 [`"ruvia/http_server.h"`](#api-http-server-h)；运行中可用，增删的监听在之后的 `run()` 中保持。`stats()` 在 `run()` 启动 worker 前与返回后全为零，可在停止钩子中安全调用。`dispatch_configuration<application>` 的 `install`、`use`（类型模板与按值实例重载）、`use_at`（类型模板与按值实例重载）、`use_worker_state`、`on_error` / `clear_error_handler` / `on_error_at`、`on_not_found` / `clear_not_found_handler` / `on_not_found_at`、`set_rate_limit` / `clear_rate_limit` 见 [`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)，仅停机态可用。

配置、启动与停止入口均为 `&` 限定：应用是进程单例，只能经 `app()` 返回的左值配置与驱动，不可对右值 `application` 表达式调用。

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND` | 应用的 [`env`](#api-env-h)（`const&& = delete`） |
| `application& load_dotenv(dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 加载可执行文件旁 `.env` 到应用 `env` |
| `application& load_dotenv(const std::filesystem::path& path, dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 加载指定文件 |
| `application& set_workers(application_worker_config config) & RUVIA_LIFETIMEBOUND` | 整体校验并替换 worker 配置 |
| `application& set_server_config(server_config config) & RUVIA_LIFETIMEBOUND` | 服务器运行期配置，见 [`server_config`](#api-http-server-h) |
| `application& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND` | 追加单个监听配置；重复端点抛 `std::invalid_argument`，不改变已暂存配置 |
| `application& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND` | 原子替换整组已暂存监听配置（支持花括号列表、`std::span`、`std::vector` / `std::array` 左值）；空列表或验证失败抛 `std::invalid_argument`，不改变已暂存配置；清空用 `clear_listeners()` |
| `application& clear_listeners() & RUVIA_LIFETIMEBOUND` | 清空全部已暂存监听配置，清除凭据秘密并关闭未消费的继承 socket |
| `application& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND` | 启用静态文件文档根 |
| `application& clear_static_root() & RUVIA_LIFETIMEBOUND` | 禁用静态文件文档根 |
| `application& set_blocking_pool(blocking_pool_options config) & RUVIA_LIFETIMEBOUND` | 配置进程级普通线程池（[`blocking_pool_options`](ruvia-core.md#api-blocking-pool-options-h)），容量计算溢出时在配置阶段抛 `std::invalid_argument`；各 worker 借用它执行 `run_blocking()`、文件读取、大缓冲响应压缩、文档根刷新、注册客户端的 DNS 查询、TLS 准备与数据库原生启动步骤。默认启用、按 CPU 有界定额；`run()` 在首个请求前启动线程；普通 `run_blocking()` 可调用对象在 worker 停止后不等待；客户端已启动的不可抢占准备必须 join 后才结束取消 |
| `application& disable_blocking_pool() & RUVIA_LIFETIMEBOUND` | 显式禁用：`run_blocking()` 报告 `blocking_status::unavailable`；超过 `sync_bytes_` 的缓冲响应保持 identity（拒绝 identity 则 406）；文件响应在响应头前回 503；配置了文档根或主机不是 IP 字面量的注册客户端时 `run()` 失败。TLS 凭据／默认 CA 准备及数据库原生启动也需要池，缺池在对应异步准备中失败，不同步回退（[11.1](#api-client-transport-config-h)、[`ruvia-db.md`](ruvia-db.md#api-db-executor-h)）。Windows 明文 TCP 上大于 16 KiB 的单范围文件仍走 `TransmitFile` |
| `application& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND` | 可信代理集合（地址或 CIDR，如 `"10.0.0.0/8"`、`"2001:db8::/32"`、`"127.0.0.1"`）；格式错误在配置时抛 `std::invalid_argument`。默认空（安全默认）。客户端取转发列表中最后一个不可信跳；不命名 IP 的跳（无 RFC 7239 `for`、`unknown`、混淆名）终止遍历，`client()` 取其后最近的可信地址或 `remote()` |
| `application& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND` | 清空，不信任任何转发头 |
| `application& set_callbacks(http_server_callbacks callbacks) & RUVIA_LIFETIMEBOUND` | 整体替换宿主回调集，空成员即清除；运行中抛 `std::logic_error`；`application` 保存回调原型供各 Worker 共享调用（所有回调均在连接所属单线程 Worker 事件循环上运行）；监听服务需要的 `request_stream_` / `connection_` 缺失时 `run()` 抛 `std::invalid_argument` |
| `application& add_start_hook(app_hook hook) & RUVIA_LIFETIMEBOUND` | 追加启动钩子：传入空 `app_hook{}` 在注册期同步抛 `std::invalid_argument`（清空须调 `clear_start_hooks()`）；由 `application` 持久持有（跨多次 `run()` 保留直至 `clear_start_hooks()` 清空），在每次 `run()` 周期内于 `run()` 调用线程上按注册顺序调用一次（worker 能力就绪后、TCP 准入前）；若某钩子抛异常则已运行的钩子不重跑，立即回滚启动 |
| `application& add_stop_hook(app_hook hook) & RUVIA_LIFETIMEBOUND` | 追加停止钩子：传入空 `app_hook{}` 在注册期同步抛 `std::invalid_argument`；由 `application` 持久持有（跨多次 `run()` 保留直至 `clear_stop_hooks()` 清空），在所有 worker 已被告知停止（准入关闭、连接关闭中）后、join 运行时前于 `run()` 调用线程按注册顺序调用一次（启动取消或启动钩子失败时也运行）；异常仅上报而不重抛、不中断后续清理 |
| `application& clear_start_hooks() & RUVIA_LIFETIMEBOUND` | 清空启动钩子，解锁后析构 |
| `application& clear_stop_hooks() & RUVIA_LIFETIMEBOUND` | 清空停止钩子，解锁后析构 |
| `application& add_background_task(app_background_task task) &` | 在停止态登记 `task<void>(web_worker_context&)`。启动钩子成功后、TCP 开始接入前，在应用 Worker 上启动。任务可通过 `stop_token()` 响应停机，宿主等待任务退出。 |
| `application& clear_background_tasks() &` | 在停止态清空已登记的后台任务。运行中添加或清空均抛 `std::logic_error`。 |
| `.install(ruvia::use_http_client(config))` / `.install(ruvia::clear_http_clients())` | 按 `alias_` 注册每 Worker 出站 HTTP 客户端或清除所有 HTTP 注册，见 [`"ruvia/http_client_types.h"`](#api-http-client-types-h) |
| `void require_stopped(const char* running_message = "cannot configure capability while app is running") const` | 停机态配置守卫（运行中抛 `std::logic_error`） |
| `[[nodiscard]] worker_capability_catalog capabilities() const`<br>`[[nodiscard]] bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &` | 停机态取[能力目录](#api-worker-capability-h)快照并条件发布；若其他注册已替换快照，返回 `false` 且不覆盖新配置。两者在运行态均抛 `std::logic_error` |
| `void run() &` | 启动并阻塞服务，详见定位要点 |
| `void request_stop() & noexcept` | 任意线程请求停止，详见定位要点 |
| `[[nodiscard]] ::ruvia::blocking_pool_stats blocking_pool_stats() const` | 阻塞池计数；无池或未运行时全零；任意线程。队列深度与拒绝计数是调整 `thread_count`/`queue_capacity` 的依据 |
| `[[nodiscard]] std::vector<web_worker_ref> worker_refs() const` | worker 句柄：所有 worker 就绪后（启动钩子运行前）发布，直到 `run()` 返回；否则为空 |
| `[[nodiscard]] web_worker_ref worker_for(std::uint64_t key) const` | 按 `key % worker 数` 选择 worker；未就绪时返回无效句柄 |
| `[[nodiscard]] web_worker_ref worker_for(std::string_view key) const` | 以 [`worker_selection_hash(key)`](ruvia-core.md#api-worker-ref-h) 选择，同一键稳定落到同一 worker |

#### 4.1.3 自由函数

| 声明 | 说明 |
| --- | --- |
| `application& app()` | 进程唯一应用实例 |

<a id="api-env-h"></a>

### 4.2 `"ruvia/env.h"` —— `.env` 与环境变量

源码：[../ruvia-web/include/ruvia/env.h](../ruvia-web/include/ruvia/env.h)

**定位要点**

- **不可变快照与实例隔离**：`env` 内部持有不可变透明哈希快照（`O(1)` `string_view` 查找），只加载到自身实例，从不修改进程环境；可通过 `env::from_process()` / `env::load()` 在启动期捕获进程环境变量快照，运行期读取绝不调用非线程安全的 `std::getenv()`。`app().env()`、`c.env()`（[`worker_services_access`](#api-worker-services-h)）与独立实例使用同一契约。
- **原子加载**：文件完整解析后才替换快照；被拒绝的文件不改变任何变量。格式错误抛 `std::invalid_argument`，消息含 `<path>:<line>`。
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

#### 4.2.1 枚举与选项

**`enum class dotenv_existing_variable_policy : std::uint8_t`**：`preserve`（保留先前加载的值）、`override`（覆盖先前加载的值）。

**`enum class dotenv_missing_file_policy : std::uint8_t`**：`ignore`（文件不存在时直接返回，不改变实例）、`require`（文件不存在时抛 `std::runtime_error`）。文件存在但不可读时两种策略都抛 `std::runtime_error`。

**`dotenv_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `existing_variables_` | `dotenv_existing_variable_policy` | `dotenv_existing_variable_policy::preserve` | 与先前加载变量冲突的处理 |
| `missing_file_` | `dotenv_missing_file_policy` | `dotenv_missing_file_policy::ignore` | 文件缺失的处理 |

#### 4.2.2 `class env final`

不可拷贝、支持 `noexcept` 移动；视图借用当前快照（`get()` 删除 `const&&` 重载），变更接口为 `&` 限定。

| 声明 | 说明 |
| --- | --- |
| `env()` | 空实例 |
| `~env()` | 析构，此后全部 `get()` 视图失效 |
| `static env from_process()` | 捕获当前进程环境变量的不可变哈希快照（应在单线程启动期调用） |
| `static std::optional<std::chrono::milliseconds> parse_duration_ms(std::string_view value) noexcept` | 直接解析时长文本；空值、负数、小数、未知单位或溢出返回 `std::nullopt` |
| `static env load(dotenv_options options = {})`<br>`static env load(const std::filesystem::path& path, dotenv_options options = {})` | 合并进程环境变量与 `.env` 文件构造快照（默认进程环境变量优先于 `.env`，受 `options.existing_variables_` 控制） |
| `env(const env&) = delete` / `env& operator=(const env&) = delete` | 禁止复制 |
| `env(env&&) noexcept` / `env& operator=(env&&) noexcept` | 转移底层不可变快照所有权；移走后源对象上 `get()` 安全返回 `std::nullopt`（`loaded() == false`、`size() == 0`、`empty() == true`），禁止在未重赋值的移后对象上调用 `load_process()` / `set()` / `load_dotenv()` 修改器 |
| `env& load_process(dotenv_existing_variable_policy policy = dotenv_existing_variable_policy::override) & RUVIA_LIFETIMEBOUND` | 捕获进程环境变量并合入当前快照；非法 `policy` 枚举同步抛 `std::invalid_argument` |
| `env& set(std::string_view name, std::string_view value, dotenv_existing_variable_policy policy = dotenv_existing_variable_policy::override) & RUVIA_LIFETIMEBOUND` | 显式设置单个变量并原子替换快照；非法 `policy`、`name` 为空/含 `'='`/含 `'\0'`/非良构 UTF-8，或 `value` 含 `'\0'`/非良构 UTF-8 时同步抛 `std::invalid_argument` |
| `env& load_dotenv(dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 读取可执行文件所在目录的 `.env` |
| `env& load_dotenv(const std::filesystem::path& path, dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 读取指定文件 |
| `std::optional<std::string_view> get(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND` | 原始值视图，`O(1)` 透明查找，`const&& = delete` |
| `template <typename t_type> std::optional<std::remove_cvref_t<t_type>> get(std::string_view name) const&` | 类型化读取（`string_view` 重载 `noexcept RUVIA_LIFETIMEBOUND`），`const&& = delete` |
| `bool loaded() const noexcept` | 是否成功加载过进程环境或 `.env` 文件，或者调用过 `set()`；忽略缺失文件不改变此状态 |
| `std::size_t size() const noexcept` | 已加载变量数 |
| `bool empty() const noexcept` | `size() == 0` |

<a id="api-web-worker-h"></a>

### 4.3 `"ruvia/web_worker.h"` —— 跨线程任务投递

源码：[../ruvia-web/include/ruvia/web_worker.h](../ruvia-web/include/ruvia/web_worker.h)

**定位要点**

- **句柄**：`web_worker_ref` 由 `application::worker_refs()` / `worker_for()` 返回，持有稳定终端端点；服务器关闭时端点关闭，持有句柄不会延长服务器或其 io_context 寿命。默认构造为空句柄。
- **投递**：`post(fn)` 从任意线程把 `task<void>(web_worker_context&)` 投到该 worker；返回 `web_worker_post_result`（即 [`post_result<task<void>(web_worker_context&)>`](ruvia-core.md#api-delivery-result-h)，状态 `post_status::accepted` / `queue_full` / `stopping`，被拒时交还可调用对象）。空句柄以 `stopping` 拒绝。
- **等待终态**：`submit(fn)` 复用 `post(fn)` 的队列和退回规则，接纳时交付 [`root_task<void>`](ruvia-core.md#api-event-loop-ref-h)。只允许在其他线程等待。作业和上下文销毁后才发布终态；异常由 `take_value()` 原样重抛，不使 Worker 失败，未观察的异常记入诊断。停机丢弃未启动作业时，`take_value()` 抛 `std::system_error`（`operation_canceled`）；运行中的作业仍通过上下文的停止令牌协作收束。
- **作业上下文**：每个作业获得 `web_worker_context`，可访问 worker、该 worker 的停止令牌与 [`worker_services_access`](#api-worker-services-h) 资源；执行器与客户端绑定本作业独立的操作寿命，不计入请求 I/O 指标。

```cpp
for (const auto& worker : ruvia::app().worker_refs()) {
    auto outcome = worker.post([](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        ++ctx.worker_state<worker_metrics>().counter_;
        co_return;
    });
}
```

#### 4.3.1 `class web_worker_context final : public worker_services_access<web_worker_context>`

由框架构造；作业只借用它，因此不可复制、不可移动。继承 `worker_state<T>()`、`run_blocking()`、`env()`、`http_client()`、`worker_services()`（以及数据层的 `ruvia::db(ctx)`、`ruvia::redis(ctx)`，见 [4.4](#api-worker-services-h)）。

| 声明 | 说明 |
| --- | --- |
| `web_worker_context(const web_worker_context&) = delete` | 禁止复制：上下文借用 worker 拥有的状态 |
| `web_worker_context& operator=(const web_worker_context&) = delete` | 禁止复制赋值 |
| `web_worker_context(web_worker_context&&) = delete` | 禁止移动：上下文地址在作业期间固定 |
| `web_worker_context& operator=(web_worker_context&&) = delete` | 禁止移动赋值 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 作业所在核心 worker（[`worker_ref`](ruvia-core.md#api-worker-ref-h)） |
| `const worker_ref& worker() const&& = delete` | 禁止从临时上下文借用 |
| `[[nodiscard]] ::ruvia::stop_token stop_token() const noexcept` | worker 停止令牌 |
| `[[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept` | 与 `stop_token()` 同返 Worker 级停机令牌（满足 `worker_services_access` 宿主协议） |

#### 4.3.2 类型别名与统计

| 声明 | 说明 |
| --- | --- |
| `using web_worker_post_result = post_result<task<void>(web_worker_context&)>;` | `post()` 结果 |
| `using web_worker_submit_result = delivery_result<move_only_function<task<void>(web_worker_context&)>, post_status, post_status::accepted, root_task<void>>;` | `submit()` 结果：未接纳时退回原可调用对象；接纳时以 `take_value()` 提取 `root_task<void>` |

**`web_worker_stats`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `accepted_` | `std::uint64_t` | `0` | 被接纳的投递数 |
| `queue_full_` | `std::uint64_t` | `0` | 因队列满被拒数 |
| `worker_stopping_` | `std::uint64_t` | `0` | 因 worker 停止被拒数 |
| `completed_` | `std::uint64_t` | `0` | 已结束作业数 |
| `failed_` | `std::uint64_t` | `0` | 以异常结束的作业数 |
| `outstanding_` | `std::size_t` | `0` | 当前在途（已预留未结束）作业数 |

#### 4.3.3 `class web_worker_ref final`

| 声明 | 说明 |
| --- | --- |
| `web_worker_ref() noexcept = default` | 空句柄 |
| `[[nodiscard]] bool valid() const noexcept` | 指向存活的 worker 端点 |
| `[[nodiscard]] bool accepting() const noexcept` | 当前接纳投递 |
| `[[nodiscard]] bool is_current() const noexcept` | 调用线程即该 worker |
| `[[nodiscard]] worker_id id() const noexcept` | worker ID；空句柄为 `0` |
| `[[nodiscard]] web_worker_stats stats() const noexcept` | 投递计数；空句柄全零 |
| `template <typename fn_type> requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>> [[nodiscard]] web_worker_post_result post(fn_type&& fn) const` | 投递作业；对 `!valid()` 空句柄不抛异常，直接以 `post_status::stopping` 退回原负载；被接纳闭包由目标 Worker 队列与 `task_group` 持有并在该 Worker 线程最多调用一次（排队期遇停机则不执行即在 Worker 线程销毁；协程未捕获异常触发 `worker_runtime::fail`） |
| `template <typename fn_type> requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>> [[nodiscard]] web_worker_submit_result submit(fn_type&& fn) const` | 与 `post()` 接受相同签名并遵守同一持有/单次执行契约；空可调用对象同步抛 `std::invalid_argument`；接纳后返回 `root_task<void>`（排队期遇停机丢弃时以 `std::errc::operation_canceled` 的 `std::system_error` 失败结算，协程异常经 `take_value()` 重抛而不使 Worker 失败） |

**`call(fn, operation_options = {})`**：创建冷任务，在等待它的 Worker 上接收 `fn(web_worker_context&) -> task<T>` 的结果（含 `void`）或异常。未启动即丢弃不投递。目标 Worker 持有作业和上下文至任务结束，业务异常交还调用方，不使 Worker 失败。排队、超时、取消和拒绝的语义与 [`call_on`](ruvia-core.md#api-task-combinators-h) 一致：等待结束不代表已经开始的远端操作被撤销，不能让回调借用可能先结束的请求或栈帧。

<a id="api-worker-services-h"></a>

### 4.4 `"ruvia/worker_services.h"` —— Worker 级资源访问

源码：[../ruvia-web/include/ruvia/worker_services.h](../ruvia-web/include/ruvia/worker_services.h)

**定位要点**

- **共享基类**：`context`、`upgraded_context`、`request_stream`、`web_worker_context` 与独立的 [`worker_capability_runtime`](#api-worker-capability-h) 公有继承 CRTP 基类 `worker_services_access<host>`，各能力只定义一次；构造函数私有，仅宿主类型可派生。
- **绑定与 `const` 正确性**：客户端句柄与阻塞卸载绑定宿主的操作寿命与 `stop_token()`。`http_client`、`run_blocking`、`run_blocking_joined` 与 `env` 只对左值宿主提供。可变宿主 `worker_services() &` 返回 `worker_services`（提供可变 `worker_state<T>()`），只读宿主 `worker_services() const&` 返回 `const_worker_services`（仅提供 `const T& worker_state<T>()`，`worker_services` 可隐式转为 `const_worker_services`）。在 [`router::dispatch()`](#api-router-h) 中解析 router 借入的状态与客户端。数据层的 [`ruvia::db(host)`](ruvia-db.md#api-db-executor-h) / [`ruvia::redis(host)`](ruvia-db.md#api-redis-executor-h) 自由函数直接消费任意 `worker_services_access<host>` 宿主（含 `const` 宿主）。
- **worker 状态**：`worker_state<T>()` 借用本 worker 的实例，绝不交给其他 worker；未注册类型抛 `std::logic_error`；只在左值宿主提供（右值重载 `= delete`）。配方注册见 [`dispatch_configuration::use_worker_state`](#api-dispatch-configuration-h)（独立 `router` / `test_app` 也支持借入已有对象的 `bind_worker_state`）。

**`enum class blocking_cancellation : std::uint8_t`**：`run_blocking` / `run_blocking_joined` 的取消继承策略：`inherit`（默认，继承业务期限并合并宿主 `stop_token()` 与 `options.stop_token_`）与 `worker_only`（仅响应 Worker 停机和显式操作选项，不继承单请求取消或期限，适合共享后台缓存刷新）。`run_blocking_joined` 中已经开工的任务仍须等它执行结束。`application::disable_blocking_pool()` 时操作返回 `blocking_status::unavailable`，不提交可调用对象。

```cpp
auto result = co_await c.run_blocking([path = std::string(path)] { return read_report(path); },
    {.timeout_ = std::chrono::seconds(5)});
if (result.failed()) { /* 处理执行异常 */ }
else if (!result.ok()) { /* 按状态处理未交付结果 */ }
```

#### 4.4.1 `type_key<T>()`、`worker_client_registry_view`、`const_worker_services` 与 `worker_services`

| 声明 | 说明 |
| --- | --- |
| `template <typename t_type> [[nodiscard]] const void* type_key() noexcept` | 无 RTTI 跨边界稳定类型键（对 `std::remove_cvref_t<t_type>` 唯一） |

**`class worker_client_registry_view final`**（一个 Worker 拥有的完整客户端注册表集合或 `router` 借入客户端集合的可拷贝视图）：

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] static constexpr worker_client_registry_view detached() noexcept` | 无绑定能力的占位空视图 |
| `[[nodiscard]] constexpr bool attached() const noexcept` | 是否绑定了借入客户端或非空 Worker 能力扩展 |
| `[[nodiscard]] constexpr bool has_borrowed() const noexcept` | 是否含 `router` / `test_app` 显式借入客户端覆盖层 |
| `template<class T> const T* borrowed_extension(std::string_view alias) const noexcept` | 按客户端类型与别名查找借入客户端，未命中返回 `nullptr` |
| `template<class T> T* capability_registry() const noexcept` | 查找当前 Worker 的 `T` 类型能力，未命中返回 `nullptr`；不可带出宿主寿命或跨 Worker 使用 |
| `[[nodiscard]] http_executor http_client(capability_scope& capability_scope, const stop_token& stop_token) const`<br>`[[nodiscard]] http_executor http_client(std::string_view alias, capability_scope& capability_scope, const stop_token& stop_token) const` | 解析默认 `"default"` 或指定别名出站 HTTP 客户端并绑定 `capability_scope` 与 `stop_token`；未配置或正在关闭抛 [`http_client_error`](#api-http-client-types-h)（`not_configured` / `closing`） |

**`class const_worker_services final`** 与 **`class worker_services final`**（借用宿主的只读/可变 Worker 级资源视图，不得超过宿主寿命）：

| 声明 | 说明 |
| --- | --- |
| `template <typename state_type> [[nodiscard]] const std::remove_const_t<state_type>& const_worker_services::worker_state() const`<br>`template <typename state_type> [[nodiscard]] state_type& worker_services::worker_state() const` | 取本 Worker 的已注册实例；未注册类型同步抛 `std::logic_error` |
| `run_blocking(callable, options = {}) const` / `run_blocking(callable, blocking_cancellation, options = {}) const`<br>`run_blocking_joined(callable, options = {}) const` / `run_blocking_joined(callable, blocking_cancellation, options = {}) const` | 卸载至阻塞池并绑定 `capability_scope()`；非法 `blocking_cancellation` 枚举值同步抛 `std::invalid_argument` |
| `[[nodiscard]] const ruvia::env& env() const noexcept` | 应用 [`env`](#api-env-h)；宿主无环境绑定（如独立 `http_server` / `router::dispatch`）时返回空 `env` |
| `[[nodiscard]] http_executor http_client() const` / `http_client(std::string_view alias) const` | 绑定宿主 `capability_scope()` 与 `stop_token()` 的出站客户端句柄；未配置或关闭抛 `http_client_error` |
| `[[nodiscard]] constexpr worker_client_registry_view client_registries() const noexcept` | 客户端注册表视图 |
| `[[nodiscard]] ::ruvia::capability_scope& capability_scope() const noexcept` | 宿主操作寿命作用域 |
| `[[nodiscard]] ::ruvia::request_io_metrics* io_metrics() const noexcept` | 请求出站 I/O 计数表（`web_worker_context` 投递作业为 `nullptr`） |
| `[[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept` | 宿主取消令牌 |
| `[[nodiscard]] operation_deadline handler_deadline() const noexcept` | 当前业务绝对期限；未设置、已交接长连接或普通 Worker 投递作业时无界 |
| `[[nodiscard]] const worker_ref& worker() const noexcept` | 所属 Worker 句柄 |
| `[[nodiscard]] constexpr worker_services::operator const_worker_services() const noexcept` | `worker_services` 向只读 `const_worker_services` 零开销隐式转换 |

#### 4.4.2 `template <typename host_type> class worker_services_access`

| 声明 | 说明 |
| --- | --- |
| `template <typename state_type> [[nodiscard]] state_type& worker_state() & RUVIA_LIFETIMEBOUND`<br>`template <typename state_type> [[nodiscard]] const std::remove_const_t<state_type>& worker_state() const& RUVIA_LIFETIMEBOUND` | 本 worker 的已注册实例；未注册类型同步抛 `std::logic_error`（`const` 宿主只返回 `const T&`；`&&` 与 `const&&` 均 `= delete`） |
| `template <blocking_callable callable_type> [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, operation_options options = {}) const&`<br>`template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type> [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, cancellation_type cancellation, operation_options options = {}) const&` | 卸载至阻塞池；非法 `cancellation` 枚举同步抛 `std::invalid_argument`（`const&& = delete`）；`operation_options` 见 [`"ruvia/operation_options.h"`](ruvia-core.md#api-operation-options-h) |
| `template <blocking_callable callable_type> [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, operation_options options = {}) const&`<br>`template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type> [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, cancellation_type cancellation, operation_options options = {}) const&` | 卸载至阻塞池并在取消/超时后等待已启动任务结束再返回；非法 `cancellation` 枚举同步抛 `std::invalid_argument`（`const&& = delete`） |
| `[[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND` | 应用 [`env`](#api-env-h)（`const&& = delete`）；宿主无环境时为空 `env` |
| `[[nodiscard]] http_executor http_client() const& RUVIA_LIFETIMEBOUND` | 默认别名出站客户端（[`"ruvia/http_client.h"`](#api-http-client-h)）；未配置或关闭抛 `http_client_error` |
| `[[nodiscard]] http_executor http_client(std::string_view alias) const& RUVIA_LIFETIMEBOUND` | 指定别名 |
| `http_executor http_client() const&& = delete` / `http_executor http_client(std::string_view) const&& = delete` | 禁止从临时宿主取：句柄绑定宿主的操作寿命 |
| `[[nodiscard]] ruvia::worker_services worker_services() & noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] ruvia::const_worker_services worker_services() const& noexcept RUVIA_LIFETIMEBOUND` | 提取宿主的资源视图，供 `ruvia::db`、`ruvia::redis` 及下游能力扩展接入（`&&` 与 `const&&` 均 `= delete`） |

`http_client` 在库内为每种宿主实例化定义；SQL / Redis 执行器经 [`ruvia::db(host)`](ruvia-db.md#api-db-executor-h) 与 [`ruvia::redis(host)`](ruvia-db.md#api-redis-executor-h) 解析。

<a id="api-worker-capability-h"></a>

### 4.5 `"ruvia/worker_capability.h"` —— 可插拔 Worker 能力扩展契约

源码：[../ruvia-web/include/ruvia/worker_capability.h](../ruvia-web/include/ruvia/worker_capability.h)

`worker_capability_catalog` 按类型保存每 Worker 的构造工厂，可独立使用，也可通过 `application` / `test_app` 的 `capabilities()` 取得可单独编辑的快照。`provide<T, Providers...>(factory)` 注册或替换 `T`；`Providers...` 是显式依赖，顺序即工厂参数顺序。`compile()` 在调用任何工厂前拒绝缺失依赖、自依赖与环（`std::invalid_argument`），生成不可变的 `worker_capability_plan`；同时就绪的能力按注册顺序启动。复制或继续修改目录不改变已编译的计划。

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

ruvia::task<void> run_on_worker(ruvia::event_loop_ref loop, std::size_t& result) {
    ruvia::worker_capability_catalog catalog;
    catalog.provide<reporter, counters>([&result](const ruvia::worker_capability_context&, counters& source) {
        return std::make_unique<reporter>(source, result);
    });
    catalog.provide<counters>([](const ruvia::worker_capability_context&) {
        return std::make_unique<counters>();
    });
    ruvia::worker_capability_runtime runtime(loop, catalog.compile());
    co_await runtime.start();
    ++runtime.client_registries().capability_registry<counters>()->completed;
    co_await runtime.stop();
}
```

- **工厂与寿命**：目录拥有工厂，工厂应可作为 `const` 调用，返回非空 `std::unique_ptr<T>`。`worker_capability_context::loop_` 在实例析构前有效，`http_client_worker_` 只在构造期间借用。工厂可借用上游 `Providers&...` 至自身汇合完成。构造阶段只建立实例，不启动异步工作；构造失败时按逆序析构已建实例。
- **启动与停机**：`T` 提供 `void close_now() noexcept`，可选 `task<void> connect()`、`task<void> join()`（需先退休操作域时用 `join_after_operations()`）。在所属 Worker 上 `co_await runtime.start()`，按依赖顺序建连；失败或启动中调用 `close_now()` 时立即关闭所有能力，逆序汇合后传播启动错误。正常 `close_now()` 立即中断没有依赖方的能力；`co_await runtime.stop()` 等本运行时的操作域退休，逆序关闭并汇合，上游直到所有依赖方汇合后才关闭。`start()` 和 `stop()` 不可重叠；成功启动后必须在析构前完成 `stop()`，业务异常出口也一样。多次完成后的 `stop()` 不重复汇合。
- **组合后端**：目录与宿主共用 `.install(ruvia::use_http_client(...))`、`.install(ruvia::use_db(...))`、`.install(ruvia::use_redis(...))`，同别名替换保留位置。仅使用 Redis 查询缓存的数据库依赖 Redis，换用自定义缓存或移除最后一个 Redis 缓存配置后不再依赖。独立运行时可传第三个构造参数 `http_client_worker_config`；启动后用 `runtime.http_client(alias)`、`ruvia::db(runtime)`、`ruvia::redis(runtime)`，与请求共用执行器及操作域契约。
- **原子发布**：`update_worker_capabilities(host, change)` 在锁外调用 `change(worker_capability_catalog&)`，配置或分配失败不影响原目录。应用锁内只校验停机状态与快照身份并交换；并发写入冲突会基于新快照重放，`change` 应无外部副作用。不可重放时用 `auto old = host.capabilities(); auto next = old;`，修改 `next` 后检查 `host.try_set_capabilities(old, std::move(next))`。见[成组注册别名示例](../examples/redis_core.cpp)。

| 符号 / 声明 | 说明 |
| --- | --- |
| `inline constexpr std::string_view default_capability_alias = "default";` | 无参查找默认别名 |
| `void validate_capability_alias(std::string_view alias, const char* empty_message)` | `alias.empty()` 时同步抛 `std::invalid_argument(empty_message)` |
| `template <typename storage_type> struct named_capability_definition final` | 命名能力配置项：`using config_storage_type = storage_type;`、`std::string alias_;`、`storage_type config_;` |
| `catalog.updated_definitions<T, Factory>(definition)` | 从 `T` 的 `Factory::definitions_` 构建新的命名配置集合，按 `definition.alias_` 原位替换或追加；空别名抛 `std::invalid_argument`，工厂类型不符抛 `std::logic_error` |
| `template <typename entries_type> void validate_capability_aliases(const entries_type& entries, const char* empty_message, const char* duplicate_message)` | 零分配校验整组启动别名非空且无重复，失败抛 `std::invalid_argument` |
| `class named_capability_index final` | 启动期一次性构建的只读排序索引：`void build(std::initializer_list<std::string_view> aliases)`、`template <typename entries_type> void build(const entries_type& entries)`、`[[nodiscard]] std::optional<std::size_t> find(std::string_view alias) const noexcept`（零分配二分查找）、`[[nodiscard]] std::optional<std::size_t> default_index() const noexcept` |
| `worker_capability_catalog` | `provide<T, Providers...>(factory)`、`erase<T>()`、`install(installer)` 均返回目录引用；`compile() const` 返回计划；`try_swap(expected, replacement)` 仅当快照相同才与 `replacement` 交换，独立目录的并发写入须自行同步 |
| `worker_capability_runtime(event_loop_ref loop, worker_capability_plan plan[, const http_client_worker_config&])` | 不可复制或移动；`start()` / `stop()` 返回绑定寿命的 `task<void>`，`close_now() noexcept` 同步请求关闭，`has_live_peer_dependencies()` 标识已启动且存在依赖的运行时 |
| `runtime.client_registries() const&` | 就绪前与关闭后返回分离视图；就绪时可按类型查询能力。继承 [`worker_services_access`](#api-worker-services-h) |

<a id="api-log-h"></a>

### 4.6 `"ruvia/log.h"` —— 结构化日志

源码：[../ruvia-web/include/ruvia/log.h](../ruvia-web/include/ruvia/log.h)

`logger` 是可复制的线程安全句柄。`logger_options` 指定 `min_level_`（默认 `info`）、`category_` 和 `sink_`。副本和 `with_category()` 创建的子记录器共享输出回调与级别过滤器。

- `set_level()` 修改过滤级别，`level()` 与 `enabled(level)` 查询当前设置。`log(level, message, fields)` 和 `trace`、`debug`、`info`、`warn`、`error` 接受 `log_field` 键值对；`off` 禁用输出。
- 未设置 `sink_` 时向标准错误写入带 UTC 时间的整行记录。自定义 `log_sink` 同步调用，可重入；多个线程可同时进入，须自行同步可变数据。`log_record` 的分类、消息和字段视图仅在回调期间有效。分配和回调异常传回调用方。

---

<a id="web-server"></a>

## 5. 服务器、监听、TLS、端点桥接与入站预算

`application`、`http_server` 与 `http_server_group` 共用服务器配置、监听配置与运行期监听控制。`test_app` 使用服务器配置进行内存分发，不绑定监听端口。本章还介绍原始连接分发、连接观察回调、TLS 身份与证书库、Asio 端点桥接和两级入站内存预算。

<a id="api-http-server-h"></a>

### 5.1 `"ruvia/http_server.h"` —— 服务器配置、监听控制与独立宿主

源码：[server_config.h](../ruvia-web/include/ruvia/server_config.h)（服务策略）、[listen_config.h](../ruvia-web/include/ruvia/listen_config.h)（监听与统计）、[http_server.h](../ruvia-web/include/ruvia/http_server.h)（监听控制与独立宿主）。

**定位要点**

- **一份服务器配置**：`server_config` 由每个宿主整体校验并向所有 worker 发布相同的规范化值；`std::optional` 字段为空只禁用该项策略。worker 调度不在其中（`application` 用 [`application_worker_config`](#api-app-h)，独立宿主运行在调用方循环上）。
- **一个监听描述**：`listen_config` 以 `service_` 选择明文 HTTP、HTTPS、HTTP 与 HTTPS 混合服务或原始连接。HTTP/3 只能附属 HTTPS。
- **一套运行期控制**：`listener_controls` 是多 worker 宿主（`application`、`http_server_group`）共用的运行期监听控制面；单循环 `http_server` 提供不带 `caller` 的同名成员。
- **停止即断连**：三种宿主都没有排空模式；`request_stop()` 直接断开连接，“先移除监听 → 等待连接结束 → 关闭”需用 `remove_listener` + `wait_connections_closed` 组合。

**连接收尾行为（`server_config` 所有宿主共同生效）**

- **关闭延迟（lingering close，RFC 9112 §9.6）**：关闭 HTTP/1 的最终响应与以 `GOAWAY` 结束的 HTTP/2 会话：TLS 发 `close_notify`，TCP 关闭发送侧，读取并丢弃对端输入直到其结束，最多 2 s 与 4 MiB（固定产品上限），再关闭 TCP；期间仍计为活动连接，worker 停止会关闭它。
- **超时关闭**：等待请求的连接因空闲或请求头超时关闭时发送 TLS `close_notify`（RFC 9112 §9.8）；写超时、传输错误与 `application::request_stop()` 立即关闭。
- **HTTP/2 优雅结束（RFC 9113 §6.8）**：达到 `max_requests_per_connection_` 或连接超时触发时，先发 `GOAWAY` + `PING`，`PING` 往返或 1 s（取先到者）后发最终 `GOAWAY`；超时引发的排空在最终 `GOAWAY` 处结束会话并取消仍打开的流，仍阻塞的写在超时后 2 s 关闭。HTTP/3 以 shutdown-notice 与最终 `GOAWAY` 同样处理（RFC 9114 §5.2）。
- **Linux 发送提示**：最终的缓冲明文响应可与 `FIN` 共用最后一个 TCP 段；可复用、流式与 TLS 输出不使用此提示。

**使用指引**

```cpp
ruvia::app()
    .set_server_config({
        .idle_timeout_ = std::chrono::seconds(30),
        .max_connections_per_worker_ = 4096,
        .compression_ = ruvia::compression_config{},
        .cors_ = ruvia::http_cors_policy_options{.allowed_origins_ = {"https://app.example.com"}},
    })
    .append_listener({
        .address_ = "0.0.0.0",
        .service_ = ruvia::mixed_http_service{
            .http_port_ = 8080,
            .https_ = {
                .port_ = 8443,
                .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {
                    .certificate_chain_file_ = "certs/server.crt", .private_key_file_ = "certs/server.key"}}},
#if defined(RUVIA_ENABLE_HTTP3)
                .transport_ = ruvia::http3_service{.port_ = 8443},
#endif
            },
            .auto_https_redirect_ = true,
        },
    })
    .set_trusted_proxies({.cidrs_ = {"10.0.0.0/8"}});
```

- **压缩**：`compression_` 只编码文本类媒体类型（`text/*`、JSON、XML 及 `+json`/`+xml` 后缀、JavaScript、WebAssembly、SVG、图标、未压缩字体）；缺失或其他 `Content-Type`、类型名含 zip 容器的保持 identity。文件响应（`context::file`、`context::static_file`）请求时从不编码，GET 与 HEAD 描述同一表示；静态文件使用文档根自己的预压缩阈值并优先已有的预压缩旁路文件。声明了 `Content-Length` 的流式响应遵循与缓冲体相同的 `min_bytes_`/`max_bytes_` 规则。
- **CORS**：`cors_` 为宿主的静态策略，覆盖宿主准备的 HTTP 响应，包括路由前的错误、`request_stream` 回调、`router::dispatch()`、流式响应头和 `c.dispatch()` 子请求。它与 [`cors_middleware`](#web-cors-middleware) 使用相同的授权和预检规则，都会接管处理器写入的授权头。需要逐请求动态判断源时改用中间件；不要同时配置两者。字段契约见 [`"ruvia/http_cors.h"`](ruvia-http.md#api-http-cors-h)。
- **共享端口**：`mixed_http_service::http_port_` 与 `https_.port_` 同号时共享一个物理 TCP 监听：首字节 `0x16` 选 TLS，其余选明文（连接分发亦然）；探测共用 TLS 握手期限，TLS 失败不回退明文。开启 `auto_https_redirect_` 时只有明文连接重定向。
- **HTTP/3**：需要 `RUVIA_ENABLE_HTTP3` 构建；UDP 端口可与 HTTPS 端口同号（UDP 与 TCP 端口独立）。HTTPS 监听的每个 HTTP/1.1、HTTP/2 响应自动带 `Alt-Svc: h3=":<port>"; ma=<alt_svc_max_age_>`，除非应用自设 `Alt-Svc`。
- **PROXY 协议**：明文 HTTP 或原始连接设置 `proxy_protocol_ = true`，HTTPS 或混合 HTTP 设置 `transport_ = ruvia::proxy_protocol{}`，要求每条 TCP 连接以 HAProxy PROXY v1/v2 头开始，缺失或非法头在 TLS/HTTP 前关闭连接，仅在只有可信前置代理可达该端口时启用。
- **热交接**：POSIX 上旧进程以 `duplicate_listener_sockets()` 复制句柄，经 exec 传给新进程的 `listen_config::inherited_sockets_`。
- 示例：[../examples/runtime_ops.cpp](../examples/runtime_ops.cpp)、[../examples/realtime_tunnels.cpp](../examples/realtime_tunnels.cpp)。

<a id="api-server-config-h"></a>

#### 5.1.1 `compression_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `min_bytes_` | `std::size_t` | `1024` | 小于此值的缓冲内存响应保持 identity；请求拒绝 identity（如 `"gzip, identity;q=0"`）时任意大小都编码，而不回 406 |
| `sync_bytes_` | `std::size_t` | `std::size_t{64} * 1024` | 在 worker 上同步编码的上限；更大的正文在启用阻塞池时卸载编码，否则保持 identity（拒绝 identity 则 406） |
| `max_bytes_` | `std::size_t` | `std::size_t{64} * 1024 * 1024` | 超过此值的缓冲正文保持 identity |

#### 5.1.2 `server_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `idle_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(75)` | 连接不活动：keep-alive 等待下一请求，以及处理器（缓冲或流式）既不读也不写的时间（流式时为两次写之间）。无流的 HTTP/2 连接从最后一个流结束起算空闲，不开流的帧与本端写入不续期，到期以 `GOAWAY` 排空。WebSocket 与隧道使用各自期限（`websocket_lifecycle_options`、`http_tunnel_route_config::idle_timeout_`，见 [第 9 章](#web-streaming)） |
| `connection_scan_interval_` | [`timeout_duration`](ruvia-core.md#api-timeout-duration-h) | `std::chrono::seconds(1)` | 连接超时检查周期；超时在到期后至多约两个周期内触发；无连接的 worker 停止扫描 |
| `request_header_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(10)` | 请求头不活动；也约束 HTTP/2 连接前言与 SETTINGS 到达前的阶段（与 `header_completion_timeout_` 一起） |
| `request_body_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 请求体不活动期限。HTTP/2、HTTP/3 从各流收到请求头时起算，只有该流收到非空正文 DATA 才续期。超时仅重置该流（HTTP/2 `RST_STREAM(CANCEL)`，HTTP/3 `H3_REQUEST_CANCELLED`），不影响连接与其他流 |
| `header_completion_timeout_` | `timeout_duration` | `std::chrono::seconds(30)` | 绝对阶段期限，进度不续期；覆盖 PROXY 头、TLS/QUIC 握手、请求头与 HTTP/2 前言，始终生效，无“未设置” |
| `body_completion_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(120)` | 请求体绝对完成期限，收到正文也不续期。HTTP/2、HTTP/3 从各流收到请求头时起算，超时处理同 `request_body_timeout_` |
| `write_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 写入不活动：缓冲响应、流式单次写、WebSocket/CONNECT 隧道写、HTTP/2 帧输出；TCP/TLS 仅按原生传输的实际写进度续期，不等待整个 `SSL_write` 完成，与读侧状态和心跳无关，对端不读即关闭。多路复用流等待流控超时重置该流。文件单次读取（含原生异步读与阻塞池回退）同受此限；等待文件打开超时按 503 `file_read_unavailable` 处理；已提交后中断连接或流 |
| `write_completion_timeout_` | `std::optional<timeout_duration>` | `std::chrono::minutes(5)` | 单次写操作的绝对期限：一个缓冲响应（头与内存正文）、一次流式或升级写、一片文件正文（头后至多 64 KiB）、一次 HTTP/2/HTTP/3 传输写，或一次跨流控等待的 HTTP/2/HTTP/3 流写（以 `CANCEL`/`H3_REQUEST_CANCELLED` 重置该流）。默认值约合单次 64 MiB 写 220 KiB/s |
| `handler_timeout_` | `std::optional<timeout_duration>` | `{}` | 从进入业务链起算，含中间件前后段、处理器和普通流式回调，不随 I/O 进度续期。到期触发请求取消：HTTP/1 断连，HTTP/2、HTTP/3 仅重置当前流（`CANCEL` / `H3_REQUEST_CANCELLED`），`test_app` 返回 503 `handler_timeout`。成功提交 SSE、建立 WebSocket 或隧道后解除，原连接取消、写超时和会话活性策略仍生效 |
| `max_connections_per_worker_` | `std::optional<std::size_t>` | `1024` | 每 worker 连接上限；满时新连接接替空闲最久的连接（等待下一请求的 HTTP/1 keep-alive 或无流的 HTTP/2），其 socket 立即关闭，`active_connections_` 可因此暂时超限；无空闲连接时新 socket 在 TLS/协议探测前关闭并计入 `connections_refused_` |
| `max_requests_per_connection_` | `std::optional<std::size_t>` | `1000` | 每连接累计请求上限；HTTP/2 优雅排空，最终 `GOAWAY` 前已发出的流仍被服务（最多超出 128）；HTTP/3 同样先发 shutdown-notice 再发最终 `GOAWAY` |
| `max_buffered_body_bytes_` | `std::size_t` | `default_max_buffered_body_bytes`（[`"ruvia/http_protocol.h"`](ruvia-http.md#api-http-protocol-h)，16 MiB） | 缓冲请求体上限 |
| `max_inbound_buffer_bytes_per_worker_` | `std::size_t` | `256 * 1024 * 1024` | 每 worker 活动入站缓冲分配预算：缓冲与流式请求体、CONNECT 隧道读（含处理器仍持有的块）、等待读者的 HTTP/3 隧道数据报、WebSocket 会话；含容量与重分配重叠，不可禁用。超限分配抛 `std::bad_alloc`（未处理时回 503）；HTTP/2/HTTP/3 隧道未读字节超限被重置，数据报被丢弃 |
| `max_inbound_buffer_bytes_per_connection_` | `std::size_t` | `64 * 1024 * 1024` | 每连接同类预算 |
| `max_stream_body_bytes_` | `std::optional<std::size_t>` | `{}` | 流式请求体上限；空为不限 |
| `max_websocket_message_bytes_` | `std::size_t` | `default_max_websocket_message_bytes`（16 MiB） | WebSocket 消息上限 |
| `http_client_worker_` | `http_client_worker_config`（[`"ruvia/http_client_types.h"`](#api-http-client-types-h)） | `{}` | 每 worker 所有注册出站客户端别名共享的配置 |
| `compression_` | `std::optional<compression_config>` | `{}` | 响应压缩；有值时也启用索引预压缩静态变体的协商 |
| `cors_` | `std::optional<http_cors_policy_options>` | `{}` | CORS 策略 |
| `request_target_policy_` | `http_request_target_policy`（[`"ruvia/http_uri.h"`](ruvia-http.md#api-http-uri-h)） | `http_request_target_policy::strict_rfc3986` | 入站 HTTP/1、HTTP/2 与 HTTP/3 请求目标校验策略 |

#### 5.1.3 `trusted_proxy_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cidrs_` | `std::vector<std::string>` | `{}` | 规则同 [`http_client_ip_options::trusted_proxies_`](ruvia-http.md#api-http-client-ip-h)；`127.0.0.0/8` 与 `::ffff:127.0.0.0/104` 对应同一映射网段 |
| `forwarding_headers_` | `std::vector<http_forwarded_header_spec>`（[`"ruvia/http_client_ip.h"`](ruvia-http.md#api-http-client-ip-h)） | `{}` | 按优先级排列的转发头；为空时等价 `{"X-Forwarded-For", "Forwarded"}` |
| `trust_x_forwarded_proto_` | `bool` | `false` | 仅当每个可信代理都清洗并追加匹配的 `X-Forwarded-For`/`X-Forwarded-Proto` 时开启 |

可信代理同时豁免 [TLS 421 检查](#api-tls-config-h)。客户端判定规则见 [`application::set_trusted_proxies`](#api-app-h)。

<a id="api-listen-config-h"></a>

#### 5.1.4 Socket 句柄、继承 socket 与分发方式

| 声明 | 说明 |
| --- | --- |
| `using native_socket = std::uintptr_t;`（`_WIN32`） / `using native_socket = int;`（其他） | 平台 socket 句柄：Windows `SOCKET`，POSIX 文件描述符 |

**`listener_sockets`** —— 一个 `listen_config` 各服务已绑定的 socket。POSIX 上非空向量按 worker 顺序每 worker 一个描述符，macOS 的 TCP 描述符可共享接入队列；Windows 上为 acceptor 线程拥有的一个 socket。`http_` 与 `https_` 同端口时只有一组 TCP socket，放在 `https_` 中，`http_` 须为空。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `http_` | `std::vector<native_socket>` | `{}` | 监听中的 TCP socket（明文服务） |
| `https_` | `std::vector<native_socket>` | `{}` | 监听中的 TCP socket（HTTPS 服务） |
| `http3_` | `std::vector<native_socket>` | `{}` | 已绑定的 UDP socket（HTTP/3） |

**`enum class http_dispatch : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `routes` | 经应用路由、中间件与控制器服务 HTTP；只有 `application` 有路由，`http_server` / `http_server_group` 拒绝（其 `request_stream` 回调可 `co_await router::dispatch()`） |
| `request_stream` | 每个 HTTP 请求（HTTP/1.1、HTTP/2、HTTP/3）以 `request_stream` 交给 `http_server_callbacks::request_stream_`（[`"ruvia/request_stream.h"`](#api-request-stream-h)） |

**动态端口**：`bind_ephemeral_tcp_listener(address, worker_count, ipv6_only)` 默认绑定 `127.0.0.1`、一个 Worker，由系统选择端口。返回的 `ephemeral_tcp_listener` 只可移动，用 `port()` 获取端口。将 `std::move(bound).take_http_sockets()` 或 `std::move(bound).take_https_sockets()` 的结果交给 `listen_config::inherited_sockets_`，无需关闭后重新绑定。未转移的 socket 在持有者析构时关闭。

#### 5.1.5 `listen_config`

每个声明配置一个绑定地址和一种服务。暂存时先规范化整批地址、端口、分派、TLS 来源与 ALPN，检查端点冲突，再核对继承句柄；不读取凭据文件。启动或动态新增时按计划加载凭据并绑定。POSIX 要求 `SO_REUSEADDR` + `SO_REUSEPORT`（无 `SO_REUSEPORT` 的平台启动失败），各 worker 独立绑定，唯独 macOS 上的 TCP 监听共享接入队列；Windows 上 acceptor 线程独占绑定（`SO_EXCLUSIVEADDRUSE`）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `address_` | `borrowed_text` | `{"0.0.0.0"}` | 数字 IPv4/IPv6 绑定地址；调用时规范化 |
| `ipv6_only_` | `std::optional<bool>` | `{}` | 未设置保留系统默认；显式值仅接受 IPv6 地址，绑定前同时作用于 TCP 与 QUIC UDP；继承 socket 必须已具有相同值 |
| `service_` | `listener_service` | `http_service{}` | 下表四种服务的 `std::variant`。所有启用的端口都是 [`port_number`](ruvia-http.md#api-ip-address-h)，收窄前检查，必须非零 |
| `inherited_sockets_` | `std::optional<listener_sockets>` | `{}` | 替代绑定的已绑定 socket，见下方 |

| `service_` 取值 | 配置与行为 |
| --- | --- |
| `http_service` | 明文 `port_`、可选 `dispatch_`、`bool proxy_protocol_`（默认 `false`） |
| `https_service` | TLS `port_`、[`tls_config tls_`](#api-tls-config-h)、可选 `dispatch_` 和 `transport_`。后者是互斥的 `std::variant`：默认 `std::monostate` 表示直接接入 TCP，`proxy_protocol{}` 强制 PROXY 前缀，或在启用 HTTP/3 的构建中指定 `http3_service` |
| `mixed_http_service` | 明文 `http_port_` 与 `https_service https_` 共用分派和 PROXY 策略。仅此类型提供 `bool auto_https_redirect_`（默认 `false`）：开启后只有明文连接重定向到 `https_.port_`，TLS 和配对 HTTP/3 正常服务。两端口同号时共享一个监听，否则分别绑定 |
| `connection_service` | `port_`、`std::optional<connection_tls> tls_`、`bool proxy_protocol_`（默认 `false`）。不解析 HTTP，每个连接以字节流 [`server_connection`](#api-server-connection-h) 交给 `http_server_callbacks::connection_`。无 `tls_` 时只服务明文；有则 `port_` 为 TLS 端口，握手完成后才交给回调。没有 HTTP 分派、重定向或 HTTP/3 选项 |

- **HTTP 分派**：`dispatch_` 为 `std::optional<http_dispatch>`。省略时 `application` 使用 `routes`，独立宿主使用 `request_stream`。同时注册两种回调也不产生歧义；原始连接必须显式选用 `connection_service`。加载监听时，宿主缺少所需回调或独立宿主指定 `routes` 抛 `std::invalid_argument`。
- **`connection_tls`**：`config_` 是 `tls_config`；可选 `plaintext_port_` 同时启用明文，同号按首字节分流，异号各自绑定。仅这里提供 `std::vector<std::string> alpn_`：每项 1..255 字节，按服务器偏好排序，空列表默认 `h2`、`http/1.1`。客户端提供 ALPN 却无交集时以 `no_application_protocol` 失败；未提供则握手成功但不选择协议。
- **`http3_service`**（仅 `RUVIA_ENABLE_HTTP3`）：`port_` 指定 QUIC UDP 端口，复用 HTTPS 身份，仅用 TLS 1.3 与 ALPN `h3`。`std::chrono::seconds alt_svc_max_age_` 默认 24 小时，须为正。`bool early_data_` 启用可重放的 0-RTT（不安全方法返回 425）；`bool retry_` 要求无状态 Retry 地址验证，两者均默认 `false`。HTTP/3 与 PROXY 不能同时配置。
- **PROXY 头**：上限 4096 字节（v1 为 107 字节）；绝对期限取 `header_completion_timeout_` 与已设 `request_header_timeout_` 的较小值。PROXY 命令的源成为该连接对所有使用方的远端（准入、打开/关闭事件、`connection_info`、访问日志、限流、可信代理判定）；`LOCAL` 命令或无 IP 端点的地址族保留真实对端；本端保持 socket 的地址。

**HTTP/3 行为**：POSIX worker 各以 `SO_REUSEPORT` 绑定 UDP 端口，按连接 ID 把包导向所属 worker；Windows 上 acceptor 线程独占 UDP socket，按连接 ID 转包，新连接 Initial 按客户端所选 ID 的键控哈希选 worker（重传落到同一 worker），并经有界队列发送 worker 交回的数据报（超出即丢，同 UDP 可丢包）。支持主动客户端连接迁移与 NAT 重绑定、按需 0-RTT（`early_data_`）与 Retry（`retry_`）、对已退役服务端连接 ID 发送 Stateless Reset，以及 CONNECT、RFC 9220 WebSocket、RFC 9297/9298 CONNECT-UDP / HTTP Datagrams。服务器限制像 HTTP/2 一样逐请求流生效：`idle_timeout_` 管理空闲连接，通告的 QUIC `max_idle_timeout` 比它多两个 `connection_scan_interval_` 加 2 s 关闭宽限（对端通告更小值时仍以其为界，RFC 9000 §10.1）；`header_completion_timeout_` 约束握手；请求体或输出等待超时只以 `H3_REQUEST_CANCELLED` 重置该流。请求上限或连接超时发送 shutdown-notice `GOAWAY`，`min(1 s, 三个探测超时)` 后发最终 `GOAWAY`，所有已接纳流关闭后发 `CONNECTION_CLOSE(H3_NO_ERROR)`；`application::request_stop()` 立即发送 `CONNECTION_CLOSE(H3_NO_ERROR)`。

**`inherited_sockets_` 契约**

- **要求**：每个句柄须已在 `address_` 与所配端口上服务其服务（`http_`/`https_` 为监听 TCP，`http3_` 为已绑定 UDP；通配 `address_` 匹配通配绑定）；非空向量要求对应服务已启用。空向量照常绑定。
- **所有权**：监听配置调用从调用起接管新句柄并设为 close-on-exec（Windows 不可继承）；句柄重复或检查失败抛 `std::invalid_argument`。失败只关闭该次调用新接管的句柄，不影响宿主已暂存的监听句柄。
- **消费**：下一次 `run()` 无论结果都消费它们，之后的运行重新绑定；`set_listeners(...)` 替换或 `clear_listeners()` 清空时关闭原来未消费的句柄；`append_listener(config)` 只追加。
- **POSIX**：向量须每 worker 一个，否则 `run()`（或 `add_listener()`）抛 `std::invalid_argument`；socket *i* 服务 worker *i*；`http3_` 的 socket *i* 须是其 `SO_REUSEPORT` 组的第 *i* 个成员（即 `duplicate_listener_sockets()` 返回顺序），否则 QUIC 包只能经用户态转交到达所属 worker。
- **Windows**：向量至多一个（否则 `std::invalid_argument`），acceptor 线程像自绑 socket 一样使用；已被其他进程关联 I/O 完成端口的 socket 不能接管，启动失败。
- **共享端口**：只接受 `https_` 中的 TCP 句柄；非空 `http_` 被拒绝。

#### 5.1.6 端点、移除、接管与统计类型

**`listener_endpoint`** —— 命名 `listen_config` 启用的一个 TCP 服务；配对 HTTP/3 经其 HTTPS 端点访问。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `address_` | `borrowed_text` | `{"0.0.0.0"}` | 同 `listen_config::address_` 规范化 |
| `port_` | `port_number` | `{}` | 其 明文或 TLS 端口 |

**`listener_remove_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `close_connections_` | `bool` | `false` | `true` 时按稳定监听身份立即关闭该监听的全部既有连接（含 TLS、多路复用与升级）；默认只停止新接入。同端点后来新增的监听不受影响 |

**`adopt_options`** —— `adopt()` 接管他处 accept（可能已读过）的连接。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `prefix_` | `std::span<const std::byte>` | `{}` | 已从 socket 读出的字节，按序先于 socket 剩余字节被消费（PROXY 头、TLS 探测与 ClientHello、HTTP/1、HTTP/2 或连接回调输入）；`adopt()` 返回前复制（group 版本在其任务开始前） |
| `remote_` | `std::optional<ip_endpoint>` | `{}` | 替代 socket 对端作为远端（如调用方已自行解析 PROXY 头）；服务自身解析的 PROXY 头仍优先 |

**`listener_stats`** —— 一个服务中或已移除但未退役监听的存活连接；配对 HTTP/3 的 QUIC 连接计入其 HTTPS 端点。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `address_` | `ip_address` | `{}` | 规范化地址 |
| `port_` | `port_number` | `{}` | 明文或 TLS 端口 |
| `active_connections_` | `std::size_t` | `0` | 它接纳且仍存活的连接 |

**`http_server_stats`** —— 健康检查与指标计数。自 worker 启动累计且不重置，`active_connections_` 与 `listeners_` 为瞬时量；宿主 `stats()` 跨 worker 求和，各字段独立采样，应视为一组仪表而非一致快照。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `listeners_` | `std::vector<listener_stats>` | `{}` | 按监听顺序每监听一项；已移除的监听保留到最后一个连接结束 |
| `active_connections_` | `std::size_t` | `0` | 当前持有连接数（对照 `max_connections_per_worker_`） |
| `connections_refused_` | `std::size_t` | `0` | 预算已满且无空闲连接可让位而在 accept 时关闭的连接（被驱逐的空闲连接不计）；持续上升表示正在降载 |
| `connection_failures_` | `std::size_t` | `0` | 因异常丢失的连接，即交付给 `connection_failure_` 的那些（对端复位/关闭、服务器取消的 I/O 不算） |
| `accept_failures_` | `std::size_t` | `0` | 失败的 accept 或会话启动（不含对端断开与本端取消）；致命监听失败也会停止 worker |
| `worker_failures_` | `std::size_t` | `0` | 逃逸到 worker io_context 并使其停止的失败 |
| `document_root_refresh_failures_` | `std::size_t` | `0` | 文档根刷新失败次数（每应用一个刷新器，每次失败计一次）；旧快照保持生效，原因写入限速的未处理失败报告（stderr） |

#### 5.1.7 `class prepared_listener final`

一批已绑定但尚未接入的监听事务票据：TCP 握手可能完成但处理器不执行；准备成功时 TLS、QUIC 与全部 worker 资源已就绪。持票期间同宿主的其他监听控制等待该事务结束，因此多个端点须用一次 `prepare_listeners` 同批准备，持票时不得再 `await` 本宿主监听控制。推荐顺序：先发布业务配置，再 `activate()`。任一项失败、放弃票据或宿主关闭都回滚整批，原有监听不受影响。

| 声明 | 说明 |
| --- | --- |
| `prepared_listener(prepared_listener&&) noexcept` | 移动构造：转移事务所有权；可跨线程移动 |
| `prepared_listener& operator=(prepared_listener&&) noexcept` | 移动赋值 |
| `prepared_listener(const prepared_listener&) = delete` | 禁止复制：一个事务只能被激活或取消一次 |
| `prepared_listener& operator=(const prepared_listener&) = delete` | 禁止复制赋值 |
| `~prepared_listener()` | 请求回滚，不阻塞 |
| `task<void> activate() &&` | 消耗票据并开放整批接入；只提交已完成的准备，宿主已关闭或空句柄抛 `std::logic_error` |
| `task<void> cancel() &&` | 消耗票据并等待回滚完成 |
| `bool valid() const noexcept` | 是否仍持有事务 |

`activate()` / `cancel()` 须在 `prepare` 时的 caller worker 上等待；消耗型操作在调用时接管句柄，丢弃其冷任务同样请求回滚；caller 与宿主循环须驱动至操作完成。

```cpp
auto prepared = co_await ruvia::app().prepare_listeners(caller, configs);
publish_business_config();
co_await std::move(prepared).activate();
```

#### 5.1.8 `class listener_controls`

`application` 运行中首次添加路由监听时，无论省略 `dispatch_` 还是显式指定 `http_dispatch::routes`，都在 caller 的阻塞池中构造控制器并准备路由。仅添加明文监听且无需准备路由时，不要求 caller 配置阻塞池。

`application` 与 `http_server_group` 的运行期监听控制面（构造函数与析构函数受保护，只能经宿主使用）。每个控制都在显式 `caller` worker（可为宿主自己的 worker）上等待并在其上恢复，控制逐个生效。输入（配置、继承 socket、TLS 秘密、端点文本）在调用返回、任务开始前即被拥有或解析；秘密在任务完成或被丢弃时清除。端点不是非零端口的数字地址，或无运行中监听服务该端点，抛 `std::invalid_argument`；宿主未运行、或在每个 worker 接受控制前开始停止，抛 `std::logic_error`，宿主照旧服务。各控制成员均为 `&`（或 `const&`）限定：返回的冷任务引用宿主，宿主须是活过任务的左值。

| 声明 | 说明 |
| --- | --- |
| `task<prepared_listener> prepare_listeners(worker_ref caller, argument_list<listen_config> configs) &` | 像宿主 `append_listener()` / `set_listeners()` 一样校验并加载（已服务的端点抛 `std::invalid_argument`），TLS 与首次路由准备使用 caller 的阻塞池，属主线程绑定或接管 socket；所有 worker 和宿主准备完整批后返回，`activate()` 前不接入；失败回滚整批。单个配置可用单元素列表 |
| `task<void> add_listener(worker_ref caller, listen_config config) &` | 单配置 `prepare_listeners` 后 `activate()`；宿主为之后的运行保留该监听 |
| `task<void> replace_listener(worker_ref caller, const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &` | 整组新端点、TLS 身份及各 Worker 都准备就绪后才切换。任一准备失败保留原监听和既有连接，即使指定 `close_connections_`。成功后默认让既有连接（含 QUIC）沿用原服务至结束，开启该选项则立即关闭旧连接。绑定策略未变且未显式提供 socket 时，同端点复用监听队列 |
| `task<void> remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options = {}) &` | 所有 worker 停止接入该 TCP 服务（及其 HTTP/3）、关闭 socket 且 accept 循环退出后完成；既有连接服务到结束或宿主停止，`close_connections_` 则立即关闭（会话独立退役，连接自己的处理器可移除其监听） |
| `task<void> wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options = {}) &` | 该端点的服务中或最近移除的监听不再有 TCP/TLS 或 QUIC 连接时完成（无连接则立即）；`options` 超时/停止或宿主停止抛 `std::system_error`（`timed_out` / `operation_canceled`），不动连接 |
| `task<void> replace_tls_identities(worker_ref caller, const listener_endpoint& endpoint, tls_config config) &` | 替换该 HTTPS 监听（TCP TLS 与其 HTTP/3）的身份来源 `identities_`；`client_certificates_`、`max_outgoing_records_` 与 `ktls_` 须与监听一致，否则 `std::invalid_argument`；凭据在 caller 阻塞池加载；之后处理的 ClientHello 从新集合选择，既有连接保留身份，会话缓存与票据密钥不变 |
| `task<bool> close_connection(worker_ref caller, std::uint64_t connection_id) &` | 关闭该连接的全部协议流；`false` 表示无此存活连接；ID 不会指向其他连接。`true` 表示已请求关闭，不代表已回收 |
| `task<listener_sockets> duplicate_listener_sockets(worker_ref caller, const listener_endpoint& endpoint) const&` | 仅非 `_WIN32`：按 worker 顺序 `dup()` 该 TCP 服务及其 HTTP/3 的每个 worker socket 到 `http_` 或 `https_` 与 `http3_`；副本非 close-on-exec，归调用方；QUIC 连接不随 UDP socket 迁移 |
| `task<listener_sockets> duplicate_listener_sockets(worker_ref, const listener_endpoint&) const&& = delete` | 仅非 `_WIN32`；禁止对右值宿主发起 |
| `http_server_stats stats() const` | 跨 worker 求和；任意线程 |

#### 5.1.9 `http_server_callbacks`

一个宿主的全部观察与分发回调：`http_server` 构造参数、`http_server_group` 工厂的每成员结果、或 `application::set_callbacks()`。空成员不安装，相应路径不做观察工作。回调类型见 [`"ruvia/server_observation.h"`](#api-server-observation-h)、[`"ruvia/server_connection.h"`](#api-server-connection-h)、[`"ruvia/request_stream.h"`](#api-request-stream-h)。

- **回调三要素契约**：① **持有者**：`application` 将原型保存在宿主供各 Worker 共享，`http_server` 移动至单成员独占，`http_server_group` 由 `http_server_callbacks_factory` 在首次启动时于各成员 `event_loop_ref` 线程各生成一份并由该成员独占持有至 `shutdown()` 完成；② **执行上下文**：全部回调均在对应连接的所属单线程 Worker 事件循环上同步或协程调用，绝不跨线程并发调用同一成员的回调实例（`application` 多 Worker 共享同一函数对象时目标自身须线程安全）；③ **调用次数**：`access_` 每完成一次 HTTP 响应头提交调用一次，`connection_admission_` 每接入连接最多一次，`connection_open_` / `connection_close_` 每获准连接成对各一次，`tls_client_hello_` 每收到一条 TLS/QUIC ClientHello 握手消息调用一次，`connection_failure_` 每次逃逸会话的未处理连接故障调用一次。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `request_stream_` | `request_stream_callback` | 空 | 服务全部 `request_stream` 监听；有此类监听时必需 |
| `connection_` | `connection_callback` | 空 | 服务全部 `connection` 监听；有此类监听时必需 |
| `access_` | `access_log_callback` | 空 | 访问日志 |
| `connection_failure_` | `connection_failure_callback` | 空 | 因逃逸会话的异常丢失的连接（响应已提交或错误处理器自身失败，`on_error` 无法回答的情形）；未设置时报告到 stderr。对端复位/关闭或本服务器取消的 I/O（停止、超时）属正常结束，不交付不计数 |
| `tls_client_hello_` | `tls_client_hello_callback` | 空 | TLS 监听（TCP 与 HTTP/3）收到的每个 ClientHello，证书选择前；HelloRetryRequest 后有第二条记录 |
| `http2_input_` | `http2_input_callback` | 空 | 仅 `RUVIA_ENABLE_HTTP2`：每个 HTTP/2 连接（TLS ALPN h2 与明文 prior knowledge）的解密输入，每次读取一次，解析前 |
| `http2_frame_` | `http2_frame_callback` | 空 | 仅 `RUVIA_ENABLE_HTTP2`：协议解析器的帧事实，线上顺序 |
| `http2_headers_` | `http2_headers_callback` | 空 | 仅 `RUVIA_ENABLE_HTTP2`：HPACK 字段事实 |
| `http3_frame_` | `http3_frame_callback` | 空 | 仅 `RUVIA_ENABLE_HTTP3`：HTTP/3 帧事实 |
| `http3_field_` | `http3_field_callback` | 空 | 仅 `RUVIA_ENABLE_HTTP3`：QPACK 字段事实 |
| `connection_admission_` | `connection_admission_callback` | 空 | 准入，先于 TLS/HTTP 处理 |
| `connection_open_` | `connection_open_callback` | 空 | 打开，可返回连接附加状态 |
| `connection_close_` | `connection_close_callback` | 空 | 关闭，退役后在所属 worker 运行 |

#### 5.1.10 `template <typename derived_type> class standalone_host_configuration` —— 独立宿主共享启动前配置与停止面

`http_server` 与 `http_server_group` 共用的 CRTP 基类（构造与析构私有，仅派生的独立宿主可用；成员函数在库内实现并针对两种宿主显式实例化）。提供全部启动前监听/可信代理配置链式接口与任意线程可调用的 `request_stop()`；每个入口均为 `&` 限定。

| 声明 | 说明 |
| --- | --- |
| `derived_type& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前（`http_server` 于所属循环，`http_server_group` 任意线程）：追加单个暂存监听配置，不加载凭据；重复端点抛 `std::invalid_argument`，不改变已暂存配置；`start()` 后调用同步抛 `std::logic_error`；`start()` 加载并检查（含 `dispatch_`）；运行期新增用 `add_listener()` |
| `derived_type& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：原子替换整组已暂存监听配置；空列表或验证失败抛 `std::invalid_argument`，不改变已暂存配置；清空用 `clear_listeners()`；`start()` 后调用同步抛 `std::logic_error` |
| `derived_type& clear_listeners() & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：清空全部已暂存监听配置；`start()` 后调用同步抛 `std::logic_error` |
| `derived_type& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：原子替换每个 worker 的可信代理集合，非法 CIDR 同步抛 `std::invalid_argument` 且不改变原值，`start()` 后调用同步抛 `std::logic_error`；空配置不信任转发头 |
| `derived_type& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：清空可信代理集合，`start()` 后调用同步抛 `std::logic_error` |
| `void request_stop() & noexcept` | 任意线程：只停止本宿主，不影响循环上无关工作；析构请求相同停止；`shutdown()` 也会先请求停止再等待退役 |

#### 5.1.11 `class http_server final : public standalone_host_configuration<http_server>` —— 单循环独立宿主

运行在调用方拥有的一个事件循环上；不涉及 `application`、控制器注册表、业务线程或进程信号处理；Windows 监听复用专用原生 acceptor。`server_config` 的限额作用于这一个 worker。宿主拥有回调直到所有会话退役，在 shutdown join 全部会话后于该循环上释放。宿主地址被会话与冷任务引用，因此不可复制、不可移动；启动前监听/可信代理配置（`append_listener`、`set_listeners`、`clear_listeners`、`set_trusted_proxies`、`clear_trusted_proxies`）与 `request_stop()` 继承自 `standalone_host_configuration<http_server>`（[5.1.10](#api-http-server-h)）；控制与生命周期入口均为 `&`（或 `const&`）限定，须在具名左值宿主上调用。

| 声明 | 说明 |
| --- | --- |
| `http_server(event_loop_ref loop, http_server_callbacks callbacks, server_config config = {})` | 绑定循环（[`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h)） |
| `~http_server()` | 请求与 `request_stop()` 相同的停止；循环须继续运行到 `shutdown()` 完成或其退役 join 停止回调 |
| `http_server(const http_server&) = delete` | 禁止复制：宿主唯一拥有监听与会话 |
| `http_server& operator=(const http_server&) = delete` | 禁止复制赋值 |
| `http_server(http_server&&) = delete` | 禁止移动：会话与冷任务引用宿主地址 |
| `http_server& operator=(http_server&&) = delete` | 禁止移动赋值 |
| `task<prepared_listener> prepare_listeners(argument_list<listen_config> configs) &` | 整批准备、共享一次提交/回滚，全部就绪后返回；地址/TLS 配置在调用时复制，继承 socket 所有权同时转入（含冷任务） |
| `task<void> add_listener(listen_config config) &` | 运行期新增 |
| `task<void> replace_listener(const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &` | 所属循环、运行中：与 `listener_controls` 相同的整组替换和失败回滚 |
| `task<void> add_connection_service(listen_config config) &` | 暂存或新增不绑定监听 socket 的 TCP/TLS 服务，由配置的 TCP 端点标识供 `adopt()` 使用；HTTP/3、继承监听与自动重定向须用 `append_listener()` / `set_listeners()` |
| `void adopt(const listener_endpoint& service, native_socket socket, adopt_options options = {}) &` | 所属循环、`start()` 后：接管已连接 socket（失败也接管并关闭）；socket 不得已关联其他 Windows IOCP，先绑定到本循环；以与自身接受连接相同的准入、PROXY、TLS、预算、超时与会话驱动服务 `service` 命名的任何运行中 TCP 服务 |
| `task<void> start() &` | 所属循环：一次启动所有暂存服务；失败先关闭并 join 已准备资源再传播；空宿主可启动后再添加服务 |
| `task<void> remove_listener(const listener_endpoint& endpoint, listener_remove_options options = {}) &` | 所属循环、运行中：同 `listener_controls` |
| `task<void> wait_connections_closed(const listener_endpoint& endpoint, operation_options options = {}) &` | 所属循环、运行中：同 `listener_controls`；宿主 shutdown 抛 `operation_canceled`，未知端点抛 `std::invalid_argument` |
| `task<void> replace_tls_identities(const listener_endpoint& endpoint, tls_config config) &` | 同 `listener_controls` |
| `task<listener_sockets> duplicate_listener_sockets(const listener_endpoint& endpoint) const&` | 仅非 `_WIN32`；同 `listener_controls` |
| `task<listener_sockets> duplicate_listener_sockets(const listener_endpoint&) const&& = delete` | 仅非 `_WIN32`；禁止对右值宿主发起 |
| `task<bool> close_connection(std::uint64_t connection_id) &` | 所属循环、运行中：请求整连接终止而非仅流重置；`false` 表示无此连接 |
| `task<void> shutdown() &` | 请求停止并等待退役（全部会话与后台操作），不停止循环 |
| `http_server_stats stats() const` | 任意线程 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 所属核心 worker |
| `const worker_ref& worker() const&& = delete` | 禁止从临时宿主借用 worker 引用 |

```cpp
ruvia::task<void> serve(ruvia::event_loop_ref loop, ruvia::stop_token stop) {
    ruvia::http_server server(loop, {.request_stream_ = &answer});
    server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}});
    co_await server.start();
    (void)co_await ruvia::sleep_until(server.worker(),
        std::chrono::steady_clock::time_point::max(), stop);
    co_await server.shutdown();
}
```

- **TLS 准备**：TLS 凭据、CA 与上下文准备需要所属循环借用 `blocking_pool`；缺池或拒绝时传播失败，不退回 worker 同步执行；纯明文服务不需要池。
- **借用出站与状态**：同循环的 `http_client`、`db_client`、`redis_client` 与每 worker 状态由调用方拥有，经 [`router`](#api-router-h) 的 `bind_*` 入口借给路由请求。

#### 5.1.12 `class http_server_group final : public listener_controls, public standalone_host_configuration<http_server_group>` —— 多循环共享服务

| 声明 | 说明 |
| --- | --- |
| `using http_server_callbacks_factory = move_only_function<http_server_callbacks(const worker_ref&)>;` | 成员回调工厂：空可调用对象同步抛 `std::invalid_argument`；由 `http_server_group` 独占持有至首次 `start()` 或启动前 `add_connection_service()` 完成/失败前销毁，在各成员自身 `event_loop_ref` 线程上按成员顺序各调用一次 |

同一服务部署在调用方拥有的多个循环上。启动前配置无需驱动循环；控制挂起时不阻塞成员循环并在显式 caller worker（可为成员）恢复；须驱动存活循环直到 shutdown 完成。`request_stop()` 从不停止调用方循环；任一成员退役停止整组。首次 `start()` 或 `add_connection_service()` 按成员顺序、在各成员自己的循环线程上（不并发）各构造一次回调，在准备任何监听前；该首个操作完成或失败前销毁工厂。每个成员须设置相同的回调成员（比较有无，不比较目标），否则抛 `std::invalid_argument`；共享的线程安全目标仍受支持。工厂抛出时该操作失败并关闭全部成员，已构造的回调像 shutdown 时一样在会话后于各自循环退役。同一监听的 TLS 票据密钥、QUIC secret 与 CID 目录在组内共享；Windows 共用一个原生 acceptor。

宿主地址被成员会话与冷任务引用，因此不可复制、不可移动；继承 `listener_controls` 与 `standalone_host_configuration<http_server_group>` 全部成员。控制与生命周期入口均为 `&`（或 `const&`）限定，须在具名左值宿主上调用。

| 声明 | 说明 |
| --- | --- |
| `http_server_group(argument_list<event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config = {})` | 成员循环列表与回调工厂 |
| `~http_server_group()` | 析构 |
| `http_server_group(const http_server_group&) = delete` | 禁止复制：组唯一拥有成员监听与会话 |
| `http_server_group& operator=(const http_server_group&) = delete` | 禁止复制赋值 |
| `http_server_group(http_server_group&&) = delete` | 禁止移动：会话与冷任务引用宿主地址 |
| `http_server_group& operator=(http_server_group&&) = delete` | 禁止移动赋值 |
| `task<void> add_connection_service(worker_ref caller, listen_config config) &` | 启动前或运行期准备供 `adopt` 的服务；失败整组回滚 |
| `task<void> start(worker_ref caller) &` | 确保回调已构造，准备每个 worker 后才开放任何监听；失败回滚整个宿主，不取消调用方的无关工作 |
| `task<void> adopt(worker_ref caller, std::size_t worker_index, const listener_endpoint& service, native_socket socket, adopt_options options = {}) &` | 显式目标 worker；即使被拒也接管 socket；其余同 `http_server::adopt()` |
| `task<void> shutdown(worker_ref caller) &` | 请求停止并等待全部成员退役 |
| `[[nodiscard]] std::size_t worker_count() const noexcept` | 成员数 |
| `[[nodiscard]] const worker_ref& worker(std::size_t index) const& RUVIA_LIFETIMEBOUND` | 第 `index` 个成员 worker；`index >= worker_count()` 越界同步抛 `std::out_of_range` |
| `const worker_ref& worker(std::size_t) const&& = delete` | 禁止从临时宿主借用 worker 引用 |

```cpp
ruvia::worker_pool runtime({.loop_count_ = 2});
const std::array loops{runtime.loop(0), runtime.loop(1)};
ruvia::http_server_group server(loops, [](const ruvia::worker_ref&) {
    return ruvia::http_server_callbacks{.request_stream_ = &answer};
});
server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}});
runtime.start();
const auto startup = [&]() -> ruvia::task<void> { co_await server.start(loops[0].worker()); };
loops[0].submit(startup()).take_value().take_value();  // 仅外部控制线程阻塞
```

**三种宿主的生命周期动词**

| 角色 | `application` | `http_server` | `http_server_group` |
| --- | --- | --- | --- |
| 绑定并开始服务 | `run()`（start + 阻塞，可重复） | `co_await start()` | `co_await start(caller)` |
| 请求停止（任意线程） | `request_stop()`（停机态锁存到下次 `run()`） | `request_stop()` | `request_stop()` |
| 等待完全退役 | `run()` 返回 | `co_await shutdown()` | `co_await shutdown(caller)` |

<a id="api-connection-transport-h"></a>

### 5.2 `"ruvia/connection_transport.h"` —— 连接端点与传输事实

源码：[../ruvia-web/include/ruvia/connection_transport.h](../ruvia-web/include/ruvia/connection_transport.h)

**定位要点**

- **统一端点**：`connection_info`、`connection_event`、`tls_client_hello_record`、`server_connection` 各自持有 `connection_endpoints` 值，均可直接用 `connection_id()` / `local()` / `remote()` 读取单项。四种对象不继承端点类型，不能隐式当作端点值或端点引用；需保留或传递整组端点时，显式调用 `endpoint_snapshot()`。
- **连接 ID**：进程内跨 worker、宿主与重启唯一，退役 ID 永不复用；同一连接的请求与观察记录共享；服务中的连接永不为 0，`test_app` 请求为 0。
- **TLS 事实**：`tls_connection_transport` 的视图借用连接的 TLS 会话，会话活过该连接服务的每个请求与回调。

#### 5.2.1 `enum class connection_carrier : std::uint8_t` 与 `class connection_endpoints final`

**`enum class connection_carrier : std::uint8_t`**：`tcp`（TCP / TLS over TCP）、`quic`（HTTP/3 over QUIC），统一表达连接与 TLS 握手的底层传输承载。

| 声明 | 说明 |
| --- | --- |
| `constexpr connection_endpoints() noexcept = default` | 全零 |
| `constexpr connection_endpoints(std::uint64_t id, ip_endpoint local, ip_endpoint remote) noexcept` | 构造 |
| `constexpr std::uint64_t connection_id() const noexcept` | 连接 ID，见上 |
| `constexpr ip_endpoint local() const noexcept` | 连接到达的服务器端点；HTTP/3 为首个数据报的目的端点，通配监听时也不是通配地址 |
| `constexpr ip_endpoint remote() const noexcept` | 接入时的对端，或显式覆盖的源端点（例如 PROXY 协议）；HTTP 转发头不改变它，查询请求来源用 `connection_info::client()`（[`"ruvia/connection_info.h"`](#api-connection-info-h)） |
| `friend constexpr bool operator==(const connection_endpoints&, const connection_endpoints&) noexcept = default` | 逐字段相等 |

`ip_endpoint` 见 [`"ruvia/ip_address.h"`](ruvia-http.md#api-ip-address-h)。

四种对象的 `constexpr connection_endpoints endpoint_snapshot() const noexcept` 均按值返回这三个端点事实；快照可平凡复制，不含借用数据，可在请求、连接或回调结束后保留。

#### 5.2.2 `class plain_connection_transport final`

空类型，表示明文传输。

#### 5.2.3 `class tls_connection_transport final`

| 声明 | 说明 |
| --- | --- |
| `constexpr tls_connection_transport(std::optional<borrowed_text> client_certificate_subject, borrowed_text alpn, borrowed_text server_name, bool ktls_send = false, bool ktls_recv = false) noexcept` | 借用 TLS 文本，拒绝临时拥有型字符串及临时拥有型可选字符串 |
| `constexpr std::optional<std::string_view> client_certificate_subject() const noexcept` | 已验证客户端证书主题 DN；无值表示无证书，有值的空串是 Subject 为空的证书（RFC 5280 §4.1.2.6），并非未认证 |
| `constexpr std::string_view alpn() const noexcept` | 握手选定的应用协议（RFC 7301）；客户端未提供 ALPN 时为空 |
| `constexpr std::string_view server_name() const noexcept` | 客户端 `server_name` 中的 host_name（RFC 6066 §3）；未发送时为空 |
| `[[nodiscard]] constexpr bool ktls_send() const noexcept` | 该连接的出站 TLS 记录加密是否已卸载至 Linux 内核 `SOL_TLS`；非 Linux、显式关闭或回退用户态时为 `false` |
| `[[nodiscard]] constexpr bool ktls_recv() const noexcept` | 该连接的入站 TLS 记录解密是否已卸载至 Linux 内核 `SOL_TLS`；非 Linux、显式关闭、存在未消费预读密文前缀或回退用户态时为 `false` |

<a id="api-server-connection-h"></a>

### 5.3 `"ruvia/server_connection.h"` —— 原始连接分发

源码：[../ruvia-web/include/ruvia/server_connection.h](../ruvia-web/include/ruvia/server_connection.h)

**定位要点**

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
                    .certificate_chain_file_ = "certs/server.crt", .private_key_file_ = "certs/server.key"}}},
                .alpn_ = {"echo/1"},
                .plaintext_port_ = 7000}}})
    .set_callbacks({.connection_ = &echo});
```

#### 5.3.1 `class server_connection final`

可直接读取 `connection_id()`、`local()`、`remote()`；用 `endpoint_snapshot()` 按值保留端点（[5.2](#api-connection-transport-h)）。

| 声明 | 说明 |
| --- | --- |
| `server_connection(const server_connection&) = delete` / `operator=(const server_connection&) = delete` | 禁止复制：对象由宿主拥有，只借给回调 |
| `server_connection(server_connection&&) = delete` / `operator=(server_connection&&) = delete` | 禁止移动：在途 I/O 引用对象地址 |
| `[[nodiscard]] constexpr std::uint64_t connection_id() const noexcept` | 进程内唯一连接 ID |
| `[[nodiscard]] constexpr ip_endpoint local() const noexcept` | 本端连接到达端点 |
| `[[nodiscard]] constexpr ip_endpoint remote() const noexcept` | 对端端点（含 PROXY 协议源覆盖） |
| `[[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept` | 按值复制整组端点快照（[5.2](#api-connection-transport-h)） |
| `[[nodiscard]] constexpr const tls_connection_transport* tls() const& noexcept RUVIA_LIFETIMEBOUND` | 明文监听为 `nullptr` |
| `const tls_connection_transport* tls() const&& = delete` | 禁止从临时连接借用 TLS 事实 |
| `[[nodiscard]] ::ruvia::stop_token stop_token() const noexcept` | 应用/宿主停止时被请求 |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 本回调借用的 worker，复制句柄以保留其调度器 |
| `const worker_ref& worker() const&& = delete` | 禁止从临时连接借用 worker 引用 |
| `std::shared_ptr<void> connection_state() const noexcept` | `connection_open_` 返回的附加状态（共享所有权）；无则为空 |
| `task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &` | 下一段至多 4 KiB 输入；对端结束发送方向（TCP FIN、TLS `close_notify`，或 TCP 关闭而无 `close_notify`）后为 `std::nullopt`；视图有效到下次读开始。超出入站预算抛 `std::bad_alloc`。`operation` 超时/停止只结束本次读并抛 `std::system_error`（`timed_out`/`operation_canceled`），不丢输入，可继续读；非正超时抛 `std::invalid_argument` |
| `task<std::optional<std::string_view>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验 |
| `task<void> write(outbound_bytes bytes, operation_options operation = {}) &` | 返回前拥有 `bytes`（[`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)；精确 `std::string` / `std::vector<std::byte>` / `ruvia::model_bytes` 右值移动不复制），等待时发送。`operation` 超时/停止中止连接（部分写无法撤回）并抛 `std::system_error`；操作开始前已停止则不发送；`write_timeout_` 仍生效 |
| `task<void> finish(operation_options operation = {}) &` | 结束发送方向（TCP 关闭发送侧，TLS 发 `close_notify`），仍可读到对端结束；之后写抛 `std::logic_error`，重复 finish 无操作；超时/停止语义同 `write` |
| `void abort() & noexcept` | 立即关闭，使运行中的操作失败 |

#### 5.3.2 类型别名

| 声明 | 说明 |
| --- | --- |
| `using connection_callback = move_only_function<task<void>(server_connection&) const>;` | 宿主拥有的 `connection` 监听处理器；`application` 可跨 worker 共享一个目标，`http_server_group` 经工厂每 worker 一个。空函数指针与目标析构重入契约同 `access_log_callback` |

<a id="api-server-observation-h"></a>

### 5.4 `"ruvia/server_observation.h"` —— 访问日志、连接失败与协议观察

源码：[../ruvia-web/include/ruvia/server_observation.h](../ruvia-web/include/ruvia/server_observation.h)

**定位要点**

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

#### 5.4.1 请求出站 I/O 指标（`outbound_io_metric`、`request_io_metrics`、`scoped_request_io_timer`）与访问日志（`access_log_attribute`、`access_log_record`）

`struct outbound_io_metric final`：单个请求内某一静态类别（如 `"db"`、`"redis"`、`"http"`）的出站 I/O 累计计数与耗时。

| 字段 / 声明 | 说明 |
| --- | --- |
| `std::string_view category_{}` | 静态类别名（未命中查询时为空视图） |
| `std::uint64_t count_{0}` | 该类别操作累计次数（饱和递增） |
| `std::uint64_t duration_micros_{0}` | 该类别累计耗时（微秒，饱和累加） |

`class request_io_metrics final`：由请求帧拥有并经 [`worker_services::io_metrics()`](#api-worker-services-h) 暴露给能力扩展的固定容量零分配计数表（`constexpr` 可拷贝/移动 `noexcept`）。

| 声明 | 说明 |
| --- | --- |
| `static constexpr std::size_t max_categories = 8;` | 单请求最多跟踪的独立类别数（超出后新类别静默忽略） |
| `constexpr void record(borrowed_text category, std::uint64_t duration_micros) noexcept` | 累加一次 `category` 耗时（空类别名忽略；`category` 须在请求期内保持存活） |
| `[[nodiscard]] constexpr std::span<const outbound_io_metric> entries() const& noexcept RUVIA_LIFETIMEBOUND` | 已记录类别切片（`const&& = delete`） |
| `[[nodiscard]] constexpr outbound_io_metric find(std::string_view category) const& noexcept RUVIA_LIFETIMEBOUND` | 按名查找单项指标；未发生时返回默认全零 `outbound_io_metric{}`（`const&& = delete`） |

`class scoped_request_io_timer final`：基于 `steady_clock` 的 RAII 出站 I/O 计时守卫（不可复制、不可移动）。

| 声明 | 说明 |
| --- | --- |
| `scoped_request_io_timer(request_io_metrics* metrics, borrowed_text category) noexcept` | `metrics != nullptr` 时记录起始时刻；`metrics == nullptr`（如 `web_worker_context` 后台作业）时零开销跳过 |
| `~scoped_request_io_timer() noexcept` | 作用域退出时计算微秒耗时并写入 `metrics->record(...)` |

`struct access_log_attribute final`：附加到 `access_log_record` 的单条请求级键值属性（如 `trace_id`、`tenant_id`）；成员 `std::string_view key_{}`、`std::string_view value_{}`，视图仅在回调期间有效。

`class access_log_record final`：一次带最终状态的终态响应——完整缓冲响应头到达传输、流式头已提交、或 CONNECT/WebSocket 握手头到达传输（长期处理器运行前）后交付。

| 声明 | 说明 |
| --- | --- |
| `constexpr std::string_view method() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 方法文本；借用本记录 |
| `constexpr http_known_method known_method() const noexcept` | 已知方法枚举（[`"ruvia/http_message.h"`](ruvia-http.md#api-http-message-h)） |
| `constexpr std::string_view path() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 请求路径；借用本记录 |
| `constexpr ip_address client_address() const noexcept` | 经可信代理判定的客户端地址 |
| `constexpr ip_address remote_address() const noexcept` | socket 对端地址 |
| `constexpr http_status_code status() const noexcept` | 最终状态（[`"ruvia/http_status.h"`](ruvia-http.md#api-http-status-h)） |
| `constexpr std::uint64_t duration_micros() const noexcept` | 耗时（微秒） |
| `constexpr std::span<const outbound_io_metric> outbound_io() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 本请求记录的全部类别出站 I/O 累计指标（如 `"db"`、`"redis"` 及下游自定义类别；底层由零分配定长表 `request_io_metrics` 与 RAII `scoped_request_io_timer` 采集） |
| `constexpr outbound_io_metric outbound_io(std::string_view category) const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 按类别名查询单项出站 I/O 指标（同 `request_io_metrics::find(category)`，命中时借用记录中的类别名，未发生时返回空 `category_ = {}`、计数与耗时为 0 的 `outbound_io_metric`） |
| `constexpr http_protocol_version protocol_version() const noexcept` | 协议版本 |
| `constexpr std::uint64_t bytes_sent() const noexcept` | 本地传输已写出的响应正文长度，等于 `send_progress().body_bytes_`，不含头部、分帧和重传 |
| `constexpr response_send_progress send_progress() const noexcept` | [发送快照](#api-response-send-h)，按值返回。已提交后中断可据 `failed` 区分截断与正常结束；升级握手不统计升级后的流量 |
| `constexpr std::string_view route_pattern() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 命中的路由模板（如 `"/users/:id"`）；未命中路由或绕过路由服务时为空；借用本记录 |
| `constexpr std::span<const access_log_attribute> attributes() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 请求级自定义键值属性视图；借用本记录且仅在回调期间有效 |

#### 5.4.2 `class connection_failure_record final`

一个因逃逸会话的异常而丢失的连接：响应不可撤回点之后的处理器缺陷、自身失败的错误处理器或资源耗尽。服务器关闭该连接并继续服务。响应提交前失败的请求经 `on_error` 以 5xx 回答，不到这里；唯一例外是在连接自身传输上写临时头或 `100 Continue` 失败，会结束连接并在此上报（对端复位/关闭或服务器取消的 I/O 除外）。

| 声明 | 说明 |
| --- | --- |
| `constexpr ip_address remote_address() const noexcept` | 对端地址；连接已消失或失败发生在解析前时为空 |
| `std::exception_ptr exception() const noexcept` | 从不为空；重抛以检查 |

#### 5.4.3 `class connection_event final`

接入时的传输事实，不采用 HTTP 转发头；事件可复制。可直接读取 `connection_id()`、`local()`、`remote()`，或调用 `endpoint_snapshot()` 按值取出端点。

| 声明 | 说明 |
| --- | --- |
| `constexpr connection_event(std::uint64_t id, ip_endpoint local, ip_endpoint remote, connection_carrier carrier = connection_carrier::tcp) noexcept` | 构造 |
| `[[nodiscard]] constexpr std::uint64_t connection_id() const noexcept`<br>`[[nodiscard]] constexpr ip_endpoint local() const noexcept`<br>`[[nodiscard]] constexpr ip_endpoint remote() const noexcept`<br>`[[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept` | 连接 ID、本端端点、对端端点与值快照 |
| `[[nodiscard]] constexpr connection_carrier carrier() const noexcept` | 底层传输承载（`tcp` 或 `quic`） |
| `[[nodiscard]] constexpr bool quic() const noexcept` | `carrier() == connection_carrier::quic` |

#### 5.4.4 `enum class connection_close_reason : std::uint8_t`

| 枚举值 | 说明 |
| --- | --- |
| `normal` | 正常结束 |
| `peer_eof` | 对端结束 |
| `timeout` | 超时 |
| `cancelled` | 被取消（停止、移除监听等） |
| `aborted` | 被中止 |
| `protocol_error` | 协议错误 |
| `transport_error` | 传输错误 |
| `handler_error` | 处理器错误 |

#### 5.4.5 `connection_close_info`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `reason_` | `connection_close_reason` | `connection_close_reason::normal` | 关闭原因 |
| `bytes_in_` | `std::uint64_t` | `{}` | 实际接收的传输字节（含 TLS 密文与 QUIC 重传；重放前缀不重复计） |
| `bytes_out_` | `std::uint64_t` | `{}` | 实际发送的传输字节 |
| `requests_` | `std::uint64_t` | `{}` | 新请求头数，每请求一次；原始连接为 0 |

#### 5.4.6 `class tls_client_hello_record final`

可直接读取 `connection_id()`、`local()`、`remote()`；`endpoint_snapshot()` 按值复制端点，可在回调结束后继续使用，不延长 `message()` 的有效期。

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] constexpr std::uint64_t connection_id() const noexcept`<br>`[[nodiscard]] constexpr ip_endpoint local() const noexcept`<br>`[[nodiscard]] constexpr ip_endpoint remote() const noexcept`<br>`[[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept` | 连接 ID、本端端点、对端端点与可跨回调留存的值快照 |
| `[[nodiscard]] constexpr connection_carrier carrier() const noexcept` | TLS 握手的底层传输承载（`tcp` 或 `quic`） |
| `[[nodiscard]] constexpr bool quic() const noexcept` | HTTP/3（QUIC）的 TLS 为 `true`，TCP 上的 TLS 为 `false` |
| `[[nodiscard]] constexpr std::span<const std::byte> message() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 完整握手消息（RFC 9846 §4.1.2、RFC 5246 §7.4.1.2）：`msg_type` 1、3 字节长度与正文，已从多个记录或 CRYPTO 帧重组；HelloRetryRequest 后的第二个 ClientHello 作为独立记录再次交付 |

#### 5.4.7 `class http2_input_record final`（仅 `RUVIA_ENABLE_HTTP2`）

| 声明 | 说明 |
| --- | --- |
| `constexpr std::uint64_t connection_id() const noexcept` | 该连接所承载请求的 `connection_info::connection_id()` |
| `constexpr std::span<const std::byte> bytes() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | 线上顺序的入站字节；同一连接的记录拼接即从客户端连接前言（RFC 9113 §3.4）起的完整输入；边界是读取边界而非帧边界 |

#### 5.4.8 结构化协议记录（仅 `RUVIA_ENABLE_HTTP2` / `RUVIA_ENABLE_HTTP3`）

来自唯一的协议解析器/字段解码器的类型化事实，而非 TCP 读取边界；记录与解码字段视图只在回调期间有效。帧在处理最后一个负载片段前被观察；字段在解码器开始/字段/结束点、HTTP 校验前被观察。观察者不能改变输入、取消校验，观察也不意味着帧被接受。元数据字段契约见 [`"ruvia/http2_connection.h"`](ruvia-http.md#api-http2-connection-h)、[`"ruvia/http3_connection.h"`](ruvia-http.md#api-http3-connection-h)。

| 类型 | 声明 | 门槛 |
| --- | --- | --- |
| `http2_frame_record` | `constexpr std::uint64_t connection_id() const noexcept`；`const http2_frame_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | `RUVIA_ENABLE_HTTP2` |
| `http2_headers_record` | `constexpr std::uint64_t connection_id() const noexcept`；`const http2_header_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | `RUVIA_ENABLE_HTTP2` |
| `http3_frame_record` | `constexpr std::uint64_t connection_id() const noexcept`；`const http3_frame_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | `RUVIA_ENABLE_HTTP3` |
| `http3_field_record` | `constexpr std::uint64_t connection_id() const noexcept`；`const http3_field_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND`（删除 `const&&`） | `RUVIA_ENABLE_HTTP3` |

#### 5.4.9 回调类型别名

| 声明 | 门槛 / 说明 |
| --- | --- |
| `using access_log_callback = move_only_function<void(const access_log_record&) const noexcept>;` | 访问日志 |
| `using connection_failure_callback = move_only_function<void(const connection_failure_record&) const noexcept>;` | 连接失败；不得抛出（最后防线，编译期强制） |
| `using connection_admission_callback = move_only_function<bool(const connection_event&) const noexcept>;` | 准入；`false` 静默拒绝 |
| `using connection_open_callback = move_only_function<std::shared_ptr<void>(const connection_event&) const>;` | 打开；返回附加状态，可抛出 |
| `using connection_close_callback = move_only_function<void(const connection_event&, const std::shared_ptr<void>&, const connection_close_info&) const noexcept>;` | 关闭 |
| `using tls_client_hello_callback = move_only_function<void(const tls_client_hello_record&) const noexcept>;` | ClientHello 观察 |
| `using http2_input_callback = move_only_function<void(const http2_input_record&) const noexcept>;` | 仅 `RUVIA_ENABLE_HTTP2`：HTTP/2 原始输入 |
| `using http2_frame_callback = move_only_function<void(const http2_frame_record&) const noexcept>;` | 仅 `RUVIA_ENABLE_HTTP2` |
| `using http2_headers_callback = move_only_function<void(const http2_headers_record&) const noexcept>;` | 仅 `RUVIA_ENABLE_HTTP2` |
| `using http3_frame_callback = move_only_function<void(const http3_frame_record&) const noexcept>;` | 仅 `RUVIA_ENABLE_HTTP3` |
| `using http3_field_callback = move_only_function<void(const http3_field_record&) const noexcept>;` | 仅 `RUVIA_ENABLE_HTTP3` |

<a id="api-tls-config-h"></a>

### 5.5 `"ruvia/tls_config.h"` —— TLS 监听配置与身份来源

源码：[../ruvia-web/include/ruvia/tls_config.h](../ruvia-web/include/ruvia/tls_config.h)

**定位要点**

- **协议**：监听协商 TLS 1.2 或 1.3；TLS 1.2 套件仅 ECDHE + AEAD，按服务器偏好；拒绝重协商。托管 HTTP 监听只在启用 HTTP/2 的构建中选择 ALPN `h2`，否则只协商 `http/1.1` 或 `http/1.0`。配对 HTTP/3 用相同身份，TLS 1.3 与 ALPN `h3`。
- **Linux kTLS 与零缓冲复制**：在非 Windows 平台，TCP TLS 直接在非阻塞套接字上驱动 OpenSSL 并释放空闲记录缓冲，消除中间内存 BIO 环形缓冲拷贝。`tls_config::ktls_` 默认 `true`：在 Linux 且运行内核与协商密码套件支持时自动激活内核 `SOL_TLS`（入站应用数据直读至调用方缓冲、出站 gather 直写及 HTTP/1 单文件响应走内核 `sendfile`，并继续严格执行 `max_outgoing_records_` 上限）；内核或套件不支持、接管连接仍有未消费内存密文前缀或非 Linux 平台自动无损回退至用户态 OpenSSL。设为 `false` 显式禁用。
- **会话**：会话在同一监听的各 worker 间恢复，且只在建立时的 `server_name`（ASCII 大小写无关）下恢复，跨 `replace_tls_identities()` 有效；票据密钥按单调时钟每两小时（会话寿命）轮换，最后一次用于新票据后一个周期销毁。轮换与重试截止时间超出时钟范围时饱和到最大时间点。
- **票据续发**：TLS 1.3 恢复成功后仍签发新票据，支持客户端单次消费票据后连续恢复；TLS 1.2 仅在旧密钥解密时续发。避免复用同一票据的隐私建议见 [RFC 9846 §C.4](https://www.rfc-editor.org/rfc/rfc9846.html#appendix-C.4)。
- **421 检查（RFC 9110 §7.4）**：目标为 `https` 资源的请求，若本连接出示的证书的 subjectAltName DNS/IP 项（仅整标签通配；忽略 subject CN）不含其主机，则回 421；HTTP/2 只拒绝该流。明文监听对 `https` 目标回 421。`trusted_proxy_config` 中的对端豁免两项检查。
- **身份三选一**：`identities_` 为固定身份、证书库中的一个 ID、或证书库上的每握手选择器。固定身份选择顺序：精确 `sni_` 主机 → 通配 `sni_` 主机 → `local_addresses_` 项 → `primary_`；未提供或不匹配 `server_name` 的客户端仍被服务（产品选择，不发 RFC 9325 §3.7 `unrecognized_name`）。
- **凭据来源**：每个 `tls_identity_config` 只能有一种来源——两个 PEM 文件，或内存中的相同 PEM 文本（叶证书 + 链，及私钥）；混用或只给一半抛 `std::invalid_argument`。路径不得为空或含 NUL，以 UTF-8 交给 OpenSSL 与数据库驱动。HTTPS 监听以及基于 OpenSSL 的出站客户端（HTTP、原始 TCP、Redis）均支持文件路径与内存 PEM；原生数据库驱动直接读取身份文件，拒绝内存 PEM。非空口令解密私钥，二进制字节（含 NUL）保留。监听配置只暂存字节；启动/新增监听、替换身份与证书库更新在 worker 外解析一次并清除其拥有的口令/PEM 副本。

```cpp
ruvia::tls_config tls{
    .identities_ = ruvia::tls_fixed_identities{
        .primary_ = {.certificate_chain_file_ = "certs/default.crt", .private_key_file_ = "certs/default.key"},
        .sni_ = {{.host_ = "*.example.com", .identity_ = {.certificate_chain_file_ = "certs/wild.crt", .private_key_file_ = "certs/wild.key"}}},
    },
    .client_certificates_ = {.ca_file_ = "certs/clients-ca.pem", .requirement_ = ruvia::tls_client_certificate_requirement::required},
};
```

#### 5.5.1 `tls_identity_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `certificate_chain_file_` | `std::filesystem::path` | `{}` | 证书链 PEM 文件 |
| `private_key_file_` | `std::filesystem::path` | `{}` | 私钥 PEM 文件 |
| `certificate_chain_pem_` | `std::string` | `{}` | 内存证书链 PEM |
| `private_key_pem_` | `std::string` | `{}` | 内存私钥 PEM |
| `private_key_password_` | `std::string` | `{}` | 私钥口令 |
| `ocsp_response_` | `std::vector<std::byte>` | `{}` | 仅 HTTPS 监听身份（`primary_`、`sni_`、`local_addresses_`）；客户端与 `tls_certificate_store` 拒绝非空值（`std::invalid_argument`）。随该身份装订的 DER OCSPResponse（RFC 6960 §4.2.1；RFC 6066 §8 status_request；TLS 1.3 中为叶 CertificateEntry 扩展，RFC 8446 §4.4.2.1），只发给请求 OCSP 状态的客户端。空则不装订；非法 DER（含尾随字节或 BER）在身份加载时抛 `std::invalid_argument`。原样发送，证书关联、签名与新鲜度由调用方负责；不抓取不刷新，续期经 `replace_tls_identities()` 随身份安装 |

| 声明 | 说明 |
| --- | --- |
| `bool empty() const noexcept` | 未配置任何来源、口令或装订 |

#### 5.5.2 常量与别名

| 声明 | 说明 |
| --- | --- |
| `inline constexpr std::uint64_t max_outgoing_tls_records = std::uint64_t{1} << 23;` | 每个 `max_outgoing_records_` 的上限与默认值：连接级记录预算，低于 RFC 9846 §5.5 AES-GCM 单密钥使用上限；计入握手、控制与 KeyUpdate 记录，密钥更新不重置，到达即结束连接 |
| `using tls_certificate_id = std::uint64_t;` | 证书库中身份的 ID |
| `using tls_certificate_selector = move_only_function<std::optional<tls_certificate_selection_result>(const tls_certificate_selection&) const>;` | 每握手选择器：`nullopt`、抛异常或无效身份、策略均拒绝握手（含恢复握手）；不同 Worker 可并发调用，可变状态自行同步 |
| `tls_certificate_selection_result` | 选择 `certificate_id_`，也可直接从 ID 构造。TCP TLS 可逐连接覆盖 `minimum_version_` 与 `allow_http2_`。禁用 HTTP/2 同时从 HTTP 和原始连接的 ALPN 选择中排除 `h2`，其他协议保持服务器偏好顺序；客户端提供 ALPN 却无交集则拒绝握手。QUIC 始终要求 TLS 1.3 |
| `class tls_certificate_store;` | 前置声明，定义见 [5.6](#api-tls-certificate-store-h) |

#### 5.5.3 `tls_certificate_selection`

不可变 ClientHello 视图，只在选择回调期间有效；线上列表已解码为主机字节序 `uint16` 协议标识与 ALPN 名视图，缺失扩展为空视图；不需要 OpenSSL 对象、文件访问或借用的应用身份。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `connection_id_` | `std::uint64_t` | `{}` | 连接 ID |
| `remote_address_` | `ip_address` | 默认构造 | 对端地址 |
| `remote_port_` | `port_number` | `{}` | 对端端口 |
| `server_name_` | `std::string_view` | 默认构造 | SNI；未发送为空 |
| `local_address_` | `std::optional<ip_address>` | 默认构造 | 实际目的地址 |
| `local_port_` | `port_number` | `{}` | 本端端口 |
| `carrier_` | `connection_carrier` | `connection_carrier::tcp` | 握手传输承载（`tcp` 或 `quic`） |
| `legacy_version_` | `std::uint16_t` | `{}` | ClientHello legacy_version |
| `cipher_suites_` | `std::span<const std::uint16_t>` | 默认构造 | 密码套件 |
| `signature_algorithms_` | `std::span<const std::uint16_t>` | 默认构造 | 签名算法 |
| `supported_versions_` | `std::span<const std::uint16_t>` | 默认构造 | 支持版本 |
| `supported_groups_` | `std::span<const std::uint16_t>` | 默认构造 | 支持组 |
| `alpn_` | `std::span<const std::string_view>` | 默认构造 | ALPN 协议名 |

| 声明 | 说明 |
| --- | --- |
| `constexpr bool quic() const noexcept` | `carrier_ == connection_carrier::quic` |
| `bool offers_signature_algorithm(std::uint16_t algorithm) const noexcept` | 客户端是否提供该签名方案（可据此选 RSA / ECDSA 证书） |

#### 5.5.4 枚举

**`enum class tls_version : std::uint16_t`** —— TLS 线上 ProtocolVersion；不提供 TLS 1.0/1.1（RFC 8996 §2-3、RFC 9325 §3.1.1）。

| 枚举值 | 值 |
| --- | --- |
| `tls_1_2` | `0x0303` |
| `tls_1_3` | `0x0304` |

**`enum class tls_client_certificate_requirement : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `optional` | 接纳无证书客户端；提供的证书仍须验证 |
| `required` | 拒绝无证书客户端 |

#### 5.5.5 客户端证书与附加身份

**`tls_client_certificate_config`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `ca_file_` | `std::optional<std::filesystem::path>` | `{}` | 验证客户端证书的 CA 包 |
| `requirement_` | `tls_client_certificate_requirement` | `tls_client_certificate_requirement::optional` | 要求程度 |

**`tls_sni_config`** —— 客户端 `server_name` 等于 `host_`（ASCII 大小写无关）时出示。`"*.example.com"` 通配恰好覆盖最左一个完整标签（RFC 6125 §6.4.3）：匹配 `a.example.com`，不匹配 `example.com` 或 `a.b.example.com`；精确主机优先于覆盖同名的通配。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `host_` | `std::string` | `{}` | 主机名或通配 |
| `identity_` | `tls_identity_config` | `{}` | 身份 |

**`tls_local_address_config`** —— 连接到达 `address_`（数字、非未指定地址；IPv4 映射 IPv6 等同其 IPv4）且客户端未发 `server_name` 或不匹配任何 `sni_` 时出示；典型是通配地址监听上以 IP 字面量连接的客户端（RFC 6066 禁止在 SNI 中写 IP）。TLS over TCP 与 HTTP/3 都使用实际目的地址，包括通配监听。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `address_` | `std::string` | `{}` | 本端地址 |
| `identity_` | `tls_identity_config` | `{}` | 身份 |

#### 5.5.6 身份来源

**`tls_fixed_identities`** —— 配置中固定的身份；每次握手在处理 ClientHello 时选择一次。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `primary_` | `tls_identity_config` | `{}` | 兜底身份 |
| `sni_` | `std::vector<tls_sni_config>` | `{}` | 按 SNI 的附加身份 |
| `local_addresses_` | `std::vector<tls_local_address_config>` | `{}` | 按本端地址的附加身份 |

**`tls_stored_identity`** —— 每次握手出示证书库中当前存于 `id_` 的证书；库由所有 worker 与两种 TLS 传输共享。`store_` 为空或 `id_` 为零抛 `std::invalid_argument`；`id_` 不在快照中时拒绝握手。更新库不重建上下文、票据密钥或缓存。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `store_` | `std::shared_ptr<tls_certificate_store>` | 空 | 证书库 |
| `id_` | `tls_certificate_id` | `{}` | 身份 ID |

**`tls_selected_identities`** —— `select_` 按握手从共享库中选择 ID；任一指针为空抛 `std::invalid_argument`。更新库不重建上下文、票据密钥或缓存。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `store_` | `std::shared_ptr<tls_certificate_store>` | 空 | 证书库 |
| `select_` | `std::shared_ptr<const tls_certificate_selector>` | 空 | 选择器 |

#### 5.5.7 `tls_config`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `identities_` | `std::variant<tls_fixed_identities, tls_stored_identity, tls_selected_identities>` | `{}`（即空的 `tls_fixed_identities`） | 唯一身份来源 |
| `client_certificates_` | `tls_client_certificate_config` | `{}` | 客户端证书验证 |
| `max_outgoing_records_` | `std::uint64_t` | `max_outgoing_tls_records` | 取值 `1..max_outgoing_tls_records` |
| `ktls_` | `bool` | `true` | Linux TCP TLS 机会性启用内核 `SOL_TLS`（不支持或非 Linux 平台自动回退用户态 OpenSSL；`false` 显式关闭；仅作用于 TCP TLS，不影响 HTTP/3 QUIC） |

托管 HTTP 服务自行协商 HTTP 版本。自定义 ALPN 属于原始连接的 [`connection_tls`](#api-listen-config-h)，更换 TLS 身份不改变 ALPN。

<a id="api-tls-certificate-store-h"></a>

### 5.6 `"ruvia/tls_certificate_store.h"` —— 增量证书库

源码：[../ruvia-web/include/ruvia/tls_certificate_store.h](../ruvia-web/include/ruvia/tls_certificate_store.h)

**定位要点**

- **线程安全、可独立使用**：写操作串行化但不阻塞 worker；在 caller 的阻塞池上准备不可变快照，再在 caller 上原子发布。失败或被拒的更新不改变库。
- **快照语义**：握手在调用选择器前取得快照，替换或删除其所选 ID 不会使该握手失效；已建立连接保留其 OpenSSL 引用。冷任务保留库状态并拥有输入，即使本对象已销毁。
- **共享所有权**：不可复制；`tls_config` 经 `tls_stored_identity` / `tls_selected_identities` 的 `std::shared_ptr` 共享持有。
- **执行约束**：须在 `caller` 上 `co_await`，在别处等待抛 `std::logic_error`；caller 须附带 `blocking_pool` 用于解析或快照准备。池拒绝抛 `blocking_operation_rejected`；加载异常原样传播；停止中的 caller 无法发布——提交前/准备后抛 `std::runtime_error`，等待池时抛 `blocking_operation_rejected`。已开始的任务须被等待/join。无单次调用超时或令牌。
- **秘密处理**：返回冷任务前库把秘密复制到堆存储并清除传入副本（失败亦然）；丢弃冷任务清除其保留副本；任何分离的准备拥有并清除自身输入，从不发布。

```cpp
auto store = std::make_shared<ruvia::tls_certificate_store>();
co_await store->insert_or_assign(caller, 1, {.certificate_chain_file_ = "a.crt", .private_key_file_ = "a.key"});
listen_cfg.tls_.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 1};
```

#### 5.6.1 `class tls_certificate_store final`

| 声明 | 说明 |
| --- | --- |
| `tls_certificate_store()` | 空库 |
| `~tls_certificate_store()` | 析构；已返回的冷任务仍保留库状态并拥有输入 |
| `tls_certificate_store(const tls_certificate_store&) = delete` | 禁止复制：库经 `std::shared_ptr` 共享，而非复制 |
| `tls_certificate_store& operator=(const tls_certificate_store&) = delete` | 禁止复制赋值 |
| `task<void> insert_or_assign(worker_ref caller, tls_certificate_id id, tls_identity_config identity)` | 新增或替换一个身份；ID 为零抛 `std::invalid_argument`；`identity` 不得含 `ocsp_response_` |
| `task<bool> erase(worker_ref caller, tls_certificate_id id)` | 删除；ID 不存在时返回 `false`，不提交阻塞工作 |
| `bool contains(tls_certificate_id id) const noexcept` | 是否存在 |
| `std::size_t size() const noexcept` | 身份数 |

<a id="api-asio-ip-endpoint-h"></a>

### 5.7 `"ruvia/asio_ip_endpoint.h"` —— Asio 地址与端点无损桥接

源码：[../ruvia-web/include/ruvia/asio_ip_endpoint.h](../ruvia-web/include/ruvia/asio_ip_endpoint.h)

把 `ruvia-http` 的纯值 [`ip_address` / `ip_endpoint`](ruvia-http.md#api-ip-address-h) 与 Asio 的 `asio::ip::address`、`asio::ip::tcp::endpoint`、`asio::ip::udp::endpoint` 无损互转（保留 IPv4/IPv6 字节与 IPv6 `scope_id`），供自定义传输、UDP/QUIC 套接字与第三方 Asio 组件直接组合。

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] inline ip_address to_ip_address(const asio::ip::address& address) noexcept` | Asio IPv4 / IPv6 地址转 `ip_address`（保留 `scope_id`） |
| `[[nodiscard]] inline asio::ip::address to_asio_address(const ip_address& address) noexcept` | `ip_address` 转 `asio::ip::address` |
| `[[nodiscard]] inline ip_endpoint to_ip_endpoint(const asio::ip::tcp::endpoint& endpoint) noexcept` | Asio TCP 端点转 `ip_endpoint` |
| `[[nodiscard]] inline ip_endpoint to_ip_endpoint(const asio::ip::udp::endpoint& endpoint) noexcept` | Asio UDP 端点转 `ip_endpoint` |
| `[[nodiscard]] inline asio::ip::tcp::endpoint to_asio_tcp_endpoint(const ip_endpoint& endpoint) noexcept` | `ip_endpoint` 转 Asio TCP 端点 |
| `[[nodiscard]] inline asio::ip::udp::endpoint to_asio_udp_endpoint(const ip_endpoint& endpoint) noexcept` | `ip_endpoint` 转 Asio UDP 端点 |
| `inline void close_socket(asio::ip::tcp::socket& socket) noexcept` | 依次 `cancel`、`shutdown(shutdown_both)`、`close` 并忽略底层错误码 |
| `[[nodiscard]] std::optional<asio::ip::address> try_parse_asio_ip_address(std::string_view text) noexcept` | 严格解析完整 IP 字面量（拒绝内嵌 NUL、方括号、端口与前导零 IPv4 段） |

<a id="api-inbound-buffer-h"></a>

### 5.8 `"ruvia/inbound_buffer.h"` —— 两级实时入站缓冲预算

源码：[../ruvia-web/include/ruvia/inbound_buffer.h](../ruvia-web/include/ruvia/inbound_buffer.h)

**定位要点**

- **两级配额**：单连接账本 `inbound_buffer_account` 同时受连接自身上限与所属 Worker 总预算 `inbound_buffer_budget` 约束；任一级超限立即抛 `inbound_buffer_limit_error`（派生自 `std::bad_alloc`，Ruvia 服务端将其映射为 HTTP `503`）。
- **Worker 亲和与析构不变量**：无内部锁；`inbound_buffer_budget` 必须长于绑定它的全部 `inbound_buffer_account`，每个 `inbound_buffer_account` 必须长于其发出的全部非空 `inbound_buffer_reservation`；**`~inbound_buffer_budget()` 与 `~inbound_buffer_account()` 在析构时若仍有未归还字节（`used() != 0`），均直接调用 `std::terminate()`**。
- **第三方组合**：自定义协议宿主、`server_connection` 处理程序或消息帧累加器可直接使用该预算树统一治理实时入站内存。

| 类型 / 声明 | 说明 |
| --- | --- |
| `class inbound_buffer_limit_error final : public std::bad_alloc` | 预算耗尽异常；`what()` 返回 `"inbound buffer memory budget exhausted"` |
| `explicit inbound_buffer_budget(std::size_t limit)` | Worker 级预算；`limit == 0` 抛 `std::invalid_argument`；不可复制或移动 |
| `std::size_t inbound_buffer_budget::limit() const noexcept` / `used() const noexcept` / `available() const noexcept` | 总上限、已用字节与剩余可用字节 |
| `inbound_buffer_account(inbound_buffer_budget& worker, std::size_t limit)` | 单连接账本；`limit == 0` 抛 `std::invalid_argument`；不可复制或移动 |
| `inbound_buffer_reservation inbound_buffer_account::reserve(std::size_t bytes_value)` | 同时向连接与 Worker 扣减 `bytes_value` 并返回 RAII 预留令牌 |
| `std::size_t inbound_buffer_account::limit() const noexcept` / `used() const noexcept` / `available() const noexcept` | `available()` 返回连接剩余与 Worker 剩余中的较小值 |
| `class inbound_buffer_reservation final` | Move-only RAII 预留：支持默认空构造、`explicit inbound_buffer_reservation(inbound_buffer_account*)`、`inbound_buffer_reservation(inbound_buffer_account&, std::size_t)`；`account()`、`bytes()`、`resize_to(target_bytes)`（扩容超限抛 `inbound_buffer_limit_error` 且保持原预留不变）、`shrink_to(target_bytes) noexcept`、`clear() noexcept`、`release() noexcept`、`swap(other) noexcept` |

<a id="api-tls-client-hello-h"></a>

### 5.9 `"ruvia/tls_client_hello.h"` —— TLS ClientHello 握手解析与指纹

源码：[../ruvia-web/include/ruvia/tls_client_hello.h](../ruvia-web/include/ruvia/tls_client_hello.h)

解析原始 TLS ClientHello 握手消息（自动过滤 RFC 8701 GREASE 值，支持裸握手消息或带单条 ContentType `0x16` 记录头的缓冲区），并基于 OpenSSL `EVP_MD_CTX` 计算 JA3、JA4（区分 TCP `t` 与 QUIC `q`）及 PeetPrint 指纹；可直接配合 [`tls_client_hello_callback`](#api-server-observation-h) 使用。

| 符号 / 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] constexpr bool is_tls_grease_value(std::uint16_t value) noexcept` | RFC 8701 GREASE 值判定 |
| `struct tls_client_hello_fingerprints final` | 拥有型指纹聚合：`std::string ja3_`、`std::string ja3_raw_`、`std::string ja4_`、`std::string peetprint_`、`std::string peetprint_hash_` |
| `class tls_client_hello final` | 默认构造 `tls_client_hello() noexcept = default`；版本查询 `constexpr std::uint16_t legacy_version() const noexcept`、`std::uint16_t version() const noexcept`；左值借用访问器（均标 `[[nodiscard]]`、`const& noexcept RUVIA_LIFETIMEBOUND` 且 `const&& = delete`）：`cipher_suites()` / `extensions()` / `supported_groups()` / `signature_algorithms()` / `supported_versions()` 返回 `std::span<const std::uint16_t>`，`ec_point_formats()` 返回 `std::span<const std::uint8_t>`，`alpn()` 返回 `std::span<const std::string>`，`server_name()` 返回 `std::string_view`；配对右值提取器（均标 `[[nodiscard]]`、`&& noexcept`，移出后对应字段置空）：`take_cipher_suites()` / `take_extensions()` / `take_supported_groups()` / `take_signature_algorithms()` / `take_supported_versions()` 返回 `std::vector<std::uint16_t>`，`take_ec_point_formats()` 返回 `std::vector<std::uint8_t>`，`take_alpn()` 返回 `std::vector<std::string>`，`take_server_name()` 返回 `std::string`；指纹计算（均返回 `std::string` 或 `tls_client_hello_fingerprints`）：`ja3_raw() const`、`ja3() const`、`ja4(connection_carrier carrier = connection_carrier::tcp) const`、`peetprint() const`、`peetprint_hash() const`、`fingerprints(connection_carrier carrier = connection_carrier::tcp) const` |
| `[[nodiscard]] std::optional<tls_client_hello> parse_tls_client_hello(std::span<const std::byte> message)`<br>`[[nodiscard]] std::optional<tls_client_hello> parse_tls_client_hello(std::string_view message)`<br>`[[nodiscard]] std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::span<const std::byte> message, connection_carrier carrier = connection_carrier::tcp)`<br>`[[nodiscard]] std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::string_view message, connection_carrier carrier = connection_carrier::tcp)` | 解析完整 ClientHello 或一步计算全部指纹；长度不符、类型不符或字段越界返回 `std::nullopt` |

<a id="api-http3-quic-tls-h"></a>

### 5.10 `"ruvia/http3_quic_tls.h"` —— QUIC-TLS 适配器

源码：[../ruvia-web/include/ruvia/http3_quic_tls.h](../ruvia-web/include/ruvia/http3_quic_tls.h)

仅 `RUVIA_ENABLE_HTTP3`。经 `ngtcp2_crypto_ossl` 把 OpenSSL 接到 [`http3_quic_connection`](ruvia-http.md#api-http3-quic-connection-h)（RFC 9001），供自建 QUIC 驱动按需组合；内置 HTTP/3 监听与 HTTP 客户端走同一组函数。

此头只前置声明原生 TLS 类型；自行创建或操作 `SSL_CTX` / `SSL` 的调用方须显式包含 OpenSSL 头并链接 `OpenSSL::SSL`。

| 阶段 | 服务端 | 客户端 |
| --- | --- | --- |
| 启动期 `SSL_CTX` | 证书等身份自行安装（如 `tls_certificate::install`），再 `configure_http3_server_tls_context` | `configure_http3_client_tls_context` |
| 每连接 TLS 会话 | `http3_quic_tls_session::server(context)` | `http3_quic_tls_session::client(context, server_name)` |
| 建连 | `transport_.configure_crypto_callbacks_ = install_http3_quic_server_crypto_callbacks` | `transport_.configure_crypto_callbacks_ = install_http3_quic_client_crypto_callbacks` |
| 首个数据报前 | `bind(connection)`（自动绑定票据恢复条件） | `bind(connection)` |

| 符号 / 声明 | 说明 |
| --- | --- |
| `enum class http3_quic_early_data : std::uint8_t { disabled, enabled };` | 服务端 QUIC 0-RTT early data 准入开关 |
| `void install_http3_quic_client_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept;`<br>`void install_http3_quic_server_crypto_callbacks(ngtcp2_callbacks& callbacks) noexcept;` | 符合 [`http3_quic_configure_crypto_callbacks`](ruvia-http.md#api-http3-quic-connection-h)：安装包保护、密钥更新、Retry 完整性与 CSPRNG 回调 |
| `void configure_http3_client_tls_context(ssl_ctx_st& context, const client_tls_config_storage& config);` | 仅启动期：应用 [`configure_client_tls_context`](#api-client-tls-h) 并限定 TLS 1.3（RFC 9001 §4.2）；会话缓存与票据存储归调用方。QUIC TLS 后端初始化或 OpenSSL 拒绝版本范围时抛 `std::runtime_error` |
| `void configure_http3_server_tls_context(ssl_ctx_st& context, http3_quic_early_data early_data = http3_quic_early_data::disabled);` | 仅启动期：限定 TLS 1.3 与 ALPN 仅 `h3`（报价无 `h3` 则握手失败，RFC 9114 §3.1、RFC 9001 §8.1），配置会话票据回调与各连接默认的 0-RTT 策略。`early_data == enabled` 时接受 0-RTT 并关闭 OpenSSL 单进程防重放缓存，重放由调用方约束（如 RFC 8470）。证书、客户端校验、SNI 与票据密钥归调用方。失败抛 `std::runtime_error` |
| `class http3_quic_tls_session final` | 单连接 TLS 侧：`SSL`、`ngtcp2_crypto_ossl` 上下文与适配器连接引用。仅可移动（`noexcept`），被引用的状态块地址稳定；已绑定连接须先于会话销毁或不再使用 |
| `[[nodiscard]] static http3_quic_tls_session client(ssl_ctx_st& context, std::string_view server_name);` | 按 [`prepare_client_tls_stream`](#api-client-tls-h) 设置 SNI（IP 字面量除外）、SAN 主机名 / IP 校验与 ALPN `h3`。准备失败抛携 `client_tls_setup_error` 码的 `std::system_error`，OpenSSL 或适配器失败抛 `std::runtime_error` |
| `[[nodiscard]] static http3_quic_tls_session server(ssl_ctx_st& context);` | 服务端会话；OpenSSL 或适配器失败抛 `std::runtime_error` |
| `[[nodiscard]] ssl_st& native() & noexcept RUVIA_LIFETIMEBOUND;`<br>`[[nodiscard]] const ssl_st& native() const& noexcept RUVIA_LIFETIMEBOUND;` | 借用 `SSL`（ex_data、恢复会话、早期数据、握手结果），有效至会话销毁或被移出；右值重载 `= delete` |
| `void bind(http3_quic_connection& connection);` | 首个数据报前绑定同角色连接，连接地址须保持不变。服务端自动从实际连接读取 QUIC 版本、可记忆的传输参数、`http3().local_settings()` 与 TLS 会话的 0-RTT 策略。任一变化都须重新握手，不能用旧票据恢复（RFC 9001 §4.6.1、RFC 9114 §7.2.8）；本地输出上限等非线上配置不影响恢复。角色不符、重复绑定会话或连接已有 TLS 句柄抛 `std::logic_error`；编码或 OpenSSL 失败抛 `std::runtime_error`。失败不发布连接绑定。 |
| `[[nodiscard]] static http3_quic_connection* bound_connection(const ssl_st& tls) noexcept;` | 供只收到 `SSL` 的 OpenSSL 回调（如新会话回调）取回已绑定连接，未绑定为空；`tls` 须属于某个 `http3_quic_tls_session` |

<a id="api-quic-connection-id-h"></a>

### 5.11 `"ruvia/quic_connection_id.h"` —— 自路由连接 ID 与无状态重置令牌

源码：[../ruvia-web/include/ruvia/quic_connection_id.h](../ruvia-web/include/ruvia/quic_connection_id.h)

仅 `RUVIA_ENABLE_HTTP3`。服务端自选连接 ID（RFC 9000 §5.1）自带所属 worker，且不在线面暴露可关联的固定前缀（RFC 9000 §9.5）：同一连接的兄弟 ID 无共同字节，客户端自选 ID 仅以 2^-16 概率通过标签校验。全部函数只依赖密钥与入参，共享同一密钥的 worker 或进程路由与重置结果一致；内置 HTTP/3 监听与 Linux `SO_ATTACH_REUSEPORT_CBPF` 选择器使用同一方案。

| 字节 | 内容 |
| --- | --- |
| 0..1 | 所属 worker 索引异或掩码（大端） |
| 2..3 | 对 worker 索引与随机字节的 16 位键控标签 |
| 4..19 | 16 字节 CSPRNG 随机数 |

| 符号 / 声明 | 说明 |
| --- | --- |
| `inline constexpr std::size_t quic_routed_cid_bytes = 20;` | 自路由连接 ID 长度 |
| `using quic_endpoint_secret = std::array<std::byte, 32>;` | 端点密钥：以 [`fill_random_bytes`](#api-crypto-h) 生成一次，服务该端点的全部 worker 共享并保密 |
| `[[nodiscard]] std::optional<quic_cid> make_routed_quic_cid(const quic_endpoint_secret& secret, std::size_t worker_index) noexcept;` | 签发归 `worker_index` 的新 ID；`worker_index` 超过 65535 或 CSPRNG 失败返回 `std::nullopt` |
| `[[nodiscard]] std::optional<std::size_t> routed_quic_cid_owner(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept;` | 目的 ID 指向的 worker；非该密钥签发（长度或标签不符）或不小于 `worker_count` 时返回 `std::nullopt` |
| `[[nodiscard]] std::size_t quic_initial_worker(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept;` | 以密钥对客户端首个 Initial 的自选目的 ID 做键控哈希选出 worker（`worker_count` 须为正）：重传落到同一 worker 且无需逐连接状态，不知密钥者无法选择 worker |
| `[[nodiscard]] std::optional<http3_quic_stateless_reset_token> make_quic_stateless_reset_token(const quic_endpoint_secret& secret, byte_view cid) noexcept;` | 由密钥派生 `cid` 的无状态重置令牌（RFC 9000 §10.3.2）；`cid` 超过 `quic_max_cid_bytes` 或派生失败返回 `std::nullopt` |

---

<a id="web-routing"></a>

## 6. 路由与控制器

[`controller.h`](#api-controller-h) 提供声明式控制器宏，[`router.h`](#api-router-h) 提供可独立挂在 `request_stream` 上的显式路由器。两种入口共享[处理器与模型签名](#api-route-handler-h)与同一份控制器类型描述。宿主的中间件、Worker 状态、回退处理器与限流由 [`dispatch_configuration.h`](#api-dispatch-configuration-h) 单独提供。

<a id="api-controller-h"></a>

### 6.1 `"ruvia/controller.h"` —— 控制器与路由宏

源码：[../ruvia-web/include/ruvia/controller.h](../ruvia-web/include/ruvia/controller.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 6.1.1 定位要点

- **控制器**：`final`、可默认构造、不继承任何框架基类的类；宏在类内生成私有注册函数与静态注册标志。违反 `final` / 默认构造在注册处 `static_assert` 失败（“controller must be final” / “controller must be default constructible”）。
- **一次声明、每 worker 一实例**：路由声明不使用 `this` 或实例成员，路径与选项在编译路由计划时求值一次。冲突检查通过后才为每个 worker 构造并绑定独立的控制器实例，退休时分别销毁。处理器成员函数在所属 worker 上对该实例调用，可安全使用无锁的成员状态。
- **静态注册与显式挂载**：`RUVIA_ROUTES_END` 声明 `inline static const bool` 注册标志，静态初始化期向 `application` 登记控制器（GCC/Clang 以 `__attribute__((used))` 保留，MSVC 依赖内联变量动态初始化），首次启用路由时封存登记集合；[`test_app::controllers<...>()`](#api-test-app-h) 与 [`router::controllers<...>()`](#api-router-h) 复用同一编译期控制器注册描述，可在独立测试与独立 `http_server` 上按需挂载指定控制器。
- **路径规范形式**：路由模式与请求路径按同一规范形式比较（`ruvia::uri_paths_equivalent`）：以字面 `/` 切段，段内按百分号解码后的字节比较；`"/users/%61dmin"` 命中 `"/users/admin"`，十六进制大小写无关，`%2F` 留在段内。前缀作用域中间件、前缀错误处理器与解码后的路径参数使用同一形式；仅拼写不同的两个模式属于重复注册。
- **路径模式**：静态段 `/api/hello`；命名参数段 `/api/users/:id`（`c.request().param("id")`）；尾部通配 `/api/files/*`（`c.request().param("*")`）。反向生成用 [`context::url_for`](#api-context-h)，模式即路由身份。
- **隐式 HEAD**：`GET` 路由（缓冲与响应流/SSE）同时应答 `HEAD`，同一处理器与中间件运行、正文省略；WebSocket `GET` 路由不提供隐式 `HEAD`，需显式 `RUVIA_HEAD`。
- **静态库链接**：可在 `application::run()` 前用 `ruvia::register_controller<T>()` 或 `RUVIA_LINK_CONTROLLER(T)` 显式引用已声明的控制器。按库保留控制器目标文件见 [`ruvia_link_controllers`](README.md#ruvia-link-controllers)。
- **零模型编解码头传染**：`"ruvia/controller.h"` 不传递包含模型编解码头；路由处理器使用模型绑定校验器时按需包含 [`"ruvia/model_binding.h"`](#api-model-binding-h)。

#### 6.1.2 使用指引

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/rate_limiting.h"

class auth_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (!c.request().header("Authorization")) {
            c.respond(c.error_response({.status_ = ruvia::http_status::unauthorized}));
            co_return;
        }
        co_await next_value();
    }
};

class users_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/api", auth_middleware)

    RUVIA_ROUTES_BEGIN(users_controller)
    RUVIA_GET("/users/:id", show);
    RUVIA_POST("/users", create, ruvia::body_limit<65536>, ruvia::rate_limit<10, 1000>);
    RUVIA_ON((ruvia::http_known_method::put, ruvia::http_known_method::delete_), ("/items/:id", "/legacy/:id"), item)
    RUVIA_GROUP_BEGIN("/admin", auth_middleware)
    RUVIA_GET("/status", status);
    RUVIA_GROUP_END
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
        co_return c.text(std::string(c.request().param("id").value()));
    }
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c) { co_return c.response_body({.status_ = ruvia::http_status::created}); }
    ruvia::task<ruvia::http_response> item(ruvia::buffered_context& c) { co_return c.response_body(); }
    ruvia::task<ruvia::http_response> status(ruvia::buffered_context& c) const { co_return c.text(ruvia::static_text("ok")); }
};
```

- **访问控制**：`RUVIA_CONTROLLER_GROUP` 与 `RUVIA_ROUTES_BEGIN` 都以 `private:` 开头，其后的成员默认私有；需要公开成员时在宏之后重新写 `public:`。处理器可为私有、可为 `const` 成员函数。
- **宏位置**：`RUVIA_CONTROLLER_GROUP` 写在类体内（惯例在 `RUVIA_ROUTES_BEGIN` 之前，每类至多一次）；`RUVIA_ROUTES_BEGIN(本类名)` 与 `RUVIA_ROUTES_END` 成对出现，二者之间只写路由宏与组宏，每类一对。
- **分号与局部作用域**：方法宏（`RUVIA_GET` 等）与 `RUVIA_GET_WS` / `RUVIA_CONNECT` / `RUVIA_CONNECT_PROTOCOL` 展开为表达式，需要结尾 `;`；`RUVIA_ALL`、`RUVIA_ON` 展开为语句块，`RUVIA_GROUP_BEGIN` / `RUVIA_GROUP_END` 打开/关闭无捕获 lambda 语句块（末尾自带 `});`），不需要 `;`。注意：`RUVIA_GROUP_BEGIN` 内部位于无捕获 lambda `[](...)` 的局部类成员函数中，不能直接引用在 `RUVIA_ROUTES_BEGIN` 函数体内声明的非 `constexpr` 自动局部变量。
- **路由修饰类型**：每个路由宏末尾的 `...` 是 [`route_modifier`](#api-middleware-h) 类型列表：中间件类型（按默认构造创建，不能带构造参数）或路由策略（`body_limit<N>`、`where<"name", predicate>`）；限流用模板参数配置的 [`rate_limit<N, Ms>`](#api-rate-limiting-h)；模型校验用 [`json_body<T>`](#api-model-binding-h) 等。模板实参中的逗号无需额外括号，宏会原样拼回。
- **匹配阶段约束**：例如 `RUVIA_GROUP_BEGIN("/api/v1/:admin", ruvia::where<"admin", is_admin_path>)`，其中 `is_admin_path` 是接收 `std::string_view`、返回 `bool` 的同步函数。返回 `false` 等价于该候选路由不存在，先于中间件、正文上限及升级端点选择；`HEAD` 回退、`405` 和自动 `OPTIONS` 也只考虑匹配的路由。
- **中间件顺序**：宿主 `use<T>()` / 命中的 `use_at<T>()` → 控制器组（`RUVIA_CONTROLLER_GROUP`）→ 外层到内层 `RUVIA_GROUP_BEGIN` → 路由自身列表 → 处理器。
- **前缀寿命**：`RUVIA_CONTROLLER_GROUP` / `RUVIA_GROUP_BEGIN` 的前缀必须可构造 [`borrowed_text`](ruvia-http.md#api-borrowed-text-h)（字符串字面量或长寿命字符串），临时 `std::string` 编译期拒绝（“prefixes must outlive route registration”）。
- **扩展方法**：`RUVIA_METHOD` 按精确线上 token 路由（区分大小写，须为合法 method token 且不能是 `http_known_method` 已分类的方法），路径必须是静态路径；405 与 `OPTIONS` 的 `Allow` 列出该路径的扩展方法。
- **升级路由配置**：`RUVIA_GET_WS`、`RUVIA_CONNECT` 和 `RUVIA_CONNECT_PROTOCOL` 在处理器名后必须传入配置值；默认配置写 `{}`，之后才是可选的修饰类型列表。例如 `RUVIA_GET_WS("/chat", chat, {}, auth_middleware);`、`RUVIA_CONNECT("*", tunnel, {}, auth_middleware);`。配置表达式若含逗号，请用具名变量或用圆括号包住整个类型化表达式，如 `(ruvia::websocket_route_config{.subprotocols_ = {"chat", "json"}})`。
- **CONNECT 隧道**：`RUVIA_CONNECT` 的 authority 为精确 `host:port` 或 `"*"`；`RUVIA_CONNECT_PROTOCOL` 接受非空 HTTP token，拒绝保留给 WebSocket 的 `websocket`（不区分大小写）。组前缀只作用于升级协议隧道路径；控制器与组中间件总会运行。

#### 6.1.3 宏参考

| 宏 | 展开结果（类内注入的 `ruvia_*` 符号） | 约束与说明 |
| --- | --- | --- |
| `RUVIA_CONTROLLER_GROUP(prefix, ...)` | `private:`；静态成员 `ruvia_controller_group_prefix() noexcept`、`static constexpr auto ruvia_controller_group_models() noexcept` 与 `ruvia_controller_group_middlewares()` | `prefix` 须可构造 `borrowed_text`；`...` 为控制器级 `route_modifier` 类型列表，作用于本控制器全部路由；省略本宏等价于空前缀、无中间件 |
| `RUVIA_ROUTES_BEGIN(controller_type)` | `private:`；类型别名 `ruvia_controller_type`、`ruvia_controller_access_type`；友元注册访问类；`static constexpr auto ruvia_models() noexcept`；打开私有静态路由声明函数 `ruvia_register_routes`，接收控制器组作用域 | `controller_type` 必须是外围类自身（`static_assert`：“RUVIA_ROUTES_BEGIN must name its enclosing controller”）；必须以 `RUVIA_ROUTES_END` 结束 |
| `RUVIA_ROUTES_END` | 关闭 `ruvia_register_routes` 函数体；声明 `inline static const bool ruvia_controller_registered_`，其初始化向 `application` 登记本控制器的注册描述 | 控制器须 `final` 且可默认构造；注册发生在静态初始化期 |
| `RUVIA_GROUP_BEGIN(prefix, ...)` | 向 `with_route_group<__VA_ARGS__>` 传入无捕获 lambda `[](...)`，并在内部定义局部 `struct ruvia_route_ctx`（持有子组作用域和累积模型类型）及其 `void run() const` 函数体 | `prefix` 须可构造 `borrowed_text`；`...` 为组级修饰类型；可多层嵌套，前缀、中间件与组级模型类型逐层累加；因无捕获 lambda 隔离，块内不可访问外层非 `constexpr` 自动局部变量 |
| `RUVIA_GROUP_END` | 关闭 `ruvia_route_ctx::run()` 与局部类定义、调用 `.run()` 并以 `});` 闭合无捕获 lambda | 与 `RUVIA_GROUP_BEGIN` 配对，末尾无需 `;` |
| `RUVIA_GET(path, handler, ...)` | 在当前作用域注册 `http_known_method::get` 路由 | 处理器见下表“方法路由处理器”；同时提供隐式 `HEAD` |
| `RUVIA_POST(path, handler, ...)` | 注册 `post` 路由 | 同上，无隐式 `HEAD` |
| `RUVIA_PUT(path, handler, ...)` | 注册 `put` 路由 | 同上 |
| `RUVIA_DELETE(path, handler, ...)` | 注册 `delete_` 路由 | 同上 |
| `RUVIA_PATCH(path, handler, ...)` | 注册 `patch` 路由 | 同上 |
| `RUVIA_HEAD(path, handler, ...)` | 注册显式 `head` 路由 | 同上 |
| `RUVIA_OPTIONS(path, handler, ...)` | 注册显式 `options` 路由 | 同上 |
| `RUVIA_METHOD(method_token, path, handler, ...)` | 以 `http_known_method::unknown` + 精确 token 注册扩展方法路由 | token 区分大小写、须合法且不属于已分类方法；`path` 须为静态路径 |
| `RUVIA_ALL(path, handler, ...)` | 语句块：对 `GET`、`POST`、`PUT`、`PATCH`、`DELETE`、`OPTIONS` 各注册一次 | 不含 `HEAD`（`GET` 已提供隐式 `HEAD`）；`path` 只求值一次 |
| `RUVIA_ON(methods, paths, handler, ...)` | 语句块：对“方法列表 × 路径列表”笛卡尔积逐一注册 | `methods` 为带括号的 `http_known_method` 值列表，`paths` 为带括号的路径列表；各至少一项；路径须可构造 `borrowed_text`（可转换为 `string_view` 但不能借用的实参，如临时 `std::string`，重载被删除） |
| `RUVIA_GET_WS(path, handler, config, ...)` | 注册 `GET` WebSocket 路由（HTTP/1.1 Upgrade 与扩展 CONNECT） | `config` 为 [`websocket_route_config`](#api-websocket-h) 或 `{}`；`...` 仅为修饰类型 |
| `RUVIA_CONNECT(authority, handler, config, ...)` | 注册普通 `CONNECT` 隧道路由（协议为空） | `config` 为 [`http_tunnel_route_config`](#api-http-tunnel-h) 或 `{}`；authority 为 `host:port` 或 `"*"` |
| `RUVIA_CONNECT_PROTOCOL(protocol, path, handler, config, ...)` | 注册扩展 `CONNECT` 协议隧道路由 | 配置同上；`"connect-udp"` 自动启用 HTTP Datagram |

| 处理器类别 | 返回类型 | 参数与成员限定 |
| --- | --- | --- |
| 缓冲响应方法路由 | `http_response`、`Model`（`json_serializable<Model>`）或相应 `task<T>` | `(buffered_context&)` 或 `(buffered_context&, const Models&...)`；支持无引用限定、`&`、`const`、`const&` 成员函数 |
| 流式响应方法路由 | `void` 或 `task<void>` | `(stream_context&)` 或 `(stream_context&, const Models&...)`；成员限定同上 |
| WebSocket（`RUVIA_GET_WS`） | `task<void>` | `(upgraded_context&, websocket&)` 或 `(upgraded_context&, websocket&, const Models&...)`；支持无引用限定、`&`、`const`、`const&` |
| 隧道（`RUVIA_CONNECT`、`RUVIA_CONNECT_PROTOCOL`） | `task<void>` | `(upgraded_context&, http_tunnel&)` 或 `(upgraded_context&, http_tunnel&, const Models&...)`；支持无引用限定、`&`、`const`、`const&` |

- **返回类型语义**：与 [`router`](#api-router-h) 完全对齐，支持全部 6 种返回形态——返回 `task<http_response>` / `http_response` 或 `task<Model>` / `Model`（自动经 `c.json(model)` 序列化为 `200 application/json`）的路由为缓冲响应路由（同步返回形态在未挂起路径零额外用户协程帧分配）；返回 `task<void>` / `void` 的方法路由为响应流路由，处理器通过 [`c.stream()` / `c.stream_text()` / `c.stream_sse()`](#api-context-h) 输出；WebSocket/隧道处理器在握手完成后运行，接收 `(upgraded_context&, websocket&)` 或 `(upgraded_context&, http_tunnel&)`（以及可选已校验模型，也可忽略模型参数仅收前两参）。
- **`handler` 实参**：本控制器成员函数的非限定名；宏生成 `&ruvia_controller_type::handler` 并绑定到当前 worker 实例 `this`。

<a id="api-dispatch-configuration-h"></a>

### 6.2 `"ruvia/dispatch_configuration.h"` —— 宿主共享分发配置

源码：[../ruvia-web/include/ruvia/dispatch_configuration.h](../ruvia-web/include/ruvia/dispatch_configuration.h)

#### 6.2.1 `template <typename host_type> class dispatch_configuration`

宿主共享的分发配置：中间件、per-worker 状态、回退处理器、宿主级限流与扩展安装器，三个宿主为 [`application`](#api-app-h)、[`test_app`](#api-test-app-h)、[`router`](#api-router-h)（以 CRTP 公开继承）。构造函数私有，仅宿主可构造。

- **生命周期守卫**：调用受宿主守卫约束——已停止的 `application`、首次 `dispatch()` 前的 `test_app`、所属 worker 上未 `freeze()` 的 `router`；守卫拒绝时抛 `std::logic_error`。
- **清除与析构**：`clear_error_handler()`、`clear_not_found_handler()` 与 `clear_rate_limit()` 清除对应设置；被清除的处理器在宿主释放守卫后才销毁，其析构函数可重入宿主。
- **左值宿主限定**：下表全部成员均为 `& RUVIA_LIFETIMEBOUND` 限定：宿主是按地址固定、被 worker 与处理器引用的具名对象，链式调用基于返回的 `host_type&`，不可对右值宿主表达式调用。

| 声明 | 说明 |
| --- | --- |
| `template <typename installer_type> requires std::invocable<installer_type&&, host_type&> host_type& install(installer_type&& installer) & RUVIA_LIFETIMEBOUND` | 链式应用扩展安装器（如 `.install(ruvia::use_db(cfg))`、`.install(ruvia::bind_redis(alias, client))`），保持扁平命名空间下的流式宿主配置体验 |
| `template <middleware middleware_type, typename... args_types> host_type& use(args_types&&... args) & RUVIA_LIFETIMEBOUND`<br>`template <int = 0, typename modifier_type> requires(middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>) host_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND` | 按注册顺序登记宿主级中间件，位于命中路由的控制器与路由中间件之前；模板形式在注册时衰减复制实参一次并供各 worker 构造独立实例，按值形式要求中间件满足 `std::copy_constructible`（保存不可变原型并在每 worker 启动时拷贝构造独立副本）；路由模型校验器须声明在路由/组上；`body_limit` 等路由策略不满足 `middleware`，被拒绝 |
| `template <detail::scoped_middleware middleware_type, typename... args_types> host_type& use_at(const middleware_scope_options& options, args_types&&... args) & RUVIA_LIFETIMEBOUND`<br>`template <int = 0, typename modifier_type> requires(detail::scoped_middleware<std::remove_cvref_t<modifier_type>> && std::copy_constructible<std::remove_cvref_t<modifier_type>>) host_type& use_at(const middleware_scope_options& options, modifier_type&& modifier) & RUVIA_LIFETIMEBOUND` | 注册时先规范化并保存 `options.prefix_`，再接管构造参数或可复制的中间件实例。整段匹配请求路径、百分号解码比较、忽略尾随斜杠（`"/admin"` 覆盖 `/admin`、`/admin/x`、`/%61dmin/x`，不覆盖 `/administrator`）；只有同时服务作用域内外路径的路由在分发时检查。支持声明 `ruvia_runs_on_unmatched_requests = true` 的中间件（如 `cors_middleware`、`security_headers_middleware`，同样作用于该前缀下的 404/405/501、自动 `OPTIONS` 与静态文件请求）。前缀 `"/"` 抛 `std::invalid_argument`。路由模型校验器在编译期拒绝。 |
| `template <typename state_type, typename factory_type> host_type& use_worker_state(factory_type&& factory) & RUVIA_LIFETIMEBOUND` | 宿主按类型保存一份无参工厂；空工厂或重复注册抛 `std::invalid_argument`。每个 Worker 每次启动在自身线程按注册顺序调用各工厂一次，可能与其他 Worker 并发调用同一工厂；工厂抛错则启动失败，已构造实例逆序销毁。工厂直接返回 `state_type` 纯右值时无需拷贝或移动。请求或投递任务只借用所在 Worker 的实例，见 [`worker_services`](#api-worker-services-h) |
| `template <typename state_type> host_type& use_worker_state() & RUVIA_LIFETIMEBOUND` | 在所属 Worker 上直接默认构造，支持不可拷贝、不可移动的状态；`state_type` 不可默认构造时 `static_assert` |
| `host_type& on_error(http_error_handler handler) & RUVIA_LIFETIMEBOUND` / `host_type& clear_error_handler() & RUVIA_LIFETIMEBOUND` | 注册或清除宿主级错误处理器（类型见 [`http_error.h`](#api-http-error-h)）；重复注册非空处理器或传入空 `http_error_handler{}` 抛 `std::invalid_argument` |
| `host_type& on_not_found(http_not_found_handler handler) & RUVIA_LIFETIMEBOUND` / `host_type& clear_not_found_handler() & RUVIA_LIFETIMEBOUND` | 注册或清除宿主级未命中处理器；重复注册或传入空处理器抛 `std::invalid_argument` |
| `host_type& on_error_at(scoped_error_handler_options options) & RUVIA_LIFETIMEBOUND` | 注册时先复制 `prefix_`，再接管 `handler_`。最深的匹配前缀胜出，整段匹配、百分号解码比较、忽略尾随斜杠；空处理器、等价前缀重复（`"/api"`、`"/api/"`、`"/%61pi"`）或前缀 `"/"` 抛 `std::invalid_argument`；无前缀形式仍是宿主级回退 |
| `host_type& on_not_found_at(scoped_not_found_handler_options options) & RUVIA_LIFETIMEBOUND` | 前缀作用域未命中处理器，规则同上 |
| `host_type& set_rate_limit(rate_limit_config config) & RUVIA_LIFETIMEBOUND` / `host_type& clear_rate_limit() & RUVIA_LIFETIMEBOUND` | 设置或清除宿主级限流（配置见 [`rate_limiting.h`](#api-rate-limiting-h)）：每个请求（命中与否）按客户端地址计数，替换先前规则；与路由级 `rate_limit<>` 同时生效，更严者为准；worker 本地计数，N 个 worker 最多放行 N 倍 |

<a id="api-router-h"></a>

### 6.3 `"ruvia/router.h"` —— 显式路由器

源码：[../ruvia-web/include/ruvia/router.h](../ruvia-web/include/ruvia/router.h)

#### 6.3.1 定位要点

- **独立路由引擎**：显式拥有、worker 本地，不依赖 `application` 的控制器集合；同时支持直接注册闭包处理器（`get` / `post` / `add` 等）与经 `controllers<...>()` 挂载宏声明的控制器，复用同一路由编译与分发引擎（参数、HEAD 回退、OPTIONS/405/501、single-shot 中间件、限流、错误处理、URL 生成、缓冲子请求）。
- **线程模型**：在所属 worker 上配置并 `freeze()`，再在同一 worker 的 `request_stream` 回调中 `co_await dispatch(stream)`。处理器、挂载的控制器与中间件实例属于本 router，并发请求只在该 worker 上交错；每个 worker 一个 router，不跨 worker 共享可变处理器。
- **寿命**：router 保留其 worker；配置、封存以及最后一个所有者的析构都在该 worker 上执行。处理器捕获的引用须覆盖全部分发。分发任务保留已封存状态，router 门面不必长于该任务，但请求必须长于它。
- **不可复制、不可移动**：拷贝/移动构造与赋值全部 `= delete`，按地址固定持有。

#### 6.3.2 使用指引

```cpp
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"

// 位于所属 loop 的服务协程内；server.shutdown() 完成前保持 routes 存活。
ruvia::router routes(loop.worker());
routes.controllers<users_controller>();
routes.set_rate_limit({.rule_ = {.max_requests_ = 100, .window_ = std::chrono::seconds(1)}});
routes.get("/items/:id", [](ruvia::buffered_context& c) {
    return c.text(std::string(c.request().param("id").value()));
});
routes.post<ruvia::body_limit<4096>>("/items", [](ruvia::buffered_context& c) {
    return c.response_body({.status_ = ruvia::http_status::created});
});
routes.get("/health", [](ruvia::stream_context& c) -> ruvia::task<void> {
    co_await c.stream().finish();
});
routes.websocket("/ws", [](ruvia::upgraded_context&, ruvia::websocket& ws) -> ruvia::task<void> {
    while (auto message = co_await ws.read()) {
        co_await ws.send_borrowed(*message);
    }
});
routes.freeze();
ruvia::http_server server(loop,
    {.request_stream_ = [&](ruvia::request_stream& stream) { return routes.dispatch(stream); }});
```

- **处理器参数与返回值**：缓冲和流式响应都用 `get`、`post` 等方法或 `add` 注册。返回 `http_response`、可序列化模型 `M`、`task<http_response>` 或 `task<M>` 时首参必须为 `buffered_context&`；返回 `void` 或 `task<void>` 时必须为 `stream_context&`。`c.stream()` 等方法用于写出响应。WebSocket 与隧道路由分别接收 `(upgraded_context&, websocket&)` 和 `(upgraded_context&, http_tunnel&)`，返回 `task<void>`。所有路由都要求上下文与会话的引用类型精确匹配，不接受公共基类 `context&` 或隐式转换；可按声明顺序追加全部[模型参数](#api-model-binding-h)的 `const&`，省略时校验仍会执行。
- **路由分组与值传递修饰符**：`router::group(prefix, ...)` 与 `route_group::group(prefix, ...)` 支持返回保留组级模型类型列表的可链式嵌套 `route_group<GroupModels...>` 句柄（使组内路由拥有与 `RUVIA_GROUP_BEGIN` 一致的编译期模型签名校验，全部链式方法均标 `& RUVIA_LIFETIMEBOUND`）或接收 `[](auto& group) {}` 回调作用域，自动规范化路径拼接并继承组级中间件；所有路由注册与分组入口既支持模板实参修饰符（如 `add<body_limit<4096>>(...)`），也支持在 handler 前直接按值传入有状态修饰符（如 `get("/login", rate_limit({.rps_ = 5}), handler)`）。所有按值传递的中间件（宿主级、组级与单路由级）统一要求 `std::copy_constructible`，支持多 Worker 安全克隆且杜绝移后空壳，并在 `freeze()` 失败时完整回滚保留。
- **注册与封存**：路由注册、创建分组和 `route_group::use` 仅限所属 Worker 在配置可编辑时执行，否则抛 `std::logic_error`。注册先保存路由文本和升级配置，再接管修饰符和处理器；接管期间重入同一 `router` 修改配置或调用 `freeze()` 也抛 `std::logic_error`。`freeze()` 成功后，已取得的组句柄也不能再修改配置。
- **分组回调**：由调用方持有，`group()` 在组构造完成后于所属 Worker 同步调用一次，允许在回调中注册子路由和嵌套分组，不留存回调；空回调抛 `std::invalid_argument`。
- **运行时路径**：`routes.get("/:page", ruvia::where("page", matches_page), handler)` 与 `routes.group("/:admin", ruvia::where("admin", matches_admin))` 可用捕获配置的闭包。每次匹配读取当前配置，修改配置不必重建路由。谓词被路由计划持有，须支持跨 Worker 并发只读调用，引用捕获必须覆盖分发寿命；不要在谓词中阻塞或保留传入的视图。
- **升级路由**：WebSocket/隧道路由的中间件链终端经 `request_stream::accept_websocket()` / `accept_tunnel()` 握手（CONNECT 回 `200`，HTTP/1.1 Upgrade 回 `101`），再以已协商上下文与会话对象运行处理器；握手被拒绝或请求未提供升级时回答 `400`，不运行处理器。见 [`request_stream.h`](#api-request-stream-h)。
- **借入客户端与状态**：`bind_*` 把调用方拥有的客户端/状态借给本 router 分发的请求，使 `ruvia::redis(c, alias)`、`ruvia::db(c, alias)`、`c.http_client(alias)`、`c.worker_state<T>()` 以及 [`session_middleware`](#api-session-h)（经 `ruvia::session(c)`）等基于它们的中间件在独立 `http_server` 下可用。同类客户端按别名、状态按类型优先选用 router 的显式绑定；未命中时回退到宿主注册。客户端覆盖只针对支持查找这些借入实例的能力，不替换任意扩展注册表。
- **借入约束**：客户端必须运行在本 router 的 worker 上（否则 `std::invalid_argument`）；同类别别名唯一，`"default"` 为无别名查找所指；客户端与状态须覆盖全部分发——在服务本 router 的宿主 shutdown 完成后才关闭或销毁。

#### 6.3.3 API 目录

处理器可直接传入，也可使用 [`route_handler.h`](#api-route-handler-h) 中的拥有型回调。

`class router final : public dispatch_configuration<router>`：继承 [`install` / `use` / `use_at` / `use_worker_state` / `on_error` / `clear_error_handler` / `on_error_at` / `on_not_found` / `clear_not_found_handler` / `on_not_found_at` / `set_rate_limit` / `clear_rate_limit`](#api-dispatch-configuration-h)，在本 router 上作用于其分发的请求，按 router（即按 worker）计数与实例化，在所属 worker 上 `freeze()` 前接受。

| 声明 | 说明 |
| --- | --- |
| `explicit router(worker_ref worker)` | 绑定并保留 [`worker_ref`](ruvia-core.md#api-worker-ref-h) |
| `~router()` | 最后一个所有者的析构在所属 worker 上执行 |
| `router(const router&) = delete` / `operator=(const router&) = delete` / `router(router&&) = delete` / `operator=(router&&) = delete` | 地址固定持有，不可复制或移动 |
| `template <typename... controller_types> requires(sizeof...(controller_types) > 0) router& controllers() & RUVIA_LIFETIMEBOUND` | 挂载宏声明的控制器（`RUVIA_ROUTES_BEGIN`…`RUVIA_ROUTES_END`）；`freeze()` 时在本 router 构造每个控制器的独立实例 |
| `template <route_modifier... modifiers, typename... args_types> router& add(std::string_view method, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND` | HTTP 路由（`args` 为零或多个按值传递的 `route_modifier` + 末尾处理器，自动区分 `task<http_response>` / `http_response` / `task<M>` / `M` 缓冲与 `task<void>` / `void` 流式处理器）；`method` 为区分大小写的 HTTP token，扩展方法同样仅允许静态路径 |
| `template <route_modifier... modifiers, typename... args_types> router& get/post/put/patch/delete_/head/options(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 对应标准 HTTP 方法的便捷路由入口，与 `add` 一样支持前置值传递修饰符和全部缓冲、流式处理器签名 |
| `template <route_modifier... modifiers, typename... args_types> router& on(argument_list<std::string_view> methods, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND`<br>`template <route_modifier... modifiers, typename... args_types> router& all(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 多方法路由注册（等价 `RUVIA_ON` 与覆盖 `GET`/`POST`/`PUT`/`PATCH`/`DELETE`/`HEAD`/`OPTIONS` 的 `RUVIA_ALL`；`methods` 为空或含重复方法抛 `std::invalid_argument`） |
| `template <route_modifier... modifiers, typename... args_types> router& websocket(std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND` | WebSocket 路由（支持前置值传递修饰符与可选末尾 `websocket_route_config`）：HTTP/1.1 Upgrade `GET` 或扩展 CONNECT（RFC 8441、RFC 9220）；对应 `RUVIA_GET_WS` |
| `template <route_modifier... modifiers, typename... args_types> router& connect(std::string_view authority, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 普通 `CONNECT`（支持前置值传递修饰符与可选末尾 `http_tunnel_route_config`）：精确 `host:port` 或 `"*"`（RFC 9110 §9.3.6），终端以 `200` 建立隧道；对应 `RUVIA_CONNECT` |
| `template <route_modifier... modifiers, typename... args_types> router& connect_protocol(std::string_view protocol, std::string_view path, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 扩展 CONNECT 协议（支持前置值传递修饰符与可选末尾 `http_tunnel_route_config`）；`"connect-udp"`（RFC 9298）同时接受 HTTP/1.1 Upgrade（`101`）并隐含 HTTP Datagrams；对应 `RUVIA_CONNECT_PROTOCOL` |
| `template <route_modifier... modifiers, typename... args_types> route_group<...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND`<br>`template <route_modifier... modifiers, typename... args_types> router& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 创建继承前缀、组级中间件与组级模型类型列表的 `route_group<GroupModels...>` 句柄（移动唯一、移动赋值 `= delete`、借用 `router`）或在回调 `[](auto& group) {}` 内注册子路由；`template <typename... group_models> class route_group final` 提供 `use<...>()`、`use(modifier)`（**注：`route_group::use` 编译期拒绝模型绑定校验器**——组级模型校验器必须在 `group(prefix, ...)` 创建组时传入以编码进 `route_group<GroupModels...>` 类型）、`add`、`get`/`post`/`put`/`patch`/`delete_`/`head`/`options`、`on`、`all`、`websocket`、`connect`、`connect_protocol` 及可嵌套 `group(...)`（全部链式成员均标 `& RUVIA_LIFETIMEBOUND`） |
| `.install(ruvia::bind_http_client(alias, client))` | 统一经 `install` 借入绑定在本 router 同一 Worker 上的 [`http_client`](#api-http-client-h)（`bind_http_client(const http_client&)` 默认别名 `"default"`；参数右值 `const http_client&&` 重载 `= delete`）；独立数据库 / Redis 客户端同样经 `.install(ruvia::bind_db(...))` / `.install(ruvia::bind_redis(...))` 借入 |
| `template <typename client_type> router& bind_client_extension(const worker_ref& client_worker, borrowed_text alias, const client_type& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND` | 类型安全地借入绑定在本 router 同一 Worker 上的扩展客户端实例（内部由 `type_key<client_type>()` 定键；`&` 限定宿主，参数右值 `const client_type&&` 重载 `= delete`） |
| `template <typename state_type> router& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND` | 借入调用方拥有的可变状态实例（`static_assert(!std::is_const_v<state_type>)`），每类型一份，router 从不销毁它 |
| `router& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND`<br>`router& set_static_root(const static_root_publisher_config& config) & RUVIA_LIFETIMEBOUND`<br>`router& clear_static_root() & RUVIA_LIFETIMEBOUND` | 在 `freeze()` 前为独立 router 挂载或清除 [`static_root_publisher`](#api-static-root-h)（可直接传 `static_root_publisher_config` 同步构建初始快照）；未命中路由的请求先查询发布者最新快照再回退到 `on_not_found()`，快照更新在请求间隙原子生效 |
| `void freeze() &` | 编译共享的路由/方法/参数/中间件引擎并创建本 worker 的控制器与中间件实例；失败保持配置可编辑，成功封存全部注册；重复 `freeze()` 为逻辑错误 |
| `task<void> dispatch(request_stream& stream) &` | 每请求单次、须在选择其他响应前调用；使用传输的取消、正文预算、响应写出、WebSocket/隧道接受与连接服务；冷操作保留 router 状态并归属请求作用域，保存的操作与处理器都不得长于请求 |

<a id="api-route-handler-h"></a>

### 6.4 `"ruvia/route_handler.h"` —— 路由处理器与模型签名

源码：[../ruvia-web/include/ruvia/route_handler.h](../ruvia-web/include/ruvia/route_handler.h)

| 名称 | 定义或约束 |
| --- | --- |
| `router_handler` | 拥有型缓冲响应回调 `move_only_function<task<http_response>(buffered_context&)>` |
| `router_stream_handler` | 拥有型流式响应回调 `move_only_function<task<void>(stream_context&)>` |
| `valid_http_handler_return<T>` | 编译期检查 HTTP 处理器的返回类型：`void`、`http_response`、可在处理器返回后编码的拥有型 JSON 值，或这三类结果的 `task`。隐式 JSON 响应拒绝所有引用返回（包括 `const T&` 和 `T&&`），也拒绝视图及递归包含借用字段的模型、容器与联合体 |

调用方可只包含此头来持有处理器或约束其返回类型，无需创建宿主。控制器与显式路由器按外层组到内层组再到路由的顺序合并模型校验器；处理器可按此顺序接收全部模型的 `const&`，也可只执行校验而不接收模型。模型引用只在相应中间件的下游调用期间有效。

**响应寿命**：`return c.json(view);` 在局部所有者销毁前同步完成编码，响应独立拥有正文。`model_string_view`、只读 `span`、`json_value_view` / `json_object_view` 和外部实体视图都适用。`return model;` / `co_return model;` 则由框架稍后编码；按值返回拥有型模型、`json_value` / `json_object` 或[持有数据的实体投影](ruvia-db.md#api-entity-interop-h)。从动态视图提取独立结果可用 `view.get<ruvia::json_value>()`，须处理预算不足等导致的空值。

---

<a id="web-context"></a>

## 7. 请求上下文、响应与 HTTP 错误

本章覆盖处理器与中间件的请求上下文入口 `context`（以及已协商 WebSocket / 隧道处理器使用的正交上下文 `upgraded_context`）：只读请求头/元数据门面（`context_request`）、连接信息（`connection_info`）、请求体读取与响应构造/元数据编辑、子请求、请求级状态（`request_state`），以及与 `request_stream` 共享的交换门面 `request_exchange`；外加非抛出式应用错误视图与值 `http_error_view` / `http_error_value`、`request_param_error`、`request_bind_error`。出站字节 [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h) 归属 `ruvia::http`。借用期、Share-Nothing 与响应体所有权的通用原则见 [生命周期、线程与错误模型](#web-lifecycle)。

<a id="api-context-h"></a>

### 7.1 `"ruvia/context.h"` —— 请求上下文

源码：[../ruvia-web/include/ruvia/context.h](../ruvia-web/include/ruvia/context.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 7.1.1 定位要点

- **共同接口**：中间件、错误处理器与未命中处理器接收 `context&`。它提供请求元数据、请求体读取、请求状态、子请求、URL 生成、响应构造与选择；通过 [`worker_services_access`](#api-worker-services-h) 访问 `worker_state<T>()`、`run_blocking()`、`env()`、`http_client()`，数据层仍以 `ruvia::db(c)` / `ruvia::redis(c)` 获取。
- **路由角色**：`buffered_context` 和 `stream_context` 都是 `context` 的 `final` 派生类，共享请求存储和操作作用域，不能相互转换。前者返回响应或模型；后者可用 `send()` / `send_file()` 等待完整响应写出，也可用 `stream()`、`stream_text()`、`stream_sse()` 或接收整响应转发。两者均可读取流式请求体。握手后仅交付 `upgraded_context&` 和对应会话。
- **按职责包含**：处理器包含 `"ruvia/context.h"` 即可使用上述入口。只接收 `c.request()` 的工具函数可单独包含 [`"ruvia/context_request.h"`](#api-context-request-h)，无需依赖 `context` 的完整定义。视图按值传递不会复制缓存，也不会延长请求寿命。
- **router 内**：在 [`router::dispatch`](#api-router-h) 中，worker 资源优先使用该 router 对应的状态类型或客户端别名绑定，未命中时回退到宿主；执行器与客户端绑定本请求的操作寿命与 `stop_token()`。
- **不可复制/移动**：上述上下文均由框架构造并按引用借用，不能复制、移动或在请求结束后使用。
- **借用**：`request()`、`state()`、`connection()`、`worker()` 等返回值借用 context，`const&&` 重载 `= delete` 以拒绝从临时对象取借用视图。
- **按需包含能力头**：`"ruvia/context.h"` 仅引入轻量 `validation_issue.h`，不传递包含 `<filesystem>`、`<charconv>`、`<system_error>`、`decimal_text.h`、`http_request.h`、`http_request_head_view.h`、`connection_info.h` 或模型 schema 模板；调用 `c.read_json<T>()` / `read_form<T>()` / `read_body_model<T>()` / `read_input<T>()` 及条件读取方法须按需包含 [`"ruvia/model_binding.h"`](#api-model-binding-h)，调用 `c.json(value)` 须使目标类型满足 `json_serializable`（`json_model_codec<T>` 或 `to_json(value)` 可见，按需包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 [`"ruvia/json_value.h"`](#api-json-value-h)）。经 context 访问的其他能力按需包含其定义头：[`"ruvia/connection_info.h"`](#api-connection-info-h)（访问 `c.connection()` 成员）、[`"ruvia/http_request_head_view.h"`](ruvia-http.md#api-http-request-head-view-h)（调用 `c.push(...)`）、`"ruvia/http_client.h"`、`"ruvia/websocket.h"`、`"ruvia/http_tunnel.h"`、`"ruvia/streaming.h"`、`"ruvia/session.h"`（`ruvia::session(c)` / `ruvia::try_session(c)`）。

#### 7.1.2 使用指引

**读取请求**

```cpp
ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
    const auto id = c.request().param<std::uint64_t>("id");
    if (!id) {
        co_return c.error_response(id.error());
    }
    const auto verbose = c.request().query<bool>("verbose");
    if (!verbose) {
        co_return c.error_response(verbose.error());
    }
    const auto lang = c.request().negotiate(ruvia::context_request::negotiable_field::language, {"en", "zh"});
    const auto body = co_await c.read_body_text_view();                 // 视图借用 context
    co_return c.text(std::string(body), {.status_ = ruvia::http_status::ok});
}
```

- **类型化参数**：`param<T>` / `query<T>` 支持标准整数（`request_integer` / `standard_integer`）、`bool` 与浮点（`std::floating_point`），返回 `tl::expected<std::optional<T>, request_param_error>`；缺失为含 `std::nullopt` 的成功值，存在但非法或越界返回 `request_param_error`（可隐式转为 `http_error_view` 传入 `c.error_response(...)` / `c.respond_error(...)`，状态 `400`）。
- **重复字段**：`header()` / `query()` / `cookie()` 取首个出现；会话 ID、CSRF 令牌等安全单值字段用 `unique_cookie()` / `unique_header()` / `unique_query()`，重复时返回 `repeated` 而不选取任何一个（[`http_unique_field_lookup`](ruvia-http.md#api-http-header-h)）。
- **读写分离与逐次正文操作**：`c.request()` 为纯粹只读头与元数据视图；所有会推进流、触发解压与缓存的请求体读取方法均位于可变 `context&` 上（`read_body_text_view()`、`read_body_bytes_view()`、`read_body()`、`discard_body()`、`read_json()`、`read_form()`、`read_body_model()`、`read_input()`、条件读取方法及 `read_multipart()`）。`operation` 约束读取、内容解码或丢弃；即使正文已缓存，也在返回前检查截止期。绑定入口通过 `tl::expected<..., request_bind_error>` 报告媒体类型、编码、大小与校验失败而不抛出数据异常。超时或停止抛 `std::system_error`（`timed_out` / `operation_canceled`），保留已收字节供重试。非正相对超时或 `0` 解析配额抛 `std::invalid_argument`；服务器正文超时独立生效。
- **缓冲正文互斥**：加载或解码期间，只允许一个操作消费缓冲正文；重叠调用抛 `std::logic_error`。首个操作结束后可重试，后续读取复用已解码的字节。
- **流式正文**：在未触发缓冲读取前，任意方法路由都可直接通过 `c.body_stream()` / `c.multipart_stream()`（[`streaming.h`](#api-streaming-h)）按块拉取请求体。

**构造与选择响应**

```cpp
ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c) {
    const std::array headers{ruvia::http_header_view{"X-Custom", "value"}};
    const std::array cookies{
        ruvia::set_cookie_options{.name_ = "sid", .value_ = "v", .secret_ = "0123456789abcdef0123456789abcdef"},
        ruvia::set_cookie_options{.name_ = "legacy", .attributes_ = {.max_age_ = std::chrono::seconds{0}}},
    };
    std::string body("created\n");
    co_return c.text(std::move(body), {.status_ = ruvia::http_status::created, .headers_ = headers, .cookies_ = cookies});
}
```

- **builder 只构造**：`response_body` / `text` / `json` / `html` / `redirect` / `error_response` 返回独立 `http_response`；由缓冲处理器 `co_return`，或在中间件中交给 `c.respond()`。每次构造只带本次 `response_options`，不继承其他响应。
- **字段覆盖规则**：`headers_` 中某名称的首行替换 builder 已有同名字段，其后同名行追加（ASCII 不区分大小写）；builder 自行决定的字段（`redirect` 的 `extra.status_` / `Location`，`error_response` 的 `extra.status_` / `Content-Type`，健康/就绪响应的 `extra.status_`）由调用方提供时抛 `std::invalid_argument`。
- **三种编辑面**：`respond(http_response&&)` 替换选定响应（丢弃旧响应全部字段）；`edit_response()` 只修改当前已选响应；`response_overrides()` 是跨替换策略，在缓冲交付、流提交或升级握手时应用一次，同名字段覆盖处理器的值，**也作用于错误响应**；显式 `response_overrides().status()` 连错误状态也覆盖。需要跨 `next()` 保留的字段写入 `response_overrides()`；`Content-Range`、`ETag` 等表示相关字段不要放入策略。
- **提交后**：响应头一旦提交（缓冲交付、流 commit、升级），任何 editor 修改、`respond()` 替换都抛 `std::logic_error`。
- **Cookie**：`set_cookie_options::secret_` 非空写入 HMAC 签名值，由 `c.request().signed_cookie()` 读回；`attributes_.max_age_ = 0s` 删除 Cookie（写为 `Expires=cookie_deletion_expires`）。

**协议高级能力**

| 能力 | 用法 |
| --- | --- |
| 1xx 临时响应 | `co_await c.inform(ruvia::http_interim_response_head(...))`，如 `103 Early Hints`；最终头提交后启动抛异常 |
| 响应优先级 | `response_options::priority_`、`c.edit_response().priority(...)`、`c.response_overrides().priority(...)`；客户端请求优先级读 `c.request().priority()` |
| Server Push | `c.push(http_request_head_view)`（HTTP/2），成功只表示已排入推送承诺；在首次发送响应头时才占用对端并发额度 |
| ORIGIN / ALTSVC | `c.advertise_origins(origins)`（HTTP/2、HTTP/3，需 TLS，返回 `bool`）、`c.advertise_alternative_service(value)`（HTTP/2，返回 `bool`） |
| 0-RTT 来源 | `c.early_data()` |
| 请求 trailer | 正文读到 EOF 后 `c.trailers()` / `c.trailer(name)`；trailer 不替换初始头、不影响路由选择 |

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
- **子请求**：`dispatch()` 在当前 worker 重入不可变路由表，鉴权、校验与中间件在新 context 中运行；只接受 origin-form 目标与缓冲请求/响应正文；输入在返回冷操作前复制。取消合并 `stop_token_` 与调用方 context 的 token；继承父请求的绝对截止时间，不会重新获得一整段 `handler_timeout_`。子请求自己的期限先到时返回 503 `handler_timeout`，不取消父请求。
- **继承边界**：最多嵌套 8 层。子请求沿用当前路由表、Worker 资源及 router 覆盖、连接身份（包括已解析的可信代理信息）、`early_data()` 与出站 I/O 计量。每层独立匹配路由并应用自己的正文上限，不继承父请求的参数、字段缓存、状态绑定、已校验模型、正文流、trailer、响应策略或升级通道。`worker_stop_token()` 仍只观察 Worker 停机。
- **子请求的 `406` 回退**：`dispatch()` 等待应用错误处理器完成；若它返回文件正文，抛 `std::logic_error`，不将文件当作缓冲正文交付。

#### 7.1.3 选项与小型值类型

<a id="api-context-dispatch-h"></a>

源码：[ruvia/context_dispatch.h](../ruvia-web/include/ruvia/context_dispatch.h)

`dispatch_options`（子请求输入；均在 `dispatch()` 返回冷任务前复制/拥有化）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `method_` | `borrowed_text` | `{}` | 请求方法（编译期拒绝临时拥有型字符串） |
| `target_` | `borrowed_text` | `{}` | origin-form 目标（编译期拒绝临时拥有型字符串） |
| `headers_` | `borrowed_http_headers` | `{}` | 请求头（[`http_header.h`](ruvia-http.md#api-http-header-h)） |
| `body_` | [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h) | `{}` | 缓冲请求正文（视图输入在构造时复制，精确 `std::string&&` / `std::vector<std::byte>&&` / `ruvia::model_bytes&&` 零拷贝接管） |
| `stop_token_` | `stop_token` | `{}` | 与调用方 context 的 token 合并 |
| `timeout_` | `std::optional<operation_timeout>` | `{}` | 相对时长从冷操作启动起算，绝对期限原样使用；与父请求期限取较早者 |

`dispatch_response`（子请求结果，只能移动构造；独立拥有状态、首部与正文，接管首部块和已拥有的字节正文，不复制其字节存储；构造私有）：

| 声明 | 说明 |
| --- | --- |
| `http_status_code status() const noexcept` | 响应状态 |
| `bool ok() const noexcept` | 状态码在 `200..299` |
| `std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND` | 正文视图，借用本 `dispatch_response` |
| `std::string_view body() const&& = delete` | 拒绝从临时 `dispatch_response` 借用正文视图（视图会在完整表达式结束时悬空） |
| `std::string take_body() && noexcept` | 仅右值移交正文存储，不复制堆上字节；源正文为空，状态与首部不变。可将结果直接交给 `c.response_body()` 或 `c.text()` |
| `template <json_parsable value_type> tl::expected<value_type, model_parse_error> json(model_parse_options options = {}) const&`（`const&& = delete`） | 按需包含 `model_json.h` / `json_value.h` 后直接将响应正文解析为 `value_type` |
| `const http_response_headers& headers() const& noexcept RUVIA_LIFETIMEBOUND` | 借用整个首部块；可遍历全部字段，保留重复字段的顺序 |
| `const http_response_headers& headers() const&& = delete` | 拒绝从临时对象借用首部块 |
| `http_response_headers take_headers() && noexcept` | 移交整个响应首部块 |
| `std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND` | 大小写不敏感地查找首个同名字段，结果借用本对象 |
| `std::optional<std::string_view> header(std::string_view) const&& = delete` | 拒绝从临时对象借用头值 |

<a id="api-request-state-h"></a>

源码：[ruvia/request_state.h](../ruvia-web/include/ruvia/request_state.h)

`class request_state final` 与 `request_state_binding<t_type>`：由 `context::state()` 与 `upgraded_context::state()` 返回的请求级类型化状态绑定面。不可复制、不可移动；`bind(const t_type& value) &`（`&` 限定宿主；参数右值 `bind(t_type&&) & = delete`）返回不可复制/移动的 RAII 守卫 `request_state_binding<t_type>`，析构即严格 LIFO 解绑；`try_get<t_type>() const& noexcept RUVIA_LIFETIMEBOUND` 返回已绑定指针或 `nullptr`，`get<t_type>() const& RUVIA_LIFETIMEBOUND` 在未绑定时抛 `std::logic_error`（两者的 `const&&` 重载均 `= delete`）。 可用 `request_state() noexcept` 单独构造空绑定栈；它与每个请求的栈相互独立。绑定对象须比守卫长寿，守卫须在栈销毁前按逆序析构，否则 `std::terminate()`。

`static_text` 用于构造零拷贝响应体，类型契约见 [borrowed_text.h](ruvia-http.md#api-borrowed-text-h)。

`request_name_value_list`：一个请求来源（头、查询、Cookie 或路径参数）的字段，按请求顺序保留重复；视图借用 context 请求存储。成员类型 `value_type = http_header_view`、`const_iterator = const http_header_view*`。构造私有，只通过 `context_request::*_fields()` 获得。

| 声明 | 说明 |
| --- | --- |
| `request_name_value_list(const request_name_value_list&) = delete` | 不可复制：列表借用 context 存储，副本会制造第二个借用者 |
| `request_name_value_list& operator=(const request_name_value_list&) = delete` | 不可复制赋值 |
| `request_name_value_list(request_name_value_list&& other) noexcept` | 移动构造：接管自有存储或借用视图，源列表变空 |
| `request_name_value_list& operator=(request_name_value_list&&) = delete` | 不可移动赋值 |
| `const_iterator begin() const& noexcept` | 迭代起点 |
| `const_iterator begin() const&& = delete` | 拒绝从临时列表取迭代器（迭代器会悬空） |
| `const_iterator cbegin() const& noexcept` | 同 `begin()` |
| `const_iterator cbegin() const&& = delete` | 拒绝从临时列表取迭代器 |
| `const_iterator end() const& noexcept` | 迭代终点 |
| `const_iterator end() const&& = delete` | 拒绝从临时列表取迭代器 |
| `const_iterator cend() const& noexcept` | 同 `end()` |
| `const_iterator cend() const&& = delete` | 拒绝从临时列表取迭代器 |
| `std::size_t size() const noexcept` | 字段数 |
| `bool empty() const noexcept` | 是否为空 |
| `const http_header_view* data() const& noexcept` | 连续存储 |
| `const http_header_view* data() const&& = delete` | 拒绝从临时列表取存储指针 |
| `const http_header_view& operator[](std::size_t index) const& noexcept` | 下标访问 |
| `const http_header_view& operator[](std::size_t) const&& = delete` | 拒绝从临时列表取元素引用 |
| `std::optional<std::string_view> get(std::string_view name) const& noexcept` | 首个同名值；头列表名称 ASCII 不区分大小写，其他来源精确比较 |
| `std::optional<std::string_view> get(std::string_view) const&& = delete` | 拒绝从临时列表取借用值 |
| `http_unique_field_lookup unique(std::string_view name) const& noexcept` | 缺失 / 唯一 / 重复（`unique_lookup_status::absent` / `found` / `repeated`） |
| `http_unique_field_lookup unique(std::string_view) const&& = delete` | 拒绝从临时列表取借用结果 |
| `std::size_t count(std::string_view name) const noexcept` | 同名出现次数 |
| `std::span<const http_header_view> entries() const& noexcept` | 全部字段 |
| `std::span<const http_header_view> entries() const&& = delete` | 拒绝从临时列表借用字段 span |

`signed_cookie_lookup_options`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `name_` | `borrowed_text` | `{}` | Cookie 名 |
| `secret_` | `borrowed_text` | `{}` | HMAC 密钥 |

`request_model_parse_options`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `parse_` | `model_parse_options` | `{}` | 与声明式绑定相同的解析配额、未知字段、重复键、标量转换和方括号选项（[`"ruvia/validation_issue.h"`](#api-validation-issue-h)） |
| `validation_error_status_` | `http_status_code` | `http_status::bad_request` | 字段校验失败时的响应状态码（须为 4xx/5xx，否则抛 `std::invalid_argument`） |

<a id="api-context-response-h"></a>

源码：[ruvia/context_response.h](../ruvia-web/include/ruvia/context_response.h)

`redirect_response_options`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `location_` | `borrowed_text` | `{}` | URI 引用：保留已有 `%HH` 与首个 `#`，其后 `#` 编码为 `%23`；拒绝 CR/LF，以及绝对或 `//` 引用 authority 中的 `\` |
| `status_` | `http_status_code` | `http_status::found` | 重定向状态 |

`set_cookie_options`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `name_` | `borrowed_text` | `{}` | Cookie 名 |
| `value_` | `borrowed_text` | `{}` | Cookie 值 |
| `secret_` | `std::optional<borrowed_text>` | `std::nullopt` | `std::nullopt` 写明文 Cookie；有值时要求长度 `>= min_cookie_secret_bytes`（32 字节，空串或短密钥同步抛 `std::invalid_argument`）并写入 HMAC-SHA256 签名值 |
| `attributes_` | `cookie_options` | `{}` | 属性（[`http_cookie.h`](ruvia-http.md#api-http-cookie-h)）；`max_age_ = 0s` 删除 |

`response_options`（调用期间读取，返回后不再借用源容器；`status_` 未设置时用 builder 默认值）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `status_` | `std::optional<http_status_code>` | `{}` | 响应状态 |
| `headers_` | `borrowed_http_headers` | `{}` | 首行替换、后续同名追加 |
| `cookies_` | `borrowed_span<set_cookie_options>` | `{}` | 设置 Cookie（须为具名数组/vector 左值，见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h)） |
| `priority_` | `std::optional<http_priority_fields>` | `{}` | RFC 9218 优先级（[`http_priority.h`](ruvia-http.md#api-http-priority-h)） |

`context_response_editor`：已选响应（`edit_response()`）或跨替换策略（`response_overrides()`）的元数据编辑能力；不暴露可绕过提交检查的引用，每次修改都检查尚未提交。构造私有。

| 声明 | 说明 |
| --- | --- |
| `void status(http_status_code status_code)` | 设置状态 |
| `void header(std::string_view name, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace)` | 设置头，默认替换，可用 `http_response_header_mode::append` 追加（[`http_response_headers.h`](ruvia-http.md#api-http-response-headers-h)） |
| `void priority(http_priority_fields fields)` | 设置响应优先级 |
| `void remove_header(std::string_view name)` | 移除头 |
| `void set_cookie(set_cookie_options options)` | 设置 Cookie |

`static_file_response_options`（只由 `static_file()` 读取，返回前解析并复制）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `relative_path_` | `borrowed_text` | `{}` | 根下已解码的相对路径（如 `request().param("*")`），不再百分号解码 |
| `content_type_` | `borrowed_text` | `{}` | 覆盖 Content-Type |
| `negotiate_precompressed_` | `std::optional<bool>` | `{}` | 覆盖是否按 `Accept-Encoding` 协商预压缩变体（`.br`/`.zst`/`.gz`），默认跟随服务器压缩策略 |

`borrowed_file_path`：`file()` 的路径，接受 UTF-8 文本或任意满足类 `std::filesystem::path` 概念（`detail::filesystem_path_like`）的左值路径对象（无需在 `context.h` 中传递包含 `<filesystem>`；`std::filesystem::path` 左值原生字符串原样使用）；`file()` 在返回任务前复制原生形式一次（文本加 NUL 终止，Windows 上转为 UTF-16）；像 `borrowed_text` 一样拒绝拥有型临时对象，按请求拼接的路径须由调用方具名持有。

| 声明 | 说明 |
| --- | --- |
| `constexpr borrowed_file_path() noexcept = default` | 空路径 |
| `template <typename text_type> requires std::constructible_from<borrowed_text, text_type&&> constexpr borrowed_file_path(text_type&& utf8) noexcept(std::is_nothrow_constructible_v<borrowed_text, text_type&&>)` | UTF-8 文本形式 |
| `template <detail::filesystem_path_like path_type> borrowed_file_path(const path_type& path) noexcept` | 借用 `std::filesystem::path` 等类路径左值的原生字符串 |
| `template <detail::filesystem_path_like path_type> borrowed_file_path(path_type&&) = delete` | 拒绝临时 `std::filesystem::path`：其原生字符串会在 `file()` 读取前销毁 |
| `template <detail::filesystem_path_like path_type> borrowed_file_path(const path_type&&) = delete` | 拒绝 const 右值 path，同样会悬空 |
| `constexpr std::string_view text() const noexcept` | 文本形式；借用 path 时为空 |
| `constexpr http_native_path_view native() const noexcept` | 借用 path 的 NUL 终止原生字符串；文本形式时为空（[`http_response_body.h`](ruvia-http.md#api-http-response-body-h)） |

`file_response_options`（只由 `file()` 读取，返回前复制）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `path_` | `borrowed_file_path` | `{}` | 两种路径均拒绝内嵌 NUL；文本形式还拒绝非法 UTF-8。无效路径返回 `404`。 |
| `content_type_` | `borrowed_text` | `{}` | 覆盖 Content-Type |

<a id="api-context-request-h"></a>

#### 7.1.4 `ruvia::context_request`

源码：[ruvia/context_request.h](../ruvia-web/include/ruvia/context_request.h)

`c.request()` 返回的纯粹只读请求头与元数据门面；返回的字段视图属于 `context`，而非此按值门面。请求体消费操作位于可变 `context&` 上（见 7.1.6）。构造私有。本头同时公开整数参数概念 `template <typename t_type> concept request_integer`（排除 `bool` 与字符类型的标准整数类型，等价于 `standard_integer<t_type>`）。

| 声明 | 说明 |
| --- | --- |
| `std::string_view method() const noexcept` | 方法 token |
| `http_known_method known_method() const noexcept` | 方法分类（[`http_message.h`](ruvia-http.md#api-http-message-h)） |
| `std::string_view path() const noexcept` | 请求路径 |
| `std::string_view scheme() const noexcept` | 请求 scheme |
| `std::string_view authority() const noexcept` | 请求 authority |
| `std::optional<std::string_view> host() const noexcept` | 解析后的不含 `:port` 的请求主机视图（IPv6 字面量保留方括号，如 `"[::1]"`；无有效 authority 时为 `std::nullopt`） |
| `std::string_view target() const noexcept` | 原始请求目标 |
| `std::string_view raw_query() const noexcept` | 零拷贝借用请求目标中第一个 `?` 之后的原文（不含分隔符），不解码 `%xx` 或 `+`。无查询或空查询返回空视图。例：`/items?q=a+b%26c` 的 `c.request().raw_query()` 是 `"q=a+b%26c"`，而 `c.request().query("q")` 是 `"a b&c"` |
| `http_protocol_version protocol_version() const noexcept` | 协议版本 |
| `http_request_target_form target_form() const noexcept` | 目标形式（[`http_message.h`](ruvia-http.md#api-http-message-h)） |
| `std::string_view route_path() const noexcept` | 命中的注册路由模式 |
| `http_priority priority() const noexcept` | 初始 RFC 9218 Priority 字段 |
| `enum class negotiable_field : std::uint8_t { media_type, language, encoding, charset }` | 协商字段：`media_type` 按媒体范围；`language` 按 RFC 4647 基本过滤；`charset` 按 [IANA 字符集别名](ruvia-http.md#api-http-content-negotiation-h)匹配；`encoding` 处理编码别名与 identity 默认可接受性 |
| `std::optional<std::string_view> header(std::string_view name) const` | 首个同名头（不区分大小写） |
| `std::optional<std::string_view> negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept` | 按客户端权重选择候选，平局按服务器顺序，字段缺失时选首个，无可接受候选返回 `nullopt`。结果借用所选候选的字符，使用期间须保持字符存活且不变。同时接受花括号列表、`std::span` 以及 `std::vector<std::string_view>` / `std::array<std::string_view, N>`（含具名左值） |
| `std::optional<std::string_view> query(std::string_view name) const` | 首个查询参数（已解码） |
| `std::span<const std::string_view> queries(std::string_view name) const` | 全部同名查询参数 |
| `std::optional<std::string_view> cookie(std::string_view name) const` | 首个同名 Cookie |
| `http_unique_field_lookup unique_query(std::string_view name) const` | 唯一查询参数查找 |
| `http_unique_field_lookup unique_cookie(std::string_view name) const` | 唯一 Cookie 查找（跨全部 `Cookie` 行） |
| `http_unique_field_lookup unique_header(std::string_view name) const` | 唯一头查找 |
| `std::optional<std::string_view> param(std::string_view name) const` | 首个同名路径参数（已解码）；`param<T>` 也只转换首个值，不受 `param_fields()` 调用顺序影响 |
| `template <request_integer t_type> tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const` | 整数查询参数；非法或越界返回 `request_param_error`（400） |
| `template <std::same_as<bool> t_type> tl::expected<std::optional<bool>, request_param_error> query(std::string_view name) const` | 布尔查询参数；非法返回 `request_param_error` |
| `template <std::floating_point t_type> requires std::same_as<t_type, std::remove_cv_t<t_type>> tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const` | 非 cv 限定浮点查询参数；非法或非有限值返回 `request_param_error` |
| `template <request_integer t_type> tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const` | 整数路径参数；非法或越界返回 `request_param_error` |
| `template <std::same_as<bool> t_type> tl::expected<std::optional<bool>, request_param_error> param(std::string_view name) const` | 布尔路径参数；非法返回 `request_param_error` |
| `template <std::floating_point t_type> requires std::same_as<t_type, std::remove_cv_t<t_type>> tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const` | 非 cv 限定浮点路径参数；非法或非有限值返回 `request_param_error` |
| `const request_name_value_list& header_fields() const` | 全部请求头（一次物化，保留拼写与重复） |
| `const request_name_value_list& query_fields() const` | 全部查询参数 |
| `const request_name_value_list& cookie_fields() const` | 全部 Cookie（名称区分大小写） |
| `const request_name_value_list& param_fields() const` | 按路径顺序列出全部已解码参数，保留同名项 |
| `std::optional<std::string_view> signed_cookie(signed_cookie_lookup_options options) const` | 按 `unique_cookie` 查找并常量时间验证 HMAC，返回原值视图：当本地传入 `options.secret_` 长度小于 `min_cookie_secret_bytes`（32 字节）/超过 `hmac_max_input_size`，或 `options.name_` 非合法 HTTP header token（或超过 64 KiB）时**同步抛 `std::invalid_argument`**；仅当请求缺失该 Cookie、出现同名重复 Cookie、Cookie 值超过 64 KiB、格式非 `<value>.<sig>` 或 HMAC 不匹配时返回 `std::nullopt` |

<a id="api-request-exchange-h"></a>

#### 7.1.5 `ruvia::request_exchange<host_type>` 与 `ruvia::stream_response_access<host_type>`

源码：[ruvia/request_exchange.h](../ruvia-web/include/ruvia/request_exchange.h)

`context` 与 [`request_stream`](#api-request-stream-h) 通过 `request_exchange` 共享连接与 worker 句柄、临时与连接级输出、请求 trailer、流式 multipart、跨替换策略与响应构造器。各宿主自己补充 `respond()` 与 `body_stream()`。只有 `stream_context` 与 `request_stream` 继承 `stream_response_access`，提供下表中的 `send()`、`send_file()`、`send_progress()`、`stream()`、`stream_text()` 和 `stream_sse()`。两个基类只允许宿主构造。

| 声明 | 说明 |
| --- | --- |
| `task<void> inform(const http_interim_response_head& response, operation_options operation = {}) &` | 在最终响应前发送无正文 1xx 头；字段在返回前复制；启动后线性输出，未启动的操作不阻塞最终响应，最终头提交后再启动抛异常。传输写失败抛 `std::system_error`（不经 `on_error`）；HTTP/2、HTTP/3 的单流复位不结束连接。`operation` 超时/停止重置请求（HTTP/2、HTTP/3 重置流，HTTP/1 关闭连接）并抛 `timed_out` / `operation_canceled`；启动前已停止则不发送 |
| `[[nodiscard]] bool push(http_request_head_view request)` | 在本 HTTP/2 连接排入推送承诺；对端禁用推送或本端无可用流槽时返回 `false`。请求非法或超过当前出站字段上限抛 `std::invalid_argument`。首次响应头（含 1xx）未取得对端并发额度时仅取消该推送流，不影响父请求；`inform()` 报告 `connection_reset`。见[推送提交规则](ruvia-http.md#api-http2-connection-h) |
| `[[nodiscard]] bool advertise_origins(argument_list<std::string_view> origins)` | 连接级 ORIGIN 帧（HTTP/2、HTTP/3，需 TLS）；连接/对端无法接纳时返回 `false`，格式非法抛异常 |
| `[[nodiscard]] bool advertise_alternative_service(std::string_view value)` | 连接级 ALTSVC 帧（HTTP/2）；连接无法接纳时返回 `false`，格式非法抛异常 |
| `bool early_data() const noexcept` | 请求是否携带 0-RTT 早期数据 |
| `const connection_info& connection() const& noexcept` | 连接元数据，借用本请求传输状态；访问成员需包含 [`"ruvia/connection_info.h"`](#api-connection-info-h) |
| `const connection_info& connection() const&& = delete` | 拒绝从右值宿主借用连接元数据 |
| `std::shared_ptr<void> connection_state() const noexcept` | 复制 `connection_open_` 返回状态的共享所有权（见 [`http_server.h`](#api-http-server-h)） |
| `void abort_connection() noexcept` | 立即关闭整个传输（含 HTTP/2/3 全部流，取消其上其他在途请求）；`request_stream` 回调中是终态选择；虚拟测试连接无传输可关 |
| `const worker_ref& worker() const& noexcept` | 本请求借用的 worker 句柄；需长于处理器时复制 |
| `const worker_ref& worker() const&& = delete` | 拒绝从右值宿主借用 worker 句柄；需长于请求时复制 |
| `::ruvia::stop_token stop_token() const noexcept` | 观察 worker 关闭（`application::request_stop()` 立即关闭全部连接，无排空阶段）、业务期限到期与子请求显式取消；`http_client()`、`db()`、`redis()`、`run_blocking()` 自动绑定；显式 token 与之合并；协作式取消。流式响应的 token 还观察客户端离开（HTTP/1 正文完整消费后对端 FIN/RST 或写失败、HTTP/2 本流 `RST_STREAM` 或连接终止）；缓冲路由不监测读侧终止；`request_stream` 回调中非隧道请求被放弃同样触发 |
| `::ruvia::stop_token worker_stop_token() const noexcept` | 仅观察 worker 关闭（不含单请求断连或子请求取消），适用于 single-flight 缓存刷新等共享后台任务 |
| `const http_header_block& trailers() const& noexcept` | 正文读至 EOF 后的完整 trailer 字段块（[`http_header_block`](ruvia-http.md#api-http-header-h)） |
| `const http_header_block& trailers() const&& = delete` | 拒绝从右值宿主借用 trailer 字段块 |
| `std::optional<std::string_view> trailer(std::string_view name) const& noexcept` | 按名取 trailer |
| `std::optional<std::string_view> trailer(std::string_view) const&& = delete` | 拒绝从右值宿主借用 trailer 值 |
| `http_unique_field_lookup unique_trailer(std::string_view name) const& noexcept` | 按名取 trailer：缺失 / 唯一 / 重复 |
| `http_unique_field_lookup unique_trailer(std::string_view) const&& = delete` | 拒绝从右值宿主取借用结果 |
| `multipart_reader multipart_stream() &` | 边到达边解析 `body_stream()` 的 multipart；不解码内容编码：有编码的正文 415，非法 Content-Encoding 400（[`streaming.h`](#api-streaming-h)） |
| `context_response_editor response_overrides() & noexcept` | 跨替换策略 editor（规则见 7.1.2）；`context::response()` 观察的是未应用策略的选定响应 |
| `task<response_send_result> send(http_response&& response, operation_options operation = {}) &` | 仅 `stream_context` 与 `request_stream` 提供。调用时移入整个响应，启动时按最终响应策略提交并等待本地写出；适用于拥有或共享的内存、文件区间和 multipart 响应 |
| `task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) &` | 同上，调用时复制路径、媒体类型并构造头；启动后按 `file()` 的条件请求、范围和错误规则打开文件并发送。一次操作的期限覆盖打开、准备、流控等待和写出 |
| `response_send_progress send_progress() const noexcept` | 仅 `stream_context` 与 `request_stream` 提供。同一 Worker 可在等待中、完成后或捕获异常时取快照，不占用输出通道 |
| `response_stream_head stream(response_options head = {}) &` | 仅 `stream_context` 与 `request_stream` 提供。暂存响应头，选项验证失败不改动已暂存头；提交后不可重取，抛 `std::logic_error`。拒绝隧道可用流式响应，成功的 CONNECT/101 必须走 accept 操作 |
| `response_stream_head stream_text(response_options head = {}) &` | 同上，并补 `text/plain; charset=UTF-8` 与 `X-Content-Type-Options: nosniff`（`head` 中已有则保留） |
| `sse_head stream_sse(response_options head = {}) &` | 同上，仅限流式输出；设置 `text/event-stream`（`head` 含 Content-Type 抛 `std::invalid_argument`），Cache-Control 缺省 `no-cache` |
| `http_response response_body(response_options options = {}) const` | 无正文响应 |
| `http_response response_body(outbound_bytes body, response_options options = {}) const` | 原始正文（[`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)：复制视图、接管拥有型右值或保活 `shared_bytes`） |
| `http_response response_body(static_text body, response_options options = {}) const` | 零拷贝静态正文 |
| `http_response response_body(response_body_sequence&& body, response_options options = {}) const` | 接管[定长序列](ruvia-http.md#api-response-body-sequence)，按顺序发送独占、共享和文件区间，不拼成连续缓冲，也不动态压缩 |
| `http_response text(outbound_bytes body, response_options options = {}) const` | `text/plain; charset=UTF-8` + `nosniff`，options 中已有则保留 |
| `http_response text(static_text body, response_options options = {}) const` | 同上，零拷贝 |
| `template <json_serializable t_type> http_response json(const t_type& value, response_options options = {}) const` | 序列化 `RUVIA_MODEL`、模型数组/JSON 值、实体/实体行集（[`entity_interop.h`](ruvia-db.md#api-entity-interop-h)）或任意满足 `json_model_codec<t_type>::serialize(value)` / `to_json(value)` 的类型为 `application/json` |
| `http_response json_raw(outbound_bytes body, response_options options = {}) const` | 以已构造 JSON 字节生成 `application/json` 响应，按 `outbound_bytes` 契约复制视图或接管右值缓冲 |
| `http_response json_raw(static_text body, response_options options = {}) const` | 零拷贝静态 `application/json` 响应 |
| `http_response html(outbound_bytes body, response_options options = {}) const` | HTML 响应 |
| `http_response html(static_text body, response_options options = {}) const` | HTML 响应，零拷贝 |
| `http_response redirect(redirect_response_options options, response_options extra = {}) const` | 状态取自 `options`；`extra.status_` 或 `extra.headers_` 含 Location 抛 `std::invalid_argument` |
| `http_response error_response(http_status_code status, response_options extra = {}) const`<br>`http_response error_response(http_error_view info, response_options extra = {}) const` | 默认错误正文（见 [`http_error.h`](#api-http-error-h)；`http_error_value`、`request_param_error`、`request_bind_error` 均可隐式转为 `http_error_view`）；状态与 Content-Type 来自错误信息，`extra.status_` 或 Content-Type 抛 `std::invalid_argument` |
| `task<void> respond_error(http_status_code status, response_options extra = {}) &`<br>`task<void> respond_error(http_error_view info, response_options extra = {}) &` | 经匹配作用域/全局 `on_error` 处理器（或默认回退）格式化错误并保存为当前上下文响应，供中间件/处理器直接返回 |
| `task<http_response> invoke_error(http_status_code status, response_options extra = {}) &`<br>`task<http_response> invoke_error(http_error_view info, response_options extra = {}) &` | 经匹配作用域/全局 `on_error` 处理器（或默认回退）构造并返回独立 `http_response`（不修改当前上下文已选响应，与 `invoke_not_found()` 对称，便于缓冲路由直接 `co_return co_await c.invoke_error(...)`） |
| `task<http_response> file(file_response_options options, response_options head = {}) &` | 在调用点复制选项、校验 `head` 并绑定请求作用域。路径为空、含 NUL 或文件不可用时返回 `404 not_found`；等待打开文件失败时返回 `503 file_read_unavailable`。打开文件在阻塞池执行；文件正文从已打开的句柄发送，发送前复检。 |
| `task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) &` | 在调用点校验 `head`、固定目录索引快照并绑定请求作用域；调用返回后不再借用 `root` 对象。空 `root` 同步抛 `std::logic_error`。拒绝非法路径（含 NUL）或根目录未配置索引 → `403 invalid_path`；索引未命中 → `404 not_found`；无可接受表示 → `406 not_acceptable`；磁盘文件不再匹配索引 → `500 static_file_changed`；等待打开文件失败 → `503 file_read_unavailable`。 |
| `task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) = delete` | 拒绝临时 `static_root_snapshot` |

<a id="api-response-send-h"></a>

源码：[ruvia/response_send.h](../ruvia-web/include/ruvia/response_send.h)

**等待完整响应**：`file()` / `static_file()` 只构造响应，`respond()` 只选择响应。要在处理器内获知发送结果，使用以下任一方式；每个请求只能提交一次。

```cpp
ruvia::task<std::uint64_t> send_report(ruvia::stream_context& stream) {
    const auto sent = co_await stream.send_file({.path_ = "public/report.pdf"});
    // 本例只统计 200 的正文，不把 404 错误页或 206 范围计入完整下载。
    co_return sent.status_ == ruvia::http_status::ok ? sent.body_bytes_ : 0;
}

ruvia::task<void> cached(ruvia::request_stream& stream, ruvia::shared_bytes bytes) {
    auto response = stream.response_body(std::move(bytes));
    (void)co_await stream.send(std::move(response));
}

ruvia::task<void> bundle(ruvia::stream_context& stream, ruvia::shared_bytes title,
                         ruvia::http_native_path_string path, ruvia::http_file_slice slice,
                         ruvia::http_response_file_identity identity) {
    ruvia::response_body_sequence body;
    body.append(std::move(title));
    body.append("\n");
    body.append_file(std::move(path), slice, identity);
    (void)co_await stream.send(stream.response_body(std::move(body)));
}
```

- **结果**：`response_send_result::status_`（`http_status_code`）是最终写出的状态，包括缺失文件的 `404` 等错误响应；`body_bytes_`（`std::uint64_t`）为内容编码后的正文长度，多范围含边界和各段字段，不含响应头、传输分帧、TLS 或 QUIC 开销。HEAD、304 及其他无正文响应计零，不采用其声明的表示长度。
- **完成点**：HTTP/1 等待 TCP/TLS 写操作完成；HTTP/2 等待含本流 END_STREAM 的 socket 写批次完成；HTTP/3 等待携带本流最终偏移及 FIN 的报文完成本地 UDP 发送。均不代表对端确认或应用已读取。QUIC 仍可为重传保留共享数据，直到确认或流释放。
- **定长文件与分段正文**：HTTP/2 发送最后一块正文后，即使连接或流的可用窗口恰好归零，也无需对端再发 `WINDOW_UPDATE` 才能结束响应。HTTP/2、HTTP/3 在交付最后一块前仍会校验末尾的零长度文件区间；校验失败时重置已提交的流。
- **失败**：超时、停止或传输失败抛异常，不返回成功结果。启动前已停止不会提交；进行中的输出中断按 [9.2](#api-streaming-h) 处理。捕获异常后可用 `stream.send_progress()` 读取已经确认的前缀。文件短读或快照校验失败会中断发送；已提交后不能改发错误页。
- **文件 I/O**：打开及快照校验需要阻塞池。Linux 明文 HTTP/1 的定长单文件区间（包括普通文件响应和显式区间写入）可用 `sendfile`。阻塞池排队、等待 socket 可写和重试共享写入无进展期限，只有实际写入才续期。取消后仍等待在途操作退出，`send_progress()` 计入已经写出的前缀。Windows 使用重叠 I/O 与 IOCP，明文 HTTP/1 的大单文件区间可走 `TransmitFile`。不支持原生发送时从尚未发送的偏移继续位置读。自行指定文件片段时只能使用受信任的路径；`unchecked()` 不验证文件身份。
- **缓存与文件**：`shared_bytes` 只免去应用交接与切片的正文复制，所有别名都必须保持字节不变。协议分帧、压缩、加密仍可能复制。静态索引文件用 `co_await stream.send(co_await stream.static_file(root, options))`；此时 `send()` 的操作期限不含此前的构造步骤。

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
- **文件条件请求**：`file()` 与 `static_file()` 按实际发布的 `ETag` / `Last-Modified` 处理预条件（RFC 9110 §13）。`Last-Modified`（包括 `head.headers_` 提供的值）不得晚于响应的 `Date`；未指定 `Date` 时以生成响应的当前时间为上限（§8.8.2.1）。
- **文件范围**：显式 `Content-Encoding` 和自动选择的预压缩表示共用分段规则。自动生成的单段 `206` 与 `416` 的 `Content-Range` 以选定表示为准，不由 `head.headers_` 覆盖；未编码的多范围响应仅在各段携带 `Content-Range`。已编码表示的多范围返回完整表示。

#### 7.1.6 `ruvia::context`

| 声明 | 说明 |
| --- | --- |
| `protected: ~context()` | 请求结束时由框架销毁，不能经基类指针删除 |
| `context(const context&) = delete` | 不可复制：上下文借用同一请求存储与操作作用域，处理器只按引用借用 |
| `context& operator=(const context&) = delete` | 不可复制赋值 |
| `context(context&&) = delete` | 不可移动：借用视图、绑定与子操作按地址引用 context |
| `context& operator=(context&&) = delete` | 不可移动赋值 |
| `context_request request() const& noexcept RUVIA_LIFETIMEBOUND` | 纯只读请求头与元数据门面（`const&& = delete`） |
| `body_reader& body_stream() & RUVIA_LIFETIMEBOUND` | 拉式请求体流读取器（[`streaming.h`](#api-streaming-h)）；缓冲成功后启动流式读取返回 EOF，不重放缓存；已丢弃或前次非中断消费失败时，启动读取抛 `std::logic_error` |
| `task<std::string_view> read_body_text_view(operation_options operation = {}) &` | **异常通道**：冷任务启动后缓冲并解码未读正文，返回借用 context 的视图；缓冲成功后 O(1) 复用该缓存，不补回已流式消费的字节。并发消费、已丢弃或前次非中断消费失败时在任务启动后抛 `std::logic_error`；超限/解码失败走异常通道，超时/取消抛 `std::system_error` |
| `task<std::span<const std::byte>> read_body_bytes_view(operation_options operation = {}) &` | 与 `read_body_text_view()` 共用同一解码后缓存与异常/单车道状态机契约 |
| `task<std::string> read_body(operation_options operation = {}) &` | 返回解码后正文的拥有型拷贝并保留内部缓存，契约同 `read_body_text_view()` |
| `task<void> discard_body(operation_options operation = {}) &` | **异常通道**：冷任务启动后丢弃剩余正文。缓冲成功后丢弃不清除缓存；重复丢弃也是空操作。实际丢弃后启动读取、与其他正文操作并发启动、或前次非中断消费失败后启动丢弃时抛 `std::logic_error` |
| `task<bool> discard_body_or_close(operation_options operation = {.timeout_ = timeout_duration(std::chrono::milliseconds(500))}) &` | 提前拒绝请求时有界丢弃剩余正文。到达 EOF 返回 `true`；取消、超时、超限或解码失败返回 `false`，HTTP/1 响应后关闭连接，即使取消前已预读所有正文也不再复用 |
| `template <typename T> task<tl::expected<T, request_bind_error>> read_json(operation_options = {}, request_model_parse_options = {}) &` | **值错误通道**：须包含 [`"ruvia/model_binding.h"`](#api-model-binding-h)。`T` 为满足 `model_input_field` 的无 cv 限定、非引用类型，可为标量或数组。解析配额含 `0` 或校验状态码非 4xx/5xx 时**同步抛 `std::invalid_argument`**。任务启动后共享 `read_body_text_view()` 的剩余正文、缓存和单车道；并发重入、已丢弃或前次非中断消费失败抛 `std::logic_error`，超时/取消抛 `std::system_error`。媒体类型不符（415）、内容编码非法或不支持（400/415）、正文超限（413）、语法或解析配额错误（400）及校验失败返回 `tl::unexpected<request_bind_error>` |
| `template <typename T> task<tl::expected<T, request_bind_error>> read_form(operation_options = {}, request_model_parse_options = {}) &` | `application/x-www-form-urlencoded` 表单；类型及错误契约同 `read_json()`，且 `T` 必须是 `RUVIA_MODEL` |
| `template <typename T> task<tl::expected<T, request_bind_error>> read_body_model(operation_options = {}, request_model_parse_options = {}) &` | `T` 同 `read_form()`。仅按 `Content-Type` 分派 JSON（含 `application/*+json`）或表单，其他媒体类型返回 415；不使用查询 |
| `template <typename T> task<tl::expected<T, request_bind_error>> read_input(operation_options = {}, request_model_parse_options = {}) &` | `T` 同 `read_form()`。与 [`request_input`](#api-model-binding-h) 相同：仅成功解码到零字节正文时解析查询；非空正文只解析 JSON 或表单，任何失败都不改用查询 |
| `template <typename T> task<tl::expected<std::optional<T>, request_bind_error>> read_json_if(operation_options = {}, request_model_parse_options = {}) &` | 同 `read_json()`，但 `Content-Type` 不匹配时不读取正文，返回含 `std::nullopt` 的成功值 |
| `template <typename T> task<tl::expected<std::optional<T>, request_bind_error>> read_form_if(operation_options = {}, request_model_parse_options = {}) &` | 同 `read_form()`，媒体类型不匹配时不读取正文并返回 `std::nullopt` |
| `template <typename T> task<tl::expected<std::optional<T>, request_bind_error>> read_body_model_if(operation_options = {}, request_model_parse_options = {}) &` | 同 `read_body_model()`，媒体类型不匹配时不读取正文并返回 `std::nullopt` |
| `template <typename T> task<tl::expected<std::optional<T>, request_bind_error>> read_input_if(operation_options = {}, request_model_parse_options = {}) &` | 同 `read_input()`：非空正文且媒体类型不匹配时不读取为错误而返回 `std::nullopt`；零字节正文且无查询字符串时同样返回 `std::nullopt` |
| `template <typename T> tl::expected<T, request_bind_error> read_query(request_model_parse_options = {}) const`<br>`template <typename T> tl::expected<T, request_bind_error> read_params(request_model_parse_options = {}) const`<br>`template <typename T> tl::expected<T, request_bind_error> read_headers(request_model_parse_options = {}) const`<br>`template <typename T> tl::expected<T, request_bind_error> read_cookies(request_model_parse_options = {}) const` | 同步命令式模型绑定（无需 `co_await`，须包含 [`"ruvia/model_binding.h"`](#api-model-binding-h)）：分别将查询参数、路径参数、请求头（大小写无关）与 Cookie（区分大小写）解析校验为 `RUVIA_MODEL` `T` |
| `task<std::vector<multipart_part>> read_multipart(operation_options operation = {}) &` | **异常通道**缓冲并解析 `multipart/form-data`，解码受支持的 `Content-Encoding`（[`multipart_part`](ruvia-http.md#api-http-multipart-h)） |
| `std::exception_ptr exception() const noexcept` | 使当前中间件/处理器分发失败的异常，无则空；与构造错误响应的 `error_response()` 无关 |
| `ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND`<br>`const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND` | 请求级类型化状态绑定与查询面（`.bind(value)`、`.get<T>()`、`.try_get<T>()`；`&&` 与 `const&&` 均 `= delete`） |
| `task<dispatch_response> dispatch(dispatch_options options) &` | 进程内子请求 |
| `bool is_subrequest() const noexcept` | 当前是否为子请求 |
| `std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const` | 按已注册模式生成路径：`c.url_for("/users/:id", {"42"})` → `"/users/42"`；`:name` 值作为百分号编码段且非空；尾部 `*` 值保留斜杠、可为空；结果不以 `//` 开头、不含 `.`/`..` 段；未注册模式、值数量不符、`.`/`..` 段、以空段开头的模式、或路由无法回捕的 `*` 值（含 `\`，或在根处以 `/` 开头）抛 `std::invalid_argument`；无路由表（手工构造的测试 context）抛 `std::logic_error` |
| `context_response_editor edit_response() & noexcept` | 编辑已 `respond` 的缓冲响应；无响应或已提交时修改抛 `std::logic_error`；字段不被下一次替换继承 |
| `const http_response* response() const& noexcept RUVIA_LIFETIMEBOUND` | 只读观察已选缓冲响应（不含待应用 `response_overrides()`）；无响应为 `nullptr`；`const&&` 已删除 |
| `bool committed() const noexcept` | 响应头或流/升级是否已提交 |
| `void respond(http_response&& response) &` | 将独立响应移入 context，替换丢弃旧响应全部字段；`respond()` 后再启动 `next()` 是控制流错误；提交后不得替换 |
| `task<http_response> invoke_not_found() &` | 调用当前匹配的未命中处理器生成响应 |

> 会话访问通过自由函数 [`ruvia::session(c)` / `ruvia::try_session(c)`](#api-session-h) 统一作用于 `context` 与 `upgraded_context`。

#### 7.1.7 `class upgraded_context final : public worker_services_access<upgraded_context>`

已协商 WebSocket 与 CONNECT / 扩展 CONNECT 隧道路由统一接收正交上下文 `upgraded_context&`（配合 `websocket&` 或 `http_tunnel&`），仅保留升级后真实有效的只读请求元数据、状态绑定与连接/Worker 服务，不暴露升级后已失效的缓冲响应构造、流式写入器或错误响应接口。继承 `worker_services_access<upgraded_context>`（`worker_state<T>()`、`run_blocking()`、`run_blocking_joined()`、`env()`、`http_client()`、`worker_services()`，以及 `ruvia::db(c)` / `ruvia::redis(c)` / `ruvia::session(c)` / `ruvia::try_session(c)`）。

| 声明 | 说明 |
| --- | --- |
| `upgraded_context(const upgraded_context&) = delete` / `operator=(const upgraded_context&) = delete`<br>`upgraded_context(upgraded_context&&) = delete` / `operator=(upgraded_context&&) = delete` | 由框架拥有并按引用借给升级路由处理器，不可复制或移动 |
| `[[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND` | 只读握手请求头与路径/查询/Cookie 参数门面（`const&& = delete`） |
| `[[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND` | 请求级类型化状态绑定与查询面（`&&` 与 `const&&` 均 `= delete`） |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 所属 Worker 句柄（`const&& = delete`） |
| `[[nodiscard]] ::ruvia::stop_token stop_token() const noexcept` | 观察 Worker 停止与请求取消 |
| `[[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept` | 仅观察 Worker 停止 |
| `[[nodiscard]] const connection_info& connection() const& noexcept RUVIA_LIFETIMEBOUND` | 连接元数据（`const&& = delete`）；访问成员需包含 [`"ruvia/connection_info.h"`](#api-connection-info-h) |
| `[[nodiscard]] std::shared_ptr<void> connection_state() const noexcept` | 复制 `connection_open_` 返回状态的共享所有权 |
| `void abort_connection() noexcept` | 立即关闭底层传输连接 |
| `[[nodiscard]] bool early_data() const noexcept` | 升级请求是否携带 0-RTT 早期数据 |
| `[[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const` | 按已注册路由模式反向生成路径（契约同 `context::url_for`） |

#### 7.1.8 健康与就绪探针

| 符号 | 说明 |
| --- | --- |
| `enum class readiness_state : std::uint8_t { ready, unavailable }` | 就绪状态 |
| `struct readiness_response_options final` | 字段见下表 |
| `http_response make_health_response(response_options extra = {})` | `200` 健康响应；`extra.status_` 抛 `std::invalid_argument` |
| `http_response make_readiness_response(readiness_response_options options = {}, response_options extra = {})` | `ready` 为 `200`，`unavailable` 为 `503`；`extra.status_` 抛 `std::invalid_argument` |

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `state_` | `readiness_state` | `readiness_state::ready` | 探针状态 |
| `unavailable_reason_` | `borrowed_text` | `"service is not ready"` | 不可用原因 |

<a id="api-connection-info-h"></a>

### 7.2 `"ruvia/connection_info.h"` —— 请求连接元数据

源码：[../ruvia-web/include/ruvia/connection_info.h](../ruvia-web/include/ruvia/connection_info.h)

`class connection_info final`：来自服务器适配器的请求级连接元数据（不在 HTTP 消息字节中），由 `context::connection()`、`request_stream::connection()` 与 `upgraded_context::connection()` 返回只读引用；`context.h` 仅前置声明 `connection_info`，需要读取其成员的调用方按需包含本头。可直接读取 `connection_id()`、`local()`、`remote()`，或用 `endpoint_snapshot()` 取得独立的 [`connection_endpoints`](#api-connection-transport-h) 值；该快照不包含转发后的 `client()` 或借用的 TLS 信息。`connection_info` 满足 `noexcept` 拷贝/移动构造与赋值，构造私有。

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] constexpr std::uint64_t connection_id() const noexcept` | 进程内唯一连接 ID（委托 `connection_endpoints`） |
| `[[nodiscard]] constexpr ip_endpoint local() const noexcept` | 本端到达端点 |
| `[[nodiscard]] constexpr ip_endpoint remote() const noexcept` | 接入对端端点（含 PROXY 协议源覆盖） |
| `[[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept` | 独立的值语义端点快照（[`connection_transport.h`](#api-connection-transport-h)） |
| `[[nodiscard]] constexpr ip_endpoint client() const noexcept` | 请求来源：默认等于 `remote()`；仅当对端是已配置的可信代理且发送了转发头时取该头所指（端口为 0）；从不采信不可信对端的头。限流键与访问日志应使用它 |
| `[[nodiscard]] constexpr bool via_trusted_proxy() const noexcept` | `client()` / `scheme()` 是否来自转发头 |
| `[[nodiscard]] constexpr http_scheme scheme() const noexcept` | 客户端到达所用 scheme：经 TLS（含代理终止并以 `X-Forwarded-Proto` 报告）为 `https`，否则 `http`；Secure Cookie、HSTS 据此决定 |
| `[[nodiscard]] constexpr const plain_connection_transport* plain() const& noexcept RUVIA_LIFETIMEBOUND` | 本跳为明文时非空（[`connection_transport.h`](#api-connection-transport-h)） |
| `const plain_connection_transport* plain() const&& = delete` | 拒绝从临时 `connection_info` 取指针（指向其内部存储，会悬空） |
| `[[nodiscard]] constexpr const tls_connection_transport* tls() const& noexcept RUVIA_LIFETIMEBOUND` | 本跳为 TLS 时非空；只描述本跳 |
| `const tls_connection_transport* tls() const&& = delete` | 拒绝从临时 `connection_info` 取指针（会悬空） |

<a id="api-http-error-h"></a>

### 7.3 `"ruvia/http_error.h"` —— 应用错误值与错误处理器

源码：[../ruvia-web/include/ruvia/http_error.h](../ruvia-web/include/ruvia/http_error.h)

#### 7.3.1 定位要点

- **纯值应用错误**：应用层以纯值类型表达业务与绑定失败：`http_error_view` 为支持指定初始化的非拥有错误视图聚合（直接传入 `context::error_response()`、`respond_error()` 与 `http_error_handler`）；`http_error_value` 为可跨异步边界传递的拥有型错误值（经 `http_error_view::to_owned()` 显式拥有化，左值可隐式转回 `http_error_view`）；另提供 `request_param_error`（`query<T>()` / `param<T>()`）与 `request_bind_error`（`read_json<T>()` / `read_form<T>()` / `read_body_model<T>()` / `read_input<T>()` 及条件读取方法），均可隐式转为 `http_error_view`（或调 `.view()` / `.to_owned()`）交给 `c.error_response(...)` 或 `co_await c.respond_error(...)`。
- **异常到响应的分类**：底层未捕获异常或 `respond_error` 如何映射、`on_error` 自身抛错的回退等见 [错误模型](#web-errors)；本节只定义类型契约与默认正文。
- **规范化**：生成默认错误响应与调用错误处理器前，错误信息按下表规范化：

| 输入 | 规范化结果 |
| --- | --- |
| `status` 不是 4xx/5xx | `500` |
| `status_text` 为空或不是合法头值 | 状态的标准原因短语；扩展状态无原因短语时为 `"HTTP Error"` |
| `code` 为空 | `default_error_code(status)` |
| `message` 为空 | 规范化后的 `status_text` |

- **默认正文**：`Content-Type: application/problem+json`，JSON 字段依次为 `type`（`"about:blank"`）、`title`（标准原因短语，缺失为 `"HTTP Error"`）、`status`、`detail`（message）、`code`；有校验 issues 时追加 `errors` 数组，元素为 `{field, code, message}`。

```cpp
// 缓冲路由：直接返回错误响应（或中间件中 co_await c.respond_error(...) 走 on_error 格式化）
co_return c.error_response({.status_ = ruvia::http_status::not_found, .code_ = "user_not_found"});

// 流式路由或中间件中异步走 on_error：
co_await c.respond_error({.status_ = ruvia::http_status::bad_request, .code_ = "bad_input", .message_ = "name is required"});

app.on_error([](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
    c.response_overrides().header("X-Error", "true");
    co_return c.error_response(error);
});
app.on_error_at({.prefix_ = "/api", .handler_ = &api_error});
```

#### 7.3.2 API 目录

| 符号 | 说明 |
| --- | --- |
| `std::string_view default_error_code(http_status_code status) noexcept` | 状态到机器码：400 `bad_request`、401 `unauthorized`、403 `forbidden`、404 `not_found`、405 `method_not_allowed`、409 `conflict`、412 `precondition_failed`、413 `content_too_large`、416 `range_not_satisfiable`、417 `expectation_failed`、422 `unprocessable_content`、429 `too_many_requests`、431 `request_header_fields_too_large`、500 `internal_error`、501 `not_implemented`、503 `service_unavailable`、505 `http_version_not_supported`；其余 5xx 为 `internal_error`，其余为 `bad_request` |
| `std::string exception_text(const std::exception_ptr& exception)` | 任意异常的 UTF-8 描述（用于记录 `application::run` 重抛的失败）：`std::exception` 取 `what()`；Windows 上 system/Asio 类别 `std::system_error` 的 ANSI 系统消息替换为 UTF-8；非标准异常为固定描述 `"non-standard exception"`；空指针为空串 |
| `using http_error_handler = move_only_function<task<http_response>(context&, http_error_view)>` | 失败请求的应答处理器；接受函数指针（`on_error(&handler)`）或任意可调用（含捕获 logger/配置的 lambda），自包含可调用由处理器值拥有，捕获的引用须长于注册；空函数指针构造空处理器，未配置时不得调用；所有权与退休语义同 [`move_only_function`](ruvia-core.md#api-move-only-function-h) |
| `using http_not_found_handler = move_only_function<task<http_response>(context&)>` | 未命中路由的应答处理器；空函数指针与析构重入契约同上 |

`validation_issue` 与 `validation_issue_options` 定义于 [`"ruvia/validation_issue.h"`](#api-validation-issue-h) 并被本头引入：每段文本仅保留不超过 `max_validation_text_bytes` 的最长合法 UTF-8 前缀，公开收集入口为 [`validator`](#api-model-rules-h)。

`struct http_error_view final`：支持指定初始化的非拥有错误元数据视图（`borrowed_text`、`borrowed_span` 与 `borrowed_validation_issues` 自动拒绝临时拥有型字符串/容器）；提供 `status()`、`status_text()`、`code()`、`message()`、`details()`、`validation_issues()`、`accepted_codings()`、`allowed_methods()`、`extension_methods()`、`has_allowed_methods()` 访问器及显式拥有化 `http_error_value to_owned() const`。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `status_` | `http_status_code` | `http_status::internal_server_error` | 状态（[`http_status.h`](ruvia-http.md#api-http-status-h)） |
| `code_` | `borrowed_text` | `{}` | 机器码 |
| `message_` | `borrowed_text` | `{}` | 消息 |
| `details_` | `borrowed_text` | `{}` | 可选附加诊断文本 |
| `status_text_` | `borrowed_text` | `{}` | 状态文本 |
| `validation_issues_` | `borrowed_validation_issues` | `{}` | 校验诊断 |
| `accepted_codings_` | `borrowed_text` | `{}` | `415` 不受支持内容编码时的 `Accept-Encoding` 通告值 |
| `allowed_methods_` | `std::uint32_t` | `0` | `405` 允许的已知 HTTP 方法位掩码（`http_known_method_bit(method)` 按位或，含隐式 `HEAD`/`OPTIONS` 及静态文件支持的方法） |
| `extension_methods_` | `borrowed_span<std::string_view>` | `{}` | `405` 允许的扩展 HTTP 方法 token 列表 |

`on_error` 可直接检查结构化 `error.allowed_methods()` 位掩码、`error.extension_methods()` 与 `error.has_allowed_methods()`，无需手拆字符串。无论是路由自动触发的 `405`，还是业务主动调用 `c.error_response` / `c.respond_error` / `c.invoke_error` 传入携带允许方法集的 `405` `http_error_view`，只要最终响应仍为 `405` 且业务未自行设置 `Allow`，框架都会经 `http_response::allow_methods` 自动补齐规范的 `Allow` 头；若 `on_error` 或 `response_overrides().status(...)` 将状态改为 `404` 等非 `405` 状态，自动补入的 `Allow` 会被移除（业务显式设置的 `Allow` 原样保留）。

`class http_error_value final`：拥有型应用错误值（纯值类型，可拷贝/移动，从不作为异常抛出）。

| 声明 | 说明 |
| --- | --- |
| `http_error_value() noexcept = default` | 默认构造（`status_ = http_status::internal_server_error`，其余字段为空） |
| `explicit http_error_value(http_status_code status) noexcept`<br>`explicit http_error_value(http_error_view view_value)`<br>`explicit http_error_value(http_status_code status, std::string code, std::string message = {}, std::string details = {}, std::string status_text = {}, std::vector<validation_issue> validation_issues = {}, std::string accepted_codings = {}, std::uint32_t allowed_methods = 0, std::vector<std::string> extension_methods = {})` | 从状态码、`http_error_view`（深拷贝视图文本、`validation_issues` 与 `extension_methods`）或拥有字段构造 |
| `[[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND` | 借用本对象的错误视图（`const&& = delete` 防悬垂） |
| `[[nodiscard]] constexpr http_status_code status() const noexcept` | HTTP 状态码 |
| `status_text()`、`code()`、`message()`、`details()`、`accepted_codings()`、`validation_issues()`、`extension_methods()`（均 `const& noexcept RUVIA_LIFETIMEBOUND`，`const&& = delete`）及 `allowed_methods() const noexcept`、`has_allowed_methods() const noexcept` | 对应字符串视图、切片或方法掩码访问器 |

`enum class request_param_error_code : std::uint8_t { invalid_value, out_of_range }` 与 `class request_param_error final`（`query<T>()` / `param<T>()` 返回的失败值）：

| 声明 | 说明 |
| --- | --- |
| `request_param_error() noexcept = default`<br>`explicit request_param_error(request_param_error_code error_code_value, std::string parameter_value, std::string code_value, std::string message_value, std::string details_value = {}) noexcept` | 默认（`400 invalid_value`）或显式拥有字段构造 |
| `[[nodiscard]] constexpr http_status_code status() const noexcept` / `[[nodiscard]] constexpr request_param_error_code error_code() const noexcept` | 固定 `400 Bad Request` 状态与失败分类枚举 |
| `parameter()`、`code()`、`message()`、`details()`（均 `const& noexcept RUVIA_LIFETIMEBOUND`，`const&& = delete`） | 参数名、稳定机器码、错误消息与附加诊断文本视图 |
| `[[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND` | 借用为 `http_error_view` 直接传入 `c.error_response(...)` / `c.respond_error(...)`（`const&& = delete`） |
| `[[nodiscard]] http_error_value to_owned() const` | 复制构造独立 `http_error_value` |

`enum class request_bind_error_code : std::uint8_t { missing_body, unsupported_media_type, unsupported_content_coding, payload_too_large, buffer_limit_exceeded, read_failed, invalid_format, validation_failed }` 与 `class request_bind_error final`（`read_json<T>()` / `read_form<T>()` / `read_body_model<T>()` / `read_input<T>()` 及条件读取方法返回的失败值）：

| 声明 | 说明 |
| --- | --- |
| `request_bind_error() noexcept = default`<br>`explicit request_bind_error(http_status_code status_value, request_bind_error_code error_code_value, std::string code_value, std::string message_value, std::string details_value = {}, std::vector<validation_issue> validation_issues = {}, std::string accepted_codings = {}) noexcept` | 默认（`400 invalid_format`）或显式拥有字段构造 |
| `[[nodiscard]] constexpr http_status_code status() const noexcept` / `[[nodiscard]] constexpr request_bind_error_code error_code() const noexcept` | HTTP 状态码与绑定失败分类枚举 |
| `code()`、`message()`、`details()`、`accepted_codings()`（返回 `std::string_view`）与 `validation_issues()`（返回 `std::span<const validation_issue>`）（均 `const& noexcept RUVIA_LIFETIMEBOUND`，`const&& = delete`） | 机器码、消息、详情、可接受内容编码及结构化字段校验问题视图 |
| `[[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] http_error_value to_owned() const` | 转换为 `http_error_view`（`const&& = delete`）或 `http_error_value`；仅当 `error_code() == request_bind_error_code::unsupported_content_coding` 时向目标的 `accepted_codings_` 填入 `accepted_codings()` |

前缀作用域处理器选项（用于 [`dispatch_configuration::on_error_at` / `on_not_found_at`](#api-dispatch-configuration-h)）：

| 类型 | 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- | --- |
| `scoped_error_handler_options` | `prefix_` | `borrowed_text` | `{}` | 路径前缀 |
| `scoped_error_handler_options` | `handler_` | `http_error_handler` | `nullptr` | 错误处理器 |
| `scoped_not_found_handler_options` | `prefix_` | `borrowed_text` | `{}` | 路径前缀 |
| `scoped_not_found_handler_options` | `handler_` | `http_not_found_handler` | `nullptr` | 未命中处理器 |

---

<a id="web-middleware"></a>

## 8. 中间件、安全、限流与会话

本章覆盖中间件协议（`middleware` 概念与单次 `next`）、路由策略、内置安全中间件、滑动窗口限流与可插拔会话（`session_store`；Redis 存储见 `ruvia-db`）。注册入口（`use` / `use_at` / 路由修饰列表）见 [`dispatch_configuration`](#api-dispatch-configuration-h) 与 [控制器宏](#api-controller-h)；模型校验中间件见 [`model_binding.h`](#api-model-binding-h)。

<a id="api-middleware-h"></a>

### 8.1 `"ruvia/middleware.h"` —— 中间件协议与路由策略

源码：[../ruvia-web/include/ruvia/middleware.h](../ruvia-web/include/ruvia/middleware.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 8.1.1 定位要点

- **中间件**：任何 `final` 类，带公开成员 `task<void> invoke(context&, next&)`（可为 `const`），不继承任何基类。框架通过每类型入口组合它，并从静态成员读取路由属性。
- **单一响应路径**：自行产生响应的中间件在返回前调用 `c.respond(...)`；否则必须 `co_await next_value()`。两者都没做时，分发以 `std::logic_error`（“context is not finalized”）失败。
- **每 Worker 独立实例与可拷贝性契约**：每个 Worker 的路由表各自持有独立的中间件实例——① `use<T>(args...)` / `use_at<T>(opts, args...)` 在注册时衰减复制实参元组一次，每个 Worker 启动时以 `const&` 构造自己的 `T`（无参 `use<T>()` 与控制器/路由类型修饰列表要求 `std::is_default_constructible_v<T>`）；② **按值传入中间件（`use(mw)`、`use_at(opts, mw)` 或 `router`/`route_group` 路由值修饰符）要求 `std::copy_constructible<M>`**。注册时保存不可变原型，每个 Worker 启动时拷贝构造独立副本（`session_middleware` 以工厂构造后按值注册时，每次拷贝会重新调用该工厂以维持每 Worker `session_store` 隔离）。即使类型没有数据成员，也不会改调用户定义的默认构造函数。
- **包含要求**：本头只前向声明 `context`（在中间件实现中操作 `context` 成员时按需包含 [`"ruvia/context.h"`](#api-context-h)）。调用 `use<T>()` / `use_at<T>()` 只需包含对应宿主头（`app.h`、`router.h` 或 `test_app.h`，三者均已包含 [`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)）；内置中间件头已带齐。

#### 8.1.2 `next` 的调用状态

| 状态 | 触发 | 结果 |
| --- | --- | --- |
| 就绪 | 本帧首次调用 `next_value()` 且尚无响应 | 运行下游（后续中间件与处理器） |
| 重复 | 同一帧第二次调用 `next_value()`，或同一 awaitable 再次等待 | 不运行下游；以 `std::logic_error` 记为 `c.exception()`，选定 500 响应，code `next_called_multiple_times` |
| 已 `respond` 后 | `c.respond()` 之后调用 `next_value()` | 不运行下游；500，code `next_called_after_response` |
| 过期 | 保存的 `next` 在其帧完成后才被调用 | 静默忽略，立即完成 |

- **下游失败被包含**：经 `next()` 运行的下游抛出异常时不会传播到中间件；若输出尚未提交，异常按 [错误模型](#web-errors) 经 `on_error` 转为选定响应，中间件在 `co_await next_value()` 之后可通过 `c.response()` 与 `c.exception()` 观察；若已提交，仅记录到 `c.exception()`。
- **后处理**：`co_await next_value()` 后用 `c.edit_response()` 修改当前缓冲响应；需跨替换（含错误响应、流式提交）保留的字段在 `next()` 之前写入 `c.response_overrides()`（见 [`context.h`](#api-context-h)）。
- **请求级状态**：中间件把计算结果传给下游用 `c.state().bind(value)`，见 [`context`](#api-context-h)。

```cpp
class timing_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        c.response_overrides().header("X-Policy", "retained"); // 跨替换、含错误响应
        co_await next_value();
        if (!c.committed() && c.response() != nullptr) {
            c.edit_response().header("X-Processed", "true");
        }
    }
};
```

#### 8.1.3 中间件可声明的静态属性

| 静态成员 | 类型 | 作用 |
| --- | --- | --- |
| `ruvia_runs_on_unmatched_requests` | `static constexpr bool` | `true` 时该中间件也包裹 404/405/501/自动 `OPTIONS`/静态文件终端（安全头、CORS、请求 ID 等）；支持 `use<T>()` 全局注册与 `use_at` 前缀作用域注册 |
| `ruvia_request_body_limit_bytes` | `static constexpr std::size_t` | 路由正文上限，服务器在接收正文**之前**读取；只能收紧服务器上限，最严者生效 |
| `ruvia_uses_route_rate_limit` | `static constexpr bool` | 标记使用路由级限流（[`rate_limit<>`](#api-rate-limiting-h) 使用） |

#### 8.1.4 API 目录

| 符号 | 说明 |
| --- | --- |
| `using route_handler = function_ref<task<http_response>(buffered_context&)>;` | 缓冲响应处理器的非拥有同步调用引用（[`function_ref`](ruvia-core.md#api-function-ref-h)） |
| `using route_stream_handler = function_ref<task<void>(stream_context&)>;` | 流式响应或升级处理器的非拥有同步调用引用 |
| `using route_middleware = function_ref<task<void>(context&, next&)>;` | 中间件处理器的非拥有同步调用引用 |
| `template <typename middleware_type> concept middleware` | `std::is_class_v` 且 `std::is_final_v`（不剥离 cvref），并且 `&middleware_type::invoke` 可转换为 `task<void> (middleware_type::*)(context&, next&)` 或其 `const` 版本 |
| `template <typename policy_type> concept route_policy` | `final` 类（不剥离 cvref）、不满足 `middleware`，且为 `where` 或声明 `ruvia_request_body_limit_bytes`（可转 `std::size_t`）；不作为中间件执行 |
| `template <typename modifier_type> concept route_modifier` | `middleware<std::remove_cvref_t<modifier_type>> \|\| route_policy<std::remove_cvref_t<modifier_type>>`（自动剥离 cvref）；控制器宏 `...` 与 `router::add<...>` / 按值修饰符等接受的类型 |
| `template <std::size_t max_bytes> class body_limit final` | 路由策略：`static constexpr std::size_t ruvia_request_body_limit_bytes = max_bytes`；`max_bytes > 0`（`static_assert`）；只用于控制器、组或路由列表，`use()` / `use_at()` 拒绝 |
| `where<"name", predicate>` / `where(std::string_view name, move_only_function<bool(std::string_view) const> predicate)` | 同步匹配一个解码后的 `:name`（名称不带冒号）或尾部 `*`，解码规则同 `request().param()`；多个谓词按声明顺序全部通过才匹配。空名称、空回调、组合路径上名称不存在或重复时抛 `std::invalid_argument` |
| `struct middleware_scope_options final` | `use_at` 的作用域，字段见下表 |

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `middleware_scope_options::prefix_` | `borrowed_text` | `{}` | 路径前缀（整段、解码比较；`"/"` 被拒绝） |

路径仍按字面段、命名参数、尾部通配符的顺序匹配，约束未通过时继续回溯。相同方法和路径形状允许多个带约束的候选和至多一个无约束兜底。例如两个 `GET /:page` 可分别匹配当前后台和订阅路径。若同时命中多个带约束候选，则按歧义错误处理（默认 `500`），不依赖注册顺序，不执行任一处理器；谓词抛出的异常也走正常错误处理，不回退到静态文件。

`class next final`：一次中间件跳转的单次继续句柄，由框架构造并按引用传入 `invoke`。

| 声明 | 说明 |
| --- | --- |
| `next(const next&) = delete` | 不可复制：每跳只有一个单次继续句柄 |
| `next& operator=(const next&) = delete` | 不可复制赋值 |
| `next(next&&) = delete` | 不可移动：句柄位于框架为本跳分配的请求存储中，只能按引用借用 |
| `next& operator=(next&&) = delete` | 不可移动赋值 |
| `awaitable operator()() &` | 返回单次 awaitable，须立即 `co_await next_value()` |
| `awaitable operator()() const& = delete` | 拒绝经 `const next&` 调用：调用会消耗本跳的单次状态 |
| `awaitable operator()() && = delete` | 拒绝在右值 `next` 上调用 |
| `awaitable operator()() const&& = delete` | 拒绝在 const 右值 `next` 上调用 |
| `const next* operator&() const = delete` | 禁止对 const 句柄取地址，阻止把句柄保存到中间件帧外 |
| `next* operator&() = delete` | 禁止取地址，同上 |

`class next::awaitable final`：

| 声明 | 说明 |
| --- | --- |
| `awaitable(const awaitable&) = delete` | 不可复制：每个 awaitable 只等待一次 |
| `awaitable& operator=(const awaitable&) = delete` | 不可复制赋值 |
| `awaitable(awaitable&&) = delete` | 不可移动：只能作为临时对象立即等待 |
| `awaitable& operator=(awaitable&&) = delete` | 不可移动赋值 |
| `awaiter operator co_await() &&` | 只允许直接等待临时 awaitable（`co_await next_value()`）；同一 awaitable 再次等待按“重复”处理；返回的 `awaiter` 是私有嵌套类型 |
| `auto operator co_await() & = delete` | 禁止把 awaitable 存为左值后再等待 |
| `auto operator co_await() const& = delete` | 同上，const 左值 |
| `auto operator co_await() const&& = delete` | 拒绝 const 右值 |
| `const awaitable* operator&() const = delete` | 禁止取地址，阻止保存 awaitable |
| `awaitable* operator&() = delete` | 禁止取地址 |

- **内部 awaiter**：`operator co_await() &&` 返回的 awaiter 只组合 `task<void>` 的公开等待协议（`await_ready` / `await_suspend` / `await_resume`），不可复制、移动或取地址，用户不直接命名。

<a id="api-security-middleware-h"></a>

### 8.2 `"ruvia/security_middleware.h"` —— CSRF、安全响应头与 CORS

源码：[../ruvia-web/include/ruvia/security_middleware.h](../ruvia-web/include/ruvia/security_middleware.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)（`csrf_middleware`）、[../examples/runtime_ops.cpp](../examples/runtime_ops.cpp)（`security_headers_middleware`）

#### 8.2.1 `csrf_middleware`

- **机制**：无状态签名 double-submit-cookie（无需服务端存储，跨 `SO_REUSEPORT` worker 及会话创建/轮换可用）。签发格式为 `1a.<timestamp>.<nonce_hex>.<mac_base64url>` 的 HMAC-SHA256 时间戳令牌。安全方法（`GET`/`HEAD`/`OPTIONS`）在缺失、过期或验签失败时签发新 token Cookie（默认 `http_only_ = false`，JavaScript 可读供 SPA 回显；若设为 `true`，服务端模板或接口可通过 `try_csrf_token(c)` 获取当前令牌）；非安全方法先校验 Cookie 无重复，按 `verify_origin_` 校验 `Origin` / `Sec-Fetch-Site` 同源性（`403`，code `csrf_origin_mismatch` 或 `csrf_origin_missing`），再校验 Cookie 令牌 HMAC 与有效期及请求头中的常量时间匹配（缺失、过期或不匹配以 `403` `csrf_token_mismatch` 经 `on_error` 拒绝；Cookie 或头重复出现视同拒绝）。
- **注册位置**：挂在需要执行浏览器 XSRF 检查的控制器、组或路由上；需要构造参数时用 `use<csrf_middleware>(config)` / `use_at`。
- **边界**：依赖浏览器自定义请求头边界（Fetch CORS-safelisted 规则）与同源元数据校验；不认证用户，也不保护已被携带凭据 CORS 信任的源。部署方须保证代理不注入所选字段，且只向可信 origin 授予携带凭据的 CORS 权限。

| 字段（`csrf_config`） | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cookie_name_` | `std::string` | `"XSRF-TOKEN"` | token Cookie 名；禁止手工携带 `__Host-` 或 `__Secure-` 前缀 |
| `header_name_` | `std::string` | `"X-XSRF-TOKEN"` | 脚本主动提交 token 的自定义字段；构造时拒绝 CORS-safelisted、浏览器保留及已知自动生成/代理字段（如 `Accept`、`Content-Type`、`Origin`、`Host`、`Sec-*`、`X-Forwarded-*`，名称不区分大小写） |
| `secret_` | `std::string` | `{}` | **必填** HMAC-SHA256 签名密钥（`>= 32` 字节且 `<= hmac_max_input_size`，为空或不足 32 字节抛 `std::invalid_argument`）；单进程无需跨重启保留令牌时可显式调用 `csrf_config::generate_secret()` 生成一份共享于各 Worker 的 32 字节密钥 |
| `previous_secret_` | `std::string` | `{}` | 可选轮换过渡期旧 HMAC-SHA256 密钥（非空时须满足相同 `>= 32` 字节长度约束） |
| `ttl_` | `std::chrono::seconds` | `std::chrono::hours(12)` | HMAC 令牌签发后的有效窗口（必须为正） |
| `max_clock_skew_` | `std::chrono::seconds` | `std::chrono::minutes(5)` | 令牌时间戳允许的最大正时钟偏移（不可为负） |
| `same_site_` | `cookie_same_site` | `cookie_same_site::lax` | Cookie `SameSite` 属性（仅允许 `lax` 或 `strict`，拒绝 `none`） |
| `host_prefix_on_https_` | `bool` | `true` | 在 HTTPS 请求上启用 `__Host-` Cookie 前缀（附带 `Secure`、`Path=/`、无 `Domain`） |
| `http_only_` | `bool` | `false` | 是否为 CSRF Cookie 附加 `HttpOnly`；默认 `false` 以便脚本读取双提交，设为 `true` 时服务端可通过 `try_csrf_token(c)` 读取当前令牌 |
| `verify_origin_` | `bool` | `true` | 在非安全方法上启用 `Origin` 与 `Sec-Fetch-Site` 同源校验 |
| `require_origin_or_fetch_site_` | `bool` | `false` | 为 `true` 时，非安全请求既无 `Origin` 也无 `Sec-Fetch-Site` 直接拒绝（`csrf_origin_missing`），不退回仅凭令牌校验 |
| `trusted_origins_` | `std::vector<std::string>` | `{}` | 额外允许的跨源序列化 origin 列表（如 `"https://app.example.com"`，构造期校验格式） |

| 声明 | 说明 |
| --- | --- |
| `static std::string csrf_config::generate_secret()` | 使用 OpenSSL CSPRNG 生成 32 字节随机密钥（供应用在启动期生成一次后传入 `csrf_config::secret_`，避免多 Worker 模板构造各自生成互不兼容的密钥） |
| `explicit csrf_middleware(const csrf_config& config)` | 唯一公开配置构造（无无参默认构造）；校验并复制配置，空/过短 `secret_`、非法字段名、TTL/偏移、SameSite 或 origin 抛 `std::invalid_argument` |
| `csrf_middleware(const csrf_middleware&) = default`<br>`csrf_middleware(csrf_middleware&&) noexcept = default` | 可复制与移动构造，支持按值或经 `use<csrf_middleware>(config)` / `use_at` 注册到多 Worker 共享同一密钥 |
| `csrf_middleware& operator=(const csrf_middleware&) = delete`<br>`csrf_middleware& operator=(csrf_middleware&&) = delete` | 不可赋值 |
| `task<void> invoke(context& c, next& next) const` | 中间件入口 |
| `std::optional<std::string_view> try_csrf_token(const context& c RUVIA_LIFETIMEBOUND) noexcept`<br>`std::optional<std::string_view> try_csrf_token(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept` | 读取本次请求已签发或已校验的当前 CSRF 令牌（借用请求状态；右值重载 `= delete`） |

#### 8.2.2 `security_headers_middleware`

- **注册**：全局 `use<security_headers_middleware>()`（默认值）、`use<security_headers_middleware>(config)` 或前缀作用域 `use_at`。声明 `static constexpr bool ruvia_runs_on_unmatched_requests = true`：作用域内 404/405 同样获得 CSP、frame 与 referrer 策略。
- **头**：`X-Content-Type-Options`、`X-Frame-Options`、`Strict-Transport-Security`（仅 TLS 请求，明文响应绝不携带）、`X-XSS-Protection: 0`、`Content-Security-Policy`、`Referrer-Policy`、`Permissions-Policy` 与自定义头；与已有响应头冲突时按 `existing_headers_` 处理。

| 枚举 | 值 | 含义 |
| --- | --- | --- |
| `xss_protection_header_policy : std::uint8_t` | `emit_disabled` | 发送 `X-XSS-Protection: 0` 关闭旧式过滤器 |
| | `omit` | 不发送该头 |
| `default_security_header_policy : std::uint8_t` | `omit` | 不发送 |
| | `emit_default` | 发送默认值 |
| `security_header_conflict_policy : std::uint8_t` | `preserve_existing` | 保留响应中已有同名头 |
| | `replace_existing` | 替换已有同名头 |

| 字段（`security_headers_config`） | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `content_type_options_header_` | `default_security_header_policy` | `default_security_header_policy::emit_default` | `X-Content-Type-Options` |
| `frame_options_header_` | `default_security_header_policy` | `default_security_header_policy::emit_default` | `X-Frame-Options` |
| `strict_transport_security_header_` | `default_security_header_policy` | `default_security_header_policy::emit_default` | HSTS，仅 TLS 请求 |
| `xss_protection_header_` | `xss_protection_header_policy` | `xss_protection_header_policy::emit_disabled` | `X-XSS-Protection` |
| `content_security_policy_` | `std::string` | `"default-src 'self'"` | CSP |
| `referrer_policy_` | `std::string` | `"strict-origin-when-cross-origin"` | Referrer-Policy |
| `permissions_policy_` | `std::string` | `"geolocation=(), microphone=(), camera=()"` | Permissions-Policy |
| `custom_headers_` | `std::vector<http_header>` | `{}` | 附加头。构造中间件时按[响应首部](ruvia-http.md#api-http-response-headers-h)校验；名称、值非法或字段不得用于响应（如 `TE`）时抛 `std::invalid_argument`。 |
| `existing_headers_` | `security_header_conflict_policy` | `security_header_conflict_policy::preserve_existing` | 冲突处理 |

| 声明 | 说明 |
| --- | --- |
| `static constexpr bool ruvia_runs_on_unmatched_requests = true` | 也作用于未命中请求 |
| `security_headers_middleware()` | 默认配置 |
| `explicit security_headers_middleware(const security_headers_config& config)` | 复制并校验不可变配置 |
| `security_headers_middleware(const security_headers_middleware&) = default` | 可复制构造（成员全部为 `const`，支持按值注册到多 Worker，杜绝移后空串漏发安全头） |
| `security_headers_middleware& operator=(const security_headers_middleware&) = delete`<br>`security_headers_middleware& operator=(security_headers_middleware&&) = delete` | 不可赋值 |
| `task<void> invoke(context& context, next& next) const` | 中间件入口 |

<a id="web-cors-middleware"></a>

#### 8.2.3 `cors_middleware`

用 `use` 全局注册在可能提前返回的中间件之前。以下两个示例分别使用纯静态规则、静态范围加动态回调：

```cpp
// 静态：只允许这个前端访问。
host.use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{
    .allowed_origins_ = {"https://app.example.com"},
    .allowed_methods_ = {"GET", "POST"},
    .allowed_headers_ = {"Content-Type"},
});

// 动态：应用可以随时用 enabled->store(false) 停止向该源授权。
auto enabled = std::make_shared<std::atomic<bool>>(true);
other_host.use<ruvia::cors_middleware>(
    ruvia::http_cors_policy_options{
        .allowed_origin_suffixes_ = {"https://*.example.com:443"},
        .allowed_methods_ = {"GET", "POST"},
        .allowed_headers_ = {"Content-Type", "X-CSRF-Token"},
        .expose_headers_ = {"X-Request-Id"},
        .allow_credentials_ = true,
    },
    [enabled](std::string_view origin) {
        return origin == "https://console.example.com" && enabled->load();
    });
```

| 声明 | 说明 |
| --- | --- |
| `explicit cors_middleware(const http_cors_policy_options& config)` | 静态规则，要求显式设置允许源、尾缀或通配源 |
| `cors_middleware(const http_cors_policy_options& config, std::function<bool(std::string_view)> allow_origin)` | 每次请求用当前 `Origin` 判定；未设置静态源时只查回调，设置了精确源或尾缀时取**交集**。空回调、通配源与回调并用、通配源携带凭据均抛 `std::invalid_argument` |
| `cors_middleware(const cors_middleware&)` | 可按值注册；每个 Worker 复制独立的策略和回调，不可赋值 |
| `static constexpr bool ruvia_runs_on_unmatched_requests = true` | 覆盖全局或 `use_at` 作用域内的自动 `OPTIONS`、静态文件和未匹配响应 |
| `task<void> invoke(context& c, next& next) const` | 先判定源，再运行下游；按最终响应应用[协议策略](ruvia-http.md#api-http-cors-h)，不替代路由、鉴权或 CSRF 检查 |

- 中间件只覆盖实际进入它的请求；直接处理 `request_stream` 的回调不会自动运行路由中间件。只有唯一、合法、符合静态限制的 `Origin` 才进入同步回调，每请求至多一次；输入为去除首尾空白的借用视图，包括协议允许的字面值 `"null"`。不要留存视图或阻塞 Worker；跨 Worker 共享的授权表由应用同步。回调抛异常时走中间件异常处理，不授予跨源权限。
- 两种注册方式都在最终响应（含流式提交）中接管六个受控 `Access-Control-*` 头，包括处理器和响应覆盖层已有的值，其他字段保留。响应替换沿用本请求的源判定；`c.dispatch()` 只继承宿主配置，不继承源或授权结果，子请求的中间件按自己的路由运行。缺失、重复、无效或拒绝的源均不发授权头；即使拒绝也按 `Origin` 合并 `Vary`。允许携带凭据时回显获准的具体源。CORS 只控制浏览器是否能读取响应，不阻止请求执行。
- CORS 不改变 404/405 等错误状态。获准的实际请求可读取错误响应；405 的 `Allow` 不会变成 `Access-Control-Allow-Methods`。自动 `OPTIONS` 要求资源确实支持所请求的方法；即使自定义未命中处理器返回 200，或另一个中间件扩大了 `Allow`，也不会额外授权。显式 `OPTIONS` 处理器或直接答复的 `request_stream` 回调可自行用 `Allow` 收窄许可。预检要求响应为 2xx、请求方法符合策略且符合最终响应首个 `Allow`（如有）、预检请求头全部获准；只返回本次请求的方法。`OPTIONS *` 不授予资源预检权限。所有 `OPTIONS` 的 `Vary` 还包含 `Access-Control-Request-Method` 和 `Access-Control-Request-Headers`。动态授权变化频繁时应谨慎设置 `max_age_` 和响应缓存时间，已缓存的答复不会触发新回调。
- 不要叠加多个 CORS 中间件，或与 `server_config::cors_` 同时使用。同一请求遇到多个策略时不合并授权，移除授权头并保留 `Vary`。

<a id="api-rate-limiting-h"></a>

### 8.3 `"ruvia/rate_limiting.h"` —— 滑动窗口限流

源码：[../ruvia-web/include/ruvia/rate_limiting.h](../ruvia-web/include/ruvia/rate_limiting.h)

示例：[../examples/runtime_ops.cpp](../examples/runtime_ops.cpp)

#### 8.3.1 定位要点

- **两级规则**：宿主级 [`set_rate_limit(rate_limit_config)`](#api-dispatch-configuration-h)（每个请求，命中与否）与路由级 `ruvia::rate_limit<N, Ms>`（模板编译期规则）或值构造 `ruvia::rate_limit(rate_limit_options)` / `ruvia::rate_limit(rate_limit_rule)`（运行期配置，经 CTAD 推导并在 `router`/`route_group` 按值传递）。两者同时生效，更严者为准；同一路由叠加的每个声明各自独立计数，从不共享计数器。
- **worker 本地**：每个 worker 独立计数，N 个 worker 最多放行 N 倍规则。
- **键**：解析后的客户端地址（[`connection_info::client()`](#api-context-h)，受可信代理配置决定）：IPv4 与 IPv4-mapped IPv6 共用点分 IPv4 键；无 scope 的 IPv6 按 `/64` 前缀（`"v6/<16 hex>"`）；有 scope 的 IPv6 按完整 128 位地址加数值 scope（`"v6s/<32 hex>/<scope>"`）；等价 IPv6 拼写不产生额外配额。
- **算法**：每个键的窗口从首个请求开始、首尾相接。请求在 `previous × 当前窗口未经过比例 + current < max_requests_` 时放行并计入 `current`；间隔两个及以上窗口时 `previous` 归零；被拒绝的请求不计数。上一窗口计数线性淡出，不能在边界两侧各用一份完整配额。
- **拒绝**：`429`（code `too_many_requests`）经应用错误处理器应答，发送 `Cache-Control: no-store`（RFC 6585 §4），并附 `Retry-After`（估计值重新放行的最早整秒）与 `X-RateLimit-Limit` / `X-RateLimit-Remaining` / `X-RateLimit-Reset`（估计值降到零的时刻）。
- **容量**：每 worker 预分配 `capacity_per_worker_` 个键槽（长度超过 64 字节的业务键通过每表独立 CSPRNG 密钥的 HMAC-SHA256 折叠为定长无碰撞摘要槽键，不因键长直接触发溢出策略）；键从其哈希位置探测一段有界槽位，该段全被其他键的存活条目占用时按规则的 `overflow_policy_` 处理（即使表的其他部分空闲）；条目在其键连续两个窗口无请求后失效。
- **独立使用**：`sliding_window_rate_limiter` 与宿主级、路由级限流共用同一套滑动窗口判定，可搭配 `format_rate_limit_address_key`、`apply_rate_limit_headers` 用于 `request_stream`、`server_connection` 或自定义维度。
- **跨 Worker 配额**：`keyed_sliding_window_rate_limiter` 可在多个 Worker 间共享同一张固定容量的计数表，按用户、租户等业务键限流。用 `rate_limit_config` 构造时可调用 `decide(key)`；只指定容量时用 `decide(key, rule, scope)` 显式传入规则。不同 `scope` 分开计数，`capacity()` 返回容量，`has_default_rule()` 判断是否有默认规则。

```cpp
RUVIA_GET("/ready", ready, ruvia::rate_limit<10, 1000>);
RUVIA_POST("/login", login, ruvia::rate_limit<5, 60000, ruvia::rate_limit_overflow_policy::allow>);

app.set_rate_limit({.rule_ = {.max_requests_ = 100, .window_ = std::chrono::seconds(1)}});

ruvia::sliding_window_rate_limiter limiter({.rule_ = {.max_requests_ = 20, .window_ = std::chrono::seconds(1)}});
if (const auto decision = limiter.decide(c.connection().client().address()); !decision) {
    auto response = c.error_response({.status_ = ruvia::http_status::too_many_requests});
    ruvia::apply_rate_limit_headers(response, decision);
}
```

#### 8.3.2 API 目录

| 符号 | 说明 |
| --- | --- |
| `inline constexpr std::size_t rate_limit_key_buffer_bytes = 48` | `format_rate_limit_address_key` 所需缓冲容量（`"v6s/"` + 32 hex + `/` + 至多 10 位 scope） |
| `inline constexpr std::size_t default_rate_limit_capacity_per_worker = 8192` | 有宿主级规则或路由级限流时每 worker 预分配的键槽数 |
| `enum class rate_limit_overflow_policy : std::uint8_t { deny, allow }` | 探测段已满时：`deny` 拒绝，`allow` 放行 |
| `std::string_view format_rate_limit_address_key(const ip_address& address, std::span<char, rate_limit_key_buffer_bytes> buffer RUVIA_LIFETIMEBOUND) noexcept` | 把地址规范化为限流键，写入 `buffer` 并借用其存储（[`ip_address`](ruvia-http.md#api-ip-address-h)） |
| `std::string_view format_rate_limit_address_key(borrowed_text address RUVIA_LIFETIMEBOUND, std::span<char, rate_limit_key_buffer_bytes> buffer RUVIA_LIFETIMEBOUND) noexcept` | 可解析时借用 `buffer`；否则原样借用 `address`（`borrowed_text` 编译期拒绝临时拥有型字符串） |
| `void apply_rate_limit_headers(http_response& response, const rate_limit_decision& decision)`<br>`void apply_rate_limit_headers(context_response_editor& response, const rate_limit_decision& decision)` | 写入 `Retry-After`（拒绝时）与 `X-RateLimit-*` 头；拒绝且状态为 `429` 时追加 `Cache-Control: no-store`（RFC 6585 §4） |
| `struct rate_limit_options final` | 运行期路由限流构造选项：`max_requests_{0}`、`rps_{0}`、`window_`（`timeout_duration`，默认 `std::chrono::seconds(1)`）、`overflow_policy_{deny}`。**校验规则**：① `max_requests_ > 0 && rps_ > 0` 同时设置或两者均为 `0` 时同步抛 `std::invalid_argument`；② **`rps_` 绝不按窗口秒数缩放——当 `rps_ > 0` 时强制要求 `window_ == std::chrono::seconds(1)`**，若修改 `window_` 为非 `1s` 直接同步抛 `std::invalid_argument("rate_limit with rps_ requires a 1s window")`；搭配 `rate_limit(rate_limit_options)` / `rate_limit(rate_limit_rule)`（CTAD 推导至 `rate_limit<0, 0, deny>`）按值挂入路由或分组 |

`rate_limit_rule`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `max_requests_` | `std::size_t` | `0` | 窗口内上限 |
| `window_` | `std::chrono::milliseconds` | `0` | 窗口长度 |
| `overflow_policy_` | `rate_limit_overflow_policy` | `rate_limit_overflow_policy::deny` | 槽位溢出策略 |

`rate_limit_config`（配置是普通值，各所有者在发布运行时状态前校验一次）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `rule_` | `rate_limit_rule` | `{}` | 默认规则 |
| `capacity_per_worker_` | `std::size_t` | `default_rate_limit_capacity_per_worker` | 每 worker 键槽数，须为 2 的幂 |

`rate_limit_decision`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `allowed_` | `bool` | `true` | 是否放行 |
| `limit_` | `std::size_t` | `0` | 规则上限 |
| `remaining_` | `std::size_t` | `0` | 剩余额度 |
| `retry_after_ms_` | `std::uint64_t` | `0` | 重新放行前的毫秒数 |
| `reset_after_ms_` | `std::uint64_t` | `0` | 估计值降为零前的毫秒数 |

| 声明 | 说明 |
| --- | --- |
| `constexpr bool allowed() const noexcept` | `allowed_` |
| `constexpr explicit operator bool() const noexcept` | `allowed_` |
| `constexpr std::size_t limit() const noexcept` | `limit_` |
| `constexpr std::size_t remaining() const noexcept` | 当前时刻按同一滑动窗口判定仍可放行的请求数 |
| `constexpr std::uint64_t retry_after_ms() const noexcept` | `retry_after_ms_` |
| `constexpr std::uint64_t reset_after_ms() const noexcept` | `reset_after_ms_` |
| `constexpr std::uint64_t retry_after_seconds() const noexcept` | `retry_after_ms_` 向上取整到秒 |
| `constexpr std::uint64_t reset_after_seconds() const noexcept` | `reset_after_ms_` 向上取整到秒 |
| `friend constexpr bool operator==(const rate_limit_decision&, const rate_limit_decision&) noexcept = default` | 逐字段比较 |

`class sliding_window_rate_limiter final`：单 worker 的 SipHash-1-3 滑动窗口表；构造时预分配 2 的幂槽数组，决策路径无分配、无锁。不线程安全，只在一个 worker 上使用。

| 声明 | 说明 |
| --- | --- |
| `explicit sliding_window_rate_limiter(const rate_limit_config& config)` | 带默认规则与容量；容量不是 2 的幂、`rule_.max_requests_ == 0`、`rule_.window_ <= 0ms` 或非法 `overflow_policy_` 抛 `std::invalid_argument` |
| `explicit sliding_window_rate_limiter(std::size_t capacity_per_worker = default_rate_limit_capacity_per_worker)` | 无默认规则，只用带 `rule` 的 `decide`；容量不是 2 的幂抛 `std::invalid_argument` |
| `sliding_window_rate_limiter(const sliding_window_rate_limiter&) = delete` | 不可复制：计数表只有一个所有者，副本会分裂计数 |
| `sliding_window_rate_limiter& operator=(const sliding_window_rate_limiter&) = delete` | 不可复制赋值 |
| `sliding_window_rate_limiter(sliding_window_rate_limiter&&) noexcept` | 移动构造：转移计数表；源进入移后空态（`has_default_rule() == false`、`capacity() == 0`，调用任何 `decide(...)` 确定性抛 `std::logic_error`） |
| `sliding_window_rate_limiter& operator=(sliding_window_rate_limiter&&) noexcept` | 移动赋值：转移计数表 |
| `~sliding_window_rate_limiter()` | 释放表 |
| `bool has_default_rule() const noexcept` | 是否带默认规则（移后空态为 `false`） |
| `std::size_t capacity() const noexcept` | 槽容量（移后空态为 `0`） |
| `rate_limit_decision decide(std::string_view key, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())` | 按默认规则对任意键决策；无默认规则或移后空态调用抛 `std::logic_error`（Fail-Closed，绝不静默放行） |
| `rate_limit_decision decide(const ip_address& address, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())` | 按默认规则对地址（先规范化为地址键）决策；无默认规则或移后空态抛 `std::logic_error` |
| `rate_limit_decision decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope = 1, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())` | 按给定规则决策；`scope` 区分同一键在不同规则声明下的独立计数；`rule` 含 `0`/非正窗口或非法溢出策略抛 `std::invalid_argument`，移后空态抛 `std::logic_error` |
| `rate_limit_decision decide(const ip_address& address, const rate_limit_rule& rule, std::uintptr_t scope = 1, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())` | 同上，地址键 |

- **更新规则**：同一 `scope` 和键沿用已有计数，按本次传入的规则计算放行、重试时间与槽位回收期限；需要独立预算时使用不同的 `scope`。
- **时钟**：显式传入的 `now` 使用 `steady_clock`。窗口按完整的时刻差计算，跨时钟纪元也不会提前重置计数或延长拒绝时间。

`template <std::size_t max_requests = 0, std::int64_t window_ms = 0, rate_limit_overflow_policy overflow_policy = rate_limit_overflow_policy::deny> class rate_limit final`：路由级限流中间件单主链——当 `max_requests > 0 && window_ms > 0` 时可默认构造写入控制器宏/模板修饰列表；当 `max_requests == 0 && window_ms == 0` 时通过 `explicit rate_limit(rate_limit_options)` / `explicit rate_limit(rate_limit_rule)`（配 CTAD）构造值实例按值挂入 `router` / `route_group`。

| 声明 | 说明 |
| --- | --- |
| `static_assert((max_requests == 0 && window_ms == 0) \|\| (max_requests > 0 && window_ms > 0), ...)` | 模板参数须同为正（编译期定型）或同为 0（运行期选项构造） |
| `overflow_policy` | 仅接受 `rate_limit_overflow_policy::deny` 或 `rate_limit_overflow_policy::allow`，其他模板实参编译期拒绝 |
| `static constexpr bool ruvia_uses_route_rate_limit = true` | 路由级限流标记 |
| `task<void> invoke(context& context_value, next& next_value)` | 按本声明与本路由独立计数，拒绝时经 `respond_error` 返回 `429`（通过 `on_error` 格式化），否则 `co_await next_value()` |

<a id="api-session-h"></a>

### 8.4 `"ruvia/session.h"` —— 服务端会话

源码：[../ruvia-web/include/ruvia/session.h](../ruvia-web/include/ruvia/session.h)

编译门槛：无条件安装，**零 Redis 依赖**（Redis 会话后端 `redis_session_config` / `make_redis_session_store` / `redis_session_middleware` 位于 [`ruvia-db` 的 `"ruvia/redis_session.h"`](ruvia-db.md#api-redis-session-h)）。

示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)

#### 8.4.1 定位要点

- **可插拔存储**：`session_middleware` 支持共享实例（`std::shared_ptr<session_store>`）与每 Worker 工厂（`session_store_factory`）；跨上下文按请求解析存储（如 [`redis_session_middleware`](ruvia-db.md#api-redis-session-h)）直接复用公开原语 `run_session(...)`。自定义存储虚函数按值接收拥有型 `std::string`，可直接实现为惰性协程而不悬垂视图。
- **加载**：`session_middleware` 只在 Cookie 中的 ID 恰为 48 个小写十六进制字符（本中间件铸造的固定长度）时读取，其他 ID 视为不存在且不触碰后端存储；会话 Cookie 重复出现视同缺失（不加载，写入时签发新 ID）。
- **提交**：在响应头（含流头、WebSocket/CONNECT 握手）发送前，按 TTL 持久化变更或删除会话；新会话铸造随机 ID 写入 HttpOnly Cookie。提交开始后 `set()`、`set_raw_payload()`、`remove()`、`clear()`、`regenerate()` 抛 `std::logic_error`，`payload()` 仍可读。
- **冲突**：替换已过期或已撤销的会话失败为 HTTP `409`（code `session_conflict`）。

```cpp
// 使用自定义 session_store（零 Redis 依赖）：
app.use<ruvia::session_middleware>(my_store, ruvia::session_config{.ttl_ = std::chrono::hours(2)});

// 或使用 Redis 后端（需链接 ruvia::db 并包含 "ruvia/redis_session.h"）：
// app.use<ruvia::redis_session_middleware>(ruvia::redis_session_config{.session_ = {.ttl_ = std::chrono::hours(2)}});

ruvia::task<ruvia::http_response> login(ruvia::buffered_context& c) {
    auto& sess = ruvia::session(c);      // 未绑定 session_middleware 抛 std::logic_error（可用 try_session(c) 判空）
    sess.set("user", "u_100");
    co_return c.response_body();
}
```

#### 8.4.2 API 目录

`class request_session final`：请求本地会话能力，借用请求会话状态，不能逃逸请求；对 `context` 与 `upgraded_context`（含 `const` 左值）通过自由函数 `ruvia::session(c)` / `ruvia::try_session(c)` 取得（右值重载已删除）。

| 声明 | 说明 |
| --- | --- |
| `request_session(const request_session&) = delete` / `operator=(const request_session&) = delete`<br>`request_session(request_session&&) = delete` / `operator=(request_session&&) = delete` | 不可复制或移动：借用中间件帧内的请求会话状态 |
| `[[nodiscard]] std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND` | 当前会话 ID（48 位小写十六进制；已加载会话普通写入保持不变，新会话首次非空写入、`regenerate()` 或 `clear()` 后再次写入时立即生成新 ID 并在此返回；未加载且未写入或 `clear()` 后为空；`const&& = delete`） |
| `[[nodiscard]] std::optional<std::string_view> get(std::string_view key) const& RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] bool contains(std::string_view key) const`<br>`[[nodiscard]] std::size_t size() const` | 内存键值视图与查询（`get` 的 `const&& = delete`）；键值 API 将会话载荷表示为唯一键 JSON 字符串字典 `{"k":"v"}`——若当前非空载荷（来自外部存储或 `set_raw_payload`）不是合法的唯一键 JSON 字符串对象，同步抛 `std::logic_error("session payload is not a valid JSON string map")` |
| `void set(std::string_view key, std::string_view value)`<br>`template <std::same_as<std::string> string_type> void set(std::string_view key, string_type&& value)`<br>`bool remove(std::string_view key)` | 就地修改或移除单个键：`key` 为空或非良构 UTF-8、`value` 非良构 UTF-8 时**同步抛 `std::invalid_argument`**；当前载荷非合法 JSON 字符串字典或响应头已开始提交（`c.committed()`）时**同步抛 `std::logic_error`**；`remove(key)` 若删空最后一个键会自动触发 `clear()`（不持久化空对象 `"{}"`） |
| `[[nodiscard]] std::string_view payload() const& RUVIA_LIFETIMEBOUND` | 当前完整会话载荷；键值修改后首次读取时序列化（`const&& = delete`） |
| `[[nodiscard]] bool empty() const noexcept` | 判断会话载荷是否为空，不触发序列化 |
| `void set_raw_payload(std::string_view payload)`<br>`void set_raw_payload(byte_view payload)`<br>`template <std::same_as<std::string> string_type> void set_raw_payload(string_type&& payload)` | 替换整份原始会话载荷（精确非 `const` `std::string` 右值直接接管缓冲；**传入空视图/空字节串等价于 `clear()`**）；已加载会话上的普通写入保持当前 `id()` 不变（提交时走 `session_store::update`），未加载新会话或此前调用过 `regenerate()` / `clear()` 时铸造新 ID（提交时走 `save` / `rotate`）；响应提交后调用同步抛 `std::logic_error` |
| `void clear()` | 清空并在提交时销毁后端会话、下发过期删除 Cookie；响应提交后调用同步抛 `std::logic_error` |
| `void regenerate()` | 显式请求轮换已加载会话的 ID（认证/提权时调用）：非空数据立即生成新 `id()` 并在提交时原子 `rotate`（后续 `set` 沿用该新 ID），空数据在提交时销毁旧 ID；未加载会话时保持新会话计划；响应提交后调用同步抛 `std::logic_error` |

| 自由函数 / 常量 | 说明 |
| --- | --- |
| `inline constexpr std::size_t min_session_secret_bytes = 32` | 非空 `session_config::secret_` 的最小长度（32 字节） |
| `request_session* try_session(context& c RUVIA_LIFETIMEBOUND) noexcept` / `const request_session* try_session(const context& c RUVIA_LIFETIMEBOUND) noexcept`（同样提供 `upgraded_context` 重载） | 返回已绑定会话能力指针，未绑定时返回 `nullptr`（右值重载均 `= delete`） |
| `request_session& session(context& c RUVIA_LIFETIMEBOUND)` / `const request_session& session(const context& c RUVIA_LIFETIMEBOUND)`（同样提供 `upgraded_context` 重载） | 返回已绑定会话能力引用，未绑定抛 `std::logic_error`（右值重载均 `= delete`） |

`session_config`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cookie_name_` | `std::string` | `"sid"` | 会话 Cookie 名 |
| `ttl_` | `std::chrono::seconds` | `std::chrono::hours(24)` | 会话 TTL；须为正且可表示为 `std::chrono::milliseconds`，否则构造抛 `std::invalid_argument` |
| `path_` | `std::string` | `"/"` | Cookie `Path` 属性 |
| `domain_` | `std::string` | `{}` | Cookie `Domain` 属性（空则省略） |
| `same_site_` | [`cookie_same_site`](ruvia-http.md#api-http-cookie-h) | `cookie_same_site::lax` | Cookie `SameSite` 属性 |
| `secure_` | `std::optional<bool>` | `{}` | `nullopt` 时按 `connection.scheme() == http_scheme::https` 自动决定 `Secure`；显式布尔值强制发送或省略。当启用 `__Host-`、`__Secure-`、`SameSite=None` 或 `partitioned_ = emit` 时，启动期要求 `secure_ == true`，否则立即抛 `std::invalid_argument` |
| `partitioned_` | [`cookie_attribute_policy`](ruvia-http.md#api-http-cookie-h) | `cookie_attribute_policy::omit` | CHIPS `Partitioned` 属性策略 |
| `secret_` | `std::string` | `{}` | 可选 HMAC-SHA256 签名密钥：非空时长度须为 `[min_session_secret_bytes, hmac_max_input_size]`（`>= 32` 字节，不足抛 `std::invalid_argument`），将会话 ID 签名为 `<id>.<sig>` 并在查存储前以常量时间验签 |

`class session_cookie_policy final`：独立的服务端会话 Cookie 签名、ID 校验与属性策略原语，供自定义处理器、WebSocket 握手或 `request_stream` 在 `session_middleware` 之外与任意 `session_store` 组合使用。

| 声明 | 说明 |
| --- | --- |
| `explicit session_cookie_policy(const session_config& config = {})` | 校验并复制 Cookie 与签名配置（违反 `ttl_`、`secret_` 或 `secure_` 约束时启动期即抛 `std::invalid_argument`） |
| `std::string_view cookie_name() const& noexcept RUVIA_LIFETIMEBOUND` | Cookie 名视图（`const&& = delete`） |
| `std::chrono::seconds ttl() const noexcept` | 会话 TTL |
| `std::optional<std::string_view> verify_cookie_id(borrowed_text cookie_value RUVIA_LIFETIMEBOUND) const` | 从原始 Cookie 值提取并（配置 `secret_` 时）验签 48 位小写十六进制会话 ID；篡改、超长或格式不符返回 `nullopt`；`borrowed_text` 拒绝临时拥有型字符串 |
| `std::string format_cookie_value(std::string_view session_id) const` | 格式化原始或 HMAC 签名后的 Cookie 值 |
| `cookie_options cookie_attributes(http_scheme scheme) const` / `deletion_cookie_attributes(http_scheme scheme) const` | 按连接 `http_scheme` 生成签发或清除会话 Cookie 的属性选项 |
| `static std::string generate_id()` | 生成密码学随机的 48 字符小写十六进制会话 ID |
| `static bool is_valid_id(std::string_view session_id) noexcept` | 校验是否为合法的 48 字符小写十六进制 ID |

`class session_store`：服务端会话的可插拔存储抽象基类（不可拷贝、不可移动）；`session_middleware` 在调用 `save()` / `rotate()` 前完成 Cookie 校验并铸造 48 位小写十六进制会话 ID。

| 声明 | 说明 |
| --- | --- |
| `virtual ~session_store() = default` | 虚析构（拷贝/移动构造与赋值均 `= delete`） |
| `virtual task<std::optional<std::string>> load(std::string session_id, operation_options options = {}) = 0` | 加载 `session_id` 对应载荷；不存在或已过期返回 `std::nullopt` |
| `virtual task<bool> save(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options = {}) = 0` | 仅当 `session_id` 尚不存在时按正 `ttl` 写入（insert-only）；发生 ID 冲突返回 `false` |
| `virtual task<bool> update(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options = {}) = 0` | 仅当 `session_id` 仍存在时原地更新 `payload` 并续期 `ttl`（如 Redis `SET ... XX EX`）；已过期或被撤销返回 `false`（触发 `409 session_conflict`） |
| `virtual task<bool> rotate(std::string old_session_id, std::string new_session_id, std::string payload, std::chrono::seconds ttl, operation_options options = {}) = 0` | 原子将已存在的 `old_session_id` 替换为携带 `payload` 与正 `ttl` 的 `new_session_id`；旧 ID 已过期/被撤销或新 ID 已存在返回 `false` |
| `virtual task<bool> destroy(std::string session_id, operation_options options = {}) = 0` | 删除 `session_id`；条目存在且被删除返回 `true` |

**工厂与执行原语**

| 声明 | 说明 |
| --- | --- |
| `using session_store_factory = move_only_function<std::shared_ptr<session_store>() const>;`<br>`using session_store_resolver = move_only_function<session_store&(context&)>;` | 每 worker 存储工厂与按请求惰性解析存储的拥有型可调用对象 |
| `[[nodiscard]] task<void> run_session(session_cookie_policy policy, session_store_resolver resolve_store, context& c RUVIA_LIFETIMEBOUND, next& next RUVIA_LIFETIMEBOUND)`<br>`[[nodiscard]] task<void> run_session(session_cookie_policy policy, session_store& store RUVIA_LIFETIMEBOUND, context& c RUVIA_LIFETIMEBOUND, next& next RUVIA_LIFETIMEBOUND)` | 执行一次会话周期：传入空 `resolve_store` 同步抛 `std::invalid_argument`，同一请求重复挂载两个会话中间件在执行时抛 `std::logic_error`；返回冷任务前按值接管 `policy` 与 `resolve_store`（无悬垂策略引用风险）并将协程绑定到 `c` 的 `capability_scope`（`session_store&` 重载的 `store` 须活过返回的 `task<void>`） |

`class session_middleware final`：

| 声明 | 说明 |
| --- | --- |
| `explicit session_middleware(std::shared_ptr<session_store> store, const session_config& config = {})` | 使用调用方提供的共享 `session_store`（多 worker 下须线程安全）；`!store` 同步抛 `std::invalid_argument` |
| `explicit session_middleware(const session_store_factory& store_factory, const session_config& config = {})` | 在构造当下同步验证并调用一次 `store_factory()`（`!store_factory` 或返回空 `shared_ptr` 均同步抛 `std::invalid_argument`），同时保存工厂副本；无论通过 `use<session_middleware>(store_factory, cfg)` 还是按值 `use(session_middleware(store_factory, cfg))` 注册，每个 Worker 启动拷贝实例时都会重新调用一次 `store_factory()` 获取独立 `session_store` |
| `session_middleware(const session_middleware&)` / `session_middleware(session_middleware&&) noexcept = default` | 支持拷贝与移动构造（拷贝赋值与移动赋值 `= delete`），可作为路由/分组或宿主按值修饰符传入 |
| `[[nodiscard]] task<void> invoke(context& c, next& next) const` | 加载会话、向请求状态绑定 `request_session`（经 `ruvia::session(c)` 访问）、运行下游，并在响应头发送前提交 |

---

<a id="web-streaming"></a>

## 9. 请求流、流式响应、WebSocket 与隧道

本章覆盖不经路由的请求流分发（`request_stream`）、流式请求体与流式响应写入器、服务端/客户端共用的 WebSocket 会话，以及 CONNECT / CONNECT-UDP / Upgrade 隧道与 Capsule / HTTP Datagram 适配器。正文读取见 [`context::body_stream()`](#api-context-h) 与 [`request_stream::body_stream()`](#api-request-stream-h)；`multipart_stream()` 与流式响应入口见[请求交换与发送接口](#api-request-exchange-h)；WebSocket 与 CONNECT 路由注册见 [`"ruvia/router.h"`](#api-router-h) 与 [`"ruvia/controller.h"`](#api-controller-h)。

<a id="api-request-stream-h"></a>

### 9.1 `"ruvia/request_stream.h"` —— 请求流分发

源码：[../ruvia-web/include/ruvia/request_stream.h](../ruvia-web/include/ruvia/request_stream.h)

#### 9.1.1 定位要点

- **入口**：选择 `http_dispatch::request_stream` 的 HTTP 服务把每个 HTTP/1.1、HTTP/2、HTTP/3 请求交给宿主的 `http_server_callbacks::request_stream_`（类型 `request_stream_callback`），不经过路由；监听与回调配置见 [`"ruvia/http_server.h"`](#api-http-server-h)。`app.h` 已包含本头。
- **保留的服务器语义**：分帧与校验、无法在本连接承载的目标回 `421`、不支持的 `Expect` 回 `417`、声明正文超过 `server_config::max_stream_body_bytes_` 回 `413`、流控、服务器超时与 HTTP/3 0-RTT `425` 规则照常生效，这些回答使用框架默认错误表示。
- **宿主表示策略**：`server_config::cors_` 与 `compression_` 同样作用于回调选择的每个响应。
- **跳过的应用层**：路由、中间件、`static_root`、限流与 `on_error` 不自动参与；回调可显式 `co_await router::dispatch(stream)` 应用自己冻结的路由与中间件（见 [`"ruvia/router.h"`](#api-router-h)）。
- **寿命**：对象由服务器拥有，不可复制或移动；只在回调任务运行期间有效，所有成员在该回调的 worker 上执行。多个 worker 可能共享同一回调目标（`application`）；`http_server_group` 为每个 worker 构建一个目标。
- **共用成员**：通过 [`worker_services_access`](#api-worker-services-h) 访问 worker 状态、`run_blocking`、`env()`、`http_client()`；通过 [`request_exchange` 与 `stream_response_access`](#api-request-exchange-h) 访问连接、请求 trailer、响应构造器、文件与流式发送等能力，均绑定本请求的取消（含客户端放弃）。数据层通过自由函数 `ruvia::db(stream)` 与 `ruvia::redis(stream)` 取执行器。

#### 9.1.2 使用指引

- **选择且只选择一次**：回调必须在 `respond()`、`send()` / `send_file()`、`stream().commit()` / `stream().finish()`、`accept_tunnel()`、`accept_websocket()`、终结性的 `reset_stream()` / `abort_connection()` 中选择一种；重复选择抛 `std::logic_error`。`respond()` 在回调返回后发送；[`send()` / `send_file()`](#api-request-exchange-h) 在回调内等待本地写出。
- **未选择**：回调正常返回而未选择响应时回 `500`；已提交但未 `finish()` 的响应流在返回后被正常结束。
- **失败归属**：线面提交前，回调失败用框架错误回答替换所选响应并释放其文件/正文资源；线面提交后，回调异常中止该流（HTTP/1 为整条连接）并上报到 `connection_failure_`。
- **隧道拒绝**：拒绝隧道请求时使用同一个 `stream()` writer 作答；成功的 CONNECT 2xx 或 `101` 只能经 `accept_tunnel()` 发送。
- **只取消读取**：`body_stream().read(operation)` 的超时/停止与 `reset_stream()` 互相独立，读取中断后仍可发送拒绝响应。
- **握手归属**：WebSocket/隧道路由统一以 `(upgraded_context&, websocket&)` / `(upgraded_context&, http_tunnel&)` 接收已协商会话；`accept_websocket()` / `accept_tunnel()` 是请求流上的显式握手。

```cpp
ruvia::task<void> proxy(ruvia::request_stream& stream) {
    if (stream.tunnel_requested()) {
        auto* tunnel = co_await stream.accept_tunnel(
            stream.request().known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok
                                                                                 : ruvia::http_status::switching_protocols);
        while (auto chunk = co_await tunnel->read()) {
            co_await tunnel->write(*chunk);
        }
        co_await tunnel->finish();
        co_return;
    }
    const std::array head{ruvia::http_header_view{"content-type", "application/octet-stream"}};
    if (auto writer = co_await stream.stream({.headers_ = head}).commit()) {
        while (auto chunk = co_await stream.body_stream().read()) {
            co_await writer->write(*chunk);
        }
        co_await std::move(*writer).finish();
    }
}
```

#### 9.1.3 `request_body_framing` 与 `request_body_state`

`enum class request_body_framing`：

| 枚举值 | 说明 |
| --- | --- |
| `none` | 请求无正文 |
| `known_length` | HTTP/1 声明了 `Content-Length` |
| `chunked` | HTTP/1 `chunked` 分帧 |
| `multiplexed` | HTTP/2 / HTTP/3 以帧界定 |

`struct request_body_state final`：初始协议计划的快照，读取正文不会改变这些字段。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `framing_` | `request_body_framing` | `request_body_framing::none` | 正文分帧方式 |
| `content_length_` | `std::optional<std::uint64_t>` | `{}` | 已声明的正文长度 |
| `initial_end_stream_` | `std::optional<bool>` | `{}` | HTTP/2 为初始 HEADERS 的 END_STREAM，HTTP/3 为初始 HEADERS 随 FIN 结束流；HTTP/1 与服务器合成的 push 请求为 `nullopt` |

#### 9.1.4 `class request_stream final`

基类：`worker_services_access<request_stream>`、`request_exchange<request_stream>`、`stream_response_access<request_stream>`。

| 声明 | 说明 |
| --- | --- |
| `request_stream(const request_stream&) = delete` | 禁止复制：对象由服务器拥有、地址固定，回调只借用它 |
| `request_stream& operator=(const request_stream&) = delete` | 禁止复制赋值：对象由服务器拥有、地址固定，回调只借用它 |
| `request_stream(request_stream&&) = delete` | 禁止移动：对象由服务器拥有、地址固定，回调只借用它 |
| `request_stream& operator=(request_stream&&) = delete` | 禁止移动赋值：已绑定的状态与借用不能被替换 |
| `const http_request& request() const& noexcept RUVIA_LIFETIMEBOUND` | 方法、目标与首部字段（[`http_request`](ruvia-http.md#api-http-request-h)）；正文经 `body_stream()` 读取 |
| `const http_request& request() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `void reset_stream() &` | 终结当前请求：HTTP/2 以 `CANCEL`、HTTP/3 以 `H3_REQUEST_CANCELLED` 只重置本流，HTTP/1 关闭连接；之后正常返回不再自动生成响应，后续异常仍上报 |
| `void reset_stream(http2_error_code error) &` | 同上，使用显式 HTTP/2 错误码；当前协议不是 HTTP/2 时抛 `std::invalid_argument` |
| `void reset_stream(http3_error_code error) &` | 同上，使用显式 HTTP/3 错误码；当前协议不是 HTTP/3 时抛 `std::invalid_argument` |
| `request_body_state body_state() const noexcept` | 初始正文分帧快照，无须先读取正文 |
| `body_reader& body_stream() & RUVIA_LIFETIMEBOUND` | 流式请求正文（[`body_reader`](#api-streaming-h)）；首次读取发送待发的 `100 Continue`；隧道请求抛 `std::logic_error`（首部之后的字节属于隧道） |
| `void respond(http_response&& response) &` | 转移完整响应的元数据与正文所有权，回调返回后由最终响应驱动发送缓冲、文件与 multipart 范围；不立即提交到线面。已选择响应或已提交输出时抛 `std::logic_error` |
| `bool tunnel_requested() const noexcept` | CONNECT 或扩展 CONNECT（RFC 9110 §9.3.6、RFC 8441、RFC 9220），或无正文且提供 `Upgrade` 的 HTTP/1.1 请求（RFC 9110 §7.8）时为 `true` |
| `task<http_tunnel*> accept_tunnel(http_status_code status = http_status::ok, http_tunnel_route_config config = {}) &` | 提交成功头（含 `response_overrides()`）并返回非空隧道字节流指针：CONNECT 须为 2xx，HTTP/1.1 Upgrade 须为 `101`，`101` 选用响应 `Upgrade` 字段命名的协议或客户端提供的第一个协议，否则抛 `std::invalid_argument`；非隧道请求或已提交响应/隧道时抛 `std::logic_error`。隧道有效至回调返回，之后服务器结束发送方向并按 `config.peer_transport_fin_timeout_` 排空对端；`config.idle_timeout_` 在无字节往来时中止；`config.datagrams_` 为升级协议显式启用 Capsule / HTTP Datagram，普通 CONNECT 拒绝，CONNECT-UDP 自动启用 |
| `task<websocket_accept_result> accept_websocket(websocket_route_config config = {}) &` | 调用时拥有配置（含子协议）；校验、握手与会话驱动在冷任务启动时执行。握手拒绝时结果的 `session()` 为 `nullptr`，并选定回调返回后发送的错误响应；已选择响应/接受时抛 `std::logic_error`；会话借用至回调结束 |

#### 9.1.5 `request_stream_callback`

| 声明 | 说明 |
| --- | --- |
| `using request_stream_callback = move_only_function<task<void>(request_stream&) const>` | 宿主拥有的处理器，服务所有 `http_dispatch::request_stream` 监听器；返回的任务完成即请求结束。空函数指针与目标析构重入的契约同 `access_log_callback`（见 [`"ruvia/server_observation.h"`](#api-server-observation-h)） |

<a id="api-streaming-h"></a>

### 9.2 `"ruvia/streaming.h"` —— 流式请求体与流式响应

源码：[../ruvia-web/include/ruvia/streaming.h](../ruvia-web/include/ruvia/streaming.h)

#### 9.2.1 定位要点

- **流式请求体**：任意路由在未触发缓冲加载前均可直接经 `c.body_stream()`（`body_reader&`）或 `c.multipart_stream()`（`multipart_reader`）按块拉取请求正文；可与缓冲响应处理器（`task<http_response>`）或流式响应处理器（`task<void>`）组合。
- **内容编码**：`body_stream()` 按增量流式方式解码支持的 `Content-Encoding`，`multipart_stream()` 对已编码正文回 `415`、对非法 `Content-Encoding` 回 `400`。
- **流式响应**：`c.stream()` / `c.stream_text()` 返回 `response_stream_head`，`c.stream_sse()` 返回 `sse_head`。头只能提交或直接结束空响应；`commit()` 返回非空 `optional` 才有正文写入器。
- **线性通道**：读取方向一次只运行一个读取；输出方向 `send` / `send_file` / `commit` / `wait_writable` / `write` / `writev` / `write_reusable` / `writeln` / `finish` 共用一条线性通道，并发启动抛 `std::logic_error`。未启动的冷任务可以共存。
- **多路复用分派**：HTTP/2 与 HTTP/3 先登记分派任务，再于所属 worker 的下一轮进入请求处理；沿用原任务与流的生命周期，不另建调度协程。
- **HTTP/2 DATA 信用**：单连接保留四份 16 KiB 正文信用，在途字节直至对应 socket 写完成才归还，流移除不视为已经写出。
- **信用竞争**：没有其他等待 DATA 信用的流时，可为同一流追加空闲槽；有竞争时，已持有信用的流不再追加，不抢占已提交的 DATA。
- **信用等待**：准入重试留在统一 DATA 写协程中，复用 `worker_signal` 的延迟唤醒，不在唤醒前预分配槽位。
- **逐次期限**：所有 I/O 末参数为 `operation_options operation = {}`（见 [`"ruvia/operation_options.h"`](ruvia-core.md#api-operation-options-h)），只收紧服务器既有超时，非正超时抛 `std::invalid_argument`。
- **客户端断开**：流式响应路由中客户端离开会停止 `c.stop_token()`；`db()`、`redis()`、`run_blocking()` 与 `sleep()` 已自动绑定该令牌，自定义等待须显式传入。

#### 9.2.2 使用指引

```cpp
RUVIA_POST("/upload", upload_stream);

ruvia::task<ruvia::http_response> upload_stream(ruvia::buffered_context& c) {
    auto& reader = c.body_stream();
    std::size_t total = 0;
    while (auto chunk = co_await reader.read()) {
        total += chunk->size();
    }
    co_return c.text("done\n");
}

RUVIA_GET("/events", stream_events);

ruvia::task<void> stream_events(ruvia::stream_context& c) {
    auto sse = co_await c.stream_sse().commit();
    if (!sse) {
        co_return;
    }
    co_await sse->write({.data_ = "hello", .event_ = "greeting", .id_ = "1"});
    co_await std::move(*sse).finish();
}
```

- **读取中断**：`read()` 的超时或停止只结束本次等待并抛 `std::system_error`（`timed_out` / `operation_canceled`），不返回 EOF；已缓冲正文与读通道保留，可继续读取。
- **输出中断**：输出操作的超时或停止中止本请求流（HTTP/2、HTTP/3 重置流，HTTP/1 关闭连接，已写出部分无法撤回）并抛 `std::system_error`；启动前令牌已停止则不发出任何字节。
- **HTTP/1 分帧**：响应带合法 `Content-Length` 且无 `Transfer-Encoding` 时定长写出，非空定长头随首次正文写出；超长写入抛 `std::length_error` 且不发送超额字节，`finish()` 时不足抛 `std::invalid_argument`；未知长度时 HTTP/1.1 用 `chunked`，HTTP/1.0 以关闭连接界定；框架压缩生效时移除 `Content-Length` 并退回分块。
- **写入块所有权**：`write()` 返回冷任务前完成输入拥有化，统一输出操作持有正文直到写出结束；丢弃未启动操作释放该块且不占用输出通道。
- **流式压缩**：HTTP/1–3 共用分片编码与交付驱动；编码或写出失败由该驱动统一中止响应。
- **明文写出**：HTTP/1 缓冲、流式响应与 HTTP/2 复用非阻塞 gather 写原语，不额外拼接分帧和正文。
- **写出调度**：明文余量与 TLS 共用有界即时完成；可立即完成者在 worker 内联继续，未就绪或达到合作、嵌套上界时排队让出执行权。
- **TLS 分帧**：有界分块帧及较大的定长首块合并写出，小首块不新增拼接，大块保留 gather write；拼接空间只随当前流式响应存活，不随空闲连接保留。
- **出站转发**：上游 `http_client_response` 的正文可经 `pipe_to(writer)` 写入已提交的 writer（见 [`"ruvia/http_client.h"`](#api-http-client-h)）。
- **SSE 订阅**：把 `c.stop_token()` 传给订阅接收等待，取消后返回并释放订阅；不要停止整个 worker 来取消单个 SSE。示例见 [../examples/http_server.cpp](../examples/http_server.cpp)、[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 9.2.3 `class body_reader final`

经 `context::body_stream()` 或 `request_stream::body_stream()` 取得引用；无公开构造。

| 声明 | 说明 |
| --- | --- |
| `body_reader(const body_reader&) = delete` | 禁止复制：唯一的请求正文读通道，由宿主拥有并借出 |
| `body_reader& operator=(const body_reader&) = delete` | 禁止复制赋值：唯一的请求正文读通道，由宿主拥有并借出 |
| `task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &` | 读取下一块；视图借用连接读缓冲，只在下一次读取启动前有效；空 `optional` 为正文结束。同时只能运行一个读取，重叠启动抛异常。HTTP/1 仅在 `100 Continue` 待发时进入临时写操作。`operation` 超时/停止只结束本次等待（`timed_out` / `operation_canceled`），不取消响应方向、不放宽服务器正文超时；已启动任务须等待完成后再释放宿主 |
| `task<std::optional<std::string_view>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验，块边界可能切开多字节字符 |
| `task<void> pipe_to(http_client_request_body_writer& output, operation_options operation = {}) &` | 同一 worker 内转发 `read()` 交付的正文（不改变内容编码语义），占用两端通道；当前块写完或传输驱动释放借用后才推进。`operation` 约束整次转发；写入时超时或取消会中止上传，读取时中断不撤回已转发字节。返回后由调用方决定 `finish()`、Trailer 和最终响应处理。 |

#### 9.2.4 流头：`response_stream_head` 与 `sse_head`

从 `stream_context` 或 `request_stream` 取得。头和写入器都只能移动构造，不可复制、赋值或自行构造。提交前可多次暂存选项，但所有头都指向同一响应，只有一次提交能成功。已有头创建的冷任务延迟到其他提交之后启动，同样抛 `std::logic_error`。

| 声明 | 说明 |
| --- | --- |
| `task<std::optional<response_stream_writer>> response_stream_head::commit(operation_options operation = {}) &&` | 提交响应头（含 session 持久化），返回字节写入器；提交前失败仍可由框架替换为缓冲错误响应 |
| `task<std::optional<sse_writer>> sse_head::commit(operation_options operation = {}) &&` | 同上，返回 SSE 事件写入器 |
| `task<void> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &&` | 两种头都可直接提交并结束空正文，可附 Trailer；状态禁止 Trailer 时在发送头前拒绝非空 Trailer |

- **无正文**：HEAD、304、204 等正常完成返回 `std::nullopt`，不触发取消。此时无需再结束响应，也没有可用于写入或睡眠的句柄。
- **一次性操作**：`commit()` 和 `finish()` 仅接受右值；命名的头用 `std::move(head).commit()`。冷任务返回时即消费句柄，即使之后丢弃任务或启动失败也不恢复。移后、已消费或请求结束的句柄不能发起操作，否则同步抛 `std::logic_error`。已创建的任务绑定到请求而非局部句柄；请求结束时撤销未启动的任务，已启动的任务须在处理器返回前等待完成。

#### 9.2.5 `class response_stream_writer final`

写入器只有正文操作，不能重复提交。例如：

```cpp
auto writer = co_await c.stream_text().commit();
if (!writer) {
    co_return;
}
co_await writer->writeln("hello");
co_await std::move(*writer).finish();
```

| 声明 | 说明 |
| --- | --- |
| `task<void> write(outbound_bytes chunk, operation_options operation = {}) &` | 写正文；复制视图、接管拥有型右值，或用 `shared_bytes` 保活共享缓存（见 [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)）。遵循协议背压；逐块写入不等同于 `send()` 的完整响应写出确认 |
| `task<void> writev(std::vector<outbound_bytes> chunks, operation_options operation = {}) &` | 移入整批，忽略空段，保序写出，共用一次操作期限。定长越界在本批首段写出前拒绝。HTTP/1 可分批聚集写；压缩和多路复用按各自的分帧及额度处理，不保证单次系统调用或失败原子性 |
| `task<http_io_buffer> write_reusable(http_io_buffer buffer, operation_options operation = {}) &` | 移入 [`http_io_buffer`](ruvia-http.md#api-http-io-buffer-h)，只写可读窗口；成功后返回清空但保留容量的原缓冲。不要保留移动前的视图；失败不返还缓冲 |
| `task<std::size_t> write_file_some(int fd, std::uint64_t offset, std::size_t length, operation_options operation = {}) &` | 仅 `__linux__`：调用方在完成前保持 `fd` 有效；当 HTTP/1 定长响应头已落线、未启用内容压缩且底层为明文 TCP 或 kTLS 发送已激活时经内核 `sendfile` 发送文件切片，短写推进偏移，返回 `0` 表示需由调用方从同偏移回退缓冲写入 |
| `task<std::size_t> wait_writable(operation_options operation = {}) &` | 等待底层可写，返回建议的下一块大小。HTTP/1 等待 socket，HTTP/2 检查流控窗口与连接额度，HTTP/3 检查输出预算。结果不预留额度；定长写足时返回 0，此时应结束响应 |
| `task<void> writeln(outbound_bytes chunk, operation_options operation = {}) &` | 写入文本并追加 `\n` |
| `task<sleep_status> sleep(timeout_duration duration, stop_token stop = {}) &` | 挂起生产者：到期返回 `elapsed`，请求或 `stop` 取消时返回 `cancelled` / `worker_stopping`；`duration` 是睡眠目标而非操作时限。多路复用流被对端终止时报告传输错误 |
| `bool aborted() const noexcept` | 句柄已失效或已观察到实际失败、取消时为 `true`；`false` 不保证对端仍连接 |
| `task<void> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &&` | 消费写入能力并结束正文。返回冷任务前检查字段数和字节预算，超限抛 `std::invalid_argument`，否则复制 Trailer；HTTP/1.0 等无法承载的可选 Trailer 被省略 |

```cpp
if (auto writer = co_await c.stream().commit()) {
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

#### 9.2.6 `class sse_writer final`

由 `sse_head::commit()` 交付。事件和注释格式见 [`sse_message` 与 `format_sse_comment`](ruvia-http.md#api-http-server-sent-events-h)。同一个写入器可以交替发送事件和保活注释。

| 声明 | 说明 |
| --- | --- |
| `task<void> write(const sse_message& message, operation_options operation = {}) &` | 格式化并发送一条事件（多行 `data:` 切分与 UTF-8 校验） |
| `task<void> write_comment(borrowed_text comment = {}, operation_options operation = {}) &` | 写入一个 UTF-8 注释块。可用 `co_await writer->write_comment()` 保活，不触发客户端数据事件 |
| `task<sleep_status> sleep(timeout_duration duration, stop_token stop = {}) &` | 同 `response_stream_writer::sleep` |
| `bool aborted() const noexcept` | 句柄失效（响应流寿命结束）或底层流已中止时为 `true` |
| `task<void> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &&` | 同 `response_stream_writer::finish` |

#### 9.2.7 `class multipart_reader final`

在 `body_reader` 之上增量解析 `multipart/form-data`；通常经 `context::multipart_stream()` 或 `request_stream::multipart_stream()` 取得。分片类型 `multipart_stream_part` 与 `multipart_parse_options` 见 [`"ruvia/http_multipart.h"`](ruvia-http.md#api-http-multipart-h)。

| 声明 | 说明 |
| --- | --- |
| `multipart_reader(body_reader& body_reader_value, multipart_parse_options options)` | 绑定一个仍活动的 `body_reader`；读取器寿命已结束时构造出已失效的读取器 |
| `multipart_reader(const multipart_reader&) = delete` | 禁止复制：解析状态借用父 `body_reader`，地址须稳定 |
| `multipart_reader& operator=(const multipart_reader&) = delete` | 禁止复制赋值：解析状态借用父 `body_reader`，地址须稳定 |
| `multipart_reader(multipart_reader&&) = delete` | 禁止移动：解析状态借用父 `body_reader`，地址须稳定 |
| `multipart_reader& operator=(multipart_reader&&) = delete` | 禁止移动赋值：已绑定的状态与借用不能被替换 |
| `task<std::optional<multipart_stream_part>> read(operation_options operation = {}) &` | 返回当前分片的一个类型化块，空 `optional` 表示解析完成；返回的视图只在下一次读取启动、父 `body_reader` 失效或本读取器销毁前有效；`operation` 约束本次调用内的全部正文读取，超时/停止只结束本次调用，下次调用继续解析 |

<a id="api-websocket-h"></a>

### 9.3 `"ruvia/websocket.h"` —— WebSocket 会话

源码：[../ruvia-web/include/ruvia/websocket.h](../ruvia-web/include/ruvia/websocket.h)

#### 9.3.1 定位要点

- **两种角色一个类型**：服务端路由处理器参数 `(upgraded_context&, websocket&)`、`request_stream::accept_websocket()` 与客户端 `http_client_websocket_request::connect()`（返回 `tl::expected<websocket, http_client_failure>`，见 [`"ruvia/http_client.h"`](#api-http-client-h)）都交付 `websocket`；服务端会话借用请求寿命，客户端返回拥有型句柄。
- **自组合会话**：两种角色都在握手完成后经同一 [`websocket_runtime`](#api-websocket-runtime-h) 建立会话；下游可在自有传输上完成握手后用它驱动同一套帧、心跳与关闭逻辑。
- **协议承载**：服务端支持 HTTP/1.1 `Upgrade: websocket`、HTTP/2 扩展 CONNECT（RFC 8441）与 HTTP/3 扩展 CONNECT（RFC 9220），路由代码统一。
- **升级寿命**：服务端 WebSocket / CONNECT 的提交回调与会话由同一升级协程持有；异常上抛前先完成已建立会话的关闭与回收。
- **握手写出**：HTTP/1.1 直接散写协议计划的稳定首部切片，不额外拼接完整首部；需要 `100 Continue` 时先于 `101` 写出。
- **帧写出**：同一输出协程持有协议计划至写出结束；HTTP/1 使用 gather write，HTTP/2/3 按序写出协议输出与借用负载，仅末段携带结束标记。
- **协议核心类型**：`websocket_message`、`websocket_opcode`、`websocket_termination`、`websocket_close_code` / `websocket_close_status`、`websocket_server_deflate_options`、`websocket_client_deflate_offer` 见 [`"ruvia/websocket_protocol.h"`](ruvia-http.md#api-websocket-protocol-h)；`protocol_byte_limit` 见 [`"ruvia/http_protocol.h"`](ruvia-http.md#api-http-protocol-h)。
- **生命周期时限**：`websocket_lifecycle_options` 由服务端路由、`accept_websocket()` 与客户端 `lifecycle()` 共用；设置值必须为正，否则配置时抛 `std::invalid_argument`；超时中止传输（不发 Close），`termination()` 记为 `timeout`。
- **worker 亲和**：会话只能在所属 worker 上使用。

#### 9.3.2 使用指引

```cpp
inline const ruvia::websocket_route_config chat_ws_options{
    .subprotocols_ = {"chat.v1", "json.v1"},
    .require_subprotocol_ = true,
    .lifecycle_ = {
        .heartbeat_ = {.ping_interval_ = std::chrono::seconds(15), .pong_timeout_ = std::chrono::seconds(5)},
    },
    .max_message_bytes_ = ruvia::protocol_byte_limit::limited(256 * 1024),
};

ruvia::task<void> echo(ruvia::upgraded_context&, ruvia::websocket& ws) {
    while (auto message = co_await ws.read()) {
        co_await ws.send_borrowed(*message);  // 零拷贝回显，保持 opcode
    }
    co_await ws.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "bye"});
}
```

- **通道与 `send_borrowed(websocket_message)` 同步锁读车道**：同一时刻最多一个读取与一个输出操作，同方向重叠启动同步抛 `std::logic_error`；读者可与写者重叠并在消息边界轮询控制帧。注意：普通 `text()` / `binary()` 未启动的冷任务不占用通道，但 **`send_borrowed(message)` 因零拷贝借用底层读缓冲，在构造冷 `task<void>` 返回前即同步锁定读车道**——在该冷任务 `co_await` 完成或销毁前发起 `read()` 或 `close()`（或在已有挂起读取时调用 `send_borrowed`）会立即同步抛 `std::logic_error`。
- **结束信号**：服务端会话（路由参数 `websocket&`、`accept_websocket()`）的 `read()` 返回 `nullopt` 是唯一结束：双方关闭握手完成、传输 EOF（未收到 Close 帧，`termination()` 为 `eof`）、拒收帧、`abort()`、心跳或关闭超时；原因由 `termination()` 区分，首个原因胜出。
- **客户端 EOF**：`http_client_websocket_request::connect()` 返回的会话在对端未发送 Close 帧即结束传输（`termination()` 为 `eof`）时，观察到该结束的 `read()` 不返回 `nullopt`，而抛 `http_client_error`（`code()` 为 `http_client_errc::websocket_eof_before_close`，[11.2.11](#api-http-client-types-h)）；`close()` 完成时若 `termination()` 为 `eof` 同样抛出。其余结束原因与服务端相同，`read()` 返回 `nullopt`。
- **优雅关闭**：`close()` 只占写通道，可与挂起的 `read()` 并发——对端应答后该读取返回 `nullopt`（`local_close`），关闭握手超时则返回 `nullopt`（`timeout`）且 `close()` 抛 `timed_out`；无挂起读取时 `close()` 自己读到对端 Close，期间启动的 `read()` 抛 `std::logic_error`。
- **单会话接收限额**：`max_message_bytes_` 只能收紧 `server_config::max_websocket_message_bytes_`；帧声明、分片累计与解压后增长都受限，超限发送 Close `1009`、记为 `message_too_large`。
- **入站预算**：服务端读缓冲、分片重组与解压输出计入 `server_config::max_inbound_buffer_bytes_per_connection_` / `_per_worker_`。
- **分片发送**：`begin_text()` / `begin_binary()` 返回 `websocket_message_writer`，适合按外部带宽预算发送大消息。
- **计数口径**：`bytes_received()` / `bytes_sent()` 为 RFC 6455 帧线上字节（帧头、掩码键、负载，`permessage-deflate` 后），不含 HTTP 升级握手与 HTTP/2、HTTP/3 承载帧。
- **访问期限与移后空态**：服务端会话在处理器结束后失效，访问器返回 `none` 与 `0`；**移动后的源 `websocket` 对象**上 `connected()` 返回 `false`、`subprotocol()` 与 `peer_close_reason()` 返回空视图、`peer_close_code()` 返回 `std::nullopt`、`termination()` 返回 `none`、`bytes_received()` 与 `bytes_sent()` 返回 `0`、`abort()` 为空操作（均 `noexcept`），而调用 `worker()`、`read()`、`text()`、`binary()`、`ping()`、`pong()`、`send_borrowed()`、`close()`、`begin_text()`、`begin_binary()` **一律同步抛 `std::logic_error("websocket owner was moved")`**；在非所属 Worker 线程上调用非空 `websocket` 的 `noexcept` 观察器直接触发 `std::terminate()`。示例见 [../examples/realtime_tunnels.cpp](../examples/realtime_tunnels.cpp)。

#### 9.3.3 配置类型

`struct websocket_heartbeat_config final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `ping_interval_` | `std::optional<timeout_duration>` | `{}` | 空闲达此间隔后发 Ping；缺省禁用心跳 |
| `pong_timeout_` | `std::optional<timeout_duration>` | `{}` | Ping 完整写出后等待 Pong 的时限；设置了 Ping 而未设置时在配置规范化中取 Ping 间隔 |

`struct websocket_lifecycle_options final`：运行时活性策略（帧与关闭握手状态在 ruvia-http，计时器与传输中止策略属于 Web 运行时）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `heartbeat_` | `websocket_heartbeat_config` | `{}` | 心跳配置 |
| `close_handshake_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 本端发起 Close 起等待对端 Close 的时限，含写出 Close 帧；`nullopt` 关闭 |
| `idle_timeout_` | `std::optional<timeout_duration>` | `std::chrono::minutes(5)` | 会话打开期间连续这么久未读/写任何帧字节即中止（`timeout`）；写入进行中不算空闲；心跳 Ping/Pong 计入；对端字节只在读取取出时计入 |
| `message_completion_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(60)` | 一条消息从首个接收字节到最终分片的绝对时限，Ping/Pong 与后续分片不续期；只在有挂起读取时计时；到期中止会话（`timeout`） |

`struct websocket_route_config final`：服务端路由与 `accept_websocket()` 共用。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `subprotocols_` | `std::vector<std::string>` | `{}` | 服务器偏好顺序；每项须为非空、唯一的 HTTP token |
| `require_subprotocol_` | `bool` | `false` | 默认客户端未提供任一子协议仍接受且不回 `Sec-WebSocket-Protocol`（RFC 6455 §4.2.2）；为 `true` 时在任何中间件或处理器运行前以 `400` 拒绝，且 `subprotocols_` 必须非空 |
| `lifecycle_` | `websocket_lifecycle_options` | `{}` | 活性策略 |
| `deflate_` | `websocket_server_deflate_options` | `{}` | `permessage-deflate` 服务端选项 |
| `max_message_bytes_` | `protocol_byte_limit` | `{}` | 单会话接收消息上限（含解压后）；`unlimited` 继承服务器上限，只能收紧 |
| `max_send_message_bytes_` | `protocol_byte_limit` | `{}` | 单会话发送上限（按压缩前长度）；`unlimited` 继承服务器上限，显式值独立于接收上限 |

`struct websocket_send_options final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `compress_` | `bool` | `true` | `false` 绕过压缩，且负载不进入压缩字典 |

`struct websocket_close_options final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `code_` | `websocket_close_code` | `websocket_close_status::normal_closure` | 受检关闭码（拒绝隐式整数转换） |
| `reason_` | `::ruvia::borrowed_text` | `{}` | 关闭原因（[`borrowed_text`](ruvia-http.md#api-borrowed-text-h)） |

#### 9.3.4 握手结果

`struct websocket_rejection final`：服务器拒绝的握手；所选响应在请求回调返回后以该状态发送。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `status_` | `http_status_code` | 无（未初始化聚合成员） | 错误响应状态 |
| `code_` | `std::string_view` | 无 | 失败的握手检查，与错误响应的 code 相同：`invalid_websocket_handshake`、`unsupported_websocket_version` 或 `unsupported_websocket_subprotocol` |

`class websocket_accept_result final`：构造时固定的接受结果。

| 声明 | 说明 |
| --- | --- |
| `websocket_accept_result(const websocket_accept_result&) = delete` | 禁止复制：结果借用已建立的会话，只能转移 |
| `websocket_accept_result& operator=(const websocket_accept_result&) = delete` | 禁止复制赋值：结果借用已建立的会话，只能转移 |
| `websocket_accept_result(websocket_accept_result&&) noexcept = default` | 移动构造 |
| `websocket_accept_result& operator=(websocket_accept_result&&) = delete` | 禁止移动赋值：结果借用已建立的会话，只能转移 |
| `websocket* session() const noexcept` | 已建立的会话（借用至请求回调结束）；握手被拒绝时为 `nullptr` |
| `const websocket_rejection* rejection() const& noexcept` | 拒绝信息；会话已建立时为 `nullptr` |
| `const websocket_rejection* rejection() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

#### 9.3.5 `class websocket final`

移动保留写入器与冷/运行中的操作，但不会延长服务端请求寿命；客户端拥有型会话析构时中止并收束在途 I/O。

| 声明 | 说明 |
| --- | --- |
| `websocket(const websocket&) = delete` | 禁止复制：会话状态唯一，复制会产生两个共享读写通道的使用者 |
| `websocket& operator=(const websocket&) = delete` | 禁止复制赋值：会话状态唯一，复制会产生两个共享读写通道的使用者 |
| `websocket(websocket&&) noexcept` | 移动构造；保留写入器与冷/运行中的操作，不延长服务端请求寿命 |
| `websocket& operator=(websocket&&) noexcept` | 移动赋值；语义同移动构造 |
| `~websocket()` | 析构；客户端拥有型会话中止并收束在途 I/O |
| `task<std::optional<websocket_message>> read(operation_options operation = {}) &` | 读取下一条完整数据消息（分片重组与控制帧自动处理）；`nullopt` 与客户端 EOF 异常见使用指引“结束信号”“客户端 EOF”；`operation` 超时/停止只结束本次读取（`std::system_error`：`operation_canceled` / `timed_out`），缓冲输入、读通道与会话保持可用。消息负载在下一次 `read()` 启动前有效 |
| `task<std::optional<websocket_owned_message>> read_owned(operation_options operation = {}) &` | 结束和取消语义同 `read()`，返回前复制负载。结果持有 `opcode_` 和 `payload_`，可跨后续读取保留或转交其他 Worker。`text()` 和 `bytes()` 借用该结果 |
| `task<void> text(outbound_bytes payload, websocket_send_options options = {}, operation_options operation = {}) &` | 发送文本消息；接管构造时已拥有的负载（视图输入在构造时复制，精确 `std::string` 右值转移分配）；输出操作共用写通道，第二个并发启动抛 `std::logic_error`；`operation` 超时/停止中止会话并抛 `std::system_error`，启动前已停止则不输出 |
| `task<void> binary(outbound_bytes payload, websocket_send_options options = {}, operation_options operation = {}) &` | 发送二进制消息，契约同 `text` |
| `task<void> pong(outbound_bytes payload = {}, operation_options operation = {}) &` | 发送 Pong 控制帧 |
| `task<void> ping(outbound_bytes payload = {}, operation_options operation = {}) &` | 发送 Ping 控制帧 |
| `task<void> send_borrowed(websocket_message message, websocket_send_options options = {}, operation_options operation = {}) &` | 以消息自身 opcode 零拷贝发送本连接 `read()` 返回的消息（直接传 `*message` 无需 `std::move`）；帧借用读存储，因此立即占用读通道直到操作完成或销毁，期间 `read()`、`close()` 抛 `std::logic_error`，有挂起读取时本调用抛 `std::logic_error`；用 `websocket_message::borrow` 构造的消息须保持源存储不变直至完成 |
| `task<void> close(websocket_close_options options = {}, operation_options operation = {}) &` | 发起或完成关闭握手，只占写通道；行为见使用指引（含客户端 EOF）；握手超时抛 `std::system_error`（`timed_out`）；`operation` 像输出操作一样约束整个关闭 |
| `void abort() & noexcept` | 立即中止传输，不执行关闭握手 |
| `websocket_message_writer begin_text(websocket_send_options options = {}) &` | 开始一条分片发送的文本消息；已有未完成的分片消息时抛 `std::logic_error` |
| `websocket_message_writer begin_binary(websocket_send_options options = {}) &` | 开始一条分片发送的二进制消息，契约同上 |
| `std::string_view subprotocol() const& noexcept` | 协商选中的子协议，未选中为空；客户端会话接管握手中的字符串存储 |
| `std::string_view subprotocol() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::optional<websocket_close_code> peer_close_code() const noexcept` | 对端 Close 帧强类型状态码 |
| `std::string_view peer_close_reason() const& noexcept` | 对端 Close 原因 |
| `std::string_view peer_close_reason() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `websocket_termination termination() const noexcept` | 会话结束原因；活动中为 `none`；首个原因胜出，`read()` 返回 `nullopt` 后稳定可读 |
| `std::uint64_t bytes_received() const noexcept` | 接收的 RFC 6455 帧线上字节 |
| `std::uint64_t bytes_sent() const noexcept` | 发送的 RFC 6455 帧线上字节 |
| `bool connected() const noexcept` | 会话是否仍连接 |
| `const worker_ref& worker() const&` | 所属 worker（[`worker_ref`](ruvia-core.md#api-worker-ref-h)） |
| `const worker_ref& worker() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

#### 9.3.6 `class websocket_message_writer final`

把一条数据消息拆成多帧发送（RFC 6455 §5.4）。

- **独占数据通道**：`finish()` 完成前 `text()`、`binary()`、`send_borrowed()` 与再次 `begin_*()` 抛 `std::logic_error`；`ping()`、`pong()`、`close()` 与自动控制帧可插在分片之间，分片操作与它们共用写通道并接受相同的 `operation_options`。
- **压缩**：压缩消息的分片延续同一条 `permessage-deflate` 流。
- **未完成析构即断连**：销毁或显式 `abort()` 尚未 `finish()` 的 `websocket_message_writer` 会**立即 `abort()` 中止整条 `websocket` 传输连接**（因对端无法判定半截分片消息边界）；写入器借用 `websocket` 并随之失效。

| 声明 | 说明 |
| --- | --- |
| `websocket_message_writer(websocket_message_writer&& other) noexcept` | 移动写入器 |
| `websocket_message_writer& operator=(websocket_message_writer&&) = delete` | 禁止移动赋值：一条未完成的分片消息只能有一个写入者 |
| `websocket_message_writer(const websocket_message_writer&) = delete` | 禁止复制：一条未完成的分片消息只能有一个写入者 |
| `websocket_message_writer& operator=(const websocket_message_writer&) = delete` | 禁止复制赋值：一条未完成的分片消息只能有一个写入者 |
| `~websocket_message_writer()` | 消息未完成时中止会话 |
| `task<void> write(outbound_bytes chunk, operation_options operation = {}) &` | 发送一个非最终帧，传输接受后完成 |
| `task<void> finish(outbound_bytes last_chunk = {}, operation_options operation = {}) &` | 发送最终帧 |
| `void abort() & noexcept` | 放弃消息并中止会话 |

<a id="api-http-tunnel-h"></a>

### 9.4 `"ruvia/http_tunnel.h"` —— CONNECT 隧道、Capsule 与 HTTP Datagram

源码：[../ruvia-web/include/ruvia/http_tunnel.h](../ruvia-web/include/ruvia/http_tunnel.h)

#### 9.4.1 定位要点

- **两种角色一个类型**：`http_tunnel` 是已建立的 CONNECT 字节流；服务端路由以 `(upgraded_context&, http_tunnel&)` 接收或经 `request_stream::accept_tunnel()` 取得，客户端经 `http_client_tunnel::stream()` 借到其拥有的隧道（见 [`"ruvia/http_client.h"`](#api-http-client-h)）。worker 亲和。
- **承载**：普通 CONNECT（RFC 9110 §9.3.6、RFC 9114 §4.4）、扩展 CONNECT（RFC 8441、RFC 9220）、HTTP/1.1 Upgrade 与 CONNECT-UDP（RFC 9298）。路由注册（`connect` / `connect_protocol`）见 [`"ruvia/router.h"`](#api-router-h)。
- **适配器**：`capsules()` 返回 RFC 9297 可靠 Capsule 流；`datagrams()` 交换原始 HTTP Datagram 负载（保留协议自己的 Context ID）；`udp()` 交换 CONNECT-UDP 的 UDP 包（自动加/去 Context ID 0、静默丢弃未知 Context ID）。适配后隧道的 `read()` / `write()` 抛 `std::logic_error`，不得交错使用。`http_capsule_options`、`http_datagram_mode` 见 [`"ruvia/http_capsule.h"`](ruvia-http.md#api-http-capsule-h)。
- **协商**：协议负责协商；未协商时三者抛 `std::logic_error` 且隧道保持可用。服务端路由声明 `http_tunnel_route_config::datagrams_` 即协商三者；客户端每个已接受隧道都可 `capsules()`，`datagrams()` 与 `udp()` 需要已接受的 CONNECT-UDP 隧道。Capsule Protocol 负载上限同时作用于原生数据报与可靠 DATAGRAM Capsule。
- **预算**：服务端隧道的入站队列与保留读缓冲分别计入连接级与 worker 级入站缓冲预算（`server_config::max_inbound_buffer_bytes_per_connection_` / `_per_worker_`），超出时读取抛 `std::bad_alloc`；客户端隧道每次写入受 `http_client_tunnel_config::max_chunk_bytes_` 约束（`std::length_error`），传输失败、中断与已关闭隧道上的操作报告为 `http_client_error`。

#### 9.4.2 使用指引

```cpp
ruvia::task<void> handle_connect(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    while (auto chunk = co_await tunnel.read()) {
        co_await tunnel.write(*chunk);
    }
    co_await tunnel.finish();
}

ruvia::task<void> handle_udp(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    auto udp = tunnel.udp();
    while (auto datagram = co_await udp.read()) {
        co_await udp.write(datagram->bytes());
    }
    co_await udp.finish();
}
```

- **通道**：一个读取与一个输出操作可并发；操作在启动时占用通道，未启动冷任务可共存。
- **读取中断**：`operation` 超时/停止只结束本次读取（`std::system_error`：`timed_out` / `operation_canceled`），不丢输入，半个 Capsule 留给下一次读取。
- **输出中断**：`write()` / `finish()` 中的超时或停止中止隧道（部分写出无法撤回）；启动前已停止则不发送任何内容。
- **半关闭**：`finish()` 只关闭发送方向，读取继续到对端 EOF；成功后幂等。
- **原生数据报**：HTTP/3 在协商 `SETTINGS_H3_DATAGRAM` 与 QUIC DATAGRAM 且在路径上限内时使用原生数据报，否则使用可靠 DATAGRAM Capsule；成功 `write()` 不代表对端已收到（原生数据报不重传）。
- **畸形输入**：读取方不使用的 Capsule 类型被静默跳过；保留的 Capsule 超过上限、流在 Capsule 中途结束或 DATAGRAM 格式错误按畸形消息处理（RFC 9297 §3.3），只终止本隧道。
- **借用顺序**：适配器借用 `http_tunnel`，须先于路由处理器返回或客户端 `http_client_tunnel` 销毁而销毁；客户端适配器晚于拥有者存活即视为已关闭（操作抛 `std::logic_error`，`abort()` 无操作），已返回的 `http_capsule` / `http_datagram` 仍有效。`abort()` 唤醒挂起 I/O，销毁前须收束已启动操作。示例见 [../examples/realtime_tunnels.cpp](../examples/realtime_tunnels.cpp)。

#### 9.4.3 `struct http_tunnel_route_config final`

服务端隧道路由与 `request_stream::accept_tunnel()` 共用。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `idle_timeout_` | `std::optional<timeout_duration>` | `std::chrono::minutes(5)` | 连接扫描器测得连续这么久无隧道字节读写即中止传输；写入进行中不算空闲（由服务器写超时约束）；`nullopt` 关闭，设置值须为正 |
| `peer_transport_fin_timeout_` | `timeout_duration` | `std::chrono::seconds(5)` | 处理器返回后写出本端 FIN 并排空对端输入的时限；处理器自行半关闭后继续读取不受此时限约束 |
| `datagrams_` | `bool` | `{}`（`false`） | 为升级协议隧道声明 HTTP Datagram 语义：2xx 携带 `Capsule-Protocol: ?1`（RFC 9297 §3.4），处理器可用 `datagrams()`、`udp()`、`capsules()`；CONNECT-UDP 自动启用；普通 CONNECT 拒绝 |

`struct http_tunnel_input final`：隧道读通道的一份传输输入，由 [`duplex_byte_transport::read_datagram()`](#api-duplex-byte-transport-h) 交付。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `bytes_` | `std::string` | `{}` | 输入字节；数据报不含 HTTP/3 Quarter Stream ID，但保留协议自己的 Context ID |
| `datagram_` | `bool` | `{}`（`false`） | 是否为原生数据报（否则为可靠流字节） |

#### 9.4.4 `class http_tunnel final`

无公开构造。

| 声明 | 说明 |
| --- | --- |
| `http_tunnel(const http_tunnel&) = delete` | 禁止复制：唯一的隧道字节流，由会话或 `http_client_tunnel` 拥有并借出 |
| `http_tunnel& operator=(const http_tunnel&) = delete` | 禁止复制赋值：唯一的隧道字节流，由会话或 `http_client_tunnel` 拥有并借出 |
| `task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &` | 读取下一块；视图借用本隧道直到下一次读取启动；`nullopt` 为 EOF，从不返回空块；非正超时抛 `std::invalid_argument` |
| `task<std::optional<std::string_view>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不解码、不校验字符集，多字节字符可能跨块 |
| `task<void> write(outbound_bytes bytes, operation_options operation = {}) &` | 返回前拥有 `bytes`（精确 `std::string` 右值零拷贝移动） |
| `task<void> finish(operation_options operation = {}) &` | 半关闭发送方向；成功后幂等 |
| `void abort() & noexcept` | 中止隧道 |
| `http_capsule_stream capsules(http_capsule_options config = {}) &` | 独占借用为 Capsule 流 |
| `http_datagram_stream datagrams(http_capsule_options config = {}) &` | 独占借用为原始 HTTP Datagram 通道 |
| `http_datagram_stream udp(http_capsule_options config = {}) &` | 独占借用为 CONNECT-UDP 数据包通道 |

#### 9.4.5 `class http_capsule final`

拥有一个 Capsule 负载；存储在后续读取、流销毁与连接退役后仍有效（即使仍有未读输入）。须在所属 worker 退役前在该 worker 上销毁。

| 声明 | 说明 |
| --- | --- |
| `http_capsule(const http_capsule&) = delete` | 禁止复制：独立拥有负载存储，只能转移 |
| `http_capsule& operator=(const http_capsule&) = delete` | 禁止复制赋值：独立拥有负载存储，只能转移 |
| `http_capsule(http_capsule&& other) noexcept` | 移动构造 |
| `http_capsule& operator=(http_capsule&& other) noexcept` | 移动赋值 |
| `~http_capsule()` | 析构 |
| `std::uint64_t type() const noexcept` | Capsule 类型 |
| `std::span<const std::byte> bytes() const& noexcept` | 负载字节 |
| `std::span<const std::byte> bytes() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::string_view text() const& noexcept` | 负载字符视图 |
| `std::string_view text() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::string take_text() && noexcept` | 仅右值移出负载字符存储并清空源 |

#### 9.4.6 `class http_capsule_stream final`

RFC 9297 可靠 Capsule Protocol。只能经 `http_tunnel::capsules()` 创建。客户端隧道上的中断与失败抛 `http_client_error`（`std::system_error` 子类）。

| 声明 | 说明 |
| --- | --- |
| `http_capsule_stream(const http_capsule_stream&) = delete` | 禁止复制：独占借用隧道的读写通道 |
| `http_capsule_stream& operator=(const http_capsule_stream&) = delete` | 禁止复制赋值：独占借用隧道的读写通道 |
| `http_capsule_stream(http_capsule_stream&& other) noexcept` | 移动构造；仍借用同一隧道 |
| `http_capsule_stream& operator=(http_capsule_stream&& other) noexcept` | 移动赋值 |
| `~http_capsule_stream()` | 析构 |
| `task<std::optional<http_capsule>> read(operation_options operation = {}) &` | 读取下一个 Capsule；`nullopt` 为 EOF；未知类型也交付，由协议使用方忽略不理解的类型 |
| `task<void> write(std::uint64_t type, outbound_bytes payload, operation_options operation = {}) &` | 返回冷任务前接管已拥有的负载并前插帧头；容量足够时不另建拼接缓冲 |
| `task<void> finish(operation_options operation = {}) &` | 结束发送方向 |
| `void abort() & noexcept` | 中止流并唤醒挂起 I/O |

- **写入存储**：整帧直接移交传输；客户端超限帧由同一拥有型任务分片，每片独立持有发送存储。
- **分片期限**：全部片段共用同一绝对操作截止期，不按片刷新超时。

#### 9.4.7 `class http_datagram final`

拥有一个不透明 HTTP Datagram 负载，在后续读取、流与连接退役、客户端停机后仍有效；须在所属 worker 退役前销毁。

| 声明 | 说明 |
| --- | --- |
| `http_datagram(const http_datagram&) = delete` | 禁止复制：独立拥有负载存储，只能转移 |
| `http_datagram& operator=(const http_datagram&) = delete` | 禁止复制赋值：独立拥有负载存储，只能转移 |
| `http_datagram(http_datagram&&) noexcept = default` | 移动构造 |
| `http_datagram& operator=(http_datagram&&) noexcept = default` | 移动赋值 |
| `std::span<const std::byte> bytes() const& noexcept` | 负载字节（`udp()` 模式已剥离 Context ID 0） |
| `std::span<const std::byte> bytes() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::string_view text() const& noexcept` | 负载字符视图 |
| `std::string_view text() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

#### 9.4.8 `class http_datagram_stream final`

RFC 9297 数据报通道：可用时使用原生 QUIC DATAGRAM，否则回退可靠 DATAGRAM Capsule，读取同时接受两种表示；模式在创建时固定（`datagrams()` 或 `udp()`），其他 Capsule 类型被静默丢弃，畸形 DATAGRAM Capsule 只终止本隧道；任意 Capsule 流不能提升为本通道。空负载是数据，空 `optional` 是 EOF。`operation` 与借用规则同 `http_capsule_stream`。

| 声明 | 说明 |
| --- | --- |
| `http_datagram_stream(const http_datagram_stream&) = delete` | 禁止复制：独占借用隧道的读写通道 |
| `http_datagram_stream& operator=(const http_datagram_stream&) = delete` | 禁止复制赋值：独占借用隧道的读写通道 |
| `http_datagram_stream(http_datagram_stream&&) noexcept = default` | 移动构造 |
| `http_datagram_stream& operator=(http_datagram_stream&&) noexcept = default` | 移动赋值 |
| `task<std::optional<http_datagram>> read(operation_options operation = {}) &` | 读取下一个数据报 |
| `task<void> write(outbound_bytes payload, operation_options operation = {}) &` | 返回前拥有负载并发送 |
| `task<void> finish(operation_options operation = {}) &` | 结束发送方向 |
| `void abort() & noexcept` | 中止通道 |

<a id="api-duplex-byte-transport-h"></a>

### 9.5 `"ruvia/duplex_byte_transport.h"` —— 全双工字节传输契约

源码：[../ruvia-web/include/ruvia/duplex_byte_transport.h](../ruvia-web/include/ruvia/duplex_byte_transport.h)

#### 9.5.1 定位要点

- **会话的唯一 I/O 边界**：[`websocket_runtime`](#api-websocket-runtime-h) 与服务端 CONNECT 隧道只经 `duplex_byte_transport` 读写字节；服务端 HTTP/1.1 套接字、HTTP/2 / HTTP/3 流与客户端隧道都是它的适配器。
- **两种边界**：`traits().native_stream_` 为真时会话直接发起 Asio `async_read_some` 与 gather write（不分配包装协程帧），否则调用协程边界 `read_more()` / `write_bytes()`；调用未选中的边界或未声明的数据报边界即 `std::terminate()`。
- **接入方式**：`duplex_byte_transport` 为非虚 `final` 值句柄（内部以 `std::variant` 持有原生 Asio 或协程传输的指针与静态操作表，无虚派发）。Asio 流（如 `asio::ip::tcp::socket`、`asio::ssl::stream<asio::ip::tcp::socket>`）由 `native_duplex_byte_transport` 借用；满足 `task_duplex_transport` 的协程传输由 `task_duplex_byte_transport` 拥有；`duplex_byte_transport_adapter<T>` 按类型选择。两者均提供 `.transport() &` 与 `explicit operator duplex_byte_transport() &` 以生成借用适配器的 `duplex_byte_transport` 句柄。
- **并发**：会话同一时刻最多发起一个读取与一个写入，均在所属 worker 上。

#### 9.5.2 值类型

| 声明 | 说明 |
| --- | --- |
| `enum class duplex_abort_mode : std::uint8_t { normal, malformed_payload }` | 传输中止模式：`malformed_payload` 表示收到的隧道/Capsule 数据畸形（RFC 9297 §3.3），多路复用流以流错误代替普通重置 |
| [`enum class http_stream_end : std::uint8_t`](ruvia-http.md#api-http-multiplexed-stream-h) | 写入后是否结束发送方向（`keep_open` / `end_stream`：TCP FIN、TLS close_notify、HTTP/2 / HTTP/3 `END_STREAM`），定义于 `ruvia/http_multiplexed_stream.h` |
| `enum class duplex_write_borrow_policy : std::uint8_t { always, above_retained_threshold, never }` | WebSocket 未压缩负载的写出方式：原位聚合写出（`always`）、仅超过会话保留输出缓冲时原位写出（`above_retained_threshold`，TLS 流把小帧连同帧头加密为一条记录）、一律复制进协议输出缓冲（`never`） |
| `struct duplex_byte_transport_traits final` | `native_stream_`（`bool`，默认 `false`）选择原生边界；`write_borrow_policy_`（默认 `always`）；`supports_datagrams_`（`bool`，默认 `false`）表示 `read_datagram()` / `write_datagram()` 承载原生 HTTP/3 数据报 |
| `struct duplex_io_completion final` | 原生边界的非拥有 Asio 完成处理器：`void* state_`、`void (*complete_)(void*, std::error_code, std::size_t)`、`void operator()(std::error_code error, std::size_t bytes) const`；不分配包装帧，须恰好调用一次 |
| `struct duplex_read_check final` | 一次挂起读取的中断探针：`void* context_`、`void (*check_)(void*)`、`void operator()() const`；传输在经 `slot` 取消读取后与每次开始等待前调用，会话放弃该读取时抛出；默认值从不抛出 |

#### 9.5.3 `class duplex_byte_transport final`

非拥有轻量值句柄，由 `native_duplex_byte_transport::transport()` 或 `task_duplex_byte_transport::transport()`（及 `explicit` 左值转换）构造；底层适配器须长于持有该句柄的会话。

| 声明 | 说明 |
| --- | --- |
| `duplex_byte_transport_traits traits() const noexcept` | 构造时固定的边界特性 |
| `void start_read_some(std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) const` | 原生边界：向 `buffer` 发起一次绑定 `slot` 的 `async_read_some` |
| `void start_write_buffers(std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) const` | 原生边界：完整 gather 写出两段缓冲 |
| `task<bool> read_more(http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) const` | 协程边界：至少追加一个字节返回 `true`，输入结束返回 `false`，失败抛异常；`slot` 发出取消即结束等待并调用 `check`；`reservation` 非空时先计费再扩容 `buffer`（[`http_io_buffer`](ruvia-http.md#api-http-io-buffer-h)、[`inbound_buffer_reservation`](#api-inbound-buffer-h)） |
| `task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) const` | 协程边界：写完 `bytes`（借用至操作完成），`end` 为 `http_stream_end::end_stream` 时随后结束发送方向；传输错误以返回值报告 |
| `task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check check, asio::cancellation_slot slot) const` | 原生 HTTP/3 数据报读取，`nullopt` 为输入结束（`http_tunnel_input` 见 [`"ruvia/http_tunnel.h"`](#api-http-tunnel-h)） |
| `task<bool> write_datagram(std::string_view bytes) const` | 原生 HTTP/3 数据报写出 |
| `void abort(duplex_abort_mode mode = duplex_abort_mode::normal) const noexcept` | 唤醒在途 I/O 并关闭传输 |
| `void on_eof_before_close() const` | 输入在对端 WebSocket Close 之前结束时调用；可抛传输自有错误代替 `read()` 返回 `nullopt`；默认无操作 |

#### 9.5.4 概念与适配器

| 声明 | 说明 |
| --- | --- |
| `template <typename stream_type> concept asio_duplex_stream` | 具备 `get_executor()`，且 `lowest_layer()` 可 `cancel(std::error_code&)`、`shutdown(asio::socket_base::shutdown_both, std::error_code&)`、`close(std::error_code&)` 的 Asio 流 |
| `template <typename transport_type> concept task_duplex_transport` | 可移动构造；`write_bytes(std::string_view, http_stream_end)` 返回 `task<std::error_code>`；`abort()` 为 `noexcept`；`read_more(http_io_buffer&, duplex_read_check, asio::cancellation_slot, inbound_buffer_reservation*)` 或省略预留参数的同名函数返回 `task<bool>`。可选成员：`abort(duplex_abort_mode)`、`read_datagram()` / `write_datagram()`、`on_eof_before_close() const`、`static constexpr duplex_write_borrow_policy write_borrow_policy`（缺省 `always`） |
| `template <asio_duplex_stream stream_type> class native_duplex_byte_transport final` | 借用 Asio 流（须长于适配器与衍生句柄，不可复制或移动），无协程帧与协议状态：`explicit native_duplex_byte_transport(stream_type& stream RUVIA_LIFETIMEBOUND) noexcept`；带 `next_layer()` 的流静态取 `above_retained_threshold`（若底层流提供 `ktls_send()` 且运行期为 `true`，`transport()` 将其提升为 `always` 以消除负载复制），写出时优先调用底层 `async_write_all` 聚集发送；公开 `[[nodiscard]] static constexpr duplex_byte_transport_traits traits() noexcept`、`start_read_some(buffer, slot, completion)`、`start_write_buffers(buffers, completion)`、`abort(mode = normal) noexcept`（取消、双向关闭并关闭最底层套接字，不发 TLS `close_notify`），以及 `transport() & noexcept RUVIA_LIFETIMEBOUND` / `explicit operator duplex_byte_transport() & noexcept RUVIA_LIFETIMEBOUND` / `underlying() & noexcept RUVIA_LIFETIMEBOUND` |
| `template <task_duplex_transport transport_type> class task_duplex_byte_transport final` | 固定地址拥有协程传输并经静态操作表转发（不可复制或移动），不加包装帧：`explicit task_duplex_byte_transport(transport_type transport) noexcept(std::is_nothrow_move_constructible_v<transport_type>)`；公开 `[[nodiscard]] static constexpr duplex_byte_transport_traits traits() noexcept`、`read_more(buffer, check, slot, reservation)`、`write_bytes(bytes, end)`、`read_datagram(check, slot)` / `write_datagram(bytes)`（底层未实现时 `std::terminate()`）、`abort(mode = normal) noexcept`、`on_eof_before_close() const`，以及 `transport() & noexcept RUVIA_LIFETIMEBOUND` / `explicit operator duplex_byte_transport() & noexcept RUVIA_LIFETIMEBOUND` / `underlying() & noexcept RUVIA_LIFETIMEBOUND` |
| `template <typename stream_type> using duplex_byte_transport_adapter` | 满足 `asio_duplex_stream` 取 `native_duplex_byte_transport<stream_type>`，否则取 `task_duplex_byte_transport<stream_type>` |

<a id="api-websocket-runtime-h"></a>

### 9.6 `"ruvia/websocket_runtime.h"` —— 自带传输的 WebSocket 会话

源码：[../ruvia-web/include/ruvia/websocket_runtime.h](../ruvia-web/include/ruvia/websocket_runtime.h)

#### 9.6.1 定位要点

- **单一主链**：服务端路由、`accept_websocket()` 与 `http_client_websocket_request::connect()` 都在握手完成后经 `websocket_runtime` 建立会话；下游在自有传输上完成握手（如 [`"ruvia/websocket_handshake.h"`](ruvia-http.md#api-websocket-handshake-h)、[`"ruvia/websocket_client_handshake.h"`](ruvia-http.md#api-websocket-client-handshake-h)）后以同一会话驱动读写通道、控制帧、心跳与各超时。
- **宿主地址固定**：会话借用 [`duplex_byte_transport`](#api-duplex-byte-transport-h)，不可复制或移动；`open()` 交付的 [`websocket`](#api-websocket-h) 借用会话，`join()` 完成后其操作抛 `std::logic_error`、访问器返回 `none` 与 `0`。
- **异步收尾**：可先 `close()` 优雅关闭；`open()` 之后必须 `co_await join()` 再销毁会话，最后销毁传输。
- **活性计时**：心跳与各超时由会话自身的 worker 定时器驱动，自 `open()` 起运行，活动按传输读写完成计（服务端路由改由连接扫描器驱动，写入停滞归服务器写超时）。
- **传输结束**：关闭握手完成后 Asio 流仍归拥有者关闭（服务端先关闭 TCP，RFC 6455 §7.1.1）；协程传输由会话经 `write_bytes(..., http_stream_end::end_stream)` 结束发送方向。
- **worker 亲和**：会话不可复制、不可移动；构造（`worker.is_current()` 不成立时同步抛 `std::logic_error`）、`open()`（仅限调用一次）、`close()`、`join()`（返回前各自绑定内部 `capability_scope`）与销毁均须在构造时给定的 worker 上执行。

#### 9.6.2 使用指引

```cpp
// 握手已在 socket 上完成；pending 为握手读过头的帧字节。
ruvia::task<void> echo(asio::ip::tcp::socket& socket, std::string_view pending, ruvia::websocket_compression negotiated) {
    ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
    ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {
        .protocol_ = {.compression_ = negotiated},  // role_ 默认 server
        .initial_bytes_ = pending,
    });
    auto ws = session.open();
    std::exception_ptr failure;
    try {
        while (auto message = co_await ws.read()) {
            co_await ws.send_borrowed(*message);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await session.join();
    socket.close();
    if (failure) {
        std::rethrow_exception(failure);
    }
}
```

#### 9.6.3 `struct websocket_runtime_options final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `protocol_` | [`websocket_protocol_options`](ruvia-http.md#api-websocket-protocol-h) | `{}` | 角色、协商的 `permessage-deflate` 参数与消息上限；客户端未设 `mask_key_generator_` 时以 CSPRNG 掩码（RFC 6455 §5.3）；设置 `inbound_` 时替换 `receive_storage_` |
| `subprotocol_` | `std::string` | `{}` | 握手选中的子协议，未选中为空 |
| `lifecycle_` | `websocket_lifecycle_options` | `{}` | 与路由相同的校验与规范化（未设 Pong 时限取 Ping 间隔）；非法值抛 `std::invalid_argument` |
| `initial_bytes_` | `borrowed_text` | `{}` | 握手读过 HTTP 头部的帧字节；构造返回前复制 |
| `inbound_` | `inbound_buffer_account*` | `nullptr` | 帧读缓冲、分片重组与解压输出计入该账户；帧读缓冲超限抛 `std::bad_alloc`，分片重组或解压超限发送 Close `1009`；空指针不计费 |

#### 9.6.4 `class websocket_runtime final`

| 声明 | 说明 |
| --- | --- |
| `websocket_runtime(duplex_byte_transport transport, const worker_ref& worker, websocket_runtime_options options)` | 接收 `transport` 值句柄（底层适配器须长于会话）；不在 `worker` 上调用抛 `std::logic_error` 且不触碰传输，其他失败（如非法选项的 `std::invalid_argument`）先中止传输再抛出 |
| `websocket_runtime(const websocket_runtime&) = delete` | 禁止复制：在途 I/O 与交付的 `websocket` 借用会话地址 |
| `websocket_runtime& operator=(const websocket_runtime&) = delete` | 禁止复制赋值：同上 |
| `~websocket_runtime()` | 已 `open()` 的会话须先完成 `join()`；销毁时自动清理未启动的 `close()` / `join()` 冷任务（之后等待抛 `std::logic_error`），若在途未汇合析构则 `std::terminate()` |
| `websocket open() & RUVIA_LIFETIMEBOUND` | 交付借用本会话的 `websocket` 并启动活性计时；再次调用抛 `std::logic_error` |
| `task<void> close(websocket_close_options options = {}) & RUVIA_LIFETIMEBOUND` | 优雅关闭（冷任务绑定会话专属 `capability_scope`，`join()` 或销毁时失效未启动任务）：未发过 Close 且会话未结束时以 `options` 发送 Close，再在关闭握手时限内等待对端 Close；返回前拥有关闭原因；异常同 `websocket::close()`，`websocket` 输出操作进行中抛 `std::logic_error` |
| `task<void> join() & RUVIA_LIFETIMEBOUND` | 中止仍打开的会话的传输，等待全部 `websocket` 操作与心跳写出结束，随后重抛无人观察的心跳写出失败；已完成关闭握手的传输留给拥有者 |

---

<a id="web-static"></a>

## 10. 静态文件

本章覆盖不可变目录快照 `static_root_snapshot` 及其选项。单文件响应 `context::file()` 与目录响应 `context::static_file()` 的契约见 [`"ruvia/context.h"`](#api-context-h)；由应用托管并自动刷新的 `application::set_static_root()` 与 `static_root_publisher_config` 见 [`"ruvia/app.h"`](#api-app-h)。

<a id="api-static-root-h"></a>

### 10.1 `"ruvia/static_root.h"` —— 不可变目录索引与快照发布者

源码：[../ruvia-web/include/ruvia/static_root.h](../ruvia-web/include/ruvia/static_root.h)

#### 10.1.1 定位要点

- **一次建索引**：构造函数扫描根目录，为每个条目记录大小、`ETag`、`Last-Modified` 与身份（设备、inode、修改时间）；服务请求时查索引，不再访问目录。相对 URL 键在所有平台使用通用 UTF-8 形式，文件系统 I/O 使用原生路径。
- **独立根不刷新**：独立 `static_root_snapshot` 永不刷新、不压缩。目录变化后：被修改的文件打开时身份校验失败、该请求出错（不以旧大小发送新内容）；新增文件不在索引中，回 `404`；删除的文件打开失败、请求出错；索引构建中任何文件系统操作失败即整体失败。这些状态持续到构造新的 `static_root_snapshot`。
- **文档根刷新与独立发布者**：`application::set_static_root()` 与独立线程安全 `static_root_publisher` 共用 `static_root_publisher_config`（默认每秒刷新，`refresh_interval_ = std::nullopt` 时禁用周期轮询并经 `refresh_now()` 按需刷新，或经 `run_periodic_refresh()` 驱动定时刷新），挂载到独立 [`router::set_static_root()`](#api-router-h) 或直接在 `http_server` 回调中经 `snapshot()` 消费。重建失败时均保留上一份完整快照。
- **驻留文件**：不超过 `resident_max_bytes_` 的文件字节按索引顺序驻留内存，总量不超过 `resident_budget_bytes_`；驻留文件在下一次快照前按索引内容服务，即使磁盘已修改。
- **发送生命周期**：驻留文件及内存预压缩版本的完整响应只保活选中的不可变缓冲，不持有整个快照；部分范围仍复制切片。
- **安全默认**：默认拒绝点文件；`static_file()` 的相对路径含 `.` / `..` 段、空中间段、绝对路径或 NUL 一律 `403`。Linux 在保留的根目录句柄之下打开条目（`openat2` 的 `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS`，不支持时逐段 `O_NOFOLLOW`），不会服务根目录之外的文件；Windows 以卷序列号与 FileId 身份校验。
- **HTTP 语义**：内置 `ETag` / `Last-Modified` 条件请求（`304`）、`Range`（`206`，多范围为 `multipart/byteranges`）与目录索引（按 `index_file_` 查找，路径末尾分隔符不影响选择）。

#### 10.1.2 使用指引

```cpp
// 启动前构造，寿命覆盖所有使用它的请求
ruvia::static_root_snapshot assets("public/", {.cache_control_ = "public, max-age=3600"});

ruvia::task<ruvia::http_response> serve_asset(ruvia::buffered_context& c) {
    return c.static_file(assets, {.relative_path_ = c.request().param("*").value_or("")});
}
```

- **借用与快照固定**：`static_file()` 在返回冷任务前同步固定 `static_root_snapshot` 的内部不可变快照；传入临时根的重载已删除。
- **扩展名白名单**：`file_types_` 为 `kind::only` 时必须给出非空 `extensions_`（可带或不带前导 `.`，大小写不敏感）；`defaults` 与 `all` 时 `extensions_` 必须为空，否则构造抛 `std::invalid_argument`。
- **MIME 覆盖**：`mime_types_` 中扩展名大小写不敏感、可省略前导 `.`，重复扩展名抛 `std::invalid_argument`；未覆盖的扩展名按内置猜测，猜测结果为 `application/octet-stream` 时改用 `default_content_type_`。
- **公开隐藏路径**：仅为有意发布隐藏路径的根（如 ACME 的 `.well-known/`）设置 `dotfiles_ = static_dotfile_policy::serve`。
- 示例：[../examples/files_static.cpp](../examples/files_static.cpp)。

#### 10.1.3 `struct static_mime_type final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `extension_` | `borrowed_text` | `{}` | 文件扩展名（[`borrowed_text`](ruvia-http.md#api-borrowed-text-h)） |
| `content_type_` | `borrowed_text` | `{}` | 对应的 `Content-Type` |

#### 10.1.4 `struct static_file_type_policy final`

嵌套 `enum class kind : std::uint8_t`：

| 枚举值 | 说明 |
| --- | --- |
| `defaults` | 只服务内置默认扩展名集合 |
| `all` | 服务任意扩展名 |
| `only` | 只服务 `extensions_` 列出的扩展名 |

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `kind_` | `kind` | `kind::defaults` | 文件类型策略 |
| `extensions_` | `std::vector<std::string>` | `{}` | `only` 模式的白名单；其他模式必须为空 |

#### 10.1.5 策略枚举

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class static_range_request_policy : std::uint8_t` | `ignore`、`honor` | 是否处理 `Range` 请求 |
| `enum class static_response_validator_policy : std::uint8_t` | `omit`、`emit` | 是否输出 `ETag` / `Last-Modified` 验证器 |
| `enum class static_dotfile_policy : std::uint8_t` | `deny`、`serve` | 是否服务名称以 `.` 开头的文件与目录 |

#### 10.1.6 `struct static_root_options final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cache_control_` | `borrowed_text` | `{}` | 响应 `Cache-Control`；空不发送 |
| `index_file_` | `borrowed_text` | `"index.html"` | 目录索引文件名；空值禁用，拒绝 `.`、`..`、路径分隔符和 NUL |
| `default_content_type_` | `borrowed_text` | `"application/octet-stream"` | 无法识别扩展名时的类型 |
| `mime_types_` | `std::vector<static_mime_type>` | `{}` | 扩展名到类型的覆盖表 |
| `file_types_` | `static_file_type_policy` | `{}` | 允许的文件类型 |
| `range_requests_` | `static_range_request_policy` | `static_range_request_policy::honor` | Range 策略 |
| `response_validators_` | `static_response_validator_policy` | `static_response_validator_policy::emit` | 验证器策略 |
| `dotfiles_` | `static_dotfile_policy` | `static_dotfile_policy::deny` | 点文件策略；默认拒绝，避免暴露 `.env`、`.git/config`、`.htpasswd` |
| `resident_max_bytes_` | `std::optional<std::size_t>` | `std::size_t{64} * 1024` | 单文件驻留上限（默认 64 KiB）；`std::nullopt` 禁用驻留，`0` 或大于 `resident_budget_bytes_` 抛 `std::invalid_argument` |
| `resident_budget_bytes_` | `std::optional<std::size_t>` | `std::size_t{16} * 1024 * 1024` | 驻留总预算（按索引顺序，默认 16 MiB）；`std::nullopt` 禁用驻留，`0` 抛 `std::invalid_argument` |
| `spa_fallback_file_` | `std::optional<std::string>` | 空 | 相对于根目录的单页应用入口；未匹配的 GET/HEAD 导航路径在末段无扩展名且未被排除时回退到此文件 |
| `spa_fallback_exclude_prefixes_` | `std::vector<std::string>` | 空 | 与请求一样解码一次，按完整路径段排除；`/%61pi` 排除 `/api` 与 `/api/users`，不排除 `/apiary`。配置时拒绝非法转义、编码分隔符与无效路径 |

#### 10.1.7 `struct static_file_metadata final` 与 `class static_root_snapshot final`

`static_file_metadata`：索引条目的只读元数据快照，所有字符串视图借用所属 `static_root_snapshot`。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `content_type_` | `std::string_view` | `{}` | 解析后的 `Content-Type` |
| `cache_control_` | `std::string_view` | `{}` | 配置的 `Cache-Control`（空表示未配置） |
| `etag_` | `std::string_view` | `{}` | 预计算的强 `ETag`（未启用验证器时为空） |
| `last_modified_` | `std::string_view` | `{}` | 预计算的 `Last-Modified` |
| `size_` | `std::uint64_t` | `0` | 文件字节大小 |
| `directly_servable_` | `bool` | `true` | 当前 `file_types_` 与 `dotfiles_` 策略下是否允许直接对外服务 |

| 声明 | 说明 |
| --- | --- |
| `explicit static_root_snapshot(const std::filesystem::path& root, static_root_options options = {})` | 同步构建一次性索引；禁止在活跃 Worker 事件循环线程上调用（抛 `std::logic_error`，改用 `open_async`）；选项非法抛 `std::invalid_argument`，文件系统操作失败使构造失败 |
| `static task<static_root_snapshot> open_async(blocking_pool& pool, std::filesystem::path root, static_root_options options = {}, operation_options operation = {})`（删除 `blocking_pool&&` 重载）<br>`static task<static_root_snapshot> open_async(worker_ref worker, std::filesystem::path root, static_root_options options = {}, operation_options operation = {})`<br>`static task<static_root_snapshot> open_async(std::filesystem::path root, static_root_options options = {}, operation_options operation = {})` | 调用时校验配置并拥有化 `options`。配置非法或显式 `worker` 无效时同步抛 `std::invalid_argument`；不带 `worker` 的重载要求当前线程为活跃 Worker，否则同步抛 `std::logic_error`。显式池在调用时固定，不延长其寿命；投递时原池已退役，`co_await` 抛 `blocking_operation_rejected`（`pool_stopped`）。目录不存在（`std::invalid_argument`）或遍历失败（`std::filesystem::filesystem_error`）也在等待时抛出 |
| `~static_root_snapshot()` | 释放索引 |
| `static_root_snapshot(const static_root_snapshot&) = delete` / `operator=(const static_root_snapshot&) = delete` | 不可复制 |
| `static_root_snapshot(static_root_snapshot&&) noexcept` / `operator=(static_root_snapshot&&) noexcept` | 可移动；**移走后状态**：`valid() == false`、`path()` 返回空路径、`entry_count() == 0`、`find()` 与 `resolve()` 安全返回 `std::nullopt`，传给 `c.static_file(root, ...)` 同步抛 `std::logic_error`（移动前须确保无在途借用视图） |
| `bool valid() const noexcept` | 是否持有有效索引状态（移走后为 `false`） |
| `std::filesystem::path path() const` | 根目录路径 |
| `std::size_t entry_count() const noexcept` | 索引中的文件条目总数 |
| `std::optional<static_file_metadata> find(std::string_view relative_path) const& noexcept RUVIA_LIFETIMEBOUND` | 精确规范相对路径查找（如 `"assets/app.js"`），不触碰文件系统（`const&& = delete`） |
| `std::optional<static_file_metadata> resolve(std::string_view relative_path) const& RUVIA_LIFETIMEBOUND` | 规范化相对路径并解析目录索引文件（如 `""` 或 `"docs/"` 解析至 `index_file_`）；含前导 `/`、`.` / `..`、非法路径或未命中条目返回 `nullopt`（`const&& = delete`） |

#### 10.1.8 `struct static_root_publisher_config final` 与 `class static_root_publisher final`

独立于 `application()` 的可组合、线程安全 `static_root_snapshot` 快照发布者；与 `application::set_static_root()` 共用统一的 `static_root_publisher_config`（字段表见 [4.1.1](#api-app-h)）。拷贝共享同一发布者状态，可挂载到各 worker 的独立 [`router::set_static_root()`](#api-router-h) 或在 `http_server` 回调中通过 `snapshot()` 直接消费。`static_options_` 驻留上限默认单文件 64 KiB、总计 16 MiB（`std::nullopt` 禁用，`0` 抛 `std::invalid_argument`）；重建失败保持上一份完整快照并递增 `refresh_failures()`。

`class static_root_publisher final`：

| 声明 | 说明 |
| --- | --- |
| `explicit static_root_publisher(static_root_publisher_config config)` | 构建初始完整快照并初始化发布者状态；相对根路径以初次构建时的工作目录为基准，刷新仍重新解析该路径上的符号链接。拷贝/移动均 `noexcept = default`（拷贝共享同一底层状态） |
| `bool valid() const noexcept` | 是否持有有效发布者状态（**移走后状态**：`valid() == false`、`refresh_interval()` 返回 `std::nullopt`、`refresh_failures() == 0`、`generation() == 0`；调用 `path()`、`snapshot()`、`refresh_now(...)`、`run_periodic_refresh(...)` 一律同步抛 `std::logic_error("static_root_publisher is empty")`） |
| `std::filesystem::path path() const` | 根目录路径 |
| `std::optional<timeout_duration> refresh_interval() const noexcept` | 配置的刷新间隔（`std::nullopt` 表示禁用周期扫描） |
| `std::size_t refresh_failures() const noexcept` | 累计刷新失败次数 |
| `std::uint64_t generation() const noexcept` | 单调快照代际（从 1 开始）；仅在重建发布变更后的新快照时递增 |
| `std::shared_ptr<const static_root_snapshot> snapshot() const` | 获取当前已发布的不可变快照；任意线程安全 |
| `bool refresh_now()` | 在调用线程同步重建索引，若目录树有变化则原子发布新快照；发布新快照返回 `true`，无变化或失败返回 `false` |
| `task<bool> refresh_now(const worker_ref& worker, const stop_token& stop = {})` | 将重建卸载到 `worker` 的阻塞池执行，并在目录树变化时原子发布新快照 |
| `task<void> run_periodic_refresh(const worker_ref& worker, const stop_token& stop = {})` | 面向自管运行时的周期刷新协程；当 `refresh_interval()` 为 `std::nullopt` 时不布置定时器直接返回 |

---

<a id="web-client"></a>

## 11. 出站客户端

本章覆盖所有出站客户端共享的 TLS/TCP 传输配置、HTTP 客户端（配置、请求构建、响应、上传、隧道、WebSocket、Server Push、连接通告）与原始 TCP/TLS 客户端。应用内注册入口 `.install(ruvia::use_http_client(config))` 见 [`"ruvia/app.h"`](#api-app-h)，处理器内借用入口 `http_client()` / `http_client(alias)` 见 [`"ruvia/worker_services.h"`](#api-worker-services-h)。

<a id="api-client-transport-config-h"></a>

### 11.1 `"ruvia/client_transport_config.h"` —— 出站传输配置

源码：[../ruvia-web/include/ruvia/client_transport_config.h](../ruvia-web/include/ruvia/client_transport_config.h)

#### 11.1.1 定位要点

- **共享形状**：HTTP、原始 TCP、Redis 与数据库客户端都用这两个结构配置 TLS 与 TCP 套接字策略。
- **TLS 总是认证对端**：默认 TLS 1.2 及以上，可经 `minimum_version_` 要求 TLS 1.3；TLS 1.2 只提供 ECDHE + AEAD 套件，所有版本拒绝重协商。
- **身份校验（RFC 9525）**：DNS 名匹配 DNS-ID，IP 字面量匹配 IP SAN，从不使用主题 Common Name，DNS 通配符只覆盖完整的最左标签。
- **异步准备**：HTTP、原始 TCP、Redis 与数据库的构造／注册只拥有配置并做纯校验，不读取凭据。凭据文件、默认 CA 与 TLS 上下文在 `connect()`、HTTP 首次请求或显式异步注册准备时经绑定的 `blocking_pool` 读取、解析及物化；缺池或拒绝传播失败，不回退到 worker 同步执行。准备计入同一次绝对预算与取消范围；调用方已启动的不可抢占工作必须先 join，再拒绝过期／已取消结果的发布，因此取消返回可能晚于截止期。
- **TCP 策略**：已启用的策略无法应用时建连失败。
- **信任快照**：HTTP、TCP 与 Redis 成功准备后共享／复用不可变凭据与默认 CA 快照，握手不再延迟读取 hash 目录；系统 CA 更新只在新建或重新准备配置后生效。TLS 会话的 `SSL_new` 在异步 prepare 完成后执行。数据库驱动的原生启动边界见 [ruvia-db `"ruvia/db_executor.h"`](ruvia-db.md#api-db-executor-h)。
- **共享准入**：HTTP、TCP 与 Redis 的同一 TLS 配置只保留一次在途解析；已就绪结果不再进入阻塞池。
- **等待取消**：只等待共享结果的调用方可独立取消或超时，不终止其他调用方的准备。
- `tls_version`、`tls_identity_config`、`max_outgoing_tls_records` 见 [`"ruvia/tls_config.h"`](#api-tls-config-h)。

#### 11.1.2 类型目录

`enum class client_tls_mode : std::uint8_t`：

| 枚举值 | 说明 |
| --- | --- |
| `verify_identity` | TLS 并验证对端身份 |
| `insecure_skip_verify` | 仅 HTTP 客户端可显式跳过服务端身份验证，不能用于 `receive_origins_` 或学习 Alt-Svc。SQL、Redis 拒绝该模式 |
| `disabled` | 明文 |

`struct client_tls_config final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `mode_` | `client_tls_mode` | `client_tls_mode::verify_identity` | TLS 模式 |
| `minimum_version_` | `tls_version` | `tls_version::tls_1_2` | 最低 TLS 版本；QUIC 另外要求 TLS 1.3，不会降低此值 |
| `ca_file_` | `std::optional<std::filesystem::path>` | `{}` | 认证服务器的 CA 包文件路径；与 `ca_pem_` 同时非空抛 `std::invalid_argument`；两者均空时使用系统或驱动信任库 |
| `ca_pem_` | `std::string` | `{}` | 内存 CA 包 PEM 文本（供 HTTP、原始 TCP、Redis 等 OpenSSL 客户端使用；原生数据库驱动只接受 `ca_file_` 并拒绝非空 `ca_pem_`） |
| `identity_` | `std::optional<tls_identity_config>` | `{}` | 双向 TLS 时本端出示的证书（OpenSSL 客户端同时支持文件路径与内存 PEM） |
| `server_name_` | `std::optional<std::string>` | `{}` | SNI 与校验名（IP 字面量或 ASCII DNS 名）；`nullopt` 用配置的主机；IP 字面量匹配 IP SAN |
| `max_outgoing_records_` | `std::uint64_t` | `max_outgoing_tls_records` | 出站 TLS 记录数上限，取值 `1..max_outgoing_tls_records`；也适用于数据库连接 |
| `ktls_` | `bool` | `true` | Linux 出站 TCP TLS 连接机会性启用内核 `SOL_TLS`（内核/套件不支持或非 Linux 平台自动回退用户态 OpenSSL；`false` 显式关闭；计入客户端 TLS 配置指纹） |

`enum class tcp_no_delay_policy : std::uint8_t` / `enum class tcp_keep_alive_policy : std::uint8_t`：

| 枚举值 | 说明 |
| --- | --- |
| `system_default` | 保留系统默认 |
| `enable` | 启用 `TCP_NODELAY` / TCP keep-alive |

`struct client_tcp_config final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `no_delay_` | `tcp_no_delay_policy` | `tcp_no_delay_policy::enable` | Nagle 策略 |
| `keep_alive_` | `tcp_keep_alive_policy` | `tcp_keep_alive_policy::enable` | keep-alive 策略 |

| 声明 | 说明 |
| --- | --- |
| `inline void validate_client_tcp_config(const client_tcp_config& config)` | 校验 `no_delay_` 与 `keep_alive_` 枚举值合法性；非法底层枚举值同步抛 `std::invalid_argument` |

<a id="api-http-client-types-h"></a>

### 11.2 `"ruvia/http_client_types.h"` —— HTTP 客户端配置与值类型

源码：[../ruvia-web/include/ruvia/http_client_types.h](../ruvia-web/include/ruvia/http_client_types.h)

#### 11.2.1 定位要点

- **alias 隔离**：每个 `http_client_config` 是一个具名 origin，独立拥有传输、TLS、Cookie 与连接上限；`http_client_worker_config` 由同一拥有者（或应用 worker）的全部 alias 共享，两级上限取更紧者。
- **按需建连**：连接按路由（拨号 host、拨号端口、TLS server name、ALPN 报价）按需创建，首个请求前不存在任何连接；Host / `:authority` 不入复用键。
- **拨号与身份分离**：`base_url_` 决定逻辑 origin、默认 SNI 与证书校验名；`dial_host_` / `dial_port_` 只改物理拨号；请求可经 `http_client_request_options` 逐请求覆盖。
- **无固定源站的出口 alias**：`base_url_` 只写 scheme（`"https://"` / `"http://"`）时每个请求必须给 `authority_`，构造期要求 `address_validator_`，并拒绝 Cookie 配置与 `tls_.server_name_`。
- **错误模型**：协议与连接池失败为 `http_client_errc`；超时与取消统一报告为 `std::errc::timed_out` / `std::errc::operation_canceled`（`generic_category`），一个 `std::system_error` 处理器即可覆盖服务端与客户端。
- **跨 target 类型**：`timeout_duration`（[core](ruvia-core.md#api-timeout-duration-h)）、`ip_address` / `ip_endpoint` / `port_number`（[ruvia-http](ruvia-http.md#api-ip-address-h)）、`http_content_length`（[ruvia-http](ruvia-http.md#api-http-content-length-h)）、`http_client_request_expectation` 与 `http_request_field_source`（[ruvia-http](ruvia-http.md#api-http-request-head-view-h)）、`http_origin_view`（[ruvia-http](ruvia-http.md#api-http-authority-h)）、`default_max_buffered_body_bytes`（[ruvia-http](ruvia-http.md#api-http-protocol-h)）。

#### 11.2.2 使用指引

```cpp
ruvia::app().install(ruvia::use_http_client({
    .alias_ = "api",
    .base_url_ = "https://api.example.com",
    .request_timeout_ = std::chrono::seconds(10),
}));
```

- **注册与清除**：`use_http_client(http_client_config)` 和 `clear_http_clients()` 返回 `http_client_installer`，用于 `application`、`test_app` 或独立 `worker_capability_catalog` 的 `install()`。前者按别名注册或替换，后者只清空 HTTP 注册。配置借用的字符串须保持有效至 `install()` 返回。
- **期限分层**：`acquire_timeout_` 只限制连接或流的准入等待，不截断新连接的 DNS、TCP/QUIC 拨号与 TLS 握手。建连用 `connect_timeout_`，写出用 `write_timeout_`，读取无活动用 `read_timeout_`；各阶段都受 `request_timeout_` 整体约束。`http_client_phase_timeouts` 逐请求收紧相应上限，`operation_options::timeout_` 收紧整体期限；不改变宿主取消。禁用配置上限须在 origin 配置中显式设为 `nullopt`。
- **多路复用准入**：HTTP/2、HTTP/3 等待对端开放流槽时，准入超时只结束等待中的请求，不关闭同一连接上已在工作的流。
- **慢速上传**：最终响应头到达前，请求内容的写出进展同样重启读无活动预算。HTTP/2、HTTP/3 按当前流的写入进展续期，其他流的收发不能延长本流的写入期限。
- **隧道空闲**：已接受的 CONNECT / Upgrade 隧道不再受 `read_timeout_` 约束，改用 `http_client_tunnel_config::idle_timeout_`。
- **SSRF 策略**：`address_validator_` 校验每个实际数值候选（含替代服务端点），被拒的候选不会拨号；与重定向 origin 策略分开配置。
- **DNS 刷新**：`dns_refresh_interval_` 每周期只重新解析仍有存活连接的拨号域名（IP 字面量不查询），地址集合变化时退役不再包含的地址上的连接。
- **重试判断**：`http_client_error::request_written() == false` 保证尚未向传输提交本请求字节；没有协议保证时非幂等请求不得自动重试。HTTP/3 合法重发时，重新建连和流准入共用新的获取预算，仍受整次请求的原截止期约束。

#### 11.2.3 版本、Cookie 与超时收紧

`struct http_client_versions final`：请求可用的 HTTP 版本集合，至少一个且须已编译进库（否则 `std::invalid_argument`）。https：TCP 连接的 TLS ALPN 报价 `http1_` / `http2_`；只有 `http3_` 时直连 QUIC；`http3_` 与 TCP 版本并存时，跟随同一路由已认证响应通告的 Alt-Svc `h3` 升级；无 `http3_` 时 Alt-Svc 从不升级请求。http：`http1_` 用 HTTP/1.1，只有 `http2_` 为 prior-knowledge h2c，`http3_` 需要 https。

- **替代服务**：响应通告的 `ma` 扣除响应的当前年龄（RFC 7838 §3.1）。使用通告的端点时，请求携带该端点的 `Alt-Used`，不改变原始 `:authority`，也不覆盖调用方提供的 `Alt-Used`。HTTP/3 直连不自动添加该字段。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `http1_` | `bool` | `true` | HTTP/1.1 |
| `http2_` | `bool` | 定义 `RUVIA_ENABLE_HTTP2` 时 `true`，否则 `false` | HTTP/2 |
| `http3_` | `bool` | `false` | HTTP/3（需 `RUVIA_ENABLE_HTTP3` 编译支持） |

| 声明 | 说明 |
| --- | --- |
| `friend constexpr bool operator==(const http_client_versions&, const http_client_versions&) noexcept = default` | 逐字段比较 |

`enum class http_client_received_cookie_policy : std::uint8_t`：

| 枚举值 | 说明 |
| --- | --- |
| `ignore` | 忽略响应 `Set-Cookie` |
| `retain_and_send` | 保存到 alias 的 Cookie jar 并在后续请求发送 |

`struct http_client_phase_timeouts final`：各字段为可选正时长，未设继承 origin；已设只收紧对应上限（如 `{.read_ = std::chrono::milliseconds(100)}`），非正值抛 `std::invalid_argument`。不能逐请求禁用配置阶段期限。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `connect_` | `std::optional<timeout_duration>` | `std::nullopt` | 继承或收紧 `connect_timeout_` |
| `read_` | `std::optional<timeout_duration>` | `std::nullopt` | 继承或收紧 `read_timeout_` |
| `write_` | `std::optional<timeout_duration>` | `std::nullopt` | 继承或收紧 `write_timeout_` |
| `acquire_` | `std::optional<timeout_duration>` | `std::nullopt` | 继承或收紧 `acquire_timeout_` |

#### 11.2.4 回调别名

| 声明 | 说明 |
| --- | --- |
| `using http_client_informational_callback = move_only_function<task<void>(http_status_code, const http_header_block&, stop_token)>` | **回调三要素**：由单次请求选项独占持有；在所属 Worker 事件循环线程上按线序每收到一个 `1xx` 中间响应（升级成功消耗的 `101` 除外）协程调用一次，重定向各跳共享同一回调直至最终响应头到达；字段借用至回调完成，异常使交换失败，总截止期不因回调暂停。回调挂起时取消或超时，即使已收到最终响应头也不交付该响应 |
| `using http_client_address_validator = move_only_function<bool(const ip_address&, port_number) const>` | **回调三要素**：经 `http_client_config::address_validator_` 的 `std::shared_ptr` 跨连接池共享持有；在所属 Worker 事件循环线程上对每次 DNS 解析结果与字面量拨号候选在建连前同步持续调用（多 Worker 共享同一目标时须线程安全） |
| `using http_client_redirect_observer = move_only_function<bool(const http_client_redirect_hop&)>` | **回调三要素**：由单次请求独占持有；在所属 Worker 事件循环线程上于每跳跟随前同步调用一次，返回 `false` 停止跟随并返回当前重定向响应 |
| `using http_client_async_redirect_observer = move_only_function<task<bool>(const http_client_redirect_hop&, stop_token)>` | 异步重定向观察，持有者、Worker 线程上下文与每跳单次调用语义同上 |

#### 11.2.5 `struct http_client_request_options final`

只可移动（拥有 1xx 回调）。经 `configure()` 整体替换。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `decode_content_` | `std::optional<bool>` | 值初始化（`nullopt`） | `nullopt` 继承 origin；`false` 保留编码字节与原字段的原样流 |
| `field_source_` | `http_request_field_source` | `http_request_field_source::generated` | `forwarded` 使用接收/转发语义，不套用自生成字段的发送方限制；分帧与歧义校验不放松 |
| `fresh_connection_` | `bool` | `false` | 使用独立物理连接，不借用也不归还业务复用池（仍计入 `max_open_`） |
| `allow_replay_` | `bool` | `true` | 复用连接在收到任何响应字节前失败时，允许在新连接上重试符合条件的幂等请求。代理或 Webhook 不允许自动重发时设为 `false` |
| `timeouts_` | `http_client_phase_timeouts` | 默认构造 | 只收紧 origin 的阶段超时上限 |
| `informational_` | `http_client_informational_callback` | 空 | 1xx 回调 |
| `authority_` | `std::optional<std::string>` | 空 | 逻辑 Host / `:authority`（`host[:port]`，无 userinfo）；不同于 alias authority 时不使用 Cookie jar，跨 origin 重定向丢弃全部覆盖；Alt-Svc 按实际路由记录 |
| `dial_host_` | `std::optional<std::string>` | 空 | 物理拨号主机；域名只在新建连接时解析并经 `address_validator_` |
| `dial_port_` | `std::optional<port_number>` | 空 | 物理拨号端口 |
| `server_name_` | `std::optional<std::string>` | 空 | TLS SNI 与证书校验名，默认取有效 authority 的 host（IP 字面量不发 SNI，按 IP SAN 校验）；HTTP/2/3 连接上发送其他 authority 时由调用方保证证书覆盖它（RFC 9113 §9.1.1、RFC 9114 §3.3） |
| `versions_` | `std::optional<http_client_versions>` | 空 | 替换 alias 的 `versions_`，属于连接键 |

未设字段继承 alias；scheme 始终来自 alias 的 `base_url_`。

#### 11.2.6 响应分帧与连接信息

`enum class http_client_response_framing : std::uint8_t`：

| 枚举值 | 说明 |
| --- | --- |
| `none` | 无正文 |
| `fixed_length` | HTTP/1 `Content-Length` 定长 |
| `chunked` | HTTP/1 `chunked` |
| `close_delimited` | HTTP/1 以关闭连接界定 |
| `stream` | HTTP/2 / HTTP/3 流分帧 |
| `tunnel` | 已建立的 CONNECT 隧道 |
| `protocol_upgrade` | HTTP/1.1 `101` 协议升级 |

`struct http_client_connection_info final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `id_` | `std::uint64_t` | `{}` | 物理连接身份（非槽位）；重新拨号产生新 id，旧 id 不能关闭新连接 |
| `remote_` | `ip_endpoint` | `{}` | 对端（服务器）地址与端口 |
| `reused_` | `bool` | `false` | 是否复用连接 |
| `connect_duration_` | `std::chrono::steady_clock::duration` | `{}` | 建连耗时 |
| `tls_duration_` | `std::chrono::steady_clock::duration` | `{}` | TLS 握手耗时 |
| `ktls_send_` | `bool` | `false` | 该物理连接的出站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文、QUIC、未启用或回退用户态时为 `false`） |
| `ktls_recv_` | `bool` | `false` | 该物理连接的入站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文、QUIC、未启用或回退用户态时为 `false`） |

#### 11.2.7 `class http_client_redirect_hop final`

跟随重定向前传给 `on_redirect` 的逐跳观察。`source_target()` / `target()` 是不含片段的线上请求目标；`source_url()` / `target_url()` 保留 URL 片段，`Location` 未指定片段时继承上一跳，显式 `#` 以空片段替换（RFC 9110 §10.2.2）。对象不可复制或移动；借用视图只在同步或异步回调完成前有效，需保留时在回调内复制。

| 声明 | 说明 |
| --- | --- |
| `http_client_redirect_hop(const http_client_redirect_hop&) = delete` / `operator=(const http_client_redirect_hop&) = delete` | 不可复制或移动 |
| `[[nodiscard]] constexpr std::size_t hop_index() const noexcept` | 跳序号 |
| `[[nodiscard]] http_origin_view source_origin() const& noexcept RUVIA_LIFETIMEBOUND` | 借用源 origin（`const&& = delete`） |
| `[[nodiscard]] constexpr std::string_view source_target() const& noexcept RUVIA_LIFETIMEBOUND` | 借用源请求目标（`const&& = delete`） |
| `[[nodiscard]] constexpr std::string_view source_url() const& noexcept RUVIA_LIFETIMEBOUND` | 借用源 URL（`const&& = delete`） |
| `[[nodiscard]] const http_client_connection_info& connection_info() const& noexcept RUVIA_LIFETIMEBOUND` | 借用承载重定向响应的连接信息（`const&& = delete`） |
| `[[nodiscard]] constexpr http_status_code status() const noexcept` | 重定向状态码 |
| `[[nodiscard]] constexpr std::string_view location() const& noexcept RUVIA_LIFETIMEBOUND` | 借用原始 `Location` 字段（`const&& = delete`） |
| `[[nodiscard]] http_origin_view target_origin() const& noexcept RUVIA_LIFETIMEBOUND` | 借用目标 origin（`const&& = delete`） |
| `[[nodiscard]] constexpr std::string_view target() const& noexcept RUVIA_LIFETIMEBOUND` | 借用目标请求目标（`const&& = delete`） |
| `[[nodiscard]] constexpr std::string_view target_url() const& noexcept RUVIA_LIFETIMEBOUND` | 借用目标 URL（`const&& = delete`） |
| `[[nodiscard]] constexpr bool cross_origin() const noexcept` | 是否跨 origin |

#### 11.2.8 `struct http_client_endpoint_address final`

`dns_snapshot()` / `update_dns()` 使用的数值地址。

| 声明 / 字段 | 默认值 | 说明 |
| --- | --- | --- |
| `http_client_endpoint_address() noexcept = default` | — | 默认构造 |
| `constexpr http_client_endpoint_address(ip_address ip, port_number port) noexcept` | — | 由数值地址构造 |
| `http_client_endpoint_address(std::string_view ip, port_number port)` | — | 解析 IP 字面量；非法抛 `std::invalid_argument` |
| `ip_address ip_` | `{}` | 地址 |
| `port_number port_` | `{}` | 端口 |

#### 11.2.9 扩展与预算配置

`struct http_client_advertisement_config final`：连接通告只是可选观察，不改变注册的 origin、连接合并、TLS 身份或缓存策略。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `receive_origins_` | `bool` | `false` | 接收 HTTP/2、HTTP/3 `ORIGIN` 帧 |
| `receive_alternative_services_` | `bool` | `false` | 接收 HTTP/2 `ALTSVC` 帧 |
| `max_queued_advertisements_` | `std::size_t` | `32` | 排队通告上限，超出计入 `dropped_advertisements_` |
| `max_retained_bytes_` | `std::size_t` | `64 * 1024` | 保留字节上限，含调用方轮询后仍持有的观察 |

`struct http_client_push_config final`（HTTP/2 Server Push）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `enabled_` | `bool` | `false` | 是否接受推送 |
| `max_queued_pushes_` | `std::size_t` | `16` | 排队推送上限 |
| `max_concurrent_pushes_` | `std::size_t` | `16` | 并发推送上限 |
| `timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 推送超时 |

`struct http_client_upload_config final`（`upload()` 参数）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `content_length_` | `std::optional<http_content_length>` | `{}` | 已知长度必须恰好写满；HTTP/1 Trailer 需要 `chunked`，无 Trailer 时 HTTP/1 收尾使用定长线面存储 |
| `expectation_` | `http_client_request_expectation` | `http_client_request_expectation::none` | 是否发送 `Expect: 100-continue` |
| `max_chunk_bytes_` | `std::size_t` | `64 * 1024` | 单次 `write()` 的块上限；更大的源须拆成顺序写入 |
| `continue_timeout_` | `timeout_duration` | `std::chrono::seconds(1)` | 等待 `100 Continue` 的时限 |

`struct http_client_tunnel_config final`（`open()` / `upgrade()` 参数，CONNECT、CONNECT-UDP 与 HTTP/1.1 Upgrade 共用）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `max_chunk_bytes_` | `std::size_t` | `64 * 1024` | 单次传输写入上限，独立于 Capsule 负载上限 |
| `idle_timeout_` | `std::optional<timeout_duration>` | `{}` | 接受后任一方向无字节达此时长即以 timeout 关闭（非空时须为正值，否则抛 `std::invalid_argument`）；`read_timeout_` 不再适用；`nullopt` 仅受 `request_timeout_` 约束 |

`struct http_client_result_budget_config final`：约束收集响应正文时可保留的字节——独立客户端按拥有者计，应用内按一个业务 worker 的全部 alias 计。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `max_retained_bytes_` | `std::size_t` | `std::size_t{64} * 1024 * 1024` | 同时持有的 `bytes()`、`json<T>()` 结果的正文总字节数上限（按收集到的未读正文计量，自动解码时按解码后的大小计量，不估算模型堆内存）。 |
| `max_in_flight_bytes_` | `std::size_t` | `std::size_t{64} * 1024 * 1024` | worker 本地共享的在途响应预算；含元数据、压缩输入、各层保留的中间缓冲和解码输出。解码缓冲扩容时，新旧两块同时占用预算 |

`struct http_client_worker_config final`：由独立 `http_client` 的全部 alias（或一个应用 worker）共享；alias 的 `connection_limits_` 仍适用，取更紧者。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `result_budget_` | `http_client_result_budget_config` | `{}` | 结果预算 |
| `max_idle_http1_` | `std::size_t` | `256` | 全部 alias 合计保留的空闲 HTTP/1 连接，超出关闭任一 alias 最久未用者 |
| `max_idle_multiplexed_` | `std::size_t` | `256` | 无流的 HTTP/2、HTTP/3 连接合计上限 |
| `max_concurrent_dns_refreshes_` | `std::size_t` | `8` | 同时进行的后台 DNS 刷新；无空位的周期顺延 |

`struct http_client_http3_config final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `max_concurrent_streams_` | `std::size_t` | `100` | 每连接并发流 |
| `max_alt_svc_entries_` | `std::size_t` | `16` | 跨路由 Alt-Svc 缓存容量。单批通告超出容量时优先保留靠前候选；跨路由最久未用先淘汰。重新通告时移动旧记录并保留失败退避。过期与退避均使用单调时钟，超出时钟范围时饱和到最大时间点 |
| `enable_early_data_` | `bool` | `false` | 启用 0-RTT；只对无正文、非上传、非隧道的 `GET` / `HEAD` / `OPTIONS` / `TRACE` 提前发送，被拒或 `425` 时握手后最多重发一次 |
| `max_datagram_bytes_` | `std::size_t` | `1350` | 数据报大小上限 |
| `max_stream_output_bytes_` | `std::size_t` | `256 * 1024` | 每流待确认输出上限 |

`struct http_client_connection_limits final`：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `max_open_` | `std::optional<std::size_t>` | `std::size_t{256}` | 全部路由与协议的物理连接（含拨号中与空闲）；到达上限时关闭最久未用的空闲连接，否则在 `acquire_timeout_` 内等待；显式 `std::nullopt` 专表无上限 |
| `max_idle_http1_` | `std::size_t` | `64` | 跨路由保留的空闲 HTTP/1 连接，超出立即关闭最久未用者 |
| `max_idle_multiplexed_` | `std::size_t` | `64` | 无流的 HTTP/2、HTTP/3 连接 |

#### 11.2.10 `struct http_client_config final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | alias 名 |
| `base_url_` | `borrowed_text` | `{}` | origin（scheme://host[:port]）；只写 scheme 时为无固定源站的出口 alias |
| `dial_host_` | `std::optional<borrowed_text>` | 空 | 仅覆盖物理拨号主机 |
| `dial_port_` | `std::optional<port_number>` | 空 | 仅覆盖物理拨号端口 |
| `address_validator_` | `std::shared_ptr<const http_client_address_validator>` | 空 | 数值候选校验器；配置可复制并被多个 worker 共享，因此共享同一目标 |
| `dns_refresh_interval_` | `std::optional<timeout_duration>` | 空 | 后台 DNS 刷新周期 |
| `decode_content_` | `bool` | `true` | 自动解码 `Content-Encoding` |
| `connection_limits_` | `http_client_connection_limits` | `{}` | 连接上限 |
| `max_concurrent_http2_streams_per_connection_` | `std::size_t` | `100` | 每 HTTP/2 连接并发流 |
| `max_buffered_requests_` | `std::size_t` | `1024` | 等待连接的请求上限 |
| `max_cookies_` | `std::size_t` | `256` | Cookie jar 条目上限 |
| `max_cookie_bytes_` | `std::size_t` | `std::size_t{32} * 1024` | Cookie jar 字节上限 |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 每次准入后开始的建连时限；`nullopt` 时只受请求总期限和逐请求 `connect_` 约束 |
| `write_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(15)` | 每次传输写入的时限；普通 HTTP/1 请求头与即时正文共享一次写入 |
| `read_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(15)` | 响应读取无活动时限，每次收到字节重启；最终响应头前发送请求内容也重启；等待调用方消费缓冲正文时不算无活动；WebSocket 仅约束握手响应，不约束已建立会话等待下一条消息 |
| `request_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 一次交换的总期限（准入、建连、请求传输、响应头与完整正文，含等待慢消费者）；到期以 timeout 失败并丢弃连接；操作自身超时只能收紧它；已接受 WebSocket 无隐式总寿命 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(2)` | 等待连接或流准入的时限，不含建连与握手；`request_timeout_` 为 `nullopt` 时也生效 |
| `idle_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(90)` | 池化 HTTP/1 连接或无流 HTTP/2 连接空闲这么久即关闭；空闲 HTTP/1 直接等待 socket 就绪，对端结束或发送字节即关闭 |
| `http2_ping_interval_` | `std::optional<timeout_duration>` | 空 | HTTP/2 无输入达此间隔发 PING，再过一个间隔仍无输入以 timeout 失败；`nullopt` 不发 PING |
| `max_response_bytes_` | `std::size_t` | `default_max_buffered_body_bytes` | 响应缓冲正文上限 |
| `max_decompression_ratio_` | `std::size_t` | `100` | 流式 `Content-Encoding`（gzip/deflate/br/zstd）解压炸弹比率上限；解码输出超过 1 MiB 后按级增量校验 |
| `max_decompressed_response_bytes_` | `std::size_t` | `std::size_t{64} * 1024 * 1024` | 单个响应增量解压后的最大总字节数上限 |
| `versions_` | `http_client_versions` | `{}` | alias 请求默认版本 |
| `advertisements_` | `http_client_advertisement_config` | `{}` | 连接通告观察 |
| `push_` | `http_client_push_config` | `{}` | Server Push |
| `http3_` | `http_client_http3_config` | `{}` | HTTP/3 参数 |
| `tls_` | `client_tls_config` | `{}` | https 使用；`client_tls_mode::disabled` 被拒绝（改用 http） |
| `tcp_` | `client_tcp_config` | `{}` | TCP 套接字策略 |
| `received_cookies_` | `http_client_received_cookie_policy` | `http_client_received_cookie_policy::ignore` | 响应 Cookie 策略 |
| `request_target_policy_` | `http_request_target_policy` | `http_request_target_policy::strict_rfc3986` | 出站请求目标语法校验策略（[`"ruvia/http_uri.h"`](ruvia-http.md#api-http-uri-h)） |
| `user_agent_` | `borrowed_text` | `"Ruvia"` | 请求或握手未带 `User-Agent` 时发送；调用方字段替换它，空值不发送；须为合法字段值 |
| `cookies_` | `std::vector<http_header>` | 空 | 预置拥有型 Cookie，与保留 Cookie 同样存储：从不随 TRACE（RFC 9110 §9.3.8）或到其他 authority 的隧道（RFC 6265 §5.4）发送；同名后者替换前者；受 `max_cookies_` / `max_cookie_bytes_` 约束；调用方显式 `Cookie` 字段独立合并 |

#### 11.2.11 错误类型

`classify_http_client_exception(const std::exception_ptr& error) noexcept` 将可识别的客户端异常归类为 `std::optional<http_client_failure>`。空异常或无关异常返回 `std::nullopt`。

`enum class http_client_errc : std::uint8_t`（`std::is_error_code_enum<ruvia::http_client_errc>` 特化为 `std::true_type`，可隐式构造 `std::error_code`）：

| 枚举值 | 值 | 说明 |
| --- | --- | --- |
| `not_configured` | `1` | alias 未配置 |
| `invalid_request` | `2` | 请求非法 |
| `resolve_failed` | `3` | DNS 解析失败 |
| `connect_failed` | `4` | 建连失败 |
| `tls_failed` | `5` | TLS 失败 |
| `protocol_unavailable` | `6` | 所选版本集合或对端协议能力不满足请求（如 HTTP/2 或 HTTP/3 对端未启用扩展 CONNECT 且没有其他可用版本） |
| `io_error` | `7` | 传输 I/O 错误 |
| `protocol_error` | `8` | 协议错误（含畸形 `Content-Encoding`） |
| `response_too_large` | `9` | 响应超过上限 |
| `queue_full` | `10` | 等待队列满 |
| `closing` | `11` | 客户端或连接正在关闭 |
| `result_budget_exceeded` | `12` | 结果预算耗尽 |
| `handshake_rejected` | `13` | WebSocket 握手被拒，`status()` 给出拒绝状态 |
| `message_too_large` | `14` | 消息超过上限 |
| `websocket_eof_before_close` | `15` | WebSocket 客户端会话的对端未发送 Close 帧即结束传输（抛出时机见 [9.3.2](#api-websocket-h)）；按错误码识别，不匹配异常文本 |
| `invalid_json` | `16` | 响应正文无法解析或校验为目标 JSON 模型 |

| 声明 | 说明 |
| --- | --- |
| `const std::error_category& http_client_category() noexcept` | 错误类别 |
| `inline std::error_code make_error_code(http_client_errc value) noexcept` | ADL 入口，构造 `{value, http_client_category()}` |

`class http_client_failure final`：`tl::expected<T, http_client_failure>` 客户端操作（`send`、`upload`、`upgrade`、`open`、`response`、`write`、`finish`、`bytes`、`json`、`read`、`read_text`、`pipe_to`、`verify_complete`、`reprioritize`、`migrate`、`refresh_dns`、`resolve_dns`、WebSocket `connect`）返回的非抛出值错误（内部按值持有 `std::optional<http_client_connection_info>`，零额外堆共享指针分配）；`code()` 为 `http_client_errc` 或 `std::errc::timed_out` / `operation_canceled`。本地前置条件违约（已失效句柄、跨 Worker 亲和、移后空态、并发单车道违约及非法参数）继续同步抛 `std::logic_error` / `std::invalid_argument`。

| 声明 | 说明 |
| --- | --- |
| `http_client_failure(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0, std::vector<validation_issue> issues = {})` | 公开构造；`connection` 非空时按值拷贝为内部 `std::optional<http_client_connection_info>` 快照（拷贝构造/赋值 `= default`，移动构造/赋值 `noexcept = default`） |
| `std::error_code code() const noexcept` | 错误码 |
| `std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND` | 错误描述（`const&& = delete`） |
| `std::optional<http_status_code> status() const noexcept` | 相关 HTTP 状态（如 `handshake_rejected`） |
| `const http_client_connection_info* connection_info() const& noexcept RUVIA_LIFETIMEBOUND` | 已建立连接的失败快照；未建连为空（`const&& = delete`） |
| `bool request_written() const noexcept` | 同 `http_client_error::request_written()` |
| `std::size_t redirect_hops() const noexcept` / `bool followed_redirect() const noexcept` | 已完成的重定向跳数 |
| `const std::vector<validation_issue>& issues() const& noexcept RUVIA_LIFETIMEBOUND` | JSON 绑定/校验失败诊断（`const&& = delete`） |
| `static http_client_failure from_error(const http_client_error& error)` | 从异常形态转换 |

`class http_client_error final : public std::system_error`：`code()` 为 `http_client_errc`，或中断时为 `std::errc::timed_out` / `std::errc::operation_canceled`（用于双向长会话 `http_tunnel` 与客户端 `websocket` `read()` / `close()` 等与服务端对称的异常路径）。

| 声明 | 说明 |
| --- | --- |
| `http_client_error(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0)` | 构造；连接信息按值拷贝为内联 `std::optional<http_client_connection_info>` 快照 |
| `http_client_error(const http_client_error&) noexcept = default`<br>`http_client_error(http_client_error&&) noexcept = default`<br>`http_client_error& operator=(const http_client_error&) noexcept = default`<br>`http_client_error& operator=(http_client_error&&) noexcept = default` | `noexcept` 复制与移动（内联值语义连接快照） |
| `std::optional<http_status_code> status() const noexcept` | 相关 HTTP 状态（如 `handshake_rejected`） |
| `const http_client_connection_info* connection_info() const& noexcept RUVIA_LIFETIMEBOUND` | 已建立连接的失败保留快照；拨号尚未建连时为空（`const&& = delete`） |
| `bool request_written() const noexcept` | `false` 保证尚未向传输提交任何字节（排队、拨号、TLS 阶段）；`true` 表示可能已有字节到达对端，超时与取消同样保留；HTTP/2 REFUSED_STREAM / GOAWAY 与 HTTP/3 request_unprocessed 只保证未处理，不抹去写出进度 |
| `std::size_t redirect_hops() const noexcept` | 失败前已完成的重定向跳数 |
| `bool followed_redirect() const noexcept` | `redirect_hops() != 0` |

#### 11.2.12 `struct http_client_stats final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `buffered_requests_` | `std::size_t` | `0` | 等待连接的请求（`max_open_` 槽位、协商中的同路由连接、HTTP/2/3 流容量或 HTTP/1 串行交换），受 `max_buffered_requests_` 约束 |
| `in_flight_requests_` | `std::size_t` | `0` | 连接正在承载的请求 |
| `completed_requests_` | `std::size_t` | `0` | 已完成请求 |
| `failed_requests_` | `std::size_t` | `0` | 失败请求 |
| `plaintext_bytes_sent_` | `std::size_t` | `0` | 在 HTTP/隧道边界完成的明文应用字节（含 I/O 错误时已完成的前缀与 HTTP 分帧、隧道负载；不含 TLS 开销与解码膨胀） |
| `plaintext_bytes_received_` | `std::size_t` | `0` | 同上，接收方向 |
| `idle_connections_with_pending_input_` | `std::size_t` | `0` | 空闲期间收到传输字节或缓冲 TLS 记录而退役的 HTTP/1 连接 |
| `open_connections_` | `std::size_t` | `0` | 全部路由与协议的连接对象（拨号中、使用中、空闲或关闭但仍有请求在收束） |
| `idle_connections_` | `std::size_t` | `0` | 交换之间的 HTTP/1 连接与无流的 HTTP/2/3 连接 |
| `dns_refreshes_` | `std::size_t` | `0` | 已启动的后台 DNS 刷新查询 |
| `dropped_advertisements_` | `std::size_t` | `0` | 因队列或字节上限丢弃的通告 |
| `received_pushes_` | `std::size_t` | `0` | 收到的推送 |
| `rejected_pushes_` | `std::size_t` | `0` | 拒绝的推送 |

<a id="api-http-client-h"></a>

### 11.3 `"ruvia/http_client.h"` —— HTTP 客户端、请求与响应

源码：[../ruvia-web/include/ruvia/http_client.h](../ruvia-web/include/ruvia/http_client.h)

#### 11.3.1 定位要点

- **两种拥有者**：独立 `http_client(event_loop_ref, ...)` 可直接用于其他项目，不要求 `application`、路由或 `context`；应用内用 `.install(ruvia::use_http_client(config))` 注册，处理器经 `c.http_client()` / `c.http_client(alias)` 借用，独立拥有者经 `executor()` / `executor(alias)` 借用。两者都返回 `http_executor` 句柄。
- **句柄作用域**：请求中的 `http_executor` 受请求作用域约束，不能跨请求保存；`with_options(operation_options)` 附加用户取消与更紧期限，但不能替换请求宿主取消。
- **单次消费构建器**：`http_client_request`、`http_client_tunnel_request`、`http_client_websocket_request` 的终结方法为 `&&` 限定，设置方法保持值类别，具名构建器须用 `std::move(builder).send()` 等右值形式消费。首部操作提供 `.set_header(name, value)`（替换首条同名字段并擦除后续全部大小写不敏感重复行）、`.append_header(name, value)` 与 `.append_headers(argument_list<http_header_view>)`。构建器在返回冷任务前拥有全部输入。允许重定向时，各跳共享超出字符串内联容量的不可变缓冲正文；丢弃正文时也移除 `Last-Modified` 等正文相关首部（RFC 9110 §15.4），在途驱动仍持有自己的正文份额。
- **请求认证**：`.basic_auth(username, password)` 和 `.bearer_auth(token)` 设置 `Authorization` 请求头。使用验证对端身份的 HTTPS 连接传输凭据。
- **终结动词**：`send()` 一次 HTTP 交换；`upload()` 流式上传交换；`proxy_to()` 双向流式转发；`upgrade()` 建立 HTTP/1.1 Upgrade 隧道；`open()` 建立 `CONNECT` / `CONNECT-UDP` 隧道；`connect()` 建立客户端 WebSocket。
- **线性正文**：`bytes()`、`json<T>()`、`body()` 消费同一条线性正文流，不缓存可重读副本；收集同时受 `max_bytes`、alias `max_response_bytes_` 与 worker 结果预算约束。
- **逐次操作期限**：出站流式与会话 I/O 的末参数为 `operation_options operation = {}`（见 [core](ruvia-core.md#api-operation-options-h)），从操作启动起计时，非正超时在调用处抛 `std::invalid_argument`；请求自身期限与宿主取消仍约束整个交换。
- **就绪读取**：单次明文读取的已就绪完成在等待器挂起前消费，不额外排队；未就绪读取仍在所属 worker 上恢复，TLS 组合读取保持异步驱动。
- **失败阶段**：后续正文失败不撤销已校验的终态头，正文接口保留并返回原失败（`http_client_failure`）；信息回调与必需内容解码失败仍阻断头交付。
- **重连筛选**：已连接或仍有 HTTP/1 操作的槽位不做 HTTP/2 存活查询；其余槽位继续校验会话与流占用，路由隔离与空闲复用顺序不变。
- **worker 亲和**：响应、隧道、推送与通告是 worker 亲和的独立拥有对象，可在客户端停机后存活，但须在所属 `event_loop_ref` 退役前销毁。
- **按需包含模型 JSON 头**：`"ruvia/http_client.h"` 仅包含轻量 `"ruvia/validation_issue.h"`（不包含 `"ruvia/json_value.h"` 或 `"ruvia/model_json.h"`）；调用 `http_client_request::json(value)` 或 `http_client_response::json<T>()` 时，按目标类型包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 [`"ruvia/json_value.h"`](#api-json-value-h)。

#### 11.3.2 使用指引

```cpp
auto client = c.http_client("api");
auto sent = co_await client.get("/users")
    .query("name", "Ada Lovelace")
    .set_header("Accept", "application/json")
    .send();
if (!sent || !sent->ok()) {
    co_return c.text("upstream failed", {.status_ = ruvia::http_status::bad_gateway});
}
auto body = co_await sent->bytes();
if (!body) {
    co_return c.text("upstream read failed", {.status_ = ruvia::http_status::bad_gateway});
}
co_return c.text(std::move(*body).take_text());
```

| 入口 | 超时或取消时 |
| --- | --- |
| 正文 `read()` / `read_text()`、`bytes()` / `json<T>()` | 只结束本次等待，返回 `http_client_failure`（`timed_out` / `operation_canceled`）；已缓冲正文与读通道保留 |
| 隧道 `read()` / `read_text()` | 只结束本次等待，抛 `http_client_error`（`errc::timed_out` / `operation_canceled`） |
| `http_client_exchange::response()`、`http_client_push::response()` | 只结束本次等待响应头，之后可再次调用 |
| 上传 `write()` / `finish()`（返回 `http_client_failure`），隧道 `write()` / `finish()`（抛 `http_client_error`） | 中止该交换或隧道（已写出部分无法撤回）；启动前已停止则不排队任何内容 |
| `body().pipe_to(*writer)`、`pipe_to(c)` / `pipe_to(stream)` | 约束整次转发，返回 `http_client_failure`。全文转发已提交头后中止下游；仅转发正文时，若只是本次等待上游被中断且上游仍可读，可续传，若下游写入被中断则中止下游 |

- **重定向**：默认最多 5 跳，只跟随同一 origin 或当前拥有者已注册的其他 origin，未知 origin 或 HTTPS → HTTP 降级返回原响应。`OPTIONS *` 的相对 `Location` 以 origin 根路径解析（RFC 9112 §3.3）。`on_redirect` 可在每一跳观察并停止；后续跳的期限与首跳共用同一绝对截止期。
- **跨源选池**：按 scheme、URI 主机和有效端口匹配固定 origin；IPv6 按地址比较，主机名忽略 ASCII 大小写，未保留字符的百分号编码与原字符等价。多个 alias 匹配时，HTTPS 优先沿用当前 TLS 配置，再按注册先后选择；原地替换保留顺序，删除后重新注册排在末尾。
- **全文转发**：`response.pipe_to(c)` 与 `response.pipe_to(request_stream)` 共用提交、正文消费与结束主链；转发状态、端到端字段、未读正文与 Trailer，移除逐跳与 `Connection` 命名字段。
- **双向代理**：`co_await c.http_client().post("/upload").proxy_to(c)` 在同一 Worker 上并发上传下游剩余正文、按全文转发规则回送上游最终响应。不自动复制请求头和请求 Trailer；方法、目标、允许转发的字段由构建器指定，不可同时设置缓冲正文。共享调用方、请求宿主和下游的取消信号与最早期限。上游响应提前结束会停止剩余上传，返回前回收子任务并释放读取通道。提交前失败可另选响应，提交后失败中断下游，不追加错误页。见 [网关示例](../examples/http_client.cpp)。
- **透明中继**：完整 `pipe_to()` 拒绝转发已启用自动解码且带 `Cache-Control: no-transform` 的上游正文（RFC 9110 §7.7），在提交下游前抛 `std::logic_error`，即使已取出响应头亦然。为原样转发，在上游请求设置 `decode_content_ = false`；普通客户端读取仍按配置解码。
- **转发校验元数据**：`pipe_to()` 按实际发出的内容与选定表示处理头、尾字段和 `Trailer` 声明。解码时丢弃原摘要并弱化强 `ETag`；调用方已消费部分或全部正文时丢弃原正文和表示的摘要及 `ETag`。把上游正文响应转发给 HEAD 时仅移除不再适用的正文摘要；把上游 HEAD 转发成空正文时，不把原表示的摘要或 `ETag` 用于空正文（RFC 9110 §8.8.3.3、RFC 9530 §§2–3）。
- **转发准入**：元数据在冷任务启动后、目标输出通道内从本响应当前的 `headers()` 准备，不留存冷任务构造时的响应头引用；目标已提交时抛 `std::logic_error`。
- **范围转发**：上游 `206` 的正文已读走任意字节时，完整 `pipe_to()` 在提交前抛 `std::logic_error`，不沿用已失效的范围元数据（RFC 9110 §15.3.7）。应用可通过仅转发正文的入口，自行选择适用的状态与元数据。
- **`Connection` 字段非法或超限**：上游 `Connection` 提名字段集不为 `http_connection_fields_status::valid`（状态与上限见 [ruvia-http 8.3.3](ruvia-http.md#api-http-proxy-forwarding-h)）时以 `http_client_failure`（`code()` 为 `http_client_errc::protocol_error`）报告。准备转发头时检出：目标头未改动、仍未提交；正文结束、有 Trailer 需要转发时检出：已提交下游被中止，不发送结束与 Trailer。
- **转发长度**：冷任务启动时按累计成功消费量重建未读 `Content-Length`，覆盖目标原有分帧字段；仅当上游字段中仍有未被 `Connection` 提名的 `Content-Length`、没有 `Transfer-Encoding` 且分帧为 `fixed_length` / `none` / `stream` 时才写出，否则由目标按流式分帧；解码后不沿用原始线面长度；上游 HEAD 转成普通正文响应时长度为零，HEAD / 304 的表示长度元数据仍按无正文规则处理。
- **`take_headers()` 之后转发**：字段数组已移出，`pipe_to(c)` / `pipe_to(request_stream)` 只转发状态、未读正文与 Trailer：不转发任何上游字段，也不再按上游 `Content-Length` 重建长度（即使 `content_length()` 仍返回解析值；仅上游 HEAD 的零长度规则仍适用），Trailer 只按固定逐跳名单过滤（已无 `Connection` 提名可用）。
- **转发 Trailer**：重新声明允许转发的尾部字段；`Connection` 提名的字段不出现在声明或尾部。HTTP/1.1 在长度未知、声明或收到 Trailer、或多路复用上游尚可能产生尾部字段时使用 `chunked`；HTTP/1.0 省略可选 Trailer。
- **仅转发正文**：先设置目标元数据并 `commit()`，仅在 `writer` 非空时调用 `body().pipe_to(*writer)`；此入口不提交或结束目标。分块在下游接受后才推进消费，写出失败不预先丢弃未消费正文。
- **上游正文截断**：即使处理器收到 `pipe_to()` 返回的错误后正常返回，已提交的下游也不会被正常结束。HTTP/1 关闭连接，不发送终止块；HTTP/2、HTTP/3 重置该流，不影响其他流。提交前的转发错误不妨碍处理器另选响应。
- **SSE 上游**：把 `body().read()` 的分块交给 `sse_parser`（见 [`"ruvia/http_server_sent_events.h"`](ruvia-http.md#api-http-server-sent-events-h)）。
- **通用 Upgrade**：`request.upgrade()` 总在 HTTP/1.1 上进行（复用 HTTP/1.1 空闲连接或新建只报价 `http/1.1` 的连接），只校验 HTTP 切换协定并交付 101 之后的原始字节；非 101 保留为普通 HTTP 响应。普通 `send()` 不接受意外的 101。
- **放弃上传**：`exchange.body().abandon()` 只停止发送；HTTP/1 读完响应后关闭连接，HTTP/2 / HTTP/3 只结束发送方向。据 `writable()` 停止泵送正文。
- **WebSocket 客户端**：协议选择以请求的有效 `versions_` 为准。HTTP/2 和 HTTP/3 只有在对端通告 `SETTINGS_ENABLE_CONNECT_PROTOCOL=1` 后才发送扩展 CONNECT（[RFC 8441 §3](https://www.rfc-editor.org/rfc/rfc8441.html#section-3)、[RFC 9220 §3](https://www.rfc-editor.org/rfc/rfc9220.html#section-3)）。收到的 SETTINGS 中该项缺失或为 `0` 时：
  - HTTP/3 改按原路由允许的 TCP 版本协商，不将 Alt-Svc 标记为失效；HTTP/2 则改用另一条 HTTP/1.1 连接进行 Upgrade。没有允许的后续版本时返回 `protocol_unavailable`，`request_written()` 为 `false`。
  - 重新选路只发生在提交握手前，沿用原 TLS 校验和握手截止期，不改变其他请求的协议偏好。已发出的握手遭拒不会换协议重发；`handshake_rejected` 时 `status()` 为拒绝状态。会话契约见 [`"ruvia/websocket.h"`](#api-websocket-h)。
- **独立拥有者收尾**：结束前 `co_await owner.shutdown()`，并在事件循环退役前收束所有已启动任务、销毁响应。
- 示例：[../examples/http_client.cpp](../examples/http_client.cpp)、[../examples/realtime_tunnels.cpp](../examples/realtime_tunnels.cpp)。

#### 11.3.3 `class http_client final`

绑定一个 Ruvia `event_loop_ref`（[core](ruvia-core.md#api-event-loop-ref-h)）的出站 origin 集合，可在所属 worker 动态更新；构造不创建线程，`send()` 按需建连。

| 声明 | 说明 |
| --- | --- |
| `http_client(event_loop_ref loop, const http_client_config& config, const http_client_worker_config& worker = {})` | 单 origin；配置在构造返回前拥有化 |
| `http_client(event_loop_ref loop, argument_list<http_client_config> configs, const http_client_worker_config& worker = {})` | 多 alias 集合 |
| `~http_client()` | 析构 |
| `http_client(const http_client&) = delete` | 禁止复制：句柄与操作借用其地址与开放生命周期 |
| `http_client& operator=(const http_client&) = delete` | 禁止复制赋值：句柄与操作借用其地址与开放生命周期 |
| `http_client(http_client&&) = delete` | 禁止移动：句柄与操作借用其地址与开放生命周期 |
| `http_client& operator=(http_client&&) = delete` | 禁止移动赋值：已绑定的状态与借用不能被替换 |
| `http_executor executor() const& RUVIA_LIFETIMEBOUND` | 选择唯一配置，或集合中的 `"default"` |
| `http_executor executor() const&& = delete` | 禁止在临时对象上调用：返回的对象借用本对象，临时对象销毁后失效——临时客户端会立即析构并开始停机，只有左值客户端能创建句柄 |
| `http_executor executor(std::string_view alias) const& RUVIA_LIFETIMEBOUND` | 按 alias 选择 |
| `http_executor executor(std::string_view) const&& = delete` | 禁止在临时对象上调用：返回的对象借用本对象，临时对象销毁后失效 |
| `task<void> upsert(const http_client_config& config, operation_options options = {}) &` | worker 本地发布：调用时拥有配置，`co_await` 时在 `blocking_pool` 准备 TLS 后原子替换（TLS 默认 CA 物化同样需要池；纯明文且无其他准备工作时不需要）；取消或准备失败不改变既有 alias；已启动不可抢占准备须 join 后才返回取消；旧池取消并 join，最后一个旧句柄/冷操作释放后回收；其他 alias 不变 |
| `bool remove(std::string_view alias) &` | 撤销 alias，返回是否存在 |
| `void request_stop() & noexcept` | 幂等、任意线程可调用，只请求立即停机 |
| `task<void> shutdown() &` | 取消并 join 全部准备、退休任务、客户端生产者与发送操作，再在绑定循环上退役传输借用；响应正文消费者不归它管 |
| `const worker_ref& worker() const& noexcept` | 所属 worker |
| `const worker_ref& worker() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

#### 11.3.4 `class http_executor final`

携带的 `operation_options` 默认空令牌。

- **作用域失效、前置异常与 `tl::expected`**：① `http_executor` 可复制但不可跨请求留存；宿主 `capability_scope` 收尾后其操作（含查询和创建请求构建器）同步抛 `std::logic_error`。跨 Worker 调用、无固定 origin 时调用无参 `refresh_dns()` / `resolve_dns()` / `update_dns()` 也属于逻辑错误。② 请求构建器可先创建再通过 `configure()` 设置 `authority_`；`configure()` 同步拒绝语法非法的 `authority_` / `dial_host_` / `server_name_` 或非正阶段时限（`std::invalid_argument`）。非正操作时限或非法 `CONNECT` / `CONNECT-UDP` 头也属于本地参数异常。无固定 origin 的请求未设置 `authority_`，则在启动 `send()` 返回的冷任务、为本次请求解析路由时抛 `std::invalid_argument`，不返回值错误；依赖所选路由的配置（如给 `http` 设置 `server_name_` 或仅启用 H3）也在路由解析时检查。③ 非法 HTTP 方法/目标/普通请求头语法（`invalid_request`）、池关闭（`closing`）、队列/连接满、DNS/TCP/TLS/超时/取消/对端协议错误/响应超限以 `tl::unexpected<http_client_failure>` 值返回。

| 声明 | 说明 |
| --- | --- |
| `http_executor(const http_executor& other) noexcept` | 复制句柄 |
| `http_executor& operator=(const http_executor&) = delete` | 禁止复制赋值：句柄注册在宿主作用域上，只能复制构造出新句柄，不能改绑已有句柄 |
| `http_executor with_options(operation_options options) const` | 派生句柄：提供的令牌替换用户取消，超时只能收紧；累积用 `linked_operation_options`；请求宿主取消独立且不可替换 |
| `http_client_request request(std::string_view method, std::string_view path) const` | 任意方法请求构建器 |
| `http_client_request get(std::string_view path) const` | `GET` |
| `http_client_request post(std::string_view path) const` | `POST` |
| `http_client_request put(std::string_view path) const` | `PUT` |
| `http_client_request patch(std::string_view path) const` | `PATCH` |
| `http_client_request delete_(std::string_view path) const` | `DELETE` |
| `http_client_request head(std::string_view path) const` | `HEAD` |
| `http_client_request options(std::string_view path) const` | `OPTIONS` |
| `http_client_tunnel_request connect(std::string_view authority) const` | CONNECT 隧道构建器 |
| `http_client_tunnel_request connect_udp(std::string_view path) const` | CONNECT-UDP（RFC 9298）构建器 |
| `http_client_websocket_request websocket(std::string_view path) const` | WebSocket 构建器 |
| `task<tl::expected<void, http_client_failure>> migrate(ip_address local_address, std::optional<port_number> port = std::nullopt) const` | 只迁移已认证的 HTTP/3 会话，不重连、不重放；取消与操作/建连期限中更紧者覆盖握手确认、CID 可用与路径验证 |
| `http_client_stats stats() const` | 统计快照 |
| `std::vector<http_client_endpoint_address> dns_snapshot() const` | 自有数值地址快照 |
| `void update_dns(argument_list<http_client_endpoint_address> addresses) const` | 同步校验并发布外部地址快照；出口 alias 抛 `std::logic_error` |
| `task<tl::expected<void, http_client_failure>> refresh_dns() const` | 主动解析拨号名并淘汰地址已变的连接；已失效句柄或出口 alias 同步抛 `std::logic_error` |
| `task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(operation_options options = {}) const` | 非破坏性解析 alias 拨号主机，返回排序去重的地址，不退役现有连接或 WebSocket |
| `task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(std::string_view host, operation_options options = {}) const` | 同上，解析指定主机（空/非法主机名同步抛 `std::invalid_argument`） |
| `bool close_connection(std::uint64_t id) const` | 按物理连接 id 关闭（旧 id 不命中新连接）；共享多路复用连接上的流一并终止 |
| `std::optional<http_client_advertisement> next_advertisement() const` | 取下一条连接通告 |
| `std::optional<http_client_push> next_push() const` | 取下一个已接受的推送 |
| `std::string_view host() const& RUVIA_LIFETIMEBOUND` | origin 主机 |
| `std::string_view host() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `port_number port() const` | origin 强类型端口 |
| `http_scheme scheme() const` | origin scheme（[ruvia-http](ruvia-http.md#api-http-message-h)） |
| `http_origin_view origin() const& RUVIA_LIFETIMEBOUND` | origin 视图 |
| `http_origin_view origin() const&& = delete` | 禁止在临时对象上调用：返回的对象借用本对象，临时对象销毁后失效 |

#### 11.3.5 `class http_client_request final`

设置方法的 `&` 版本返回 `http_client_request&`，`&&` 版本返回 `http_client_request&&`（`std::move` 自身），值类别保持。

| 声明 | 说明 |
| --- | --- |
| `http_client_request(const http_client_request&) = delete` | 禁止复制：构建器拥有请求输入且只能被消费一次 |
| `http_client_request& operator=(const http_client_request&) = delete` | 禁止复制赋值：构建器拥有请求输入且只能被消费一次 |
| `http_client_request(http_client_request&&) noexcept = default` | 移动构造 |
| `http_client_request& operator=(http_client_request&&) = delete` | 禁止移动赋值：构建器拥有请求输入且只能被消费一次 |
| `http_client_request& set_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 替换首条同名字段并擦除后续全部大小写不敏感同名重复行；若不存在则追加 |
| `http_client_request& append_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 追加单条字段（保留同名重复行） |
| `http_client_request& append_headers(argument_list<http_header_view> fields) & RUVIA_LIFETIMEBOUND` / `&&` | 复制并按输入顺序追加所有字段，包括同名字段 |
| `http_client_request& query(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 追加查询参数 |
| `http_client_request& cookie(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 校验 RFC 6265 Cookie 名称/值语法后向唯一 `Cookie` 请求头追加 `"name=value"`（非法 token/cookie-octet 同步抛 `std::invalid_argument`） |
| `http_client_request& body(outbound_bytes bytes) & RUVIA_LIFETIMEBOUND` / `&&` | 设置拥有型正文（精确 `std::string` 右值零拷贝） |
| `http_client_request& form(outbound_bytes url_encoded) & RUVIA_LIFETIMEBOUND` / `&&`<br>`template <typename value_type> requires(!std::convertible_to<const value_type&, outbound_bytes> && form_serializable<value_type>) http_client_request& form(const value_type& value) & RUVIA_LIFETIMEBOUND` / `&&` | 设置原始或由 `RUVIA_MODEL` 序列化的 `application/x-www-form-urlencoded` 正文（模型版需按需包含 [`"ruvia/model_form.h"`](#api-model-form-h)）并设置 `Content-Type` |
| `http_client_request& configure(http_client_request_options options) & RUVIA_LIFETIMEBOUND` / `&&` | 整体替换每请求选项，含 1xx 回调 |
| `http_client_request& on_redirect(http_client_redirect_observer observer) & RUVIA_LIFETIMEBOUND` / `&&` | 每跳（同源与跨源）跟随前回调，返回 `false` 停止并返回重定向响应 |
| `http_client_request& on_redirect(http_client_async_redirect_observer observer) & RUVIA_LIFETIMEBOUND` / `&&` | 异步版本 |
| `template <json_serializable value_type> http_client_request& json(const value_type& value) & RUVIA_LIFETIMEBOUND` / `&&` | 序列化满足 `json_serializable` 的模型、数组、JSON 值或实体为 `application/json` 正文并调用 `set_header("Content-Type", "application/json")`（见 [`"ruvia/model_json.h"`](#api-model-json-h)） |
| `http_client_request& redirects(std::size_t maximum) & RUVIA_LIFETIMEBOUND` / `&&` | 最大重定向次数（默认 5） |
| `task<tl::expected<http_client_response, http_client_failure>> send() &&` | 一次交换（传输与协议错误通过 `http_client_failure` 返回）；仅右值消费，具名构建器须写 `std::move(builder).send()` |
| `task<tl::expected<http_client_exchange, http_client_failure>> upload(http_client_upload_config config = {}) &&` | 流式上传交换（仅右值消费） |
| `task<tl::expected<void, http_client_failure>> proxy_to(stream_context& downstream, http_client_upload_config config = {}, operation_options operation = {}) &&` | 双向代理，遵循 `upload()` 的配置校验。上游错误及超时、取消通过 `http_client_failure` 返回；下游断连等驱动异常继续传播 |
| `task<tl::expected<void, http_client_failure>> proxy_to(request_stream& downstream, http_client_upload_config config = {}, operation_options operation = {}) &&` | 同上；隧道请求抛 `std::logic_error` |
| `task<tl::expected<http_client_tunnel_result, http_client_failure>> upgrade(http_client_tunnel_config config = {}) &&` | 带 `Connection: Upgrade` / `Upgrade` 的 HTTP/1.1 升级为字节隧道（仅右值消费）；非 101 保留为普通响应；`config.idle_timeout_` 非正值同步抛 `std::invalid_argument` |

#### 11.3.6 `class http_client_tunnel_request final`

由 `connect(authority)` 或 `connect_udp(path)` 构建；设置方法同样保持值类别。

| 声明 | 说明 |
| --- | --- |
| `http_client_tunnel_request(const http_client_tunnel_request&) = delete` / `operator=(const http_client_tunnel_request&) = delete` | 禁止复制：构建器拥有请求输入且只能被消费一次 |
| `http_client_tunnel_request(http_client_tunnel_request&&) noexcept = default` / `operator=(http_client_tunnel_request&&) = delete` | 移动构造；禁止移动赋值 |
| `http_client_tunnel_request& set_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 替换首条同名字段并擦除后续全部大小写不敏感重复行；若不存在则追加 |
| `http_client_tunnel_request& append_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 追加单条字段 |
| `http_client_tunnel_request& append_headers(argument_list<http_header_view> fields) & RUVIA_LIFETIMEBOUND` / `&&` | 复制并按输入顺序追加所有字段，包括同名字段 |
| `http_client_tunnel_request& configure(http_client_request_options options) & RUVIA_LIFETIMEBOUND` / `&&` | 每请求选项 |
| `http_client_tunnel_request& protocol(std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 扩展 CONNECT 的 `:protocol` |
| `http_client_tunnel_request& target(std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 覆盖请求目标 |
| `task<tl::expected<http_client_tunnel_result, http_client_failure>> open(http_client_tunnel_config config = {}) &&` | 建立隧道（仅右值消费；`config.idle_timeout_` 非正值同步抛 `std::invalid_argument`） |

#### 11.3.7 `class http_client_websocket_request final`

`connect()` 返回冷任务前拥有全部输入并消费构建器；应用首部始终是普通应用字段，不得覆盖 WebSocket 握手保留字段。

| 声明 | 说明 |
| --- | --- |
| `http_client_websocket_request(const http_client_websocket_request&) = delete` / `operator=(const http_client_websocket_request&) = delete` | 禁止复制：构建器拥有请求输入且只能被消费一次 |
| `http_client_websocket_request(http_client_websocket_request&&) noexcept = default` / `operator=(http_client_websocket_request&&) = delete` | 移动构造；禁止移动赋值 |
| `http_client_websocket_request& set_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 替换首条同名应用字段并擦除后续大小写不敏感重复行；若不存在则追加 |
| `http_client_websocket_request& append_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 追加单条应用字段 |
| `http_client_websocket_request& append_headers(argument_list<http_header_view> fields) & RUVIA_LIFETIMEBOUND` / `&&` | 追加多条应用字段 |
| `http_client_websocket_request& configure(http_client_request_options options) &` | 每请求选项 |
| `http_client_websocket_request&& configure(http_client_request_options options) &&` | 右值版本：返回 `http_client_websocket_request&&`，供临时对象链式调用后直接调用终结方法 |
| `http_client_websocket_request& subprotocol(std::string_view value) &` | 追加提议的子协议 |
| `http_client_websocket_request&& subprotocol(std::string_view value) &&` | 右值版本：返回 `http_client_websocket_request&&`，供临时对象链式调用后直接调用终结方法 |
| `http_client_websocket_request& deflate(websocket_client_deflate_offer offer) &` | `permessage-deflate` 提议（[ruvia-http](ruvia-http.md#api-websocket-protocol-h)） |
| `http_client_websocket_request&& deflate(websocket_client_deflate_offer offer) &&` | 右值版本：返回 `http_client_websocket_request&&`，供临时对象链式调用后直接调用终结方法 |
| `http_client_websocket_request& lifecycle(websocket_lifecycle_options options) &` | 活性策略（见 [`"ruvia/websocket.h"`](#api-websocket-h)）；Pong 过期只在接收能观察时运行，阻塞写保留独立活性界限；无 Ping 间隔则不探测 |
| `http_client_websocket_request&& lifecycle(websocket_lifecycle_options options) &&` | 右值版本：返回 `http_client_websocket_request&&`，供临时对象链式调用后直接调用终结方法 |
| `http_client_websocket_request& max_message_bytes(std::size_t limit) &` | 接收消息与提交的应用帧上限（默认 `default_max_websocket_message_bytes`）；0 非法 |
| `http_client_websocket_request&& max_message_bytes(std::size_t limit) &&` | 右值版本：返回 `http_client_websocket_request&&`，供临时对象链式调用后直接调用终结方法 |
| `task<tl::expected<websocket, http_client_failure>> connect() &&` | 握手并返回拥有型 `websocket`（仅右值消费；失败返回 `http_client_failure`）；建连与请求期限、`with_options()` 的超时和用户取消令牌只约束打开过程 |

握手成功后，HTTP 池的 `read_timeout_` 与逐请求 `timeouts_.read_` 不再限制消息读取。同一客户端可保留普通 HTTP 请求的读保护。用 `lifecycle()` 控制心跳、空闲、消息接收完成与关闭握手；需要限制等待下一条业务消息的时间时，单独给 `read()` 传 `operation_options`。单次读超时抛 `std::system_error`（`timed_out`），不关闭会话。

#### 11.3.8 `class http_client_response final`

拥有 worker 亲和的响应存储，独立于客户端传输；元数据视图借用本响应，正文块在下一次正文操作启动前有效。**移后空态**：`http_client_response` 被移走后，在源对象（或其 `body()` 门面）上调用任何方法一律同步抛 `std::logic_error`。

| 声明 | 说明 |
| --- | --- |
| `http_client_response(const http_client_response&) = delete` | 禁止复制：独立拥有 worker 亲和的响应状态与线性正文流，只能转移 |
| `http_client_response& operator=(const http_client_response&) = delete` | 禁止复制赋值：独立拥有 worker 亲和的响应状态与线性正文流，只能转移 |
| `http_client_response(http_client_response&& other) noexcept` | 移动构造；正文操作绑定地址稳定的状态，冷/运行中操作不失效 |
| `http_client_response& operator=(http_client_response&& other) noexcept` | 移动赋值；语义同移动构造 |
| `~http_client_response()` | 析构 |
| `std::span<const http_client_informational_response> informational_responses() const&` | 按线序保留的 1xx 头（无条数上限，受字段字节与在途预算约束） |
| `std::span<const http_client_informational_response> informational_responses() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `http_status_code status() const` | 处理时采用的状态；收到 600..999 时按 500 处理 |
| `bool ok() const` | 状态在 200..299 |
| `http_received_status received_status() const` | 原始收到的状态码，含非法 600..999（[ruvia-http](ruvia-http.md#api-http-status-h)） |
| `http_protocol_version protocol_version() const` | 实际协议版本 |
| `http_client_response_framing framing() const` | 线面分帧计划 |
| `std::optional<std::uint64_t> content_length() const` | 已解析的长度元数据（不等于解码后字节数） |
| `const http_client_connection_info& connection_info() const&` | 连接信息 |
| `const http_client_connection_info& connection_info() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `tl::expected<void, http_client_failure> reprioritize(http_priority priority) &` | 对仍在传输的 HTTP/2 或 HTTP/3 响应排队 RFC 9218 `PRIORITY_UPDATE`；对端已完成则不变；传输已退役或协议不支持优先级更新时返回 `http_client_failure`（`closing` / `protocol_unavailable` / `protocol_error`）；移后空态或跨 Worker 调用同步抛 `std::logic_error` |
| `const http_header_block& headers() const&` | 响应字段 |
| `const http_header_block& headers() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `http_header_block take_headers() &&` | 移交原字段数组，不逐条复制；此后 `headers()`、`header()`、`unique_header()` 看到空字段集，既有字段视图失效；`status()`、`framing()`、`content_length()` 等已解析元数据不变；对转发的影响见 11.3.2 |
| `const http_header_block& trailers() const&` | 借用响应尾字段块；字段顺序与重复字段保留 |
| `const http_header_block& trailers() const&& = delete` | 禁止从临时响应借用字段 |
| `http_header_block take_trailers() &&` | 移出完整尾字段块，不逐条复制；移出后响应的尾字段为空 |
| `std::optional<std::string_view> header(std::string_view name) const&` | 大小写不敏感，首行胜出 |
| `std::optional<std::string_view> header(std::string_view) const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `http_unique_field_lookup unique_header(std::string_view name) const&` | 报告重复字段而不择一（[ruvia-http](ruvia-http.md#api-http-header-h)） |
| `http_unique_field_lookup unique_header(std::string_view) const&& = delete` | 禁止在临时对象上调用：返回的对象借用本对象，临时对象销毁后失效 |
| `std::optional<std::string_view> trailer(std::string_view name) const&` | 查找 Trailer |
| `std::optional<std::string_view> trailer(std::string_view) const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `http_client_response_body& body() & noexcept` | 借用的正文门面 |
| `task<tl::expected<http_client_response_bytes, http_client_failure>> bytes(std::size_t max_bytes = default_max_buffered_body_bytes, operation_options operation = {}) &` | 收集并独立拥有 `body()` 的未读正文（`http_client_response_bytes`，左值通过 `.bytes()` / `.text()` 取视图，右值通过 `.take_bytes()` / `.take_text()` 提取拥有容器并释放保留预算）。确认超过 `max_bytes` 即报 `response_too_large`，不等待正文结束；消费前仍检查截止期。调用方超限或操作中断时保留未读字节，可改用流式读取或提高上限重试。客户端配置的传输及解码上限独立生效。 |
| `template <json_parsable value_type> task<tl::expected<http_client_response_json<value_type>, http_client_failure>> json(std::size_t max_bytes = default_max_buffered_body_bytes, operation_options operation = {}, model_parse_options parse_options = {}) &` | 调用处按需包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 `"ruvia/json_value.h"`。与 `bytes()` 共用读通道、限额及截止期，并按 `parse_options`（如 `coerce_scalars_`、`reject_unknown_fields_`；`0` 配额同步抛 `std::invalid_argument`）解析。成功返回只移动的模型拥有者，左值 `.value()` 借出只读引用，右值 `.take_value()` 移出模型并释放保留预算。传输、预算与 JSON 校验错误统一返回 `http_client_failure`（校验错误为 `invalid_json`，附 `issues()`）。 |
| `task<tl::expected<void, http_client_failure>> pipe_to(stream_context& output, operation_options operation = {}) &` | 同时绑定上游响应正文的能力作用域与下游 `output` 的 `capability_scope`（任一已关闭同步抛 `std::logic_error`），且保活底层响应状态。上游读取或 `Connection` 协议失败、本次操作取消或超时（包括等待下游写出）返回 `tl::unexpected<http_client_failure>`；若已提交下游头则中止下游流。非本次操作中断引起的下游写出失败与转发不变量违约（目标已提交、已部分消费的 `206`、已自动解码的 `Cache-Control: no-transform`）抛异常；其余规则见 11.3.2 |
| `task<tl::expected<void, http_client_failure>> pipe_to(request_stream& output, operation_options operation = {}) &` | 同上，目标为 `request_stream` |

#### 11.3.9 `class http_client_response_body final`

嵌入 `http_client_response` 的借用门面，不能独立销毁（析构函数私有）。受支持的 `Content-Encoding` 栈（gzip、deflate、br、zstd）随读取增量解码；交付响应头时移除 `Content-Encoding` 与编码后的 `Content-Length`（RFC 9110 §8.4）。`206`、含未知编码的栈及 `decode_content(false)` 原样交付正文并保留字段。

解码读取须等到 HTTP 正文及全部编码层结束才返回 EOF。编码栈畸形或过深、压缩流截断、编码内容带无效尾部均以 `protocol_error` 失败；HTTP/1 **正文边界之外**多收的字节则随连接退役丢弃，不使该响应失败。传输中途失败不使上一次已交付的视图提前失效。

| 声明 | 说明 |
| --- | --- |
| `http_client_response_body(const http_client_response_body&) = delete` | 禁止复制：嵌入响应的借用门面，不能脱离或复制 |
| `http_client_response_body& operator=(const http_client_response_body&) = delete` | 禁止复制赋值：嵌入响应的借用门面，不能脱离或复制 |
| `http_client_response_body(http_client_response_body&&) = delete` | 禁止移动：嵌入响应的借用门面，不能脱离或复制 |
| `http_client_response_body& operator=(http_client_response_body&&) = delete` | 禁止移动赋值：已绑定的状态与借用不能被替换 |
| `task<tl::expected<std::optional<std::span<const std::byte>>, http_client_failure>> read(operation_options operation = {}) &` | 下一块；视图在下一次正文操作启动前有效；空 `optional` 是唯一结束信号，从不返回空块；读取线性，并发操作被拒；传输/预算/中止返回 `http_client_failure` |
| `task<tl::expected<std::optional<std::string_view>, http_client_failure>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不解码或校验字符集 |
| `task<tl::expected<void, http_client_failure>> pipe_to(response_stream_writer& output, operation_options operation = {}) &` | 以自然背压转发正文，同时绑定上下游 `capability_scope`（任一已关闭同步抛 `std::logic_error`）；仅接受 `commit()` 返回的有效正文写入器。上游读取/解码失败、本次操作取消或超时（包括等待下游写出）返回 `tl::unexpected<http_client_failure>`。仅上游等待被本次操作中断时保留游标，可续传；上游硬失败或中断导致下游写出失败时，下游流中止。其他下游写出失败抛异常 |
| `tl::expected<bool, http_client_failure> verify_complete() const` | 尚有未读正文或接收未终止时返回 `false`；耗尽后仅正常完成返回 `true`；传输、解码或提前关闭失败返回 `unexpected(http_client_failure)`；独立上传失败不影响已完整接收的响应；移后空态或跨 Worker 调用同步抛 `std::logic_error` |

#### 11.3.10 `class http_client_informational_response final`

由 `http_client_response` 保留的不可变 1xx 元数据；HTTP/1、HTTP/2、HTTP/3 均转移协议解析已拥有的字段存储，不重复复制。

| 声明 | 说明 |
| --- | --- |
| `http_client_informational_response(const http_client_informational_response&) = delete` | 禁止复制：元数据由所属响应保留，只能转移 |
| `http_client_informational_response& operator=(const http_client_informational_response&) = delete` | 禁止复制赋值：元数据由所属响应保留，只能转移 |
| `http_client_informational_response(http_client_informational_response&&) noexcept = default` | 移动构造 |
| `http_client_informational_response& operator=(http_client_informational_response&&) = delete` | 禁止移动赋值：元数据由所属响应保留，只能转移 |
| `http_status_code status() const noexcept` | 1xx 状态 |
| `const http_header_block& headers() const& noexcept` | 字段，借用所属响应 |
| `const http_header_block& headers() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

#### 11.3.11 `class http_client_response_bytes final`

独立拥有的正文收集结果，可移交至其他线程或在客户端与 worker 退出后保留。移动不复制字节，源结果变空，原视图继续指向移交后的字节。存储与保留字节预算一同移交，销毁或替换结果时归还预算；空结果不占用预算。

| 声明 | 说明 |
| --- | --- |
| `http_client_response_bytes(const http_client_response_bytes&) = delete` | 禁止复制：独立拥有收集结果与预算预留，只能转移 |
| `http_client_response_bytes& operator=(const http_client_response_bytes&) = delete` | 禁止复制赋值：独立拥有收集结果与预算预留，只能转移 |
| `http_client_response_bytes(http_client_response_bytes&&) noexcept` | 移动构造 |
| `http_client_response_bytes& operator=(http_client_response_bytes&&) noexcept` | 移动赋值 |
| `~http_client_response_bytes()` | 析构 |
| `std::size_t size() const noexcept` | 字节数 |
| `bool empty() const noexcept` | 是否为空 |
| `std::span<const std::byte> bytes() const& noexcept RUVIA_LIFETIMEBOUND` | 字节视图 |
| `std::span<const std::byte> bytes() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND` | 字符视图 |
| `std::string_view text() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `std::vector<std::byte> take_bytes() &&` | 提取拥有型字节向量并立即释放本对象的保留字节预算（左值与 `const` 重载 `= delete`） |
| `std::string take_text() &&` | 提取拥有型字符串并立即释放本对象的保留字节预算（左值与 `const` 重载 `= delete`） |

`template <typename T> class http_client_response_json final`：`json<T>()` 的成功结果，把已解码模型与输入正文所占的结果预算租约绑在一起；持有期间无需保留原响应或客户端，最后的拥有者析构后归还预算。

| 声明 | 说明 |
| --- | --- |
| `http_client_response_json(http_client_response_json&& other) noexcept(std::is_nothrow_move_constructible_v<T>)` | 移动构造（若 `T` 移动构造抛异常，源对象保留其预算预留）；拷贝构造、拷贝赋值与移动赋值均隐式删除（不可复制、不可重赋值） |
| `[[nodiscard]] const T& value() const& noexcept RUVIA_LIFETIMEBOUND` | 借用结果中的模型只读引用 |
| `const T& value() const&& = delete` | 禁止从右值临时对象借出模型引用 |
| `[[nodiscard]] T take_value() && noexcept(std::is_nothrow_move_constructible_v<T>)` | 提取拥有型模型值并立即释放本对象的保留结果字节预算 |

#### 11.3.12 上传：`http_client_exchange` 与 `http_client_request_body_writer`

`class http_client_exchange final`：在一个 worker 上拥有流式请求及其最终响应；移动保留操作（状态地址稳定）；析构放弃未完成上传；客户端停机唤醒并 join 其生产者。

| 声明 | 说明 |
| --- | --- |
| `http_client_exchange(const http_client_exchange&) = delete` | 禁止复制：独立拥有流式请求及其响应，只能转移 |
| `http_client_exchange& operator=(const http_client_exchange&) = delete` | 禁止复制赋值：独立拥有流式请求及其响应，只能转移 |
| `http_client_exchange(http_client_exchange&& other) noexcept` | 移动构造 |
| `http_client_exchange& operator=(http_client_exchange&& other) noexcept` | 移动赋值 |
| `~http_client_exchange()` | 析构；放弃未完成上传 |
| `http_client_request_body_writer& body() & noexcept` | 上传通道 |
| `task<tl::expected<http_client_response, http_client_failure>> response(operation_options operation = {}) &` | 等待最终响应头；超时/停止只结束本次等待，之后可重试，上传通道不受影响 |

`class http_client_request_body_writer final`：嵌入交换的上传通道（析构私有）。每个块/Trailer 在返回前拥有化；`write()` 完成表示本地传输已接受整块，不表示对端已经读取。HTTP/3 的上传和隧道写入均以本流对应报文完成本地 UDP 发送为准，不等待对端 ACK；QUIC 为重传保留的数据仍计入流输出预算，预算耗尽时后续写入须等待额度。相同通道同一时刻只能运行一个 `write` / `finish`，冷操作可共存；块大小受 `max_chunk_bytes_` 约束。HTTP/1 传输写失败不丢弃对端已到达的完整最终响应，`response()` 仍可消费，失败上传独立报告且连接不复用。

| 声明 | 说明 |
| --- | --- |
| `http_client_request_body_writer(const http_client_request_body_writer&) = delete` | 禁止复制：嵌入交换的唯一上传通道 |
| `http_client_request_body_writer& operator=(const http_client_request_body_writer&) = delete` | 禁止复制赋值：嵌入交换的唯一上传通道 |
| `task<tl::expected<void, http_client_failure>> write(outbound_bytes bytes, operation_options operation = {}) &` | 写一块；超时/停止中止交换并报告 `http_client_failure` |
| `task<tl::expected<void, http_client_failure>> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &` | 结束正文并可附 Trailer |
| `bool complete() const noexcept` | 请求内容是否已完整发送 |
| `bool writable() const noexcept` | `write()` / `finish()` 是否仍可启动：内容已结束或 `finish()` 已开始、`abandon()` 之后、交换自行停止上传（提前收到完成交换的最终响应或失败）时为 `false`；`false` 从不让之后的响应变为失败 |
| `void abandon() & noexcept` | 停止发送而不使交换失败：HTTP/1 响应后关闭连接，HTTP/2、HTTP/3 只结束发送方向（RFC 9113 §8.1、RFC 9114 §4.1）；运行中的 `write()` / `finish()` 以 `operation_canceled` 完成；幂等，`complete()` 后无操作 |

#### 11.3.13 隧道：`http_client_tunnel` 与 `http_client_tunnel_result`

`class http_client_tunnel final`：在客户端 worker 上拥有已建立的隧道——2xx 响应元数据（借用本拥有者）与连接租约；`stream()` 即与服务端相同的 [`http_tunnel`](#api-http-tunnel-h)。字节流与其 Capsule / Datagram 适配器绑定地址稳定的状态，移动拥有者保留它们，随拥有者失效（晚于拥有者的适配器视为已关闭）。析构中止双向，`shutdown` 收束传输驱动。流操作的失败报告为 `http_client_error`；在已关闭隧道或已关闭发送方向上写入在调用时抛出；成功的 `finish` 在传输退役后仍幂等。

| 声明 | 说明 |
| --- | --- |
| `http_client_tunnel(const http_client_tunnel&) = delete` | 禁止复制：独立拥有隧道与连接租约，只能转移 |
| `http_client_tunnel& operator=(const http_client_tunnel&) = delete` | 禁止复制赋值：独立拥有隧道与连接租约，只能转移 |
| `http_client_tunnel(http_client_tunnel&& other) noexcept` | 移动构造 |
| `http_client_tunnel& operator=(http_client_tunnel&& other) noexcept` | 移动赋值 |
| `~http_client_tunnel()` | 析构；中止隧道双向 |
| `[[nodiscard]] http_status_code status() const` | 2xx（或 `101`）处理状态 |
| `[[nodiscard]] bool ok() const` | 状态码在 `200..299` |
| `[[nodiscard]] http_received_status received_status() const` | 原始收到的状态码 |
| `[[nodiscard]] http_protocol_version protocol_version() const` | 协议版本 |
| `[[nodiscard]] http_client_response_framing framing() const` | 分帧（`tunnel` / `protocol_upgrade`） |
| `[[nodiscard]] std::optional<std::uint64_t> content_length() const` | 长度元数据 |
| `[[nodiscard]] const http_client_connection_info& connection_info() const& RUVIA_LIFETIMEBOUND` | 连接信息（`const&& = delete`） |
| `[[nodiscard]] const http_header_block& headers() const& RUVIA_LIFETIMEBOUND` | 响应字段（`const&& = delete`） |
| `[[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& RUVIA_LIFETIMEBOUND` | 大小写不敏感查找首个同名字段（`const&& = delete`） |
| `[[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const& RUVIA_LIFETIMEBOUND` | 唯一响应字段查找，区分缺失与重复（`const&& = delete`） |
| `[[nodiscard]] std::span<const http_client_informational_response> informational_responses() const& RUVIA_LIFETIMEBOUND` | 1xx 头（`const&& = delete`） |
| `[[nodiscard]] http_tunnel& stream() & RUVIA_LIFETIMEBOUND` | 隧道字节流；拥有者已被移出时抛 `std::logic_error` |

`class http_client_tunnel_result final`：被拒绝的 CONNECT 保留普通 HTTP 状态、字段与响应正文，只有成功握手暴露隧道。

| 声明 | 说明 |
| --- | --- |
| `http_client_tunnel_result(const http_client_tunnel_result&) = delete` | 禁止复制：持有唯一的隧道或拒绝响应，只能转移 |
| `http_client_tunnel_result& operator=(const http_client_tunnel_result&) = delete` | 禁止复制赋值：持有唯一的隧道或拒绝响应，只能转移 |
| `http_client_tunnel_result(http_client_tunnel_result&&) noexcept = default` | 移动构造 |
| `http_client_tunnel_result& operator=(http_client_tunnel_result&&) = delete` | 禁止移动赋值：封闭 `std::variant` 结果构造即定类，不支持重赋值 |
| `http_client_tunnel* tunnel() & noexcept` / `const http_client_tunnel* tunnel() const& noexcept` | 已建立的隧道，被拒时为 `nullptr`（右值重载已删除） |
| `std::optional<http_client_tunnel> take_tunnel() && noexcept` | 右值提取已建立隧道（否则 `std::nullopt`） |
| `http_client_response* response() & noexcept` / `const http_client_response* response() const& noexcept` | 拒绝响应，成功时为 `nullptr`（右值重载已删除） |
| `std::optional<http_client_response> take_response() && noexcept` | 右值提取拒绝响应（否则 `std::nullopt`） |

#### 11.3.14 连接通告与 Server Push

`class http_client_advertisement final`：worker 亲和的独立观察，其元数据在客户端停机与后续观察后仍有效，随本对象失效；须在 `event_loop_ref` 退役前销毁。槽位标识观察连接在池中的位置而非持久连接，回收后会被复用。通告类型见 [`"ruvia/http_connection_advertisement.h"`](ruvia-http.md#api-http-connection-advertisement-h)。

| 声明 | 说明 |
| --- | --- |
| `http_client_advertisement(http_client_advertisement&& other) noexcept` | 移动构造 |
| `http_client_advertisement& operator=(http_client_advertisement&& other) noexcept` | 移动赋值 |
| `http_client_advertisement(const http_client_advertisement&) = delete` | 禁止复制：独立拥有观察状态，只能转移 |
| `http_client_advertisement& operator=(const http_client_advertisement&) = delete` | 禁止复制赋值：独立拥有观察状态，只能转移 |
| `~http_client_advertisement()` | 析构 |
| `http_protocol_version protocol_version() const noexcept` | 承载通告的协议版本 |
| `std::size_t connection_slot() const noexcept` | 池槽位 |
| `const http_origin_advertisement* origins() const& noexcept` | `ORIGIN` 帧内容，非此类时为 `nullptr` |
| `const http_origin_advertisement* origins() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `const http_alternative_service_advertisement* alternative_service() const& noexcept` | `ALTSVC` 帧内容，非此类时为 `nullptr` |
| `const http_alternative_service_advertisement* alternative_service() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |

`class http_client_push final`：已接受的推送承诺，在客户端 worker 上拥有复制的请求与响应存储；析构取消未完成推送；可在客户端停机后存活但须先于 `event_loop_ref` 退役。`http2_push_request` 见 [`"ruvia/http2_push.h"`](ruvia-http.md#api-http2-push-h)。

| 声明 | 说明 |
| --- | --- |
| `http_client_push(const http_client_push&) = delete` | 禁止复制：独立拥有推送承诺与响应存储，只能转移 |
| `http_client_push& operator=(const http_client_push&) = delete` | 禁止复制赋值：独立拥有推送承诺与响应存储，只能转移 |
| `http_client_push(http_client_push&&) noexcept` | 移动构造 |
| `http_client_push& operator=(http_client_push&&) noexcept` | 移动赋值 |
| `~http_client_push()` | 析构；取消未完成推送 |
| `const http2_push_request& request() const&` | 承诺的请求 |
| `const http2_push_request& request() const&& = delete` | 禁止在临时对象上调用：返回值借用本对象，临时对象销毁后悬垂 |
| `task<tl::expected<http_client_response, http_client_failure>> response(operation_options operation = {}) &` | 操作启动时一次性转移响应；承诺元数据仍可经本对象读取；超时/停止只结束本次等待，之后可重试 |

#### 11.3.15 独立 DNS 解析

| 声明 | 说明 |
| --- | --- |
| `task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(const worker_ref& worker, std::string_view host, operation_options options = {})` | 绑定 worker 的非破坏性异步解析：**本地 `!worker.valid()`、`host` 为空或含 `'\0'`/语法非法、非 IP 字面量主机名但 `worker` 未绑定 `blocking_pool`、或非正 `options.timeout_` 在调用点同步抛 `std::invalid_argument`**；DNS 查询失败（`resolve_failed`）、阻塞池满（`queue_full`）、超时（`std::errc::timed_out`）与取消（`std::errc::operation_canceled`）返回 `tl::unexpected<http_client_failure>`；成功返回排序去重的数值地址 |
| `task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(event_loop_ref loop, std::string_view host, operation_options options = {})` | 同上，绑定 `event_loop_ref`（`!loop.valid()` 同步抛 `std::invalid_argument`） |

<a id="api-tcp-client-h"></a>

### 11.4 `"ruvia/tcp_client.h"` —— 原始 TCP/TLS 出站

源码：[../ruvia-web/include/ruvia/tcp_client.h](../ruvia-web/include/ruvia/tcp_client.h)

#### 11.4.1 定位要点

- **字节流拥有者**：地址稳定，持有一条出站字节流，不解析 HTTP、不创建线程；复用共享的 DNS、Happy Eyeballs、TCP 策略与 SAN 认证的 TLS / mTLS 传输。
- **线程**：操作在 `worker()` 上运行；构造、`request_stop()` 与析构可在其他线程执行。
- **一次连接**：只 `connect()` 一次；读与写可并发，同方向重叠抛 `std::logic_error`。
- **期限**：在等待开始时起算；每次调用的 `operation` 只能收紧配置期限。
- **失败**：取消或 I/O 失败关闭双向，不复用部分发送的 TLS 记录；I/O 失败抛 `std::system_error`（期限/取消为 `timed_out` / `operation_canceled`）。
- **冷任务**：保留输入与拥有者；停机与循环停止使未启动读写失效，并在退役传输前 join 运行中的操作。

#### 11.4.2 使用指引

```cpp
ruvia::tcp_client client(loop, {.host_ = "example.com", .port_ = ruvia::port_number(443), .alpn_ = {"http/1.1"}});
co_await client.connect();
std::vector<ruvia::outbound_bytes> parts;
parts.emplace_back("GET / HTTP/1.1\r\n");
parts.emplace_back("Host: example.com\r\nConnection: close\r\n\r\n");
co_await client.writev(std::move(parts));
while (auto bytes = co_await client.read()) {
    // *bytes 借用至下一次 read 启动
}
co_await client.shutdown();
```

- **明文**：TLS 默认验证身份；明文须显式设置 `tls_.mode_ = client_tls_mode::disabled`，此时 `alpn_` 必须为空。
- **DNS**：主机名解析与 TLS 准备要求绑定事件循环带有 `blocking_pool`；构造不读取凭据，准备及其取消／join 规则见 [11.1](#api-client-transport-config-h)。

#### 11.4.3 `struct tcp_client_config final`

配置在构造返回前被拥有化。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `host_` | `std::string` | 空 | 不带方括号的 IP 字面量或 ASCII DNS 名 |
| `port_` | `port_number` | `{}` | 端口（受检类型，见 [ruvia-http](ruvia-http.md#api-ip-address-h)） |
| `tls_` | `client_tls_config` | `{}` | TLS 配置（[11.1](#api-client-transport-config-h)） |
| `tcp_` | `client_tcp_config` | `{}` | TCP 套接字策略 |
| `alpn_` | `std::vector<std::string>` | 空 | RFC 7301 不透明协议名，按偏好顺序；每项 1..255 字节，编码总长至多 65535；非空要求 TLS |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 建连期限 |
| `read_timeout_` | `std::optional<timeout_duration>` | `{}` | 读取期限 |
| `write_timeout_` | `std::optional<timeout_duration>` | `{}` | 写入期限 |

#### 11.4.4 `class tcp_client final`

| 声明 | 说明 |
| --- | --- |
| `tcp_client(event_loop_ref loop, const tcp_client_config& config)` | 绑定事件循环并拥有配置 |
| `~tcp_client()` | 析构 |
| `tcp_client(const tcp_client&) = delete` | 禁止复制：地址稳定的单一连接拥有者，冷任务与运行中操作借用它 |
| `tcp_client& operator=(const tcp_client&) = delete` | 禁止复制赋值：地址稳定的单一连接拥有者，冷任务与运行中操作借用它 |
| `tcp_client(tcp_client&&) = delete` | 禁止移动：地址稳定的单一连接拥有者，冷任务与运行中操作借用它 |
| `tcp_client& operator=(tcp_client&&) = delete` | 禁止移动赋值：已绑定的状态与借用不能被替换 |
| `task<void> connect(operation_options operation = {}) &` | 异步准备凭据与默认 CA 后建立连接（含 TLS 握手）；全程共用建连预算与取消范围 |
| `std::string_view alpn() const& RUVIA_LIFETIMEBOUND` / `alpn() const&& = delete` | 所属循环上、`connect()` 之后读取协商的 ALPN；TCP 或对端未选 ALPN 时为空；视图借用连接直至 `request_stop`、`shutdown` 或 I/O 失败 |
| `bool ktls_send() const&` / `ktls_send() const&& = delete` | 所属循环上、`connect()` 之后查询出站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文或用户态 TLS 为 `false`） |
| `bool ktls_recv() const&` / `ktls_recv() const&& = delete` | 所属循环上、`connect()` 之后查询入站 TLS 记录是否已卸载至 Linux 内核 `SOL_TLS`（明文或用户态 TLS 为 `false`） |
| `ip_endpoint local_endpoint() const&` / `local_endpoint() const&& = delete` | 所属循环上、`connect()` 之后读取本端套接字端点 |
| `ip_endpoint peer_endpoint() const&` / `peer_endpoint() const&& = delete` | 所属循环上、`connect()` 之后读取对端套接字端点 |
| `task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &` | 至多 4 KiB；`nullopt` 为 EOF（TCP FIN、TLS `close_notify` 或截断）；字节在下一次读取启动或 `shutdown` join 前有效；EOF 不结束写方向 |
| `task<std::optional<std::string_view>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验 |
| `task<void> write(outbound_bytes bytes, operation_options operation = {}) &` | 返回冷任务前拥有输入（精确 `std::string` / `std::vector<std::byte>` / `ruvia::model_bytes` 右值不复制），全部写完后完成；失败可能已发出前缀并总会退役流 |
| `task<void> write(argument_list<byte_view> chunks, operation_options operation = {}) &` | 借用切片在返回冷任务前逐段复制，再按序写出；无需调用方维持输入寿命 |
| `task<void> writev(std::vector<outbound_bytes> chunks, operation_options operation = {}) &` | Scatter/gather 发送：移入拥有型分段或 `shared_bytes` 切片，不将正文拼成连续缓冲。忽略空段，整批占用一次写通道、共用一个期限。明文 TCP 与 Linux kTLS 发送可分批聚集写，用户态 TLS 按记录加密；不保证单次系统调用或失败原子性 |
| `task<void> finish(operation_options operation = {}) &` | 结束发送方向（TCP FIN 或 TLS 出站 `close_notify`），同时保持 `read()` 可继续读取直至对端 EOF；完成后幂等，后续 `write()` / `writev()` 抛 `std::logic_error` |
| `void request_stop() & noexcept` | 立即拆除整条连接（不是发送半关闭）；TLS 先尽力有界发送 `close_notify` |
| `task<void> shutdown() &` | 中止并等待操作与套接字退役；不是 TLS 优雅关闭或半关闭；须在 `worker()` 上运行 |
| `const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 所属 worker（`const&& = delete`） |

<a id="api-dns-resolver-h"></a>

### 11.5 `"ruvia/dns_resolver.h"` —— 异步 DNS 解析与 Happy Eyeballs v2 拨号

源码：[../ruvia-web/include/ruvia/dns_resolver.h](../ruvia-web/include/ruvia/dns_resolver.h)

**定位要点**

- **内联字面量与阻塞池卸载**：`dns_resolver` 对数值 IPv4 / IPv6 字面量在事件循环内零分配同步返回 `dns_resolve_result::literal_`；对域名把系统 `getaddrinfo` 卸载至所属 `worker_ref` 的有界 `blocking_pool`，取消或停机立即唤醒等待方并安全丢弃迟到结果。
- **缓存与合并查询**：同一 Worker 的缓存与在途查询按主机、端口、地址族及排序偏好区分。主机名忽略 ASCII 大小写，但保留末尾根点：`host` 可受系统搜索域影响，不能与绝对名 `host.` 共用结果。`invalidate_cache` 同样区分两者。禁用缓存的解析器仍可合并查询，但不会读写或淘汰缓存条目；显式失效操作仍作用于共享缓存。
- **刷新与失效**：`dns_resolve_mode::refresh` 发起新查询；`invalidate_cache()` 移除匹配的缓存，`clear_cache()` 清空全部缓存。三者均不取消既有等待者，但被替代或失效的在途查询不再接收新等待者，也不能在完成时回写缓存。
- **RFC 8305 Happy Eyeballs v2**：`address_family_interleaver` 保持 RFC 6724 顺序，无分配地交替 IPv6 / IPv4 并去重。TCP 尝试通常相隔 `happy_eyeballs_attempt_delay`（250 ms）；快速失败可提前下一次，但两次发起至少相隔 10 ms（§5）。首个连接成功后关闭并 join 其余尝试。
- **操作寿命**：解析器与拨号器在所属 Worker 上使用；宿主析构后等待未启动任务抛 `std::logic_error`，已启动任务必须先收尾。空闲解析器移动时转移未启动的域名查询；拨号器的 `connect()` 只能执行一次，不能再次移走已交付的 socket。

| 符号 / 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] constexpr bool is_valid_dns_host(std::string_view host) noexcept` | 校验 ASCII 传输主机名（允许尾随根点 `.`），词法拒绝四段全数字 IPv4 字面量 |
| `[[nodiscard]] inline bool is_client_ip_address(std::string_view host) noexcept` | 判定 `host` 是否为不带方括号的合法 HTTP IPv4 或 IPv6 字面量 |
| `[[nodiscard]] bool client_host_needs_lookup(std::string_view host)` | 校验 `host` 并返回是否需要发起域名解析（IP 字面量返回 `false`，域名返回 `true`，非法主机名抛 `std::invalid_argument`） |
| `void require_client_host_lookup(std::string_view host, const worker_ref& worker)` | 当 `client_host_needs_lookup(host)` 为 `true` 且 `worker` 未绑定 `blocking_pool` 时同步抛 `std::invalid_argument` |
| `inline void validate_client_origin_host(std::string_view host, const char* empty_message, const char* invalid_message)` | 校验出站客户端主机名（非空、无空白/控制字符/`/`/`\`/`[`/`]`/单冒号端口，且满足 `is_client_ip_address` 或 `is_valid_dns_host`），失败同步抛 `std::invalid_argument` |
| `enum class dns_address_family : std::uint8_t { unspec, ipv4, ipv6 }` | 地址族过滤策略 |
| `enum class dns_family_preference : std::uint8_t { system, ipv6_first, ipv4_first }` | 解析结果地址族排序偏好 |
| `enum class dns_resolve_mode : std::uint8_t { cached, refresh, bypass_cache }` | 缓存查找策略：命中缓存（`cached`）、强制刷新（`refresh`）或绕过缓存（`bypass_cache`） |
| `struct dns_cache_config final` | Worker 本地 LRU 缓存参数：`enabled_{true}`、`max_entries_{256}`、`positive_ttl_{60s}`、`negative_ttl_{5s}`（启用缓存时 `max_entries_ == 0` 或非正 TTL 抛 `std::invalid_argument`） |
| `struct dns_resolver_config final` | 解析器构造配置：`family_{unspec}`、`preference_{system}`、`cache_{}`（非法枚举值抛 `std::invalid_argument`） |
| `struct dns_resolve_options final` | 单次解析覆盖选项：`std::optional<dns_address_family> family_`、`std::optional<dns_family_preference> preference_`、`dns_resolve_mode mode_{cached}` |
| `struct dns_resolve_result final` | `addresses_`（`asio::ip::tcp::resolver::results_type`）、`literal_`（`std::optional<asio::ip::tcp::endpoint>`）、`error_`（`std::error_code`） |
| `using dns_resolve_operation = std::variant<dns_resolve_result, task<dns_resolve_result>>` | 字面量、有效缓存命中、已取消或已过期操作同步返回结果；其余域名查询返回任务 |
| `class dns_resolver final` | `explicit dns_resolver(worker_ref worker, dns_resolver_config config = {})`（按值持有 `worker_ref`，可移动不可复制）；`resolve(host, port_number port, timeout, stop = {}) & RUVIA_LIFETIMEBOUND` / `resolve(host, port_number port, timeout, resolve_options, stop = {}) & RUVIA_LIFETIMEBOUND`；`invalidate_cache(host, std::optional<port_number> port = nullopt, family = nullopt)`、`clear_cache()`、`cancel() noexcept` |
| `inline constexpr std::chrono::milliseconds happy_eyeballs_attempt_delay{250}` | RFC 8305 连接尝试交错延迟 |
| `template <typename results_type> class address_family_interleaver final` | `explicit address_family_interleaver(const results_type& addresses RUVIA_LIFETIMEBOUND)`（拒绝右值临时结果集）；`has_next() const noexcept`、`next()` 逐个产出交替地址族且去重后的端点 |
| `struct happy_eyeballs_result final` | `socket_`（`std::optional<asio::ip::tcp::socket>`）与 `error_`（`std::error_code`） |
| `class happy_eyeballs_dialer final` | `happy_eyeballs_dialer(const worker_ref& worker, const asio::ip::tcp::socket::executor_type& executor, const asio::ip::tcp::resolver::results_type& addresses)`（地址固定，不可复制或移动）；`task<happy_eyeballs_result> connect() & RUVIA_LIFETIMEBOUND`；`void cancel() noexcept` |

<a id="api-client-tls-h"></a>

### 11.6 `"ruvia/client_tls.h"` —— 出站 TLS 策略、凭据预解析与原生驱动守卫

源码：[../ruvia-web/include/ruvia/client_tls.h](../ruvia-web/include/ruvia/client_tls.h)

供出站客户端（HTTP、原始 TCP、Redis、PostgreSQL / MariaDB 原生 C 驱动）共享复用的 TLS 1.2+ AEAD 协议基线、单次阻塞池凭据解析（`prepare_client_tls_config`）与原生 C 库 `SSL_CTX` 拦截校验守卫（`native_tls_context_scope`）。

此头不包含 OpenSSL 头；自行创建或操作原生 `SSL_CTX` / `SSL` 的调用方须显式包含相应 OpenSSL 头并链接 `OpenSSL::SSL`。

| 符号 / 声明 | 说明 |
| --- | --- |
| `void validate_tls_record_limit(std::uint64_t limit)`<br>`void apply_tls_protocol_policy(ssl_ctx_st& context, std::uint64_t record_limit)`<br>`inline constexpr char tls_cipher_suites[] = ...`<br>`void count_tls_records(int writing, int version, int content_type, const void* bytes, std::size_t size, ssl_st* ssl, void* argument) noexcept` | TLS 1.2+ ECDHE+AEAD 套件偏好、禁重协商与 RFC 9846 §5.5 单连接最大发出记录数（`1..max_outgoing_tls_records`，超界抛 `std::invalid_argument`）约束 |
| `class native_tls_context_scope final` | 线程局部作用域守卫（不可复制或移动）：`native_tls_context_scope(borrowed_text host, std::uint64_t record_limit)`、`native_tls_context_scope(borrowed_text host, const client_tls_config_storage& tls_config RUVIA_LIFETIMEBOUND)`（右值 `const client_tls_config_storage&&` `= delete`）、`void rethrow_failure() const`；为同步创建 `SSL_CTX` 的原生 C 驱动（`libpq`、`libmariadb`）注入统一 TLS 基线、SNI、信任库、mTLS 与 SAN 校验 |
| `class tls_certificate final` | 客户端/服务端 PEM 证书链与私钥：`[[nodiscard]] static tls_certificate load(const char* chain_file, const char* key_file, std::string_view password)`、`[[nodiscard]] static tls_certificate load_pem(std::string_view chain, std::string_view key, std::string_view password)`（可拷贝构造、可 `noexcept` 移动构造/赋值）、`void install(ssl_ctx_st& context) const`、`[[nodiscard]] bool present(ssl_st& connection) const noexcept` |
| `class tls_trust_store final` | 启动期解析一次并只读共享的 CA 信任库：`[[nodiscard]] static tls_trust_store load_file(const char* file)`、`load_pem(std::string_view pem)`、`load_default()`（可拷贝/移动）、`void install(ssl_ctx_st& context) const noexcept` |
| `using tls_file_name = std::string;`<br>`[[nodiscard]] inline tls_file_name make_tls_file_name(const std::filesystem::path& file)`<br>`[[nodiscard]] inline const char* tls_file_name_c_str(const tls_file_name& name RUVIA_LIFETIMEBOUND) noexcept`（`tls_file_name&& = delete`） | UTF-8 非空无内嵌 NUL 的 TLS 文件路径转换与安全零结尾 C 字符串借用 |
| `struct tls_identity_files final { tls_file_name certificate_chain_file_{}; tls_file_name private_key_file_{}; };`<br>`[[nodiscard]] inline tls_identity_files make_tls_identity_files(const tls_identity_config& identity)`<br>`[[nodiscard]] inline tls_certificate load_tls_certificate(const tls_identity_files& files, std::string_view private_key_password)`<br>`[[nodiscard]] inline tls_trust_store load_tls_trust_store(const tls_file_name& ca_file)` | 身份文件对归一化与证书/信任库加载辅助函数 |
| `void validate_client_tls_config(const client_tls_config& config)` | 同步校验 `client_tls_config`（记录上限、模式、版本、SNI、CA 文件与内存 PEM 互斥、禁用模式下禁配凭据、身份完整性及禁带 OCSP 装订），违约抛 `std::invalid_argument` |
| `struct client_tls_config_storage final`<br>`[[nodiscard]] task<client_tls_config_storage> prepare_client_tls_config(worker_ref worker, client_tls_config_storage config, operation_options options)` | `explicit client_tls_config_storage(const client_tls_config&)`（可拷贝、`noexcept` 移动）：提供 `tls_host(borrowed_text configured_host) const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）、`requires_filesystem_io() const noexcept`、`tls_profile_id() const noexcept`；`prepare_client_tls_config` 在阻塞池完成一次性凭据/CA 加载并擦除口令 |
| `enum class client_tls_setup_error : std::uint8_t { none, reset_failed, sni_failed, alpn_failed, peer_identity_failed }`<br>`enum class client_alpn : std::uint8_t { none, http11, http2, negotiate }`<br>`[[nodiscard]] std::span<const unsigned char> client_alpn_bytes(client_alpn mode) noexcept`<br>`void configure_client_tls_context(ssl_ctx_st& context_value, const client_tls_config_storage& config)`<br>`[[nodiscard]] client_tls_setup_error prepare_client_tls_stream(ssl_st& ssl, std::string_view host, std::span<const unsigned char> protocols)`<br>`[[nodiscard]] std::error_code make_client_tls_setup_error_code(client_tls_setup_error error) noexcept` | ALPN 线面编码字节切片、OpenSSL `SSL_CTX` 信任库/版本/凭据安装、单连接 `SSL` SNI/ALPN/SAN 准备及错误码转换 |

<a id="api-client-tcp-transport-h"></a>

### 11.7 `"ruvia/client_tcp_transport.h"` —— 出站单 Worker TCP/TLS 字节传输原语

源码：[../ruvia-web/include/ruvia/client_tcp_transport.h](../ruvia-web/include/ruvia/client_tcp_transport.h)

供 HTTP/1、WebSocket、原始 `tcp_client`、`redis_pool` 及自定义下游协议客户端直接复用的单 Worker TCP + TLS 双通道字节流传输：集成异步 DNS + Happy Eyeballs v2 拨号、读写独立截止期定时器、scatter-gather 写出与发送侧半关闭。

传输、读写缓冲与端点配置在所属 Worker 上使用。异步读写借用字节区（分散写也借用切片数组），调用方须保留到操作完成；未启动的任务或就绪等待物在传输析构后等待会抛 `std::logic_error`。已启动的读写和连接任务应在析构前结束；`cancel_wait()` 可唤醒已经发起的就绪等待。空读缓冲成功返回 0 字节，不表示对端 EOF；过期的 `finish_send` 不会发起半关闭。

读写、发送半关闭与就绪等待通过下表中的传输操作完成，ALPN 协商结果经 `alpn()` 查询，端点经 `local_endpoint()` / `peer_endpoint()` 查询；`client_tcp_transport` 不向外暴露底层原始 TLS 句柄。低层构造函数借用调用方已准备的 `asio::ssl::context`；自行构造该上下文的调用方须显式包含 `<asio/ssl/context.hpp>` 并链接 `OpenSSL::SSL`。只用 `http_client` 或 `tcp_client` 的调用方不需要 Asio SSL 或 OpenSSL 头，链接 `ruvia::web` 即可；其静态库仍经 CMake 在最终链接时传递 OpenSSL 依赖。

| 符号 / 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] inline std::error_code apply_tcp_socket_policies(asio::ip::tcp::socket& socket, const client_tcp_config& config) noexcept` | 应用 `TCP_NODELAY` / `SO_KEEPALIVE`，返回首个失败的系统 `error_code` |
| `[[nodiscard]] bool is_tls_error(const std::error_code& error) noexcept` | 判定 `error` 是否属于 OpenSSL / 客户端 TLS 建立错误类别 |
| `enum class client_abort_reason : std::uint8_t { none, timeout, cancelled, closing }`<br>`enum class client_transport_status : std::uint8_t { ok, eof, aborted, resolve_failed, connect_failed, tls_failed, io_failed }`<br>`struct client_transport_result final` | `client_transport_result` 含 `status_{ok}`、`abort_{none}`、`bytes_{0}`、`error_{}` 与 `[[nodiscard]] bool ok() const noexcept`；部分完成后出错或超时也保留实际已传输字节数 |
| `struct client_wire_counters final { std::size_t sent_{}; std::size_t received_{}; };`<br>`enum class client_idle_transport_status : std::uint8_t { reusable, closed, pending_input }`<br>`struct client_tcp_endpoint final` | 线上收发字节计数、空闲连接可复用性探测状态，以及拨号端点描述（`host_`、`port_number port_{}`、`const client_tls_config_storage* tls_`、`client_tcp_config tcp_`、`alpn_`、`identity_host_`、`resolve_context_`、`resolve_`） |
| `class client_tcp_transport final` | 单 Worker 独占传输（`client_tcp_transport(asio::io_context&, asio::ssl::context&, const worker_ref&, client_tcp_endpoint, client_wire_counters&)`，删除右值 `worker_ref&&` 及拷贝/移动）：提供 `secure() const noexcept`、`ktls_send() const noexcept`、`ktls_recv() const noexcept`、`endpoint() const& noexcept RUVIA_LIFETIMEBOUND`、`offer_alpn(client_alpn) noexcept`、`connect(operation_deadline) &`、`local_endpoint() const& noexcept RUVIA_LIFETIMEBOUND` / `peer_endpoint() const& noexcept RUVIA_LIFETIMEBOUND`、`connect_duration() const noexcept` / `tls_duration() const noexcept`、`alpn() & noexcept RUVIA_LIFETIMEBOUND`、`read_some(std::span<char>, operation_deadline) &`、`write(std::string_view, operation_deadline) &` / `write(std::span<const asio::const_buffer>, operation_deadline) &`、`finish_send(operation_deadline) &`、`abort_reason() const noexcept`、`reset_abort() noexcept`、`abort(client_abort_reason) noexcept`、`close() noexcept`、`idle_status() noexcept`、`wait_readable() & -> readable_wait_awaiter`、`cancel_wait() noexcept`（`endpoint()`、`local_endpoint()` 与 `peer_endpoint()` 删除 `const&&` 重载，异步与 `alpn()` 方法均为 `&` 限定） |

---

<a id="web-model"></a>

## 12. 声明式模型、JSON/Form 编解码、校验与请求绑定

本章覆盖声明式模型 `RUVIA_MODEL`（编译期字段名 NTTP [`fixed_string.h`](ruvia-http.md#api-fixed-string-h) 位于 `ruvia::http`）、富字段值类型、RFC 8259 JSON 词法编解码、动态 JSON 视图、表单编解码、校验诊断与按 HTTP 请求来源（JSON 正文、表单正文、查询串、路径参数、请求头、Cookie）自动解析、校验并绑定至 `context` 的路由中间件（ORM 实体互操作见 [ruvia-db `"ruvia/entity_interop.h"`](ruvia-db.md#api-entity-interop-h)）。
可运行示例：[../examples/models.cpp](../examples/models.cpp)。

<a id="api-model-scalars-h"></a>

### 12.1 `"ruvia/model_scalars.h"`

`RUVIA_MODEL`、SQL ORM 与 Redis ORM 共用的标量、富值类型与模型字段核心概念叶子头（原生 C++ 标量直接作为字段类型，无需包装类；不引入 `model_array`/`model_map` 等容器模板）。源码：[`ruvia-web/include/ruvia/model_scalars.h`](../ruvia-web/include/ruvia/model_scalars.h)

| 值类型 / 宏 / 概念 | JSON / Form 表示与核心契约 |
| --- | --- |
| 原生 C++ 标量：`bool`、`std::int8_t..std::int64_t`、`std::uint8_t..std::uint64_t`、`float`、`double` | JSON 布尔/数字（范围与有限值校验，NaN/±Inf 序列化为 `null`）；Form 支持 `true`/`1`/`false`/`0` 与十进制数值；`std::int64_t` / `std::uint64_t` 另可配 `RUVIA_STRINGIFY_INT64` 以十进制字符串或数字双输入序列化为字符串（防 JS `Number.MAX_SAFE_INTEGER` 精度丢失） |
| `ruvia::model_string` | 仅移动拥有型文本（显式 `.clone()` 深拷贝）：从 `std::string_view` / `const char*` 构造或精确 `std::string&&` 零拷贝接管，提供 `assign`、`take_string() &&`、`view() const&` / `data() const&`（`const&& = delete`） |
| `ruvia::model_string_view` | 仅供输出的借用文本。`set<"name">(source)` 接受字面量、`std::string` 左值和 `std::string_view`，拒绝临时拥有型字符串。复制、移动和 `.clone()` 均不延长原文寿命。调用方须保持外部存储有效且地址稳定，直到序列化结束；不要借用同一模型内可移动的字段或 `append_json` 目标缓冲。JSON 转义与 `model_string` 相同。 |
| `std::span<const T>`、`std::span<const T, N>` | 仅供输出的只读数组，可作字段、容器元素或 JSON 根值。`T` 可以是任意合法模型字段类型（含另一层只读 `span`）、`std::string` 或 `std::string_view`。后两种文本只作为视图元素使用，不是独立模型字段。固定长度类型含逗号，传给字段宏时先用 `using` 起别名。 |
| `ruvia::model_bytes` + `enum class bytes_encoding : std::uint8_t { base64, base64url, hex }` | `std::byte` 二进制序列（仅移动，显式 `.clone()` 深拷贝）：隐式接受 `byte_view`（复制）与精确 `std::vector<std::byte>&&`（O(1) 接管），提供 `view() const& -> byte_view`、`take_bytes() && -> std::vector<std::byte>`；默认标准填充 Base64，字段可配 `RUVIA_BYTES_BASE64`、`RUVIA_BYTES_BASE64URL` 或 `RUVIA_BYTES_HEX` |
| `ruvia::uuid` | 16 字节 RFC 9562 UUID 值类型（`byte_size = 16`、`text_size = 36`）：默认零 UUID，`explicit constexpr uuid(std::string_view)`（语法非法抛 `std::invalid_argument`）/ `uuid::try_parse(text) noexcept`（大小写不敏感 36 字符规范格式，统一格式化为小写），`explicit constexpr uuid(std::span<const std::byte, 16>) noexcept`、`template <std::convertible_to<byte_view> bytes_type> explicit constexpr uuid(bytes_type&&)`（长度非 16 字节抛 `std::invalid_argument`）、`static constexpr std::optional<uuid> try_from_value(byte_view) noexcept`（长度非 16 返回 `std::nullopt`）、`bytes() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）、`is_nil()`、`version()`、`format_to(span<char, 36>)`、`append_to(std::string&) const`、`to_string()`、`<=>` / `==`；JSON 与 Form 均为 36 字符字符串 |
| `ruvia::decimal` | 128 位定点十进制值类型（`max_digits = 28`、`max_text_size = 31`，标度 `0..28`）：`explicit decimal(std::string_view)`（语法非法或有效位数/小数位超过 28 时抛 `std::invalid_argument`）/ `decimal::try_parse(text) noexcept`、`template <standard_integer integer_type> explicit constexpr decimal(integer_type) noexcept`、`from_scaled(unscaled, scale)` / `decimal::try_from_scaled(unscaled, scale) noexcept`（`!std::in_range<std::int64_t>(unscaled)`、有符号负标度 **`scale < 0`** 或 `scale > 28` 时 `from_scaled` 抛 `std::out_of_range`、`try_from_scaled` 返回 `std::nullopt`）、`is_zero()`、`is_negative()`、`scale()`、`format_to(span<char>)`、`append_to(std::string&) const`、`to_string()`、`<=>` / `==`（比较时正规化尾随零，`-0.00 == 0`、`1.20 == 1.2`）；JSON 输出规范十进制字符串（可选 `RUVIA_DECIMAL_NUMBER` 输出数字）并同时接受 JSON 字符串或无精度损失的 JSON 数字字面量，Form 接受十进制字符串 |
| `civil_date`（`std::chrono::year_month_day`）、`utc_seconds`、`utc_milliseconds`、`utc_microseconds`（`std::chrono::sys_time<...>`） | RFC 3339 / ISO-8601 日期（`YYYY-MM-DD`）与 UTC 时间戳。Model 的日期及按偏移换算后的 UTC 年份须在 `0000..9999` 内：超界输入在 JSON/Form 解析时拒绝；**序列化（`to_json` / `append_json`）时若 `civil_date` 不满足 `ymd.ok()` 或年份不在 `0000..9999`、或 `utc_*` 时间戳 UTC 年份不在 `0000..9999`，同步抛 `std::invalid_argument`**。时间戳序列化固定以 `Z` 结尾；小数秒位数不限，解析时向下截断至目标精度 |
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

`set` 和模型容器的插入接口接受可隐式转换为目标 `span` 的连续存储左值或借用范围（如已构造的 `span`），拒绝临时 `vector` / `array`。固定长度字段可直接传入长度匹配的 `std::array` 左值。`.clone()`、移动和 `take` 只复制视图，不复制元素，也不会把其中的动态 JSON 转为拥有型。调用方必须保证数组、元素及其借用的数据在所有视图使用完之前有效，不能在此期间使存储重新分配。不要从临时容器自行构造 `span`，也不要借用同一模型内可能搬移的字段。若需要在源销毁后使用结果，先调用 `to_json` 或 `json_value::from` 保存序列化结果。

<a id="api-model-containers-h"></a>

### 12.2 `"ruvia/model_containers.h"`

声明式模型仅移动容器（公开包含 `"ruvia/model_scalars.h"`）。源码：[`ruvia-web/include/ruvia/model_containers.h`](../ruvia-web/include/ruvia/model_containers.h)

| 容器类型 | 契约说明 |
| --- | --- |
| `ruvia::model_array<T>`、`ruvia::model_boxed_array<T>` | 仅移动（提供 `.clone()` 与事务性移动赋值，检测到源树拥有目标节点自包含移动时**同步抛 `std::invalid_argument("model move source owns its destination")`** 防 UB）：非 `bool` `model_array<T>` 支持 `std::vector<T>&&` O(1) 零拷贝接管与 `take_items() &&`；`model_array<bool>` 显式全特化为 `std::unique_ptr<bool[]>` 真实连续存储（提供真实 `bool&` / `const bool&` 与 `std::span<const bool>`，无位代理引用泄露；从 `std::vector<bool>&&` 构造/`assign` 逐元素复制并清空源向量，`take_items() &&` 重新打包返回 `std::vector<bool>`）。`model_boxed_array<T>` 支持未完成类型的自引用递归模型并提供随机访问 `iterator` / `const_iterator`；Form / Query / Header / Cookie 中标量 `model_array<T>` 自动按出现顺序聚合同名重复键 |
| `ruvia::model_map<V>` | 保留插入顺序的唯一键映射，仅移动，提供 `.clone()`（自包含移动同样抛 `std::invalid_argument`）。公开嵌套只读键包装 `entry_key`（`model_map_key`）与元素 `entry_type`（`entry_key key_`、`V value_`）及按插入顺序遍历的随机访问 `iterator` / `const_iterator`；增删键用 `insert_or_assign(key, args...) &`、`erase(key) &`，查找用 `find(key)`、`at(key)`（未命中抛 `std::out_of_range`）、`contains(key)`，支持 `reserve()`、`clear()`（借用访问器删除 `const&&` 重载，修改器为 `&` 限定）；**`operator==` 按键值集合相等比较（与插入顺序无关）** |

`json_value` 和 `json_object` 在解析时就持有原文。容器移动、扩容、缩短或删除元素不会把显式视图转为拥有型值；不要让视图借用同一容器或模型里可能搬移、修改或销毁的字段。连续存储扩容后须重新获取迭代器、引用和视图；`model_map` 删除后须重新获取删除位置及其后的借用。

把已有元素移到数组末尾或 `model_map` 的新键时，容器先为新元素和索引分配空间，再移走源值。分配失败时不追加元素，原值仍可用于重试。

<a id="api-json-codec-h"></a>

### 12.3 `"ruvia/json_codec.h"`

RFC 8259 单遍词法扫描、字符串快速跳读、Copy-on-Unescape 转义解码与容器流式遍历原语。字符串扫描支持 SSE2/NEON；x64 在 CPU 和操作系统均支持时可对长字符串使用 AVX2，不要求调用方启用 AVX2。源码：[`ruvia-web/include/ruvia/json_codec.h`](../ruvia-web/include/ruvia/json_codec.h)

| 符号 / 声明 | 契约与说明 |
| --- | --- |
| `inline constexpr std::size_t max_json_depth = 64;` | 单遍跳过与容器递归的最大嵌套深度 |
| `enum class json_string_encoding : std::uint8_t { literal, escaped }`<br>`class json_string_token final` | `parse_json_string` 产出的字符串词元：`raw() const noexcept`（未转义切片）与 `encoding() const noexcept`；搭配 `json_string_text(const json_string_token&, const std::string& decoded RUVIA_LIFETIMEBOUND) noexcept`（删除右值 `decoded` 重载）统一取解码后视图 |
| `struct json_number_token final { std::size_t length_{0}; bool nonzero_significand_{false}; };`<br>`enum class json_object_visit_result : unsigned char { complete, stopped, invalid };` | 数字词法扫描结果与顶层对象单遍访问结果枚举 |
| `void skip_json_whitespace(std::string_view& input) noexcept`<br>`[[nodiscard]] bool consume_json_char(std::string_view& input, char expected) noexcept`<br>`[[nodiscard]] bool consume_json_literal(std::string_view& input, std::string_view literal) noexcept`<br>`[[nodiscard]] std::size_t find_json_string_token_byte(std::string_view input, std::size_t offset) noexcept` | `consume_json_char` 和 `consume_json_literal` 仅在匹配成功时消费前导 JSON 空白和目标内容。`skip_json_whitespace` 单独跳过空白；`find_json_string_token_byte` 用 SIMD 跳读至字符串特殊字节（`< 0x20`、`"`、`\`、`>= 0x80`）。 |
| `[[nodiscard]] constexpr std::size_t json_string_size_hint(std::string_view value) noexcept`<br>`[[nodiscard]] constexpr bool json_byte_needs_escape(unsigned char byte) noexcept`<br>`[[nodiscard]] constexpr std::size_t json_escaped_byte_size(unsigned char byte) noexcept`<br>`[[nodiscard]] constexpr std::size_t json_encoded_string_size(std::string_view value) noexcept` | 字符串预留容量提示、ASCII 转义判定与单字节转义宽度（`2` 或 `6`），以及含双引号、RFC 8259 转义与非法 UTF-8 最大子部分 `U+FFFD` 替换后的**精确编码字节长度** |
| `template <typename output_type> constexpr void append_json_escape(output_type& output, unsigned char byte)`<br>`template <typename output_type> inline void append_json_string(output_type& output, std::string_view value)`<br>`template <typename output_type> [[nodiscard]] constexpr bool append_json_member_key(output_type& output, std::string_view name)` | 单字节转义、带引号字符串（非法 UTF-8 替换为 `U+FFFD`）与 `,"name":` 成员键追加。字符串和键均可借用目标 `std::string`。键名含非法 UTF-8 时返回 `false` 并保留原输出。追加字符串或键时若分配失败，`std::string` 内容不变，异常上抛。自定义输出仅在键完整编码后收到一次 `append(std::string_view)`，须同步消费。 |
| `[[nodiscard]] bool read_json_hex4(std::string_view input, std::uint32_t& value) noexcept`<br>`[[nodiscard]] inline bool is_json_high_surrogate(std::uint32_t) noexcept` / `is_json_low_surrogate(std::uint32_t) noexcept`<br>`template <typename output_t_type> void append_json_utf8(output_t_type& output, std::uint32_t code_point)` | `\uXXXX` UTF-16 代理对与 UTF-8 码点写出原语 |
| `[[nodiscard]] std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded = nullptr)`<br>`template <typename escaped_budget_type> [[nodiscard]] inline std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded, escaped_budget_type&& consume_escaped_bytes)` | 解析引号字符串（无转义时零分配借用原输入；有转义且写入 `decoded` 时，若 `input` 与 `decoded` 缓冲区重叠在改写前同步抛 `std::invalid_argument`） |
| `[[nodiscard]] json_number_token scan_json_number_token(std::string_view input) noexcept`<br>`[[nodiscard]] bool skip_json_number_token(std::string_view& input) noexcept`<br>`template <typename number_t_type> [[nodiscard]] bool parse_json_number_value(std::string_view& input, number_t_type& value)` | RFC 8259 数字词法扫描与整数/有限浮点数精确解析。`parse_json_number_value` 成功时消费前导 JSON 空白和一个数字，保留后续分隔符；失败时 `input` 和 `value` 均不变。整数目标不接受小数或指数形式。 |
| `consume_json_array_elements(input, depth, visitor)`、`consume_json_object_members(input, depth, decoded_key, visitor[, consume_key_bytes])`、`consume_json_object_fields(input, depth, visitor[, consume_key_allocation])`、`skip_json_value` / `skip_json_array` / `skip_json_object`、`visit_json_object_fields(body, visitor)` | 单遍数组/对象遍历与子树跳过。`skip_json_value`、`skip_json_array`、`skip_json_object` 返回 `false` 时 `input` 保持原样（含前导空白），已扣的预算不退还。遍历时键预算回调抛出的异常原样传出。 |

<a id="api-json-value-h"></a>

### 12.4 `"ruvia/json_value.h"`

动态 JSON 叶子头：仅包含标量、视图、词法编解码与校验诊断头，不依赖模型容器或声明式 schema。`json_value` / `json_object` 持有原文，`json_value_view` / `json_object_view` 借用原文；前者适合留存或返回，后者适合在输入有效期间查询或立即编码。源码：[`ruvia-web/include/ruvia/json_value.h`](../ruvia-web/include/ruvia/json_value.h)

| 声明 | 契约 |
| --- | --- |
| `enum class json_node_kind : std::uint8_t { object, array, string, number, boolean, null }` | 动态 JSON 节点类别枚举（注意空值枚举名为 `null`） |
| `template <fixed_string tag_name, typename model_type> struct tagged_case final` | `tagged_variant` 的编译期分支描述符（`tag`、`type`；定义于本头，配合 `model_json.h` 中的 `tagged_variant` 使用） |
| `concept ruvia_tagged_variant`、`concept json_object_model` | 可辨识联合体与 JSON 对象模型概念（`ruvia_model` 与 `model_field_type` 定义于 [`"ruvia/model_scalars.h"`](#api-model-scalars-h)） |
| `template <typename T> class json_field_lookup final` | 三态字段查找结果（`status()` 返回 `unique_lookup_status`，`value() const&` / `take_value() &&` 返回 `std::optional<T>`） |
| `template <bool object_only, bool borrowed> class basic_json_token final` | 以下四种具名类型共用的动态令牌。`value` 接受任意 JSON 值，默认为 `null`；`object` 只接受对象，默认为 `{}`。均提供 `kind()`、`is_*()`、`view() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）。`parse` 返回 `tl::expected<令牌类型, model_parse_error>`，任一数值配额为 `0` 同步抛 `std::invalid_argument` |
| `json_value`、`json_object` | 仅移动。`parse(std::string_view \| std::string&&, model_parse_options = {})` 复制或接管根令牌，不含首尾空白。可从 `json_object_model` 构造。`clone() const` 深复制；`take_string() &&` 取出原文，独占完整根时可接管缓冲，否则复制当前切片 |
| `json_value_view`、`json_object_view` | `parse(borrowed_text, model_parse_options = {})` 保留输入的首尾空白，拒绝临时拥有型字符串。视图可复制，副本共享索引，不延长输入寿命。原文须保持有效、地址稳定且内容不变，直到最后一次使用 |
| `for_each_field(visitor)`、`for_each_element(visitor)`、`visit_pointer(pointer, visitor)` | 四类令牌均可遍历对象字段；仅 `json_value` 和 `json_value_view` 支持数组遍历与 RFC 6901 指针访问。访问者接收 `const json_value&` 或 `const json_value_view&`，与来源的所有权一致。回调参数引用只在调用期间有效 |
| `static json_value json_value::from(const T& value)` | 直接构造拥有数据的动态 JSON。接受 `model_field_type`、文本（含字符串字面量、`std::string` 和 `std::string_view`）、`nullptr` 及上述值的 `std::optional<T>`。空可选值和 `nullptr` 生成 `null`；文本始终生成字符串，不把内容当作 JSON 解析 |
| `std::optional<T> get<T>() const&`、`json_field_lookup<T> get<T>(std::string_view field) const&` | 严格读取根或字段。`T` 可为 `model_input_field` 或 `std::string`，后者只接受 JSON 字符串并解码转义，不是可声明的模型字段类型 |
| `std::optional<T> get_coerced<T>() const&`、`json_field_lookup<T> get_coerced<T>(std::string_view field) const&` | 读取目标与 `get` 相同，仅本次读取开启标量转换，也适用于模型和容器中的标量。两种读取都只接受左值，沿用来源预算和模型校验 |
| `append_json(output, token)`、`to_json(token)`、`json_model_codec<T>` | 四类令牌均满足 `json_serializable`；只有拥有型满足 `json_parsable`，可用 `parse_json<json_value>` / `parse_json<json_object>` |

拥有型 `parse` 与 `parse_json` 对文本视图和右值字符串采用相同的 `max_representation_bytes_` 预算。若接管缓冲会因多余容量超出预算，则只复制令牌。视图不复制原文，但索引与读取仍受预算约束。`get<json_value>()` / `get<json_object>()` 和对应的字段读取总是返回拥有型结果：拥有型来源可共享不可变文档，视图来源复制所选子树；类型不符或预算不足时值为空。

仅包含本头即可读取标量、文本、`model_bytes`、`uuid`、`decimal`、时间和动态令牌。使用模型容器时包含 [`"ruvia/model_containers.h"`](#api-model-containers-h)；使用 `RUVIA_MODEL`、`RUVIA_ENUM` 或 `tagged_variant` 时包含 [`"ruvia/model_json.h"`](#api-model-json-h)。`json_value::from` 同理。

`json_value::from` 与模型构造函数都在序列化时建立索引，无需先 `to_json` 再 `parse`。序列化使用正式字段名而非输入别名，遵循 `RUVIA_STRINGIFY_INT64`、`RUVIA_OMIT_EMPTY`、`RUVIA_EMIT_NULL` 等字段策略；非有限浮点数写为 `null`。必填字段未赋值抛 `std::logic_error`，枚举值未映射或日期年份越界抛 `std::invalid_argument`，超过索引深度或偏移范围抛 `std::length_error`。

**`get_coerced<T>` 转换表**（列为输入 JSON 类型）：

| 目标 `T` | 字符串 | 数字 | 布尔值 |
| --- | --- | --- | --- |
| `model_string` / `std::string` | 解码后的原文 | 保留数字原文，包括指数、尾零和负号 | `"true"` / `"false"` |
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

### 12.5 `"ruvia/model_rules.h"`

独立的声明式与命令式校验规则原语头：仅依赖 `"ruvia/validation_issue.h"`、`"ruvia/model_scalars.h"`、`"ruvia/fixed_string.h"` 与 `"ruvia/utf8.h"`，零 `json_value.h` / `json_codec.h` / `model_base` 依赖，可独立用于命令式 `validator` 校验或组合进 `model_schema.h`。源码：[`ruvia-web/include/ruvia/model_rules.h`](../ruvia-web/include/ruvia/model_rules.h)

- **校验规则与命令式校验**：`validation_rule` 概念与 `min_rule` / `max_rule`（`RUVIA_MIN` / `RUVIA_MAX`，**编译期拒绝 `ruvia::model_string`**，仅限非 `bool` 数值、`decimal`、`model_bytes`、`model_array`、`model_boxed_array`、只读 `span`、`model_map`）、`gt_rule` / `lt_rule`（`RUVIA_GT` / `RUVIA_LT`）、`min_bytes_rule` / `max_bytes_rule`（`RUVIA_MIN_BYTES` / `RUVIA_MAX_BYTES`，同时支持文本与 `ruvia::model_bytes`）、`min_chars_rule` / `max_chars_rule`（`RUVIA_MIN_CHARS` / `RUVIA_MAX_CHARS`，按 UTF-8 码点计数）、`not_empty_rule`（`RUVIA_NOT_EMPTY`）、`uuid_rule`（`RUVIA_UUID`）、`one_of_rule`（`RUVIA_ONE_OF`）、`email_rule`（`RUVIA_EMAIL`、`is_email_like`）、`pattern_rule`（`RUVIA_PATTERN`、`matches_pattern`）、`custom_rule`（`RUVIA_CUSTOM`）、`each_rule`（`RUVIA_EACH`，限 `model_array` / `model_boxed_array` / 只读 `span` / `model_map`）、`rules<...>` 与 `model_issue_sink`；`class validator final` 提供 `add(field, code, message)`、`required(opt, field, msg = ...)`、`range(value_or_opt, field, min, max, msg = ...)`、`one_of(value_or_opt, field, allowed, msg = ...)`、**`template <typename value_or_optional_type, validation_rule... rule_types> validator& check(const value_or_optional_type& value, std::string_view field, rule_types... rules_value) & RUVIA_LIFETIMEBOUND`**（注意实参顺序为 **`(value, field, rules...)`**，规则按值传入如 `v.check(name, "name", ruvia::min_chars_rule<2, "too short">{})`，`model_issue_sink::check` 签名一致）、`ok()`、`issues() const&`（`const&& = delete`）、`take_issues() &&`。

<a id="api-model-schema-h"></a>

### 12.6 `"ruvia/model_schema.h"`

声明式模型的公开 schema 构件：命名策略枚举 `naming_convention`、CRTP 宿主 `model_base`、字段描述符、字段与模型级选项与 `validate_model`（公开包含 `"ruvia/model_rules.h"` 与 `"ruvia/model_scalars.h"`，**零 `json_value.h` / `json_codec.h` / `model_containers.h` / Form 依赖**）。全部 `RUVIA_*` 宏都只展开为这些公开构件，下游可不经宏直接组合同等能力。源码：[`ruvia-web/include/ruvia/model_schema.h`](../ruvia-web/include/ruvia/model_schema.h)

```cpp
struct signup final : ruvia::model_base<signup,
    ruvia::required_field<"email", ruvia::model_string, ruvia::field_wire_name<"emailAddress">, ruvia::email_rule<"bad email">>,
    ruvia::optional_field<"tags", ruvia::model_array<ruvia::model_string>, ruvia::each_rule<ruvia::min_bytes_rule<2, "too short">>>> {};
// 等价宏：RUVIA_MODEL(signup,
//     RUVIA_REQUIRED_FIELD_NAME("emailAddress", email, ruvia::model_string, RUVIA_EMAIL("bad email")),
//     RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>, RUVIA_EACH(RUVIA_MIN_BYTES(2, "too short"))));
```

- **模板模型**：在 `template <typename T>` 后用 `RUVIA_TEMPLATE_MODEL(name, name<T>, ...)` 声明模型模板；第二个实参是完整的派生类型，后续字段声明与 `RUVIA_MODEL` 相同。
- **常量默认值与初值**：`RUVIA_DEFAULT_VALUE("ok")` 在解析时补齐缺失字段，`RUVIA_INITIAL_VALUE(3U)` 在默认构造时提供初值。支持标量、枚举、`nullptr` 和字符串字面量，适用于多个翻译单元共用的模型头。
- **线面字段名**：`RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...)` 与 `RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...)` 分别声明必填、可选字段，并显式指定线面名（`field_wire_name`）。
- **模型宿主、描述符与取值/抛错契约**：`model_base<Derived, Items...>`（`RUVIA_MODEL(...);`，调用点末尾加 `;`）、`field_descriptor`（`required_field` / `optional_field`）、`field_value_view<T>`（提供 `.value_or(fallback)`，与 `std::optional<T>::value_or` 对齐）、`model_field_slot`、`visit_model_fields(model, visitor)` 与 `validate_model(model, out)`。`model_base` 提供 `.clone()`、事务性移动（自包含移动抛 `std::invalid_argument`）、`operator==`（只读 `span` 按元素比较）、`is_present<"f">()`、`is_null<"f">()`、`has_value<"f">()`、`optional<"f">() const&`（对 `required && !nullable` 返回 `field_value_view<T>`，其余返回 `const std::optional<T>&`）、`set<"f">(v)`、`set_null<"f">()` / `set<"f">(nullptr)`（编译期要求 `RUVIA_NULLABLE`；`json_object` 非可空字段设置 JSON `null` 同步抛 `std::invalid_argument`，而通用 `json_value` 字段本身可承载任意 JSON 节点故允许持有 JSON `null` 令牌）、`ensure<"f">()`（编译期禁止用于 `json_value`、动态 JSON 视图、只读 `span` 和实体视图字段）、`reset<"f">()`（编译期仅限 `!required` 可选字段）、`get<"f">() const&` 与 `take<"f">() &&`。
  - **`RUVIA_DEFAULT` vs `RUVIA_INITIAL` 与 `get<"f">()` / `take<"f">()` 契约**：当字段满足 `(required || has_default) && !nullable` 时，`get<"f">() const&` 返回 `const T&`、`take<"f">() &&` 返回 `T`——**但 `RUVIA_DEFAULT` 仅在解析缺失线面字段时回填，默认构造时不填充**！因此对**默认构造但尚未赋值的 `RUVIA_REQUIRED_FIELD`（无 `RUVIA_INITIAL`）、默认构造的带 `RUVIA_DEFAULT` 的 `RUVIA_OPTIONAL_FIELD`、或 `std::move(m).take<"f">()` 移走之后的字段**调用 `get<"f">()` 或 `take<"f">()`，**一律同步抛 `std::logic_error("model field has no value")`**（序列化未赋值的必填非空字段同样抛 `std::logic_error`）。反之，`RUVIA_REQUIRED_FIELD` + `RUVIA_INITIAL` 在默认构造时即填入初值且 `get<"f">()` 返回 `const T&`；`RUVIA_OPTIONAL_FIELD` + `RUVIA_INITIAL` 在默认构造时填入初值（`has_value() == true`），但因解析缺失线面字段时不触发 `RUVIA_INITIAL`，其 `get<"f">()` 返回 `const std::optional<T>&`。
  - **显式出现性（`is_present`）**：`is_present<"f">()` 表示该字段是否被输入解析或业务代码显式赋值（含显式 `null`）：线面解析命中、`set<"f">(...)`、`set_null<"f">()` 与 `ensure<"f">()` 在成功后将 `is_present<"f">()` 置为 `true`；`reset<"f">()` 将值与 `is_present<"f">()` 一并清除；`RUVIA_DEFAULT` 与 `RUVIA_INITIAL` 仅填充默认值而不置位 `is_present<"f">()`（使 `apply_model_patch` 能精确应用线面输入与业务侧 `.set` 补充字段，同时绝不把缺席字段的 schema 默认值回填覆盖到数据库实体）。`has_value<"f">()` 表示当前有非 `null` 值。
  - **取出字段的所有权**：`std::move(m).take<"f">()` 移出拥有型值；对视图只移出视图，不复制外部数据或延长其寿命。
- **命名枚举、字段与模型级选项及编译期互斥约束**：`enum class naming_convention : std::uint8_t { identity, camel_case }`；`field_default`（`RUVIA_DEFAULT`）、`field_initial`（`RUVIA_INITIAL`）、`field_nullable`（`RUVIA_NULLABLE`）、`field_omit_empty`（`RUVIA_OMIT_EMPTY`）、`field_emit_null`（`RUVIA_EMIT_NULL`）、`field_stringify_int64`（`RUVIA_STRINGIFY_INT64`）、`field_decimal_number`（`RUVIA_DECIMAL_NUMBER`）、`field_bytes_encoding`（`RUVIA_BYTES_BASE64` / `_BASE64URL` / `_HEX`）、`field_aliases`（`RUVIA_ALIAS`）、`field_wire_name`、`model_naming_option`（`RUVIA_MODEL_NAMING`）、`model_validate_option`（`RUVIA_MODEL_VALIDATE`，回调接收 `(const Model&, validator&)` 或 `(const Model&, model_issue_sink&)`）。**编译期 `static_assert` 约束**：`RUVIA_DEFAULT` 禁止用于 `RUVIA_REQUIRED_FIELD` 且禁止与 `RUVIA_INITIAL` 同设；`RUVIA_EMIT_NULL` 禁止与 `RUVIA_OMIT_EMPTY` 同设；同一字段上任一选项宏最多出现一次；同一模型最多一个 `RUVIA_MODEL_NAMING`（允许多个 `RUVIA_MODEL_VALIDATE`）；`RUVIA_STRINGIFY_INT64` 仅限 `int64_t`/`uint64_t`；`RUVIA_DECIMAL_NUMBER` 仅限 `decimal`；`RUVIA_BYTES_*` 仅限 `model_bytes`、`model_array<model_bytes>` 或只读 `model_bytes` 的 `span`；`json_value`/`json_object` 字段禁止附加字段级校验规则；全部有效线面字段名与 `RUVIA_ALIAS` 别名须非空、良构 UTF-8 且全模型互不重复。

<a id="api-model-json-h"></a>

### 12.7 `"ruvia/model_json.h"`

`tagged_variant` 定义，以及声明式模型与富值类型的 JSON 序列化、解析及声明式 schema 类型（`RUVIA_MODEL` / `RUVIA_ENUM` / `tagged_variant`）的 `json_value::get<T>` / `json_object::get<T>` 编解码实例化（不含 `http_header.h` 与 `url_encoding.h` 依赖）。源码：[`ruvia-web/include/ruvia/model_json.h`](../ruvia-web/include/ruvia/model_json.h)

| 声明 | 契约 |
| --- | --- |
| `ruvia::tagged_variant<TagField, tagged_case<Tag, Model>...>` | 基于内嵌鉴别器字段 `TagField`（如 `"type"`）的单遍可辨识联合体：默认构造首分支，提供 `explicit tagged_variant(alt_type&&)`、仅移动语义（自包含移动同步抛 `std::invalid_argument`）、`.clone()`、`index()`、`tag()`、`is<M>()`、`get_if<M>() &` / `get_if<M>() const&`、`get<M>() &` / `get<M>() const&`、`emplace<M>(args...) &`、`visit(fn) &` / `visit(fn) const&`（`get_if` / `get` / `visit` 删除 `const&&` 重载，`emplace` 为 `&` 限定）与默认 `operator==`；JSON 解析按鉴别器值路由到具体 `RUVIA_MODEL` 分支，序列化自动注入鉴别器字段（若模型自身声明了同名字段则强制其值与活跃分支 `tag()` 一致，否则抛 `std::invalid_argument`） |
| `to_json(value)`、`append_json(std::string& out, value)` | 序列化任意 `model_field_type`（模型、`tagged_variant`、标量、富值类型、`model_array`、`model_boxed_array`、只读 `span`、`model_map`、动态 JSON 令牌及视图）；未赋值必填字段抛 `std::logic_error`，未映射 `RUVIA_ENUM` 或越界年份 `civil_date` / `utc_*` 抛 `std::invalid_argument` |
| `parse_json<T>(std::string_view, model_parse_options = {})` | 拥有型解析：本地 `options` 含 `0` 配额同步抛 `std::invalid_argument`；否则返回 `tl::expected<T, model_parse_error>`（未知字段拒绝模式收集对象内**全部**未知字段路径；遇到 JSON 语法错误或耗尽解析预算时返回 `invalid_format` 且不返回中途结构诊断） |
| `from_json<T>(token[, model_parse_options options])` | 从 `json_value`、`json_object` 或其视图解析任意满足 `model_input_field<T>` 的拥有型值（标量、容器、`RUVIA_MODEL`、`tagged_variant` 等）。单参重载完整继承令牌的剩余解析预算与 `coerce_scalars_` 等解析选项；双参重载同步校验 `options`（`0` 配额抛 `std::invalid_argument`）并与剩余预算按**只紧不松（`min` / `\|\|`）**合并 |
| `json_model_codec<T>`（`model_field_type<T>`） | 支持序列化；仅 `model_input_field<T>` 支持解析。仅供输出的视图（如 `model_string_view`、只读 `span` 和动态 JSON 视图）以及递归含有它们的模型、容器或 `tagged_variant` 不能作为 `parse_json`、`from_json`、`get<T>` / `get_coerced<T>`、表单解析或请求绑定的目标。 |

<a id="api-model-form-h"></a>

### 12.8 `"ruvia/model_form.h"`

声明式模型 `RUVIA_MODEL` 的 `application/x-www-form-urlencoded` 表单编解码与校验入口。源码：[`ruvia-web/include/ruvia/model_form.h`](../ruvia-web/include/ruvia/model_form.h)

| 声明 | 契约 |
| --- | --- |
| `template <ruvia_model Model> tl::expected<Model, model_parse_error> parse_form(std::string_view body, model_parse_options options = {})` | 拥有型 URL 表单解析：按 `url_decode_mode::form` 解码键值，施加 `options` 的元素总数、扫描键值对与表示字节配额（`0` 配额抛 `std::invalid_argument`），强制 `ruvia::model_string` 为合法 UTF-8 且不含内嵌 `'\0'`，支持标量、`model_bytes`（按字段 `RUVIA_BYTES_*` 编码，默认 Base64）、`model_array<T>` 重复键收集、`options.reject_unknown_fields_` 未知字段拒绝、可选 `options.bracket_notation_`（`qs`/PHP/Express 风格嵌套方括号，如 `filter[0][key]=email`、`group_id[]=1`、`tls[sni]=a.com`，受深度/元素/字节配额与路径冲突保护）、默认值回填与全部声明式校验规则 |
| `template <ruvia_model Model> void append_form(std::string& output, const Model& model)`、`template <ruvia_model Model> std::string to_form(const Model& model)`、`form_model_codec<Model>`、`concept form_serializable` | 将扁平 `RUVIA_MODEL`（标量、`model_bytes`、标量数组/只读 `span`）编码为 `application/x-www-form-urlencoded` 文本（跳过未设置与 `null` 字段；未赋值必填字段抛 `std::logic_error`，含嵌套对象/动态 JSON 等非扁平字段的模型不满足 `form_serializable`） |

<a id="api-validation-issue-h"></a>

### 12.9 `"ruvia/validation_issue.h"`

纯值领域校验诊断、模型解析选项/错误与 JSON 编解码概念叶子头，无条件安装；`http_error.h`、`context.h`、`http_client.h`、`jwt.h` 等可直接包含本头而不引入完整模型编解码模板。源码：[`ruvia-web/include/ruvia/validation_issue.h`](../ruvia-web/include/ruvia/validation_issue.h)

| 声明 | 契约 |
| --- | --- |
| `inline constexpr std::size_t max_validation_text_bytes = 1024;` | 单个诊断文本字段（`field_`、`code_`、`message_`）的最大 UTF-8 字节数 |
| `struct validation_issue_options final { borrowed_text field_{}; borrowed_text code_{}; borrowed_text message_{}; };` | `validation_issue` 构造入参（借用视图，构造期复制并截断） |
| `class validation_issue final` | 由 `explicit validation_issue(validation_issue_options)` 构造，对三项文本应用 `utf8_prefix(..., max_validation_text_bytes)` 保持良构 UTF-8；支持拷贝/移动构造与赋值、默认 `operator==`；提供 `field()` / `code()` / `message()` 左值视图访问器（`RUVIA_LIFETIMEBOUND`，`const&& = delete`） |
| `using borrowed_validation_issues = borrowed_span<validation_issue>;` | 校验问题列表借用视图（编译期拒绝临时拥有型容器） |
| `struct model_parse_options final` | `max_array_elements_{64 * 1024}`、`max_representation_bytes_{16 * 1024 * 1024}`、`max_scanned_tokens_{512 * 1024}`、`reject_unknown_fields_{false}`、`reject_duplicate_keys_{false}`、`coerce_scalars_{false}`、`bracket_notation_{false}`。开启 `reject_duplicate_keys_` 时，动态 JSON 各层对象按解码后的成员名判重；开启 `coerce_scalars_` 时，JSON 模型单遍解析允许安全无歧义的 `string`/`bool`/数字互转（转换失败仍报 `invalid_type`）；开启 `bracket_notation_` 时，表单与查询字段支持 `qs`/PHP 风格嵌套方括号。任一数值配额传入 `0` 在调用边界抛 `std::invalid_argument` |
| `class model_parse_error final` | `enum class code_type : std::uint8_t { invalid_format, validation_failed }`、`explicit model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues = {})`（可拷贝、`noexcept` 移动）、`code() const noexcept`、`message() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）、`issues() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）、`take_message() && noexcept`、`take_issues() && noexcept` |
| `template <typename T> struct json_model_codec;`、`concept json_serializable`、`concept json_parsable` | 模型与动态 JSON 编解码定制点及公开序列化/解析概念 |

<a id="api-model-binding-h"></a>

### 12.10 `"ruvia/model_binding.h"` —— 请求媒体类型判定与模型绑定中间件

源码：[../ruvia-web/include/ruvia/model_binding.h](../ruvia-web/include/ruvia/model_binding.h)

**定位要点**

- **绑定来源**：在控制器、路由组或显式 `router` 的路由上声明下表中的模型校验器。校验成功后，处理器在 `buffered_context&`、`stream_context&` 或升级路由的上下文和会话参数后，以 `const T&` 借用模型，引用在本次处理器调用期间有效。
- **编译期匹配**：有多个模型时，参数顺序按控制器、外层组、内层组、路由排列，同层按修饰器的书写顺序排列（`route_group<GroupModels...>` 与 `RUVIA_GROUP_BEGIN` 具有完全一致的编译期签名校验）。仅需校验时，处理器可省略全部模型参数。
- **输入类型**：声明式绑定器与手动读取均要求 `T` 为无 cv 限定、非引用的 `model_input_field`，不允许含 `model_string_view` 或只读 `span` 等仅输出字段。`json_body<T>` 和 `read_json<T>()` 可解析标量、数组等 JSON 根值；其他来源均要求 `RUVIA_MODEL`。条件读取方法沿用对应来源的类型约束。
- **正文优先，空正文才取查询**：`request_input<T, options, status>` 与 `c.read_input<T>(operation, parse_options)` 先沿用 `read_body_text_view()` 的正文读取、解码、缓存和大小限制。成功读到的解码后正文为零字节时，不论 `Content-Type` 是否匹配，都只绑定查询；没有查询时按空字段集应用默认值和必填校验。非空正文（包括空白、`{}`）只按 `Content-Type` 解析 JSON 或表单，不用查询补字段；读取、解码、超限、媒体类型、语法或校验错误均不改用查询。不要在它之前流式消费正文，已消费的字节不会重放。只需查询时用 `query_model<T, options, status>`，它不读正文；只接受正文时用 `body_model<T, options, status>` 或 `c.read_body_model<T>()`。
- **统一解析选项**：路由用 `constexpr` 的 [`model_parse_options`](#api-validation-issue-h) 作第二个模板实参；手动读取把同一组选项传给 `request_model_parse_options::parse_`。三项配额均须为正。默认忽略未知字段，`reject_unknown_fields_ = true` 时收集并拒绝未知字段。`coerce_scalars_` 控制 JSON 标量转换；`bracket_notation_` 控制表单和查询的嵌套键解析。默认严格请求目标策略下，查询里的 `[` 和 `]` 须分别写成 `%5B` 和 `%5D`。读取查询原文用 `c.request().raw_query()`。
- **传输失败不是绑定错误**：请求断连、流重置和读取取消继续抛异常，不作为 `request_bind_error` 或 400 交给错误处理器。
- **媒体类型与字符集防线**：`is_json_media_type` 同时接受 `application/json` 与结构化后缀 `application/*+json`（RFC 6838 §4.2.8，如 `application/problem+json`、`application/vnd.api+json`）；`is_form_urlencoded_media_type` 接受 `application/x-www-form-urlencoded`。两者均要求合法 `Content-Type` 语法，且显式提供 `charset` 参数时仅允许 `utf-8`（大小写不敏感），不匹配时报告 `415`（`request_bind_error_code::unsupported_media_type`）。
- **强类型校验状态码**：NTTP `validation_error_status` 仅接受 4xx/5xx `http_status_code`（编译期 `consteval` 拦截非错误状态码），默认 `http_status::bad_request`。结构、字段与规则校验失败可改为 `http_status::unprocessable_content`（422）；无校验问题的格式错误仍为 400，正文超限仍为 413，不支持的媒体类型或内容编码仍为 415。绑定中间件经 `co_await c.respond_error(...)` 将 [`request_bind_error`](#api-http-error-h) 及其 `validation_issues` 交付错误处理器。

```cpp
#include "ruvia/controller.h"
#include "ruvia/model_binding.h"

RUVIA_MODEL(create_user_req,
    RUVIA_REQUIRED_FIELD(username, ruvia::model_string, RUVIA_MIN_CHARS(3, "too short"), RUVIA_MAX_BYTES(64, "too long")),
    RUVIA_OPTIONAL_FIELD(age, std::uint16_t, RUVIA_MIN(13, "underage")));

RUVIA_MODEL(page_query,
    RUVIA_OPTIONAL_FIELD(limit, std::uint32_t, RUVIA_DEFAULT(20U), RUVIA_MAX(100, "max 100")),
    RUVIA_OPTIONAL_FIELD(ids, ruvia::model_array<std::uint32_t>));

constexpr ruvia::model_parse_options create_options{.reject_unknown_fields_ = true};
constexpr ruvia::model_parse_options page_options{
    .reject_unknown_fields_ = true,
    .coerce_scalars_ = true,
    .bracket_notation_ = true,
};

class user_api_controller final {
public:
    RUVIA_ROUTES_BEGIN(user_api_controller)
    RUVIA_POST("/users", create, ruvia::json_body<create_user_req, create_options, ruvia::http_status::unprocessable_content>);
    RUVIA_GET("/users", list, ruvia::query_model<page_query, page_options, ruvia::http_status::unprocessable_content>);
    RUVIA_POST("/users/search", list, ruvia::request_input<page_query, page_options, ruvia::http_status::unprocessable_content>);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c, const create_user_req& body) {
        co_return c.json(body, {.status_ = ruvia::http_status::created});
    }
    ruvia::task<ruvia::http_response> list(ruvia::buffered_context& c, const page_query& q) {
        co_return c.json(q);
    }
};
```

例如，空正文 `POST /users/search?limit=5&ids%5B%5D=7&ids%5B%5D=8` 绑定为 `{"limit":5,"ids":[7,8]}`。同一 URL 若携带 JSON 正文 `{"limit":"10"}`，则绑定为 `{"limit":10}`，不合并查询里的 `ids`；若正文为 `{"limit":101}`，则触发上限校验，返回 422。

若改由处理器手动解析，移除该路由的 `request_input` 和对应模型参数，在处理器中使用同一组选项：

```cpp
auto page = co_await c.read_input<page_query>({}, {
    .parse_ = page_options,
    .validation_error_status_ = ruvia::http_status::unprocessable_content,
});
if (!page) {
    co_return c.error_response(page.error());
}
co_return c.json(*page);
```

| 符号 / 声明 | 说明 |
| --- | --- |
| `enum class validation_target : std::uint8_t` | `json`、`form`、`body`、`query`、`param`、`header`、`cookie`、`input` |
| `struct validation_error_status final` | 结构化 NTTP 包装：`std::uint16_t raw_value_{http_status::bad_request.value()}`、`consteval validation_error_status(http_status_code)`（仅允许 4xx/5xx 状态码）、`[[nodiscard]] constexpr http_status_code status() const noexcept` |
| `struct request_model_parse_options final` | 定义于 `context.h`：`parse_`（`model_parse_options`）、`validation_error_status_`（`http_status_code`，默认 `http_status::bad_request`，非 4xx/5xx 抛 `std::invalid_argument`） |
| `[[nodiscard]] bool is_json_media_type(std::string_view content_type) noexcept` | 判定 `application/json` 或 `application/*+json` 且无非 UTF-8 `charset` |
| `[[nodiscard]] bool is_form_urlencoded_media_type(std::string_view content_type) noexcept` | 判定 `application/x-www-form-urlencoded` 且无非 UTF-8 `charset` |
| `template <validation_target target, typename T, model_parse_options options = model_parse_options{}, validation_error_status error_status = http_status::bad_request> class request_model_binder final` | 统一路由模型绑定中间件主模板：`using ruvia_validation_body_type = T;`、`[[nodiscard]] task<void> invoke(context& c, next& next_value);`。以下别名共享后三个模板参数及默认值，输入类型不符合来源要求或解析配额含零时编译失败 |
| `json_body<T, options, error_status>` | 仅 JSON 请求体，允许标量、数组、模型、`tagged_variant`、`json_value`、`json_object` 等满足输入约束的根值 |
| `form_body<T, options, error_status>` | 仅 `application/x-www-form-urlencoded` 请求体 |
| `body_model<T, options, error_status>` | 按 `Content-Type` 分派 JSON（含 `application/*+json`）或表单，不使用查询，其他媒体类型返回 415 |
| `request_input<T, options, error_status>` | 非空正文同 `body_model`，成功解码到空正文时按 `query_model` 解析。两种来源共用解析选项和校验状态码 |
| `query_model<T, options, error_status>` | URL 查询参数 |
| `path_model<T, options, error_status>` | 路由路径参数 |
| `header_model<T, options, error_status>` | 请求头，字段名按 ASCII 大小写无关匹配 |
| `cookie_model<T, options, error_status>` | 请求 Cookie，字段名区分大小写 |

<a id="api-json-builder-h"></a>

### 12.11 `"ruvia/json_builder.h"` —— 可变 JSON 与合并补丁

源码：[../ruvia-web/include/ruvia/json_builder.h](../ruvia-web/include/ruvia/json_builder.h)

- **构造与修改**：`mutable_json::object()` 和 `mutable_json::array()` 创建拥有数据的对象与数组；构造函数直接支持标量、`model_string`、动态 JSON 令牌/视图（`json_value`、`json_object`、`json_value_view`、`json_object_view`）以及任意 `json_object_model`（`RUVIA_MODEL` / `tagged_variant`），并将对象与数组节点物化为可直接就地编辑的容器（保留原始数值令牌的文本精度）。对象用 `set()`、`set_null()`、`erase()` 修改，`contains()`、`find()` 查找；数组用 `push_back()` 追加。
- **输出**：`to_json_string()` 返回字符串，`append_to(output)` 追加到已有缓冲，也可以使用 `to_json()` 与 `append_json()`。`to_json_value(options)` 与 `to_json_object(options)` 生成可读取的动态 JSON。
- **合并补丁**：`json_merge_patch(target, patch, options = {})` 接受同一根类别的一对令牌，拥有型与视图可混用，返回拥有型 `json_value` 或 `json_object`。对象递归合并，值为 `null` 的成员删除对应键，数组等非对象补丁整体替换目标（[RFC 7396 §2](https://www.rfc-editor.org/rfc/rfc7396.html#section-2)）。补丁键重复、目标中待修改的键不唯一或结果超出预算时抛 `std::runtime_error`。完整替换和空补丁也检查预算。宽松模式保留未修改的重复键，严格模式见 [`model_parse_options`](#api-validation-issue-h)。

---

<a id="web-jwt"></a>

## 13. JWT

本章覆盖对称 HMAC（HS256 / HS384 / HS512）与非对称 PEM（RS256 / ES256 / EdDSA）JWT 的签发、单密钥与按 `"kid"` 索引的多密钥轮换验证、无签名解码、Bearer 令牌提取以及面向 `RUVIA_MODEL` 的结构化声明编解码。`"ruvia/jwt.h"` 与 `"ruvia/jwt_model.h"` 均作为 `ruvia::web` 基础能力无条件编译与安装。

<a id="api-jwt-h"></a>

### 13.1 `"ruvia/jwt.h"` —— JWT 签发与验证（HMAC / 非对称与多密钥轮换）

源码：[../ruvia-web/include/ruvia/jwt.h](../ruvia-web/include/ruvia/jwt.h)
无条件安装（仅依赖 `"ruvia/borrowed_text.h"`、`"ruvia/crypto.h"` 与 `"ruvia/validation_issue.h"`，不引入声明式模型 schema；结构化 `RUVIA_MODEL` 声明见 [13.2 `"ruvia/jwt_model.h"`](#api-jwt-model-h)）。
示例：[../examples/auth_jwt.cpp](../examples/auth_jwt.cpp)。

#### 13.1.1 定位要点

- **算法与封闭凭据**：支持对称 HMAC（`jwt_hmac_algorithm`：`hs256`、`hs384`、`hs512`）与非对称 PEM 签名（`asymmetric_signature_algorithm`：`rs256`、`es256`、`eddsa`）。签发凭据 `jwt_signing_key`（`std::variant<jwt_hmac_key, jwt_asymmetric_private_key>`）、单条验证密钥 `jwt_verification_key`（`std::variant<jwt_hmac_key, jwt_asymmetric_public_key>` + `key_id_`）与验证器 `jwt_verifier`（`std::variant<jwt_hmac_key, jwt_asymmetric_public_key, borrowed_span<jwt_verification_key>>`）全部使用封闭 `std::variant` 建模，从类型系统根除对称/非对称/多密钥字段并列混用与算法混淆攻击。
- **密钥要求与多密钥轮换**：HMAC 密钥遵循 RFC 7518 §3.2（HS256 ≥ 32、HS384 ≥ 48、HS512 ≥ 64 字节）；非对称签发/验签分别使用 PEM 编码私钥/公钥（RSA ≥ 2048 bit、ES256 限 P-256、EdDSA 为 Ed25519）。`jwt_verifier::key_set(keys)` 按 JOSE `"kid"` 路由验证凭据（`key_id_` 须在集合内互不重复）。
- **验签前大小防线**：`jwt_verify_options::max_token_bytes_` 与 `decode_jwt_unverified(..., max_token_bytes)` 默认限制完整线上令牌不超过 `default_max_jwt_token_bytes`（16 KiB；传入 `0` 同步抛 `std::invalid_argument`），并在调用 OpenSSL 验签或 Base64url 解码前校验 JOSE Header 上界（`max_jwt_header_bytes = 4 KiB`）与定长算法签名段字节数。
- **统一结果入口**：`sign_jwt` 返回 `tl::expected<std::string, jwt_error>`；`verify_jwt` / `decode_jwt_unverified` 均返回 `tl::expected<jwt_payload, jwt_error>`，签名、密钥、声明与令牌数据错误以 `jwt_error` 值返回（本地传入 `max_token_bytes == 0` 抛 `std::invalid_argument`，内存分配失败传播 `std::bad_alloc`）。
- **精确时间**：`exp` / `nbf` / `iat` 以 `jwt_numeric_date` 精确十进制保存，验证直接比较 NumericDate 与当前时间，不经宿主时间点转换。
- **自有载荷**：`jwt_payload` 与 `jwt_numeric_date` 独立拥有解码内容（含解析出的 `algorithm()` 与 `key_id()`），不借用输入 token；其视图与指针不能跨越 payload 的移动或销毁。

#### 13.1.2 使用指引

```cpp
#include "ruvia/jwt.h"

// 签发：claims_ 借用具名数组（拒绝临时容器与花括号列表）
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
if (!signed_token) {
    // signed_token.error() 为 jwt_error（code() / message()）
}

// 验证：返回 tl::expected<jwt_payload, jwt_error>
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

- **注册声明**：`iss` / `sub` / `aud` / `jti` 仅在对应选项非空时写入；`iat` 总是写入；`exp` 在 `expires_in_` 有值时写入（默认 1 小时，置 `std::nullopt` 则不写）；`nbf` 在 `not_before_delay_` 有值时写入。
- **取整**：偏移为零（含 `iat`）时当前时间向下取整到整秒；正偏移时 `当前时间 + 偏移` 向上取整到整秒；负偏移返回 `jwt_error_code::invalid_options`。
- **自定义声明与 `kid`**：自定义声明值写为 JSON 字符串；名称须非空、合法 UTF-8、互不重复，且不得为注册声明名（`iss`、`sub`、`aud`、`jti`、`exp`、`nbf`、`iat`）；`key_id_` 若非空亦须为合法 UTF-8；密钥长度不足或 PEM 非法返回 `invalid_key`。

**验证顺序与错误码（`verify_jwt`）**

| 步骤 | 失败时的 `jwt_error_code` |
| --- | --- |
| 1. 本地边界与选项校验：`max_token_bytes_ == 0` **同步抛 `std::invalid_argument`**；`leeway_` 非负、`expiration_claim_` 合法、`key_` 凭据合法且多密钥 `jwt_verifier::key_set` 非空、`key_id` 良构唯一 | `invalid_options` / `invalid_key` |
| 2. 令牌总长不超过 `max_token_bytes_`、三段式结构（两处 `.` 分隔）与签名段 Base64url 解码；JOSE Header 编码长度不超过 `max_jwt_header_bytes`（4 KiB）；定长 HMAC / ES256 / EdDSA 或 RS256 签名段字节数合法 | 超 `max_token_bytes_` / 非三段式 / Base64url 解码失败 / HMAC 输入超 `hmac_max_input_size` → `malformed_token`；JOSE Header 超 `max_jwt_header_bytes` → **`invalid_header`**；签名段字节长度不符 → **`signature_mismatch`** |
| 3. 签名与 JOSE Header 验证：单密钥模式先验签（HMAC 常数时间比较或非对称 PEM 验签）再解析 Header 校验 `"alg"`、唯一键、非空 `"kid"` 并拒绝 `"crit"`/`"b64"`；多密钥模式（`jwt_verifier::key_set`）先解码校验 Header、按 `"kid"` 查表匹配密钥、强制 `"alg"` 与条目绑定凭据算法一致后再验签 | `malformed_token` / `invalid_header` / `unknown_key_id` / `algorithm_mismatch` / `signature_mismatch` / `invalid_key` / `crypto_failure` |
| 4. 载荷：Base64url 解码 | `malformed_token` |
| 5. 载荷：JSON 语法、声明名唯一、注册声明类型正确 | `invalid_payload` |
| 6. `expiration_claim_ = require` 且无 `exp` | `missing_claim` |
| 7. `exp <= now - leeway_`（RFC 7519 §4.1.4：相等即已过期） | `expired` |
| 8. `nbf > now + leeway_`（§4.1.5：相等即已生效） | `not_yet_valid` |
| 9. `issuer_` 非空且与 `iss` 不等 | `claim_mismatch` |
| 10. `subject_` 非空且与 `sub` 不等 | `claim_mismatch` |
| 11. 受众：`audience_` 非空时须为令牌 `aud` 之一；`audience_` 为空时携带 `aud` 的令牌一律拒绝（RFC 7519 §4.1.3） | `claim_mismatch` |

- **时钟容差**：`leeway_` 仅用于补偿实际时钟偏差，通常不超过几分钟；负值返回 `jwt_error_code::invalid_options`。
- **非字符串自定义声明**：数字、布尔、`null`、数组与对象形式的自定义声明随载荷一起做语法与唯一性检查，然后按 RFC 7519 §4 忽略，不导致拒绝；仅字符串值经 `claims()` / `claim(name)` 暴露。
- **无签名解码**：`decode_jwt_unverified` 仅执行三段分割、Header 解析（`"alg"` 任意非空字符串、可选非空 `"kid"`、拒绝 `"crit"`/`"b64"`）与载荷解析，不校验签名、算法与时间声明；结果不可作为认证依据。

**Bearer 提取（`extract_bearer_token`）**：方案名大小写不敏感，后跟一个或多个空格；令牌须符合 RFC 6750 §2.1 `b64token`（`1*( ALPHA / DIGIT / "-" / "." / "_" / "~" / "+" / "/" ) *"="`）。其他方案或含该语法以外字符（如空格、逗号）的令牌返回 `std::nullopt`。返回值借用实参。

#### 13.1.3 枚举与常量

- **`inline constexpr std::size_t default_max_jwt_token_bytes = 16 * 1024;`** / **`max_jwt_header_bytes = 4 * 1024;`**：默认线上令牌字节上限与 JOSE Header 字节上限。
- **`enum class jwt_hmac_algorithm : std::uint8_t`**：`hs256`、`hs384`、`hs512`（配 `crypto.h` 的 `asymmetric_signature_algorithm`：`rs256`、`es256`、`eddsa`）。

**`enum class jwt_algorithm : std::uint8_t`**

| 枚举值 | Header `"alg"` | 密钥要求 |
| --- | --- | --- |
| `hs256` | `HS256` | 对称密钥 `jwt_hmac_key::secret_` ≥ 32 字节 |
| `hs384` | `HS384` | 对称密钥 `jwt_hmac_key::secret_` ≥ 48 字节 |
| `hs512` | `HS512` | 对称密钥 `jwt_hmac_key::secret_` ≥ 64 字节 |
| `rs256` | `RS256` | PEM RSA 密钥（≥ 2048 bit，PKCS#1 v1.5 SHA-256） |
| `es256` | `ES256` | PEM EC P-256 密钥（IEEE P1363 64 字节 `r\|\|s`） |
| `eddsa` | `EdDSA` | PEM Ed25519 密钥（原始 64 字节签名） |

**`enum class jwt_expiration_claim_policy : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `require` | 默认：令牌必须携带 `exp`，缺失为 `missing_claim` |
| `allow_missing` | 允许无 `exp`；有 `exp` 时仍校验 |

#### 13.1.4 错误码 `jwt_error_code`

**`enum class jwt_error_code : std::uint8_t`**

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
| `invalid_key` | HMAC 密钥过短/过长（含默认空 `jwt_hmac_key{}`），或非对称 PEM 密钥缺失/格式非法/算法不匹配 |
| `unknown_key_id` | 多密钥 `jwt_verifier::key_set` 模式下未找到与令牌 `"kid"` 匹配的验证密钥 |
| `invalid_options` | `jwt_verifier::key_set` 为空集合、`key_id` 非良构 UTF-8、多密钥集中 `key_id` 重复、负时间偏移/容差、非法枚举值、非法/重复/保留自定义声明名或签发载荷超出上限 |
| `crypto_failure` | 底层 OpenSSL 密码学操作失败 |

#### 13.1.5 凭据类型与选项

| 凭据类型 | 结构与工厂 |
| --- | --- |
| `struct jwt_hmac_key final` | `jwt_hmac_algorithm algorithm_{hs256}` + `borrowed_text secret_{}` |
| `struct jwt_asymmetric_private_key final` | `asymmetric_signature_algorithm algorithm_{rs256}` + `borrowed_text private_key_pem_{}` |
| `struct jwt_asymmetric_public_key final` | `asymmetric_signature_algorithm algorithm_{rs256}` + `borrowed_text public_key_pem_{}` |
| `class jwt_signing_key final` | 封闭 `std::variant<jwt_hmac_key, jwt_asymmetric_private_key>`；提供 `constexpr` 默认构造（默认持空 `jwt_hmac_key{}`，直接用于签发返回 `jwt_error_code::invalid_key`）、单凭据转换构造、静态工厂 `hs256(secret)`、`hs384(secret)`、`hs512(secret)`、`rs256(pem)`、`es256(pem)`、`eddsa(pem)`、`hmac(alg, secret)`、`asymmetric(alg, pem)` 与 `credential() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`） |
| `class jwt_verification_key final` | 多密钥轮换集中的单条验证凭据（`borrowed_text key_id_` + `std::variant<jwt_hmac_key, jwt_asymmetric_public_key>`，显式绑定唯一算法防算法混淆）；提供 `constexpr` 默认构造（空 `jwt_hmac_key{}`）、单凭据转换构造、静态工厂 `hs256(secret, kid = {})`..`eddsa(pem, kid = {})`、`hmac(...)`、`asymmetric(...)` 及 `key_id() const& noexcept RUVIA_LIFETIMEBOUND` / `credential() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`） |
| `class jwt_verifier final` | 封闭 `std::variant<jwt_hmac_key, jwt_asymmetric_public_key, borrowed_span<jwt_verification_key>>`；提供 `constexpr` 默认构造（空 `jwt_hmac_key{}`，直接用于验签返回 `jwt_error_code::invalid_key`）、单凭据/密钥集转换构造、静态工厂 `hs256(secret)`..`eddsa(pem)`、`hmac(...)`、`asymmetric(...)`、`key_set(keys)` 与 `credential() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`） |

**`jwt_claim_view`** —— 签发用的自定义声明（借用文本）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `name_` | [`borrowed_text`](ruvia-http.md#api-borrowed-text-h) | `{}` | 声明名 |
| `value_` | `borrowed_text` | `{}` | 字符串值 |

**`jwt_sign_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `key_` | `jwt_signing_key` | `{}` | 封闭签发凭据（HMAC 密钥或非对称 PEM 私钥） |
| `key_id_` | `borrowed_text` | `{}` | 可选 JOSE Header `"kid"`（非空时须为合法 UTF-8） |
| `issuer_` | `borrowed_text` | `{}` | `iss`；空则不写 |
| `subject_` | `borrowed_text` | `{}` | `sub`；空则不写 |
| `audience_` | `borrowed_text` | `{}` | 单个 `aud`；空则不写 |
| `id_` | `borrowed_text` | `{}` | `jti`；空则不写 |
| `expires_in_` | `std::optional<std::chrono::seconds>` | `std::chrono::hours(1)` | `exp` 偏移；`std::nullopt` 不写；负值返回 `invalid_options` |
| `not_before_delay_` | `std::optional<std::chrono::seconds>` | `{}` | `nbf` 偏移；无值不写；负值返回 `invalid_options` |
| `claims_` | [`borrowed_span<jwt_claim_view>`](ruvia-http.md#api-borrowed-text-h) | `{}` | 自定义字符串声明；拒绝临时容器与 `std::initializer_list` |

**`jwt_verify_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `token_` | `borrowed_text` | `{}` | 待验证令牌 |
| `key_` | `jwt_verifier` | `{}` | 封闭验证凭据（单 HMAC 密钥、单非对称 PEM 公钥或按 `"kid"` 路由的 `jwt_verification_key` 集合） |
| `issuer_` | `borrowed_text` | `{}` | 非空时要求 `iss` 相等 |
| `subject_` | `borrowed_text` | `{}` | 非空时要求 `sub` 相等 |
| `audience_` | `borrowed_text` | `{}` | 本验证方的单个受众标识（不能与非空 `audiences_` 同时设置，否则返回 `invalid_options`） |
| `audiences_` | `borrowed_span<std::string_view>` | `{}` | 本验证方允许的多个受众标识集合；`audience_` 或 `audiences_` 非空时令牌 `aud` 须命中其中至少一项；两者均为空时拒绝任何携带 `aud` 的令牌 |
| `leeway_` | `std::chrono::seconds` | `0` | 时钟偏差容忍；负值返回 `invalid_options` |
| `expiration_claim_` | `jwt_expiration_claim_policy` | `jwt_expiration_claim_policy::require` | `exp` 缺失策略；非法值返回 `invalid_options` |
| `max_token_bytes_` | `std::size_t` | `default_max_jwt_token_bytes`（16 KiB） | 验签前线上令牌最大字节数；传入 `0` 抛 `std::invalid_argument`，超限立即返回 `malformed_token` |

#### 13.1.6 结果类型

**`jwt_claim`** —— 已解码的字符串自定义声明（无公开构造函数）。

| 声明 | 说明 |
| --- | --- |
| `jwt_claim(const jwt_claim&) = delete` | 不可拷贝 |
| `jwt_claim& operator=(const jwt_claim&) = delete` | 不可拷贝赋值 |
| `jwt_claim(jwt_claim&&) noexcept = default` | 移动构造 |
| `jwt_claim& operator=(jwt_claim&& other) noexcept` | 移动赋值 |
| `std::string_view name() const& noexcept` | 声明名 |
| `std::string_view name() const&& = delete` | 禁止从临时声明取视图（视图会悬空） |
| `std::string take_name() && noexcept` | 移出声明名并清空源 |
| `std::string_view value() const& noexcept` | 解码后的字符串值 |
| `std::string_view value() const&& = delete` | 禁止从临时声明取视图 |
| `std::string take_value() && noexcept` | 移出字符串值并清空源 |

**`jwt_numeric_date`** —— JWT NumericDate 的精确十进制表示，不受宿主时钟范围或浮点精度限制（无公开构造函数）。

| 声明 | 说明 |
| --- | --- |
| `jwt_numeric_date(const jwt_numeric_date&) = delete` | 不可拷贝 |
| `jwt_numeric_date& operator=(const jwt_numeric_date&) = delete` | 不可拷贝赋值 |
| `jwt_numeric_date(jwt_numeric_date&& other) noexcept` | 移动构造；源变为数学零，不再代表原声明 |
| `jwt_numeric_date& operator=(jwt_numeric_date&& other) noexcept` | 移动赋值；源变为数学零 |
| `std::string_view text() const& noexcept` | 完整十进制文本（保留小数与指数） |
| `std::string_view text() const&& = delete` | 禁止从临时对象借用 |
| `std::optional<std::chrono::system_clock::time_point> to_time_point() const noexcept` | 仅当范围与小数精度都能被宿主时钟精确表示时返回时间点；否则 `std::nullopt`，不饱和、不舍入；验证不依赖此转换 |

**`jwt_payload`** —— 已解码载荷（无公开构造函数）。

| 声明 | 说明 |
| --- | --- |
| `jwt_payload(const jwt_payload&) = delete` | 不可拷贝 |
| `jwt_payload& operator=(const jwt_payload&) = delete` | 不可拷贝赋值 |
| `jwt_payload(jwt_payload&&) noexcept = default` | 移动构造 |
| `jwt_payload& operator=(jwt_payload&& other) noexcept` | 移动赋值 |
| `std::string_view algorithm() const& noexcept RUVIA_LIFETIMEBOUND` | JOSE Header `"alg"` |
| `std::string_view algorithm() const&& = delete` | 禁止从临时 payload 取视图 |
| `std::string take_algorithm() && noexcept` | 移出 `"alg"` 并清空源 |
| `std::string_view key_id() const& noexcept RUVIA_LIFETIMEBOUND` | JOSE Header `"kid"`；缺失为空 |
| `std::string_view key_id() const&& = delete` | 禁止从临时 payload 取视图 |
| `std::string take_key_id() && noexcept` | 移出 `"kid"` 并清空源 |
| `std::string_view issuer() const& noexcept` | `iss`；缺失为空 |
| `std::string_view issuer() const&& = delete` | 禁止从临时 payload 取视图（视图会悬空） |
| `std::string take_issuer() && noexcept` | 移出 `iss` 并清空源 |
| `std::string_view subject() const& noexcept` | `sub`；缺失为空 |
| `std::string_view subject() const&& = delete` | 禁止从临时 payload 取视图 |
| `std::string take_subject() && noexcept` | 移出 `sub` 并清空源 |
| `std::string_view audience() const& noexcept` | 第一个 `aud`；缺失为空 |
| `std::string_view audience() const&& = delete` | 禁止从临时 payload 取视图 |
| `std::span<const std::string> audiences() const& noexcept` | 全部 `aud`（字符串或数组形式） |
| `std::span<const std::string> audiences() const&& = delete` | 禁止从临时 payload 借用受众列表 |
| `std::vector<std::string> take_audiences() && noexcept` | 移出全部 `aud` 并清空源 |
| `bool has_audience(std::string_view audience) const noexcept` | `audience` 是否为任一 `aud` |
| `std::string_view id() const& noexcept` | `jti`；缺失为空 |
| `std::string_view id() const&& = delete` | 禁止从临时 payload 取视图 |
| `std::string take_id() && noexcept` | 移出 `jti` 并清空源 |
| `const jwt_numeric_date* expires_at() const& noexcept` | `exp`；`nullptr` 表示缺失 |
| `const jwt_numeric_date* expires_at() const&& = delete` | 禁止从临时 payload 取指针（指针会悬空） |
| `const jwt_numeric_date* not_before() const& noexcept` | `nbf`；`nullptr` 表示缺失 |
| `const jwt_numeric_date* not_before() const&& = delete` | 禁止从临时 payload 取指针 |
| `const jwt_numeric_date* issued_at() const& noexcept` | `iat`；`nullptr` 表示缺失 |
| `const jwt_numeric_date* issued_at() const&& = delete` | 禁止从临时 payload 取指针 |
| `std::span<const jwt_claim> claims() const& noexcept` | 字符串值自定义声明 |
| `std::span<const jwt_claim> claims() const&& = delete` | 禁止从临时 payload 借用声明列表 |
| `std::vector<jwt_claim> take_claims() && noexcept` | 移出全部字符串自定义声明并清空源 |
| `std::optional<std::string_view> claim(std::string_view name) const& noexcept` | 按名查字符串自定义声明；无此名或非字符串值为 `std::nullopt` |
| `std::optional<std::string_view> claim(std::string_view name) const&& = delete` | 禁止从临时 payload 取视图 |

- **借用边界**：`const&` 访问器返回的视图与指针借用 payload，payload 移动或销毁前须结束使用。

**`class jwt_error final`** —— 公开构造函数 `constexpr explicit jwt_error(jwt_error_code code) noexcept` 与 `jwt_error(jwt_error_code code, std::string message, std::vector<validation_issue> issues = {}) noexcept`；提供 `constexpr jwt_error_code code() const noexcept`、`constexpr bool is_local_error() const noexcept`（区分 `invalid_key` / `invalid_options` / `crypto_failure` 本地配置或密码服务故障与外部不可信令牌错误）、`std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）、`std::span<const validation_issue> issues() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`）与 `std::vector<validation_issue> take_issues() && noexcept`，支持默认 `operator==` 及直接与 `jwt_error_code` 比较。

#### 13.1.7 函数

| 声明 | 说明 |
| --- | --- |
| `tl::expected<std::string, jwt_error> sign_jwt(const jwt_sign_options& options)` | 签发令牌；规则见 [13.1.2](#api-jwt-h) |
| `tl::expected<jwt_payload, jwt_error> verify_jwt(const jwt_verify_options& options)` | 验证签名、Header、载荷与声明；`max_token_bytes_ == 0` 抛 `std::invalid_argument`，其余错误以 `jwt_error` 值返回 |
| `tl::expected<jwt_payload, jwt_error> decode_jwt_unverified(borrowed_text token, std::size_t max_token_bytes = default_max_jwt_token_bytes)` | 校验长度预算、三段式结构、JOSE Header 与载荷声明，不校验签名与时间声明；`max_token_bytes == 0` 抛 `std::invalid_argument`，其余错误以 `jwt_error` 值返回 |
| `std::optional<std::string_view> extract_bearer_token(borrowed_text authorization RUVIA_LIFETIMEBOUND) noexcept` | 从 `Authorization` 字段值提取 Bearer `b64token`；结果借用 `authorization`，`borrowed_text` 编译期拒绝拥有型字符串临时对象 |

<a id="api-jwt-model-h"></a>

### 13.2 `"ruvia/jwt_model.h"` —— 基于 `RUVIA_MODEL` 的结构化声明

源码：[../ruvia-web/include/ruvia/jwt_model.h](../ruvia-web/include/ruvia/jwt_model.h)
无条件安装（公开包含 `"ruvia/jwt.h"` 与 [`"ruvia/model_json.h"`](#api-model-json-h)）。

**`jwt_auth_middleware<M>(jwt_auth_config)`**：构造时拥有配置（支持 `audience_` 单受众或 `audiences_` 多受众列表，二者不可同时非空），校验声明策略、令牌大小、非负时钟容差、密钥与唯一键 ID，并解析公钥。`M` 省略时在下游处理期间通过 `try_jwt_payload(c)` 读取注册声明；指定模型 `M` 时同时绑定 `jwt_claims_value<M>` 与标准 `jwt_payload`，下游（含 `context` 与 `upgraded_context`）既可调用 `try_jwt_claims<M>(c)` 读取结构化声明，也可由通用审计/日志中间件调用 `try_jwt_payload(c)` 读取标准注册声明。

默认提取 `Authorization: Bearer <token>`，与 `extract_bearer_token` 使用相同的分隔符规则：一个或多个空格，不接受制表符。可配置 `header_name_`、`scheme_`、`realm_`。查询参数仅在 `allow_query_token_` 开启时参与认证，默认名为 `access_token`；重复参数、同时提供两种来源、缺失或无效令牌均拒绝。中间件返回 `401` 与 `WWW-Authenticate`，HTTP 解析器已拒绝的重复 `Authorization` 仍为 `400`。本地配置或密码服务故障不作为令牌错误返回 `401`。

含 `model_string_view` 的模型可用于同步 `sign_jwt_claims`，来源须在签发完成前保持有效。验证、认证中间件以及 `try_jwt_claims` 读取要求 `M` 同时满足 `ruvia_model` 和 `model_input_field`，不能从临时载荷中借用字符串。

**`jwt_claims_value<M>`** —— `verify_jwt_claims<M>` 成功载荷类型（不可拷贝）。

| 声明 | 说明 |
| --- | --- |
| `jwt_claims_value(jwt_payload payload, claims_type claims) noexcept(std::is_nothrow_move_constructible_v<claims_type>)` | 从标准载荷与已解析模型构造 |
| `jwt_claims_value(jwt_claims_value&&) noexcept(std::is_nothrow_move_constructible_v<claims_type>) = default`<br>`jwt_claims_value& operator=(jwt_claims_value&&) noexcept(std::is_nothrow_move_assignable_v<claims_type>) = default` | 条件 `noexcept` 移动构造与移动赋值（拷贝构造与拷贝赋值 `= delete`） |
| `const jwt_payload& payload() const& noexcept RUVIA_LIFETIMEBOUND` / `jwt_payload take_payload() && noexcept` | 标准注册声明载荷借用与提取（`const&& = delete`） |
| `const claims_type& claims() const& noexcept RUVIA_LIFETIMEBOUND` / `claims_type take_claims() && noexcept(std::is_nothrow_move_constructible_v<claims_type>)` | 已解析校验的 `RUVIA_MODEL` 自定义声明借用与提取（`const&& = delete`） |

**函数**

| 声明 | 说明 |
| --- | --- |
| `template <ruvia_model claims_type> tl::expected<std::string, jwt_error> sign_jwt_claims(const claims_type& custom_claims, const jwt_sign_options& options)` | 将 `RUVIA_MODEL`（支持数值、布尔、数组、嵌套对象、枚举、UUID 等任意 JSON 类型）中已设置的字段与 `options` 标准声明合并签发；若 `custom_claims` 存在未赋值的必填非空字段（`std::logic_error`）或未映射的 `RUVIA_ENUM` 值 / 年份超出 `0000..9999` 的 `civil_date`、`utc_*`（`std::invalid_argument`），模型序列化阶段同步抛出；声明名冲突、选项或密钥/签名错误返回 `tl::unexpected<jwt_error>` |
| `template <ruvia_model claims_type> requires model_input_field<claims_type> tl::expected<jwt_claims_value<claims_type>, jwt_error> verify_jwt_claims(const jwt_verify_options& options, model_parse_options parse_options = {})` | 先完成完整签名与注册声明验证，再按 `parse_options` 将载荷解析校验为 `claims_type`（`parse_options` 含 `0` 配额抛 `std::invalid_argument`；开启 `reject_unknown_fields_` 时在顶层白名单豁免 RFC 7519 的 7 个标准注册声明 `iss`/`sub`/`aud`/`exp`/`nbf`/`iat`/`jti`，嵌套对象仍严格拒绝未知字段）；自定义必填字段缺失返回 `jwt_error_code::missing_claim`，类型/未知字段/校验规则失败返回 `jwt_error_code::invalid_payload`，并在 `jwt_error::issues()` 中完整保留结构化 `validation_issue` |

---

<a id="web-testing"></a>

## 14. 内存测试门面

`test_app` 不打开 socket，在单线程内同步驱动一个真实 Ruvia worker，让请求走与运行中服务器相同的缓冲请求链；适合控制器、中间件、校验、错误处理与限流的单元测试。

<a id="api-test-app-h"></a>

### 14.1 `"ruvia/test_app.h"` —— 内存测试应用与请求构造器

源码：[../ruvia-web/include/ruvia/test_app.h](../ruvia-web/include/ruvia/test_app.h)

**定位要点**

- **真实链路**：只服务 `controllers<...>()` 显式列出的控制器（默认没有），以 `application::run()` 相同的路由计划编译并定型生产路由表；请求经过请求准入（正文上限、限流）、路由、控制器/路由/全局中间件、校验器、前缀与应用级 `not_found`/`on_error` 兜底、`url_for`、worker 状态与响应尾段（CORS、内容编码、错误恢复），行为与运行中服务器一致。私有 worker 由与服务器 worker 相同的能力链启动和退役。
- **默认服务器配置**：未调用 `set_server_config()` 时使用默认 [`server_config`](#api-http-server-h)。
- **范围**：仅缓冲响应路由（含 404/405/501/`OPTIONS` 兜底）；流式/SSE/WebSocket 路由请改用真实回环服务器测试。测试需要访问出站 HTTP、数据库或 Redis 时，可在 `app.loop()` 上构造独立的 `http_client` / `db_client` / `redis_client` 并统一经 `.install(ruvia::bind_http_client(...))`、`.install(ruvia::bind_db(...))`（[ruvia-db.md](ruvia-db.md#api-db-executor-h)）或 `.install(ruvia::bind_redis(...))`（[ruvia-db.md](ruvia-db.md#api-redis-executor-h)）借入 `test_app`。
- **配置时机**：控制器在首次 `dispatch()` 时实例化、路由表随之定型，此前配置调用顺序任意；首次 `dispatch()` 后再配置抛 `std::logic_error`。
- **启动失败**：首次 `dispatch()` 启动失败时，先逆序销毁已构造的 Worker 状态、中间件和控制器实例，再把异常交给调用方。后续 `dispatch()` 重抛原异常，不重试启动。
- **线程**：非线程安全；由一个线程驱动，如同它所代表的单线程 worker。
- **隔离**：同一进程内各 `test_app` 的控制器集合互不影响；同一控制器列出两次时首次 `dispatch()` 失败，消息为 `duplicate route registration`。`application` 仍收集进程内全部注册的控制器。
- **连接 ID**：`test_app` 请求没有传输连接，`connection().connection_id()` 为 0，本端为空、端口为 0。

**使用指引**

```cpp
#include "ruvia/test_app.h"

ruvia::test_app app;
app.controllers<user_controller>().use<request_id_middleware>();

auto res = app.dispatch(
    ruvia::test_request::post("/api/users")
        .set_header("X-Admin-Token", "secret")
        .json(R"({"username":"ada","email":"ada@example.com"})"));
// res.status() == ruvia::http_status::ok
// res.body()、res.header("X-Example")
```

- **固定到达时刻**：`arrival(instant)` 让应用级与路由级限流按该时刻计算窗口，测试可精确落在窗口边界前后而无需 `sleep`；未固定时与服务器一样读 steady clock。同一客户端的时刻不得倒退。
- **分发配置**：`install`、`use`、`use_at`、`use_worker_state`、`on_error` / `clear_error_handler` / `on_error_at`、`on_not_found` / `clear_not_found_handler` / `on_not_found_at`、`set_rate_limit` / `clear_rate_limit` 继承自 `dispatch_configuration<test_app>`（[`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)），注册规则与 `application` 相同，在首次 `dispatch()` 前接受。
- 示例：[../examples/testing.cpp](../examples/testing.cpp)。

#### 14.1.1 `class test_request final`

一次内存请求的构造器；拥有交给它的每个字符串，可由临时值构建并跨多次分发复用。只能经静态工厂创建。默认远端地址 `"127.0.0.1"`、端口 `0`，无 Cookie、无正文、未固定到达时刻。

| 声明 | 说明 |
| --- | --- |
| `test_request(const test_request&) = default` | 复制构造：深拷贝全部拥有的字符串，副本独立复用 |
| `test_request(test_request&&) noexcept = default` | 移动构造 |
| `test_request& operator=(const test_request&) = default` | 复制赋值 |
| `test_request& operator=(test_request&&) noexcept = default` | 移动赋值 |
| `static test_request method(std::string_view method_token, std::string_view target)` | 任意方法 |
| `static test_request get(std::string_view target)` | `GET` |
| `static test_request post(std::string_view target)` | `POST` |
| `static test_request put(std::string_view target)` | `PUT` |
| `static test_request patch(std::string_view target)` | `PATCH` |
| `static test_request delete_(std::string_view target)` | `DELETE` |
| `static test_request head(std::string_view target)` | `HEAD` |
| `static test_request options(std::string_view target)` | `OPTIONS` |
| `test_request& set_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND`<br>`test_request&& set_header(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND` | 替换首条同名请求头并擦除后续全部大小写不敏感重复行（左值重载返回 `test_request& RUVIA_LIFETIMEBOUND`，右值重载返回 `test_request&& RUVIA_LIFETIMEBOUND`，下同） |
| `test_request& append_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 追加单条请求头（保留同名重复行） |
| `test_request& append_headers(argument_list<http_header_view> headers) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 按顺序批量追加请求头 |
| `test_request& body(outbound_bytes bytes_value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 替换正文（接受 [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)，零拷贝接管右值存储） |
| `test_request& body(outbound_bytes bytes_value, std::string_view content_type_value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 替换正文并调用 `set_header("Content-Type", content_type_value)` |
| `test_request& json(outbound_bytes json_text) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 原始 JSON 正文 + `set_header("Content-Type", "application/json")` |
| `template <typename t_type> requires(!std::convertible_to<const t_type&, outbound_bytes> && json_serializable<t_type>) test_request& json(const t_type& value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 序列化满足 `json_serializable` 的模型、数组、JSON 值或实体后调用 `set_header("Content-Type", "application/json")` |
| `test_request& form(outbound_bytes url_encoded) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND`<br>`template <typename t_type> requires(!std::convertible_to<const t_type&, outbound_bytes> && form_serializable<t_type>) test_request& form(const t_type& value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 原始或由 `RUVIA_MODEL` 序列化的表单正文 + `set_header("Content-Type", "application/x-www-form-urlencoded")` |
| `test_request& query(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 对 `name` 与 `value` 执行 URL 查询参数百分号编码并追加到请求目标 `?` 之后 |
| `test_request& cookie(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 向唯一的 `Cookie` 头追加一对，按浏览器格式 `"a=1; b=2"` 拼接 |
| `test_request& scheme(http_scheme value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND`<br>`test_request& https(bool enabled = true) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 设置测试连接到达 `http_scheme`（如测试 `__Host-` / `Secure` Cookie、HSTS 与 HTTPS 判断，无需伪造可信代理转发头） |
| `test_request& remote(std::string_view address, std::optional<port_number> port = std::nullopt) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 以可选强类型 [`port_number`](ruvia-http.md#api-ip-address-h) 设置对端地址与端口（`std::nullopt` 表示端口 `0`） |
| `test_request& arrival(std::chrono::steady_clock::time_point instant) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 固定限流用到达时刻，见使用指引 |

#### 14.1.2 `class test_app final : public dispatch_configuration<test_app>`

构造廉价；路由表与（默认构造时的）私有 worker 归实例独占，因此不可复制、不可移动。也可传入外部运行中的 `event_loop_ref` / `worker_pool` 复用共享测试循环，避免每个测试用例重复派生线程。

| 声明 | 说明 |
| --- | --- |
| `test_app()` / `~test_app()` | 默认构造创建并拥有私有事件循环与阻塞池；析构退役私有 worker（拷贝/移动构造与赋值均 `= delete`） |
| `explicit test_app(event_loop_ref loop)` | 复用调用方拥有且已在另一线程运行的 [`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h)（`!loop.valid()` 同步抛 `std::invalid_argument`），不派生私有事件循环与阻塞池线程；外部循环须活过本 `test_app`，`test_app` 从不停止或 join 它 |
| `explicit test_app(worker_pool& pool)` / `explicit test_app(worker_pool&&) = delete` | 复用调用方拥有的 [`worker_pool`](ruvia-core.md#api-worker-pool-h) 中的运行中循环（`pool.loop_count() == 0` 同步抛 `std::invalid_argument`；右值池重载 `= delete`），寿命约束同上 |
| `template <typename... controller_types> requires(sizeof...(controller_types) > 0) test_app& controllers() & RUVIA_LIFETIMEBOUND` | 追加要服务的控制器 |
| `test_app& set_server_config(server_config config) & RUVIA_LIFETIMEBOUND` | 服务器配置（正文上限、压缩、CORS 等），见 [`server_config`](#api-http-server-h) |
| `test_app& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND` / `test_app& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND` | 设置或清空可信代理；非法 CIDR 同步抛 `std::invalid_argument` |
| `.install(ruvia::use_http_client(config))` / `.install(ruvia::clear_http_clients())` | 注册或清空 `test_app` Worker 级出站 HTTP 客户端配置 |
| `void require_stopped(const char* running_message = "test_app must be configured before its first dispatch()") const`<br>`worker_capability_catalog capabilities() const`<br>`bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &` | 首次 `dispatch()` 前按与 `application` 相同的[快照规则](#api-worker-capability-h)注册 Worker 能力（如 `.install(ruvia::use_db(cfg))`）；之后调用抛 `std::logic_error` |
| `[[nodiscard]] event_loop_ref loop() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 本 `test_app` 执行所在的 [`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h) 与 [`worker_ref`](ruvia-core.md#api-worker-ref-h)（默认构造为其私有循环，或外部传入的循环），用于在测试线程构造同循环客户端并借入（`const&& = delete`） |
| `test_app& set_env(env variables) & RUVIA_LIFETIMEBOUND` | 设置供 `c.env()` 读取的隔离环境变量快照 |
| `test_app& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND`<br>`test_app& set_static_root(const static_root_publisher_config& config) & RUVIA_LIFETIMEBOUND`<br>`test_app& clear_static_root() & RUVIA_LIFETIMEBOUND` | 挂载或清除测试应用的静态目录索引发布者 |
| `.install(ruvia::bind_http_client(alias, client))` | 统一经 `install` 借入绑定在 `loop()` 上的 `http_client`（`client` 未绑定在同一 `worker()`、别名空/非法或别名重复均同步抛 `std::invalid_argument`；右值客户端 `const ruvia::http_client&&` 重载 `= delete`）；`db_client` / `redis_client` 同样经 `.install(ruvia::bind_db(...))` / `.install(ruvia::bind_redis(...))` 借入 |
| `template <typename client_type> test_app& bind_client_extension(const worker_ref& client_worker, borrowed_text alias, const client_type& client RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND` | 类型安全地借入绑定在 `worker()` 上的扩展客户端实例（`client_worker != worker()`、别名空/非法或重复同步抛 `std::invalid_argument`；`&` 限定宿主，右值客户端 `const client_type&&` 重载 `= delete`） |
| `template <typename state_type> test_app& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND` | 借入调用方拥有的可变 worker 状态实例（`static_assert(!std::is_const_v<state_type>)`） |
| `dispatch_response dispatch(const test_request& request) &` | 经生产路由表分发一次请求并返回独立拥有的响应；请求级失败变为服务器会发送的同一错误响应；处理器在一个真实 worker 上执行，含每 worker 状态语义 |

**返回值 `dispatch_response`**：拥有状态、响应头与正文；借用与转移契约见 [`"ruvia/context.h"`](#api-context-h)。

<a id="web-crypto"></a>

## 15. 密码学字节原语

<a id="api-crypto-h"></a>

### 15.1 `"ruvia/crypto.h"` —— 常量时间比较、SHA-256、HMAC、非对称签名、CSPRNG 与签名 Cookie

源码：[../ruvia-web/include/ruvia/crypto.h](../ruvia-web/include/ruvia/crypto.h)

公开头 `"ruvia/crypto.h"` 属于 `ruvia::web`，统一采用 [`byte_view` / `mutable_byte_view`](ruvia-http.md#api-byte-view-h)（`std::span<const std::byte>` / `std::span<std::byte>`），不向协议层引入 OpenSSL 依赖。

| 声明 | 契约 |
| --- | --- |
| `[[nodiscard]] bool constant_time_bytes_equal(byte_view left, byte_view right) noexcept`<br>`[[nodiscard]] inline bool constant_time_bytes_equal(std::string_view left, std::string_view right) noexcept` | 等长输入按内容做数据无关（常量时间）比较，不在首个差异字节提前返回；长度不同立即返回 `false`（长度不视为秘密）；两者皆空为 `true` |
| `inline constexpr std::size_t sha256_digest_size = 32` | SHA-256 摘要字节数 |
| `using sha256_digest = std::array<std::byte, sha256_digest_size>` | 拥有型摘要值 |
| `[[nodiscard]] bool compute_sha256(byte_view bytes, std::span<std::byte, sha256_digest_size> digest) noexcept` | 一次性摘要写入调用方 32 字节缓冲；仅 OpenSSL 失败时返回 `false`（此时 `digest` 内容未指定），供 `noexcept` 调用方映射为自身错误 |
| `class sha256 final` | 增量 SHA-256：累计输入不超过对象内 512 字节缓冲时只缓存、`finish()` 一次摘要；溢出时创建 OpenSSL 摘要 context 并改为流式更新。不可复制、不可移动；无内部同步 |
| `sha256() noexcept = default` / `~sha256()` | 空摘要状态（不分配）与安全释放 OpenSSL context |
| `void update(byte_view bytes)` / `void update(std::string_view bytes)` | 追加字节；空输入无操作；处于 `finished` / `failed` 状态抛 `std::logic_error`。失败进入 `failed` 并抛 `std::runtime_error("SHA-256 digest failed")` |
| `void update_u64_le(std::uint64_t value)` | 追加 `value` 的 8 字节小端编码，状态守卫与失败契约同 `update` |
| `[[nodiscard]] sha256_digest finish()` | 结束并返回摘要（转入 `finished`）；非 `active` 状态抛 `std::logic_error`，OpenSSL 失败转入 `failed` 并抛 `std::runtime_error` |
| `void reset() noexcept` | 重置回 `active` 初始状态（保留并复用已有 OpenSSL context），可在 `finish()` 或失败后重用同一实例 |
| `[[nodiscard]] sha256_digest sha256_of(byte_view bytes)` / `[[nodiscard]] inline sha256_digest sha256_of(std::string_view bytes)` | 以局部 `sha256` 一次性计算；失败抛 `std::runtime_error` |
| `enum class hmac_digest : std::uint8_t { sha256, sha384, sha512 }` | HMAC 摘要算法：签名 Cookie（SHA-256）与 JWT HS256 / HS384 / HS512 |
| `inline constexpr std::size_t hmac_max_digest_size = 64` | 最大 HMAC 输出字节数 |
| `inline constexpr std::size_t hmac_max_input_size = static_cast<std::size_t>((std::numeric_limits<int>::max)())` | OpenSSL 一次性 MAC 接受的密钥 / 消息长度上限 |
| `[[nodiscard]] constexpr std::size_t hmac_digest_size(hmac_digest digest) noexcept` | `32` / `48` / `64`；非枚举值返回 `0` |
| `[[nodiscard]] bool compute_hmac(hmac_digest digest, byte_view key, byte_view message, mutable_byte_view output) noexcept`<br>`[[nodiscard]] inline bool compute_hmac(hmac_digest digest, std::string_view key, std::string_view message, mutable_byte_view output) noexcept` | 把 `hmac_digest_size(digest)` 字节的 HMAC 写到 `output` 前部；`key` 或 `message` 超过 `hmac_max_input_size`、`output` 小于摘要长度、非枚举算法或 OpenSSL 失败返回 `false` |
| `[[nodiscard]] bool fill_random_bytes(mutable_byte_view bytes) noexcept` | 以 OpenSSL CSPRNG 填满调用方缓冲；生成器无法产出时返回 `false` |
| `inline constexpr std::size_t secure_token_size = 48` | CSPRNG 随机令牌（24 字节 / 192 位）的小写十六进制字符宽度 |
| `[[nodiscard]] std::string_view generate_secure_token(std::span<char, secure_token_size> buffer RUVIA_LIFETIMEBOUND)` | 以 OpenSSL CSPRNG 生成 48 字符小写十六进制随机令牌并写入 `buffer`，返回借用 `buffer` 的视图；CSPRNG 失败抛 `std::runtime_error` |
| `inline constexpr std::size_t cookie_signature_size = 44`<br>`inline constexpr std::size_t min_cookie_secret_bytes = 32` | 签名 Cookie 的 Base64(HMAC-SHA256) 字符宽度与最小 HMAC 密钥长度（32 字节） |
| `void write_cookie_signature(std::span<char, cookie_signature_size> output, std::string_view secret, std::string_view name, std::string_view value)` | 计算带长度分帧的 `(name, value)` HMAC-SHA256 签名并写入 44 字节 `output`（绑定 Cookie 名防跨名替换）。`secret` 长度小于 `min_cookie_secret_bytes`（32 字节）或超过 `hmac_max_input_size`、`name` 非合法 Cookie token，或分帧签名输入（`4 + name.size() + value.size()`）超过 `hmac_max_input_size` 时**同步抛 `std::invalid_argument`**；OpenSSL 失败抛 `std::runtime_error` |
| `[[nodiscard]] std::string sign_cookie_value(std::string_view secret, std::string_view name, std::string_view value)` | 生成绑定 Cookie `name` 的 `"<value>.<signature>"` 签名字符串：**本函数只做 HMAC 签名拼接，不校验 RFC 6265 Cookie `value` 字符语法或 4096 字节上限**（该校验归属 HTTP 层 `set_cookie_plan` / `set_cookie`）；`secret` 小于 32 字节/超限、`name` 非合法 token 或分帧输入超过 `hmac_max_input_size` 时**同步抛 `std::invalid_argument`**，OpenSSL 失败抛 `std::runtime_error` |
| `[[nodiscard]] std::optional<std::string_view> verify_signed_cookie_value(std::string_view secret, std::string_view name, borrowed_text signed_value RUVIA_LIFETIMEBOUND)` | 常量时间验证 `"<value>.<signature>"`：本地配置 `secret` 小于 32 字节/超过 `hmac_max_input_size` 或 `name` 非合法 token（或超 64 KiB）**同步抛 `std::invalid_argument`**；对不可信 `signed_value` 施加 `max_http_header_bytes`（64 KiB）上界，为空、超界、无 `.` 分隔或签名不匹配均返回 `std::nullopt`（`borrowed_text` 编译期拒绝临时拥有型字符串） |
| `enum class asymmetric_signature_algorithm : std::uint8_t { rs256, es256, eddsa }` | 非对称签名算法：RS256（RSA ≥ 2048 bit PKCS#1 v1.5 SHA-256）、ES256（EC P-256 IEEE P1363 64 字节 `r\|\|s`）、EdDSA（Ed25519 原始 64 字节） |
| `enum class asymmetric_crypto_error : std::uint8_t { invalid_key, invalid_signature, verification_failed, crypto_failure }` | 非对称签名与验签错误码 |
| `[[nodiscard]] tl::expected<std::string, asymmetric_crypto_error> sign_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view private_key_pem, byte_view message)` | 使用未加密 PEM 私钥签发原始签名字节（拒绝需口令的加密私钥、过短 RSA 密钥或曲线不匹配，返回 `invalid_key`） |
| `[[nodiscard]] tl::expected<void, asymmetric_crypto_error> verify_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view public_key_pem, byte_view message, byte_view signature)` | 使用 PEM 公钥验证原始签名字节（公钥非法/算法不符返回 `invalid_key`，签名长度/格式非法返回 `invalid_signature`，验签不通过返回 `verification_failed`） |
