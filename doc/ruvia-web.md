# `ruvia::web` 应用框架使用指南与 API 参考

`ruvia-web`（CMake target `ruvia::web`）是 Ruvia 的应用框架、异步 I/O 驱动与可选数据访问层，建立在 [`ruvia::core`](ruvia-core.md) 运行时与 [`ruvia::http`](ruvia-http.md) Sans-I/O 协议引擎之上。本手册以 `ruvia-web/src/**/sources.cmake` 中 `PUBLIC_HEADERS` 的安装集合为唯一范围，逐头列出全部非 `detail` 公开 API；跨三库共享的公开契约总则见 [全局公开 API 契约规范](api-contract.md)，构建接入与示例索引见 [README.md](README.md)。

## 目录

- [1. 定位、Target 与公开头](#web-overview)
- [2. 最短接入](#web-quickstart)
- [3. 生命周期、线程与错误模型](#web-lifecycle)
- [4. 应用与 Worker 运行时](#web-runtime)：`"ruvia/app.h"`、`"ruvia/env.h"`、`"ruvia/web_worker.h"`、`"ruvia/worker_services.h"`、`"ruvia/worker_capability.h"`、`"ruvia/log.h"`
- [5. 服务器、监听、TLS、端点桥接与入站预算](#web-server)：`"ruvia/server_config.h"`、`"ruvia/listen_config.h"`、`"ruvia/http_server.h"`、`"ruvia/connection_transport.h"`、`"ruvia/server_connection.h"`、`"ruvia/server_observation.h"`、`"ruvia/tls_config.h"`、`"ruvia/tls_certificate_store.h"`、`"ruvia/asio_ip_endpoint.h"`、`"ruvia/inbound_buffer.h"`、`"ruvia/tls_client_hello.h"`、`"ruvia/http3_quic_tls.h"`、`"ruvia/quic_connection_id.h"`
- [6. 路由与控制器](#web-routing)：`"ruvia/routes.h"`、`"ruvia/dispatch_configuration.h"`、`"ruvia/router.h"`、`"ruvia/route_handler.h"`
- [7. 请求上下文、响应与 HTTP 错误](#web-context)：`"ruvia/context.h"`、`"ruvia/context_request.h"`、`"ruvia/request_state.h"`、`"ruvia/context_dispatch.h"`、`"ruvia/context_response.h"`、`"ruvia/response_send.h"`、`"ruvia/connection_info.h"`、`"ruvia/http_error.h"`
- [8. 中间件、安全、限流与会话](#web-middleware)：`"ruvia/middleware.h"`、`"ruvia/security_middleware.h"`、`"ruvia/rate_limiting.h"`、`"ruvia/session.h"`
- [9. 请求流、流式响应、WebSocket 与隧道](#web-streaming)：`"ruvia/request_stream.h"`、`"ruvia/streaming.h"`、`"ruvia/websocket.h"`、`"ruvia/http_tunnel.h"`、`"ruvia/duplex_byte_transport.h"`、`"ruvia/websocket_runtime.h"`
- [10. 静态文件](#web-static)：`"ruvia/static_root.h"`
- [11. 出站客户端与异步拨号](#web-client)：`"ruvia/client_transport_config.h"`、`"ruvia/http_client_types.h"`、`"ruvia/http_client.h"`、`"ruvia/tcp_client.h"`、`"ruvia/dns_resolver.h"`、`"ruvia/client_tls.h"`、`"ruvia/client_tcp_transport.h"`、`"ruvia/client_lifecycle.h"`
- [12. 声明式模型、JSON/Form 编解码、校验与请求绑定](#web-model)：`"ruvia/model_scalars.h"`、`"ruvia/model_containers.h"`、`"ruvia/json_codec.h"`、`"ruvia/json_value.h"`、`"ruvia/model_rules.h"`、`"ruvia/model_schema.h"`、`"ruvia/model_json.h"`、`"ruvia/model_form.h"`、`"ruvia/validation_issue.h"`、`"ruvia/model_binding.h"`、`"ruvia/json_builder.h"`
- [13. JWT](#web-jwt)：`"ruvia/jwt.h"`、`"ruvia/jwt_model.h"`
- [14. 内存测试门面](#web-testing)：`"ruvia/test_app.h"`
- [15. 密码学字节原语](#web-crypto)：`"ruvia/crypto.h"`
- [16. 可选数据特性总览与宿主集成](#web-data)：编译期数据开关、`host.install(...)`、`use_db` / `use_redis` / `bind_client`、`db(host)` / `redis(host)`、通用运行与错误契约
- [17. 数据层共享存储与集合](#db-entity-storage)：`"ruvia/entity_storage.h"`
- [18. SQL 数据库、迁移、SQL 构建、缓存与 PostgreSQL 方言](#db-database)：`"ruvia/db_result.h"`、`"ruvia/db_command_set.h"`、`"ruvia/db_executor.h"`、`"ruvia/db_client.h"`、`"ruvia/db_installer.h"`、`"ruvia/db_transaction.h"`、`"ruvia/db_session.h"`、`"ruvia/db_pipeline.h"`、`"ruvia/db_stream_result.h"`、`"ruvia/db_query_result_cache.h"`、`"ruvia/db_statement_runner.h"`、`"ruvia/db_migration.h"`、`"ruvia/db_expr.h"`、`"ruvia/db_query.h"`、`"ruvia/db_schema.h"`、`"ruvia/db_pg_types.h"`、`"ruvia/db_pg_query.h"`、`"ruvia/db_pg_listener.h"`、`"ruvia/db_pg_schema.h"`、`"ruvia/db_pg_repository.h"`、`"ruvia/db_config.h"`、`"ruvia/db_query_cache_store.h"`
- [19. 关系型 ORM](#db-orm)：`"ruvia/db_entity.h"`、`"ruvia/db_entity_codec.h"`、`"ruvia/db_relations.h"`、`"ruvia/db_repository.h"`
- [20. Redis、RediSearch ORM 与 Redis Session](#db-redis)：`"ruvia/redis_pipeline.h"`、`"ruvia/redis_executor.h"`、`"ruvia/redis_client.h"`、`"ruvia/redis_installer.h"`、`"ruvia/redis_value.h"`、`"ruvia/redis_subscription.h"`、`"ruvia/redis_entity.h"`、`"ruvia/redis_repository.h"`、`"ruvia/redis_config.h"`、`"ruvia/redis_session.h"`

> SQL 数据库、关系型 ORM、查询缓存、PostgreSQL 专有方言、Redis、RediSearch ORM 与 Redis Session 是 `ruvia::web` 的编译期可选数据特性（[第 16–20 章](#web-data)）；未开启对应驱动开关时零数据库 / Redis 依赖与宏，无需也不存在独立的数据库 CMake target。

---

<a id="web-overview"></a>

## 1. 定位、Target 与公开头

- **定位**：Ruvia 采用三库严格单向分层（`ruvia::http` → `ruvia::core` → `ruvia::web`）。`ruvia::web` 是应用框架与异步 I/O 驱动层：服务器与监听、Laravel 风格路由与普通 `final` 控制器、中间件、统一 `RUVIA_MODEL` 与请求绑定、静态文件、限流、会话、TLS / QUIC、出站 HTTP / TCP 客户端、JWT、密码学原语，以及按编译期开关同源包含的可选 SQL / ORM / PostgreSQL / Redis 数据特性（通过 `host.install(...)` 挂载；未启用数据开关时零 DB / Redis 依赖与条件宏）。
- **依赖方向**：公开链接 [`ruvia::core`](ruvia-core.md)（协程、事件循环、阻塞池、停止令牌）与 [`ruvia::http`](ruvia-http.md)（Sans-I/O 协议引擎）；本手册覆盖 `ruvia-web/include/ruvia/` 安装头中的全部非 `detail` 公开 API，来自其他 target 的类型只链接到其所有者文档。
- **命名空间**：全部公开符号位于 `namespace ruvia`；`detail` 命名空间与 `RUVIA_DETAIL_*` 宏不是公开契约。

<a id="web-cmake"></a>

### 1.1 CMake target 与条件编译

```cmake
find_package(ruvia REQUIRED COMPONENTS web)
target_link_libraries(my_service PRIVATE ruvia::web)
```

- **构建选项**：见[公开编译定义与选项](README.md#21-cmake-选项与条件编译宏)。Web 基础层依赖 OpenSSL 3.0+（`SSL`、`Crypto`），启用 HTTP/3（`RUVIA_ENABLE_HTTP3`）时还依赖 ngtcp2 的 OpenSSL QUIC 适配层。可选数据特性由 `RUVIA_ENABLE_MARIADB`、`RUVIA_ENABLE_POSTGRESQL` 与 `RUVIA_ENABLE_REDIS` 在 `ruvia::web` 内同源开关（`RUVIA_ENABLE_DATABASE` 由 SQL 驱动自动推导，不是独立开关），关闭时不编译其源码、不安装对应头，也不引入 `libmariadb` / `libpq` / `hiredis` 依赖。
- **安装条件**：下表按功能宏标注，具体安装集合由 [`ruvia-web/src/sources.cmake`](../ruvia-web/src/sources.cmake)、[`ruvia-web/src/sql/sources.cmake`](../ruvia-web/src/sql/sources.cmake) 与 [`ruvia-web/src/redis/sources.cmake`](../ruvia-web/src/redis/sources.cmake) 中的 `PUBLIC_HEADERS` 决定。
- **普通静态库链接**：路由与控制器通过显式 `host.routes(fn)` 装配，不依赖全局静态初始化器；把路由模块或控制器放入普通静态库并经标准 `target_link_libraries(...)` 链接即可，无需任何特殊链接器标志或宏。

<a id="web-headers"></a>

### 1.2 公开头索引

| 公开头（`ruvia-web/include/ruvia/`） | 章节 | 门槛 | 主题 |
| --- | --- | --- | --- |
| `"ruvia/app.h"` | [4.1](#api-app-h) | — | 进程单例 `application`、路由装配、Worker 与文档根配置、启动 / 停止 |
| `"ruvia/env.h"` | [4.2](#api-env-h) | — | `.env` 加载与类型化环境变量（含时长解析 `parse_duration_ms` 与 `std::chrono` 特化） |
| `"ruvia/web_worker.h"` | [4.3](#api-web-worker-h) | — | Worker 句柄、跨 Worker 投递与 `call(...)` 跨 Worker RPC |
| `"ruvia/worker_services.h"` | [4.4](#api-worker-services-h) | — | `type_key<T>()`、Worker 资源视图（`const_worker_services`、`worker_services`、`worker_client_registry_view`）与 CRTP `worker_services_access` |
| `"ruvia/worker_capability.h"` | [4.5](#api-worker-capability-h) | — | Worker 能力目录、依赖计划、运行时、命名能力索引与 `bind_client` |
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
| `"ruvia/routes.h"` | [6.1](#api-routes-h) | — | Laravel 风格路由声明（`ruvia::routes`、`ruvia::route_group`、`route_configurator`）与普通 `final` 控制器绑定 |
| `"ruvia/dispatch_configuration.h"` | [6.2](#api-dispatch-configuration-h) | — | 五种宿主共享的路由装配、中间件、Worker 状态、回退处理器、静态根、限流与 `.install(...)` |
| `"ruvia/router.h"` | [6.3](#api-router-h) | — | 显式 worker 本地路由引擎（直接注册或经 `.routes(fn)` 装配） |
| `"ruvia/route_handler.h"` | [6.4](#api-route-handler-h) | — | 拥有型路由处理器、返回类型约束与校验模型签名 |
| `"ruvia/context.h"` | [7.1](#api-context-h) | — | 正交分面请求上下文 `context` / `buffered_context` / `stream_context` / `upgraded_context`（`request()` / `body()` / `response()` / `transport()`） |
| `"ruvia/context_request.h"` | [7.1.4](#api-context-request-h) | — | 只读请求视图、字段列表与带类型的参数读取 |
| `"ruvia/request_state.h"` | [7.1.3](#api-request-state-h) | — | 请求级类型化状态与作用域绑定 |
| `"ruvia/context_dispatch.h"` | [7.1.3](#api-context-dispatch-h) | — | 子请求输入与拥有型结果 |
| `"ruvia/context_response.h"` | [7.1.3](#api-context-response-h) | — | 无状态 `ruvia::response::*` 响应工厂、响应选项、元数据编辑与健康探针 |
| `"ruvia/response_send.h"` | [7.1.5](#api-response-send-h) | — | 本地发送结果、进度与阶段耗时 |
| `"ruvia/connection_info.h"` | [7.2](#api-connection-info-h) | — | 请求级连接元数据 `connection_info`（端点快照、可信代理 `client()` / `scheme()` 与本跳传输事实） |
| `"ruvia/http_error.h"` | [7.3](#api-http-error-h) | — | 应用错误视图与值（`http_error_view` / `http_error_value`、`request_param_error`、`request_bind_error`）与错误处理器 |
| `"ruvia/middleware.h"` | [8.1](#api-middleware-h) | — | 中间件与 `next` |
| `"ruvia/security_middleware.h"` | [8.2](#api-security-middleware-h) | — | 安全响应头、CSRF 与 CORS |
| `"ruvia/rate_limiting.h"` | [8.3](#api-rate-limiting-h) | — | 限流 |
| `"ruvia/session.h"` | [8.4](#api-session-h) | — | 零 Redis 依赖的服务端会话中间件（`request_session`）、抽象 `session_store`、`run_session` 与 `session_cookie_policy` |
| `"ruvia/request_stream.h"` | [9.1](#api-request-stream-h) | — | 请求流分发（`request_stream`、`request_stream_body`、`context_response<request_stream>`） |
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
| `"ruvia/client_lifecycle.h"` | [11.8](#api-client-lifecycle-h) | — | 独立出站客户端共享生命周期状态机 `client_lifecycle<Owner>` 与 `client_lifecycle_owner` 概念 |
| `"ruvia/model_scalars.h"` | [12.1](#api-model-scalars-h) | — | 统一模型标量/富值叶子头（`model_string`、`model_string_view`、`model_bytes`、`uuid`、`decimal`、时间、`RUVIA_ENUM` / `enum_model`、`ruvia_model` / `model_field_type` / `model_input_field`） |
| `"ruvia/model_containers.h"` | [12.2](#api-model-containers-h) | — | 模型仅移动容器（`model_array<T>` / `model_array<std::optional<T>>`、`model_boxed_array`、`model_map`） |
| `"ruvia/json_codec.h"` | [12.3](#api-json-codec-h) | — | RFC 8259 JSON 词法扫描、转义与单遍对象/数组遍历 |
| `"ruvia/json_value.h"` | [12.4](#api-json-value-h) | — | 动态 JSON（`json_value`、`json_object`、`json_value_view`、`json_object_view`、`visit_pointer`、`json_field_lookup`、`tagged_case`）与轻量 JSON 序列化入口 |
| `"ruvia/model_rules.h"` | [12.5](#api-model-rules-h) | — | 声明式与命令式校验规则原语（`validation_rule`、15 种 `*_rule`、`rules<...>`、`RUVIA_MIN..RUVIA_EACH`、`is_email_like`、`matches_pattern`、`model_issue_sink`、`validator`） |
| `"ruvia/model_schema.h"` | [12.6](#api-model-schema-h) | — | 统一声明式模型 `RUVIA_MODEL`（HTTP 模型、SQL 实体/投影、Redis 实体共用）：`model_base`、`is_present`、脏位追踪、扩展槽、`RUVIA_PK` / `RUVIA_NULLABLE` / `RUVIA_RAW_JSON` 等 |
| `"ruvia/model_json.h"` | [12.7](#api-model-json-h) | — | `tagged_variant`、声明式模型及 `entity_rows<M>` JSON 编解码与跨模型投影/补丁（`project_fields`、`project_fields_view`、`apply_patch`、`project_as`） |
| `"ruvia/model_form.h"` | [12.8](#api-model-form-h) | — | 声明式模型 URL 表单编解码（`parse_form`、`to_form`、`append_form`） |
| `"ruvia/validation_issue.h"` | [12.9](#api-validation-issue-h) | — | 纯值领域校验诊断与模型解析配额/概念叶子头（`validation_issue`、`model_parse_options` / `model_parse_error`、`json_serializable` / `json_parsable`） |
| `"ruvia/model_binding.h"` | [12.10](#api-model-binding-h) | — | 请求来源绑定、校验中间件与自由函数模型读取器（`read_json`、`read_form`、`read_body_model`、`read_input`、`read_query`、`read_params`、`read_headers`、`read_cookies` 及 `_if` 变体） |
| `"ruvia/json_builder.h"` | [12.11](#api-json-builder-h) | — | 可变 JSON 构建器 `mutable_json` 与合并补丁 `json_merge_patch` |
| `"ruvia/jwt.h"` | [13.1](#api-jwt-h) | — | 轻量 HMAC 与非对称（RS256/ES256/EdDSA）JWT 签发与多密钥 `kid` 验证（零模型 schema 依赖） |
| `"ruvia/jwt_model.h"` | [13.2](#api-jwt-model-h) | — | 面向 `RUVIA_MODEL` 的声明载荷签发、验证与鉴权中间件（`jwt_claims_value`、`sign_jwt_claims`、`verify_jwt_claims`、`jwt_auth_middleware`） |
| `"ruvia/test_app.h"` | [14.1](#api-test-app-h) | — | 内存测试门面（`.routes(fn)`、私有或复用外部循环与能力扩展接入） |
| `"ruvia/crypto.h"` | [15.1](#api-crypto-h) | — | SHA-256、HMAC、非对称签名（RS256/ES256/EdDSA）、常量时间比较、CSPRNG 与签名 Cookie 原语 |
| `"ruvia/entity_storage.h"` | [17.1](#api-entity-storage-h) | `RUVIA_ENABLE_DATABASE` 或 `RUVIA_ENABLE_REDIS` | 后端错误码 `backend_error_code`、排序方向、`conversion_error`、`query_row_count`、`text_scalar`、`entity_value_storage` / `entity_owner`、`entity_rows<T>` |
| `"ruvia/db_result.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | 纯同步 SQL 结果/错误/参数叶子头（`db_error`、`db_value`、`db_parameter`、`db_mapped_value`、`db_field`、`db_row`、`db_rows`、`db_exec_result`） |
| `"ruvia/db_command_set.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_command_set`、`db_copyable_surface`：执行器、事务、会话与选项视图的统一 SQL 命令面 |
| `"ruvia/db_executor.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_executor` / `db_cached_executor`：池化执行、查询结果缓存、流式查询、独占会话、事务回调与重试 |
| `"ruvia/db_client.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_client`：独立 SQL 连接池与生命周期 |
| `"ruvia/db_installer.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_installer` 与 `use_db` / `clear_db` / `db(host)` |
| `"ruvia/db_transaction.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_transaction`、`db_transaction_operations`、`db_transaction_callback` / `db_savepoint_callback` |
| `"ruvia/db_session.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_session`、`db_session_operations`、`db_session_callback`：独占非事务连接会话（退出时强制淘汰连接） |
| `"ruvia/db_pipeline.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_pipeline`、`db_pipeline_result`：SQL 批量命令管线与结果 |
| `"ruvia/db_stream_result.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_stream_result`：独占连接的流式结果（含释放槽位后结算写标签缓存失效） |
| `"ruvia/db_query_result_cache.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_query_result_cache`：按 id 移除、按标签失效、表代际查询与清空 |
| `"ruvia/db_statement_runner.h"` | [18.1](#api-db-executor-h) | `RUVIA_ENABLE_DATABASE` | `db_statement_runner`：统一池化、缓存与事务/会话执行的 ORM 语句句柄 |
| `"ruvia/db_migration.h"` | [18.2](#api-db-migration-h) | `RUVIA_ENABLE_DATABASE` | 启动期版本化单语句 SQL 迁移（`db_migration`、`db_migrator`） |
| `"ruvia/db_expr.h"` | [18.3](#api-db-query-h) | `RUVIA_ENABLE_DATABASE` | 纯同步可移植 SQL 表达式 AST 叶子头（`db_expr`、`db_predicate`、`db_selection`、`db_assignment`、`db_tuple` 等） |
| `"ruvia/db_query.h"` | [18.3](#api-db-query-h) | `RUVIA_ENABLE_DATABASE` | 纯同步跨方言 SQL AST 构建器（`db_query_clauses`、`db_query`、`db_values_builder`、`db_statement`） |
| `"ruvia/db_schema.h"` | [18.4](#api-db-schema-h) | `RUVIA_ENABLE_DATABASE` | 跨方言可移植 DDL 构建器（`db_schema_clauses`、`db_schema`） |
| `"ruvia/db_pg_types.h"` | [18.5](#api-db-pg-h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有纯同步叶子类型、枚举与查询/游标/冲突选项 |
| `"ruvia/db_pg_query.h"` | [18.5](#api-db-pg-h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有表达式、`pg_field_reference` / `pg_column`、`pg_query`、`pg_executor`、`pg_transaction`、`pg_session`、类型化 `pg_unnest_batch` |
| `"ruvia/db_pg_listener.h"` | [18.5](#api-db-pg-h) | `RUVIA_ENABLE_POSTGRESQL` | `pg_notification`、`pg_listener`：独立非池化 PostgreSQL `LISTEN / NOTIFY` 异步订阅 |
| `"ruvia/db_pg_schema.h"` | [18.5](#api-db-pg-h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有 DDL、PL/pgSQL 与 TimescaleDB 扩展（`pg_schema`、`pg_procedure`、`pg_timescale`） |
| `"ruvia/db_pg_repository.h"` | [18.5](#api-db-pg-h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有 ORM 读写 Builder 适配器（`pg_query_builder`、`pg_write_query_builder`） |
| `"ruvia/db_config.h"` | [18.6](#api-db-config-h) | `RUVIA_ENABLE_DATABASE` | `db_statement_policy`、`db_transaction_options`、`db_config`、`db_registration_config`、`db_cache_config`、`db_cache_options` |
| `"ruvia/db_query_cache_store.h"` | [18.7](#api-db-query-cache-store-h) | `RUVIA_ENABLE_DATABASE` | 进程内查询缓存 `make_memory_query_cache_store`、Redis 缓存 `make_redis_query_cache_store` 与抽象 `db_query_cache_store`（仅代际 CAS） |
| `"ruvia/db_entity.h"` | [19.1](#api-db-entity-h) | `RUVIA_ENABLE_DATABASE` | 统一 `RUVIA_MODEL` 的 SQL 表/列/关系选项（`RUVIA_DB_TABLE`、`RUVIA_IDENTITY`、`RUVIA_DELETE_DATE`、`RUVIA_DB_MANY_TO_ONE` 等）、`db_entity` / `db_projection` 与 `db_table_name` / `db_column` / `db_relation` |
| `"ruvia/db_entity_codec.h"` | [19.2](#api-db-entity-codec-h) | `RUVIA_ENABLE_DATABASE` | 纯同步独立字段编解码与 `db_row` / `db_rows` 到 `RUVIA_MODEL` 映射 |
| `"ruvia/db_relations.h"` | [19.3](#api-db-repository-h) | `RUVIA_ENABLE_DATABASE` | ORM 关联图规划、JOIN 解码与 Select-IN 批预加载引擎（`db_soft_delete_filter`） |
| `"ruvia/db_repository.h"` | [19.3](#api-db-repository-h) | `RUVIA_ENABLE_DATABASE` | 关系型 ORM `db_repository<E, Executor>`（`db_cached_executor` 编译期只读）、`db_query_builder`、`db_write_query_builder` |
| `"ruvia/redis_pipeline.h"` | [20.1](#api-redis-executor-h) | `RUVIA_ENABLE_REDIS` | `redis_direct_unpackable`、`redis_watched_callback`、`redis_command_set`、`redis_pipeline`、`redis_transaction`、`redis_watch_session`、`redis_watch_queue` |
| `"ruvia/redis_executor.h"` | [20.1](#api-redis-executor-h) | `RUVIA_ENABLE_REDIS` | `redis_executor`：池化单命令/直通解码、脚本、乐观锁事务、阻塞读、批处理、订阅与仓储入口 |
| `"ruvia/redis_client.h"` | [20.1](#api-redis-executor-h) | `RUVIA_ENABLE_REDIS` | `redis_client`：独立 Redis 连接池与生命周期 |
| `"ruvia/redis_installer.h"` | [20.1](#api-redis-executor-h) | `RUVIA_ENABLE_REDIS` | `redis_installer` 与 `use_redis` / `clear_redis` / `redis(host)` |
| `"ruvia/redis_value.h"` | [20.2](#api-redis-value-h) | `RUVIA_ENABLE_REDIS` | 纯同步 Redis 值、选项、脚本与错误叶子头（`redis_script`、`redis_compiled_command`、`redis_value`、`redis_error` 等） |
| `"ruvia/redis_subscription.h"` | [20.3](#api-redis-subscription-h) | `RUVIA_ENABLE_REDIS` | Pub/Sub 独占订阅会话与事件类型（`redis_subscription`、`redis_pubsub_event` 等） |
| `"ruvia/redis_entity.h"` | [20.4](#api-redis-entity-h) | `RUVIA_ENABLE_REDIS` | 统一 `RUVIA_MODEL` 的 Redis 实体选项 `RUVIA_REDIS_PREFIX`、`redis_entity`、`redis_key_prefix`、`redis_column`、`redis_predicate` 与 `redis_order_term` |
| `"ruvia/redis_repository.h"` | [20.5](#api-redis-repository-h) | `RUVIA_ENABLE_REDIS` | RediSearch 实体映射 `redis_search_mapping<entity_type>` 与 `redis_repository<entity_type>` |
| `"ruvia/redis_config.h"` | [20.6](#api-redis-config-h) | `RUVIA_ENABLE_REDIS` | `redis_protocol_version`、`redis_config` 与 `redis_registration_config` 配置叶子头 |
| `"ruvia/redis_session.h"` | [20.7](#api-redis-session-h) | `RUVIA_ENABLE_REDIS` | `redis_session_config`、`make_redis_session_store` 与 `redis_session_middleware` |

<a id="web-quickstart"></a>

## 2. 最短接入

```cpp
#include "ruvia/app.h"
#include "ruvia/routes.h"

#include <exception>
#include <iostream>

class hello_controller final {
public:
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context& c) {
        co_return ruvia::response::text(c.request().param("name").value_or("world"));
    }
};

inline void register_routes(ruvia::routes& r) {
    r.get("/hello/:name", &hello_controller::hello);
}

int main() {
    try {
        ruvia::app()
            .routes(register_routes)
            .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8080}})
            .set_workers({.process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
```

- **路由与控制器**：控制器是普通的 `final` 可默认构造类，不需要任何类内宏或基类；通过 `void(ruvia::routes&)` 路由声明函数（如 `register_routes`）显式绑定成员函数指针或可调用对象，并经 `host.routes(register_routes)` 装配到任意宿主（`application`、`http_server`、`http_server_group`、`test_app`、`router`），见 [6.1](#api-routes-h)。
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
- **Per-Worker 实例**：控制器、中间件、`use_worker_state<T>()` 状态、已注册的 HTTP 客户端与 DB / Redis 连接池每个 Worker 各一份（[6.1](#api-routes-h)、[6.2](#api-dispatch-configuration-h)、[4.4](#api-worker-services-h)）。
- **跨 Worker 通信**：经 `web_worker_ref::post`（[4.3](#api-web-worker-h)）或 core 的 [`worker_ref`](ruvia-core.md#api-worker-ref-h)；只传独立所有权数据或不可变快照。
- **阻塞卸载**：阻塞或 CPU 密集工作经 `run_blocking(...)` 卸载到 Worker 所用的阻塞池（应用经 `application::set_blocking_pool()` 配置，独立宿主由调用方循环提供）；闭包必须按值 / 移动持有全部数据，严禁在池线程访问 `context` 或任何 Worker 局部对象。
- **独立宿主**：不使用 `application` 时，[`http_server`](#api-http-server-h) 系列宿主运行在调用方提供的 core 事件循环上，没有 `application_worker_config` 对应物。

<a id="web-host-lifetime"></a>

### 3.2 宿主、配置与数据后端生命周期

| 宿主 | 配置时机 | 运行与停止 | 归属 |
| --- | --- | --- | --- |
| `application`（`ruvia::app()`） | setter 仅在停止态调用，运行中调用抛 `std::logic_error`；监听器运行期增删经 `listener_controls<application>` | `run()` = 启动 + 等待；`request_stop()` 任意线程安全，直接断连、无排空阶段；返回后可再次 `run()` | [4.1](#api-app-h) |
| `http_server` / `http_server_group` | `start` 冷任务执行并封存配置前，且未请求停止；单循环宿主在所属循环配置，组可在启动循环前配置。运行期可增删监听器 | `co_await start()`（组传 `caller`）在各 Worker 上装配资源并启动暂存服务；`request_stop()` 任意线程；`co_await shutdown()`（组传 `caller`）断连并等待会话、托管能力和后台任务退役 | [5.1](#api-http-server-h) |
| `db_client` / `redis_client`（可选数据特性） | 构造时绑定一个 core `event_loop_ref` | `connect()` 惰性单次启动；`request_stop()` 任意线程；`co_await shutdown()` 在绑定循环上 join 全部操作 | [18.1](#api-db-executor-h) / [20.1](#api-redis-executor-h) |
| `test_app` | 首次 `dispatch()` 前 | 无 socket，内存内分发 | [14.1](#api-test-app-h) |
| `router` | 所属 Worker 上 `freeze()` 前 | 显式 `dispatch(stream)`，不管理监听器或客户端生命周期 | [6.3](#api-router-h) |

- **左值宿主**：配置 setter 均为 `&` 限定，返回借用视图或执行器句柄的访问器采用 `const&`（或 `&`）限定并删除右值重载，防止在临时宿主上配置或借出悬垂句柄。
- **宿主异步入口返回 `task<T>`**：请求上下文、请求流、流式读写、WebSocket、HTTP 隧道、原始连接、`router::dispatch` 与出站客户端的宿主绑定异步操作统一通过 [`capability_scope::attach`](ruvia-core.md#api-capability-scope-h) 注册到宿主操作域，返回单指针 `task<T>` 并在宿主退役时汇合。
- **可选数据后端与能力扩展**：启用 SQL / Redis 编译期特性（[第 16 章](#web-data)）后，`application`、`http_server`、`http_server_group` 和 `test_app` 可通过 `.install(ruvia::use_db(...))` / `.install(ruvia::use_redis(...))` 注册 Worker 本地连接池，在请求中经 `ruvia::db(c)` / `ruvia::redis(c)` 获取执行器。已有客户端可经 `.install(ruvia::bind_client(client, alias))` 借给 `router` / `test_app`。也可在独立 [`worker_capability_catalog`](#api-worker-capability-h) 上组合后端、HTTP 与自定义能力，无需启动服务器。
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
- **请求取消**：`c.stop_token()` 观察 Worker 停止、业务期限到期、子请求取消与流式响应的客户端离开；`ruvia::db(c)`、`ruvia::redis(c)`、`c.http_client()`、`c.run_blocking()`、`c.run_blocking_joined()`、`response_stream_writer::sleep()`、`c.response().file()` 与 `c.response().static_file()` 均自动绑定该令牌及宿主 `capability_scope`。显式操作令牌不替换宿主取消。取消是协作式的，不抢占 CPU 工作，也不强制销毁协程。
- **业务期限**：设置 `server_config::handler_timeout_` 后，中间件、处理器及其子请求共用一个绝对截止时间。经请求宿主取得的 HTTP、SQL、Redis 执行器和默认阻塞任务继承剩余时间，各自的操作和阶段超时只能收紧它。SSE 成功提交、WebSocket 或隧道握手成功后，新操作不再继承业务期限；已取得的执行器和已创建的操作保留各自的选项快照。

<a id="web-errors"></a>

### 3.4 错误模型

| 结果 | 形状 | 示例 |
| --- | --- | --- |
| 正常推进 / 背压 | 状态枚举或结果类型 | `web_worker_post_result`、`blocking_result::status()`、WebSocket / 流读写状态 |
| 不可信输入的数据错误 | `tl::expected`、领域结果、`std::optional` 或状态值 | `parse_json<T>` / `parse_form<T>` 的 `tl::expected<T, model_parse_error>`、`verify_jwt` 的 `tl::expected<jwt_payload, jwt_error>`、`query<T>` / `param<T>` 的 `tl::expected<std::optional<T>, request_param_error>`、`read_json<T>` / `read_form<T>` 的 `tl::expected<T, request_bind_error>`、流读取 EOF 的 `std::nullopt`（客户端 WebSocket 未经 Close 的 EOF 例外，见 [9.3.2](#api-websocket-h)） |
| 本地配置 / 编程契约违约 | 同步抛出异常（`std::invalid_argument`、`std::logic_error`、`std::out_of_range`） | 非法 CIDR、`0` 配额、空密钥、非正超时、运行中改配置、未注册的 `worker_state<T>`、已失效/移后空壳句柄、跨 Worker 亲和违约、同车道并发重入 |
| 后端与客户端失败 | `tl::expected<T, http_client_failure>` 或类型化异常 | `http_client` 交换/读取/转发/迁移/DNS 解析返回 `http_client_failure`；`db_error`、`redis_error` 继承 `std::system_error`（见 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)）；文本转换失败为 `conversion_error` |
| 请求处理失败 | 调用 `ruvia::response::error(...)` / `co_await c.response().respond_error(...)`（[7.3](#api-http-error-h)）、`c.response().file()` / `c.response().static_file()` 结算错误 `http_response`，或抛由框架映射的异常 | 见下表 |
| 生命周期违约 | `std::terminate()` | 析构已启动未完成的 `task`、在途 I/O 期销毁独占宿主、违反 LIFO 顺序解绑 `request_state_binding` |

- **同步前置异常 vs 值错误 / 错误响应分界铁律**：即使在返回 `tl::expected`、`std::optional` 或 `task<http_response>` 的 API（如 `http_executor`、`resolve_dns`、`parse_json`、`parse_form`、`json_value::parse`、`from_json`、`read_json*`、`read_form*`、`sign_jwt*`、`verify_jwt*`、`decode_jwt_unverified`、`verify_signed_cookie_value`、`c.request().signed_cookie`、`c.response().file`、`c.response().static_file`）上，**本地程序前置条件违约**（如 `0` 配额、非正 `timeout_duration`、空或超长本地密钥、非 4xx/5xx `validation_error_status_`、未映射枚举序列化、句柄过期或移后空壳、跨 Worker 亲和违约、单车道并发重入）**一律在调用点同步抛 `std::invalid_argument` 或 `std::logic_error`**（分配失败原样传播 `std::bad_alloc`）；**仅不可信外部输入、线面协议畸形、对端拒绝或远端运行时故障**以 `tl::expected`、`std::nullopt` 返回，或由 `c.response().file()` / `c.response().static_file()` 结算为错误 `http_response`（经 `on_error` 渲染）。

`c.response().respond_error(...)` 或中间件/处理器抛出的异常按下表转换为响应，再交给匹配前缀最长的 `on_error` 处理器（无处理器时直接写默认 `application/problem+json` 错误体，格式见 [7.3](#api-http-error-h)）：

| 失败来源 | 响应状态 | `code` | 附加行为 |
| --- | --- | --- | --- |
| `http_error_view` / `http_error_value` / `request_bind_error` | 其 `status()` | 其 `code()` | 携带校验 issues 与 `accepted_codings_`（`c.response().respond_error()` / `ruvia::response::error()`） |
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
- **路由装配**：停机态通过 `app().routes(fn)` 显式装配领域路由声明函数（可多次调用组合模块，`clear_routes()` 清空），不依赖全局静态初始化器；启用路由监听时才编译路由计划并按 `(host, worker, Controller)` 构造每 Worker 独立控制器实例。只服务连接或请求流时不构造控制器。首次动态加入路由监听与启动时使用相同的路由规则和每 Worker 实例隔离。
- **两类配置**：普通 setter 与继承自 `dispatch_configuration<application>` 的分发配置只接受停机态应用，运行中调用抛 `std::logic_error`；继承自 `listener_controls<application>` 的运行期监听控制（[`"ruvia/http_server.h"`](#api-http-server-h)）只接受运行中的应用。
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
- **注册别名位置**：`app.install(ruvia::use_http_client(config))` 直接取 `http_client_config`，其 `alias_` 也是独立多 origin `http_client` 的选择键；SQL 数据库与 Redis 连接池注册经 `app.install(ruvia::use_db(...))`（[18.1](#api-db-executor-h)）/ `app.install(ruvia::use_redis(...))`（[20.1](#api-redis-executor-h)）挂载。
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

**`static_root_publisher_config`**（定义于 [`"ruvia/static_root.h"`](#api-static-root-h)）—— [`set_static_root`](#api-dispatch-configuration-h) 与独立 `static_root_publisher` 共用的文档根配置。传配置时，应用每次 `run()`、独立宿主在 `start`、`test_app` 在首次 `dispatch()` 扫描；传入已构建的发布者时，刷新由调用方驱动。各宿主的[刷新归属](#api-static-root-h)见第 10 章。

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

#### 4.1.2 `class application final : public listener_controls<application>, public dispatch_configuration<application>`

继承成员：`listener_controls<application>` 的 `prepare_listeners`、`add_listener`、`replace_listener`、`remove_listener`、`wait_connections_closed`、`replace_tls_identities`、`close_connection`、`duplicate_listener_sockets`（非 Windows）、`stats`，见 [`"ruvia/http_server.h"`](#api-http-server-h)；运行中可用，增删和替换的监听在之后的 `run()` 中保持。`stats()` 在 `run()` 启动 worker 前与返回后全为零，可在停止钩子中安全调用。`routes` / `clear_routes`、中间件、Worker 状态、回退处理器、静态根、限流及 `install` 继承自 [`dispatch_configuration<application>`](#api-dispatch-configuration-h)，仅停机态可配置。

配置、启动与停止入口均为 `&` 限定：应用是进程单例，只能经 `app()` 返回的左值配置与驱动，不可对右值 `application` 表达式调用。

| 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND` | 应用的 [`env`](#api-env-h)（`const&& = delete`） |
| `application& load_dotenv(dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 加载可执行文件旁 `.env` 到应用 `env` |
| `application& load_dotenv(const std::filesystem::path& path, dotenv_options options = {}) & RUVIA_LIFETIMEBOUND` | 加载指定文件 |
| `template <detail::route_configurator_callable fn_type> application& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND` | 停机态装配领域路由声明函数 `void(ruvia::routes&)`；可多次调用以组合多个路由模块，空可调用对象抛 `std::invalid_argument`（[6.1](#api-routes-h)） |
| `application& clear_routes() & RUVIA_LIFETIMEBOUND` | 停机态清空此前通过 `routes(...)` 登记的全部路由 |
| `application& set_workers(application_worker_config config) & RUVIA_LIFETIMEBOUND` | 整体校验并替换 worker 配置 |
| `application& set_server_config(server_config config) & RUVIA_LIFETIMEBOUND` | 服务器运行期配置，见 [`server_config`](#api-http-server-h) |
| `application& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND` | 追加单个监听配置；重复端点抛 `std::invalid_argument`，不改变已暂存配置 |
| `application& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND` | 原子替换整组已暂存监听配置（支持花括号列表、`std::span`、`std::vector` / `std::array` 左值）；空列表或验证失败抛 `std::invalid_argument`，不改变已暂存配置；清空用 `clear_listeners()` |
| `application& clear_listeners() & RUVIA_LIFETIMEBOUND` | 清空全部已暂存监听配置，清除凭据秘密并关闭未消费的继承 socket |
| `application& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND`<br>`application& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND` | [配置文档根或挂载共享发布者](#api-dispatch-configuration-h)，也适用于运行中才添加的首个路由监听 |
| `application& clear_static_root() & RUVIA_LIFETIMEBOUND` | 禁用静态文件文档根 |
| `application& set_blocking_pool(blocking_pool_options config) & RUVIA_LIFETIMEBOUND` | 配置进程级普通线程池（[`blocking_pool_options`](ruvia-core.md#api-blocking-pool-options-h)），容量计算溢出时在配置阶段抛 `std::invalid_argument`；各 worker 借用它执行 `run_blocking()`、文件读取、大缓冲响应压缩、文档根刷新、注册客户端的 DNS 查询、TLS 准备与数据库原生启动步骤。默认启用、按 CPU 有界定额；`run()` 在首个请求前启动线程；普通 `run_blocking()` 可调用对象在 worker 停止后不等待；客户端已启动的不可抢占准备必须 join 后才结束取消 |
| `application& disable_blocking_pool() & RUVIA_LIFETIMEBOUND` | 显式禁用：`run_blocking()` 报告 `blocking_status::unavailable`；超过 `sync_bytes_` 的缓冲响应保持 identity（拒绝 identity 则 406）；文件响应在响应头前回 503；启用了文档根自动刷新或注册的客户端主机不是 IP 字面量时 `run()` 失败。TLS 凭据／默认 CA 准备及数据库原生启动也需要池，缺池在对应异步准备中失败，不同步回退（[11.1](#api-client-transport-config-h)、[18.1](#api-db-executor-h)）。Windows 明文 TCP 上大于 16 KiB 的单范围文件仍走 `TransmitFile` |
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
- **入口校验**：`post`、`submit`、`call` 都在构造回调前固定目标端点；构造期间清空原句柄不改变投递目标。空函数指针或空函数包装器一律同步抛 `std::invalid_argument`，即使句柄为空也不例外。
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
| `template <typename fn_type> requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>> [[nodiscard]] web_worker_post_result post(fn_type&& fn) const` | 空句柄以 `post_status::stopping` 退回非空回调。已接纳作业在目标 Worker 上最多调用一次；排队期间遇停机则销毁回调，不计入 `completed_` 或 `failed_`。运行中未捕获的异常触发 `worker_runtime::fail` |
| `template <typename fn_type> requires std::invocable<std::decay_t<fn_type>&, web_worker_context&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&, web_worker_context&>, task<void>> [[nodiscard]] web_worker_submit_result submit(fn_type&& fn) const` | 与 `post()` 接受相同签名并遵守同一持有/单次执行契约；空可调用对象同步抛 `std::invalid_argument`；接纳后返回 `root_task<void>`（排队期遇停机丢弃时以 `std::errc::operation_canceled` 的 `std::system_error` 失败结算，协程异常经 `take_value()` 重抛而不使 Worker 失败） |

**`call(fn, operation_options = {})`**：创建冷任务，在等待它的 Worker 上接收 `fn(web_worker_context&) -> task<T>` 的结果（含 `void`）或异常。未启动即丢弃不投递。目标 Worker 持有作业和上下文至任务结束，业务异常交还调用方，不使 Worker 失败。排队、超时、取消和拒绝的语义与 [`call_on`](ruvia-core.md#api-task-combinators-h) 一致：等待结束不代表已经开始的远端操作被撤销，不能让回调借用可能先结束的请求或栈帧。

<a id="api-worker-services-h"></a>

### 4.4 `"ruvia/worker_services.h"` —— Worker 级资源访问

源码：[../ruvia-web/include/ruvia/worker_services.h](../ruvia-web/include/ruvia/worker_services.h)

**定位要点**

- **共享基类**：`context`、`upgraded_context`、`request_stream`、`web_worker_context` 与独立的 [`worker_capability_runtime`](#api-worker-capability-h) 公有继承 CRTP 基类 `worker_services_access<host>`，各能力只定义一次；构造函数私有，仅宿主类型可派生。
- **绑定与 `const` 正确性**：客户端句柄与阻塞卸载绑定宿主的操作寿命与 `stop_token()`。`http_client`、`run_blocking`、`run_blocking_joined` 与 `env` 只对左值宿主提供。可变宿主 `worker_services() &` 返回 `worker_services`（提供可变 `worker_state<T>()`），只读宿主 `worker_services() const&` 返回 `const_worker_services`（仅提供 `const T& worker_state<T>()`，`worker_services` 可隐式转为 `const_worker_services`）。在 [`router::dispatch()`](#api-router-h) 中解析 router 借入的状态与客户端。数据层的 [`ruvia::db(host)`](#api-db-executor-h) / [`ruvia::redis(host)`](#api-redis-executor-h) 自由函数直接消费任意 `worker_services_access<host>` 宿主（含 `const` 宿主）。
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
| `[[nodiscard]] bool attached() const noexcept` | 是否含借入客户端或已启动的非空 Worker 能力集。`close_now()` 后，之前取得的视图也不能再查到宿主注册表 |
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
| `[[nodiscard]] ruvia::worker_services worker_services() & noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] ruvia::const_worker_services worker_services() const& noexcept RUVIA_LIFETIMEBOUND` | 提取宿主的资源视图，供 `ruvia::db(host)`、`ruvia::redis(host)` 及下游能力扩展接入（`&&` 与 `const&&` 均 `= delete`） |

`http_client` 在库内为每种宿主实例化定义；SQL / Redis 执行器经 [`ruvia::db(host)`](#api-db-executor-h) 与 [`ruvia::redis(host)`](#api-redis-executor-h) 解析。

<a id="api-worker-capability-h"></a>

### 4.5 `"ruvia/worker_capability.h"` —— 可插拔 Worker 能力扩展契约

源码：[../ruvia-web/include/ruvia/worker_capability.h](../ruvia-web/include/ruvia/worker_capability.h)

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
- **组合后端**：目录与宿主共用 `.install(ruvia::use_http_client(...))`、`.install(ruvia::use_db(...))`、`.install(ruvia::use_redis(...))`，同类别名替换保留注册位置。SQL 查询缓存引用的 Redis 别名必须在 `compile()` 时存在，注册先后不限。移除或替换最后一个 Redis 缓存配置后不再依赖 Redis。独立运行时可传第三个构造参数 `http_client_worker_config`；启动后用 `runtime.http_client(alias)`、`ruvia::db(runtime)`、`ruvia::redis(runtime)`。
- **原子发布**：把一组变更写在 `host.install([](ruvia::worker_capability_catalog& next) { ... })` 中。上述四种宿主在快照副本上调用目录安装器，成功才发布；独立 `catalog.install(...)` 也在异常时保留原目录。连续两次 `install` 分两次发布。写入冲突时会在新快照上重放，所以目录安装器须可作为 `const` 调用且没有外部副作用。不可重放时用 `auto old = host.capabilities(); auto next = old;`，修改 `next` 后检查 `host.try_set_capabilities(old, std::move(next))`。快照已被替换时返回 `false`，不覆盖新配置；超出[宿主配置期](#api-dispatch-configuration-h)读取或发布均抛 `std::logic_error`。见[成组注册示例](../examples/redis_core.cpp)。
- **宿主安装器**：能直接接受宿主引用的安装器优先且只调用一次，不自动回滚它执行的多项宿主操作。需要目录发布语义时，显式写出 `worker_capability_catalog&` 参数，不用通用的 `auto&`。
- **借用客户端**：`router` 和 `test_app` 用 `.install(ruvia::bind_client(client))` 借入默认客户端，或用 `.install(ruvia::bind_client(client, "api"))` 指定别名。安装前借用别名，安装时复制别名，不复制客户端。客户端必须属于同一 Worker，且在全部相关请求结束前保持可用。空别名、跨 Worker、同一类型重复绑定同一别名均抛 `std::invalid_argument`。请求和子请求先查借用的类型与别名，未命中再查宿主；不同类型可同名。

| 符号 / 声明 | 说明 |
| --- | --- |
| `inline constexpr std::string_view default_capability_alias = "default";` | 无参查找默认别名 |
| `void validate_capability_alias(std::string_view alias, const char* empty_message)` | `alias.empty()` 时同步抛 `std::invalid_argument(empty_message)` |
| `template <typename storage_type> struct named_capability_definition final` | 命名能力配置项：`using config_storage_type = storage_type;`、`std::string alias_;`、`storage_type config_;` |
| `catalog.updated_definitions<T, Factory>(definition)` | 从 `T` 的 `Factory::definitions_` 构建新的命名配置集合，按 `definition.alias_` 原位替换或追加；空别名抛 `std::invalid_argument`，工厂类型不符抛 `std::logic_error` |
| `class named_capability_index final` | 用别名列表或含 `alias_` 的条目集合直接构造，拥有文本副本；空别名或重复别名抛 `std::invalid_argument`。`find(std::string_view alias = default_capability_alias) const noexcept` 返回 `std::optional<std::size_t>`，命中时是原注册位置，不是排序位置 |
| `catalog.factory<T, Factory>() const&` | 只读借用当前工厂，未注册返回 `nullptr`，工厂类型不匹配抛 `std::logic_error`；不可跨目录变更留存。工厂可提供 `void validate_dependencies(const worker_capability_catalog&) const`，在 `compile()` 校验依赖图后检查上游配置，拒绝时抛异常 |
| `bind_client(const T& client [, borrowed_text alias]) noexcept` | 返回 `borrowed_client_installer`，以右值传给 `router.install(...)` / `test_app.install(...)`。`worker_bound_client<T>` 要求 `client.worker()` 为 `noexcept` 且返回 `const worker_ref&`；拒绝右值客户端和临时 `std::string` 别名 |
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
- **一套运行期控制**：三种宿主共用 `listener_controls<host_type>`。`application` 和 `http_server_group` 显式指定 `caller`；单循环 `http_server` 的同名成员使用自身 Worker。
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

响应首部已有 `Content-Digest`、`Repr-Digest`、`Content-MD5` 或 `Digest`，或 `Trailer` 声明了这些字段或 `ETag` 时，跳过自动压缩。直接对流式头调用 `finish()` 时，传入的摘要或强 `ETag` 也会阻止自动压缩。若自动压缩已开始，之后才提供的原始摘要和强 `ETag` 不再适用，写出时会省略；其他合法尾字段仍按分帧规则发送。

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
| `routes` | 默认值。`application`、`http_server`、`http_server_group` 均使用宿主的路由、中间件、控制器和未命中处理 |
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
| `http_service` | 明文 `port_`、`http_dispatch dispatch_`（默认 `http_dispatch::routes`）、`bool proxy_protocol_`（默认 `false`） |
| `https_service` | TLS `port_`、[`tls_config tls_`](#api-tls-config-h)、`http_dispatch dispatch_`（默认 `http_dispatch::routes`）和 `transport_`。后者是互斥的 `std::variant`：默认 `std::monostate` 表示直接接入 TCP，`proxy_protocol{}` 强制 PROXY 前缀，或在启用 HTTP/3 的构建中指定 `http3_service` |
| `mixed_http_service` | 明文 `http_port_` 与 `https_service https_` 两端共用 `https_.dispatch_` 和 PROXY 策略。仅此类型提供 `bool auto_https_redirect_`（默认 `false`）：开启后只有明文连接重定向到 `https_.port_`，TLS 和配对 HTTP/3 正常服务。两端口同号时共享一个监听，否则分别绑定 |
| `connection_service` | `port_`、`std::optional<connection_tls> tls_`、`bool proxy_protocol_`（默认 `false`）。不解析 HTTP，每个连接以字节流 [`server_connection`](#api-server-connection-h) 交给 `http_server_callbacks::connection_`。无 `tls_` 时只服务明文；有则 `port_` 为 TLS 端口，握手完成后才交给回调。没有 HTTP 分派、重定向或 HTTP/3 选项 |

- **HTTP 分派与迁移**：`dispatch_` 不再是可选值。原先传 `std::nullopt` 的位置应省略该字段或填入具体枚举值。要调用 `request_stream_`，须在相应服务上显式写 `.dispatch_ = ruvia::http_dispatch::request_stream`，只提供回调不会切换分派。原始连接使用 `connection_service`。加载服务时缺少所需的 `request_stream_` 或 `connection_`，抛 `std::invalid_argument`，不回退到其他分派。
- **空路由表**：无论宿主类型、是否提供回调、是否调用过 `routes(fn)`，省略 `dispatch_` 与显式 `http_dispatch::routes` 等价。未登记路由或调用 `clear_routes()` 后仍走正常的未命中处理，可由静态根或 `on_not_found` / `on_not_found_at` 应答，默认返回 404。
- **分派与 Worker 资源**：同一宿主可提供不同分派的服务。显式请求流和原始连接不执行宿主路由、中间件、路由分发的限流、静态根或回退处理器。`use_worker_state` 和目录安装的能力属于整个 Worker，即使没有路由服务也随 Worker 装配和退役；请求流可直接通过 `stream.worker_state<T>()` 等接口使用它们。
- **`connection_tls`**：`config_` 是 `tls_config`；可选 `plaintext_port_` 同时启用明文，同号按首字节分流，异号各自绑定。仅这里提供 `std::vector<std::string> alpn_`：每项 1..255 字节，按服务器偏好排序，空列表默认 `h2`、`http/1.1`。客户端提供 ALPN 却无交集时以 `no_application_protocol` 失败；未提供则握手成功但不选择协议。
- **`http3_service`**（仅 `RUVIA_ENABLE_HTTP3`）：`port_` 指定 QUIC UDP 端口，复用 HTTPS 身份，仅用 TLS 1.3 与 ALPN `h3`。`std::chrono::seconds alt_svc_max_age_` 默认 24 小时，须为正。`bool early_data_` 启用可重放的 0-RTT（不安全方法返回 425）；`bool retry_` 要求无状态 Retry 地址验证，两者均默认 `false`。HTTP/3 与 PROXY 不能同时配置。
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
| `document_root_refresh_failures_` | `std::size_t` | `0` | 应用挂载的发布者累计刷新失败次数（共享发布者包含挂载前的失败）；旧快照保持生效，原因写入限速的未处理失败报告（stderr） |

#### 5.1.7 `class prepared_listener final`

一批已绑定但尚未接入的监听事务票据：TCP 握手可能完成但处理器不执行；准备成功时 TLS、QUIC 与全部 worker 资源已就绪。持票期间同宿主的其他监听控制等待该事务结束，因此多个端点须用一次 `prepare_listeners` 同批准备，持票时不得再 `await` 本宿主监听控制。推荐顺序：先发布业务配置，再 `activate()`。任一项失败、放弃票据、准备时的 caller worker 停止或宿主关闭，都会回滚尚未提交的整批事务。即使票据已移交其他线程，caller 停止也会触发回滚，不影响原有监听。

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

#### 5.1.8 `template <typename host_type> class listener_controls`

`application` 与独立宿主只在首次启用路由服务时编译路由计划，所有 worker 共享该计划。若首次启用发生在运行期，编译使用 caller 的阻塞池，控制器、中间件与处理器副本在各自 worker 上构造。准备失败或取消时，各 worker 退役本批实例，原服务继续可用；重试会重新准备。提交后增删、替换监听复用已绑定的路由与限流状态。仅添加明文服务且无需编译路由时，不要求 caller 配置阻塞池。

`application` 和 `http_server_group` 分别公开继承以自身为参数的控制基类，不能单独构造该基类。异步控制在指定的 `caller` Worker（可为宿主成员）上启动和恢复，同一宿主的变更逐个生效。`http_server` 省略 `caller`，其余契约相同。

异步入口只接受左值宿主。调用返回前即接管配置、继承 socket 和 TLS 秘密，解析端点；任务完成或被丢弃时清除输入秘密。冷任务持有内部状态，不借用宿主对象地址；独立宿主析构仍会请求停止，保留任务不会延长服务。只有启动任务时才选定本次运行。端点地址非数字地址、端口为零或找不到目标时抛 `std::invalid_argument`。宿主未运行或提交前开始停止时，尚未提交的变更失败并抛 `std::logic_error`；等待连接归零的中断规则见下表。

| 声明 | 说明 |
| --- | --- |
| `task<prepared_listener> prepare_listeners(worker_ref caller, argument_list<listen_config> configs) &` | 像宿主 `append_listener()` / `set_listeners()` 一样校验并加载（已服务的端点抛 `std::invalid_argument`），TLS 与首次路由准备使用 caller 的阻塞池，属主线程绑定或接管 socket；所有 worker 和宿主准备完整批后返回，`activate()` 前不接入；失败回滚整批。单个配置可用单元素列表 |
| `task<void> add_listener(worker_ref caller, listen_config config) &` | 单个配置在所有成员准备成功后直接提交，失败整批回滚；无需持有或激活票据。`application` 在之后的运行中保留该监听 |
| `task<void> replace_listener(worker_ref caller, const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &` | 整组新端点、TLS 身份及各 Worker 都准备就绪后才切换。任一准备失败保留原监听和既有连接，即使指定 `close_connections_`。成功后默认让既有连接（含 QUIC）沿用原服务至结束，开启该选项则立即关闭旧连接。绑定策略未变且未显式提供 socket 时，同端点复用监听队列 |
| `task<void> remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options = {}) &` | 所有 worker 停止接入该 TCP 服务（及其 HTTP/3）、关闭 socket 且 accept 循环退出后完成；既有连接服务到结束或宿主停止，`close_connections_` 则立即关闭（会话独立退役，连接自己的处理器可移除其监听） |
| `task<void> wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options = {}) &` | 排在同宿主的先前控制之后，选定服务中或最近移除的监听，随即让后续控制继续。该代监听在所有 worker 上同时没有 TCP/TLS 或 QUIC 连接时完成。相对超时从任务启动起算，排队与等待归零共用同一截止期。超时抛 `std::system_error`（`timed_out`），令牌取消、caller 或宿主停止抛 `operation_canceled`；等待本身不撤销其他事务，也不关闭连接 |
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

`http_server` 与 `http_server_group` 直接公开继承此基类，取得启动前监听、可信代理配置和任意线程可调用的 `request_stop()`。两者还分别直接公开继承 [`dispatch_configuration<自身>`](#api-dispatch-configuration-h)，由它提供 `routes(fn)` / `clear_routes()` 等分发配置。

- **配置期限**：`http_server` 在所属循环上配置，`http_server_group` 可在任意线程配置。仅取得 `start()` / `start(caller)` 返回的冷任务不封存配置；任务实际执行并封存后或已请求停止后，配置、读取和条件发布能力目录均抛 `std::logic_error`。`shutdown` 不重新开放配置。
- **Worker 装配与收尾**：启动时在各成员 Worker 上创建本地状态和已安装的能力。启动失败先关闭并汇合已准备的资源再传播异常；正常退出时等待 `shutdown`，让会话、能力和托管刷新任务退役后再停止调用方的循环与阻塞池。仅调用 `request_stop()` 不等于已完成收尾。

两种独立宿主都支持以下[能力目录](#api-worker-capability-h)接口：

| 声明 | 说明 |
| --- | --- |
| `worker_capability_catalog capabilities() const` | 取当前目录快照；编辑副本不会改变宿主 |
| `bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &` | 仅在当前快照仍是 `expected` 时发布 `replacement`，快照冲突返回 `false` |

`standalone_host_configuration` 的成员：

| 声明 | 说明 |
| --- | --- |
| `derived_type& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前（`http_server` 于所属循环，`http_server_group` 任意线程）：追加单个暂存监听配置，不加载凭据；重复端点抛 `std::invalid_argument`，不改变已暂存配置；`start()` 后调用同步抛 `std::logic_error`；`start()` 加载并检查（含 `dispatch_`）；运行期新增用 `add_listener()` |
| `derived_type& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：原子替换整组已暂存监听配置；空列表或验证失败抛 `std::invalid_argument`，不改变已暂存配置；清空用 `clear_listeners()`；`start()` 后调用同步抛 `std::logic_error` |
| `derived_type& clear_listeners() & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：清空全部已暂存监听配置；`start()` 后调用同步抛 `std::logic_error` |
| `derived_type& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：原子替换每个 worker 的可信代理集合，非法 CIDR 同步抛 `std::invalid_argument` 且不改变原值，`start()` 后调用同步抛 `std::logic_error`；空配置不信任转发头 |
| `derived_type& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND` | 仅 `start()` 前：清空可信代理集合，`start()` 后调用同步抛 `std::logic_error` |
| `void request_stop() & noexcept` | 任意线程：只停止本宿主，不影响循环上无关工作；析构请求相同停止；`shutdown()` 也会先请求停止再等待退役 |

#### 5.1.11 `class http_server final : public standalone_host_configuration<http_server>, public dispatch_configuration<http_server>, private listener_controls<http_server>` —— 单循环独立宿主

运行在调用方拥有的一个事件循环上；不涉及 `application`、控制器注册表、业务线程或进程信号处理；Windows 监听复用专用原生 acceptor。`server_config` 的限额作用于这一个 worker。宿主拥有回调直到所有会话退役，在 shutdown join 全部会话后于该循环上释放。宿主不可复制、不可移动；启动前监听/可信代理配置（`append_listener`、`set_listeners`、`clear_listeners`、`set_trusted_proxies`、`clear_trusted_proxies`）与 `request_stop()` 继承自 `standalone_host_configuration<http_server>`（[5.1.10](#api-http-server-h)）；控制与生命周期入口均为 `&`（或 `const&`）限定，须在具名左值宿主上调用。

| 声明 | 说明 |
| --- | --- |
| `explicit http_server(event_loop_ref loop)`<br>`http_server(event_loop_ref loop, http_server_callbacks callbacks, server_config config = {})` | 绑定循环（[`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h)）；单参构造适合直接通过 `.routes(fn)` 装配路由 |
| `~http_server()` | 请求与 `request_stop()` 相同的停止；循环须继续运行到 `shutdown()` 完成或其退役 join 停止回调 |
| `http_server(const http_server&) = delete` | 禁止复制：宿主唯一拥有监听与会话 |
| `http_server& operator=(const http_server&) = delete` | 禁止复制赋值 |
| `http_server(http_server&&) = delete` | 禁止移动 |
| `http_server& operator=(http_server&&) = delete` | 禁止移动赋值 |
| `task<prepared_listener> prepare_listeners(argument_list<listen_config> configs) &` | 整批准备、共享一次提交/回滚，全部就绪后返回；地址/TLS 配置在调用时复制，继承 socket 所有权同时转入（含冷任务） |
| `task<void> add_listener(listen_config config) &` | 运行期新增 |
| `task<void> replace_listener(const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &` | 所属循环、运行中：与 `listener_controls` 相同的整组替换和失败回滚 |
| `task<void> add_connection_service(listen_config config) &` | 暂存或新增不绑定监听 socket 的 TCP/TLS 服务，由配置的 TCP 端点标识供 `adopt()` 使用。启动前只保留端点和配置，不封存路由；`start()` 按所选服务检查回调并加载凭据。`set_listeners()` / `clear_listeners()` 不移除这些服务。HTTP/3、继承监听与自动重定向须用 `append_listener()` / `set_listeners()` |
| `void adopt(const listener_endpoint& service, native_socket socket, adopt_options options = {}) &` | 所属循环、`start()` 后：接管已连接 socket（失败也接管并关闭）；socket 不得已关联其他 Windows IOCP，先绑定到本循环；以与自身接受连接相同的准入、PROXY、TLS、预算、超时与会话驱动服务 `service` 命名的任何运行中 TCP 服务 |
| `task<void> start() &` | 所属循环：一次启动所有暂存服务；失败先关闭并 join 已准备资源再传播；空宿主可启动后再添加服务 |
| `task<void> remove_listener(const listener_endpoint& endpoint, listener_remove_options options = {}) &` | 所属循环、运行中：同 `listener_controls` |
| `task<void> wait_connections_closed(const listener_endpoint& endpoint, operation_options options = {}) &` | 所属循环、运行中：同 `listener_controls`，超时也覆盖控制排队；宿主 shutdown 抛 `operation_canceled`，未知端点抛 `std::invalid_argument` |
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

- **阻塞池**：上例的明文请求流服务本身不需要池。TLS 凭据、CA 与上下文准备、运行期首次编译路由以及[托管静态根](#api-static-root-h)的初始扫描需要所属循环借用 `blocking_pool`；缺池或拒绝时传播失败，不退回 Worker 同步执行。安装的客户端还须满足各自的启动要求。
- **出站与状态**：可直接在 `server` 上用 `install` 注册 Worker 能力、用 `use_worker_state` 注册状态工厂。要借用已有客户端或状态，可在上例的请求流回调中显式分发到同 Worker 的 [`router`](#api-router-h)。

#### 5.1.12 `class http_server_group final : public listener_controls<http_server_group>, public standalone_host_configuration<http_server_group>, public dispatch_configuration<http_server_group>` —— 多循环共享服务

| 声明 | 说明 |
| --- | --- |
| `using http_server_callbacks_factory = move_only_function<http_server_callbacks(const worker_ref&)>;` | 成员回调工厂：空可调用对象同步抛 `std::invalid_argument`；由 `http_server_group` 独占，`start()` 在各成员自身 `event_loop_ref` 线程上按成员顺序各调用一次 |

同一服务部署在调用方拥有的多个循环上。同步配置无需驱动循环；异步控制挂起时不阻塞成员循环并在显式 caller worker（可为成员）恢复；须驱动存活循环直到 shutdown 完成。`request_stop()` 从不停止调用方循环；任一成员退役停止整组。只有 `start()` 会在准备监听前依次构造回调，并在返回或抛错前销毁工厂。每个成员须设置相同的回调成员（比较有无，不比较目标），否则抛 `std::invalid_argument`；共享的线程安全目标仍受支持。工厂抛出时启动失败并关闭全部成员，已构造的回调像 shutdown 时一样在会话后于各自循环退役。同一监听的 TLS 票据密钥、QUIC secret 与 CID 目录在组内共享；Windows 共用一个原生 acceptor。

组不可复制、不可移动；除两种独立宿主共有的配置面外，还直接公开继承 `listener_controls<http_server_group>`。控制与生命周期入口均为 `&`（或 `const&`）限定，须在具名左值宿主上调用。传入静态根配置时，初始扫描使用 `start(caller)` 的 `caller` 阻塞池，周期刷新只用首个成员 `worker(0)` 的阻塞池，两者可以不同。

| 声明 | 说明 |
| --- | --- |
| `explicit http_server_group(argument_list<event_loop_ref> loops)`<br>`http_server_group(argument_list<event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config = {})` | 成员循环列表（可选回调工厂）；单参构造适合直接通过 `.routes(fn)` 为各 Worker 装配路由 |
| `~http_server_group()` | 析构 |
| `http_server_group(const http_server_group&) = delete` | 禁止复制：组唯一拥有成员监听与会话 |
| `http_server_group& operator=(const http_server_group&) = delete` | 禁止复制赋值 |
| `http_server_group(http_server_group&&) = delete` | 禁止移动 |
| `http_server_group& operator=(http_server_group&&) = delete` | 禁止移动赋值 |
| `task<void> add_connection_service(worker_ref caller, listen_config config) &` | 同 `http_server::add_connection_service()`：启动前暂存，不调用回调工厂、不封存路由；运行期按整组事务新增 |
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
server.append_listener({
    .address_ = "127.0.0.1",
    .service_ = ruvia::http_service{.port_ = 8080, .dispatch_ = ruvia::http_dispatch::request_stream},
});
runtime.start();
const auto startup = [&]() -> ruvia::task<void> { co_await server.start(loops[0].worker()); };
loops[0].submit(startup()).take_value().take_value();  // 仅外部控制线程阻塞
// 服务结束时，保持成员循环运行，直到 shutdown 完成。
const auto shutdown = [&]() -> ruvia::task<void> { co_await server.shutdown(loops[0].worker()); };
loops[0].submit(shutdown()).take_value().take_value();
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

[`routes.h`](#api-routes-h) 提供 Laravel 风格的显式路由声明面 `ruvia::routes` 与作用域分组 `ruvia::route_group`。五种宿主通过 [`dispatch_configuration`](#api-dispatch-configuration-h) 的 `routes(fn)` / `clear_routes()` 装配或清空路由，共用[处理器与模型签名](#api-route-handler-h)。[`router.h`](#api-router-h) 还提供可独立挂在 `request_stream` 上的 Worker 本地显式路由器。

<a id="api-routes-h"></a>

### 6.1 `"ruvia/routes.h"` —— Laravel 风格路由声明与普通控制器

源码：[../ruvia-web/include/ruvia/routes.h](../ruvia-web/include/ruvia/routes.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 6.1.1 定位要点

- **普通 `final` 控制器，零宏零基类**：控制器是普通的 `final`、可默认构造类，不需要任何类内宏、静态注册器或框架基类。路由注册直接接受成员函数指针（如 `&users_controller::show`）或任意可调用对象/lambda。违反 `final` 或不可默认构造在编译期被 `route_binding` 约束拦截。
- **一次声明、每 `(host, worker, Controller)` 独立实例**：领域路由集中在普通函数 `void(ruvia::routes&)` 中声明，经 `host.routes(fn)` 装配到任意五大宿主（[`application`](#api-app-h)、[`http_server`](#api-http-server-h)、[`http_server_group`](#api-http-server-h)、[`test_app`](#api-test-app-h)、[`router`](#api-router-h)），可多次调用组合多个路由模块。路由计划在首次启用路由服务、`test_app` 首次 `dispatch()` 或 `router::freeze()` 时编译一次；每个 `(host, worker, Controller)` 独立默认构造一份控制器实例并在所属 worker 上退役销毁，处理器成员函数始终在所属 worker 上对该实例调用，可安全持有无锁成员状态。
- **注册失败不留残项**：每次注册先保存方法、路径、协议和升级配置，再接管修饰符和处理器。`on()` / `all()` 一次登记整组方法，失败不会留下部分路由或待构造的处理器。`host.routes(fn)` 仅在 `fn` 正常返回后发布本批声明；回调内捕获单次注册的异常后可以继续声明其他路由。`test_app` 在注册回调中禁止重入配置或 `dispatch()`，`router` 禁止重入配置或 `freeze()`，违约抛 `std::logic_error`。
- **实例隔离**：`on()` / `all()` 只保存一份可拷贝处理器和路由修饰符原型。每个 Worker 为每个显式方法分别构造可调用对象与路由中间件；成员函数仍按控制器类型共享实例，隐式 `HEAD` 使用 `GET` 的实例。单方法可传仅移动处理器，但仅限单 Worker；多 Worker 编译路由计划时抛 `std::invalid_argument`。
- **普通静态库链接**：由于不依赖全局静态初始化器，控制器与路由模块放入普通静态库并通过常规 `target_link_libraries(...)` 链接即可被发现与保留，无需特殊链接脚本、whole-archive 或注册宏。
- **路径规范形式**：路由模式与请求路径按同一规范形式比较（`ruvia::uri_paths_equivalent`）：以字面 `/` 切段，段内按百分号解码后的字节比较；`"/users/%61dmin"` 命中 `"/users/admin"`，十六进制大小写无关，`%2F` 留在段内。前缀作用域中间件、前缀错误处理器与解码后的路径参数使用同一形式；仅拼写不同的两个模式属于重复注册。
- **路径模式**：静态段 `/api/hello`；命名参数段 `/api/users/:id`（`c.request().param("id")`）；尾部通配 `/api/files/*`（`c.request().param("*")`）。反向生成用 [`context::url_for`](#api-context-h)，模式即路由身份。
- **隐式 HEAD**：`get` 路由（缓冲与响应流/SSE）同时应答 `HEAD`，同一处理器与中间件运行、正文省略；WebSocket 路由不提供隐式 `HEAD`，需显式 `head`。
- **自动 JSON Body 绑定**：在 `post` / `put` / `patch` 路由上，若未显式绑定请求体校验器（如 `json_body<T>` / `form_body<T>` / `body_model<T>` / `request_input<T>`），且处理器参数列表恰包含 1 个未绑定的 `const M&`（满足 `request_json_input<M>`），框架自动追加 `json_body<M>` 完成 JSON 解析与校验。
- **修饰符位置**：模板实参修饰符写在方法名之后（如 `r.post<ruvia::body_limit<65536>>(...)`），按值传入的可拷贝修饰符写在 `handler` 之后作为尾随参数（如 `r.get("/status", &ctrl::status, auth_middleware{}, ruvia::rate_limit({.rps_ = 10}))`）；升级路由（`websocket` / `connect` / `connect_protocol`）支持可选的单个配置对象（`websocket_route_config` / `http_tunnel_route_config`）与零或多个尾随修饰符。

#### 6.1.2 使用指引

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
    ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
        co_return ruvia::response::text(std::string(c.request().param("id").value()));
    }
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c) {
        co_return ruvia::response::body({.status_ = ruvia::http_status::created});
    }
    ruvia::task<ruvia::http_response> item(ruvia::buffered_context& c) {
        co_return ruvia::response::body();
    }
    ruvia::task<ruvia::http_response> status(ruvia::buffered_context& c) const {
        co_return ruvia::response::text(ruvia::static_text("ok"));
    }
};

inline void user_routes(ruvia::routes& r) {
    r.group<auth_middleware>("/api", [](auto& api) {
        api.get("/users/:id", &users_controller::show);
        api.post<ruvia::body_limit<65536>, ruvia::rate_limit<10, 1000>>("/users", &users_controller::create);
        api.on({ruvia::http_known_method::put, ruvia::http_known_method::delete_}, "/items/:id", &users_controller::item);
        api.group("/admin", [](auto& admin) {
            admin.get("/status", &users_controller::status);
        });
    });
}
```

- **中间件顺序**：宿主 `use<T>()` / 命中的 `use_at<T>()` → 外层到内层 `group(...)` 修饰符与 `route_group::use(...)` → 路由自身模板与尾随修饰符 →（可选自动 `json_body<M>`）→ 处理器。
- **匹配阶段约束**：例如 `r.group("/api/v1/:admin", ruvia::where("admin", is_admin_path), [](auto& g) { ... })` 或模板形式 `ruvia::where<"admin", is_admin_path>`。返回 `false` 等价于该候选路由不存在，先于中间件、正文上限及升级端点选择；`HEAD` 回退、`405` 和自动 `OPTIONS` 也只考虑匹配的路由。
- **扩展方法**：`add(method, path, handler, ...)` 按精确线上 token 路由（区分大小写）。非法 token 和 `CONNECT` 在注册时抛 `std::invalid_argument`；隧道须用 `connect()` 或 `connect_protocol()`。扩展方法只接受静态路径，405 与 `OPTIONS` 的 `Allow` 按 token 字典序列出该路径的扩展方法。
- **`QUERY`**：用 `add("QUERY", path, handler)` 注册。按 [RFC 10008 §§2–2.1](https://www.rfc-editor.org/rfc/rfc10008.html#section-2) 视为安全且幂等；即使请求体为空，缺失或无效的 `Content-Type`（包括 `multipart` 缺少合法 `boundary`）也在发送 `100 Continue` 或分派前按 `400` 拒绝。处理器负责检查资源是否支持该类型（不支持可回 `415`），并对内容与声明不一致的请求返回 `4xx`，不可猜测类型代替声明。
- **CONNECT 隧道**：`connect(authority, handler, ...)` 先匹配 `host:port`，未命中才回退到 `"*"`，与声明顺序无关。匹配与检重都按规范主机和端口数值比较，例如 `EXAMPLE.test:0443` 与 `example.test:443` 等价。`connect_protocol(protocol, path, handler, ...)` 按协议和路径匹配，协议须为非空 HTTP token，拒绝保留给 WebSocket 的 `websocket`。`websocket`、`connect-udp` 和 `connect-ip` 均不区分大小写；`connect-udp` 自动启用 HTTP Datagram。组前缀只作用于升级协议隧道路径；组级中间件总会运行。

#### 6.1.3 `ruvia::routes`、`ruvia::route_group` 与 `route_configurator`

`using route_configurator = function_ref<void(routes&)>;` —— 领域路由声明函数视图；五大宿主的 `routes(fn)` 接受任意满足 `void(routes&)` 的可调用对象（空函数指针/空可调用对象同步抛 `std::invalid_argument`）。

`class routes final`（不可拷贝、不可移动，由宿主创建并按左值引用传给 `configure(routes&)`）与 `template <typename... group_models> class route_group final`（仅可移动构造、不可拷贝、不可移动赋值，由 `group(prefix, ...)` 创建）以及 [`router`](#api-router-h) 共同继承同一路由注册面（全部注册方法均标 `& RUVIA_LIFETIMEBOUND`）：

| 声明 | 说明 |
| --- | --- |
| `template <route_modifier... modifiers, typename fn_type, typename... trailing_types> auto& add(std::string_view method, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | 通用 HTTP 路由注册（支持自定义扩展方法）；`handler` 可为普通 `final` 默认可构造控制器的成员函数指针、函数指针、`move_only_function` 或 lambda，后接零或多个可拷贝 `route_modifier` 值；空处理器抛 `std::invalid_argument` |
| `get` / `post` / `put` / `patch` / `del` / `head` / `options`（签名同 `add`） | 标准 HTTP 方法快捷入口（`del` 注册 `DELETE`；`get` 同时提供隐式 `HEAD`；`post` / `put` / `patch` 支持单一未绑定 `const M&` 参数的自动 `json_body<M>`） |
| `template <route_modifier... modifiers, typename fn_type, typename... trailing_types> auto& on(argument_list<http_known_method> methods, std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | 为多个已知可路由方法注册同一可拷贝处理器；`methods` 为空、重复或含非法方法、`connect` 时，注册立即抛 `std::invalid_argument` |
| `template <route_modifier... modifiers, typename fn_type, typename... trailing_types> auto& all(std::string_view path, fn_type&& handler, trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | 等价 `on({get, post, put, patch, delete_, options}, ...)`（不含 `head`，由 `get` 隐式提供） |
| `websocket(std::string_view path, fn_type&& handler, [websocket_route_config config,] trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | WebSocket 路由（HTTP/1.1 Upgrade `GET` 与 RFC 8441/9220 扩展 `CONNECT`）；可选传入至多一个 [`websocket_route_config`](#api-websocket-h) |
| `connect(std::string_view authority, fn_type&& handler, [http_tunnel_route_config config,] trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | 普通 `CONNECT` 隧道路由（精确 `host:port` 或 `"*"`）；可选传入至多一个 [`http_tunnel_route_config`](#api-http-tunnel-h) |
| `connect_protocol(std::string_view protocol, std::string_view path, fn_type&& handler, [http_tunnel_route_config config,] trailing_types&&... trailing) & RUVIA_LIFETIMEBOUND` | 扩展 `CONNECT` 协议隧道路由；`"connect-udp"` 自动启用 HTTP Datagram |
| `template <route_modifier... modifiers, typename... args_types> [[nodiscard]] route_group<...> group(std::string_view prefix, args_types&&... group_modifiers) & RUVIA_LIFETIMEBOUND`<br>`template <route_modifier... modifiers, typename... args_types> auto& group(std::string_view prefix, args_types&&... args) & RUVIA_LIFETIMEBOUND` | 创建继承前缀、组级中间件与组级已校验模型类型列表的 `route_group<GroupModels...>` 句柄，或传入末尾回调 `[](auto& g) { ... }` 在作用域内注册子路由与嵌套分组（空回调抛 `std::invalid_argument`） |
| `route_group::use<modifiers...>() & RUVIA_LIFETIMEBOUND`<br>`route_group::use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND` | 仅 `route_group`：向当前组追加非模型校验类的组级修饰符（**编译期拒绝模型绑定校验器**——组级模型校验器须在 `group(prefix, ...)` 创建组时传入，以编码进 `route_group<GroupModels...>` 类型） |

| 处理器类别 | 返回类型 | 参数与成员限定 |
| --- | --- | --- |
| 缓冲响应方法路由 | `http_response`、`Model`（`json_serializable<Model>`）或相应 `task<T>` | `(buffered_context&)` 或 `(buffered_context&, const Models&...)`；成员函数支持无引用限定、`&`、`const`、`const&` 与 `noexcept` |
| 流式响应方法路由 | `void` 或 `task<void>` | `(stream_context&)` 或 `(stream_context&, const Models&...)`；成员限定同上 |
| WebSocket（`websocket`） | `task<void>` | `(upgraded_context&, websocket&)` 或 `(upgraded_context&, websocket&, const Models&...)`；成员限定同上 |
| 隧道（`connect`、`connect_protocol`） | `task<void>` | `(upgraded_context&, http_tunnel&)` 或 `(upgraded_context&, http_tunnel&, const Models&...)`；成员限定同上 |

- **返回类型语义**：返回 `task<http_response>` / `http_response` 或 `task<Model>` / `Model`（自动经 `ruvia::response::json(model)` 序列化为 `200 application/json`）的路由为缓冲响应路由（同步返回形态在未挂起路径零额外用户协程帧分配）；返回 `task<void>` / `void` 的方法路由为响应流路由，处理器通过 [`c.response().stream()` / `stream_text()` / `stream_sse()` / `send()`](#api-context-h) 输出；WebSocket/隧道处理器在握手完成后运行，接收 `(upgraded_context&, websocket&)` 或 `(upgraded_context&, http_tunnel&)`（以及可选已校验模型）。

<a id="api-dispatch-configuration-h"></a>

### 6.2 `"ruvia/dispatch_configuration.h"` —— 宿主共享分发配置

源码：[../ruvia-web/include/ruvia/dispatch_configuration.h](../ruvia-web/include/ruvia/dispatch_configuration.h)

#### 6.2.1 `template <typename host_type> class dispatch_configuration`

[`application`](#api-app-h)、[`http_server`、`http_server_group`](#api-http-server-h)、[`test_app`](#api-test-app-h) 和 [`router`](#api-router-h) 均公开继承 `dispatch_configuration<host_type>`。五者共用路由装配、中间件、Worker 状态、静态根发布者、全局与前缀回退、限流和安装器入口。构造函数私有，仅宿主可构造。

- **生命周期守卫**：`application` 只在停机时接受配置；独立宿主只在 `start` 冷任务尚未封存配置且未请求停止时接受配置；`test_app` 须在首次 `dispatch()` 前配置，`router` 须在所属 Worker 上 `freeze()` 前配置。守卫拒绝时抛 `std::logic_error`。
- **安装范围**：除 `router` 外，四种宿主可安装能力目录变更。`router` 不托管客户端，只能借入同 Worker 客户端；`test_app` 同时支持托管和借入。`bind_client` 不修改宿主目录，也不转移客户端的启动与收尾责任。
- **清除与析构**：`clear_middlewares()`、`clear_worker_states()`、`clear_error_handler()` / `clear_error_handlers()`、`clear_not_found_handler()` / `clear_not_found_handlers()` 与 `clear_rate_limit()` 清除对应设置；被清除的处理器在宿主释放守卫后才销毁，其析构函数可重入宿主。
- **左值宿主限定**：下表全部成员均为 `& RUVIA_LIFETIMEBOUND` 限定：宿主是按地址固定、被 worker 与处理器引用的具名对象，链式调用基于返回的 `host_type&`，不可对右值宿主表达式调用。

| 声明 | 说明 |
| --- | --- |
| `template <detail::route_configurator_callable fn_type> host_type& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND` | 追加一批[路由声明](#api-routes-h)，同步调用 `configure(ruvia::routes&)`，正常返回才发布；空可调用对象抛 `std::invalid_argument` |
| `host_type& clear_routes() & RUVIA_LIFETIMEBOUND` | 清空路由声明，不改变监听服务的 `dispatch_`，也不清除中间件、静态根或回退处理器 |
| `template <typename installer_type> host_type& install(installer_type&& installer) & RUVIA_LIFETIMEBOUND` | 优先调用宿主安装器一次（如 `.install(ruvia::bind_client(client, alias))`）；支持能力目录的宿主也接受[可重放的目录安装器](#api-worker-capability-h)（如 `.install(ruvia::use_db(cfg))`） |
| `template <typename middleware_type, typename... args_types> requires detail::host_middleware_factory<middleware_type, args_types...> host_type& use(args_types&&... args) & RUVIA_LIFETIMEBOUND`<br>`template <int = 0, detail::host_middleware_value modifier_type> host_type& use(modifier_type&& modifier) & RUVIA_LIFETIMEBOUND` | 按注册顺序登记宿主级中间件，位于组与路由中间件之前。传入构造实参或可复制的中间件原型，见[实例与作用域](#api-middleware-h)。`use` 和 `use_at` 的两种形式都在编译期拒绝模型校验器、路由策略和声明正文上限的中间件；请改在组或路由上声明。 |
| `template <typename middleware_type, typename... args_types> requires detail::host_middleware_factory<middleware_type, args_types...> host_type& use_at(const middleware_scope_options& options, args_types&&... args) & RUVIA_LIFETIMEBOUND`<br>`template <int = 0, detail::host_middleware_value modifier_type> host_type& use_at(const middleware_scope_options& options, modifier_type&& modifier) & RUVIA_LIFETIMEBOUND` | 先规范化并保存 `options.prefix_`，再接管构造参数或中间件原型。整段匹配请求路径、百分号解码比较、忽略尾随斜杠（`"/admin"` 覆盖 `/admin`、`/admin/x`、`/%61dmin/x`，不覆盖 `/administrator`）。声明 `ruvia_runs_on_unmatched_requests = true` 的中间件（如 `cors_middleware`、`security_headers_middleware`）同样作用于该前缀下的 404/405/501、自动 `OPTIONS` 与静态文件请求。前缀 `"/"` 抛 `std::invalid_argument`。 |
| `template <typename state_type, typename factory_type> host_type& use_worker_state(factory_type&& factory) & RUVIA_LIFETIMEBOUND` | 宿主按类型保存一份无参工厂；空工厂或重复注册抛 `std::invalid_argument`。每个 Worker 每次启动在自身线程按注册顺序调用各工厂一次，可能与其他 Worker 并发调用同一工厂；工厂抛错则启动失败，已构造实例逆序销毁。工厂直接返回 `state_type` 纯右值时无需拷贝或移动。请求或投递任务只借用所在 Worker 的实例，见 [`worker_services`](#api-worker-services-h) |
| `template <typename state_type> host_type& use_worker_state() & RUVIA_LIFETIMEBOUND` | 在所属 Worker 上直接默认构造，支持不可拷贝、不可移动的状态；`state_type` 不可默认构造时 `static_assert` |
| `host_type& clear_middlewares() & RUVIA_LIFETIMEBOUND` / `host_type& clear_worker_states() & RUVIA_LIFETIMEBOUND` | 清空已注册的宿主中间件或 Worker 状态工厂 |
| `host_type& on_error(http_error_handler handler) & RUVIA_LIFETIMEBOUND` / `host_type& clear_error_handler() & RUVIA_LIFETIMEBOUND` / `host_type& clear_error_handlers() & RUVIA_LIFETIMEBOUND` | 注册或清除宿主级（或全部含前缀作用域的）错误处理器（类型见 [`http_error.h`](#api-http-error-h)）；重复注册非空处理器或传入空 `http_error_handler{}` 抛 `std::invalid_argument` |
| `host_type& on_not_found(http_not_found_handler handler) & RUVIA_LIFETIMEBOUND` / `host_type& clear_not_found_handler() & RUVIA_LIFETIMEBOUND` / `host_type& clear_not_found_handlers() & RUVIA_LIFETIMEBOUND` | 注册或清除宿主级（或全部含前缀作用域的）未命中处理器；重复注册或传入空处理器抛 `std::invalid_argument` |
| `host_type& on_error_at(scoped_error_handler_options options) & RUVIA_LIFETIMEBOUND` | 注册时先复制 `prefix_`，再接管 `handler_`。最深的匹配前缀胜出，整段匹配、百分号解码比较、忽略尾随斜杠；空处理器、等价前缀重复（`"/api"`、`"/api/"`、`"/%61pi"`）或前缀 `"/"` 抛 `std::invalid_argument`；无前缀形式仍是宿主级回退 |
| `host_type& on_not_found_at(scoped_not_found_handler_options options) & RUVIA_LIFETIMEBOUND` | 前缀作用域未命中处理器，规则同上 |
| `host_type& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND` | 挂载[共享发布者](#api-static-root-h)，不启动额外刷新任务。传入已移走的发布者抛 `std::invalid_argument`，原挂载不变 |
| `host_type& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND` | 除 `router` 外可用。调用时校验并复制全部借用文本，失败保留原设置。应用每次 `run()`、独立宿主在 `start` 扫描并按配置[周期刷新](#api-static-root-h)；测试宿主在首次 `dispatch()` 扫描，不启动定时器 |
| `host_type& clear_static_root() & RUVIA_LIFETIMEBOUND` | 清除文档根，不影响其他宿主挂载的同一发布者 |
| `host_type& set_rate_limit(rate_limit_config config) & RUVIA_LIFETIMEBOUND` / `host_type& clear_rate_limit() & RUVIA_LIFETIMEBOUND` | 设置或清除宿主级限流（配置见 [`rate_limiting.h`](#api-rate-limiting-h)）：进入路由分发的请求（命中与否）按客户端地址计数，替换先前规则；与路由级 `rate_limit<>` 同时生效，更严者为准；worker 本地计数，N 个 worker 最多放行 N 倍 |

<a id="api-router-h"></a>

### 6.3 `"ruvia/router.h"` —— 显式路由器

源码：[../ruvia-web/include/ruvia/router.h](../ruvia-web/include/ruvia/router.h)

#### 6.3.1 定位要点

- **独立路由引擎**：显式拥有、worker 本地，不依赖 `application`。公有继承 `dispatch_configuration<router>` 与共享路由注册面（见 [6.1](#api-routes-h)），既支持直接链式注册路由与普通 `final` 控制器成员函数指针（`get` / `post` / `del` / `add` / `group` 等），也支持经 `routes(fn)` 复用领域路由声明函数 `void(ruvia::routes&)`，共享同一路由编译与分发引擎（参数、HEAD 回退、OPTIONS/405/501、single-shot 中间件、限流、错误处理、URL 生成、缓冲子请求）。
- **线程模型**：在所属 worker 上配置并 `freeze()`，再在同一 worker 的 `request_stream` 回调中 `co_await dispatch(stream)`。处理器、控制器与中间件实例属于本 router，并发请求只在该 worker 上交错；每个 worker 一个 router，不跨 worker 共享可变处理器。
- **寿命**：router 保留其 worker；配置、封存以及最后一个所有者的析构都在该 worker 上执行。处理器捕获的引用须覆盖全部分发。分发任务保留已封存状态，router 门面不必长于该任务，但请求必须长于它。
- **不可复制、不可移动**：拷贝/移动构造与赋值全部 `= delete`，按地址固定持有。

#### 6.3.2 使用指引

```cpp
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"

// 位于所属 loop 的服务协程内；server.shutdown() 完成前保持 rt 存活。
ruvia::router rt(loop.worker());
rt.routes(user_routes);
rt.set_rate_limit({.rule_ = {.max_requests_ = 100, .window_ = std::chrono::seconds(1)}});
rt.get("/items/:id", [](ruvia::buffered_context& c) {
    return ruvia::response::text(std::string(c.request().param("id").value()));
});
rt.post<ruvia::body_limit<4096>>("/items", [](ruvia::buffered_context&) {
    return ruvia::response::body({.status_ = ruvia::http_status::created});
});
rt.get("/health", [](ruvia::stream_context& c) -> ruvia::task<void> {
    co_await c.response().stream().finish();
});
rt.websocket("/ws", [](ruvia::upgraded_context&, ruvia::websocket& ws) -> ruvia::task<void> {
    while (auto message = co_await ws.read()) {
        co_await ws.send_borrowed(*message);
    }
});
rt.freeze();
ruvia::http_server server(loop,
    {.request_stream_ = [&](ruvia::request_stream& stream) { return rt.dispatch(stream); }});
server.append_listener({
    .address_ = "127.0.0.1",
    .service_ = ruvia::http_service{.port_ = 8080, .dispatch_ = ruvia::http_dispatch::request_stream},
});
```

- **处理器参数与返回值**：与 [6.1.3](#api-routes-h) 完全一致；缓冲路由首参必须为 `buffered_context&`，流式路由首参必须为 `stream_context&`，WebSocket 与隧道路由分别接收 `(upgraded_context&, websocket&)` 和 `(upgraded_context&, http_tunnel&)`。所有路由都要求上下文与会话的引用类型精确匹配，不接受公共基类 `context&` 或隐式转换。
- **注册与封存**：路由注册、创建分组和 `route_group::use` 仅限所属 Worker 在 `freeze()` 前执行，否则抛 `std::logic_error`。注册先保存路由文本和升级配置，再接管修饰符和处理器；接管期间重入同一 `router` 修改配置或调用 `freeze()` 也抛 `std::logic_error`。`freeze()` 成功后，已取得的组句柄也不能再修改配置。
- **运行时路径约束**：`rt.get("/:page", handler, ruvia::where("page", matches_page))` 与 `rt.group("/:admin", ruvia::where("admin", matches_admin))` 可用捕获配置的闭包。宿主持有谓词，谓词须支持跨 Worker 并发只读调用，引用捕获必须覆盖分发寿命；不要在谓词中阻塞或保留传入的视图。
- **升级路由**：WebSocket/隧道路由的中间件链终端经 `request_stream::accept_websocket()` / `accept_tunnel()` 握手（CONNECT 回 `200`，HTTP/1.1 Upgrade 回 `101`），再以已协商上下文与会话对象运行处理器；握手被拒绝或请求未提供升级时回答 `400`，不运行处理器。见 [`request_stream.h`](#api-request-stream-h)。
- **借入客户端与状态**：`.install(ruvia::bind_client(client, alias))` 与 `bind_worker_state` 把调用方拥有的客户端和状态借给本 router 分发的请求。`ruvia::redis(c, alias)`、`ruvia::db(c, alias)`、`c.http_client(alias)` 和 `c.worker_state<T>()` 优先选用 router 的显式绑定；未命中时回退到宿主注册。
- **借入约束**：客户端必须运行在本 router 的 worker 上（否则 `std::invalid_argument`）；同类别别名唯一，`"default"` 为无别名查找所指；客户端与状态须覆盖全部分发——在服务本 router 的宿主 shutdown 完成后才关闭或销毁。

#### 6.3.3 API 目录

处理器可直接传入，也可使用 [`route_handler.h`](#api-route-handler-h) 中的拥有型回调。

`class router final : public dispatch_configuration<router>`：在所属 Worker 上 `freeze()` 前接受[共享分发配置](#api-dispatch-configuration-h)，包括 `routes(fn)` / `clear_routes()`；静态根只接受已构建的发布者，不接受配置，客户端只支持借入。还可直接使用 [6.1.3](#api-routes-h) 的路由注册与分组方法：`add`、`get`/`post`/`put`/`patch`/`del`/`head`/`options`、`on`、`all`、`websocket`、`connect`、`connect_protocol`、`group`。

| 声明 | 说明 |
| --- | --- |
| `explicit router(worker_ref worker)` | 绑定并保留 [`worker_ref`](ruvia-core.md#api-worker-ref-h) |
| `~router()` | 最后一个所有者的析构在所属 worker 上执行 |
| `router(const router&) = delete` / `operator=(const router&) = delete` / `router(router&&) = delete` / `operator=(router&&) = delete` | 地址固定持有，不可复制或移动 |
| `.install(ruvia::bind_client(client, alias))` | 在 `freeze()` 前[借用同 Worker 客户端](#api-worker-capability-h)，支持 HTTP、SQL、Redis，省略别名即 `"default"` |
| `template <typename state_type> router& bind_worker_state(state_type& state RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND` | 借入调用方拥有的可变状态实例，每类型一份，router 从不销毁它 |
| `router& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND`<br>`router& clear_static_root() & RUVIA_LIFETIMEBOUND` | `freeze()` 前只接受已构建的[发布者](#api-static-root-h)。在 Worker 外构造并共享，或在 Worker 上用 `auto publisher = co_await ruvia::static_root_publisher::open_async(worker, config);` 再挂载 |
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

调用方可只包含此头来持有处理器或约束其返回类型，无需创建宿主。路由按外层组到内层组再到路由的顺序合并模型校验器（及 `post` / `put` / `patch` 的自动 `json_body<M>`）；处理器可按此顺序接收模型的 `const&`，也可只执行校验而不接收模型。模型引用只在相应中间件的下游调用期间有效。

**响应寿命**：`return ruvia::response::json(view);` 在局部所有者销毁前同步完成编码，响应独立拥有正文。`model_string_view`、只读 `span`、`json_value_view` / `json_object_view` 和 `project_as` 借用视图（`model_projection_view`）都适用。`return model;` / `co_return model;` 则由框架稍后经 `ruvia::response::json(...)` 编码；按值返回拥有型 `RUVIA_MODEL`（含 SQL/Redis 实体与 `entity_rows<M>`）、`json_value` / `json_object` 或[拥有型投影 `project_as<Out>(std::move(rows))`](#api-model-json-h)。从动态视图提取独立结果可用 `view.get<ruvia::json_value>()`，须处理预算不足等导致的空值。

---

<a id="web-context"></a>

## 7. 请求上下文、响应与 HTTP 错误

本章覆盖处理器与中间件的正交分面请求上下文 `context`（以及已协商 WebSocket / 隧道处理器使用的正交上下文 `upgraded_context`）：只读请求元数据门面（`c.request()` → `context_request`）、请求体流与缓冲读取门面（`c.body()` → `context_body`）、响应选择/编辑/文件/流式写出门面（`c.response()` → `context_response<host_type>`）、传输与连接控制门面（`c.transport()` → `context_transport` / `http_context_transport`）、无状态响应工厂 `ruvia::response::*`、子请求、请求级状态（`request_state`）、发送进度（`response_send.h`）、连接信息（`connection_info.h`），以及非抛出式应用错误视图与值 `http_error_view` / `http_error_value`、`request_param_error`、`request_bind_error`。出站字节 [`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h) 归属 `ruvia::http`。借用期、Share-Nothing 与响应体所有权的通用原则见 [生命周期、线程与错误模型](#web-lifecycle)。

<a id="api-context-h"></a>

### 7.1 `"ruvia/context.h"` —— 正交分面请求上下文

源码：[../ruvia-web/include/ruvia/context.h](../ruvia-web/include/ruvia/context.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 7.1.1 定位要点

- **四正交分面 + 无状态响应工厂**：`context` 将职责拆分为四个正交轻量门面，按值返回、零额外分配，均借用宿主 `context`（删除 `&&` / `const&&` 重载）：
  - `c.request()`（`context_request`）：方法、目标、路径参数、查询串、请求头、Cookie 与内容协商（纯只读）。
  - `c.body()`（`context_body`）：拉式请求体流、缓冲读取/解码、丢弃、multipart 与 trailers。
  - `c.response()`：响应选择 `set(...)`、元数据编辑 `edit()` / `overrides()`、文件与静态文件响应、错误/未命中调用，以及流式宿主的 `send()` / `send_file()` / `stream()` / `stream_text()` / `stream_sse()`。
  - `c.transport()`（`http_context_transport`；`upgraded_context` 上为 `context_transport`）：`connection()`、`connection_state()`、`early_data()`、`abort()`，以及 HTTP 阶段的 `inform()`、`push()`、`advertise_origins()`、`advertise_alternative_service()`。
  - 构造纯缓冲响应使用无状态静态工厂 `ruvia::response::text(...)`、`ruvia::response::json(...)`、`ruvia::response::body(...)`、`ruvia::response::html(...)`、`ruvia::response::redirect(...)`、`ruvia::response::error(...)`、`ruvia::response::health()`、`ruvia::response::readiness(...)`（[`"ruvia/context_response.h"`](#api-context-response-h)），不依赖任何 `context` 实例，业务服务与单测可直接构造响应。
  - Worker 资源经 [`worker_services_access`](#api-worker-services-h) 访问（`worker_state<T>()`、`run_blocking()`、`env()`、`http_client()`）；数据层经自由函数 `ruvia::db(c)` / `ruvia::redis(c)` 获取；命令式模型绑定经 [`"ruvia/model_binding.h"`](#api-model-binding-h) 的自由函数 `ruvia::read_json<T>(c)`、`read_form<T>(c)`、`read_query<T>(c)` 等执行。
- **路由角色**：`buffered_context` 和 `stream_context` 都是 `context` 的 `final` 派生类，共享请求存储和操作作用域，不能相互转换。前者的处理器返回 `http_response` 或拥有型 JSON 模型；后者可直接写出完整响应或逐块生成正文。两者均可经 `c.body()` 读取流式请求体。握手后仅交付 `upgraded_context&` 和对应会话。
- **按职责包含**：处理器包含 `"ruvia/context.h"` 即可使用上述分面与 `ruvia::response::*`。只接收 `c.request()` 的工具函数可单独包含 [`"ruvia/context_request.h"`](#api-context-request-h)，无需依赖 `context` 的完整定义。
- **router 内**：在 [`router::dispatch`](#api-router-h) 中，worker 资源优先使用该 router 对应的状态类型或客户端别名绑定，未命中时回退到宿主；执行器与客户端绑定本请求的操作寿命与 `stop_token()`。
- **不可复制/移动**：上述上下文均由框架构造并按引用借用，不能复制、移动或在请求结束后使用。
- **按需包含能力头**：`"ruvia/context.h"` 仅引入轻量 `validation_issue.h`，不传递包含 `<filesystem>`、`connection_info.h` 或模型 schema 模板；调用 `ruvia::read_json<T>(c)` 等自由函数模型读取器须按需包含 [`"ruvia/model_binding.h"`](#api-model-binding-h)，调用 `ruvia::response::json(value)` 须使目标类型满足 `json_serializable`（按需包含 [`"ruvia/model_json.h"`](#api-model-json-h) 或 [`"ruvia/json_value.h"`](#api-json-value-h)）。访问其他能力按需包含其定义头：[`"ruvia/connection_info.h"`](#api-connection-info-h)、[`"ruvia/http_request_head_view.h"`](ruvia-http.md#api-http-request-head-view-h)、`"ruvia/http_client.h"`、`"ruvia/websocket.h"`、`"ruvia/http_tunnel.h"`、`"ruvia/streaming.h"`、`"ruvia/session.h"`（`ruvia::session(c)` / `ruvia::try_session(c)`）。

#### 7.1.2 使用指引

**读取请求**

```cpp
ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
    const auto id = c.request().param<std::uint64_t>("id");
    if (!id) {
        co_return ruvia::response::error(id.error());
    }
    const auto verbose = c.request().query<bool>("verbose");
    if (!verbose) {
        co_return ruvia::response::error(verbose.error());
    }
    const auto lang = c.request().negotiate(ruvia::context_request::negotiable_field::language, {"en", "zh"});
    const auto body = co_await c.body().read_text();                    // 视图借用 context
    co_return ruvia::response::text(std::string(body), {.status_ = ruvia::http_status::ok});
}
```

- **类型化参数**：`param<T>` / `query<T>` 支持标准整数（`request_integer` / `standard_integer`）、`bool` 与浮点（`std::floating_point`），返回 `tl::expected<std::optional<T>, request_param_error>`；缺失为含 `std::nullopt` 的成功值，存在但非法或越界返回 `request_param_error`（可隐式转为 `http_error_view` 传入 `ruvia::response::error(...)` / `c.response().respond_error(...)`，状态 `400`）。
- **重复字段**：`header()` / `query()` / `cookie()` 取首个出现；会话 ID、CSRF 令牌等安全单值字段用 `unique_cookie()` / `unique_header()` / `unique_query()`，重复时返回 `repeated` 而不选取任何一个（[`http_unique_field_lookup`](ruvia-http.md#api-http-header-h)）。
- **读写分离与逐次正文操作**：`c.request()` 为纯粹只读头与元数据视图；所有会推进流、触发解压与缓存的请求体读取方法均位于 `c.body()` 上（`stream()`、`read_text()`、`read_bytes()`、`read_string()`、`discard()`、`discard_or_close()`、`multipart()`、`multipart_stream()`、`trailers()`、`trailer()`、`unique_trailer()`）。命令式类型化模型读取位于 [`"ruvia/model_binding.h"`](#api-model-binding-h)（`ruvia::read_json<T>(c)`、`read_form<T>(c)`、`read_body_model<T>(c)`、`read_input<T>(c)`、条件 `_if` 变体以及同步 `read_query<T>(c)` / `read_params<T>(c)` / `read_headers<T>(c)` / `read_cookies<T>(c)`）。`operation` 约束读取、内容解码或丢弃；即使正文已缓存，也在返回前检查截止期。超时或停止抛 `std::system_error`（`timed_out` / `operation_canceled`），保留已收字节供重试。非正相对超时或 `0` 解析配额抛 `std::invalid_argument`；服务器正文超时独立生效。
- **缓冲正文互斥**：加载或解码期间，只允许一个操作消费缓冲正文；重叠调用抛 `std::logic_error`。首个操作结束后可重试，后续读取复用已解码的字节。
- **流式正文**：在未触发缓冲读取前，任意方法路由都可直接通过 `c.body().stream()` / `c.body().multipart_stream()`（[`streaming.h`](#api-streaming-h)）按块拉取请求体。

**构造与选择响应**

```cpp
ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c) {
    const std::array headers{ruvia::http_header_view{"X-Custom", "value"}};
    const std::array cookies{
        ruvia::set_cookie_options{.name_ = "sid", .value_ = "v", .secret_ = "0123456789abcdef0123456789abcdef"},
        ruvia::set_cookie_options{.name_ = "legacy", .attributes_ = {.max_age_ = std::chrono::seconds{0}}},
    };
    std::string body("created\n");
    co_return ruvia::response::text(std::move(body), {.status_ = ruvia::http_status::created, .headers_ = headers, .cookies_ = cookies});
}
```

- **工厂只构造**：`ruvia::response::body` / `text` / `json` / `json_raw` / `html` / `redirect` / `error` / `health` / `readiness` 返回独立 `http_response`；由缓冲处理器 `co_return`，或在中间件中交给 `c.response().set(...)`。每次构造只带本次 `response_options`，不继承其他响应。
- **字段覆盖规则**：`headers_` 中某名称的首行替换工厂已有同名字段，其后同名行追加（ASCII 不区分大小写）；工厂自行决定的字段（`redirect` 的 `extra.status_` / `Location`，`error` 的 `extra.status_` / `Content-Type`，健康/就绪响应的 `extra.status_`）由调用方提供时抛 `std::invalid_argument`。
- **三种编辑面**：`c.response().set(http_response&&)` 替换选定响应（丢弃旧响应全部字段）；`c.response().edit()` 只修改当前已选响应；`c.response().overrides()` 是跨替换策略，在缓冲交付、流提交或升级握手时应用一次，同名字段覆盖处理器的值，**也作用于错误响应**；显式 `c.response().overrides().status()` 连错误状态也覆盖。需要跨 `next()` 保留的字段写入 `c.response().overrides()`；`Content-Range`、`ETag` 等表示相关字段不要放入策略。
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
| `std::string take_body() && noexcept` | 仅右值移交正文存储，不复制堆上字节；源正文为空，状态与首部不变。可将结果直接交给 `ruvia::response::body()` 或 `ruvia::response::text()` |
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
| `location_` | `borrowed_text` | `{}` | URI 引用：保留已有 `%HH` 与首个 `#`，其后 `#` 编码为 `%23`；拒绝 CR/LF，以及绝对或 `//` 引用 authority 中的 `\`。HTTP(S) 和 `//` 引用要求非空主机且不得带用户信息；路径、查询中的 `@` 不受影响（RFC 9110 §4.2.4） |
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
| `priority_` | `std::optional<http_priority_fields>` | `{}` | RFC 9218 优先级（[`http_priority.h`](ruvia-http.md#api-http-priority-h)）。未设置时保留已有 `Priority`；显式传入 `http_priority_fields{}` 则删除该字段 |

`context_response_editor`：已选响应（`c.response().edit()`）或跨替换策略（`c.response().overrides()`）的元数据编辑能力；不暴露可绕过提交检查的引用，每次修改都检查尚未提交。构造私有。

| 声明 | 说明 |
| --- | --- |
| `void status(http_status_code status_code)` | 设置状态 |
| `void header(std::string_view name, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace)` | 设置头，默认替换，可用 `http_response_header_mode::append` 追加（[`http_response_headers.h`](ruvia-http.md#api-http-response-headers-h)） |
| `void priority(http_priority_fields fields)` | 设置响应优先级；`priority({})` 清除当前编辑目标的 `Priority`，不写出空字段 |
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

`enum class readiness_state : std::uint8_t { ready, unavailable }` 与 `struct readiness_response_options final { readiness_state state_{ready}; borrowed_text unavailable_reason_{"service is not ready"}; };`。

**`struct response final`**（无状态静态 HTTP 响应工厂，`response() = delete`，不依赖任何 `context` 实例）：

| 声明 | 说明 |
| --- | --- |
| `static http_response body(response_options options = {})` | 无正文响应 |
| `static http_response body(outbound_bytes content, response_options options = {})` | 原始正文（[`outbound_bytes`](ruvia-http.md#api-outbound-bytes-h)：复制视图、接管拥有型右值或保活 `shared_bytes`） |
| `static http_response body(static_text content, response_options options = {})` | 零拷贝静态正文 |
| `template <std::same_as<response_body_sequence> sequence_type> static http_response body(sequence_type&& content, response_options options = {})` | 接管[定长序列](ruvia-http.md#api-response-body-sequence)，按顺序发送独占、共享和文件区间，不拼成连续缓冲，也不动态压缩 |
| `static http_response text(outbound_bytes content, response_options options = {})`<br>`static http_response text(static_text content, response_options options = {})` | `text/plain; charset=UTF-8` + `X-Content-Type-Options: nosniff`，`options` 中已有则保留 |
| `template <json_serializable t_type> static http_response json(const t_type& value, response_options options = {})` | 序列化 `RUVIA_MODEL`（含 SQL/Redis 实体与 `entity_rows<M>`）、模型数组/JSON 值、[`project_as`](#api-model-json-h) 投影或任意满足 `json_model_codec<t_type>::serialize(value)` / `to_json(value)` 的类型为 `application/json` |
| `static http_response json_raw(outbound_bytes content, response_options options = {})`<br>`static http_response json_raw(static_text content, response_options options = {})` | 以已构造或静态 JSON 字节生成 `application/json` 响应 |
| `static http_response html(outbound_bytes content, response_options options = {})`<br>`static http_response html(static_text content, response_options options = {})` | `text/html` 响应 |
| `static http_response redirect(redirect_response_options options, response_options extra = {})` | 状态取自 `options`；`extra.status_` 或 `extra.headers_` 含 `Location` 抛 `std::invalid_argument` |
| `static http_response error(http_status_code status, response_options extra = {})`<br>`static http_response error(http_error_view info, response_options extra = {})` | 默认错误正文（见 [`http_error.h`](#api-http-error-h)；`http_error_value`、`request_param_error`、`request_bind_error` 均可隐式转为 `http_error_view`）；状态与 `Content-Type` 来自错误信息，`extra.status_` 或 `Content-Type` 抛 `std::invalid_argument` |
| `static http_response health(response_options extra = {})` | `200` 健康探针响应；`extra.status_` 抛 `std::invalid_argument` |
| `static http_response readiness(readiness_response_options options = {}, response_options extra = {})` | `ready` 返回 `200`，`unavailable` 返回 `503`；`extra.status_` 抛 `std::invalid_argument` |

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
| `std::string_view host() const noexcept` | 跨 HTTP/1.1、HTTP/2 与 HTTP/3 的有效请求主机/authority：有 `authority()` 时返回之，否则返回唯一 `Host` 头值，缺失或重复时返回空视图 |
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

<a id="api-response-send-h"></a>

#### 7.1.5 `"ruvia/response_send.h"` —— 本地发送结果与进度

源码：[ruvia/response_send.h](../ruvia-web/include/ruvia/response_send.h)

**等待完整响应**：`c.response().file()` / `static_file()` 只构造响应，`c.response().set(...)` 只选择响应。要在流式处理器或 `request_stream` 内获知发送结果，使用 `stream.response().send(...)` 或 `stream.response().send_file(...)`；每个请求只能提交一次。

```cpp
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
                         ruvia::http_native_path_string path, ruvia::http_file_slice slice,
                         ruvia::http_response_file_identity identity) {
    ruvia::response_body_sequence body;
    body.append(std::move(title));
    body.append("\n");
    body.append_file(std::move(path), slice, identity);
    (void)co_await stream.response().send(ruvia::response::body(std::move(body)));
}
```

- **结果**：`response_send_result::status_`（`http_status_code`）是最终写出的状态，包括缺失文件的 `404` 等错误响应；`body_bytes_`（`std::uint64_t`）为内容编码后的正文长度，多范围含边界和各段字段，不含响应头、传输分帧、TLS 或 QUIC 开销。HEAD、304 及其他无正文响应计零，不采用其声明的表示长度。
- **完成点**：HTTP/1 等待 TCP/TLS 写操作完成；HTTP/2 等待含本流 END_STREAM 的 socket 写批次完成；HTTP/3 等待携带本流最终偏移及 FIN 的报文完成本地 UDP 发送。均不代表对端确认或应用已读取。QUIC 仍可为重传保留共享数据，直到确认或流释放。
- **定长文件与分段正文**：HTTP/2 发送最后一块正文后，即使连接或流的可用窗口恰好归零，也无需对端再发 `WINDOW_UPDATE` 才能结束响应。HTTP/2、HTTP/3 在交付最后一块前仍会校验末尾的零长度文件区间；校验失败时重置已提交的流。
- **失败**：超时、停止或传输失败抛异常，不返回成功结果。启动前已停止不会提交；进行中的输出中断按 [9.2](#api-streaming-h) 处理。捕获异常后可用 `stream.response().send_progress()` 读取已经确认的前缀。文件短读或快照校验失败会中断发送；已提交后不能改发错误页。
- **文件 I/O**：打开及快照校验需要阻塞池。Linux 明文 HTTP/1 的定长单文件区间（包括普通文件响应和显式区间写入）可用 `sendfile`。阻塞池排队、等待 socket 可写和重试共享写入无进展期限，只有实际写入才续期。取消后仍等待在途操作退出，`send_progress()` 计入已经写出的前缀。Windows 使用重叠 I/O 与 IOCP，明文 HTTP/1 的大单文件区间可走 `TransmitFile`。不支持原生发送时从尚未发送的偏移继续位置读。自行指定文件片段时只能使用受信任的路径；`unchecked()` 不验证文件身份。
- **缓存与文件**：`shared_bytes` 只免去应用交接与切片的正文复制，所有别名都必须保持字节不变。协议分帧、压缩、加密仍可能复制。静态索引文件用 `co_await stream.response().send(co_await stream.response().static_file(root, options))`；此时 `send()` 的操作期限不含此前的构造步骤。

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
  - 空正文 `416` 不沿用文件的 `Content-Type`、`Content-Encoding` 或 `Content-Language`，`Content-Range` 仍使用所选表示的总长度。
- **文件摘要**：`head.headers_` 的摘要描述原文件。发送完整文件（含覆盖全部字节的单段范围）时保留；HEAD、截取部分字节或生成多段响应时移除 `Content-Digest` 和 `Content-MD5`，保留选定表示的 `Repr-Digest` 和 `Digest`（RFC 9530 §§2–3）。自动选择预压缩变体、生成 `304` 或 `416` 时不沿用这四个摘要。

#### 7.1.6 `ruvia::context` 与四个分面类型

**`context` 核心成员**（继承 `worker_services_access<context>`；不可拷贝、不可移动，`protected: ~context()`）：

| 声明 | 说明 |
| --- | --- |
| `context_request request() const& noexcept RUVIA_LIFETIMEBOUND` | 纯只读请求元数据门面（`const&& = delete`） |
| `context_body body() & noexcept RUVIA_LIFETIMEBOUND` | 请求体流、缓冲读取、multipart 与 trailers 门面（`&& = delete`） |
| `context_response<context> response() & noexcept RUVIA_LIFETIMEBOUND` | 响应选择、编辑、文件与错误门面（`&& = delete`；`stream_context::response()` 返回 `context_response<stream_context>`） |
| `http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND` | 连接元数据、1xx 临时响应、HTTP/2 Push、通告与中断门面（`&& = delete`） |
| `const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 本请求借用的 worker 句柄（`const&& = delete`） |
| `::ruvia::stop_token stop_token() const noexcept` | 观察 worker 关闭、业务期限到期、子请求取消与流式响应客户端离开；`http_client()`、`db()`、`redis()`、`run_blocking()` 自动绑定 |
| `::ruvia::stop_token worker_stop_token() const noexcept` | 仅观察 worker 关闭（不含单请求断连或子请求取消） |
| `std::exception_ptr exception() const noexcept` | 使当前中间件/处理器分发失败的异常，无则空 |
| `ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND`<br>`const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND` | 请求级类型化状态绑定与查询面（`&&` 与 `const&&` 均 `= delete`） |
| `task<dispatch_response> dispatch(dispatch_options options) &` | 进程内子请求（最多嵌套 8 层） |
| `bool is_subrequest() const noexcept` | 当前是否为子请求 |
| `std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const` | 按已注册模式反向生成路径 |

**`class context_body final`**（由 `c.body()` 返回）：

| 声明 | 说明 |
| --- | --- |
| `body_reader& stream() const` | 拉式请求体流读取器（[`streaming.h`](#api-streaming-h)）；缓冲成功后启动读取返回 EOF，不重放缓存；已丢弃或前次非中断消费失败时抛 `std::logic_error` |
| `task<std::string_view> read_text(operation_options operation = {}) const` | **异常通道**：缓冲并解码未读正文，返回借用 context 的视图；缓冲成功后 O(1) 复用缓存；并发消费、已丢弃或前次非中断消费失败抛 `std::logic_error`，超时/取消抛 `std::system_error` |
| `task<std::span<const std::byte>> read_bytes(operation_options operation = {}) const` | 与 `read_text()` 共用解码缓存与单车道状态机 |
| `task<std::string> read_string(operation_options operation = {}) const` | 返回解码后正文的拥有型拷贝并保留内部缓存 |
| `task<void> discard(operation_options operation = {}) const` | 丢弃剩余正文；缓冲成功后丢弃不清除缓存；重复丢弃为空操作 |
| `task<bool> discard_or_close(operation_options operation = {.timeout_ = timeout_duration(std::chrono::milliseconds(500))}) const` | 提前拒绝请求时有界丢弃剩余正文；到达 EOF 返回 `true`，超时/取消/超限/解码失败返回 `false` 并标记连接不再复用 |
| `task<std::vector<multipart_part>> multipart(operation_options operation = {}) const` | 缓冲并解析 `multipart/form-data`，解码受支持的 `Content-Encoding` |
| `multipart_reader multipart_stream() const` | 边到达边解析 `stream()` 的 multipart；不解码内容编码（有编码回 415，非法 Content-Encoding 回 400） |
| `const http_header_block& trailers() const noexcept`<br>`std::optional<std::string_view> trailer(std::string_view name) const noexcept`<br>`http_unique_field_lookup unique_trailer(std::string_view name) const noexcept` | 正文读至 EOF 后的完整 trailer 字段块及按名/唯一查找 |

**`template <typename host_type> class context_response final`**：用 `auto out = c.response()` 取得借用分面。`context` 与 `buffered_context` 返回 `context_response<context>`，`stream_context` 返回 `context_response<stream_context>`，[原始请求回调](#api-request-stream-h)返回 `context_response<request_stream>`。三者不能互转，权限由宿主类型决定：

| 宿主 | 可替换、编辑和查看缓冲响应，调用未命中处理器 | 可直接发送和流式写出 |
| --- | --- | --- |
| `context` / `buffered_context` | 是 | 否 |
| `stream_context` | 是 | 是 |
| `request_stream` | 否，只能选择一次 | 是 |

`file()`、`static_file()`、`invoke_error()` 和 `respond_error()` 在返回冷任务前保存所需输入。任务属于发起操作的请求上下文或原始回调；对应作用域结束后再启动抛 `std::logic_error`。以下按路由上下文说明，原始回调的错误处理规则见 [9.1.2](#api-request-stream-h)。

| 声明 | 说明 |
| --- | --- |
| `void set(http_response&& response) const` | 将独立响应移入 context，替换丢弃旧响应全部字段；`set()` 后再启动 `next()` 是控制流错误；提交后不得替换 |
| `context_response_editor edit() const noexcept` | 编辑已 `set()` 的缓冲响应；无响应或已提交时修改抛 `std::logic_error` |
| `context_response_editor overrides() const noexcept` | 跨替换策略 editor，在缓冲交付、流提交或升级握手时应用一次，也作用于错误响应 |
| `const http_response* current() const noexcept` | 只读观察已选缓冲响应（不含待应用 `overrides()`）；无响应为 `nullptr` |
| `bool committed() const noexcept` | 响应头或流/升级是否已提交 |
| `task<http_response> file(file_response_options options, response_options head = {}) const` | 构造文件响应（阻塞池打开，发送前复检；不可用回 `404`，阻塞池拒绝回 `503`） |
| `task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) const`（`const static_root_snapshot&& = delete`） | 从静态目录快照构造响应（空 `root` 同步抛 `std::logic_error`） |
| `task<http_response> invoke_error(http_status_code status \| http_error_view info, response_options extra = {}) const` | 经匹配作用域/全局 `on_error` 处理器构造并返回独立错误 `http_response`（不改写当前已选响应） |
| `task<void> respond_error(http_status_code status \| http_error_view info, response_options extra = {}) const` | 经匹配 `on_error` 格式化错误并保存为当前上下文响应 |
| `task<http_response> invoke_not_found() const` | 任务启动后调用匹配的未命中处理器，未配置时生成默认 `404`；处理器可直接返回 `c.response().file(...)` 等任务 |
| `task<response_send_result> send(http_response&& response, operation_options operation = {}) const` | 流式宿主：提交并等待完整响应本地写出 |
| `task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) const` | 流式宿主：按 `file()` 规则打开文件并等待完整写出 |
| `response_send_progress send_progress() const noexcept` | 流式宿主：取当前发送进度快照 |
| `response_stream_head stream(response_options head = {}) const`<br>`response_stream_head stream_text(response_options head = {}) const`<br>`sse_head stream_sse(response_options head = {}) const` | 流式宿主：暂存流式响应或 SSE 响应头（[`streaming.h`](#api-streaming-h)） |

**`class context_transport`** 与 **`class http_context_transport final : public context_transport`**（由 `c.transport()` / `upgraded_context::transport()` / `request_stream::transport()` 返回）：

| 声明 | 说明 |
| --- | --- |
| `const connection_info& connection() const noexcept` | 请求级连接元数据（访问成员按需包含 [`"ruvia/connection_info.h"`](#api-connection-info-h)） |
| `std::shared_ptr<void> connection_state() const noexcept` | 复制 `connection_open_` 返回状态的共享所有权 |
| `bool early_data() const noexcept` | 请求是否可能被重放：本跳实际使用 0-RTT，或请求头出现 `Early-Data`（即使为空、非法或重复）。子请求继承该标记。它不是本跳 TLS 握手状态的证明。除 `GET`、`HEAD`、`OPTIONS`、`TRACE`、`QUERY` 外，框架在进入应用前直接返回 `425`，不调用错误处理器（[RFC 8470 §5.1](https://www.rfc-editor.org/rfc/rfc8470.html#section-5.1)） |
| `void abort() const noexcept` | 立即关闭整个底层传输（含 HTTP/2、HTTP/3 全部流） |
| `task<void> inform(const http_interim_response_head& response, operation_options operation = {}) const` | 仅 `http_context_transport`：发送 1xx 临时响应头（如 `103 Early Hints`）；传输写失败抛 `std::system_error`（不经 `on_error`），HTTP/2、HTTP/3 的单流复位不结束连接 |
| `bool push(http_request_head_view request) const` | 仅 `http_context_transport`：在本 HTTP/2 连接排入推送承诺；对端禁用推送或本端无可用流槽时返回 `false`。请求非法、指示 `Cache-Control: no-store` 或超过当前出站字段上限时抛 `std::invalid_argument`。首次响应头（含 1xx）未取得对端并发额度时仅取消该推送流，不影响父请求，`inform()` 报告 `connection_reset`（见[推送提交规则](ruvia-http.md#api-http2-connection-h)） |
| `bool advertise_origins(argument_list<std::string_view> origins) const` | 仅 `http_context_transport`：发送 HTTP/2 / HTTP/3 ORIGIN 帧（需 TLS） |
| `bool advertise_alternative_service(std::string_view value) const` | 仅 `http_context_transport`：发送 HTTP/2 ALTSVC 帧。提交时若值不符合 [`Alt-Svc` 生成规则](ruvia-http.md#api-http-alt-svc-h)或超过帧载荷上限，抛 `std::invalid_argument`；不支持通告或当前无法排队时返回 `false` |

> 会话访问通过自由函数 [`ruvia::session(c)` / `ruvia::try_session(c)`](#api-session-h) 统一作用于 `context` 与 `upgraded_context`；命令式模型读取通过 [`"ruvia/model_binding.h"`](#api-model-binding-h) 中的自由函数 `ruvia::read_json<T>(c)`、`read_form<T>(c)`、`read_query<T>(c)` 等执行。

#### 7.1.7 `class upgraded_context final : public worker_services_access<upgraded_context>`

已协商 WebSocket 与 CONNECT / 扩展 CONNECT 隧道路由统一接收正交上下文 `upgraded_context&`（配合 `websocket&` 或 `http_tunnel&`），仅保留升级后真实有效的只读请求元数据、状态绑定与连接/Worker 服务，不暴露升级后已失效的缓冲响应或流式写入接口。继承 `worker_services_access<upgraded_context>`（以及 `ruvia::db(c)` / `ruvia::redis(c)` / `ruvia::session(c)` / `ruvia::try_session(c)`）。

| 声明 | 说明 |
| --- | --- |
| `upgraded_context(const upgraded_context&) = delete` / `operator=(const upgraded_context&) = delete`<br>`upgraded_context(upgraded_context&&) = delete` / `operator=(upgraded_context&&) = delete` | 由框架拥有并按引用借给升级路由处理器，不可复制或移动 |
| `[[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND` | 只读握手请求头与路径/查询/Cookie 参数门面（`const&& = delete`） |
| `[[nodiscard]] context_transport transport() & noexcept RUVIA_LIFETIMEBOUND` | 连接元数据（`connection()`）、`connection_state()`、`early_data()` 与 `abort()`（`&& = delete`） |
| `[[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND` | 请求级类型化状态绑定与查询面（`&&` 与 `const&&` 均 `= delete`） |
| `[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 所属 Worker 句柄（`const&& = delete`） |
| `[[nodiscard]] ::ruvia::stop_token stop_token() const noexcept` | 观察 Worker 停止与请求取消 |
| `[[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept` | 仅观察 Worker 停止 |
| `[[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const` | 按已注册路由模式反向生成路径（契约同 `context::url_for`） |

<a id="api-connection-info-h"></a>

### 7.2 `"ruvia/connection_info.h"` —— 请求连接元数据

源码：[../ruvia-web/include/ruvia/connection_info.h](../ruvia-web/include/ruvia/connection_info.h)

`class connection_info final`：来自服务器适配器的请求级连接元数据（不在 HTTP 消息字节中），由 `c.transport().connection()`、`stream.transport().connection()` 与 `upgraded_context::transport().connection()` 返回只读引用；`context.h` 仅前置声明 `connection_info`，需要读取其成员的调用方按需包含本头。可直接读取 `connection_id()`、`local()`、`remote()`，或用 `endpoint_snapshot()` 取得独立的 [`connection_endpoints`](#api-connection-transport-h) 值；该快照不包含转发后的 `client()` 或借用的 TLS 信息。`connection_info` 满足 `noexcept` 拷贝/移动构造与赋值，构造私有。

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

- **纯值应用错误**：应用层以纯值类型表达业务与绑定失败：`http_error_view` 为支持指定初始化的非拥有错误视图聚合（直接传入 `ruvia::response::error()`、`c.response().respond_error()` 与 `http_error_handler`）；`http_error_value` 为可跨异步边界传递的拥有型错误值（经 `http_error_view::to_owned()` 显式拥有化，左值可隐式转回 `http_error_view`）；另提供 `request_param_error`（`query<T>()` / `param<T>()`）与 `request_bind_error`（`read_json<T>(c)` / `read_form<T>(c)` / `read_body_model<T>(c)` / `read_input<T>(c)` 及条件读取方法），均可隐式转为 `http_error_view`（或调 `.view()` / `.to_owned()`）交给 `ruvia::response::error(...)` 或 `co_await c.response().respond_error(...)`。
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

`on_error` 可直接检查结构化 `error.allowed_methods()` 位掩码、`error.extension_methods()` 与 `error.has_allowed_methods()`，无需手拆字符串。无论是路由自动触发的 `405`，还是业务主动调用 `ruvia::response::error` / `c.response().respond_error` / `c.response().invoke_error` 传入携带允许方法集的 `405` `http_error_view`，只要最终响应仍为 `405` 且业务未自行设置 `Allow`，框架都会经 `http_response::allow_methods` 自动补齐规范的 `Allow` 头；若 `on_error` 或 `c.response().overrides().status(...)` 将状态改为 `404` 等非 `405` 状态，自动补入的 `Allow` 会被移除（业务显式设置的 `Allow` 原样保留）。

手工构造 `405` 且没有提供方法集时，须显式设置 `Allow`（可用 `allow_methods(0)` 表示暂不允许任何方法）。`401` 和 `407` 分别须提供 `WWW-Authenticate` 和 `Proxy-Authenticate` 质询。写出器不会猜测认证方案或允许的方法；缺少必需字段的响应头不能提交。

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
| `[[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND` | 借用为 `http_error_view` 直接传入 `ruvia::response::error(...)` / `c.response().respond_error(...)`（`const&& = delete`） |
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

本章覆盖中间件协议（`middleware` 概念与单次 `next`）、路由策略、内置安全中间件、滑动窗口限流与可插拔会话（`session_store`；Redis 存储见 [`"ruvia/redis_session.h"`](#api-redis-session-h)）。注册入口（`use` / `use_at` / 路由与分组修饰符）见 [`dispatch_configuration`](#api-dispatch-configuration-h) 与 [`"ruvia/routes.h"`](#api-routes-h)；模型校验中间件见 [`model_binding.h`](#api-model-binding-h)。

<a id="api-middleware-h"></a>

### 8.1 `"ruvia/middleware.h"` —— 中间件协议与路由策略

源码：[../ruvia-web/include/ruvia/middleware.h](../ruvia-web/include/ruvia/middleware.h)

示例：[../examples/http_server.cpp](../examples/http_server.cpp)

#### 8.1.1 定位要点

- **中间件**：任何 `final` 类，带公开成员 `task<void> invoke(context&, next&)`（可为 `const`），不继承任何基类。框架通过每类型入口组合它，并从静态成员读取路由属性。
- **单一响应路径**：自行产生响应的中间件在返回前调用 `c.response().set(...)`；否则必须 `co_await next_value()`。两者都没做时，分发以 `std::logic_error`（“context is not finalized”）失败。
- **实例与作用域**：每次 `use` / `use_at` 注册在每个 Worker 上各有一个实例，所有适用的请求共用它。组和路由中间件则按 Worker、路由和方法分别实例化；同一次 `on` 或 `all` 注册的不同方法也不共享实例。重复注册同一类型不会合并实例。
- **按类型注册**：`use<T>(args...)` / `use_at<T>(opts, args...)` 在注册时保存衰减后的实参，Worker 装配路由时以这些值的 `const&` 构造 `T`。不能从这些常量引用构造 `T` 时编译失败。无参注册与路由模板修饰符要求类型可默认构造。
- **按值注册**：`use(mw)`、`use_at(opts, mw)` 和组、路由的值修饰符要求 `std::copy_constructible<M>`。注册时保存不可变原型，Worker 装配路由时拷贝构造各实例。即使类型没有数据成员，也不会改调用户定义的默认构造函数。用工厂构造后按值注册的 `session_middleware` 每次拷贝都会重新调用工厂，保持 `session_store` 隔离。
- **包含要求**：本头只前向声明 `context`（在中间件实现中操作 `context` 成员时按需包含 [`"ruvia/context.h"`](#api-context-h)）。调用 `use<T>()` / `use_at<T>()` 只需包含对应宿主头（`app.h`、`http_server.h`、`router.h` 或 `test_app.h`，均已包含 [`"ruvia/dispatch_configuration.h"`](#api-dispatch-configuration-h)）；内置中间件头已带齐。

#### 8.1.2 `next` 的调用状态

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

#### 8.1.3 中间件可声明的静态属性

| 静态成员 | 类型 | 作用 |
| --- | --- | --- |
| `ruvia_runs_on_unmatched_requests` | `static constexpr bool` | `true` 时该中间件也包裹 404/405/501/自动 `OPTIONS`/静态文件终端（安全头、CORS、请求 ID 等）；支持 `use<T>()` 全局注册与 `use_at` 前缀作用域注册 |
| `ruvia_request_body_limit_bytes` | `static constexpr std::size_t` | 必须为正。只能在组或路由上声明，服务器在接收正文**之前**读取；与其他正文上限取最小值 |
| `ruvia_uses_route_rate_limit` | `static constexpr bool` | 标记使用路由级限流（[`rate_limit<>`](#api-rate-limiting-h) 使用） |

#### 8.1.4 API 目录

| 符号 | 说明 |
| --- | --- |
| `using route_handler = function_ref<task<http_response>(buffered_context&)>;` | 缓冲响应处理器的非拥有同步调用引用（[`function_ref`](ruvia-core.md#api-function-ref-h)） |
| `using route_stream_handler = function_ref<task<void>(stream_context&)>;` | 流式响应或升级处理器的非拥有同步调用引用 |
| `using route_middleware = function_ref<task<void>(context&, next&)>;` | 中间件处理器的非拥有同步调用引用 |
| `template <typename middleware_type> concept middleware` | `std::is_class_v` 且 `std::is_final_v`（不剥离 cvref），并且 `&middleware_type::invoke` 可转换为 `task<void> (middleware_type::*)(context&, next&)` 或其 `const` 版本 |
| `template <typename policy_type> concept route_policy` | `final` 类（不剥离 cvref），不是中间件或模型校验器，且为 `where` 或声明正的编译期正文上限；不作为中间件执行 |
| `template <typename modifier_type> concept route_modifier` | 剥离 cvref 后满足 `route_policy` 或 `middleware`；如声明了正文上限，必须是能无窄化转换为 `std::size_t` 的正整型常量。适用于 `routes` / `route_group` / `router` 模板与尾随按值修饰符 |
| `template <std::size_t max_bytes> class body_limit final` | 路由策略：`static constexpr std::size_t ruvia_request_body_limit_bytes = max_bytes`；`max_bytes > 0`（`static_assert`）；只用于组或路由列表，`use()` / `use_at()` 拒绝 |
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
- CORS 不改变 404/405 等错误状态。获准的实际请求可读取错误响应；405 的 `Allow` 不会变成 `Access-Control-Allow-Methods`。自动 `OPTIONS` 要求资源确实支持所请求的方法；即使自定义未命中处理器返回 200，或另一个中间件扩大了 `Allow`，也不会额外授权。显式 `OPTIONS` 处理器或直接答复的 `request_stream` 回调可自行用 `Allow` 收窄许可。预检要求响应为 2xx、请求方法符合策略且符合最终响应所有 `Allow` 行合并后的方法列表（如有）、预检请求头全部获准；只返回本次请求的方法。`OPTIONS *` 不授予资源预检权限。所有 `OPTIONS` 的 `Vary` 还包含 `Access-Control-Request-Method` 和 `Access-Control-Request-Headers`。动态授权变化频繁时应谨慎设置 `max_age_` 和响应缓存时间，已缓存的答复不会触发新回调。
- 不要叠加多个 CORS 中间件，或与 `server_config::cors_` 同时使用。同一请求遇到多个策略时不合并授权，移除授权头并保留 `Vary`。

<a id="api-rate-limiting-h"></a>

### 8.3 `"ruvia/rate_limiting.h"` —— 滑动窗口限流

源码：[../ruvia-web/include/ruvia/rate_limiting.h](../ruvia-web/include/ruvia/rate_limiting.h)

示例：[../examples/runtime_ops.cpp](../examples/runtime_ops.cpp)

#### 8.3.1 定位要点

- **两级规则**：宿主级 [`set_rate_limit(rate_limit_config)`](#api-dispatch-configuration-h)（每个进入路由分发的请求，命中与否）与路由级 `ruvia::rate_limit<N, Ms>`（模板编译期规则）或值构造 `ruvia::rate_limit(rate_limit_options)` / `ruvia::rate_limit(rate_limit_rule)`（运行期配置，经 CTAD 推导并在 `router`/`route_group` 按值传递）。两者同时生效，更严者为准；同一路由叠加的每个声明各自独立计数，从不共享计数器。
- **worker 本地**：每个 worker 独立计数，N 个 worker 最多放行 N 倍规则。
- **键**：解析后的客户端地址（[`connection_info::client()`](#api-context-h)，受可信代理配置决定）：IPv4 与 IPv4-mapped IPv6 共用点分 IPv4 键；无 scope 的 IPv6 按 `/64` 前缀（`"v6/<16 hex>"`）；有 scope 的 IPv6 按完整 128 位地址加数值 scope（`"v6s/<32 hex>/<scope>"`）；等价 IPv6 拼写不产生额外配额。
- **算法**：每个键的窗口从首个请求开始、首尾相接。请求在 `previous × 当前窗口未经过比例 + current < max_requests_` 时放行并计入 `current`；间隔两个及以上窗口时 `previous` 归零；被拒绝的请求不计数。上一窗口计数线性淡出，不能在边界两侧各用一份完整配额。
- **拒绝**：`429`（code `too_many_requests`）经应用错误处理器应答，发送 `Cache-Control: no-store`（RFC 6585 §4），并附 `Retry-After`（估计值重新放行的最早整秒）与 `X-RateLimit-Limit` / `X-RateLimit-Remaining` / `X-RateLimit-Reset`（估计值降到零的时刻）。
- **容量**：每 worker 预分配 `capacity_per_worker_` 个键槽（长度超过 64 字节的业务键通过每表独立 CSPRNG 密钥的 HMAC-SHA256 折叠为定长无碰撞摘要槽键，不因键长直接触发溢出策略）；键从其哈希位置探测一段有界槽位，该段全被其他键的存活条目占用时按规则的 `overflow_policy_` 处理（即使表的其他部分空闲）；条目在其键连续两个窗口无请求后失效。
- **独立使用**：`sliding_window_rate_limiter` 与宿主级、路由级限流共用同一套滑动窗口判定，可搭配 `format_rate_limit_address_key`、`apply_rate_limit_headers` 用于 `request_stream`、`server_connection` 或自定义维度。
- **跨 Worker 配额**：`keyed_sliding_window_rate_limiter` 可在多个 Worker 间共享同一张固定容量的计数表，按用户、租户等业务键限流。用 `rate_limit_config` 构造时可调用 `decide(key)`；只指定容量时用 `decide(key, rule, scope)` 显式传入规则。不同 `scope` 分开计数，`capacity()` 返回容量，`has_default_rule()` 判断是否有默认规则。

```cpp
r.get<ruvia::rate_limit<10, 1000>>("/ready", &health_controller::ready);
r.post<ruvia::rate_limit<5, 60000, ruvia::rate_limit_overflow_policy::allow>>("/login", &auth_controller::login);

app.set_rate_limit({.rule_ = {.max_requests_ = 100, .window_ = std::chrono::seconds(1)}});

ruvia::sliding_window_rate_limiter limiter({.rule_ = {.max_requests_ = 20, .window_ = std::chrono::seconds(1)}});
if (const auto decision = limiter.decide(c.transport().connection().client().address()); !decision) {
    auto resp = ruvia::response::error({.status_ = ruvia::http_status::too_many_requests});
    ruvia::apply_rate_limit_headers(resp, decision);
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

编译门槛：无条件安装，**零 Redis 依赖**（Redis 会话后端 `redis_session_config` / `make_redis_session_store` / `redis_session_middleware` 位于可选 Redis 特性 [`"ruvia/redis_session.h"`](#api-redis-session-h)）。

示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)

#### 8.4.1 定位要点

- **可插拔存储**：`session_middleware` 支持共享实例（`std::shared_ptr<session_store>`）与每 Worker 工厂（`session_store_factory`）；跨上下文按请求解析存储（如 [`redis_session_middleware`](#api-redis-session-h)）直接复用公开原语 `run_session(...)`。自定义存储虚函数按值接收拥有型 `std::string`，可直接实现为惰性协程而不悬垂视图。
- **加载**：`session_middleware` 只在 Cookie 中的 ID 恰为 48 个小写十六进制字符（本中间件铸造的固定长度）时读取，其他 ID 视为不存在且不触碰后端存储；会话 Cookie 重复出现视同缺失（不加载，写入时签发新 ID）。
- **提交**：在响应头（含流头、WebSocket/CONNECT 握手）发送前，按 TTL 持久化变更或删除会话；新会话铸造随机 ID 写入 HttpOnly Cookie。提交开始后 `set()`、`set_raw_payload()`、`remove()`、`clear()`、`regenerate()` 抛 `std::logic_error`，`payload()` 仍可读。
- **冲突**：替换已过期或已撤销的会话失败为 HTTP `409`（code `session_conflict`）。

```cpp
// 使用自定义 session_store（零 Redis 依赖）：
app.use<ruvia::session_middleware>(my_store, ruvia::session_config{.ttl_ = std::chrono::hours(2)});

// 或使用 Redis 后端（启用 RUVIA_ENABLE_REDIS 并包含 "ruvia/redis_session.h"）：
// app.use<ruvia::redis_session_middleware>(ruvia::redis_session_config{.session_ = {.ttl_ = std::chrono::hours(2)}});

ruvia::task<ruvia::http_response> login(ruvia::buffered_context& c) {
    auto& sess = ruvia::session(c);      // 未绑定 session_middleware 抛 std::logic_error（可用 try_session(c) 判空）
    sess.set("user", "u_100");
    co_return ruvia::response::body();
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

本章覆盖不经路由的请求流分发（`request_stream`）、流式请求体与流式响应写入器、服务端/客户端共用的 WebSocket 会话，以及 CONNECT / CONNECT-UDP / Upgrade 隧道与 Capsule / HTTP Datagram 适配器。正文读取见 [`c.body().stream()`](#api-context-h) 与 [`stream.body().stream()`](#api-request-stream-h)；`multipart_stream()` 与流式响应入口见 [`context.h`](#api-context-h) / [`response_send.h`](#api-response-send-h)；WebSocket 与 CONNECT 路由注册见 [`"ruvia/routes.h"`](#api-routes-h) 与 [`"ruvia/router.h"`](#api-router-h)。

<a id="api-request-stream-h"></a>

### 9.1 `"ruvia/request_stream.h"` —— 请求流分发

源码：[../ruvia-web/include/ruvia/request_stream.h](../ruvia-web/include/ruvia/request_stream.h)

#### 9.1.1 定位要点

- **入口**：选择 `http_dispatch::request_stream` 的 HTTP 服务把每个 HTTP/1.1、HTTP/2、HTTP/3 请求交给宿主的 `http_server_callbacks::request_stream_`（类型 `request_stream_callback`），不经过路由；监听与回调配置见 [`"ruvia/http_server.h"`](#api-http-server-h)。`app.h` 已包含本头。
- **保留的服务器语义**：分帧与校验、无法在本连接承载的目标回 `421`、不安全的早期请求回 `425`（含任意 HTTP 版本的 `Early-Data` 标记）、不支持的 `Expect` 回 `417`、声明正文超过 `server_config::max_stream_body_bytes_` 回 `413`、流控和服务器超时照常生效，这些回答使用框架默认错误表示。
- **宿主表示策略**：`server_config::cors_` 与 `compression_` 同样作用于回调选择的每个响应。
- **跳过的应用层**：宿主路由、中间件、`static_root`、限流、错误和未命中回退不自动参与。回调可显式 `co_await rt.dispatch(stream)` 使用已冻结的本地 [`router`](#api-router-h) 的分发配置。两种路径都可使用宿主在本 Worker 上装配的状态与能力。
- **寿命**：对象由服务器拥有，不可复制或移动；只在回调任务运行期间有效，所有成员在该回调的 worker 上执行。多个 worker 可能共享同一回调目标（`application`）；`http_server_group` 为每个 worker 构建一个目标。
- **四分面与共用成员**：与 `context` 对称，提供 `request()`（只读 `const http_request&`）、`body()`（`request_stream_body`）、`response()`（`context_response<request_stream>`）与 `transport()`（`http_context_transport`）；通过 [`worker_services_access`](#api-worker-services-h) 访问 worker 状态、`run_blocking`、`env()`、`http_client()`；数据层通过自由函数 `ruvia::db(stream)` 与 `ruvia::redis(stream)` 取执行器。

#### 9.1.2 使用指引

- **选择且只选择一次**：回调必须在 `response().set(...)` / `co_await response().respond_error(...)`、`response().send(...)` / `send_file(...)`、`response().stream().commit()` / `finish()`、`accept_tunnel()`、`accept_websocket()`、终结性的 `reset_stream()` / `transport().abort()` 中选择一种。缓冲响应在回调返回后发送；[`send()` / `send_file()`](#api-response-send-h) 在回调内等待本地写出。创建冷任务不预留选择权；已有响应后再启动选择操作抛 `std::logic_error`，不会覆盖已选响应。
- **错误响应**：`co_await stream.response().invoke_error(info, extra)` 只生成独立的 `http_response`；`co_await stream.response().respond_error(info, extra)` 还会选定该响应。两者及文件操作的错误都使用框架默认表示，不调用宿主的 `on_error`。即使原始回调创建的任务在 `router::dispatch(stream)` 期间启动也是如此；只有路由上下文发起的操作使用匹配的路由错误处理器。
- **未选择**：回调正常返回而未选择响应时回 `500`；已提交但未 `finish()` 的响应流在返回后被正常结束。
- **失败归属**：线面提交前，回调失败用框架错误回答替换所选响应并释放其文件/正文资源；线面提交后，回调异常中止该流（HTTP/1 为整条连接）并上报到 `connection_failure_`。
- **隧道拒绝**：拒绝隧道请求时使用同一个 `response().stream()` writer 作答；成功的 CONNECT 2xx 或 `101` 只能经 `accept_tunnel()` 发送。
- **只取消读取**：`body().stream().read(operation)` 的超时/停止与 `reset_stream()` 互相独立，读取中断后仍可发送拒绝响应。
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
    if (auto writer = co_await stream.response().stream({.headers_ = head}).commit()) {
        while (auto chunk = co_await stream.body().stream().read()) {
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

#### 9.1.4 `class request_stream final`（及分面 `request_stream_body`、`context_response<request_stream>`）

基类：`worker_services_access<request_stream>`。

| 声明 | 说明 |
| --- | --- |
| `request_stream(const request_stream&) = delete` / `operator=(const request_stream&) = delete`<br>`request_stream(request_stream&&) = delete` / `operator=(request_stream&&) = delete` | 禁止复制或移动：对象由服务器拥有、地址固定 |
| `const http_request& request() const& noexcept RUVIA_LIFETIMEBOUND` | 方法、目标与首部字段（[`http_request`](ruvia-http.md#api-http-request-h)；`const&& = delete`）；正文经 `body().stream()` 读取 |
| `request_stream_body body() & noexcept RUVIA_LIFETIMEBOUND` | 请求体分面（`&& = delete`）：`stream()`（拉式 `body_reader&`，首次读发 `100 Continue`，隧道请求抛 `std::logic_error`）、`state()`（`request_body_state`）、`multipart_stream()`、`trailers()` / `trailer()` / `unique_trailer()` |
| `context_response<request_stream> response() & noexcept RUVIA_LIFETIMEBOUND` | 响应分面（`&& = delete`）：`set(http_response&&)`、`overrides()`、`committed()`、`file()`、`static_file()`、`invoke_error()`、`respond_error()`、`send()`、`send_file()`、`send_progress()`、`stream()`、`stream_text()`、`stream_sse()`；不提供 `edit()`、`current()` 或 `invoke_not_found()` |
| `http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND` | 传输分面（`&& = delete`）：`connection()`、`connection_state()`、`early_data()`、`abort()`、`inform()`、`push()`、`advertise_origins()`、`advertise_alternative_service()` |
| `const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` / `stop_token()` / `worker_stop_token()` | 所属 worker 句柄与取消令牌（`worker() const&& = delete`） |
| `void reset_stream() &` | 终结当前请求：HTTP/2 以 `CANCEL`、HTTP/3 以 `H3_REQUEST_CANCELLED` 只重置本流，HTTP/1 关闭连接；之后正常返回不再自动生成响应，后续异常仍上报 |
| `void reset_stream(http2_error_code error) &` / `void reset_stream(http3_error_code error) &` | 使用显式 HTTP/2 或 HTTP/3 错误码重置流；协议不符抛 `std::invalid_argument` |
| `bool tunnel_requested() const noexcept` | CONNECT 或扩展 CONNECT（RFC 9110 §9.3.6、RFC 8441、RFC 9220），或无正文且提供 `Upgrade` 的 HTTP/1.1 请求（RFC 9110 §7.8）时为 `true` |
| `task<http_tunnel*> accept_tunnel(http_status_code status = http_status::ok, http_tunnel_route_config config = {}) &` | 提交成功头（含 `response().overrides()`）并返回非空隧道字节流指针：CONNECT 须为 2xx，HTTP/1.1 Upgrade 须为 `101`；非隧道请求或已提交响应/隧道时抛 `std::logic_error` |
| `task<websocket_accept_result> accept_websocket(websocket_route_config config = {}) &` | 调用时拥有配置（含子协议）；握手拒绝时 `session()` 为 `nullptr` 并选定错误响应；已选择响应/接受时抛 `std::logic_error` |

#### 9.1.5 `request_stream_callback`

| 声明 | 说明 |
| --- | --- |
| `using request_stream_callback = move_only_function<task<void>(request_stream&) const>` | 宿主拥有的处理器，服务所有 `http_dispatch::request_stream` 监听器；返回的任务完成即请求结束。空函数指针与目标析构重入的契约同 `access_log_callback`（见 [`"ruvia/server_observation.h"`](#api-server-observation-h)） |

<a id="api-streaming-h"></a>

### 9.2 `"ruvia/streaming.h"` —— 流式请求体与流式响应

源码：[../ruvia-web/include/ruvia/streaming.h](../ruvia-web/include/ruvia/streaming.h)

#### 9.2.1 定位要点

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

#### 9.2.2 使用指引

```cpp
// 路由注册：r.post("/upload", &stream_controller::upload_stream);
ruvia::task<ruvia::http_response> upload_stream(ruvia::buffered_context& c) {
    auto& reader = c.body().stream();
    std::size_t total = 0;
    while (auto chunk = co_await reader.read()) {
        total += chunk->size();
    }
    co_return ruvia::response::text("done\n");
}

// 路由注册：r.get("/events", &stream_controller::stream_events);
ruvia::task<void> stream_events(ruvia::stream_context& c) {
    auto sse = co_await c.response().stream_sse().commit();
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

经 `c.body().stream()` 或 `stream.body().stream()` 取得引用；无公开构造。

| 声明 | 说明 |
| --- | --- |
| `body_reader(const body_reader&) = delete` | 禁止复制：唯一的请求正文读通道，由宿主拥有并借出 |
| `body_reader& operator=(const body_reader&) = delete` | 禁止复制赋值：唯一的请求正文读通道，由宿主拥有并借出 |
| `task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) &` | 读取下一块；视图借用连接读缓冲，只在下一次读取启动前有效；空 `optional` 为正文结束。同时只能运行一个读取，重叠启动抛异常。HTTP/1 仅在 `100 Continue` 待发时进入临时写操作。`operation` 超时/停止只结束本次等待（`timed_out` / `operation_canceled`），不取消响应方向、不放宽服务器正文超时；已启动任务须等待完成后再释放宿主 |
| `task<std::optional<std::string_view>> read_text(operation_options operation = {}) &` | 同一读通道，以字符视图返回，不做字符集转换或 UTF-8 校验，块边界可能切开多字节字符 |
| `task<void> pipe_to(http_client_request_body_writer& output, operation_options operation = {}) &` | 同一 worker 内转发 `read()` 交付的正文（不改变内容编码语义），占用两端通道；当前块写完或传输驱动释放借用后才推进。`operation` 约束整次转发；写入时超时或取消会中止上传，读取时中断不撤回已转发字节。返回后由调用方决定 `finish()`、Trailer 和最终响应处理。 |

#### 9.2.4 流头：`response_stream_head` 与 `sse_head`

从 `stream_context` 或 `request_stream` 取得。头和写入器都只能移动构造，不可复制、赋值或自行构造。选择响应前可多次暂存选项，但所有头都指向同一响应，只有一次提交能成功。选定缓冲响应或已提交后，再暂存流头、启动旧头的 `commit()` / `finish()` 或完整发送任务均抛 `std::logic_error`，不改变先前响应。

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
auto writer = co_await c.response().stream_text().commit();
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
| `task<void> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &&` | 消费写入能力并结束正文。返回冷任务前检查字段数和字节预算，超限抛 `std::invalid_argument`，否则复制 Trailer。执行时校验尾段，`ETag` 只能出现一次，不能同时写在首部与尾段；直接在头上调用 `finish` 时也在发送前检查。HTTP/1.0 等无法承载的可选 Trailer 被省略 |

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

- **独占数据通道**：`finish()` 完成前 `text()`、`binary()`、`send_borrowed()` 与再次 `begin_*()` 抛 `std::logic_error`。先前创建的整条消息发送任务若在分片期间启动，或已结束消息的 `write()` / `finish()` 任务延迟到下一条消息才启动，也抛 `std::logic_error`，不写入当前消息。`ping()`、`pong()`、`close()` 与自动控制帧可插在分片之间，分片操作与它们共用写通道并接受相同的 `operation_options`。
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
- **UDP 长度**：`udp()` 收到 Context ID 0 的 UDP 负载超过 65527 字节时中止对应流（RFC 9298 §5）。可靠 DATAGRAM Capsule 读完 ID 即可判定，无须先缓存整个负载；未知 ID 仍静默丢弃。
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
- **原生数据报**：HTTP/3 在协商 `SETTINGS_H3_DATAGRAM` 与 QUIC DATAGRAM 且在路径上限内时使用原生数据报，否则使用可靠 DATAGRAM Capsule。正常 `finish()` 不会让 FIN 在本地越过该流已排队的数据报；原生数据报不重传，成功 `write()` 或 `finish()` 均不代表对端已收到。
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
- **传输结束**：正常关闭握手完成后 Asio 流仍归拥有者关闭（服务端先关闭 TCP，RFC 6455 §7.1.1）。遇到协议错误时，会话尝试发出错误 Close 帧后立即关闭原生传输，不等待对端应答（RFC 6455 §7.1.7）。协程传输由会话经 `write_bytes(..., http_stream_end::end_stream)` 结束发送方向。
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

本章覆盖不可变目录快照 `static_root_snapshot` 及其选项。单文件响应 `c.response().file()` 与目录响应 `c.response().static_file()` 的契约见 [`"ruvia/context.h"`](#api-context-h)；宿主挂载入口见 [`set_static_root`](#api-dispatch-configuration-h)，配置字段见 [`static_root_publisher_config`](#api-app-h)。

<a id="api-static-root-h"></a>

### 10.1 `"ruvia/static_root.h"` —— 不可变目录索引与快照发布者

源码：[../ruvia-web/include/ruvia/static_root.h](../ruvia-web/include/ruvia/static_root.h)

#### 10.1.1 定位要点

- **一次建索引**：构造函数扫描根目录，为每个条目记录大小、`ETag`、`Last-Modified` 与身份（设备、inode、修改时间）；服务请求时查索引，不再访问目录。相对 URL 键在所有平台使用通用 UTF-8 形式，文件系统 I/O 使用原生路径。
- **独立根不刷新**：独立 `static_root_snapshot` 永不刷新、不压缩。目录变化后：被修改的文件打开时身份校验失败、该请求出错（不以旧大小发送新内容）；新增文件不在索引中，回 `404`；删除的文件打开失败、请求出错；索引构建中任何文件系统操作失败即整体失败。这些状态持续到构造新的 `static_root_snapshot`。
- **路由优先**：请求未命中路由时才查询[挂载的目录](#api-dispatch-configuration-h)，先找真实文件，再考虑 SPA。只有没有方法冲突的 `GET` / `HEAD` 可回退到 SPA；SPA 不会给其他方法增加 `Allow`。静态请求在进入未命中中间件前固定快照，即使中间件挂起期间发布了新版，仍按原快照选择文件。
- **托管静态根**：`set_static_root(config)` 在 `application` 每次 `run()` 时扫描，在 `http_server` / `http_server_group` 启动时用 `start` 调用方的阻塞池扫描。`refresh_interval_` 默认每秒一次，设为 `std::nullopt` 只禁用周期刷新，不免除初始扫描。独立宿主只在首个成员 Worker 上运行一份周期刷新任务，使用该成员的阻塞池；`shutdown` 停止并等待任务结束。`test_app` 在首次 `dispatch()` 扫描，不启动定时器；`router` 不接受根配置。
- **外部发布者**：五种宿主都能 `set_static_root(publisher)`，均不代管刷新。由调用方执行 `refresh_now()` 或 `run_periodic_refresh()`，并自行停止、等待周期任务。重建成功后，同一发布者的所有挂载在下次查找时采用新版；失败时保留上一份完整快照。
- **驻留文件**：不超过 `resident_max_bytes_` 的文件字节按索引顺序驻留内存，总量不超过 `resident_budget_bytes_`；驻留文件在下一次快照前按索引内容服务，即使磁盘已修改。
- **发送生命周期**：驻留文件及内存预压缩版本的完整响应只保活选中的不可变缓冲，不持有整个快照；部分范围仍复制切片。
- **安全默认**：默认拒绝点文件；`static_file()` 的相对路径含 `.` / `..` 段、空中间段、绝对路径或 NUL 一律 `403`。Linux 在保留的根目录句柄之下打开条目（`openat2` 的 `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS`，不支持时逐段 `O_NOFOLLOW`），不会服务根目录之外的文件；Windows 以卷序列号与 FileId 身份校验。
- **HTTP 语义**：内置 `ETag` / `Last-Modified` 条件请求（`304`）、`Range`（`206`，多范围为 `multipart/byteranges`）与目录索引（按 `index_file_` 查找，路径末尾分隔符不影响选择）。

#### 10.1.2 使用指引

```cpp
// 启动前构造，寿命覆盖所有使用它的请求
ruvia::static_root_snapshot assets("public/", {.cache_control_ = "public, max-age=3600"});

ruvia::task<ruvia::http_response> serve_asset(ruvia::buffered_context& c) {
    return c.response().static_file(assets, {.relative_path_ = c.request().param("*").value_or("")});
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
| `static_root_snapshot(static_root_snapshot&&) noexcept` / `operator=(static_root_snapshot&&) noexcept` | 可移动；**移走后状态**：`valid() == false`、`path()` 返回空路径、`entry_count() == 0`、`find()` 与 `resolve()` 安全返回 `std::nullopt`，传给 `c.response().static_file(root, ...)` 同步抛 `std::logic_error`（移动前须确保无在途借用视图） |
| `bool valid() const noexcept` | 是否持有有效索引状态（移走后为 `false`） |
| `std::filesystem::path path() const` | 根目录路径 |
| `std::size_t entry_count() const noexcept` | 索引中的文件条目总数 |
| `std::optional<static_file_metadata> find(std::string_view relative_path) const& noexcept RUVIA_LIFETIMEBOUND` | 精确规范相对路径查找（如 `"assets/app.js"`），不触碰文件系统（`const&& = delete`） |
| `std::optional<static_file_metadata> resolve(std::string_view relative_path) const& RUVIA_LIFETIMEBOUND` | 规范化相对路径并解析目录索引文件（如 `""` 或 `"docs/"` 解析至 `index_file_`）；含前导 `/`、`.` / `..`、非法路径或未命中条目返回 `nullopt`（`const&& = delete`） |

#### 10.1.8 `struct static_root_publisher_config final` 与 `class static_root_publisher final`

独立于宿主、线程安全的 `static_root_snapshot` 快照发布者；与宿主共用 `static_root_publisher_config`（字段表见 [4.1.1](#api-app-h)）。拷贝共享同一发布者状态，可经 [`host.set_static_root(publisher)`](#api-dispatch-configuration-h) 挂载，或在回调中通过 `snapshot()` 直接消费。`static_options_` 驻留上限默认单文件 64 KiB、总计 16 MiB（`std::nullopt` 禁用，`0` 抛 `std::invalid_argument`）；重建失败保持上一份完整快照并递增 `refresh_failures()`。

`class static_root_publisher final`：

| 声明 | 说明 |
| --- | --- |
| `explicit static_root_publisher(static_root_publisher_config config)` | 同步构建初始快照；在活动 Worker 上抛 `std::logic_error`。相对根路径以初次构建时的工作目录为基准，刷新时重新解析该路径上的符号链接。拷贝/移动均 `noexcept = default`（拷贝共享同一底层状态） |
| `static task<static_root_publisher> open_async(worker_ref worker, static_root_publisher_config config, operation_options operation = {})` | 返回冷任务前校验并复制借用文本。须在指定 Worker 上等待，首次扫描与预压缩在其阻塞池执行；无效 Worker 同步抛 `std::invalid_argument`，池拒绝、超时或取消抛 `blocking_operation_rejected` |
| `bool valid() const noexcept` | 是否持有有效发布者状态（**移走后状态**：`valid() == false`、`refresh_interval()` 返回 `std::nullopt`、`refresh_failures() == 0`、`generation() == 0`；调用 `path()`、`snapshot()`、`refresh_now(...)`、`run_periodic_refresh(...)` 一律同步抛 `std::logic_error("static_root_publisher is empty")`） |
| `std::filesystem::path path() const` | 根目录路径 |
| `std::optional<timeout_duration> refresh_interval() const noexcept` | 配置的刷新间隔（`std::nullopt` 表示禁用周期扫描） |
| `std::size_t refresh_failures() const noexcept` | 累计刷新失败次数 |
| `std::uint64_t generation() const noexcept` | 单调快照代际（从 1 开始）；仅在重建发布变更后的新快照时递增 |
| `std::shared_ptr<const static_root_snapshot> snapshot() const` | 获取当前已发布的不可变快照；任意线程安全 |
| `bool refresh_now()` | 同步重建索引。发布新快照返回 `true`，无变化或重建失败返回 `false`。在活动 Worker 上抛 `std::logic_error`，不计入刷新失败 |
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
- **信任快照**：HTTP、TCP 与 Redis 成功准备后共享／复用不可变凭据与默认 CA 快照，握手不再延迟读取 hash 目录；系统 CA 更新只在新建或重新准备配置后生效。TLS 会话的 `SSL_new` 在异步 prepare 完成后执行。数据库驱动的原生启动边界见 [`"ruvia/db_executor.h"`](#api-db-executor-h)。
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

- **注册与清除**：`use_http_client(http_client_config)` 和 `clear_http_clients()` 返回 `http_client_installer`，用于 `application`、`http_server`、`http_server_group`、`test_app` 或独立 `worker_capability_catalog` 的 `install()`。前者按别名注册或替换，后者只清空 HTTP 注册。配置借用的字符串须保持有效至 `install()` 返回。
- **期限分层**：`acquire_timeout_` 只限制连接或流的准入等待，不截断新连接的 DNS、TCP/QUIC 拨号与 TLS 握手。建连用 `connect_timeout_`，写出用 `write_timeout_`，读取无活动用 `read_timeout_`；各阶段都受 `request_timeout_` 整体约束。`http_client_phase_timeouts` 逐请求收紧相应上限，`operation_options::timeout_` 收紧整体期限；不改变宿主取消。禁用配置上限须在 origin 配置中显式设为 `nullopt`。
- **多路复用准入**：HTTP/2、HTTP/3 等待对端开放流槽时，准入超时只结束等待中的请求，不关闭同一连接上已在工作的流。
- **慢速上传**：最终响应头到达前，请求内容的写出进展同样重启读无活动预算。HTTP/2、HTTP/3 按当前流的写入进展续期，其他流的收发不能延长本流的写入期限。
- **隧道空闲**：已接受的 CONNECT / Upgrade 隧道不再受 `read_timeout_` 约束，改用 `http_client_tunnel_config::idle_timeout_`。
- **SSRF 策略**：`address_validator_` 校验每个实际数值候选（含替代服务端点），被拒的候选不会拨号；与重定向 origin 策略分开配置。
- **DNS 刷新**：`dns_refresh_interval_` 每周期只重新解析仍有存活连接的拨号域名（IP 字面量不查询），地址集合变化时退役不再包含的地址上的连接。
- **重试次数**：每次请求（重定向逐跳）最多自动重试一次，HTTP/1.1、HTTP/2 和 HTTP/3 共用这一次机会。重试重新获取连接或流，不延长原请求截止期；取消、放弃或超时后不再重试。提交请求头前因 Alt-Svc 建连失败或 WebSocket 扩展 CONNECT 不可用而改选协议，不算重发。
- **重放条件**：已提交的流式上传、隧道和已向回调交付 1xx 的请求不重放。其余请求须允许 `allow_replay_`，且满足以下条件之一：
  - 复用连接发生 I/O 故障，尚未收到响应，且方法幂等。只收到部分 HTTP/1.1 响应头或正在解码本流的 HTTP/2、HTTP/3 `HEADERS` 时也不重发；单流重置不算连接故障。
  - HTTP/2 `REFUSED_STREAM`、HTTP/3 `H3_REQUEST_REJECTED` 或 `GOAWAY` 明确排除本请求，保证未处理，此时非幂等请求也可重发。
  - HTTP/2 `HTTP_1_1_REQUIRED` 要求改用 HTTP/1.1，且本请求允许该版本。单独的流重置不保证未处理，只有幂等请求可据此重发；不改变其他请求的协议选择。
  - 本次 HTTP/3 请求实际使用 0-RTT，早期数据被拒或收到 `425` 时，握手后重发，不再使用早期数据。带有上游 `Early-Data` 标记的请求收到 `425` 时直接交付，不代为重发（RFC 8470 §5.2）。

#### 11.2.3 版本、Cookie 与超时收紧

`struct http_client_versions final`：请求可用的 HTTP 版本集合，至少一个且须已编译进库（否则 `std::invalid_argument`）。https：TCP 连接的 TLS ALPN 报价 `http1_` / `http2_`；只有 `http3_` 时直连 QUIC；`http3_` 与 TCP 版本并存时，跟随同一路由已认证响应通告的 Alt-Svc `h3` 升级；无 `http3_` 时 Alt-Svc 从不升级请求。http：`http1_` 用 HTTP/1.1，只有 `http2_` 为 prior-knowledge h2c，`http3_` 需要 https。

- **替代服务**：缓存按逻辑源站（方案、主机、有效端口）和实际路由（拨号主机、拨号端口、TLS 校验名）隔离。不同源站即使复用同一连接，也不会共用或清除彼此的通告。响应通告的 `ma` 扣除响应的当前年龄（RFC 7838 §§2、3.1）。使用通告的端点时，请求携带该端点的 `Alt-Used`，不改变原始 `:authority`，也不覆盖调用方提供的 `Alt-Used`。调用方只能提供一行，值为主机和可选端口。HTTP/3 直连不自动添加该字段。
- **`421 Misdirected Request`**：忽略该响应的 `Alt-Svc`（包括 `clear`），不自动重发。若本次请求实际使用了替代服务，收到响应头时就移除该源站和路由下的对应候选，保留其他候选。调用方填写的 `Alt-Used` 不影响此判断（[RFC 7838 §6](https://www.rfc-editor.org/rfc/rfc7838.html#section-6)）。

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
| `using http_client_informational_callback = move_only_function<task<void>(http_status_code, const http_header_block&, stop_token)>` | **回调三要素**：由单次请求选项独占持有；在所属 Worker 事件循环线程上按线序每收到一个 `1xx` 中间响应（升级成功消耗的 `101` 除外）协程调用一次，重定向各跳共享同一回调。HTTP/1 临时响应带 `Connection: close` 或 HTTP/1.0 临时响应带 `Transfer-Encoding` 时，先停止上传并关闭传输，仍交付该回调；回调正常完成后，因缺少最终响应返回 `http_client_errc::io_error`。字段借用至回调完成，异常使交换失败，总截止期不因回调暂停。回调挂起时取消或超时，即使已收到最终响应头也不交付该响应 |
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
| `allow_replay_` | `bool` | `true` | `false` 禁止自动重发已提交的请求（即使对端保证未处理），并禁用该请求的 HTTP/3 0-RTT；不禁止提交前重新准入或选路，不改变重定向策略 |
| `timeouts_` | `http_client_phase_timeouts` | 默认构造 | 只收紧 origin 的阶段超时上限 |
| `informational_` | `http_client_informational_callback` | 空 | 1xx 回调 |
| `authority_` | `std::optional<std::string>` | 空 | 逻辑 Host / `:authority`（`host[:port]`，无 userinfo）；不同于 alias authority 时不使用 Cookie jar，跨 origin 重定向丢弃全部覆盖；Alt-Svc 按逻辑源站和实际路由记录 |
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

跟随重定向前传给 `on_redirect` 的逐跳观察。`source_target()` / `target()` 是不含片段的线上请求目标；`source_url()` / `target_url()` 按 RFC 5952 规范化 IPv6 字面量，保留 URL 片段，`location()` 仍返回原始字段值。`Location` 未指定片段时继承上一跳，显式 `#` 以空片段替换（RFC 9110 §10.2.2）。对象不可复制或移动；借用视图只在同步或异步回调完成前有效，需保留时在回调内复制。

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
| `enable_early_data_` | `bool` | `false` | 启用 0-RTT；仅在首次尝试时，对允许重放、无正文、非上传、非隧道且未指定 `fresh_connection_` 的 `GET` / `HEAD` / `OPTIONS` / `TRACE` / `QUERY` 提前发送。`field_source_ == forwarded` 或带 `Early-Data` 字段时不提前发送 |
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
| `user_agent_` | `borrowed_text` | `"Ruvia"` | 请求或握手未带 `User-Agent` 时发送；调用方字段替换它，空配置不发送。非空配置须符合产品和注释语法，例如 `tool/1.0 (linux)`，否则构造时抛 `std::invalid_argument`（RFC 9110 §10.1.5） |
| `cookies_` | `std::vector<http_header>` | 空 | 预置拥有型 Cookie，与保留 Cookie 同样存储：从不随 TRACE（RFC 9110 §9.3.8）或到其他 authority 的隧道（RFC 10025 §5.8）发送；同名预置项后者替换前者；受 `max_cookies_` / `max_cookie_bytes_` 约束。调用方显式 `Cookie` 按顺序合并，忽略空片段；收到的无名 Cookie 只回发值。新生成的 TRACE 拒绝显式 `Cookie`、`Authorization`、`Proxy-Authorization` |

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
| `bool request_written() const noexcept` | `false` 保证本跳所有尝试都未向传输提交请求字节；`true` 表示字节可能已到达对端。对端保证未处理、重新拨号失败、超时与取消均不抹去先前的提交记录；`connection_info()` 只指最后一次尝试 |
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
- **请求认证**：`.basic_auth(username, password)` 和 `.bearer_auth(token)` 设置 `Authorization` 请求头。Basic 用户名不能含 `:`，用户名和密码都不能含 ASCII 控制字节（`0x00`–`0x1F`、`0x7F`）；密码允许 `:`（RFC 7617 §2）。Bearer 须符合 RFC 6750 §2.1 的 `b64token` 语法。非法输入抛 `std::invalid_argument`，不替换已有凭据。使用验证对端身份的 HTTPS 连接传输凭据。
- **来源字段**：明文 HTTP 请求若自生成的 `Referer` 指向 `https:` 或 `wss:`，客户端在写出请求前返回 `invalid_request`。自动跟随跨源重定向时移除自生成的 `Referer`，即使回调允许降级也不携带。`field_source_ = forwarded` 保留原值（[RFC 9110 §§10.1.3、15.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-10.1.3)）。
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
| 隧道 `read()` / `read_text()` | 只结束本次等待，抛 `http_client_error`（`errc::timed_out` / `operation_canceled`） |
| `http_client_exchange::response()`、`http_client_push::response()` | 只结束本次等待响应头，之后可再次调用 |
| 上传 `write()` / `finish()`（返回 `http_client_failure`），隧道 `write()` / `finish()`（抛 `http_client_error`） | 中止该交换或隧道（已写出部分无法撤回）；启动前已停止则不排队任何内容 |
| `body().pipe_to(*writer)`、`pipe_to(c)` / `pipe_to(stream)` | 约束整次转发，返回 `http_client_failure`。全文转发已提交头后中止下游；仅转发正文时，若只是本次等待上游被中断且上游仍可读，可续传，若下游写入被中断则中止下游 |

- **重定向**：默认最多 5 跳，只跟随同一 origin 或当前拥有者已注册的其他 origin，未知 origin 或 HTTPS → HTTP 降级返回原响应。跟随后仍为 `OPTIONS` 时，空路径且无查询的目标发送 `OPTIONS *`，显式 `/` 发送 `OPTIONS /`，带查询的空路径发送 `OPTIONS /?...`；`303` 改写为 `GET` 后不使用 `*`（RFC 9110 §4.2.3、RFC 9112 §3.2.4）。`on_redirect` 可在每一跳观察实际目标与保留片段的 URL 并停止；后续跳的期限与首跳共用同一绝对截止期。
- **跨源选池**：按 scheme、URI 主机和有效端口匹配固定 origin；IPv6 按地址比较，主机名忽略 ASCII 大小写，未保留字符的百分号编码与原字符等价。多个 alias 匹配时，HTTPS 优先沿用当前 TLS 配置，再按注册先后选择；原地替换保留顺序，删除后重新注册排在末尾。
- **全文转发**：`response.pipe_to(c)` 与 `response.pipe_to(request_stream)` 共用提交、正文消费与结束主链；转发状态、端到端字段、未读正文与 Trailer，移除逐跳与 `Connection` 命名字段。不转发仅限请求的 `Forwarded` 和 `Early-Data`（RFC 7239 §4、RFC 8470 §5.1），`Trailer` 声明只保留可转发的字段名。
- **转发日期**：保留上游的 `Date`；上游未提供时，以收到最终响应头的时刻补写，替换下游预设的日期，不以开始转发的时刻重新计时（[RFC 9110 §6.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-6.6.1)）。
- **上游字段**：转发 `Allow`、`Vary`、`Accept-Ranges`、`Content-Encoding` 及认证质询时，校验忽略列表空成员，不放宽非空成员语法。`Allow` 和 `WWW-Authenticate` 保留原字段值；质询参数 `=` 两侧的空白只在解析时忽略。保留上游 `Authentication-Info` 头或尾部字段的原值，不转发逐跳的 `Proxy-Authentication-Info`。本地生成字段仍用严格语法，合并 `Vary` 时去除空成员（RFC 9110 §§5.6.1、5.6.3、10.2.1、11.6.1、11.6.3、11.7.3）。
- **双向代理**：`co_await c.http_client().post("/upload").proxy_to(c)` 在同一 Worker 上并发上传下游剩余正文、按全文转发规则回送上游最终响应。方法、目标和普通字段由构建器指定；除网关管理的 `Via` 和 `Max-Forwards` 外，不自动复制请求头或请求 Trailer，不可同时设置缓冲正文。共享调用方、请求宿主和下游的取消信号与最早期限。上游响应提前结束会停止剩余上传，返回前回收子任务并释放读取通道。提交前失败可另选响应，提交后失败中断下游，不追加错误页。见 [网关示例](../examples/http_client.cpp)。
- **早期数据**：`proxy_to()` 不假设上游能识别 `Early-Data` 和正确返回 `425`。下游请求的 `transport().early_data()` 为真时，即使方法安全，也在本跳直接回 `425`，不打开上游交换（[RFC 8470 §6.1](https://www.rfc-editor.org/rfc/rfc8470.html#section-6.1)）。
- **转发次数**：下游方法为 `OPTIONS` 或 `TRACE` 时，`proxy_to()` 以收到的 `Max-Forwards` 为准，覆盖构建器设置。缺席则不发送；正数减一，上限为 `UINT64_MAX`。值为零时本跳回答 `OPTIONS`（204），拒绝自动回显 `TRACE`（403）；字段重复或非法时回答 400。以上本地答复不打开上游交换，成功写出即返回成功。其他方法不改写该字段。代理无正文的请求可显式指定 `{.content_length_ = http_content_length(0)}`，避免按未知长度发起上传（[RFC 9110 §7.6.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.2)、§§9.3.7–8）。
- **网关标识**：`proxy_to()` 在构建器已有的 `Via` 之后追加本跳，全文 `response.pipe_to()` 在可转发的上游 `Via` 之后追加本跳。使用接收消息时的 HTTP 版本和化名 `ruvia`，例如把 HTTP/2 响应转给 HTTP/1.1 客户端时追加 `Via: 2.0 ruvia`。普通 `send()`、`upload()` 和仅复制正文的 `body().pipe_to()` 不生成该字段（[RFC 9110 §7.6.3](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.3)）。
- **透明中继**：上游有 `Cache-Control: no-transform` 时，完整 `pipe_to()` 不得把自动解码后的正文或读走部分字节后的剩余正文作为原响应转发（[RFC 9110 §7.7](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.7)）。即使已取出响应头，也会在提交下游前抛 `std::logic_error`。要原样转发，请设置上游请求 `decode_content_ = false` 并保留完整正文；普通客户端读取仍按配置解码。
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
- **通用 Upgrade**：`request.upgrade()` 总在 HTTP/1.1 上进行（复用 HTTP/1.1 空闲连接或新建只报价 `http/1.1` 的连接），校验 HTTP 切换协定并交付 101 之后的原始字节。显式提供 `connect-udp` 或 `connect-ip` 时也检查无正文 GET、实际选中的协议及 Capsule Protocol 字段约束。非 101 保留为普通 HTTP 响应，拒绝这两种升级后连接不回池。普通 `send()` 不接受意外的 101。
- **HTTP/1.1 CONNECT-UDP**：`connect_udp(...).open()` 只在 `101` 满足 CONNECT-UDP 和 Capsule Protocol 握手要求时交付隧道；不合规的切换返回 `protocol_error`。非 `101` 最终响应保留状态、字段与正文，连接不回池（RFC 9298 §3.3）。
- **HTTP/2 与 HTTP/3 的 MASQUE 隧道**：`protocol(...)` 不区分大小写识别 `connect-udp` / `connect-ip`，发送注册的小写拼写。收到非 2xx 最终响应时保留状态和响应头，立即取消该请求，不继续读取拒绝正文。普通 CONNECT 和其他 Capsule 扩展的拒绝响应仍可正常读取（RFC 9298 §§3.4–3.5、RFC 9484 §§4.4–4.5）。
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
| `http_client_request& cookie(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND` / `&&` | 校验 RFC 10025 Cookie 名称/值语法后向唯一 `Cookie` 请求头追加 `"name=value"`（非法 token/cookie-octet 同步抛 `std::invalid_argument`） |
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

同一客户端拥有者在同一 Worker 上的所有 alias 共用握手限制：同一 IP 和端口一次只允许一个 WebSocket 处于建连与握手阶段（[RFC 6455 §4.1 勘误 3473](https://www.rfc-editor.org/errata/eid3473)）。新连接按实际拨号候选地址协调，复用连接按对端地址协调；IPv4 映射地址视为对应 IPv4 地址。等待计入握手期限，可被取消。握手成功或失败后释放名额，不等已建立的会话关闭；普通 HTTP 请求不受此限制。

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
| `task<tl::expected<void, http_client_failure>> pipe_to(stream_context& output, operation_options operation = {}) &` | 同时绑定上游响应正文的能力作用域与下游 `output` 的 `capability_scope`（任一已关闭同步抛 `std::logic_error`），且保活底层响应状态。上游读取或 `Connection` 协议失败、本次操作取消或超时（包括等待下游写出）返回 `tl::unexpected<http_client_failure>`；若已提交下游头则中止下游流。非本次操作中断引起的下游写出失败与转发不变量违约（目标已提交、已部分消费的 `206`、对 `Cache-Control: no-transform` 转发已解码或已部分消费的正文）抛异常；其余规则见 11.3.2 |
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
| `value_or_task<dns_resolve_result> dns_resolver::resolve(...) &` | 两个重载都可直接 `co_await resolver.resolve(host, port, timeout)`。字面量、有效缓存命中、已取消或已过期时 `ready()` 为真；其余域名查询在等待时启动。详见 [Core 单次等待物](ruvia-core.md#api-value-or-task-h) |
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

<a id="api-client-lifecycle-h"></a>

### 11.8 `"ruvia/client_lifecycle.h"` —— 独立客户端共享生命周期状态机

源码：[../ruvia-web/include/ruvia/client_lifecycle.h](../ruvia-web/include/ruvia/client_lifecycle.h)

供 `http_client`、`tcp_client`、`db_client`、`redis_client` 及下游自定义独立客户端复用的单一启动 / 取消 / 退役生命周期状态机，按编译期策略零额外分配地接入 `capability_scope` 与 `event_loop_stop_registration`。

| 符号 / 声明 | 说明 |
| --- | --- |
| `enum class client_phase : std::uint8_t { fresh, connecting, connected, closing, closed }` | 客户端生命周期初始/运行阶段枚举 |
| `template <typename owner_type> concept client_lifecycle_owner` | 约束按地址固定的协议宿主类型：提供 `owner_type::client_name`、`owner_type::throw_not_ready()`、`shared_from_this()`、`backend().close_now() noexcept` 及可选的 `backend().connect(operation_options)` / `join()` / `join_after_operations()` |
| `template <typename owner_type> class client_lifecycle final` | 组合于协议宿主成员末尾（不可复制、不可移动，删除右值 `event_loop_ref&&` 构造）：提供 `static event_loop_ref require_loop(event_loop_ref)`、`connect(operation_options = {})`（惰性单次连接）、`require_ready() const`、`capability_scope() & noexcept RUVIA_LIFETIMEBOUND`、`token() const&`、`request_stop() noexcept`（任意线程安全）与 `shutdown()`（在绑定循环上取消并汇合全部操作） |

---

<a id="web-model"></a>

## 12. 声明式模型、JSON/Form 编解码、校验与请求绑定

本章覆盖统一声明式模型 `RUVIA_MODEL`（编译期字段名 NTTP [`fixed_string.h`](ruvia-http.md#api-fixed-string-h) 位于 `ruvia::http`，同一宏同时覆盖 HTTP 模型、SQL 实体/投影 [`"ruvia/db_entity.h"`](#api-db-entity-h) 与 Redis 实体 [`"ruvia/redis_entity.h"`](#api-redis-entity-h)）、富字段值类型、RFC 8259 JSON 词法编解码、动态 JSON 视图、表单编解码、校验诊断、跨模型投影/补丁与按 HTTP 请求来源（JSON 正文、表单正文、查询串、路径参数、请求头、Cookie）自动解析、校验并绑定至 `context` 的路由中间件与自由函数读取器。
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

`set` 和模型容器的插入接口接受可隐式转换为目标 `span` 的连续存储左值或借用范围（如已构造的 `span`），拒绝临时 `vector` / `array`。固定长度字段可直接传入长度匹配的 `std::array` 左值。`.clone()`、移动和 `take` 只复制视图，不复制元素，也不会把其中的动态 JSON 转为拥有型。调用方必须保证数组、元素及其借用的数据在所有视图使用完之前有效，不能在此期间使存储重新分配。不要从临时容器自行构造 `span`，也不要借用同一模型内可能搬移的字段。若需要在源销毁后使用结果，先调用 `to_json` 或 `json_value::from` 保存序列化结果。

<a id="api-model-containers-h"></a>

### 12.2 `"ruvia/model_containers.h"`

声明式模型仅移动容器（公开包含 `"ruvia/model_scalars.h"`）。源码：[`ruvia-web/include/ruvia/model_containers.h`](../ruvia-web/include/ruvia/model_containers.h)

| 容器类型 | 契约说明 |
| --- | --- |
| `ruvia::model_array<T>`、`ruvia::model_boxed_array<T>` | 仅移动（提供 `.clone()` 与事务性移动赋值，检测到源树拥有目标节点自包含移动时**同步抛 `std::invalid_argument("model move source owns its destination")`** 防 UB）：非 `bool` `model_array<T>` 支持 `std::vector<T>&&` O(1) 零拷贝接管与 `take_items() &&`；`model_array<bool>` 显式全特化为 `std::unique_ptr<bool[]>` 真实连续存储（提供真实 `bool&` / `const bool&` 与 `std::span<const bool>`，无位代理引用泄露；从 `std::vector<bool>&&` 构造/`assign` 逐元素复制并清空源向量，`take_items() &&` 重新打包返回 `std::vector<bool>`）；`model_array<std::optional<T>>` 支持含空元素的数组字段（如 PostgreSQL 可空元素数组列与含 `null` 元素的 JSON 数组）。`model_boxed_array<T>` 支持未完成类型的自引用递归模型并提供随机访问 `iterator` / `const_iterator`；Form / Query / Header / Cookie 中标量 `model_array<T>` 自动按出现顺序聚合同名重复键 |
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
- **常量与函数默认值/初值**：`RUVIA_DEFAULT_VALUE("ok")` / `RUVIA_DEFAULT_FN(fn)`（以及 `RUVIA_DEFAULT(expr)`）在解析时补齐缺失字段；`RUVIA_INITIAL_VALUE(3U)` / `RUVIA_INITIAL_FN(fn)`（以及 `RUVIA_INITIAL(expr)`）在默认构造时提供初值。`*_VALUE` 支持标量、枚举、`nullptr` 和字符串字面量，无 lambda 唯一类型问题，适用于多个翻译单元共用的模型头。
- **解析顺序**：JSON 文本、动态 JSON 提取、表单与请求字段都先检查完整输入的语法、配额、字段类型、重复、未知字段策略和必填结构。任一处失败，连已经读完的子模型也不会调用默认值函数或业务校验器。通过后，先对缺席字段各补一次默认值，再执行字段和模型级规则；显式 `null` 不回填，默认值不标脏。默认值函数返回的模型按现有对象校验，不递归生成更多默认值。`validate_model` 只检查现有对象，不补默认值；若子树缺少保证可读的字段，跳过依赖该子树的模型级校验器。
- **线面字段名**：`RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...)` 与 `RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...)` 分别声明必填、可选字段，并显式指定线面名（`field_wire_name`）。
- **模型宿主、描述符与取值/抛错契约**：`model_base<Derived, Items...>`（`RUVIA_MODEL(...);`，调用点末尾加 `;`）、`field_descriptor`（`required_field` / `optional_field`）、`field_value_view<T>`（提供 `.value_or(fallback)`，与 `std::optional<T>::value_or` 对齐）、`model_field_slot`、`visit_model_fields(model, visitor)` 与 `validate_model(model, out)`。`model_base` 同时支持模型级扩展槽（如 SQL ORM 的 `RUVIA_DB_MANY_TO_ONE` 等关系声明），使字段与关系槽共享同一套访问器：`.clone()`、事务性移动（自包含移动抛 `std::invalid_argument`）、`operator==`（只读 `span` 按元素比较）、`is_present<"f">()`、`is_null<"f">()`、`has_value<"f">()`、`try_get<"f">() const&`（返回 `const T*`，缺失或 `null` 为 `nullptr`，删除 `const&&` 重载）、`get_or<"f">(fallback) const`、`optional<"f">() const&`（对 `required && !nullable` 返回 `field_value_view<T>`，其余返回 `const std::optional<T>&`）、`set<"f">(v)`、`set_null<"f">()` / `set<"f">(nullptr)`（编译期要求 `RUVIA_NULLABLE`；`json_object` 非可空字段设置 JSON `null` 同步抛 `std::invalid_argument`，而通用 `json_value` 字段本身可承载任意 JSON 节点故允许持有 JSON `null` 令牌）、`ensure<"f">()`（编译期禁止用于 `json_value`、动态 JSON 视图、只读 `span` 和投影视图字段）、`reset<"f">()`（编译期仅限 `!required` 可选字段）、`get<"f">() const&` 与 `take<"f">() &&`。
  - **脏追踪（Dirty Tracking）**：`model_base` 内建按字段位图脏追踪，供 ORM 增量 `UPDATE` 与业务侧变更检测共用：`is_dirty() const noexcept`、`is_dirty<"f">() const noexcept`、`is_column_dirty(std::size_t idx) const noexcept`、`mark_dirty<"f">() & noexcept`、`clear_dirty() & noexcept`、`clear_dirty<"f">() & noexcept`。`set<"f">`、`set_null<"f">`、`ensure<"f">` 与 `reset<"f">` 会将对应字段标脏；数据库水合完成后清除脏位。
  - **`RUVIA_DEFAULT` vs `RUVIA_INITIAL` 与 `get<"f">()` / `take<"f">()` 契约**：当字段满足 `(required || has_default) && !nullable` 时，`get<"f">() const&` 返回 `const T&`、`take<"f">() &&` 返回 `T`——**但 `RUVIA_DEFAULT` 仅在解析缺失线面字段时回填，默认构造时不填充**！因此对**默认构造但尚未赋值的 `RUVIA_REQUIRED_FIELD`（无 `RUVIA_INITIAL`）、默认构造的带 `RUVIA_DEFAULT` 的 `RUVIA_OPTIONAL_FIELD`、或 `std::move(m).take<"f">()` 移走之后的字段**调用 `get<"f">()` 或 `take<"f">()`，**一律同步抛 `std::logic_error("model field has no value")`**（序列化未赋值的必填非空字段同样抛 `std::logic_error`）。反之，`RUVIA_REQUIRED_FIELD` + `RUVIA_INITIAL` 在默认构造时即填入初值且 `get<"f">()` 返回 `const T&`；`RUVIA_OPTIONAL_FIELD` + `RUVIA_INITIAL` 在默认构造时填入初值（`has_value() == true`），但因解析缺失线面字段时不触发 `RUVIA_INITIAL`，其 `get<"f">()` 返回 `const std::optional<T>&`。
  - **显式出现性（`is_present`）**：`is_present<"f">()` 是全库统一的字段出现性谓词（HTTP 模型、SQL 实体/投影与 Redis 实体共用），表示该字段是否被输入解析、数据库水合或业务代码显式赋值（含显式 `null`）：线面解析命中、`set<"f">(...)`、`set_null<"f">()` 与 `ensure<"f">()` 在成功后将 `is_present<"f">()` 置为 `true`；`reset<"f">()` 将值与 `is_present<"f">()` 一并清除；`RUVIA_DEFAULT` 与 `RUVIA_INITIAL` 仅填充默认值而不置位 `is_present<"f">()`（使 [`apply_patch`](#api-model-json-h) 能精确应用线面输入与业务侧 `.set` 补充字段，同时绝不把缺席字段的 schema 默认值回填覆盖到目标模型或数据库实体）。`has_value<"f">()` 表示当前有非 `null` 值。
  - **取出字段的所有权**：`std::move(m).take<"f">()` 移出拥有型值；对视图只移出视图，不复制外部数据或延长其寿命。
- **命名枚举、字段与模型级选项及编译期互斥约束**：`enum class naming_convention : std::uint8_t { identity, camel_case }`；`field_primary_key`（`RUVIA_PK`，标记主键列，供 SQL/Redis ORM 共用）、`field_raw_json`（`RUVIA_RAW_JSON`，标记字符串字段按原始 JSON 片段编解码）、`field_default`（`RUVIA_DEFAULT` / `RUVIA_DEFAULT_VALUE` / `RUVIA_DEFAULT_FN`）、`field_initial`（`RUVIA_INITIAL` / `RUVIA_INITIAL_VALUE` / `RUVIA_INITIAL_FN`）、`field_nullable`（`RUVIA_NULLABLE`）、`field_omit_empty`（`RUVIA_OMIT_EMPTY`）、`field_emit_null`（`RUVIA_EMIT_NULL`）、`field_stringify_int64`（`RUVIA_STRINGIFY_INT64`）、`field_decimal_number`（`RUVIA_DECIMAL_NUMBER`）、`field_bytes_encoding`（`RUVIA_BYTES_BASE64` / `_BASE64URL` / `_HEX`）、`field_aliases`（`RUVIA_ALIAS`）、`field_wire_name`、`model_naming_option`（`RUVIA_MODEL_NAMING`）、`model_validate_option`（`RUVIA_MODEL_VALIDATE`，回调接收 `(const Model&, model_issue_sink&)`）；SQL 与 Redis 专属的字段/模型级选项在 [`"ruvia/db_entity.h"`](#api-db-entity-h) 与 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 中扩展，均直接写在同一个 `RUVIA_MODEL` 声明内。
- **编译期约束**：`RUVIA_DEFAULT` 禁止用于 `RUVIA_REQUIRED_FIELD` 且禁止与 `RUVIA_INITIAL` 同设；`RUVIA_EMIT_NULL` 禁止与 `RUVIA_OMIT_EMPTY` 同设；同一字段上任一选项宏最多出现一次；同一模型最多一个 `RUVIA_MODEL_NAMING`（允许多个 `RUVIA_MODEL_VALIDATE`）；`RUVIA_STRINGIFY_INT64` 仅限 `int64_t`/`uint64_t`；`RUVIA_DECIMAL_NUMBER` 仅限 `decimal`；`RUVIA_BYTES_*` 仅限 `model_bytes`、`model_array<model_bytes>`、`model_array<std::optional<model_bytes>>` 或只读 `model_bytes` 的 `span`；`json_value`/`json_object` 字段禁止附加字段级校验规则；全部有效线面字段名与 `RUVIA_ALIAS` 别名须非空、良构 UTF-8 且全模型互不重复。

<a id="api-model-json-h"></a>

### 12.7 `"ruvia/model_json.h"`

`tagged_variant` 定义，以及声明式模型与富值类型的 JSON 序列化、解析及声明式 schema 类型（`RUVIA_MODEL` / `RUVIA_ENUM` / `tagged_variant`）的 `json_value::get<T>` / `json_object::get<T>` 编解码实例化（不含 `http_header.h` 与 `url_encoding.h` 依赖）。源码：[`ruvia-web/include/ruvia/model_json.h`](../ruvia-web/include/ruvia/model_json.h)

| 声明 | 契约 |
| --- | --- |
| `ruvia::tagged_variant<TagField, tagged_case<Tag, Model>...>` | 基于内嵌鉴别器字段 `TagField`（如 `"type"`）的单遍可辨识联合体：默认构造首分支，提供 `explicit tagged_variant(alt_type&&)`、仅移动语义（自包含移动同步抛 `std::invalid_argument`）、`.clone()`、`index()`、`tag()`、`is<M>()`、`get_if<M>() &` / `get_if<M>() const&`、`get<M>() &` / `get<M>() const&`、`emplace<M>(args...) &`、`visit(fn) &` / `visit(fn) const&`（`get_if` / `get` / `visit` 删除 `const&&` 重载，`emplace` 为 `&` 限定）与默认 `operator==`；JSON 解析按鉴别器值路由到具体 `RUVIA_MODEL` 分支，序列化自动注入鉴别器字段（若模型自身声明了同名字段则强制其值与活跃分支 `tag()` 一致，否则抛 `std::invalid_argument`） |
| `to_json(value)`、`append_json(std::string& out, value)` | 序列化任意 `model_field_type`（模型、`tagged_variant`、标量、富值类型、`model_array`、`model_boxed_array`、只读 `span`、`model_map`、动态 JSON 令牌及视图）以及承载 `RUVIA_MODEL` 的 [`entity_rows<M>`](#api-entity-storage-h) 和下文 `project_as` 返回的投影包装；未赋值必填字段抛 `std::logic_error`，未映射 `RUVIA_ENUM` 或越界年份 `civil_date` / `utc_*` 抛 `std::invalid_argument` |
| `parse_json<T>(std::string_view, model_parse_options = {})` | 拥有型解析：本地 `options` 含 `0` 配额同步抛 `std::invalid_argument`；否则返回 `tl::expected<T, model_parse_error>`（未知字段拒绝模式收集对象内**全部**未知字段路径；遇到 JSON 语法错误或耗尽解析预算时返回 `invalid_format` 且不返回中途结构诊断） |
| `from_json<T>(token[, model_parse_options options])` | 从 `json_value`、`json_object` 或其视图解析任意满足 `model_input_field<T>` 的拥有型值（标量、容器、`RUVIA_MODEL`、`tagged_variant` 等）。单参重载完整继承令牌的剩余解析预算与 `coerce_scalars_` 等解析选项；双参重载同步校验 `options`（`0` 配额抛 `std::invalid_argument`）并与剩余预算按**只紧不松（`min` / `\|\|`）**合并 |
| `project_fields<Target>(const Source& src)` / `project_fields<Target>(Source&& src)` | 按同名字段将源 `RUVIA_MODEL`（含 SQL/Redis 实体）拷贝或移动投影为目标 `RUVIA_MODEL`（目标非可空必填字段在源端缺失或为 `null` 时按编译期/运行期契约拒绝） |
| `project_fields_view<Target>(const Source& src RUVIA_LIFETIMEBOUND)` | 零拷贝视图投影：目标字段可为 `model_string_view` / 只读 `span` 等借用视图类型；删除右值重载 `project_fields_view<Target>(const Source&&) = delete` |
| `apply_patch(Target& target, const Patch& patch)` / `apply_patch(Target& target, Patch&& patch)` | 事务性补丁应用：仅将 `patch` 中 `is_present<"f">() == true` 的同名字段应用到 `target`（自动跳过标记为只读或生成列的字段，且不把 `patch` 缺席字段的 `RUVIA_DEFAULT` / `RUVIA_INITIAL` 默认值覆盖到 `target`）；目标字段随之更新并标脏，便于直接用于 ORM 局部 `UPDATE` |
| `project_as<Target>(const Source& src RUVIA_LIFETIMEBOUND)` / `project_as<Target>(Source&& src)` / `project_as<Target>(std::span<const Source, Extent>)` | 返回 `model_projection_view<Target, Source>`（左值或 `span`，零拷贝借用）或 `model_projection<Target, Source>`（右值，拥有源数据，支持单个模型或 `entity_rows<M>`），两者均满足 `json_serializable`，可直接传入 `ruvia::response::json(ruvia::project_as<user_out>(rows))` 实现按视图模型白名单筛选字段的 JSON 输出（删除 `const Source&&` 重载） |
| `json_model_codec<T>`（`model_field_type<T>`） | 支持序列化；仅 `model_input_field<T>` 支持解析。仅供输出的视图（如 `model_string_view`、只读 `span`、动态 JSON 视图与 `model_projection_view`）以及递归含有它们的模型、容器或 `tagged_variant` 不能作为 `parse_json`、`from_json`、`get<T>` / `get_coerced<T>`、表单解析或请求绑定的目标。 |

`RUVIA_RAW_JSON` 的 `model_string` 保存一个完整 JSON 值的原文，不含外围空白。字符串值保留引号和转义；非可空字段把 JSON `null` 保存为四个字符，可空字段则进入显式空状态。片段受输入配额和 `reject_duplicate_keys_` 约束。文本、动态 JSON、`mutable_json` 和类型化 JWT 声明按 JSON 值嵌入片段，非法片段抛 `std::invalid_argument`。

`model_array<std::optional<T>>` 中的 `null` 保留原下标。`RUVIA_EACH` 跳过空元素，对其余元素按 `T` 校验；例如 `[null,0]` 的第二项不满足 `RUVIA_MIN(1, ...)` 时，路径以 `[1]` 结尾。

<a id="api-model-form-h"></a>

### 12.8 `"ruvia/model_form.h"`

声明式模型 `RUVIA_MODEL` 的 `application/x-www-form-urlencoded` 表单编解码与校验入口。源码：[`ruvia-web/include/ruvia/model_form.h`](../ruvia-web/include/ruvia/model_form.h)

| 声明 | 契约 |
| --- | --- |
| `template <ruvia_model Model> tl::expected<Model, model_parse_error> parse_form(std::string_view body, model_parse_options options = {})` | 拥有型 URL 表单解析：按 `url_decode_mode::form` 解码键值，施加 `options` 的元素总数、扫描键值对与表示字节配额（`0` 配额抛 `std::invalid_argument`），强制 `ruvia::model_string` 为合法 UTF-8 且不含内嵌 `'\0'`，支持标量、`model_bytes`（按字段 `RUVIA_BYTES_*` 编码，默认 Base64）、`model_array<T>` 重复键收集、`options.reject_unknown_fields_` 未知字段拒绝、可选 `options.bracket_notation_`（`qs`/PHP/Express 风格嵌套方括号，如 `filter[0][key]=email`、`group_id[]=1`、`tls[sni]=a.com`，受深度/元素/字节配额与路径冲突保护）、默认值回填与全部声明式校验规则 |
| `template <ruvia_model Model> void append_form(std::string& output, const Model& model)`、`template <ruvia_model Model> std::string to_form(const Model& model)`、`form_model_codec<Model>`、`concept form_serializable` | 将扁平 `RUVIA_MODEL`（标量、`model_bytes`、标量数组/只读 `span`）编码为 `application/x-www-form-urlencoded` 文本（跳过未设置与 `null` 字段；未赋值必填字段抛 `std::logic_error`，含嵌套对象/动态 JSON 等非扁平字段的模型不满足 `form_serializable`） |

开启 `bracket_notation_` 时按字段类型解释路径：数组接受 `[]` 追加或无前导零的非负十进制下标，稀疏下标的空洞也计入元素配额；`model_map` 的非空键一律按字符串处理，`meta[0]`、`meta[01]` 和 `meta[name]` 可按任意顺序混用。别名和正式字段名指向同一字段。表单里的二进制值只做指定的 Base64、Base64URL 或十六进制编码和 URL 转义，不含 JSON 双引号。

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

- **绑定来源**：在 `ruvia::routes`、路由组或显式 `router` 的路由上声明下表中的模型校验器（此外 `post`/`put`/`patch` 在处理器签名为 `(buffered_context&, const T&)` 时也会自动附加 `json_body<T>`，见 [`"ruvia/routes.h"`](#api-routes-h)）。校验成功后，处理器在 `buffered_context&`、`stream_context&` 或升级路由的上下文和会话参数后，以 `const T&` 借用模型，引用在本次处理器调用期间有效。
- **编译期匹配**：有多个模型时，参数顺序按外层组、内层组、路由排列，同层按中间件书写顺序排列。每个模型类型在这条链上只能绑定一次；即使来源、选项不同，或处理器省略全部模型参数，重复绑定也会编译失败。例如组上已有 `query_model<T>`，路由就不能再加 `json_body<T>`，需要分别声明两种输入类型。
- **输入类型**：声明式绑定器与手动自由函数读取器均要求 `T` 为无 cv 限定、非引用的 `model_input_field`，不允许含 `model_string_view` 或只读 `span` 等仅输出字段。`json_body<T>` 和 `read_json<T>(c)` 可解析标量、数组等 JSON 根值；其他来源均要求 `RUVIA_MODEL`。条件读取函数（`*_if`）沿用对应来源的类型约束。
- **正文优先，空正文才取查询**：`request_input<T, options, status>` 与 `ruvia::read_input<T>(c, operation, parse_options)` 先沿用 `c.body().read_text_view()` 的正文读取、解码、缓存和大小限制。成功读到的解码后正文为零字节时，不论 `Content-Type` 是否匹配，都只绑定查询；没有查询时按空字段集应用默认值和必填校验。非空正文（包括空白、`{}`）只按 `Content-Type` 解析 JSON 或表单，不用查询补字段；读取、解码、超限、媒体类型、语法或校验错误均不改用查询。不要在它之前流式消费正文，已消费的字节不会重放。只需查询时用 `query_model<T, options, status>` 或 `ruvia::read_query<T>(c)`，它不读正文；只接受正文时用 `body_model<T, options, status>` 或 `ruvia::read_body_model<T>(c)`。
- **统一解析选项**：路由用 `constexpr` 的 [`model_parse_options`](#api-validation-issue-h) 作第二个模板实参；手动读取把同一组选项传给本头定义的 `request_model_parse_options::parse_`。三项配额均须为正。默认忽略未知字段，`reject_unknown_fields_ = true` 时收集并拒绝未知字段。`coerce_scalars_` 控制 JSON 标量转换；`bracket_notation_` 控制表单和查询的嵌套键解析。默认严格请求目标策略下，查询里的 `[` 和 `]` 须分别写成 `%5B` 和 `%5D`。读取查询原文用 `c.request().raw_query()`。
- **传输失败不是绑定错误**：请求断连、流重置和读取取消继续抛异常，不作为 `request_bind_error` 或 400 交给错误处理器。
- **媒体类型与字符集防线**：`is_json_media_type` 同时接受 `application/json` 与结构化后缀 `application/*+json`（RFC 6838 §4.2.8，如 `application/problem+json`、`application/vnd.api+json`）；`is_form_urlencoded_media_type` 接受 `application/x-www-form-urlencoded`。两者均要求合法 `Content-Type` 语法，且显式提供 `charset` 参数时仅允许 `utf-8`（大小写不敏感），不匹配时报告 `415`（`request_bind_error_code::unsupported_media_type`）。
- **强类型校验状态码**：NTTP `validation_error_status` 仅接受 4xx/5xx `http_status_code`（编译期 `consteval` 拦截非错误状态码），默认 `http_status::bad_request`。结构、字段与规则校验失败可改为 `http_status::unprocessable_content`（422）；无校验问题的格式错误仍为 400，正文超限仍为 413，不支持的媒体类型或内容编码仍为 415。绑定中间件经 `co_await c.response().respond_error(...)` 将 [`request_bind_error`](#api-http-error-h) 及其 `validation_issues` 交付错误处理器。

```cpp
#include "ruvia/model_binding.h"
#include "ruvia/routes.h"

RUVIA_MODEL(create_user_req,
    RUVIA_REQUIRED_FIELD(username, ruvia::model_string, RUVIA_MIN_CHARS(3, "too short"), RUVIA_MAX_BYTES(64, "too long")),
    RUVIA_OPTIONAL_FIELD(age, std::uint16_t, RUVIA_MIN(13, "underage")));

RUVIA_MODEL(page_query,
    RUVIA_OPTIONAL_FIELD(limit, std::uint32_t, RUVIA_DEFAULT_VALUE(20U), RUVIA_MAX(100, "max 100")),
    RUVIA_OPTIONAL_FIELD(ids, ruvia::model_array<std::uint32_t>));

constexpr ruvia::model_parse_options create_options{.reject_unknown_fields_ = true};
constexpr ruvia::model_parse_options page_options{
    .reject_unknown_fields_ = true,
    .coerce_scalars_ = true,
    .bracket_notation_ = true,
};

class user_api_controller final {
public:
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context&, const create_user_req& body) {
        co_return ruvia::response::json(body, {.status_ = ruvia::http_status::created});
    }
    ruvia::task<ruvia::http_response> list(ruvia::buffered_context&, const page_query& q) {
        co_return ruvia::response::json(q);
    }
};

void register_user_api_routes(ruvia::routes& r) {
    r.post("/users", &user_api_controller::create)
        .middleware<ruvia::json_body<create_user_req, create_options, ruvia::http_status::unprocessable_content>>();
    r.get("/users", &user_api_controller::list)
        .middleware<ruvia::query_model<page_query, page_options, ruvia::http_status::unprocessable_content>>();
    r.post("/users/search", &user_api_controller::list)
        .middleware<ruvia::request_input<page_query, page_options, ruvia::http_status::unprocessable_content>>();
}
```

例如，空正文 `POST /users/search?limit=5&ids%5B%5D=7&ids%5B%5D=8` 绑定为 `{"limit":5,"ids":[7,8]}`。同一 URL 若携带 JSON 正文 `{"limit":"10"}`，则绑定为 `{"limit":10}`，不合并查询里的 `ids`；若正文为 `{"limit":101}`，则触发上限校验，返回 422。

若改由处理器手动解析，移除该路由的 `request_input` 和对应模型参数，直接调用 `"ruvia/model_binding.h"` 中的自由函数读取器并使用同一组选项：

```cpp
auto page = co_await ruvia::read_input<page_query>(c, {}, {
    .parse_ = page_options,
    .validation_error_status_ = ruvia::http_status::unprocessable_content,
});
if (!page) {
    co_return c.response().error_response(page.error());
}
co_return ruvia::response::json(*page);
```

| 符号 / 声明 | 说明 |
| --- | --- |
| `enum class validation_target : std::uint8_t` | `json`、`form`、`body`、`query`、`param`、`header`、`cookie`、`input` |
| `struct validation_error_status final` | 结构化 NTTP 包装：`std::uint16_t raw_value_{http_status::bad_request.value()}`、`consteval validation_error_status(http_status_code)`（仅允许 4xx/5xx 状态码）、`[[nodiscard]] constexpr http_status_code status() const noexcept` |
| `struct request_model_parse_options final` | 定义于 `model_binding.h`：`parse_`（`model_parse_options`）、`validation_error_status_`（`http_status_code`，默认 `http_status::bad_request`，非 4xx/5xx 抛 `std::invalid_argument`） |
| `[[nodiscard]] bool is_json_media_type(std::string_view content_type) noexcept` | 判定 `application/json` 或 `application/*+json` 且无非 UTF-8 `charset` |
| `[[nodiscard]] bool is_form_urlencoded_media_type(std::string_view content_type) noexcept` | 判定 `application/x-www-form-urlencoded` 且无非 UTF-8 `charset` |
| `template <validation_target target, typename T, model_parse_options options = model_parse_options{}, validation_error_status error_status = http_status::bad_request> class request_model_binder final` | 统一路由模型绑定中间件主模板：`using ruvia_validation_body_type = T;`、`static constexpr bool ruvia_reads_request_body`、`[[nodiscard]] task<void> invoke(context& c, next& next_value);`。以下别名共享后三个模板参数及默认值，输入类型不符合来源要求或解析配额含零时编译失败 |
| `json_body<T, options, error_status>` | 仅 JSON 请求体，允许标量、数组、模型、`tagged_variant`、`json_value`、`json_object` 等满足输入约束的根值 |
| `form_body<T, options, error_status>` | 仅 `application/x-www-form-urlencoded` 请求体 |
| `body_model<T, options, error_status>` | 按 `Content-Type` 分派 JSON（含 `application/*+json`）或表单，不使用查询，其他媒体类型返回 415 |
| `request_input<T, options, error_status>` | 非空正文同 `body_model`，成功解码到空正文时按 `query_model` 解析。两种来源共用解析选项和校验状态码 |
| `query_model<T, options, error_status>` | URL 查询参数 |
| `path_model<T, options, error_status>` | 路由路径参数 |
| `header_model<T, options, error_status>` | 请求头，顶层字段名和别名忽略 ASCII 大小写。若折叠后同名指向不同字段，`header_model` 和 `read_headers` 均在编译期拒绝该模型；同一字段的大小写别名合法。JSON、表单、查询等精确匹配来源不受此限制 |
| `cookie_model<T, options, error_status>` | 请求 Cookie，字段名区分大小写 |
| `read_json<T>(c, op = {}, opts = {})` / `read_form<T>(c, ...)` / `read_body_model<T>(c, ...)` / `read_input<T>(c, ...)` | 异步自由函数读取器，返回 `task<tl::expected<T, request_bind_error>>`（自动挂接请求操作作用域；仅 `read_input` 在解码后正文为空时回退查询参数） |
| `read_json_if<T>(c, ...)` / `read_form_if<T>(c, ...)` / `read_body_model_if<T>(c, ...)` / `read_input_if<T>(c, ...)` | 条件异步自由函数读取器，返回 `task<tl::expected<std::optional<T>, request_bind_error>>`；`Content-Type` 不匹配时返回 `std::nullopt` 且不消费请求体 |
| `read_query<T>(c, opts = {})` / `read_params<T>(c, opts = {})` / `read_headers<T>(c, opts = {})` / `read_cookies<T>(c, opts = {})` | 同步自由函数读取器（接受 `const context&`），返回 `tl::expected<T, request_bind_error>`，不触碰请求体 |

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

- **真实链路**：只服务通过 `.routes(fn)` 显式装配的路由（默认为空），以与 `application::run()` 相同的路由计划编译并定型生产路由表；请求经过请求准入（正文上限、限流）、路由、组/路由/全局中间件、校验器、前缀与应用级 `not_found`/`on_error` 兜底、`url_for`、worker 状态与响应尾段（CORS、内容编码、错误恢复），行为与运行中服务器一致。私有 worker 由与服务器 worker 相同的能力链启动和退役。
- **默认服务器配置**：未调用 `set_server_config()` 时使用默认 [`server_config`](#api-http-server-h)。
- **范围**：仅缓冲响应路由（含 404/405/501/`OPTIONS` 兜底）；流式/SSE/WebSocket 路由请改用真实回环服务器测试。可在 `app.loop()` 上构造独立的 `http_client` / `db_client` / `redis_client`，经 `.install(ruvia::bind_client(client, alias))` 借给 `test_app`。
- **配置时机**：首次 `dispatch()` 按 `(host, worker, Controller)` 实例化控制器并封存路由表，之后再配置抛 `std::logic_error`。`routes(fn)` 回调内只能通过传入的 `routes&` 声明路由；重入同一 `test_app` 的配置或 `dispatch()` 抛 `std::logic_error`。回调抛出时本批声明作废，宿主仍可配置。
- **启动失败**：首次 `dispatch()` 启动失败时，先逆序销毁已构造的 Worker 状态、中间件和控制器实例，再把异常交给调用方。后续 `dispatch()` 重抛原异常，不重试启动。
- **线程**：非线程安全；由一个线程驱动，如同它所代表的单线程 worker。
- **隔离**：同一进程内各 `test_app` 的路由集合互不影响；重复注册冲突路由时首次 `dispatch()` 失败，消息为 `duplicate route registration`。`application` 也同样只服务自身 `.routes(...)` 显式装配的路由。
- **连接 ID**：`test_app` 请求没有传输连接，`c.transport().connection().connection_id()` 为 0，本端为空、端口为 0。

**使用指引**

```cpp
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

ruvia::test_app app;
app.routes(register_user_routes).use<request_id_middleware>();

auto res = app.dispatch(
    ruvia::test_request::post("/api/users")
        .set_header("X-Admin-Token", "secret")
        .json(R"({"username":"ada","email":"ada@example.com"})"));
// res.status() == ruvia::http_status::ok
// res.body()、res.header("X-Example")
```

- **固定到达时刻**：`arrival(instant)` 让应用级与路由级限流按该时刻计算窗口，测试可精确落在窗口边界前后而无需 `sleep`；未固定时与服务器一样读 steady clock。同一客户端的时刻不得倒退。
- **分发配置**：`routes` / `clear_routes`、中间件、Worker 状态、回退处理器、静态根、限流及 `install` 继承自 [`dispatch_configuration<test_app>`](#api-dispatch-configuration-h)，在首次 `dispatch()` 前接受。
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
| `test_request& scheme(http_scheme value) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND`<br>`test_request& https() & RUVIA_LIFETIMEBOUND` / `test_request&& https() && RUVIA_LIFETIMEBOUND` | 设置测试连接到达 `http_scheme`（`https()` 等价于 `scheme(http_scheme::https)`，如测试 `__Host-` / `Secure` Cookie、HSTS 与 HTTPS 判断，无需伪造可信代理转发头） |
| `test_request& remote(std::string_view address, std::optional<port_number> port = std::nullopt) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 以可选强类型 [`port_number`](ruvia-http.md#api-ip-address-h) 设置对端地址与端口（`std::nullopt` 表示端口 `0`） |
| `test_request& arrival(std::chrono::steady_clock::time_point instant) & RUVIA_LIFETIMEBOUND` / `test_request&& ... && RUVIA_LIFETIMEBOUND` | 固定限流用到达时刻，见使用指引 |

#### 14.1.2 `class test_app final : public dispatch_configuration<test_app>`

构造廉价；路由表与（默认构造时的）私有 worker 归实例独占，因此不可复制、不可移动。也可传入外部运行中的 `event_loop_ref` / `worker_pool` 复用共享测试循环，避免每个测试用例重复派生线程。

| 声明 | 说明 |
| --- | --- |
| `test_app()` / `~test_app()` | 默认构造创建并拥有私有事件循环与阻塞池；析构退役私有 worker（拷贝/移动构造与赋值均 `= delete`） |
| `explicit test_app(event_loop_ref loop)` | 复用调用方拥有且已在另一线程运行的 [`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h)（`!loop.valid()` 同步抛 `std::invalid_argument`），不派生私有事件循环与阻塞池线程；外部循环须活过本 `test_app`，`test_app` 从不停止或 join 它 |
| `explicit test_app(worker_pool& pool)` / `explicit test_app(worker_pool&&) = delete` | 复用调用方拥有的 [`worker_pool`](ruvia-core.md#api-worker-pool-h) 中的运行中循环（`pool.loop_count() == 0` 同步抛 `std::invalid_argument`；右值池重载 `= delete`），寿命约束同上 |
| `template <detail::route_configurator_callable fn_type> test_app& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND`<br>`test_app& clear_routes() & RUVIA_LIFETIMEBOUND` | 装配或清空本 `test_app` 服务的领域路由声明（`void(ruvia::routes&)`），可多次追加，首次 `dispatch()` 前定型 |
| `test_app& set_server_config(server_config config) & RUVIA_LIFETIMEBOUND` | 服务器配置（正文上限、压缩、CORS 等），见 [`server_config`](#api-http-server-h) |
| `test_app& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND` / `test_app& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND` | 设置或清空可信代理；非法 CIDR 同步抛 `std::invalid_argument` |
| `.install(ruvia::use_http_client(config))` / `.install(ruvia::clear_http_clients())` | 注册或清空 `test_app` Worker 级出站 HTTP 客户端配置 |
| `void require_stopped(const char* running_message = "test_app must be configured before its first dispatch()") const`<br>`worker_capability_catalog capabilities() const`<br>`bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &` | 首次 `dispatch()` 前按与 `application` 相同的[快照规则](#api-worker-capability-h)注册 Worker 能力（如 `.install(ruvia::use_db(cfg))`）；之后调用抛 `std::logic_error` |
| `[[nodiscard]] event_loop_ref loop() const& noexcept RUVIA_LIFETIMEBOUND`<br>`[[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 本 `test_app` 执行所在的 [`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h) 与 [`worker_ref`](ruvia-core.md#api-worker-ref-h)（默认构造为其私有循环，或外部传入的循环），用于在测试线程构造同循环客户端并借入（`const&& = delete`） |
| `test_app& set_env(env variables) & RUVIA_LIFETIMEBOUND` | 设置供 `c.env()` 读取的隔离环境变量快照 |
| `test_app& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND`<br>`test_app& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND`<br>`test_app& clear_static_root() & RUVIA_LIFETIMEBOUND` | [挂载或清除测试应用的静态目录](#api-dispatch-configuration-h)。配置文本立即复制，首次分发才扫描；要控制发布时机，传入共享发布者 |
| `.install(ruvia::bind_client(client, alias))` | 首次 `dispatch()` 前[借用同 Worker 客户端](#api-worker-capability-h)，省略别名即 `"default"`。借入不会改变 `capabilities()` 返回的宿主目录 |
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
| `[[nodiscard]] std::string sign_cookie_value(std::string_view secret, std::string_view name, std::string_view value)` | 生成绑定 Cookie `name` 的 `"<value>.<signature>"` 签名字符串：**本函数只做 HMAC 签名拼接，不校验 RFC 10025 Cookie `value` 字符语法或 4096 字节上限**（该校验归属 HTTP 层 `set_cookie_plan` / `set_cookie`）；`secret` 小于 32 字节/超限、`name` 非合法 token 或分帧输入超过 `hmac_max_input_size` 时**同步抛 `std::invalid_argument`**，OpenSSL 失败抛 `std::runtime_error` |
| `[[nodiscard]] std::optional<std::string_view> verify_signed_cookie_value(std::string_view secret, std::string_view name, borrowed_text signed_value RUVIA_LIFETIMEBOUND)` | 常量时间验证 `"<value>.<signature>"`：本地配置 `secret` 小于 32 字节/超过 `hmac_max_input_size` 或 `name` 非合法 token（或超 64 KiB）**同步抛 `std::invalid_argument`**；对不可信 `signed_value` 施加 `max_http_header_bytes`（64 KiB）上界，为空、超界、无 `.` 分隔或签名不匹配均返回 `std::nullopt`（`borrowed_text` 编译期拒绝临时拥有型字符串） |
| `enum class asymmetric_signature_algorithm : std::uint8_t { rs256, es256, eddsa }` | 非对称签名算法：RS256（RSA ≥ 2048 bit PKCS#1 v1.5 SHA-256）、ES256（EC P-256 IEEE P1363 64 字节 `r\|\|s`）、EdDSA（Ed25519 原始 64 字节） |
| `enum class asymmetric_crypto_error : std::uint8_t { invalid_key, invalid_signature, verification_failed, crypto_failure }` | 非对称签名与验签错误码 |
| `[[nodiscard]] tl::expected<std::string, asymmetric_crypto_error> sign_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view private_key_pem, byte_view message)` | 使用未加密 PEM 私钥签发原始签名字节（拒绝需口令的加密私钥、过短 RSA 密钥或曲线不匹配，返回 `invalid_key`） |
| `[[nodiscard]] tl::expected<void, asymmetric_crypto_error> verify_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view public_key_pem, byte_view message, byte_view signature)` | 使用 PEM 公钥验证原始签名字节（公钥非法/算法不符返回 `invalid_key`，签名长度/格式非法返回 `invalid_signature`，验签不通过返回 `verification_failed`） |

---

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
        d_redis["可选 Redis: 连接池 / 批处理 / Pub/Sub / RediSearch ORM / redis_session_middleware (RUVIA_ENABLE_REDIS)"]
        d_host["宿主集成: .install(use_db / use_redis / bind_client) / db(host) / redis(host)"]
    end
    drivers["可选原生驱动: PostgreSQL (libpq) / MariaDB (libmariadb) / Redis (hiredis) + OpenSSL 3.0+"]

    web -->|"PRIVATE 链接，按需启用"| drivers
```

- **同源编译期裁剪**：SQL（PostgreSQL / MariaDB）与 Redis 均属于 `ruvia::web` 的编译期可选数据特性（开关 `RUVIA_ENABLE_MARIADB`、`RUVIA_ENABLE_POSTGRESQL`、`RUVIA_ENABLE_REDIS` 与派生宏 `RUVIA_ENABLE_DATABASE`，详见 [1.1 CMake target 与条件编译](#web-cmake) 与 [README.md](README.md#21-cmake-选项与条件编译宏)）。未启用对应开关时，`ruvia::web` 零数据库 / Redis 依赖与条件宏；完整 102 个公开头索引见 [1.2 公开头索引](#web-headers)。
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

void register_account_routes(ruvia::routes& r) {
    auto accounts = r.group("/accounts");
    accounts.get("/:id", &account_controller::show);
}

int main() {
    ruvia::app()
        .routes(register_account_routes)
        .install(ruvia::use_redis(ruvia::redis_registration_config{
            .alias_ = "cache",
            .config_ = {.host_ = "127.0.0.1", .port_ = ruvia::port_number{6379}},
        }))
        .install(ruvia::use_db(ruvia::db_registration_config{
            .alias_ = "default",
            .config_ = {.driver_ = ruvia::db_driver::postgresql, .host_ = "127.0.0.1", .database_ = "app"},
            .query_cache_ = ruvia::db_query_cache_registration{.backend_ = "cache"},
        }))
        .use_at<ruvia::redis_session_middleware>(
            {.prefix_ = "/accounts"},
            ruvia::redis_session_config{.redis_alias_ = "cache", .session_ = {.secret_ = "replace-with-strong-secret"}})
        .append_listener({.service_ = ruvia::http_service{.port_ = 8080}})
        .run();
}
```

从请求中取得的 `db(c)` / `redis(c)` 同时继承请求取消和 `server_config::handler_timeout_` 设定的绝对截止时间，无论连接池是注册的还是借用的。中间件、子请求及等待池槽已经花掉的时间不会重新计时。`with_options()` 可以缩短期限，不能延长或清除它；显式令牌只替换用户取消源，不替换请求取消。Worker 任务和独立 `client.executor()` 不继承请求期限。

- **宿主集成安装器与自由函数表**：

| 自由函数 / 安装器 | 头文件 | 作用 |
| :--- | :--- | :--- |
| `use_db(db_registration_config / db_config) -> db_installer`<br>`clear_db() -> db_installer` | `"ruvia/db_installer.h"` | 生成 `db_installer`，可直接应用于 `worker_capability_catalog`，或经 `host.install(...)` 注册数据库池别名；`clear_db()` 清空已注册数据库别名 |
| `use_redis(redis_registration_config / redis_config) -> redis_installer`<br>`clear_redis() -> redis_installer` | `"ruvia/redis_installer.h"` | 生成 `redis_installer`，可直接应用于 `worker_capability_catalog`，或经 `host.install(...)` 注册 Redis 池别名；`clear_redis()` 清空已注册 Redis 别名 |
| `bind_client(client [, alias]) -> borrowed_client_installer` | `"ruvia/worker_capability.h"` | [按类型和别名借用](#api-worker-capability-h)同 Worker 的独立客户端，供 `router` / `test_app` 使用 |
| `db(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/db_installer.h"` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 解析 Worker 本地 `db_executor`（默认 `"default"`；右值宿主 `= delete`） |
| `redis(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/redis_installer.h"` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 解析 Worker 本地 `redis_executor`（默认 `"default"`；右值宿主 `= delete`） |

<a id="db-standalone-integration"></a>

### 16.3 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_client`

无需启动 HTTP `application` 时，可直接在任意 `ruvia::event_loop_ref` 上构造 `db_client` / `redis_client`。独立客户端分别包含 `"ruvia/db_client.h"` 与 `"ruvia/redis_client.h"`。借用挂载用 `"ruvia/worker_capability.h"`，从宿主解析执行器用 `"ruvia/db_installer.h"` / `"ruvia/redis_installer.h"`。

- 调用 `co_await client.connect()` 在绑定 Worker 上懒惰建连；调用 `client.executor()` 获取能力句柄（`db_executor` / `redis_executor`）；退出前调用 `co_await client.shutdown()` 取消并汇合所有在途操作。
- 用 `app_or_router.install(ruvia::bind_client(client))` 将已连接的 `db_client` / `redis_client` 借给 `test_app` 或独立 `router`，业务控制器继续使用 `ruvia::db(c)` / `ruvia::redis(c)`。

<a id="db-scoped-task-contract"></a>

### 16.4 通用运行与错误契约

数据特性同样遵循 [全局公开 API 契约规范](api-contract.md)，与 [`ruvia-core.md`](ruvia-core.md#2-运行模型与通用契约)、[`ruvia-http.md`](ruvia-http.md#2-通用契约) 及 [第 3 章](#web-lifecycle) 保持对称的生命周期、并发与错误契约。全部异步执行入口统一通过 [`capability_scope::attach`](ruvia-core.md#api-capability-scope-h) 在协程帧前缀挂接操作域，并返回单指针大小（`sizeof(task<T>) == sizeof(void*)`）的冷启动 [`ruvia::task<T>`](ruvia-core.md#api-task-h)；全部能力句柄均严格绑定所属 Worker 事件循环，不可跨线程调用或析构。

#### 16.4.1 四级错误分流与异常总表

| 级别 | 触发场景 | 返回形状 / 异常类型 |
| :--- | :--- | :--- |
| **第一级：预期内业务缺席、流结束与乐观锁冲突** | 查询首行无匹配（`find_first` / `find_by_id` / `get_first`）、`db_stream_result::read()` 到达 EOF、`redis_subscription::read()` 因宿主订阅正常关闭结束、Redis `nil` 回复（`get` / `hget` / `lpop` / `blpop` / `zscore` 等）、有返回值 `in_watched_transaction` 遇 `EXEC` 返回 `nil` 放弃；存在性探测、条件写入与无返回值乐观锁结果；Redis 命令的原始错误回复 | `std::optional<T>`（`std::nullopt`）；`bool`（`exists` / `get_exists`、`redis_set_result::applied()`、无返回值 `in_watched_transaction` 提交或空队列 `UNWATCH` 返 `true`、冲突返 `false`）；`redis_value`（`kind_type::error_reply`，由原始 `command()`、`eval*()`、pipeline 的命令回复、transaction 的 `EXEC` 数组元素作为值返回；`exec_as<...>()` / `exec_each<T>()` 仅在结果槽选用 `redis_value` 时保留原始错误，类型化解码和 `MULTI`、排队或 `EXEC` 本身报错抛 `redis_error(command_failed)`） |
| **第二级：网络/对端故障、不可信输入与类型转换失败** | 连接建立/握手失败、I/O 断开、协议错误、服务端拒绝 SQL/Redis 命令、超时或取消；结果字段/回复标量格式非法、数值越界、非空目标遇 `NULL`、缺列或行数不符 | [`db_error`](#api-db-executor-h) 与 [`redis_error`](#api-redis-value-h)（均继承 `std::system_error`，`code()` 可直接与 [`backend_error_code`](#api-entity-storage-h) 或 `std::errc::timed_out` / `std::errc::operation_canceled` 比较；`db_error` 另带 `driver()` / `kind()` / `sqlstate()` / `vendor_code()` 与 `is_retryable_db_error`）；[`conversion_error`](#api-entity-storage-h)（`db_field::as<T>()`、`decode_db_row*`、`redis_value::as<T>()`、`command<T>()` 及 Redis ORM 解码抛出；`db_field::try_as<T>()` 与 `redis_value::try_as<T>()` 将转换失败作为 `tl::expected<std::optional<T>, conversion_error>` 的错误值返回，但函数不是 `noexcept`，内存分配失败等异常仍可传播） |
| **第三级：本地编程契约违例与分配失败** | 非法配置/枚举底层值、空或含 NUL 的 SQL/标识符/前缀、未知列名、参数类型/范围不符、Redis 池化入口传入有状态或非法阻塞命令；下标/列访问越界；SQL 标识符/参数槽位或 RESP 序列化超上限；`db_pipeline_result` 取错分支；跨出 `capability_scope`、未连接/已关闭客户端、移后/消费后句柄、同连接并发冲突；内存不足；`redis_script` SHA1 摘要失败 | `std::invalid_argument`；`std::out_of_range`（`db_rows::at`、`db_row::operator[]` / `at`、`entity_value_storage::set` 越界）；`std::length_error`；`std::bad_variant_access`；`std::logic_error`；`std::bad_alloc`（含 hiredis `REDIS_ERR_OOM`）；`std::runtime_error`（`redis_script` OpenSSL SHA1 失败） |
| **第四级：不可恢复生命周期违例** | 销毁已启动未完成的 `task<T>`；仍有冷任务或在途操作借用独占状态时销毁 `db_transaction` 或 `db_stream_result` 的最后一个所有者（仅持有事务视图、排队批次或未启动的事务 `flush()` 不在此限）；`redis_subscription` 在仍有在途写命令或 `read()` 时析构，或跨非所属 Worker 线程调用 `abort()` / 析构 | 直接调用 `std::terminate()` |

#### 16.4.2 冷任务同步校验拥有化 vs 借用宿主冷任务

- **调用时拥有参数的操作**（`db_executor`、`db_transaction_operations`、`db_query_result_cache`、`db_repository`、`db_*_query_builder`、`pg_executor`、`redis_executor`、`redis_pipeline::exec*()` / `redis_transaction::exec*()`、`redis_repository`）：在返回冷 `task<T>` **之前**同步完成宿主活跃态检查、SQL/标识符/命令准入校验、AST 编译及参数深拷贝拥有化（`db_value::owned` / 自拥有 Redis 命令帧），**绝不跨挂起借用调用方临时实参**；非事务操作返回的冷任务挂接所属请求、客户端或独立运行时的 `capability_scope`，作用域关闭后未启动或晚启动的冷任务在 `co_await` 时确定性抛 `std::logic_error`。
- **独占状态与批次**：`db_transaction`、`db_stream_result`、`redis_watch_session`、`redis_subscription` 的借用型异步入口只接受左值。`db_pipeline` 的入队和 `flush()` 也接受右值；`flush()` 接管批次，不借用流水线对象。
  - 事务选项视图、事务仓储、Builder 和 `pg_transaction` 只弱引用原事务状态，不阻止事务移动或析构。普通事务语句、完成操作、保存点与流式读写产生的冷任务则已借用独占状态；移动所有者可转移该状态，但在冷任务销毁或操作完成前销毁最后的所有者直接触发 `std::terminate()`。事务批次的 `flush()` 例外：启动前仍为弱引用，启动后才借用独占状态。
  - `in_watched_transaction` 与 `redis_subscription` 内聚**专属子 `capability_scope`**：事务回调退出时执行 `tx.invalidate()` + `co_await scope.close_and_join()`，订阅能力随宿主作用域过期时关闭子作用域。之后等待逃逸的未启动冷任务抛 `std::logic_error`，不会悬垂访问连接。`redis_subscription::abort()` 只中止连接，不关闭子作用域；宿主作用域仍有效时，等待未启动的 `read()` 返回 `std::nullopt`，未启动的控制命令以订阅已关闭的 `redis_error` 结束。

#### 16.4.3 单车道与双车道并发守卫（`acquire_lane`）

- **单车道独占句柄**：`db_transaction`（含借用它的 `db_transaction_operations`、`pg_transaction`、`db_pipeline::flush()`、`db_statement_runner`、`db_repository` 与读写 Builder）、`db_stream_result`、`redis_watch_session` 同一时刻至多允许 **1 个已启动在途异步操作**。
- **双车道订阅句柄**：`redis_subscription` 分设独立写车道与读车道，同一时刻至多允许 **1 个订阅/退订控制命令 + 1 个 `read()`** 并行。
- 多个未启动冷 `task<T>` 可并存；在前序同车道操作完成前 `co_await` 启动第二个同车道操作，新操作立即抛 `std::logic_error` 且不破坏已在途的操作。

#### 16.4.4 移动后对象（Moved-From）两类确定性状态

- **纯值、AST 与结果容器**（`db_predicate`、`db_expr`、`db_statement`、`db_migration_report`、`entity_rows`、`entity_value_storage`、`redis_value`、`redis_predicate`、`redis_compiled_command`、`redis_set_result`、`redis_key_value`、`redis_scored_value`、`redis_scan_page`、`redis_stream_entry`、`redis_stream_read_result`）：移后仍可安全析构或按类型支持的方式重赋值，不统一保证源对象为空。`take_*() &&` 取出指定字段，不重置其余字段；例如 `redis_set_result::take_previous()` 清空旧值但保留 `applied()`，`redis_scan_page::take_entries()` 清空条目但保留续扫游标。执行无参数的 `redis_compiled_command` 抛 `std::invalid_argument`。
- **有状态能力与句柄**（`db_transaction`、`db_stream_result`、`db_pipeline`、`redis_pipeline` / `redis_transaction`、`redis_script`、`redis_search_mapping`、`redis_repository`）：移后或消费后均可安全析构（支持移动赋值的类型可重赋值）；继续发起业务操作确定性抛 `std::logic_error`（状态探测方法除外：`db_transaction::active()` / `db_stream_result::active()` 返回 `false`，`redis_script::empty()` 返回 `true` 且 `operator bool()` 返回 `false`；`redis_subscription` 不可拷贝不可移动，关闭后调用 `abort()` 为空操作）。

#### 16.4.5 连接池共享自动流水线 vs 独占租约与异常淘汰

- **准入顺序**：同一 Worker 的同一连接池中，共享命令和独占租约按等待顺序获得连接。归还连接时跳过已取消或已到期的请求，不必等待取消或定时回调。已有流水线腾出容量时，只接纳排在首个有效独占请求之前的共享命令。
- **共享自动流水线**：事务外的 `db_executor::query/execute` 与 `redis_executor` 非阻塞单命令走 Worker 本地有界共享自动流水线。流水线组处于 `stalled` 时不再接纳新成员；非当前读者成员取消后由后继读者吸收孤儿响应，全组成员均取消或超时则直接断连。
- **独占槽位与专用连接**：`db_transaction`、`db_stream_result`、池化 `db_pipeline::flush()`、`redis_pipeline`、`redis_transaction`、`in_watched_transaction` 独占常规池槽位；Redis 阻塞命令走独立懒连接 `blocking_pool_size_per_worker_` 池（不受 `command_timeout_` 截断）；`redis_subscription` 使用池外专用连接。
- **超时/取消/异常立即断连淘汰**：除服务端已完整排空响应、连接回到干净空闲态的应用层命令拒绝（SQL `backend_error_code::command_failed` / 调用方结果形状 `std::invalid_argument`，或 Redis 普通错误回复）外，**任何超时（含 `db_config::transaction_timeout_` 空闲超时）、取消、I/O 错误、协议错误或半途退出，均在归还池槽位前立即关闭并淘汰该物理连接**。未提交的 `db_transaction` 析构时仅在连接干净空闲时向池排入异步 `ROLLBACK` 回收，否则直接断连淘汰。

#### 16.4.6 事务与远程网络 I/O / 查询缓存隔离铁律

- **严禁等外部远程 I/O 或同别名重入**：持有 `db_transaction` 独占槽位期间，严禁在事务内 `co_await` 外部远程网络 I/O（HTTP、Redis、外部 RPC）或重入同一数据库别名的外层池化 `db_executor`（同 Worker 池满时重入外层 `db_executor` 将造成确定性自死锁）。
- **事务和流水线没有结果缓存入口**：只有池化 `db_executor` 提供 `with_cache(...)`。`db_query` / `pg_query` 只描述 SQL，同一个查询可交给不同执行器。事务、事务选项视图及其 ORM 均不提供结果缓存或流式读取；`db_pipeline` 只接收未绑定执行策略的 SQL 和查询。
- **先释放槽位再远程失效缓存**：普通池化写、含写入的 `query_stream()`（在流建连失败、读尽 EOF、`close()` 或析构时）、池化 `db_pipeline::flush()`、`tx.commit()`、MariaDB 事务内发生隐式 DDL 提交后的失败/回滚/析构，以及 `tx.commit()` 因非 `command_failed` 异常导致提交结果未知（`commit_outcome_ambiguous`）时，一律**先释放或关闭数据库池槽位**，再以独立 `5s` 超时预算（忽略调用方取消令牌）远程递增缓存表代际。
- **停机顺序**：先停止普通缓存操作，再收回数据库池连接；已提交或可能已提交的写入仍在独立预算内完成缓存失效，包括在途操作及事务退役时移交的失效。宿主正常停机时，托管 Redis 保持可用至借用它的 SQL 能力汇合。失效命令排队、按主机名重连及脚本回退共用这笔预算，不重新开放普通请求准入。独立 `db_client` 的外部缓存存储由调用方保活至 `shutdown()` 完成。

#### 16.4.7 集合与切片入参三分规则

- **命令与批量执行入口（`std::span<const T>` + `initializer_list = delete`）**：同步拷贝编码并返回冷 `task<T>` 的入口接收 `std::span<const T>`，同时显式 `= delete` `std::initializer_list<T>` 重载以防跨协程悬垂。
- **选项聚合非拥有留存切片（`borrowed_span<T>` / `borrowed_text`）**：随选项结构体留存但不深拷贝的切片使用 [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h) / [`borrowed_text`](ruvia-http.md#api-borrowed-text-h)，编译期拒绝右值临时容器与 `initializer_list`。
- **AST / DDL 同步拷入列表（`argument_list<T>`）**：构建器在调用期同步拷入内部存储的列表参数接收 [`argument_list<T>`](ruvia-http.md#api-borrowed-text-h)，同时支持左值容器与 `{...}` 临时初始化列表。

---

<a id="db-entity-storage"></a>

## 17. 数据层共享存储与集合

SQL ORM（[第 19 章](#db-orm)）与 Redis ORM（[第 20 章](#db-redis)）共用的错误分类、排序方向、文本转换异常、行数类型、底层列值存储与多行实体集合 `entity_rows<T>` 定义于 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)（启用任一 SQL 或 Redis 驱动时安装，零 `json_codec.h` / `json_value.h` / `model_schema.h` 依赖）。

所有面向用户的 HTTP 模型、SQL 实体/投影与 Redis 实体统一由 [`RUVIA_MODEL`](#api-model-schema-h) 声明（共享同一 `model_base`、脏追踪与 `is_present<"f">()` 谓词），因此实体与模型本身就是同构类型；跨模型的 JSON 序列化（含 `entity_rows<M>`）、字段投影与补丁应用均直接定义于 [`"ruvia/model_json.h"`](#api-model-json-h)（`to_json` / `project_fields` / `project_fields_view` / `apply_patch` / `project_as`）。

<a id="api-entity-storage-h"></a>

### 17.1 `"ruvia/entity_storage.h"` —— 错误码、排序方向、受检行数、实体存储与实体集合

源码：[../ruvia-web/include/ruvia/entity_storage.h](../ruvia-web/include/ruvia/entity_storage.h)

#### 17.1.1 定位要点

- **共享错误分类**：`db_error`（[`"ruvia/db_result.h"`](#api-db-executor-h)）与 `redis_error`（[`"ruvia/redis_value.h"`](#api-redis-value-h)）都继承 `std::system_error`，继承的 `code()` 返回 `const std::error_code&`；可直接与 `backend_error_code` 比较，也可用一个 `std::system_error` 处理器处理两者。不得把 `code()` 当枚举做 `switch`。
- **排序方向唯一来源**：SQL 构建器、ORM Builder 与 RediSearch 查询使用同一 `order_direction`。
- **文本转换失败**：数据库字段、Redis 回复、实体解码在值无法变成目标类型时统一抛 `conversion_error`；Redis 回复“形状”错误仍属 `redis_error(protocol_error)`，不在此类。
- **文本标量语法**：数据库结果与 Redis 回复共用同一文本→标量规则：布尔接受 `1`/`t`/`true`/`TRUE` 与 `0`/`f`/`false`/`FALSE`；整数为严格十进制（`std::from_chars`，不允许空白或前导 `+`）；浮点须为有限值；另统一支持 RFC 9562 [`uuid`](#api-model-scalars-h)、精确十进制 [`decimal`](#api-model-scalars-h)、ISO 8601 / SQL 日期与时间戳（`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`）、[`RUVIA_ENUM`](#api-model-scalars-h) 线面名称与 [`ruvia::model_bytes`](#api-model-scalars-h)。语法完整但不可表示的数为 `out_of_range`，其余拒绝（含非有限浮点）为 `invalid_format`。
- **行数与偏移**：SQL `limit`/`offset`、窗口边界偏移、SQL 与 Redis Repository 的 `offset_`/`limit_` 统一使用 `query_row_count`，构造前检查 `0..INT64_MAX`，负整数不会回绕成巨大计数。
- **只移不拷与显式克隆**：实体、投影与 `entity_rows<E>` 均禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`；元素访问只允许左值集合，临时集合上的访问在编译期被拒绝。
- **底层列值存储积木**：`entity_value_storage<columns...>` 与 `entity_owner<derived_type, storage_type>` 是供同步借用投影视图 [`db_projection_view`](#api-db-entity-codec-h) 等底层组件使用的零开销三态列存储积木；业务侧声明的 SQL 实体/投影与 Redis 实体统一使用 `RUVIA_MODEL`（[`model_base`](#api-model-schema-h)，以 `is_present<"f">()` 判定显式赋值或水合状态）。
- **零 JSON / Schema 依赖**：本头不包含 `"ruvia/json_codec.h"`、`"ruvia/json_value.h"` 或 `"ruvia/model_schema.h"`；对 `RUVIA_MODEL` 实体或 `entity_rows<M>` 进行 JSON 序列化、字段投影或补丁应用时直接包含 [`"ruvia/model_json.h"`](#api-model-json-h)。

#### 17.1.2 使用指引

```cpp
#include "ruvia/db_repository.h"

ruvia::task<void> list_page(ruvia::db_executor db) {
    auto repo = db.repository<device>();
    try {
        auto rows = co_await repo.find({.offset_ = 20, .limit_ = 10});  // 整数直接转为 query_row_count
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

#### 17.1.3 枚举

**`enum class backend_error_code : std::uint8_t`** —— `db_error` 与 `redis_error` 共用的失败类别；值依次为 `1..8`，没有零值成功项。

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

| 声明 | 说明 |
| --- | --- |
| `std::error_code make_error_code(backend_error_code code) noexcept` | `timeout` / `cancelled` 分别返回 `std::make_error_code(std::errc::timed_out)` / `std::make_error_code(std::errc::operation_canceled)`；其余值使用 `ruvia.backend` category，保留枚举数值，均为非零错误 |
| `template <> struct std::is_error_code_enum<ruvia::backend_error_code> : std::true_type` | 支持隐式构造 `std::error_code` 与直接错误码比较 |

**`enum class order_direction : std::uint8_t`** —— 单个排序键的方向，SQL 与 Redis 查询层共用。

| 枚举值 | 说明 |
| --- | --- |
| `asc` | 升序 |
| `desc` | 降序 |

#### 17.1.4 `class conversion_error final : public std::runtime_error`

数据库字段或 Redis 回复无法转换为请求类型时抛出。

| 声明 | 说明 |
| --- | --- |
| `conversion_error(code_type code, std::string_view message)` | 以类别与消息构造；消息复制为 `std::runtime_error::what()` |
| `code_type code() const noexcept` | 返回失败类别 |

**`enum class conversion_error::code_type : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `invalid_format` | 文本不符合目标类型语法（含非有限浮点、非法数组文本、结果中需要映射的列重名） |
| `out_of_range` | 数值语法完整但超出目标类型范围 |
| `unexpected_null` | 非空目标收到 SQL `NULL`（含关系查询中根主键或复合主键部分为 `NULL`） |
| `missing_column` | 结果缺少需要映射的列 |
| `unexpected_row_count` | 结果行数不符合入口要求（如单行入口得到多行、to-one 关系返回多个目标） |

#### 17.1.5 受检行数 `query_row_count`

**`class query_row_count final : public checked_integer<query_row_count, std::uint64_t, /*policy*/>`** —— SQL 与 RediSearch 共用的非负行数或偏移，取值 `0..9223372036854775807`（`INT64_MAX`）。

| 声明 / 属性 | 说明 |
| --- | --- |
| `using checked_integer::checked_integer;` | 继承 `checked_integer` 的全部构造函数；策略允许整数隐式转换 |
| 默认值 | `0` |
| 校验 | 构造前对整数做 `>= 0` 且落在 `std::int64_t` 范围的检查，失败抛 `std::invalid_argument`，消息 `"query row count must be in 0..9223372036854775807"` |
| 布局 | `std::is_trivially_copyable_v<query_row_count>`，`sizeof(query_row_count) == sizeof(std::uint64_t)`（头内 `static_assert` 保证） |

`value()`、`try_from_value()`、`is_valid_value()`、比较等继承成员的完整契约见 `ruvia::http` 的 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)。`db_config::pool_size_per_worker_` 与 `redis_config` 容量字段使用的受检正容量类型 [`positive_size`](ruvia-http.md#api-checked-integer-h) 定义于 `ruvia::http` 的 `"ruvia/checked_integer.h"`（本头与 `"ruvia/db_config.h"`、`"ruvia/redis_config.h"` 均包含该头）。两者均不隐式接受 `bool`、字符、浮点或枚举。

#### 17.1.6 `template <typename entity_type> class entity_rows final`

只可移动的实体集合，SQL 与 Redis Repository 的多行结果类型。连续存储，迭代器为裸指针。

**成员类型**

| 别名 | 类型 |
| --- | --- |
| `value_type` | `entity_type` |
| `size_type` | `std::size_t` |
| `difference_type` | `std::ptrdiff_t` |
| `reference` | `entity_type&` |
| `const_reference` | `const entity_type&` |
| `pointer` | `entity_type*` |
| `const_pointer` | `const entity_type*` |
| `iterator` | `entity_type*` |
| `const_iterator` | `const entity_type*` |

**构造与赋值**

| 声明 | 说明 |
| --- | --- |
| `entity_rows() noexcept = default` | 空集合 |
| `entity_rows(const entity_rows&) = delete` | 拷贝构造删除：集合独占实体，不复制结果 |
| `entity_rows& operator=(const entity_rows&) = delete` | 拷贝赋值删除：集合独占实体，不复制结果 |
| `entity_rows(entity_rows&&) noexcept = default` | 移动构造：接管存储 |
| `entity_rows& operator=(entity_rows&& other) noexcept` | 移动赋值；自赋值无操作，否则接管 `other` 的元素并清空 `other` |

**容量与修改**

| 声明 | 说明 |
| --- | --- |
| `std::size_t size() const noexcept` | 元素个数 |
| `bool empty() const noexcept` | 是否为空 |
| `void reserve(std::size_t count) &` | 预留容量（仅左值可调用） |
| `void push_back(entity_type&& entity) &` | 移入一个实体（实体只可移动，不接受左值；仅左值容器可调用） |
| `entity_rows clone() const` | 逐元素调用 `row.clone()` 深拷贝整个集合 |
| `std::span<const entity_type> rows() const& noexcept RUVIA_LIFETIMEBOUND` | 借出只读连续元素 span |
| `std::span<const entity_type> rows() const&& = delete` | 删除：禁止在临时集合上借出悬垂 span |
| `std::vector<entity_type> take_rows() && noexcept` | 移出内部实体数组，源变为空 |

**元素访问与迭代**（返回值借用集合，`RUVIA_LIFETIMEBOUND`）

| 声明 | 说明 |
| --- | --- |
| `const entity_type& operator[](std::size_t i) const& noexcept` | 只读下标访问，不检查越界 |
| `entity_type& operator[](std::size_t i) & noexcept` | 可变下标访问，不检查越界 |
| `const entity_type& operator[](std::size_t) const&& = delete` | 删除：临时集合上取元素会悬垂 |
| `const entity_type& front() const& noexcept` | 只读首元素；空集合上调用为未定义行为 |
| `entity_type& front() & noexcept` | 可变首元素；空集合上调用为未定义行为 |
| `const entity_type& front() const&& = delete` | 删除：临时集合上取元素会悬垂 |
| `const entity_type& back() const& noexcept` | 只读末元素；空集合上调用为未定义行为 |
| `entity_type& back() & noexcept` | 可变末元素；空集合上调用为未定义行为 |
| `const entity_type& back() const&& = delete` | 删除：临时集合上取元素会悬垂 |
| `entity_type* data() & noexcept` | 可变连续存储首地址 |
| `const entity_type* data() const& noexcept` | 只读连续存储首地址 |
| `const entity_type* data() const&& = delete` | 删除：临时集合的存储指针会悬垂 |
| `entity_type* begin() & noexcept` | 可变起始迭代器 |
| `const entity_type* begin() const& noexcept` | 只读起始迭代器 |
| `entity_type* end() & noexcept` | 可变末尾迭代器 |
| `const entity_type* end() const& noexcept` | 只读末尾迭代器 |
| `const entity_type* begin() const&& = delete` | 删除：临时集合不可迭代，`for (auto& x : co_await ...)` 编译失败 |
| `const entity_type* end() const&& = delete` | 删除：同上，迭代器会悬垂 |

- **借用限制**：`const&&` 删除重载会同时截获非 `const` 右值，因此任何临时 `entity_rows` 上的元素访问、`data()` 与范围迭代都被拒绝，避免返回悬垂引用；先绑定为具名变量。
- **移动语义**：元素在集合移动后保持原对象（移动的是存储），已取得的元素引用随存储转移。

#### 17.1.7 `template <typename... columns> class entity_value_storage final`

拥有型三态（unset / null / value）列值存储，内置紧凑 64 位字脏位图追踪字段级变更。每个列描述符提供 `static constexpr auto name`（`fixed_string`）与 `using value_type`；`set_null` 另要求 `options.nullable_`。列名重复以 `static_assert` 拒绝。

| 声明 | 说明 |
| --- | --- |
| `using columns_type = std::tuple<columns...>` | 列描述符元组（声明顺序） |
| `template <fixed_string name> using column_value_type = /*列 value_type*/`<br>`template <fixed_string name> using field_value_type = column_value_type<name>` | 按编译期列名提取对应列的存储值类型 |
| `template <fixed_string name> static consteval std::size_t column_index()` | 列位置；未知列编译失败 |
| `template <fixed_string name> static consteval std::string_view column_name() noexcept` | 列名 |
| `entity_value_storage() = default` | 全部列 unset、全部脏位清零 |
| `entity_value_storage(const entity_value_storage&) = delete` / `operator=(const entity_value_storage&) = delete` | 禁止隐式拷贝 |
| `entity_value_storage(entity_value_storage&& other) noexcept` / `operator=(entity_value_storage&& other) noexcept` | 移动构造与移动赋值（同时转移并清零源脏位图） |
| `entity_value_storage clone() const` | 深拷贝全部列值、状态与脏位图 |
| `template <fixed_string name> const column_value_type<name>& get() const& RUVIA_LIFETIMEBOUND` | 只读列值引用；unset 抛 `std::logic_error("entity column is not loaded")`，null 抛 `std::logic_error("entity column is null")`（`const&& = delete`） |
| `template <fixed_string name> column_value_type<name> take() &&` | 移出列值、置回 unset 并清除该列脏位；unset / null 抛同上 `std::logic_error` |
| `template <fixed_string name, typename value_type> void set(value_type&& value)` | 受检转换写入、置 value 态并置脏该列；整数越界或浮点溢出抛 `std::out_of_range`，失败保留原值、状态与脏位 |
| `template <fixed_string name> void set_null() noexcept requires(/*列 options.nullable_*/)` | 清值、置 null 态并置脏该列 |
| `template <fixed_string name> void reset() noexcept` | 清值、置回 unset 并清除该列脏位 |
| `template <fixed_string name> bool is_null() const noexcept` / `has_value() const noexcept` | null 态 / value 态（用户 `RUVIA_MODEL` 实体统一使用 [`model_base::is_present`](#api-model-schema-h)） |
| `bool is_dirty() const noexcept` / `template <fixed_string name> bool is_dirty() const noexcept` / `bool is_column_dirty(std::size_t index) const noexcept` | 查询整行是否有任一脏列 / 指定列是否变脏 / 按索引查询脏位（越界返 `false`） |
| `template <fixed_string name> void mark_dirty() noexcept` | 手动置脏指定列 |
| `void clear_dirty() noexcept` / `template <fixed_string name> void clear_dirty() noexcept` | 清除全部列或指定列的脏位 |

#### 17.1.8 `template <typename derived_type, typename storage_type> class entity_owner`

零开销 CRTP 存储宿主：拥有一个 `storage_type`（如 `entity_value_storage`，供 [`db_projection_view`](#api-db-entity-codec-h) 等只读借用视图私密复用），把值与脏位接口转发到存储，修改器返回 `derived_type&` 以链式调用。`clone()` 只复制存储，派生宿主不声明自身数据成员。

| 声明 | 说明 |
| --- | --- |
| `using columns_type = typename storage_type::columns_type`<br>`template <fixed_string name> using field_value_type = typename storage_type::template field_value_type<name>` | 列描述符元组与按列名提取的字段值类型 |
| `entity_owner() = default` / `entity_owner(entity_owner&&) noexcept = default` / `entity_owner& operator=(entity_owner&&) noexcept = default` | 默认构造、移动构造与移动赋值（拷贝构造与拷贝赋值 `= delete`） |
| `derived_type clone() const` | 默认构造 `derived_type` 并写入 `storage().clone()` |
| `template <fixed_string name> static consteval std::size_t column_index()` / `static consteval std::string_view column_name() noexcept` | 转发存储的列查找 |
| `template <fixed_string name> const field_value_type<name>& get() const& RUVIA_LIFETIMEBOUND` | 转发 `get`（`const&& = delete`） |
| `template <fixed_string name> field_value_type<name> take() &&` | 转发 `take` |
| `template <fixed_string name, typename value_type> derived_type& set(value_type&& value) & RUVIA_LIFETIMEBOUND` | 转发 `set`，返回 `*this`（仅左值可调用） |
| `template <fixed_string name> derived_type& set_null() & noexcept(/*同存储*/) RUVIA_LIFETIMEBOUND requires(/*存储 set_null<name>() 可用*/)` | 转发 `set_null`，返回 `*this`（仅左值可调用） |
| `template <fixed_string name> derived_type& reset() & noexcept(/*同存储*/) RUVIA_LIFETIMEBOUND` | 转发 `reset`，返回 `*this`（仅左值可调用） |
| `template <fixed_string name> bool is_null() const noexcept` / `has_value() const noexcept` | 转发空值与有值状态查询 |
| `bool is_dirty() const noexcept` / `template <fixed_string name> bool is_dirty() const noexcept` / `bool is_column_dirty(std::size_t index) const noexcept` | 转发脏位查询 |
| `template <fixed_string name> derived_type& mark_dirty() & noexcept RUVIA_LIFETIMEBOUND` | 转发 `mark_dirty`，返回 `*this`（仅左值可调用） |
| `derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND` / `template <fixed_string name> derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND` | 转发全部或单列 `clear_dirty`，返回 `*this`（仅左值可调用） |
| `protected: storage_type& storage() & noexcept` | 供派生宿主扩展后端专有操作（如 SQL 关系装载） |

#### 17.1.9 文本标量概念 `text_scalar`

| 符号 / 声明 | 说明 |
| --- | --- |
| `template <typename t_type> concept text_scalar` | 支持与数据库结果 / Redis 标量按统一文本标量语法互转的值类型（`bool`、非字符整数、浮点、`std::string`、`std::string_view`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds` 与 `enum_model`） |

---

<a id="db-database"></a>

## 18. SQL 数据库、迁移、SQL 构建与 PostgreSQL 方言

本章覆盖 MariaDB / PostgreSQL 连接池、直接 SQL 命令面、事务与流式结果、启动期迁移、跨方言 SQL AST / DDL 构建器与编译期隔离的 PostgreSQL 专有方言 / PL/pgSQL / TimescaleDB 生成器。安装条件见[公开头索引](#web-headers)。应用注册与宿主绑定入口见 [`ruvia::use_db` / `db(host)`](#api-db-executor-h) 和 [`bind_client`](#api-worker-capability-h)，共享错误码与行数类型见 [第 17 章](#api-entity-storage-h)，实体 ORM 见 [第 19 章](#db-orm)。

示例：[../examples/sql_core.cpp](../examples/sql_core.cpp)。

<a id="api-db-executor-h"></a>

### 18.1 SQL 执行 API —— 查询结果、编译期 SQL 校验、执行器、独占会话、事务、流水线与流式查询

按使用点选择公开头：独立客户端用 [`db_client.h`](../ruvia-web/include/ruvia/db_client.h)，宿主集成用 [`db_installer.h`](../ruvia-web/include/ruvia/db_installer.h)，池化执行器用 [`db_executor.h`](../ruvia-web/include/ruvia/db_executor.h)。接收独占会话、事务、流水线或流式结果的函数可分别包含 [`db_session.h`](../ruvia-web/include/ruvia/db_session.h)、[`db_transaction.h`](../ruvia-web/include/ruvia/db_transaction.h)、[`db_pipeline.h`](../ruvia-web/include/ruvia/db_pipeline.h)、[`db_stream_result.h`](../ruvia-web/include/ruvia/db_stream_result.h)。查询结果类型见 [`db_result.h`](../ruvia-web/include/ruvia/db_result.h)。

编译门槛：启用 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 中的任一个即定义 `RUVIA_ENABLE_DATABASE`。配置见 [`"ruvia/db_config.h"`](#api-db-config-h)，使用内存缓存或实现自定义存储需单独包含 [`"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。`db_query_result_cache`、`db_executor::query_result_cache()` 与 `db_client` 接受 `db_query_cache_store` 的构造重载随 `RUVIA_ENABLE_DATABASE` 始终可用；`db_client` 直接借用 `redis_executor` 的缓存构造重载需 `RUVIA_ENABLE_REDIS`。

#### 18.1.1 定位与使用指引

- **执行器来源**：请求、Worker 回调或独立能力运行时中用自由函数 `ruvia::db(host)` / `ruvia::db(host, "alias")`（`host` 为 [`worker_services_access`](#api-worker-services-h) 左值宿主），独立事件循环用 `db_client::executor()`；应用侧通过 `app.install(ruvia::use_db(db_registration_config / db_config))` 注册（`app.install(ruvia::clear_db())` 清空），独立 [`router`](#api-router-h) 或 [`test_app`](#api-test-app-h) 通过 `target.install(ruvia::bind_client(client, alias))` 借用独立客户端。
- **池模型**：每个 Worker 每个别名持有固定池，总连接数 = `worker_count * pool_size_per_worker_`；事务、独占会话与流式结果在完成或释放前独占一条连接。
- **共享连接与显式流水线**：普通 `query()` / `execute()` 在同一 Worker 上共享连接（PostgreSQL 管线模式与 MariaDB 多在途语句队列，各自隐式事务；遇独占等待者停止并入以防饥饿）。需要原子提交用 `in_transaction()`，临时表、会话级锁或 `SET` 用 `in_session()`，不要在共享连接上自行 `BEGIN`。池化执行器、事务与独占会话均可用 `pipeline()` 批量排队并 `flush()`。
- **二进制协议与语句策略**：MariaDB 含参语句（含 `query_stream` 非缓冲参数化流）一律经原生 `MYSQL_STMT` 二进制协议绑定与取回（`db_statement_policy::cached` 首次命中即缓存，`db_statement_policy::unnamed_one_shot` 执行完毕立即 `COM_STMT_CLOSE`），不做客户端 SQL 文本拼接。PostgreSQL 对强类型标量、`BYTEA`、`UUID`、`DATE` 和 `NUMERIC` 采用二进制绑定；文本、超出 `int64_t` 的整数，以及构建器中由 SQL 上下文定型的整数与布尔值不指定参数 OID，交由服务器解析。UTC 时间戳同样不指定 OID，以带 `Z` 的 ISO 文本传入：绑定为 `timestamp` 时保留 UTC 钟面值，绑定为 `timestamptz` 时保留同一瞬间，不受会话时区影响。
- PostgreSQL 的 `cached` 策略按 SQL **及参数 OID 签名**二次命中才 prepare，随后复用，每连接维护代际 LRU；无类型 `NULL` 与原生 `UUID` 等有类型参数不共用准入计数或缓存项。动态高基数 SQL 可选 `unnamed_one_shot`（匿名语句不占连接预处理槽位）。`db_config::statement_policy_` 设置默认策略；用 `db.with_statement_policy(policy).query(...)` 等派生句柄覆盖，不改变原句柄。只有 `db_pipeline` 可在同一批中逐条指定策略。流式查询在 PostgreSQL 上使用匿名语句，在 MariaDB 上支持无参 `mysql_use_result` 与含参非缓冲 `MYSQL_STMT`（>256B 宽列按需拉取，>64 KiB 缓冲用后收缩）。
- **MariaDB 列变更**：预处理查询返回本次执行的列名。结构变更导致旧语句的列名失效时，当前结果仍可读取，下一次调用才重新准备；不会重放本次 SQL。若列数变更导致驱动拒绝当前结果，则返回命令错误，下一次调用重新准备。
- **执行选项**：请求绑定的 `db_executor` 继承请求取消和业务截止时间。`with_options(operation_options)` 可收紧超时或设置用户取消源，规则见 [`operation_options.h`](ruvia-core.md#api-operation-options-h)；语句缓存策略经 `with_statement_policy(db_statement_policy)` 派生。
- **唯一命令面**：`query` / `execute` 的 span、参数包、编译期 `fixed_string` 与 `db_query` 形式共用 `db_command_set<surface_type>`。执行器与选项视图经 `const&`（含临时量）调用；事务与独占会话本体只接受可变左值。
- **参数寿命**：每个入口在返回冷任务前校验 SQL 并把参数克隆进语句，实参临时量只需活过调用表达式，不必活到 `co_await`。
- **专有入口**：`query_stream`、`in_transaction`（支持内置 Full-Jitter 退避重试）、`in_session`、`query_result_cache` 仅 `db_executor`；提交、回滚、保存点仅 `db_transaction`。PostgreSQL 专属 `NOTIFY`、咨询锁与服务端游标见 [`"ruvia/db_pg_query.h"`](#api-db-pg-h)。
- **raw 借用路线**：`db_field::raw_text()`、`raw_bytes()` 与 `as<std::string_view>()` / `try_as<std::string_view>()` 只在所属行存储存活期间有效；需要独立结果时用 `as<std::string>()` / `as<ruvia::model_string>()`。ORM 映射入口要求 `db_mapped_value`。
- **按列名与按位置取值**：`row.find(name)` 不抛异常，返回 `db_field_lookup`（`unique_lookup<db_field>`）：缺列报告 `absent`，重名列报告 `repeated` 而不择一，仅 `found` 时 `value_` 按值持有所需的 `db_field`；便捷读取 `row.at(name)` 缺列抛 `std::out_of_range`、重名抛 `std::invalid_argument`；按位置取值用 `row[index]` 或 `row.at(index)`。
- **错误分类**：`db_error` 继承 `std::system_error`，`code()` 为 `std::error_code`，可与 [`backend_error_code`](#api-entity-storage-h) 或标准中断错误码比较；同时携带结构化 `db_error_kind`（13 类跨方言语义分类）、`driver()`、`vendor_code()`、`sqlstate()`、`server_message()`、`constraint_name()`、`table_name()`、`column_name()`。SQL 执行失败时不将 `server_message_` 拼入 `what()`，避免通用异常日志泄露行数据。文本转换失败抛 `conversion_error`。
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
- **流式结果**：PostgreSQL 驱动在 `query_stream()` 阶段即拉取首个 `PGresult`，若 SQL 报错或为不返回结果集的纯 DML（`returns_rows_ == false`），直接在 `query_stream()` 调用上立即报告错误，而不是推迟到首次 `read()`。持续 `read()` 到返回 `std::nullopt` 才算消费完（空结果也需读一次），之后 `close()` 可重复调用。`read` / `close` 的 `operation` 只能收紧本次超时，提供的令牌替换继承令牌；非正超时在调用处抛 `std::invalid_argument`；已停止的令牌抛 `db_error(cancelled)` 且流仍可用；运行中超时或取消关闭连接（中途中断的池连接不复用）并以 `timeout` / `cancelled` 结束流。若流式语句含写入（如 `INSERT/UPDATE/DELETE ... RETURNING` 或写入 CTE），`db_executor::query_stream` 会将写表标签绑定至 `db_stream_result`，并在**释放或关闭数据库池槽位之后**（包括 `query_stream()` 失败、流读尽 EOF、`close()` 或析构时）统一完成写表查询缓存代际失效。
- **事务**：`db_executor::in_transaction(...)` 为唯一公开事务入口；未 `commit()` 即析构（遗弃事务）时，若连接处于干净空闲态则自动向连接池排入异步 `ROLLBACK` 回收连接，否则直接关闭淘汰连接。语句与完成操作都是惰性的；冷操作可在语句运行时准备，只有“启动重叠操作”抛 `std::logic_error`，且被拒绝的操作不中止已持有事务的语句。
- **逐次事务选项**：`tx.with_options(options)` 与 `tx.with_statement_policy(policy)` 派生 `db_transaction_operations` 视图，支持全部 `query` / `execute` 形式、`.pipeline()` 与 `.repository<E>()`；视图按值复制选项与策略，随事务状态移动，不延长租约。原事务结束后，使用视图发起操作会抛 `std::logic_error`，不会重新取池连接。
- **PostgreSQL 专属执行扩展**：`NOTIFY`、事务级咨询锁（`pg_advisory_xact_lock`）与服务端游标（`DECLARE` / `FETCH` / `CLOSE`）定义于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h) 的 `pg_executor`（按值持有 `db_executor`）与 `pg_transaction`（弱引用活跃事务状态），在构造期即校验连接池驱动为 `postgresql`（MariaDB 连接上抛 `std::invalid_argument`）。
- **查询结果缓存**：[`db_query_cache_registration`](#api-db-config-h) 可直接接入 [`make_memory_query_cache_store()`](#api-db-query-cache-store-h)、自定义存储或已注册的 Redis 别名（需 `RUVIA_ENABLE_REDIS`）。用 `db.with_cache(options).query(q)` 或 `db.with_cache(options).repository<E>()` 选择池化查询结果缓存，不改变 `db` 和 `q`。同一 Worker 上同键并发未命中只执行一次数据库查询；等待者使用各自的超时和停止令牌。条目超过存储上限时照常返回结果，不写入缓存。普通提交与隐式 DDL 提交均在**释放/关闭数据库连接池槽位之后**再执行缓存失效。读写标签与失效时机见下文 `db_query_result_cache`。

- **SQL 词法跳读（内部实现）**：参数占位符计数与迁移单语句校验共享方言词法跳读，跳过字符串字面量、引号标识符与普通注释（MariaDB 遵循 `NO_BACKSLASH_ESCAPES` 与 `--` 后接空白规则，PostgreSQL 支持双写定界符、`E'...'`、`$$...$$`/`$tag$` 美元引号及嵌套 `/* */` 注释），其中的 `?`、`$1`、`;` 不计为语法。

#### 18.1.2 枚举

`db_driver`、`db_transaction_isolation`、`db_transaction_access_mode`、`db_statement_policy` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（执行器、客户端与事务头均包含该头）。`"ruvia/db_result.h"` 定义：

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class db_error_kind : std::uint8_t` | `unique_violation`, `foreign_key_violation`, `check_violation`, `not_null_violation`, `serialization_failure`, `deadlock_detected`, `lock_timeout`, `statement_timeout`, `connection_lost`, `syntax_or_schema_error`, `data_conversion_error`, `protocol_mismatch`, `other` | `db_error::kind()` 的 13 类跨方言语义错误分类 |
| `enum class db_value_type : std::uint8_t` | `null`, `string`, `signed_value`, `unsigned_value`, `double_`, `bool_`, `bytes`, `civil_date`, `utc_microseconds`, `uuid`, `decimal` | `db_value::type()` 与 `db_field::type()` 的判别结果 |

#### 18.1.3 配置结构

`db_transaction_options`、`db_config`、`db_cache_config`、`db_query_cache_registration`、`db_cache_options`、`db_registration_config` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（`"ruvia/db_executor.h"` 包含该头），详细字段与契约见 [18.6](#api-db-config-h)；可插拔缓存存储接口 `db_query_cache_store` 与 `db_cache_generation_expectation` 见 [4.7 `"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。

#### 18.1.4 `db_error_info`、`db_error` 与可重试事务冲突

**`struct db_error_info final`**（构造 `db_error` 的结构化诊断信息；所有视图字段在构造时按需复制进共享载荷）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `kind_` | `db_error_kind` | `db_error_kind::other` | 跨方言语义错误分类 |
| `vendor_code_` | `std::optional<std::int64_t>` | `std::nullopt` | 驱动/服务端原生数字错误码（如 MariaDB errno） |
| `sqlstate_` | `std::string_view` | `{}` | 5 字符 SQLSTATE |
| `server_message_` | `std::string_view` | `{}` | 服务端原始诊断消息（不拼入 SQL 执行错误的 `what()`，避免泄露行数据） |
| `constraint_name_` | `std::string_view` | `{}` | 违反的约束名 |
| `table_name_` | `std::string_view` | `{}` | 相关表名 |
| `column_name_` | `std::string_view` | `{}` | 相关列名 |

**`class db_error final : public std::system_error`**：数据库操作失败的统一异常。

| 声明 | 说明 |
| --- | --- |
| `db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message)` | 构造；经 `make_error_code(code)` 初始化 `std::system_error`，并按 `code` 推导默认 `kind_`（`timeout` $\rightarrow$ `statement_timeout`、`connect_failed` / `io_error` $\rightarrow$ `connection_lost`、`protocol_error` $\rightarrow$ `protocol_mismatch`，其余 `other`） |
| `db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message, db_error_info info)` | 携带完整 `db_error_info` 构造；`message` 为 `what()` 的上下文文本（SQL 执行错误不拼入 `server_message_`，防通用日志泄露行值） |
| `db_error(const db_error&) noexcept = default` / `db_error(db_error&&) noexcept = default` | `noexcept` 拷贝与移动构造 |
| `db_error& operator=(const db_error&) noexcept = default` / `db_error& operator=(db_error&&) noexcept = default` | `noexcept` 拷贝与移动赋值 |
| `const std::error_code& code() const noexcept`（继承自 `std::system_error`） | 失败错误码；类别与 generic 中断映射见 [17.1](#api-entity-storage-h) |
| `db_error_kind kind() const noexcept` | 13 类跨方言语义错误分类 |
| `std::optional<db_driver> driver() const noexcept` | 产生错误的驱动 |
| `std::optional<std::int64_t> vendor_code() const noexcept` | 驱动/服务端原生错误码 |
| `std::optional<std::string_view> sqlstate() const& noexcept RUVIA_LIFETIMEBOUND` | SQLSTATE；空时 `std::nullopt`（`const&& = delete`） |
| `std::optional<std::string_view> server_message() const& noexcept RUVIA_LIFETIMEBOUND` | 服务端原始诊断消息；空时 `std::nullopt`（`const&& = delete`） |
| `std::optional<std::string_view> constraint_name() const& noexcept RUVIA_LIFETIMEBOUND` | 违反的约束名；空时 `std::nullopt`（`const&& = delete`） |
| `std::optional<std::string_view> table_name() const& noexcept RUVIA_LIFETIMEBOUND` | 相关表名；空时 `std::nullopt`（`const&& = delete`） |
| `std::optional<std::string_view> column_name() const& noexcept RUVIA_LIFETIMEBOUND` | 相关列名；空时 `std::nullopt`（`const&& = delete`） |

- **可重试错误**：`bool is_retryable_db_error(const db_error& error) noexcept` 仅当 `error.kind() == db_error_kind::serialization_failure || error.kind() == db_error_kind::deadlock_detected` 时返回 `true`（如 PostgreSQL SQLSTATE `40001`/`40P01`、MariaDB 原生码 `1213` 或 SQLSTATE `40001`）。连接断开、客户端超时、锁等待超时与唯一键冲突不自动重试。
- **内置事务退避重试与同步校验边界**：`db_executor::in_transaction(...)` 是唯一公开事务入口，通过 [`db_transaction_options`](#api-db-config-h) 的 `max_retries_`（默认 `0` 不重试）、`retry_base_delay_`（默认 `5 ms`）与 `retry_max_delay_`（默认 `200 ms`）内置 Full-Jitter 指数退避重试。在**返回冷任务前**同步校验宿主活跃态以及 `retry_base_delay_` / `retry_max_delay_`（`retry_max_delay_ < retry_base_delay_` 立即同步抛 `std::invalid_argument`）；`isolation_` / `access_mode_` 非法枚举底层值则在协程启动生成 `BEGIN` / `START TRANSACTION` 计划时抛 `std::invalid_argument`。协程入口锁定单一 `operation_deadline`，贯穿 `BEGIN`、业务回调 `fn(tx)`、`COMMIT`、失败 `ROLLBACK` 及冲突重试退避睡眠（退避睡眠受该剩余截止期截断，不超预算盲睡）。每次尝试新开事务并在失败且事务仍活跃时先尽力 `rollback()`；若错误满足 `is_retryable_db_error` 且未超过 `max_retries_`，按 `[0, min(retry_max_delay_, retry_base_delay_ * 2^attempt)]` 随机抖动退避后重跑回调 `fn(tx)`。**回调内严禁执行不可重放的外部副作用、等待外部远程网络 I/O 或重入同数据库别名的外层池化 `db_executor`。**

```cpp
co_await db.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = stop}).in_transaction(
    [](ruvia::db_transaction& tx) -> ruvia::task<void> {
        (void)co_await tx.execute("UPDATE counters SET value = value + 1 WHERE id = 1");
    },
    {.max_retries_ = 3, .retry_base_delay_ = std::chrono::milliseconds(10), .retry_max_delay_ = std::chrono::milliseconds(200)});
```

#### 18.1.5 参数值 `db_value` 与 `db_mapped_value`

**`template <typename t_type> concept db_mapped_value`**：独立于 `db_rows` 拥有文本或字节的映射值类型——原生整数/浮点、`bool`、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`，以及它们的一维 `std::vector`；`std::optional` 包装（含可空数组元素）保持成立；`std::string_view`、`byte_view`、引用与嵌套数组不满足。ORM 映射结果使用此约束。

**`class db_value final`**：一个 SQL 参数值。文本与字节形态借用源缓冲，直到数据库操作同步克隆参数；读取与存储形态不同的取值函数抛 `std::bad_variant_access`，从不隐式转换。

| 声明 | 说明 |
| --- | --- |
| `db_value(std::nullptr_t)` | SQL `NULL` |
| `db_value(const char* value)` / `db_value(std::string_view value)` | 借用文本；`std::string` 左值经此借用，拥有型字符串右值隐式构造重载 `= delete` |
| `db_value(byte_view value)` / `db_value(const ruvia::model_bytes& value)` / `db_value(const std::vector<std::byte>& value)` | 二进制字节参数（PostgreSQL `BYTEA` / MariaDB `BLOB`）；借用源字节，`ruvia::model_bytes&&` 与 `std::vector<std::byte>&&` 隐式构造重载 `= delete` |
| `static db_value owned(std::string value) noexcept`<br>`static db_value owned(model_string value) noexcept`<br>`static db_value owned(std::string_view value)`<br>`static db_value owned(const char* value)`<br>`static db_value owned(ruvia::model_bytes value) noexcept`<br>`template <typename allocator_type> static db_value owned(std::vector<std::byte, allocator_type> value)`<br>`static db_value owned(byte_view value)`<br>`static db_value owned(db_value value)` | 全部 8 个 `[[nodiscard]]` 显式拥有化静态工厂：零拷贝接管拥有型容器或深拷贝文本/字节视图（`const char* == nullptr` 转为 SQL `NULL`；`owned(db_value)` 将借用文本/字节视图克隆为自拥有副本，标量与 `NULL` 原样返回），可安全存入跨表达式存活的 `std::vector<db_value>` |
| `db_value(bool value)` | 布尔 |
| `db_value(const uuid& value)` / `db_value(const decimal& value)` / `db_value(civil_date value)` / `db_value(utc_seconds / utc_milliseconds / utc_microseconds value)` | 类型化富值参数（[`model_scalars.h`](#api-model-scalars-h)），保留强类型变体（`uuid`、`decimal`、`civil_date`、`utc_microseconds`）供驱动按二进制或文本线格式绑定 |
| `template <typename enum_type> requires (!std::same_as<std::remove_cvref_t<enum_type>, db_statement_policy> && enum_model<std::remove_cvref_t<enum_type>>) db_value(enum_type value)` | `RUVIA_ENUM` 枚举值（显式排除 `db_statement_policy`），绑定其静态线面名称 |
| `template <typename t_type> /*非 bool/字符的整型*/ db_value(t_type value)` | 整数（不含 `bool` 与字符类型）；有符号存为 `std::int64_t`，无符号存为 `std::uint64_t` |
| `template <typename t_type> requires std::is_floating_point_v<std::remove_cvref_t<t_type>> db_value(t_type value)` | 浮点存为 `double`；有限输入超出 `double` 范围时构造即抛 `std::out_of_range` |
| `db_value(const db_value& other)` / `db_value(db_value&&) noexcept = default` | 拷贝与移动构造（拷贝/移动赋值均 `= delete`） |
| `db_value_type type() const noexcept` / `bool is_null() const noexcept` | 当前形态 / 是否 `NULL` |
| `std::string_view text() const& RUVIA_LIFETIMEBOUND` / `std::string take_text() &&` | 文本借用（`text() const&& = delete`）与右值提取（`take_text() &&` 仅右值可调用） |
| `byte_view bytes() const& RUVIA_LIFETIMEBOUND` / `ruvia::model_bytes take_bytes() &&` | 二进制字节借用（`bytes() const&& = delete`）与右值提取（`take_bytes() &&` 仅右值可调用） |
| `std::int64_t signed_value() const` / `std::uint64_t unsigned_value() const` / `double double_value() const` / `bool bool_value() const` | 数值与布尔读取 |
| `civil_date civil_date_value() const` / `utc_microseconds utc_microseconds_value() const` / `uuid uuid_value() const` / `decimal decimal_value() const` | 类型化日期、微秒时间戳、UUID 与定点十进制读取 |

**公开概念与回调结果别名**：

| 概念 / 类型别名 | 约束定义与说明 |
| --- | --- |
| `template <typename param_type> concept db_parameter` | `!std::same_as<std::remove_cvref_t<param_type>, db_statement_policy>`，且满足 `std::constructible_from<db_value, param_type&&>` 或为拥有型字符字符串（`std::string`、`ruvia::model_string`）或拥有型字节容器（`ruvia::model_bytes`、`std::vector<std::byte>`）——命令入口在返回冷任务前同步克隆或零拷贝接管右值 |
| `template <typename... params_type> concept db_parameter_pack` | `sizeof...(params_type) > 0 && (db_parameter<params_type> && ...)`；语句策略不是 SQL 实参，`std::span` / `std::array` / `std::vector<db_value>` 始终匹配 span 重载 |
| `template <typename surface_type> concept db_copyable_surface` | `std::same_as<surface_type, db_executor> \|\| std::same_as<surface_type, db_transaction_operations>`；区分 `db_command_set` 上的 `const&` 重载与 `db_transaction` 上的 `& RUVIA_LIFETIMEBOUND`（仅左值）重载 |
| `template <typename fn_type> concept db_savepoint_callback`<br>`template <db_savepoint_callback fn_type> using db_savepoint_result_t` | `std::move_constructible<fn_type> && std::invocable<fn_type&>` 且零参调用 `fn()` 返回 `task<R>`；`db_savepoint_result_t<fn_type>` 为内层结果类型 `R` |
| `template <typename fn_type> concept db_transaction_callback`<br>`template <db_transaction_callback fn_type> using db_transaction_result_t` | `std::move_constructible<fn_type> && std::invocable<fn_type&, db_transaction&>` 且单参调用 `fn(tx)` 返回 `task<R>`；`db_transaction_result_t<fn_type>` 为内层结果类型 `R` |

#### 18.1.6 结果类型

**`class db_field final`**：结果集中的一个轻量值句柄（`sizeof(db_field) <= 16`），只可安全借用所属 `db_rows`（或当前流式行）存储。

| 声明 | 说明 |
| --- | --- |
| `db_field()` / 拷贝与移动构造、赋值 | 默认空句柄或轻量拷贝/移动句柄（`<= 16` 字节，借用原存储） |
| `db_value_type type() const noexcept` | 当前字段存储形态（`null`、`string`、`signed_value`、`unsigned_value`、`double_`、`bool_`、`bytes`、`civil_date`、`utc_microseconds`、`uuid`、`decimal`）；PostgreSQL `bytea` 与二进制/内联列保留各自原生形态 |
| `std::optional<std::string_view> raw_text() const noexcept` | 原始文本视图（若存在文本切片）；`NULL` 或非文本存储形态为 `std::nullopt`；只在行存储存活期间有效 |
| `std::optional<byte_view> raw_bytes() const noexcept` | 原始二进制字节视图（二进制列及 `uuid` 原始 16 字节）；`NULL` 或非字节形态为 `std::nullopt`；只在行存储存活期间有效 |
| `bool is_null() const noexcept` | 是否 `NULL` |
| `template <typename t_type> tl::expected<std::optional<t_type>, conversion_error> try_as() const` | 无异常转换：`bool`、整数、浮点、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_*`、`RUVIA_ENUM`、`db_value` 或原始借用 `std::string_view` / `byte_view`；`NULL` 为含 `std::nullopt` 的成功值，转换失败返回 `conversion_error` |
| `template <typename t_type> std::optional<t_type> as() const` | 对 `try_as<t_type>()` 解包；失败时抛出 [`conversion_error`](#api-entity-storage-h) |

PostgreSQL 的 ISO `DATE` 在 `civil_date` 可表示的年份内返回原生日期，更大的年份保留为文本。`0001-… BC` 对应天文纪年的 `0000` 年。时间戳转换为 `utc_*` 时，无时区时间戳按 UTC 解释；`timestamptz` 的历史偏移可精确到秒，会话显示年份可为 `BC` 或五位年份，只要换算后的 UTC 年份仍在 `0000..9999`。

转换为 `decimal` 时，合法 NUMERIC 超出精度或标度范围报告 `out_of_range`；`NaN` 和不符合十进制语法的文本仍报告 `invalid_format`。

**`using db_field_lookup = unique_lookup<db_field>`**：`db_row::find()` 的结果；`status_` 为 `unique_lookup_status::absent` / `found` / `repeated`，仅 `found` 时 `value_` 按值持有指向该列的 `db_field`。模板见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h)。

**`class db_row final`**：借用 `db_rows`（或流）存储的一行轻量值句柄（`sizeof(db_row) <= 16`）。

| 声明 | 说明 |
| --- | --- |
| `db_row()` / 拷贝与移动构造、赋值 | 默认空句柄或轻量拷贝/移动句柄（`<= 16` 字节） |
| `bool empty() const noexcept` | 无字段 |
| `std::size_t size() const noexcept` | 字段数 |
| `db_field operator[](std::size_t index) const` / `db_field at(std::size_t index) const` | 按下标取字段（越界抛 `std::out_of_range`） |
| `db_field_lookup find(std::string_view column) const noexcept` | 按列名唯一查找，不抛异常：缺列 `absent`，重名 `repeated`（不择一），`found` 时 `value_` 持有该 `db_field` |
| `db_field at(std::string_view column) const` | 按列名便捷取唯一字段：缺列抛 `std::out_of_range`，重名抛 `std::invalid_argument` |
| `try_get<T>(index)` / `try_get<T>(column)` | 位置越界、缺列或 `NULL` 返回 `std::nullopt`；重名抛 `std::invalid_argument`，类型转换失败抛 `conversion_error` |
| `get_or<T>(index, fallback)` / `get_or<T>(column, fallback)` | 仅在 `try_get` 为空时取回退值。`std::string_view`、`byte_view` 借用行存储或回退源；回退源须活过返回视图，不接受临时拥有型容器 |
| `std::span<const std::string> column_names() const noexcept` | 列名 |
| `const_iterator begin() const noexcept` / `end() const noexcept` | 随机访问迭代器，解引用按值返回 `db_field` |

**`class db_rows final`**：缓冲结果集，拥有全部行与字段存储（不可拷贝，可移动，所有返回借用句柄的访问器删除 `const&&` 重载）。

| 声明 | 说明 |
| --- | --- |
| `db_rows(const db_rows&) = delete` / `operator=(const db_rows&) = delete` | 不可拷贝 |
| `db_rows(db_rows&& other) noexcept` / `operator=(db_rows&& other) noexcept` | 移动转移存储并释放旧存储 |
| `~db_rows()` | 释放存储（含驱动原生结果） |
| `bool empty() const noexcept` / `std::size_t size() const noexcept` | 是否无行 / 行数 |
| `db_row operator[](std::size_t index) const& RUVIA_LIFETIMEBOUND` / `db_row at(std::size_t index) const& RUVIA_LIFETIMEBOUND` | 按下标按值返回借用本结果集的 `db_row`（`const&& = delete`） |
| `const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND` / `end() const& noexcept RUVIA_LIFETIMEBOUND` | 随机访问迭代器，解引用按值返回 `db_row`（`const&& = delete`） |
| `db_row front() const& RUVIA_LIFETIMEBOUND` / `db_row back() const& RUVIA_LIFETIMEBOUND` | 首行 / 末行（`const&& = delete`） |
| `std::span<const std::string> column_names() const& noexcept RUVIA_LIFETIMEBOUND` | 列名（`const&& = delete`） |
| `template <typename Projection, typename F> void for_each_borrowed(F&& visit) const&` | 按结果顺序同步调用 `visit(const db_projection_view<Projection>&)`，只接受返回 `void` 的回调；`const&& = delete`。须包含 [`"ruvia/db_entity_codec.h"`](#api-db-entity-codec-h)，借用规则与示例见 19.2.4 |

**`class db_exec_result final`**：无行结果的语句结果。

| 声明 | 说明 |
| --- | --- |
| `constexpr std::uint64_t affected_rows() const noexcept` | 受影响行数 |
| `constexpr std::optional<std::uint64_t> last_insert_id() const noexcept` | 后端提供时的插入 id；PostgreSQL 无可移植的连接级插入 id |

**`class db_stream_result final`**：独占一条连接的流式结果。

| 声明 | 说明 |
| --- | --- |
| `db_stream_result(const db_stream_result&) = delete` | 不可拷贝构造：流独占一条连接租约 |
| `db_stream_result& operator=(const db_stream_result&) = delete` | 不可拷贝赋值 |
| `db_stream_result(db_stream_result&& other) noexcept` | 移动转移地址稳定状态，不使冷 / 运行中帧失效 |
| `db_stream_result& operator=(db_stream_result&&) = delete` | 不可移动赋值 |
| `~db_stream_result()` | 仍持有租约时，先断开未读完的连接，再归还槽位；已到 EOF 或已关闭的流不会重复归还 |
| `bool active() const noexcept` | 流是否仍持有连接 |
| `std::span<const std::string> column_names() const& RUVIA_LIFETIMEBOUND` | `query_stream()` 完成即可用（含零行）；读取、EOF、关闭后仍有效，直到流对象销毁 |
| `std::span<const std::string> column_names() const&& = delete` | 禁止临时流 |
| `task<std::optional<db_row>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND` | 读一行（仅左值可调用）；`std::nullopt` 表示结束；单次期限包含 EOF / 尾部结果排空；行字段借用至下一次 `read()` / `close()` |
| `task<void> close(operation_options operation = {}) & RUVIA_LIFETIMEBOUND` | 关闭（仅左值可调用）；可重复调用，使用独立期限 |

#### 18.1.7 命令面 `db_command_set<surface_type>`

`template <typename surface_type> class db_command_set` 是执行器、事务与独占会话的公共命令面（构造函数为 `protected`，不可独立构造）。下表“可复制面”包括 `db_executor`、`db_transaction_operations` 与 `db_session_operations`（`const&` 成员方法）。“事务本体”一栏的 `query` / `execute` 左值限制同样适用于 `db_session`。全部异步入口返回 [`task<T>`](ruvia-core.md#api-task-h)。

| 声明 | 可用于 | 说明 |
| --- | --- | --- |
| `task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const&` | 可复制面 | 参数化查询 |
| `task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `query(std::string_view sql, std::initializer_list<db_value>) const& / & = delete` | — | 拒绝花括号临时参数表（`db_value` 借用其中临时文本）；改用参数包或具名数组 |
| `task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const&` | 可复制面 | 执行无结果集语句 |
| `task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `execute(std::string_view sql, std::initializer_list<db_value>) const& / & = delete` | — | 同 `query` |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_rows> query(std::string_view sql, params_type&&... params) const&` | 可复制面 | 参数包形式：`query(sql, id, name)` |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_rows> query(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_exec_result> execute(std::string_view sql, params_type&&... params) const&` | 可复制面 | 参数包形式 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_exec_result> execute(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_rows> query(params_type&&... params) const&` | 可复制面 | 编译期校验 SQL 字面量（`fixed_string` 见 [`fixed_string.h`](ruvia-http.md#api-fixed-string-h)） |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_rows> query(params_type&&... params) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_exec_result> execute(params_type&&... params) const&` | 可复制面 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_exec_result> execute(params_type&&... params) & RUVIA_LIFETIMEBOUND` | 事务本体 | 同上 |
| `task<db_rows> query(const db_query& query) const& requires db_copyable_surface<surface_type>` | 可复制面 | 返回冷任务前按连接方言编译 `db_query`（亦接受隐式转换的左值 `pg_query`）并拥有 SQL 与参数，不把已编译 SQL 送回占位符扫描；语句不返回行时抛 `std::invalid_argument` |
| `task<db_rows> query(const db_query& query) & RUVIA_LIFETIMEBOUND requires (!db_copyable_surface<surface_type>)` | 事务本体 | 同上 |
| `task<db_exec_result> execute(const db_query& query) const& requires db_copyable_surface<surface_type>` | 可复制面 | 同上，返回执行进度；语句返回行时抛 `std::invalid_argument` |
| `task<db_exec_result> execute(const db_query& query) & RUVIA_LIFETIMEBOUND requires (!db_copyable_surface<surface_type>)` | 事务本体 | 同上 |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const& requires db_copyable_surface<surface_type>` | 可复制面 | 返回前编译并拥有两条语句（任一不返回行抛 `std::invalid_argument`）；执行时依次运行 `query` 与 `count` 两条独立语句（不是单次往返，也不合并为一条 SQL），共用同一截止期；池路径每条语句独立取池连接，两者不保证同一快照。`count` 结果须恰好一行（否则 `conversion_error(unexpected_row_count)`），且 `count` 列非 NULL（否则 `conversion_error(unexpected_null)`）并可转 `std::uint64_t` |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) & RUVIA_LIFETIMEBOUND requires (!db_copyable_surface<surface_type>)` | 事务本体 | 同上，两条语句在同一事务连接上执行 |

编译期校验的诊断：SQL 含 NUL、`?` 与 `$n` 混用而 `driver` 为 `unspecified`、`$0` / 溢出等非法编号、占位符数与实参数不符，均为 `static_assert` 失败；方言与连接驱动不符在运行期抛 `std::invalid_argument`。校验只检查绑定契约，不检查语法或 schema。

- **查询契约**：上述构建器入口在返回前完成编译与参数拥有化。普通命令不读写查询结果缓存，只有写入的失效处理与缓存配置有关。

#### 18.1.8 `db_executor`

`class db_executor final : public db_command_set<db_executor>`：池化执行器，可复制的命令能力。

**独占非事务会话**（[`db_session.h`](../ruvia-web/include/ruvia/db_session.h)）：`co_await db.in_session(fn, options)` 在一个池槽位上等待 `fn(db_session&) -> task<T>`，返回 `T` 或传播异常。不启动事务，回调失败不会回滚已提交的语句。`db_session&` 不能复制或移动，`with_options()`、`with_statement_policy()`、`pipeline()`、`repository<E>()` 以及尚未启动的命令都不能跨回调使用。持有槽位期间禁止等待其他远程 I/O 或重入同别名的外层执行器。

获取连接、回调和内部命令共享同一个绝对截止期，派生操作只能收紧。所有出口先撤销借用，关闭物理连接并归还槽位，再独立处理查询缓存失效。已提交或结果不确定的写入会失效对应表；发送前就被拒绝的语句不会使缓存失效，也不抹去先前已提交的写入。

| 声明 | 说明 |
| --- | --- |
| `db_executor(const db_executor& other) noexcept` | 复制句柄 |
| `db_executor& operator=(const db_executor&) = delete` | 不可赋值 |
| `db_executor with_options(operation_options options) const` | 派生带选项的句柄；继承空令牌，提供的令牌替换用户取消，超时只能收紧；累积请用 `linked_operation_options`；请求链接的取消不可替换 |
| `db_executor with_statement_policy(db_statement_policy policy) const` | 派生使用指定语句预处理策略（`cached` / `unnamed_one_shot`）的句柄 |
| `db_statement_policy statement_policy() const noexcept` | 当前句柄生效的默认语句策略 |
| `const worker_ref& worker() const& RUVIA_LIFETIMEBOUND` | 所属 Worker（[`worker_ref.h`](ruvia-core.md#api-worker-ref-h)） |
| `const worker_ref& worker() const&& = delete` | 禁止临时句柄 |
| `db_cached_executor with_cache(db_cache_options options = {}) const` | 派生带查询结果缓存的池化视图；未配置缓存时抛 `db_error(not_configured)`。与语句预处理缓存相互独立 |
| `db_query_result_cache query_result_cache() const` | 本别名的结果缓存控制器（支持内存、Redis 或自定义后端） |
| `db_pipeline pipeline(operation_options options = {}) const` | 创建绑定池化执行器的批量流水线（见 18.1.10） |
| `template <typename entity_type> db_repository<entity_type> repository() const` | 实体仓储，见 [`db_repository.h`](#api-db-repository-h) |
| `task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const` | 流式查询 |
| `query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete` | 拒绝花括号临时参数表 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_stream_result> query_stream(params_type&&... params) const` | 编译期校验的流式查询 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const` | 参数包流式查询 |
| `template <db_transaction_callback fn_type> task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options options = {}) const` | 唯一公开事务入口。需要超时或取消时用 `db.with_options(opts).in_transaction(fn, tx_options)`。同步校验 `retry_base_delay_` / `retry_max_delay_` 后返回冷任务，执行时开启并持有事务、运行 `fn(tx)`（`db_transaction_callback` 约束 `fn(tx)` 返回 `task<T>`）；正常返回且 `tx.active()` 时自动 `commit()`，异常且 `tx.active()` 时尽力 `rollback()`；若错误满足 `is_retryable_db_error` 且未达 `options.max_retries_`，按 Full-Jitter 指数退避重试。回调内严禁等待外部远程 I/O 或重入同别名外层 `db_executor` |

另继承 [18.1.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。PostgreSQL `NOTIFY` 见 [`pg_executor::notify`](#api-db-pg-h)。

**`class db_cached_executor final`**：可复制、不可赋值的池化查询视图。视图继承 `db_executor` 的操作域、请求取消、超时和语句策略，在调用 `with_cache` 时复制 `id_`、`tags_` 并校验有效期；也可在视图上继续调用 `with_options(...)` / `with_statement_policy(...)` 派生收紧期限或调整预处理策略的子视图。更改或销毁原始输入不会影响视图及其返回的冷任务。

| 声明 | 说明 |
| --- | --- |
| `db_cached_executor with_options(operation_options options) const` | 派生附加用户取消或更紧超时的缓存视图（契约同 `db_executor::with_options`） |
| `db_cached_executor with_statement_policy(db_statement_policy policy) const` | 派生使用指定语句预处理策略的缓存视图 |
| `db_statement_policy statement_policy() const noexcept` | 当前缓存视图生效的语句预处理策略 |
| `const worker_ref& worker() const& RUVIA_LIFETIMEBOUND`（`const&& = delete`） | 所属 Worker |
| `task<db_rows> query(const db_query& query) const` | 查询并缓存可复用的行集；写入、含写入 CTE 或行锁的语句仍执行 SQL，不读写结果条目 |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const` | 共享一个截止期，分别查询行集和计数；两步单独判定能否缓存、是否命中 |
| `template <typename E> db_repository<E, db_cached_executor> repository() const` | 绑定缓存策略的**编译期只读**仓储（仅暴露查询方法，所有写入与写 Builder 入口在编译期受 `is_writable_executor` 禁用），见 [19.3](#api-db-repository-h) |

```cpp
ruvia::db_query q;
q.select(ruvia::db_selection::star()).from("users");
auto direct = co_await db.query(q);
auto cached = db.with_cache({.duration_ = std::chrono::seconds(30)});
auto rows = co_await cached.query(q);
auto page = co_await cached.repository<user>().find_and_count({.limit_ = 20});
```

视图不提供原始 SQL、事务、流水线或流式读取入口。`id_` 为空时按 SQL 与参数区分条目；非空时同一别名下的相同 id 按行集、单行、存在性、计数分别缓存，**同一形状不再区分 SQL 和参数**。请勿在不同用户、权限、筛选条件或分页之间复用同一个显式 id。`remove(id)` 一次移除全部形状。

#### 18.1.9 `db_transaction` 与 `db_transaction_operations`

`class db_transaction final : public db_command_set<db_transaction>`：拥有一条连接租约（仅由 `db_executor::in_transaction(...)` 构造并传递给回调）。SQL 命令通过 `tx.with_options(opts)` 继承超时与取消，通过 `tx.with_statement_policy(policy)` 选择语句策略。完成和保存点操作接受尾参 `operation_options`。提交或回滚失败、会令整个事务回滚的语句错误均使事务失效；可恢复的语句错误只有在保存点与事务仍有效时才保留租约。连接未被触及时拒绝已停止的操作，不改变事务状态。

| 声明 | 说明 |
| --- | --- |
| `db_transaction(const db_transaction&) = delete` | 不可拷贝构造：事务独占一条连接租约 |
| `db_transaction& operator=(const db_transaction&) = delete` | 不可拷贝赋值 |
| `db_transaction(db_transaction&& other) noexcept` | 转移地址稳定的事务状态与独占租约；已有选项视图、仓储、Builder、`pg_transaction`、流水线和任务仍指向同一事务，源对象不再活跃 |
| `db_transaction& operator=(db_transaction&&) = delete` | 不可移动赋值 |
| `~db_transaction()` | 未提交时若连接处于干净空闲态，自动向池排入异步 `ROLLBACK` 回收连接，否则立即关闭淘汰连接（MariaDB 事务内已发生隐式 DDL 提交时，在释放/关闭池槽位后以独立 `5s` 预算推进远程查询缓存代际）；若还有普通冷任务或已启动操作借用该状态，销毁所有者直接 `std::terminate()`；仅保留视图或未启动批次不受此限 |
| `bool active() const noexcept` | 是否仍可用 |
| `db_pipeline pipeline(operation_options options = {}) &` | 在此事务连接上批量执行（仅左值可调用）。pipeline 和尚未启动的 `flush()` 持有弱引用跟随事务移动，不延长连接租约；启动时若事务已结束或销毁，抛 `std::logic_error`，不会回退到池连接。已启动的操作须先汇合再销毁事务 |
| `db_transaction_operations with_options(operation_options options) &` | 只从左值事务派生选项视图；视图不阻止事务移动或析构 |
| `db_transaction_operations with_statement_policy(db_statement_policy policy) &` | 派生覆盖语句预处理策略的视图（仅左值可调用） |
| `template <typename entity_type> db_repository<entity_type, db_transaction_operations> repository() &` | 事务内实体仓储（仅左值可调用） |
| `task<void> commit(operation_options options = {}) & RUVIA_LIFETIMEBOUND` | 提交（仅左值可调用）；**先释放/关闭数据库池槽位**，再以独立 `5s` 超时预算推进事务内累积写表的远程查询缓存代际（若 `COMMIT` 因超时/断连等非 `command_failed` 异常导致提交结果未知，同样先淘汰连接再保守推进缓存代际并重抛原错误） |
| `task<void> rollback(operation_options options = {}) & RUVIA_LIFETIMEBOUND` | 回滚（仅左值可调用；若此前在 MariaDB 事务内已发生隐式 DDL 提交，释放池槽位后仍推进已隐式提交表的查询缓存代际） |
| `task<void> savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND` | `SAVEPOINT name`（仅左值可调用）；在**返回冷任务前**同步校验事务活跃态（否则 `std::logic_error`）与方言保存点标识符 `name`（空名、含 NUL、超长或非法字符立即抛 `std::invalid_argument`） |
| `task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND` | 回滚到保存点（仅左值可调用；返回冷任务前同步校验活跃态与 `name`） |
| `task<void> release_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND` | 释放保存点（仅左值可调用；返回冷任务前同步校验活跃态与 `name`） |
| `template <db_savepoint_callback fn_type> task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) & RUVIA_LIFETIMEBOUND` | 返回冷任务前同步校验事务活跃态与保存点 `name`（仅左值可调用）；执行入口锁定单一局部截止期贯穿 `SAVEPOINT` + 零参回调 `fn()` + `RELEASE SAVEPOINT`，并压入事务活动保存点作用域栈（`savepoint_scope_guard`）：**`fn()` 内直接在 `tx` 上发起的所有查询、执行、流水线与嵌套保存点会自动继承并收紧所有外围 `in_savepoint` 的局部截止期与局部 `stop_token_`**。当 `fn()` 抛异常或局部超时/取消且外层事务租约仍活跃时，退出局部保存点作用域并以仅受外层事务剩余预算和取消令牌约束的独立清理选项执行 `ROLLBACK TO SAVEPOINT` + `RELEASE SAVEPOINT`，成功后保留外层事务继续可用并重抛 `fn()` 的原始异常；若恢复 SQL 自身失败则淘汰连接中止外层事务租约，仍重抛原始异常 |

另继承 [18.1.7](#api-db-executor-h) 的全部 `&` 形式 `query` / `execute`。PostgreSQL 事务内 `NOTIFY`、咨询锁与服务端游标见 [`pg_transaction`](#api-db-pg-h)。

`class db_transaction_operations final : public db_command_set<db_transaction_operations>`：事务的借用选项视图。复制选项与语句策略，不复制或续持租约；仓储 / Builder 按值保存视图。提交、回滚、事务失败、所有者销毁或所属作用域关闭后，派生视图或发起命令同步抛 `std::logic_error`。已返回的普通冷任务只借用事务状态，不借用视图；须在销毁事务所有者之前完成或丢弃。

| 声明 | 说明 |
| --- | --- |
| `db_transaction_operations(const db_transaction_operations& other) noexcept` | 复制弱引用与选项快照 |
| `db_transaction_operations& operator=(const db_transaction_operations&) = delete` | 不可赋值 |
| `db_transaction_operations with_options(operation_options options) const` | 在当前选项上再派生（只能收紧）；事务已失效时拒绝 |
| `db_transaction_operations with_statement_policy(db_statement_policy policy) const` | 在当前视图上覆盖语句预处理策略；事务已失效时拒绝 |
| `db_pipeline pipeline(operation_options options = {}) const` | 继承当前选项与语句策略创建事务内批量流水线 |
| `template <typename entity_type> db_repository<entity_type, db_transaction_operations> repository() const` | 带选项的事务内仓储 |

另继承 [18.1.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。

#### 18.1.10 `db_pipeline_result` 与 `db_pipeline`

**`class db_pipeline_result final`**：`db_pipeline::flush()` 返回数组中的单项结果，内部以 `std::variant<db_rows, db_exec_result>` 持有行集或执行进度。

| 声明 | 说明 |
| --- | --- |
| `explicit db_pipeline_result(db_rows rows) noexcept` / `explicit db_pipeline_result(db_exec_result exec) noexcept` | 由查询结果或执行结果构造 |
| `bool has_rows() const noexcept` / `bool is_exec() const noexcept` | 判别当前结果是行集还是执行结果 |
| `const db_rows& rows() const& RUVIA_LIFETIMEBOUND` / `db_rows take_rows() &&` | 只读借用或移出行集（`rows() const&& = delete`；类型不匹配抛 `std::bad_variant_access`） |
| `const db_exec_result& exec() const& RUVIA_LIFETIMEBOUND` | 只读借用执行结果（`const&& = delete`；类型不匹配抛 `std::bad_variant_access`） |

**`class db_pipeline final`**：由 `db_executor::pipeline()`、`db_transaction::pipeline()` 或 `db_transaction_operations::pipeline()` 创建的显式批量语句管线（不可拷贝、可移动构造、不可移动赋值）。每个入队方法在返回前同步校验 SQL 并克隆/接管参数，支持左值（`& RUVIA_LIFETIMEBOUND`）与右值（`[[nodiscard]] && RUVIA_LIFETIMEBOUND`）链式调用（`std::initializer_list<db_value>` 重载均 `= delete`）。

| 声明 | 说明 |
| --- | --- |
| `std::size_t size() const noexcept` / `bool empty() const noexcept` / `void clear() noexcept` | 查询或清空已排队语句 |
| `query(std::string_view sql, [db_statement_policy policy,] std::span<const db_value> params = {}) & / &&`<br>`query(std::string_view sql, [db_statement_policy policy,] params_type&&... params) & / &&`<br>`query<fixed_string sql, db_driver = unspecified>(params_type&&... params) & / &&`<br>`query(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & / &&` | 追加一条返回行集的查询语句（`db_query` 不返回行时抛 `std::invalid_argument`） |
| `execute(std::string_view sql, [db_statement_policy policy,] std::span<const db_value> params = {}) & / &&`<br>`execute(std::string_view sql, [db_statement_policy policy,] params_type&&... params) & / &&`<br>`execute<fixed_string sql, db_driver = unspecified>(params_type&&... params) & / &&`<br>`execute(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & / &&` | 追加一条无结果集语句（`db_query` 返回行时抛 `std::invalid_argument`） |
| `task<std::vector<db_pipeline_result>> flush(operation_options options = {}) & / &&` | 批量执行已排队命令，按入队顺序返回结果（空批返回空数组）。池化批次部分失败也会失效可能已提交的写入。事务批次跟随事务移动；启动时事务已结束或销毁，抛 `std::logic_error`，不回退池连接 |

#### 18.1.11 `db_query_result_cache`

`class db_query_result_cache final`：由 `db_executor::query_result_cache()` 取得的缓存控制器，作用于当前数据库别名配置的[查询缓存存储](#api-db-query-cache-store-h)。

| 声明 | 说明 |
| --- | --- |
| `db_query_result_cache(const db_query_result_cache& other) noexcept` | 复制 |
| `db_query_result_cache& operator=(const db_query_result_cache&) = delete` | 不可赋值 |
| `std::optional<db_table_generation> table_generation(std::string_view table) const` | 在当前数据库、别名和 `key_prefix_` 的命名空间内，同步读取全局和指定表标签的代际快照。Redis 等不支持同步快照的存储返回 `std::nullopt`。与 `invalidate_tags` 一样只折叠 ASCII 大小写，不解析 SQL 引号；空名称抛 `std::invalid_argument` |
| `task<void> remove(std::span<const std::string_view> ids) const` | 删除以这些 `db_cache_options::id_` 缓存的条目，含仓储 Builder 由其派生的 `get_first` / `get_exists` / `get_count` 结果；空集合不访问存储，但仍服从取消和截止期 |
| `template <typename... ids_type> requires (sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...)) task<void> remove(ids_type&&... ids) const` | 变参形式；与 span 形式一样，返回前已取得所有键的自有副本（`initializer_list` 重载 `= delete`） |
| `task<void> invalidate_tags(std::span<const std::string_view> tags) const` / `template <typename... tags_type> task<void> invalidate_tags(tags_type&&... tags) const` | 推进匹配标签的缓存代数（ASCII 大小写不敏感）；忽略空标签并去重。空集合或全部为空的标签仍检查取消和截止期，但不访问存储。返回前已拥有输入副本，丢弃冷任务不修改缓存（`initializer_list` 重载 `= delete`） |
| `task<void> clear() const` | 清空本别名（`key_prefix_` 下）的全部缓存条目 |

- **读依赖**：回填前以 `compare_and_set` 校验全局代际和所有依赖标签。依赖包括 `FROM` / `JOIN` 读取的表（含 CTE 定义中的实际表，不含 CTE 别名）和 `db_cache_options::tags_`。
- **业务侧检查**：`const auto stamp = db.query_result_cache().table_generation("users");` 返回的 `db_table_generation` 包含两个初值为 `0` 的 `std::uint64_t` 字段：`global_`（全局）和 `table_`（表标签）。两者一次读取。派生缓存只在 `stamp && stamp == saved_stamp` 时复用；不要把两个 `std::nullopt` 相等当成命中。它不是数据库快照，也不涵盖其他依赖表、额外标签或指定 id 的 `remove`。表名和业务标签不会与内部全局或 id 代际冲突。
- **写入与失效（先释槽位再失效）**：所有自动缓存代际失效一律在**释放或关闭数据库池槽位之后**，使用独立 `5s` 清理超时预算（不因调用方 `stop_token_` 取消而跳过）执行。单条池化写、池化 `db_pipeline::flush()` 即使因结果形状或转换错误不能交付，也会失效已提交的写入；确定未执行的语句不失效，断连等导致提交结果不明时保守失效，不替换原错误。`clear()` 和无法精确定位写表的失效都会推进全局代际。普通事务在 `commit()` 后（以及 `COMMIT` 遭遇结果未知的 I/O/超时/取消失败时）先释/关槽位再失效，纯回滚不失效；MariaDB 事务内发生隐式 DDL 提交后，即使后续失败、显式 `rollback()` 或析构遗弃，也在释放/关闭槽位后推进已隐式提交表的代际。
- **写表范围**：可确定写表的结构化 `db_query` 在普通执行、事务和流水线中使用相同的失效范围。例如 PostgreSQL `DELETE FROM target USING source` 只写入 `target`，不会因读取 `source` 而使它的缓存失效。原始 SQL 或含不透明 SQL 片段的查询按 SQL 文本保守判定。
- **显式失效**：`remove()`、`invalidate_tags()` 和 `clear()` 的任务在执行时才生效。存储错误不是代际失配，且显式失效始终上报存储错误（不受 `ignore_errors_` 吞没）。

#### 18.1.12 `db_statement_runner`

`class db_statement_runner final`：非模板的语句执行句柄，供仓储、读写 Builder 和关联加载共用。它保留构造时选定的执行目标及策略，不提供切换结果缓存或流式读取的入口。

| 声明 | 说明 |
| --- | --- |
| `explicit db_statement_runner(const db_executor& executor) noexcept` | 绑定池化执行器（按值复制能力句柄） |
| `explicit db_statement_runner(const db_cached_executor& executor) noexcept` | 绑定池化缓存视图；执行与映射行集、计数时沿用其结果缓存策略 |
| `explicit db_statement_runner(db_transaction& transaction)` / `db_statement_runner(db_transaction&&) = delete` / `db_statement_runner(const db_transaction&&) = delete` | 从活跃事务构造默认选项视图，跟随所有者移动；事务过期后发起操作抛 `std::logic_error` |
| `explicit db_statement_runner(const db_transaction_operations& transaction) noexcept` | 绑定带选项的事务视图（按值复制视图） |
| `db_statement_runner(const db_statement_runner&) noexcept = default` / `db_statement_runner(db_statement_runner&&) noexcept = default` | 可拷贝/移动构造；拷贝赋值与移动赋值均 `= delete` |
| `db_driver query_driver() const` | 返回底层连接池/事务的驱动方言 |
| `void require_active() const` | 校验被包装的 `db_executor`、`db_cached_executor`、`db_transaction` 或 `db_transaction_operations` 仍处于活跃作用域，否则抛 `std::logic_error` |
| `task<db_rows> query(const db_query& query) const` / `task<db_exec_result> execute(const db_query& query) const` / `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const` | 执行 AST 查询、写入或查询+计数 |
| `template <typename result_type, typename mapper_type> task<result_type> query_mapped(const db_query& query, mapper_type mapper) const`<br>`template <typename result_type, typename mapper_type> task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const` | 执行查询并在宿主操作域内直接运行结果映射器 |

#### 18.1.13 `db_client`（`RUVIA_ENABLE_DATABASE`）

`class db_client final`：绑定到一个 Ruvia 事件循环的单池独立客户端，是 Worker 资源 `db(host)` 的独立对应物。

| 声明 | 说明 |
| --- | --- |
| `db_client(event_loop_ref loop, const db_config& config)` | 构造时仅拥有配置并纯校验（[`event_loop_ref.h`](ruvia-core.md#api-event-loop-ref-h)），不读取凭据；连接时的 DNS 解析与一次性 TLS 快照准备使用循环的阻塞池，原生握手在绑定循环上经 `native_tls_context_scope` 非阻塞完成 |
| `db_client(event_loop_ref loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy)` | 缓存操作委托给同一 Worker 上的调用方 [`db_query_cache_store`](#api-db-query-cache-store-h)；在回收 `cache_store` 依赖前先关闭本客户端 |
| `db_client(event_loop_ref loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy)` | 仅 `RUVIA_ENABLE_REDIS`；缓存操作借用同一 Worker 上已有的 Redis 能力（[`redis_executor.h`](#api-redis-executor-h)）：先连接 Redis，并在其拥有者之前关闭本客户端 |
| `~db_client()` | 销毁 |
| `db_client(const db_client&) = delete` | 不可拷贝构造：句柄与操作借用客户端生命周期 |
| `db_client& operator=(const db_client&) = delete` | 不可拷贝赋值 |
| `db_client(db_client&&) = delete` | 不可移动构造：客户端固定绑定其事件循环与生命周期 |
| `db_client& operator=(db_client&&) = delete` | 不可移动赋值 |
| `task<void> connect(operation_options options = {}) &` | 惰性、Worker 亲和（仅左值可调用）；选项在调用时拥有，超时随任务启动开始计时，覆盖 DNS、凭据准备、连接与原生初始化，只能收紧配置；仅第一个启动者可连接 |
| `db_executor executor() const& RUVIA_LIFETIMEBOUND` | 取执行器；每次调用登记一个免分配能力，应保留句柄执行多条命令；句柄不带选项 |
| `db_executor executor() const&& = delete` | 临时客户端会在完整表达式末尾开始关池 |
| `void request_stop() noexcept` | 幂等、任意线程可调；池拆除在绑定循环上进行 |
| `task<void> shutdown() &` | 请求取消、汇合 Worker 拥有的操作，并在拆除完成后于绑定循环上完成（仅左值可调用）；挂起的池等待者报告 `closing`（区别于用户取消 `cancelled`） |
| `const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 绑定 Worker |
| `const worker_ref& worker() const&& = delete` | 禁止临时客户端 |

```cpp
ruvia::worker_pool loops({.loop_count_ = 1});
auto loop = loops.loop(0);
ruvia::db_client client(loop, config);
// 在 loop 上运行：
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
auto rows = co_await db.query("SELECT 1");
co_await client.shutdown();
```

#### 18.1.14 宿主安装器与能力解析函数（`db_installer` / `use_db` / `db`）

| 声明 | 说明 |
| --- | --- |
| `class db_installer final`<br>`void operator()(worker_capability_catalog& catalog) const`<br>`db_installer use_db(db_registration_config config) noexcept`<br>`db_installer use_db(db_config config) noexcept`<br>`db_installer clear_db() noexcept` | 直接配置能力目录，或通过 [`host.install(...)`](#db-host-integration) 注册（`use_db`）或清空（`clear_db`）Worker 本地 SQL 连接池；注册别名由安装器借用至安装时，之后由目录持有副本。已有 `db_client` 可用 [`bind_client`](#api-worker-capability-h) 借给 `router` / `test_app` |
| `template <typename host_type> db_executor db(const worker_services_access<host_type>& host)`<br>`template <typename host_type> db_executor db(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 获取当前 Worker 本地 `db_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-db-migration-h"></a>

### 18.2 `"ruvia/db_migration.h"` —— 启动期迁移

源码：[../ruvia-web/include/ruvia/db_migration.h](../ruvia-web/include/ruvia/db_migration.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 18.2.1 定位与使用指引

- **有序迁移**：`db_migrator` 在调用方事件循环上开一条独立连接（不属于任何池，与 `pool_size_per_worker_` 无关），持后端锁（MariaDB `GET_LOCK`、PostgreSQL 会话级咨询锁）串行化并发部署者，按顺序执行未应用的迁移并记入迁移表（默认 `ruvia_schema_migrations`）。
- **锁作用域**：PostgreSQL 以实际连接的数据库名确定锁键。同一数据库的迁移共用这把锁，即使历史表名不同。
- **单语句**：每个 `db_migration::sql()` 恰为一条语句（允许尾随 `;` 及方言空白）。预检不解析含内部分号的例程体；需要多条语句的变更拆成多个迁移。
- **id**：在 schema 生命周期内标识一次已应用迁移；首尾不得有 ASCII 空白。按迁移表排序规则比较，因此仅 ASCII 字母大小写不同的 id 直接拒绝。
- **原子性**：PostgreSQL 默认把迁移与其记录行放在同一事务（`transactional`，受 `transaction_timeout_` 约束）；`CREATE INDEX CONCURRENTLY`、`VACUUM` 等不能在事务块中的语句用 `unwrapped`。MariaDB 的专用迁移会话启用自动提交；DDL 与记录是两条语句，中断可能留下“已应用未记录”，迁移须可重跑（如 `CREATE TABLE IF NOT EXISTS`）。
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
// 或事件循环内：
// const ruvia::db_migrator migrator(loop, config);
// auto report = co_await migrator.migrate(migrations);
```

#### 18.2.2 API 目录

**`enum class db_migration_atomicity : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `transactional` | 迁移与记录行同一事务提交（仅 PostgreSQL 生效） |
| `unwrapped` | 不包裹事务；用于不能在事务块中执行的语句 |

**`struct db_migration_options final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `id_` | `std::string` | `{}` | 迁移 id |
| `sql_` | `std::string` | `{}` | 单条 SQL 语句 |
| `atomicity_` | `db_migration_atomicity` | `db_migration_atomicity::transactional` | 原子性 |

**`class db_migration final`**：不可变的拥有型迁移描述，接受临时字符串。

| 声明 | 说明 |
| --- | --- |
| `explicit db_migration(db_migration_options options) noexcept` | 构造（移入字符串） |
| `db_migration(const db_migration& other)` | 拷贝构造 |
| `db_migration(db_migration&&) = default` | 移动构造 |
| `db_migration& operator=(const db_migration&) = default` | 拷贝赋值 |
| `db_migration& operator=(db_migration&&) = default` | 移动赋值 |
| `std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND` | id |
| `std::string_view id() const&& = delete` | 禁止从临时描述取视图 |
| `std::string_view sql() const& noexcept RUVIA_LIFETIMEBOUND` | SQL |
| `std::string_view sql() const&& = delete` | 禁止从临时描述取出悬垂的 SQL 视图 |
| `constexpr db_migration_atomicity atomicity() const noexcept` | 原子性 |

**`struct db_migrator_options final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `table_` | `borrowed_text` | `"ruvia_schema_migrations"` | 迁移表名；构造时复制 |
| `lock_timeout_` | `timeout_duration` | `std::chrono::seconds(30)` | 迁移锁等待，必须为正，整数计数按毫秒；MariaDB 向上取整到秒，PostgreSQL 拒绝超出 int32 毫秒的值 |

**`class db_migration_report final`**

| 声明 | 说明 |
| --- | --- |
| `db_migration_report(const db_migration_report&) = delete` | 不可拷贝构造 |
| `db_migration_report& operator=(const db_migration_report&) = delete` | 不可拷贝赋值 |
| `db_migration_report(db_migration_report&&) noexcept = default` | 移动构造 |
| `db_migration_report& operator=(db_migration_report&& other) noexcept` | 移动赋值 |
| `std::span<const std::string> applied() const& noexcept RUVIA_LIFETIMEBOUND` | 本次应用的 id |
| `std::span<const std::string> applied() const&& = delete` | 禁止从临时报告取出悬垂的 id 视图 |
| `std::vector<std::string> take_applied() && noexcept` | 移出本次应用的 id 列表，源置空 |
| `std::span<const std::string> skipped() const& noexcept RUVIA_LIFETIMEBOUND` | 已应用而跳过的 id |
| `std::span<const std::string> skipped() const&& = delete` | 禁止从临时报告取出悬垂的 id 视图 |
| `std::vector<std::string> take_skipped() && noexcept` | 移出已应用而跳过的 id 列表，源置空 |
| `bool changed() const noexcept` | 本次是否应用了迁移 |

**`class db_migrator final`**

| 声明 | 说明 |
| --- | --- |
| `db_migrator(event_loop_ref loop, const db_config& config, const db_migrator_options& options = {})` | 复制配置与表名；无效循环，或 DNS 主机而循环无阻塞池时抛 `std::invalid_argument` |
| `~db_migrator()` | 销毁 |
| `db_migrator(const db_migrator&) = delete` | 不可拷贝构造 |
| `db_migrator& operator=(const db_migrator&) = delete` | 不可拷贝赋值 |
| `db_migrator(db_migrator&&) noexcept` | 移动构造 |
| `db_migrator& operator=(db_migrator&&) noexcept` | 移动赋值 |
| `task<db_migration_report> migrate(std::span<const db_migration> migrations, operation_options operation = {}) const&` | 返回冷任务前校验并复制迁移列表；必须在绑定循环上运行（否则 `std::logic_error`）。`operation` 限定整次运行（含建连）：非正超时在调用处抛 `std::invalid_argument`，已停止令牌在建连前抛 `db_error(cancelled)`；到期或取消关闭专用连接（释放锁）并抛 `db_error(timeout / cancelled)`，已提交的迁移保留记录 |
| `task<db_migration_report> migrate(std::span<const db_migration>, operation_options = {}) const&& = delete` | 禁止在临时迁移器上运行 |
| `static db_migration_report run(const db_config& config, std::span<const db_migration> migrations, const db_migrator_options& options = {}, operation_options operation = {})` | 宿主线程启动桥：在临时单循环 `worker_pool`（带阻塞池解析 DNS）上运行并汇合，返回报告或重抛失败；在事件循环 Worker 上调用时抛 `std::logic_error`，应改用 `co_await migrator.migrate(...)` |

<a id="api-db-query-h"></a>

### 18.3 `"ruvia/db_expr.h"` / `"ruvia/db_query.h"` —— 跨方言表达式与 SQL AST 构建器

源码：[../ruvia-web/include/ruvia/db_expr.h](../ruvia-web/include/ruvia/db_expr.h)、[../ruvia-web/include/ruvia/db_query.h](../ruvia-web/include/ruvia/db_query.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 18.3.1 定位与使用指引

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
- **上限**：PostgreSQL 绑定模式每个参数节点只编号一次，单语句超过 65535 个参数时 `compile()` 抛 `std::length_error`；表达式与子查询嵌套上限 256 层，同一运算符的 `AND` / `OR` 链只算一层。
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
const std::array<ruvia::borrowed_text, 1> update{"name"};
ins.insert_into("users", {"email", "name"})
    .values({db_expr::value(email), db_expr::value(name)})
    .on_conflict(ruvia::db_do_update{ruvia::db_conflict_columns{target}, {.update_columns_ = update}})
    .returning({"id"});
```

#### 18.3.2 枚举

| 枚举 | 枚举值 |
| --- | --- |
| `enum class db_data_type : unsigned char` | `inferred`, `boolean`, `small_int`, `integer`, `big_int`, `real`, `double_`, `text`, `char_`, `varchar`, `numeric`, `json`, `jsonb`, `uuid`, `date`, `timestamp`, `timestamp_tz`, `interval`, `inet`, `cidr`, `bytea`, `array` |
| `enum class db_parameter_mode : std::uint8_t` | `bound`（参数化）、`literal`（全部内联为字面量，用于 DDL / 函数体） |
| `enum class db_qualifier_binding : std::uint8_t` | `remappable`（导入方未显式给表名时允许限定名重映射）、`explicit_alias`（显式别名锁定，不重映射） |
| `enum class db_set_quantifier : std::uint8_t` | `all`, `distinct` |
| `enum class db_binary_operator : std::uint8_t` | `equal`, `not_equal`, `less`, `less_equal`, `greater`, `greater_equal`, `and_`, `or_`, `add`, `subtract`, `multiply`, `divide`, `modulo`, `concat`, `like`, `not_like`, `in`, `not_in`, `is_distinct_from`, `is_not_distinct_from`, `bit_and`, `bit_or`, `bit_xor`（PostgreSQL 专有算子见 [`pg_binary_operator`](#api-db-pg-h)） |
| `enum class db_unary_operator : std::uint8_t` | `not_`, `negate`, `bit_not`, `is_null`, `is_not_null`, `is_true`, `is_false`, `is_not_true`, `is_not_false` |
| `enum class db_join_type : std::uint8_t` | `inner`, `left`, `right`, `cross`（`FULL JOIN` 见 [`pg_join_type`](#api-db-pg-h)） |
| `enum class db_nulls_order : std::uint8_t` | `default_`, `first`, `last` |
| `enum class db_row_lock : std::uint8_t` | `update`, `share`（`NO KEY UPDATE` / `KEY SHARE` 见 [`pg_row_lock`](#api-db-pg-h)） |
| `enum class db_row_lock_wait : std::uint8_t` | `wait`（正常等待）、`nowait`（立即报错）、`skip_locked`（跳过已锁行）；同一行锁只能选一种 |
| `enum class db_set_operation : std::uint8_t` | `union_`, `union_all`, `intersect`, `except`（`INTERSECT ALL` / `EXCEPT ALL` 见 [`pg_set_operation`](#api-db-pg-h)） |
| `enum class db_window_frame : std::uint8_t` | `rows`, `range`（`GROUPS` 见 [`pg_window_frame`](#api-db-pg-h)） |
| `enum class db_frame_boundary : std::uint8_t` | `unbounded_preceding`, `preceding`, `current_row`, `following`, `unbounded_following` |
| `enum class db_date_part : std::uint8_t` | `year`, `month`, `day`, `hour`, `minute`, `second`, `week`, `quarter`（`epoch` / `dow` / `doy` 见 [`pg_date_part`](#api-db-pg-h)） |

排序方向使用 [`order_direction`](#api-entity-storage-h)，行数使用 [`query_row_count`](#api-entity-storage-h)。

#### 18.3.3 选项与值结构

| 结构 | 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- | --- |
| `db_type_definition` | `data_type_` | `db_data_type` | `db_data_type::inferred` | 数据类型 |
| | `custom_name_` | `borrowed_text` | `{}` | 自定义类型名（如 PostgreSQL 枚举） |
| | `length_` | `std::size_t` | `0` | 长度（`char_` / `varchar`） |
| | `precision_` | `unsigned` | `0` | 精度（`numeric`） |
| | `scale_` | `unsigned` | `0` | 小数位；PostgreSQL 15 及更新版本允许大于精度（如 `NUMERIC(3,5)`），适用于列声明、表达式转换与表函数的返回列 |
| | `array_` | `bool` | `false` | 数组类型 |
| `db_window_boundary` | `kind_` | `db_frame_boundary` | `db_frame_boundary::current_row` | 边界种类 |
| | `offset_` | `query_row_count` | `{}` | `preceding` / `following` 的偏移 |
| `db_window_frame_options` | `kind_` | `db_window_frame` | `db_window_frame::rows` | 帧类型 |
| | `start_` | `db_window_boundary` | `{db_frame_boundary::unbounded_preceding}` | 起点 |
| | `end_` | `db_window_boundary` | `{db_frame_boundary::current_row}` | 终点 |
| `db_source_options` | `columns_` | `borrowed_span<borrowed_text>` | `{}` | 派生表列别名（`LATERAL` / `WITH ORDINALITY` / 带类型列定义见 [`pg_source_options`](#api-db-pg-h)） |
| `db_cte_options` | `recursive_` | `bool` | `false` | `WITH RECURSIVE` |
| | `columns_` | `borrowed_span<borrowed_text>` | `{}` | CTE 列名（`[NOT] MATERIALIZED` 见 [`pg_cte_options`](#api-db-pg-h)） |
| `db_lock_options` | `mode_` | `db_row_lock` | `db_row_lock::update` | `FOR UPDATE` / `FOR SHARE` |
| | `wait_` | `db_row_lock_wait` | `db_row_lock_wait::wait` | 可选 `nowait` 或 `skip_locked`；MariaDB 的共享锁不支持 `skip_locked`（`FOR ... OF` 见 [`pg_lock_options`](#api-db-pg-h)） |
| `db_order_term` | `expression_` | `db_expr` | `{}` | 排序表达式 |
| | `direction_` | `order_direction` | `order_direction::asc` | 方向 |
| | `nulls_` | `db_nulls_order` | `db_nulls_order::default_` | `NULLS FIRST/LAST`；按排序表达式的值判定，引用投影别名或位置时按投影值判定。MariaDB 需要反转原生 NULL 顺序时，按位置排序须显式列出该位置及之前的投影；未限定列名优先匹配显式别名，非 ASCII 别名请沿用 `SELECT` 中的拼写 |
| `db_window_options` | `partition_by_` | `borrowed_span<db_expr>` | `{}` | `PARTITION BY` |
| | `order_by_` | `borrowed_span<db_order_term>` | `{}` | `ORDER BY` |
| | `frame_` | `std::optional<db_window_frame_options>` | `{}` | 帧子句 |
| `db_case_branch` | `when_` | `db_expr` | `{}` | 条件 |
| | `then_` | `db_expr` | `{}` | 结果 |
| `db_assignment` | `column_` | `borrowed_text` | `{}` | 赋值列 |
| | `value_` | `db_expr` | `{}` | 新值 |
| `db_do_update` | `target_` | `db_conflict_target` | 必填 | 列或约束 |
| | `update_` | `db_conflict_update` | `{}` | `DO UPDATE SET ...` |
| `db_do_nothing` | `target_` | `std::optional<db_conflict_target>` | `{}` | 省略时为 `ON CONFLICT DO NOTHING` |
| `db_conflict_update` | `update_columns_` | `borrowed_span<borrowed_text>` | `{}` | 每列赋 `EXCLUDED.column` |
| | `update_set_` | `borrowed_span<db_assignment>` | `{}` | 任意赋值 |
| | `update_where_` | `db_predicate` | `{}` | `DO UPDATE ... WHERE` |
| | `skip_update_if_no_values_changed_` | `bool` | `false` | 并入 `target.col IS DISTINCT FROM value OR ...`，未变化行不改写 |
| `db_any_unique_key` | `update_columns_` | `borrowed_span<borrowed_text>` | `{}` | MariaDB 匹配任一唯一键，每列赋 `VALUES(column)` |
| | `update_set_` | `borrowed_span<db_assignment>` | `{}` | 任意赋值；不支持条件或 `DO NOTHING` |

`db_conflict_target` 是 `std::variant<db_conflict_columns, db_conflict_constraint>`，不能同时指定列和约束：

- `db_conflict_columns{columns, index_predicate}` 使用非空 `borrowed_span<borrowed_text>`；第二个参数是可省略的 `db_predicate`，用于部分唯一索引 `WHERE`。分别由 `columns()` 和 `index_predicate()` 读取。
- `db_conflict_constraint{"users_email_key"}` 使用非空 `borrowed_text`，生成 `ON CONSTRAINT`；`name()` 返回约束名。不接受索引谓词。
- `db_query` 不会推导更新列；更新动作至少要有一列赋值。`db_do_nothing{}`、`db_do_nothing{db_conflict_columns{target}}` 和 `db_do_nothing{db_conflict_constraint{"users_email_key"}}` 分别表示省略目标、按列和按约束忽略冲突。

`db_assignment` 方法：

| 声明 | 说明 |
| --- | --- |
| `bool empty() const noexcept` | `value_` 为空 |
| `db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const` | 把 `value_` 导入 `target`；空时返回空句柄 |

ORM 仓储的 `upsert` / `on_conflict` 也消费 `db_conflict_options`。ORM 默认从已插入的可更新列中排除冲突目标列；没有可更新列时，PostgreSQL 改为 `DO NOTHING`，但若显式指定 `update_where_` 则抛 `std::invalid_argument`；MariaDB 无可更新列时始终抛 `std::invalid_argument`。见 [`db_repository.h`](#api-db-repository-h)。

#### 18.3.4 `db_expression`

`class db_expression final`：一个 Query 地址稳定 AST 内的节点句柄，由 `db_expr::expression(query)` 等产生；任何操作在返回冷异步操作后不保留此视图。

| 声明 | 说明 |
| --- | --- |
| `db_expression() noexcept = default` | 空句柄 |
| `bool empty() const noexcept` | 是否为空 |

#### 18.3.5 `db_predicate`

`class db_predicate final`：拥有型条件；构造时复制字面量，可比构造它的字符串活得久。移动后源为空。

| 声明 | 说明 |
| --- | --- |
| `db_predicate() noexcept = default` | 空条件 |
| `db_predicate(db_expression expression) noexcept` | 借用某 Query 的节点句柄 |
| `db_predicate(const db_predicate&) = default` | 拷贝构造 |
| `db_predicate& operator=(const db_predicate&) = default` | 拷贝赋值 |
| `db_predicate(db_predicate&&) noexcept = default` | 移动构造；源变为空条件 |
| `db_predicate& operator=(db_predicate&&) noexcept = default` | 移动赋值；源变为空条件 |
| `static db_predicate clone_expression(db_expression expression)` | 复制节点句柄为拥有型条件 |
| `static db_predicate exists(const db_query& subquery)` | `EXISTS (subquery)`；复制子查询 |
| `static db_predicate not_exists(const db_query& subquery)` | `NOT EXISTS` |
| `bool empty() const noexcept` | 是否为空 |
| `db_expression expression(db_query& query, std::string_view table = {}, std::string_view alias = {}) const` | 导入为 `query` 的节点；空时返回空句柄 |
| `db_predicate& and_where(const db_predicate& other) & RUVIA_LIFETIMEBOUND` / `db_predicate&& and_where(const db_predicate& other) && RUVIA_LIFETIMEBOUND` | 原地 `AND`；`other` 为空抛 `std::invalid_argument`；自身为空时取 `other` |
| `db_predicate& or_where(const db_predicate& other) & RUVIA_LIFETIMEBOUND` / `db_predicate&& or_where(const db_predicate& other) && RUVIA_LIFETIMEBOUND` | 原地 `OR`；规则同上 |
| `friend db_predicate operator&&(db_predicate left, const db_predicate& right)` | `AND`；任一侧为空抛 `std::invalid_argument` |
| `friend db_predicate operator\|\|(db_predicate left, const db_predicate& right)` | `OR`；规则同上 |
| `friend db_predicate operator!(db_predicate value)` | `NOT`；空条件抛 `std::invalid_argument` |

#### 18.3.6 `db_expr`

`class db_expr final`：唯一的表达式工厂族。构造时复制字面量与嵌套查询；入口把它导入目标 Query。

构造与转换：

| 声明 | 说明 |
| --- | --- |
| `db_expr() noexcept = default` | 空表达式 |
| `db_expr(db_expression expression, borrowed_text table = {}, db_qualifier_binding binding = db_qualifier_binding::remappable) noexcept` | 借用节点句柄；`binding == remappable` 时，`table` 在导入方未指定表名时参与限定名重写；`table` 为借用文本，拒绝拥有型字符串右值 |
| `db_expr(const db_predicate& predicate)` | 复制条件作为表达式 |
| `db_expr(db_predicate&& predicate) noexcept` | 接管条件作为表达式；源条件变为空 |
| `static db_expr clone_expression(db_expression expression, std::string_view table = {}, db_qualifier_binding binding = db_qualifier_binding::remappable)` | 复制节点句柄为拥有型表达式 |
| `bool empty() const noexcept` | 是否为空 |
| `db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const` | 导入为 `target` 的节点；空表达式抛 `std::invalid_argument` |
| `db_selection as(borrowed_text alias_name) const` | 生成 `expr AS alias` 投影项 |

静态工厂（可移植子集；PostgreSQL 专有工厂见 [`pg_expr`](#api-db-pg-h)）：

| 声明 | 说明 |
| --- | --- |
| `template <db_parameter v_type> static db_expr value(v_type&& val)` | 绑定值（参数约束见 [18.1.5](#api-db-executor-h)） |
| `static db_expr null() noexcept` | `NULL` |
| `static db_expr default_value() noexcept` | `DEFAULT` |
| `static db_expr star(std::string_view table = {})` | `*` / `table.*` |
| `static db_expr column(std::string_view name)` | 未限定列引用 |
| `static db_expr table_column(std::string_view table, std::string_view name)` | 表或别名限定列引用（表在前、列在后，与 SQL `table.column` 顺序一致） |
| `static db_expr excluded(std::string_view name)` | `EXCLUDED.name`（MariaDB `VALUES(name)`） |
| `static db_expr raw_sql(std::string_view expression)` | 无参数的可信 SQL 片段 |
| `static db_expr raw_sql(argument_list<std::string_view> parts, argument_list<db_expr> args)` | 片段与表达式交错；`parts.size() == args.size() + 1` |
| `static db_expr now()` | `now()` |
| `static db_expr call(std::string_view function, argument_list<db_expr> args = {})` | 普通函数调用；PostgreSQL 渲染时用双引号包裹函数标识符，无 schema 限定的 `COALESCE`、`NULLIF`、`GREATEST`、`LEAST` 不论大小写均抛出 `std::invalid_argument`，应改用下列专用工厂 |
| `static db_expr binary(const db_expr& lhs, db_binary_operator op, const db_expr& rhs)` | 任意可移植二元运算 |
| `static db_expr unary(db_unary_operator op, const db_expr& operand)` | 任意一元运算 |
| `static db_expr list(argument_list<db_expr> elements)` | 括号表达式列表（`IN` / `NOT IN` 右操作数） |
| `static db_expr subquery(const db_query& query)` | 标量或 `IN` 子查询（复制）；`EXISTS` 用 `db_predicate::exists` |
| `static db_expr coalesce(argument_list<db_expr> args)` | `COALESCE` |
| `static db_expr null_if(const db_expr& lhs, const db_expr& rhs)` | `NULLIF` |
| `static db_expr greatest(argument_list<db_expr> args)` / `static db_expr least(argument_list<db_expr> args)` | `GREATEST` / `LEAST` |
| `static db_expr case_when(argument_list<db_case_branch> branches, const db_expr& otherwise = {})` | `CASE WHEN ... ELSE ... END`；PostgreSQL 保留仅由数值绑定组成的结果分支的数值语义，不按文本比较或排序 |
| `static db_expr aggregate(std::string_view function, argument_list<db_expr> args, db_set_quantifier quantifier = db_set_quantifier::all)` | 通用聚合（支持 `db_set_quantifier::distinct`；聚合内 `ORDER BY` 见 `pg_expr::ordered_aggregate`） |
| `static db_expr count()` | `count(*)` |
| `static db_expr count(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all)` | `count(arg)` / `count(DISTINCT arg)` |
| `static db_expr sum(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all)` | `sum` |
| `static db_expr min(const db_expr& arg)` / `static db_expr max(const db_expr& arg)` | `min` / `max` |
| `static db_expr avg(const db_expr& arg, db_set_quantifier quantifier = db_set_quantifier::all)` | `avg` |

成员变换（返回新表达式）：

| 声明 | 说明 |
| --- | --- |
| `db_expr cast(const db_type_definition& type) const` / `db_expr cast(db_data_type type) const` | `CAST` |
| `db_expr extract(db_date_part part) const` | `EXTRACT(part FROM expr)` |
| `db_expr collate(std::string_view collation) const` | `COLLATE` |
| `db_expr concat(const db_expr& rhs) const` / `db_expr concat(std::string_view rhs) const` | `\|\|` 连接 |
| `db_expr over(const db_window_options& window) const` | 窗口函数 `OVER (...)` |
| `db_order_term asc(db_nulls_order nulls = db_nulls_order::default_) const` / `db_order_term desc(db_nulls_order nulls = db_nulls_order::default_) const` | 排序项 |
| `db_expr operator-() const` / `db_expr operator~() const` | 取负 / 按位取反 |

成员谓词（返回 `db_predicate`）：

| 声明 | 说明 |
| --- | --- |
| `db_predicate is_distinct_from(const db_expr& rhs) const` / `db_predicate is_not_distinct_from(const db_expr& rhs) const` | `IS [NOT] DISTINCT FROM` |
| `template <db_parameter v_type> db_predicate is_distinct_from(v_type&& rhs) const` / `template <db_parameter v_type> db_predicate is_not_distinct_from(v_type&& rhs) const` | 右侧为绑定值 |
| `db_predicate is_null() const` | `IS NULL` |
| `db_predicate is_not_null() const` | `IS NOT NULL` |
| `db_predicate is_true() const` | `IS TRUE` |
| `db_predicate is_false() const` | `IS FALSE` |
| `db_predicate is_not_true() const` | `IS NOT TRUE` |
| `db_predicate is_not_false() const` | `IS NOT FALSE` |
| `db_predicate like(std::string_view pattern) const` | `LIKE` |
| `db_predicate not_like(std::string_view pattern) const` | `NOT LIKE` |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate between(lower_type&& lower, upper_type&& upper) const` | `BETWEEN` 绑定值 |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate not_between(lower_type&& lower, upper_type&& upper) const` | `NOT BETWEEN` 绑定值 |
| `db_predicate between(const db_expr& lower, const db_expr& upper) const` / `db_predicate not_between(const db_expr& lower, const db_expr& upper) const` | 表达式边界 |

对称自由运算符与辅助自由函数 / 概念（`namespace ruvia`，ADL 可见）：

| 符号 / 声明 | 说明 |
| --- | --- |
| `[[nodiscard]] std::string escape_like_pattern(std::string_view input)` | 按默认反斜杠规则将输入中的 `\`、`%`、`_` 转义为 `\\`、`\%`、`\_`（不加 SQL 引号或外围通配符），供 `like` / `ilike` 参数绑定使用 |
| `template <typename param_type> concept db_scalar_operand` | `db_parameter<param_type>`，且无 cvref 类型非 `db_expr`、`db_predicate`、`db_expression`、`db_tuple`、`db_field_reference<E, F>` 或 `pg_field_reference<E, F>`，确保列引用、元组与表达式不落入标量值绑定重载 |
| `template <typename expr_type> concept db_expr_operand` | 无 cvref 类型为 `db_expr`、`db_predicate`、`db_expression`、`db_field_reference<E, F>` 或 `pg_field_reference<E, F>`，用于对称二元运算符的表达式侧操作数 |
| `db_expr operator+(const db_expr& lhs, const db_expr& rhs)` | 加（`-`、`*`、`/`、`%`、`&`、`\|`、`^` 同形） |
| `template <db_expr_operand expr_type, db_scalar_operand v_type> db_expr operator+(const expr_type& lhs, v_type&& rhs)` / `template <db_scalar_operand v_type, db_expr_operand expr_type> db_expr operator+(v_type&& lhs, const expr_type& rhs)` | 任一侧标量自动包装为 `db_expr::value(...)` 并保持左右位置（`-`、`*`、`/`、`%`、`&`、`\|`、`^` 均对称提供） |
| `db_predicate operator==(const db_expr& lhs, const db_expr& rhs)` | `=`（`!=`、`<`、`<=`、`>`、`>=` 同形） |
| `template <db_expr_operand expr_type, db_scalar_operand v_type> db_predicate operator==(const expr_type& lhs, v_type&& rhs)` / `template <db_scalar_operand v_type, db_expr_operand expr_type> db_predicate operator==(v_type&& lhs, const expr_type& rhs)` | 任一侧标量自动绑定值并保持左右顺序（`!=`、`<`、`<=`、`>`、`>=` 均对称提供） |

#### 18.3.7 `db_selection`

`struct db_selection final`：`SELECT` / `RETURNING` 的一个投影项，db_query 与 ORM 共用。裸名选择该列；带名表达式渲染 `expression AS name`；db_query 也接受无名表达式（ORM 投影要求名称）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `column_` | `borrowed_text` | `{}` | 列名或别名 |
| `expression_` | `db_expr` | `{}` | 表达式 |

| 声明 | 说明 |
| --- | --- |
| `db_selection() = default` | 空投影 |
| `db_selection(const char* column)` / `db_selection(std::string_view column)` | 裸列名（借用） |
| `template <typename traits_type, typename allocator_type> db_selection(std::basic_string<char, traits_type, allocator_type>&&) = delete` | 拒绝拥有型字符串右值：`column_` 是借用文本，不能指向临时串 |
| `template <typename traits_type, typename allocator_type> db_selection(const std::basic_string<char, traits_type, allocator_type>&&) = delete` | 同上（`const` 右值） |
| `db_selection(borrowed_text column, db_expr expression)` | `expression AS column` |
| `db_selection(db_expr expression)` | 无名表达式 |
| `static db_selection star(std::string_view table = {})` | 真正的 SQL 通配符（限定名被拥有） |
| `bool is_wildcard() const noexcept` | 是否通配符 |
| `bool has_expression() const noexcept` | 是否带表达式 |
| `db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const` | 导入表达式；无表达式时返回空句柄 |

#### 18.3.8 `db_tuple`

`class db_tuple final`：行值构造器 `(a, b, ...)`，用于多列比较与 `IN`。

| 声明 | 说明 |
| --- | --- |
| `db_tuple(std::span<const db_expr> elements)` / `db_tuple(std::initializer_list<db_expr> elements)` | 构造（复制元素） |
| `operator db_expr() const` | 作为表达式 |
| `db_predicate operator==(const db_tuple& rhs) const` | 行值 `=` |
| `db_predicate operator!=(const db_tuple& rhs) const` | 行值 `<>` |
| `db_predicate operator<(const db_tuple& rhs) const` | 行值 `<` |
| `db_predicate operator<=(const db_tuple& rhs) const` | 行值 `<=` |
| `db_predicate operator>(const db_tuple& rhs) const` | 行值 `>` |
| `db_predicate operator>=(const db_tuple& rhs) const` | 行值 `>=` |
| `db_predicate is_distinct_from(const db_tuple& rhs) const` / `db_predicate is_not_distinct_from(const db_tuple& rhs) const` | 行值 `IS [NOT] DISTINCT FROM` |
| `db_predicate in(argument_list<db_tuple> rows) const` / `db_predicate not_in(argument_list<db_tuple> rows) const` | 行值 `[NOT] IN` |

#### 18.3.9 `db_statement`

`class db_statement final`：`compile()` 的结果，拥有 SQL 与参数文本。

| 声明 | 说明 |
| --- | --- |
| `db_statement(const db_statement&) = delete` | 不可拷贝构造 |
| `db_statement& operator=(const db_statement&) = delete` | 不可拷贝赋值 |
| `db_statement(db_statement&&) noexcept = default` | 移动构造 |
| `db_statement& operator=(db_statement&& other) noexcept` | 移动赋值 |
| `std::string_view sql() const& noexcept RUVIA_LIFETIMEBOUND` | SQL 文本 |
| `std::string_view sql() const&& = delete` | 禁止从临时语句取视图：SQL 视图不得超过语句寿命 |
| `std::string take_sql() && noexcept` | 移出 SQL 文本，源置空 |
| `std::span<const db_value> params() const& noexcept RUVIA_LIFETIMEBOUND` | 参数 |
| `std::span<const db_value> params() const&& = delete` | 禁止从临时语句取视图：参数视图不得超过语句寿命 |
| `std::vector<db_value> take_params() && noexcept` | 移出参数列表，源置空 |
| `bool returns_rows() const noexcept` | 是否返回行集 |

#### 18.3.10 `db_query_clauses` 与 `db_query`

`template <typename derived_type> class db_query_clauses` 与 `class db_query final : public db_query_clauses<db_query>`：同步关系查询 AST。可移植查询/写入子句统一声明于零开销 CRTP 混入基类 `db_query_clauses<derived_type>`（与 [`pg_query`](#api-db-pg-h) 共享）；**包含 MariaDB `db_any_unique_key` 分支的 `on_conflict(const db_conflict_options&)` 仅声明于 `db_query` 本体**。`pg_query` 的 `on_conflict(pg_conflict_options)` 在编译期排除该分支。

下表的链式修改方法均同时提供左值 `& RUVIA_LIFETIMEBOUND`（返回 `derived_type&`）与右值 `&& RUVIA_LIFETIMEBOUND`（返回 `derived_type&&`）双引用限定重载；返回值仍引用原对象，不延长其生命周期。

| 声明 | 说明 |
| --- | --- |
| `db_query()` | 空查询 |
| `db_query(const db_query&) = delete` | 不可隐式拷贝构造；用 `clone()` |
| `db_query& operator=(const db_query&) = delete` | 不可拷贝赋值 |
| `db_query(db_query&&) noexcept` | 移动构造 |
| `db_query& operator=(db_query&&) noexcept` | 移动赋值 |
| `~db_query()` | 析构 |
| `db_query clone() const` | 只复制当前语句可达的节点与子查询 |
| `bool returns_rows() const` | 是否返回行 |
| `bool has_where() const` | 是否有 `WHERE` |
| `bool has_writes() const` | 当前语句及其有效 CTE / 集合操作图是否含写入；不计被替换或失败追加的快照 |
| `bool has_grouping() const` | 是否有分组 |
| `static std::string render_expression(const db_expr& expression, db_driver driver)` | 以内联字面量渲染单个表达式 |
| `db_query& select(argument_list<db_selection> projections) RUVIA_LIFETIMEBOUND` / `template <typename selection_type> db_query& select(selection_type&& projection) RUVIA_LIFETIMEBOUND` | 替换投影（接受列表或单项 `db_selection` 可转换实参） |
| `db_query& add_select(const db_selection& projection) RUVIA_LIFETIMEBOUND` | 追加投影 |
| `db_query& from(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 表来源 |
| `template <typename source_type> db_query& from(const db_query_clauses<source_type>& query, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` / `template <typename source_type> db_query& from(db_query_clauses<source_type>&& query, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` | 子查询来源（复制 / 接管，接受 `db_query` 或 `pg_query`） |
| `db_query& clear_source() RUVIA_LIFETIMEBOUND` | 清除来源 |
| `db_query& join(db_join_type type, std::string_view table, const db_expr& on = {}) RUVIA_LIFETIMEBOUND` | 无别名表连接（`JOIN table [ON on]`） |
| `db_query& join(db_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) RUVIA_LIFETIMEBOUND` | 带别名表连接（`JOIN table AS alias [ON on]`） |
| `db_query& join_using(db_join_type type, std::string_view table, argument_list<std::string_view> using_columns) RUVIA_LIFETIMEBOUND` / `db_query& join_using(db_join_type type, std::string_view table, std::string_view alias, argument_list<std::string_view> using_columns) RUVIA_LIFETIMEBOUND` | `JOIN table [AS alias] USING (...)` |
| `template <typename source_type> db_query& join(db_join_type type, const db_query_clauses<source_type>& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` / `template <typename source_type> db_query& join(db_join_type type, db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` | 子查询连接（参数顺序与 SQL `JOIN (subquery) AS alias [ON on]` 一致） |
| `db_query& where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `and_where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `or_where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `clear_where() RUVIA_LIFETIMEBOUND` | `WHERE` |
| `db_query& group_by(argument_list<db_expr> expressions) RUVIA_LIFETIMEBOUND` / `add_group_by(const db_expr& expression) RUVIA_LIFETIMEBOUND` | `GROUP BY` |
| `db_query& having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `and_having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `or_having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `clear_having() RUVIA_LIFETIMEBOUND` | `HAVING` |
| `db_query& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) RUVIA_LIFETIMEBOUND` | 替换排序 |
| `db_query& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) RUVIA_LIFETIMEBOUND` | 追加排序 |
| `db_query& clear_order() RUVIA_LIFETIMEBOUND` | 清除排序 |
| `db_query& limit(std::optional<query_row_count> count) RUVIA_LIFETIMEBOUND` | `LIMIT`；`std::nullopt` 清除；`query_row_count` 接受非 `bool`/非字符整数并在构造处校验 `0..INT64_MAX`（超界或负数抛 `std::invalid_argument`） |
| `db_query& offset(std::optional<query_row_count> count) RUVIA_LIFETIMEBOUND` | `OFFSET`；`std::nullopt` 清除；同上受 `query_row_count` 范围校验 |
| `db_query& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct) RUVIA_LIFETIMEBOUND` | `DISTINCT`（传入 `db_set_quantifier::all` 清除） |
| `db_query& returning(argument_list<db_selection> expressions) RUVIA_LIFETIMEBOUND` | `RETURNING` |
| `db_query& insert_into(std::string_view table, argument_list<std::string_view> columns = {}, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `INSERT`；已有位置行不能换列表重解释 |
| `db_query& values(argument_list<db_expr> row) RUVIA_LIFETIMEBOUND` | 追加一行 `VALUES` |
| `db_query& insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) RUVIA_LIFETIMEBOUND` | 按列名追加行优先批次，扩展列并集；缺失字段为 `DEFAULT`；`values.size() == columns.size() * row_count`；只支持一行显式全默认行，多行全默认需至少一个具名列；拒绝的批次保持原语义 |
| `template <typename source_type> db_query& insert_from(const db_query_clauses<source_type>& query) RUVIA_LIFETIMEBOUND` / `template <typename source_type> db_query& insert_from(db_query_clauses<source_type>&& query) RUVIA_LIFETIMEBOUND` | `INSERT ... SELECT` |
| `db_query& on_conflict(const db_conflict_options& conflict) & RUVIA_LIFETIMEBOUND` / `&& RUVIA_LIFETIMEBOUND` | 可移植 Upsert（仅属于 `db_query` 本体，不在 `db_query_clauses` 中） |
| `db_query& update(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `UPDATE` |
| `db_query& set(std::string_view column, const db_expr& value) RUVIA_LIFETIMEBOUND` / `db_query& set(const db_assignment& assignment) RUVIA_LIFETIMEBOUND` | 单项赋值 |
| `db_query& set(argument_list<db_assignment> assignments) RUVIA_LIFETIMEBOUND` | 批量赋值；全部准备好才发布，失败保留旧赋值，重复列取最后一个 |
| `db_query& delete_from(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `DELETE` |
| `db_query& lock(const db_lock_options& options) RUVIA_LIFETIMEBOUND` | 行锁子句；完整构造后才替换旧锁 |
| `db_query& clear_lock() RUVIA_LIFETIMEBOUND` | 清除锁 |
| `template <typename source_type> db_query& with(std::string_view name, const db_query_clauses<source_type>& query, const db_cte_options& options = {}) RUVIA_LIFETIMEBOUND` / `template <typename source_type> db_query& with(std::string_view name, db_query_clauses<source_type>&& query, const db_cte_options& options = {}) RUVIA_LIFETIMEBOUND` | CTE；写入 CTE 应留在顶层 |
| `template <typename source_type> db_query& combine(db_set_operation operation, const db_query_clauses<source_type>& query) RUVIA_LIFETIMEBOUND` / `template <typename source_type> db_query& combine(db_set_operation operation, db_query_clauses<source_type>&& query) RUVIA_LIFETIMEBOUND` | `UNION` / `UNION ALL` / `INTERSECT` / `EXCEPT`；含写入 CTE 的集合操作不能作为只读来源 |
| `db_statement compile(db_driver driver, db_parameter_mode mode = db_parameter_mode::bound) const` | 生成目标方言语句；限制见 [18.3.1](#api-db-query-h) |

#### 18.3.11 `class db_values_builder final`

构造 `VALUES` 行集合，用作 Builder `with(name, values)` 的具名 CTE（带列名列表）。

| 声明 | 说明 |
| --- | --- |
| `explicit db_values_builder(argument_list<std::string_view> column_list)` | 复制列名（接受花括号列表、数组、span 或连续容器）；空列表抛 `std::invalid_argument` |
| `db_values_builder& row(argument_list<db_expr> values) & RUVIA_LIFETIMEBOUND` / `db_values_builder&& row(argument_list<db_expr> values) && RUVIA_LIFETIMEBOUND` | 追加一行；宽度与列数不同抛 `std::invalid_argument`；临时链可直接 `take_query()` 或 `take_columns()` |
| `const db_query& query() const& noexcept RUVIA_LIFETIMEBOUND` | 借出 `VALUES` 查询 |
| `const db_query& query() const&& = delete` | 删除：临时对象借出的查询视图会悬垂 |
| `db_query take_query() && noexcept` | 移出 `VALUES` 查询存储（仅右值可调用） |
| `std::span<const std::string> columns() const& noexcept RUVIA_LIFETIMEBOUND` | 借出列名视图 |
| `std::span<const std::string> columns() const&& = delete` | 删除：临时对象借出的列名会悬垂 |
| `std::vector<std::string> take_columns() && noexcept` | 移出列名存储（仅右值可调用） |

<a id="api-db-schema-h"></a>

### 18.4 `"ruvia/db_schema.h"` —— 跨方言 DDL 构建器

源码：[../ruvia-web/include/ruvia/db_schema.h](../ruvia-web/include/ruvia/db_schema.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 18.4.1 定位与使用指引

- **显式、版本化、跨方言**：`db_schema` 仅承载 PostgreSQL 与 MariaDB 共同支持的显式 DDL，不连接数据库，也不同步运行中应用的 schema；每个操作同步消费表达式。`compile(id)` 产出 [`db_migration`](#api-db-migration-h) 列表交给 `db_migrator`。
- **PostgreSQL 专有 DDL 隔离**：枚举、扩展、物化视图、`CONCURRENTLY` 索引、`DEFERRABLE` / `NOT VALID` 约束、`CASCADE` 删除、`UNLOGGED` 表、`ALTER COLUMN TYPE` / `SET NOT NULL`、PL/pgSQL 过程/函数/触发器、表/库选项、显式表锁及 TimescaleDB 扩展全部隔离于 [`"ruvia/db_pg_schema.h"`](#api-db-pg-h)（`pg_schema` / `pg_procedure` / `pg_timescale`）。
- **批次规则**：PostgreSQL 一个批次编译为一条原子 `DO` 语句（单个 `id`）；非事务操作必须是批次唯一操作，否则 `compile` 抛 `std::invalid_argument`。MariaDB DDL 隐式提交，每条生成语句得到稳定编号的 id。`id` 为空抛 `std::invalid_argument`。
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

#### 18.4.2 枚举

| 枚举 | 枚举值 |
| --- | --- |
| `enum class db_referential_action : std::uint8_t` | `no_action`, `restrict`, `cascade`, `set_null`, `set_default` |
| `enum class db_constraint_kind : std::uint8_t` | `primary_key`, `unique`, `foreign_key`, `check` |

#### 18.4.3 定义结构

所有 `borrowed_text` / `std::vector<borrowed_text>` 字段借用文本，在入口同步消费；`db_type_definition` 见 [18.3](#api-db-query-h)，`order_direction` 见 [17.1](#api-entity-storage-h)，`db_generated_type`（`none`、`stored`、`virtual_`）见 [`db_entity.h`](#api-db-entity-h)。

| 结构 | 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- | --- |
| `db_schema_column` | `name_` | `borrowed_text` | `{}` | 列名 |
| | `type_` | `db_type_definition` | `{}` | 类型 |
| | `nullable_` | `bool` | `false` | 可空 |
| | `primary_key_` | `bool` | `false` | 列级主键 |
| | `unique_` | `bool` | `false` | 列级唯一 |
| | `identity_` | `bool` | `false` | 标识自增列（PostgreSQL `BY DEFAULT` / MariaDB `AUTO_INCREMENT`） |
| | `default_value_` | `db_expr` | `{}` | 默认值 |
| | `generated_type_` | `db_generated_type` | `db_generated_type::none` | 生成列种类 |
| | `as_expression_` | `db_expr` | `{}` | 生成列表达式 |
| `db_schema_constraint` | `name_` | `borrowed_text` | `{}` | 约束名 |
| | `kind_` | `db_constraint_kind` | `db_constraint_kind::check` | 种类 |
| | `columns_` | `std::vector<borrowed_text>` | `{}` | 本表列 |
| | `referenced_table_` | `borrowed_text` | `{}` | 外键引用表 |
| | `referenced_columns_` | `std::vector<borrowed_text>` | `{}` | 外键引用列 |
| | `on_delete_` | `db_referential_action` | `db_referential_action::no_action` | `ON DELETE` |
| | `on_update_` | `db_referential_action` | `db_referential_action::no_action` | `ON UPDATE` |
| | `check_` | `db_expr` | `{}` | `CHECK` 表达式 |
| `db_table_definition` | `name_` | `borrowed_text` | `{}` | 表名（必填） |
| | `columns_` | `std::vector<db_schema_column>` | `{}` | 列（必填，名称唯一） |
| | `constraints_` | `std::vector<db_schema_constraint>` | `{}` | 表级约束 |
| | `if_not_exists_` | `bool` | `false` | `IF NOT EXISTS` |
| | `temporary_` | `bool` | `false` | 临时表 |
| `db_index_key` | `column_` | `borrowed_text` | `{}` | 列键 |
| | `order_` | `order_direction` | `order_direction::asc` | 方向 |
| `db_index_definition` | `name_` | `borrowed_text` | `{}` | 索引名 |
| | `table_` | `borrowed_text` | `{}` | 表 |
| | `keys_` | `std::vector<db_index_key>` | `{}` | 键 |
| | `unique_` | `bool` | `false` | 唯一索引 |
| | `if_not_exists_` | `bool` | `false` | `IF NOT EXISTS` |
| `db_schema_options` | `driver_` | `db_driver` | `db_driver::unspecified` | 目标方言 |
| `db_column_default` | `column_` | `borrowed_text` | `{}` | 实体列名 |
| | `value_` | `db_expr` | `{}` | 默认值表达式 |
| `db_column_generated` | `column_` | `borrowed_text` | `{}` | 实体列名 |
| | `expression_` | `db_expr` | `{}` | 生成列表达式 |
| `db_entity_table_options` | `defaults_` | `std::vector<db_column_default>` | `{}` | 追加默认值 |
| | `generated_columns_` | `std::vector<db_column_generated>` | `{}` | 生成列表达式 |
| | `constraints_` | `std::vector<db_schema_constraint>` | `{}` | 额外约束 |
| | `if_not_exists_` | `bool` | `false` | `IF NOT EXISTS` |
| | `temporary_` | `bool` | `false` | 临时表 |
| `db_create_options` | `if_not_exists_` | `bool` | `false` | `IF NOT EXISTS` |
| `db_drop_options` | `if_exists_` | `bool` | `false` | `IF EXISTS` |
| `db_replace_options` | `replace_` | `bool` | `false` | `OR REPLACE` |
| `db_column_rename` | `from_` | `borrowed_text` | `{}` | 原列名 |
| | `to_` | `borrowed_text` | `{}` | 新列名 |

#### 18.4.4 `db_schema_clauses` 与 `db_schema`

`template <typename derived_type> class db_schema_clauses` 与 `class db_schema final : public db_schema_clauses<db_schema>`：跨方言可移植 DDL 批次。通用 DDL 操作（`create_schema`、`create_table(db_table_definition)`、`create_relation_tables<E>()`、`rename_table`、`add_column`、`rename_column`、`set_column_default`、`drop_column_default`、`add_constraint`、`create_index`、`create_view`、`execute`、`compile`）定义于零开销 CRTP 混入基类 `db_schema_clauses<derived_type>` 并与 [`pg_schema`](#api-db-pg-h) 共享；可移植 `create_table<E>(db_entity_table_options)`、接收 `db_drop_options` 的 `drop_*` 以及 `driver()` 定义于 `db_schema` 本体（`pg_schema` 上对应提供支持 `UNLOGGED` / `CASCADE` / `CONCURRENTLY` 的 `pg_*` 重载）。

| 声明 | 说明 |
| --- | --- |
| `explicit db_schema(db_schema_options options)` | 构造 |
| `db_schema(const db_schema&) = delete` / `db_schema& operator=(const db_schema&) = delete` | 不可拷贝 |
| `db_schema(db_schema&&) noexcept = default` / `db_schema& operator=(db_schema&&) = delete` | 可移动构造，不可移动赋值 |
| `void create_schema(std::string_view name, const db_create_options& options = {})` | `CREATE SCHEMA` |
| `void drop_schema(std::string_view name, const db_drop_options& options = {})` | `DROP SCHEMA` |
| `void create_table(const db_table_definition& table)` | `CREATE TABLE` |
| `template <typename entity_type> void create_table(const db_entity_table_options& options = {})` | 由实体生成表（含 `enum_name` 列时须为 PostgreSQL） |
| `template <typename entity_type> void create_relation_tables()` | 为拥有方多对多关系生成关系表 |
| `void drop_table(std::string_view table, const db_drop_options& options = {})` | `DROP TABLE` |
| `void rename_table(std::string_view table, std::string_view new_name)` | 重命名表 |
| `void add_column(std::string_view table, const db_schema_column& column, const db_create_options& options = {})` | 加列 |
| `void drop_column(std::string_view table, std::string_view column, const db_drop_options& options = {})` | 删列 |
| `void rename_column(std::string_view table, const db_column_rename& rename)` | 重命名列（命名字段消除原/新列名传反风险） |
| `void set_column_default(std::string_view table, std::string_view column, const db_expr& expression)` | 设默认值 |
| `void drop_column_default(std::string_view table, std::string_view column)` | 删默认值 |
| `void add_constraint(std::string_view table, const db_schema_constraint& constraint)` | 加约束 |
| `void drop_constraint(std::string_view table, std::string_view name, const db_drop_options& options = {})` | 删约束 |
| `void create_index(const db_index_definition& index)` | 建索引 |
| `void drop_index(std::string_view table, std::string_view name, const db_drop_options& options = {})` | 跨方言删索引（MariaDB 生成 `DROP INDEX name ON table`，PostgreSQL 按 `table` 的可选 schema 前缀限定索引名） |
| `template <typename query_type> void create_view(std::string_view name, const db_query_clauses<query_type>& query, const db_replace_options& options = {})` | 视图（同时接受 `db_query` 与 `pg_query`） |
| `void drop_view(std::string_view name, const db_drop_options& options = {})` | 删视图 |
| `template <typename query_type> void execute(const db_query_clauses<query_type>& query)` | 追加一条无结果命令（接受 `db_query` 或 `pg_query`）；返回行的查询抛 `std::invalid_argument` |
| `std::vector<db_migration> compile(std::string_view id) const` | 生成迁移（批次规则见 [18.4.1](#api-db-schema-h)） |
| `db_driver driver() const noexcept` | 目标方言 |

<a id="api-db-pg-h"></a>

### 18.5 PostgreSQL 专有类型、查询、批量写入、通知订阅、ORM 扩展、DDL、PL/pgSQL 与 TimescaleDB

源码：[db_pg_types.h](../ruvia-web/include/ruvia/db_pg_types.h)、[db_pg_query.h](../ruvia-web/include/ruvia/db_pg_query.h)、[db_pg_listener.h](../ruvia-web/include/ruvia/db_pg_listener.h)、[db_pg_schema.h](../ruvia-web/include/ruvia/db_pg_schema.h)、[db_pg_repository.h](../ruvia-web/include/ruvia/db_pg_repository.h)

编译门槛：`RUVIA_ENABLE_POSTGRESQL`（纯 SQL/DDL 生成无需运行时连接；`pg_executor` / `pg_transaction` / `pg_session` 运行时要求目标池驱动为 `db_driver::postgresql`）。按职责选择公开头：
- `"ruvia/db_pg_types.h"`：纯同步叶子头（`pg_*` 枚举、`pg_cursor_count`、查询/游标/冲突选项结构）；
- `"ruvia/db_pg_query.h"`：`pg_expr`、`pg_field_reference` / `pg_column`、`pg_query`、`pg_executor`、`pg_transaction`、`pg_session` 和 `pg_unnest_batch`；批量列须等长，追加失败不留下半列。日期按 PostgreSQL 标量规则编码，支持 BC 和扩展年份，非法日期抛 `std::invalid_argument`；
- `"ruvia/db_pg_listener.h"`：`pg_listener(loop, config)` 持有池外专用连接。按顺序等待 `connect()`、`listen(channel)`、`receive()`，退订用 `unlisten(channel)` / `unlisten_all()`。任务必须在所属 Worker 上启动，同一时刻只能有一个在途操作；
  - `receive()` 返回的 `pg_notification` 包含 `channel_`、`payload_` 和 `backend_pid_`。任意线程调用 `close()` 或 Worker 停止时，接收返回 `std::nullopt`。
  - 等待通知时取消或超时抛 `db_error`，保留订阅且不消费已排队的通知。传输失败或中断已发送但尚未收完结果的订阅命令会断开连接，须重新连接并订阅。
- `"ruvia/db_pg_schema.h"`：DDL/过程/TimescaleDB 选项结构、`pg_procedure`、`pg_timescale`、`pg_schema`（零 `db_pg_query.h` / `db_executor.h` 依赖）；
- `"ruvia/db_pg_repository.h"`：`pg_query_builder<E>`、`pg_write_query_builder<E>`。

`receive(options)` 返回 `std::optional<pg_notification>`（`channel_`、`payload_`、`backend_pid_`）。关闭或 Worker 停止返回空；取消和过期优先于已排队的通知，不消费它。每次等待读取还受 `read_timeout_` 限制。接收超时或取消抛 `db_error` 并保留订阅；传输故障或已发送、尚未排空的订阅命令中断则断开，须重新连接并订阅。`close()` 幂等，可跨线程调用。析构后先前取得的冷任务不再访问原对象：接收返回空，建连或订阅报告 `backend_error_code::closing`。

#### 18.5.1 定位与编译期方言隔离

- **真编译期隔离**：全部 PostgreSQL 独占能力与跨方言核心（`db_expr` / `db_field_reference` / `db_query` / `db_query_builder` / `db_write_query_builder` / `db_executor` / `db_transaction` / `db_schema`）分离，集中定义于本节四个 PostgreSQL 专有头中，在类型系统层面杜绝 MariaDB 路径误用 PostgreSQL 专有谓词、子句、行锁、物化 CTE、游标或咨询锁。
- **零平行分叉与自由组合**：
  - `pg_expr` 与 `pg_field_reference`（`pg_column(...)`）产出标准 `db_expr` / `db_predicate`，完整保留实体列编译期类型约束（如数组列 `is_std_vector` 检查）；
  - `pg_query` 包装 `db_query`（支持隐式转为 `const db_query&` 或 `take_query()`）并固定编译至 `db_driver::postgresql`；
  - `pg_query_builder<entity_type>` 与 `pg_write_query_builder<entity_type>` 以零拷贝非拥有适配器借用既有 ORM Builder 左值（右值 `= delete`），无需复制第二套 Builder 状态；
  - `pg_executor` 按值持有 `db_executor`（支持 `pg_executor(ruvia::db(c))` 右值直构，构造期校验 `db_driver::postgresql`），`pg_transaction` 接受活跃 `db_transaction&` 左值或事务选项视图，承载 `NOTIFY`、事务级咨询锁与服务端游标；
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

#### 18.5.2 枚举、强类型计数与定义结构

| 枚举 / 强类型 | 取值 / 约束 |
| --- | --- |
| `enum class pg_table_lock_mode : std::uint8_t` | `access_share`, `row_share`, `row_exclusive`, `share_update_exclusive`, `share`, `share_row_exclusive`, `exclusive`, `access_exclusive` |
| `enum class pg_lock_wait : std::uint8_t` | `wait`, `nowait` |
| `enum class pg_drop_behavior : std::uint8_t` | `restrict`, `cascade` |
| `enum class pg_column_nullability : std::uint8_t` | `not_null`, `nullable` |
| `enum class pg_select_into_mode : std::uint8_t` | `lax`, `strict` |
| `enum class pg_jsonb_set_mode : std::uint8_t` | `update_existing_only`, `create_if_missing` |
| `enum class pg_cursor_scroll : std::uint8_t` | `no_scroll`, `scroll` |
| `class pg_cursor_count final` | 派生自 `checked_integer<pg_cursor_count, std::uint32_t, pg_cursor_count_policy>`，默认值 `1`，合法范围 `0..2147483647`（拒绝 `bool`、字符、负数与超界值；继承 `try_from_value`、`is_valid_value`、`value`、`operator==` 与 `operator<=>`，见 [`checked_integer.h`](ruvia-http.md#api-checked-integer-h)） |
| `enum class pg_identity : std::uint8_t` | `none`, `by_default`, `always` |
| `enum class pg_index_method : std::uint8_t` | `btree`, `hash`, `gin`, `gist`, `sp_gist`, `brin` |
| `enum class pg_trigger_timing : std::uint8_t` | `before`, `after`, `instead_of` |
| `enum class pg_trigger_event : std::uint8_t` | `insert`, `update`, `delete_`, `truncate` |
| `enum class pg_function_language : std::uint8_t` | `plpgsql`, `sql` |
| `enum class pg_function_volatility : std::uint8_t` | `volatile_`, `stable`, `immutable` |
| `enum class pg_binary_operator : std::uint8_t` | 含 `db_binary_operator` 全部可移植算子及 PostgreSQL 专属算子：`i_like`, `not_i_like`, `json_get`, `json_get_text`, `json_path`, `json_path_text`, `json_contains`, `json_contained_by`, `json_has_key`, `json_has_any_key`, `json_has_all_keys`, `json_concat`, `json_delete`, `json_delete_path`, `array_contains`, `array_contained_by`, `array_overlap`, `regex`, `regex_insensitive`, `inet_contains`, `inet_contains_or_equal`, `inet_contained_by`, `inet_contained_by_or_equal`, `inet_overlap` |
| `enum class pg_join_type : std::uint8_t` | `inner`, `left`, `right`, `cross`, `full` |
| `enum class pg_row_lock : std::uint8_t` | `update`, `share`, `no_key_update`, `key_share` |
| `enum class pg_materialization : std::uint8_t` | `default_`, `materialized`, `not_materialized` |
| `enum class pg_set_operation : std::uint8_t` | `union_`, `union_all`, `intersect`, `except`, `intersect_all`, `except_all` |
| `enum class pg_window_frame : std::uint8_t` | `rows`, `range`, `groups` |
| `enum class pg_date_part : std::uint8_t` | `year`, `month`, `day`, `hour`, `minute`, `second`, `week`, `quarter`, `epoch`, `dow`, `doy` |

| 结构 | 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- | --- |
| `pg_named_argument` | `name_` | `borrowed_text` | `{}` | 具名函数实参名（`name => value`） |
| | `value_` | `db_expr` | `{}` | 实参表达式 |
| `pg_window_frame_options` | `kind_` | `pg_window_frame` | `pg_window_frame::rows` | 支持 `GROUPS` 的窗口帧种类 |
| | `start_` | `db_window_boundary` | `{db_frame_boundary::unbounded_preceding}` | 帧起点 |
| | `end_` | `db_window_boundary` | `{db_frame_boundary::current_row}` | 帧终点 |
| `pg_window_options` | `partition_by_` | `borrowed_span<db_expr>` | `{}` | `PARTITION BY` |
| | `order_by_` | `borrowed_span<db_order_term>` | `{}` | `ORDER BY` |
| | `frame_` | `std::optional<pg_window_frame_options>` | `{}` | 帧子句 |
| `pg_source_column` | `name_` | `borrowed_text` | `{}` | 表函数返回列名 |
| | `type_` | `db_type_definition` | `{}` | 表函数返回列类型（`RECORD` 返回函数必填） |
| `pg_source_options` | `lateral_` | `bool` | `false` | `LATERAL` 子查询或表函数 |
| | `with_ordinality_` | `bool` | `false` | 表函数 `WITH ORDINALITY` |
| | `columns_` | `borrowed_span<pg_source_column>` | `{}` | 派生表列别名或表函数列定义列表 |
| `pg_cte_options` | `recursive_` | `bool` | `false` | `WITH RECURSIVE` |
| | `materialization_` | `pg_materialization` | `pg_materialization::default_` | `[NOT] MATERIALIZED` |
| | `columns_` | `borrowed_span<borrowed_text>` | `{}` | CTE 列名列表 |
| `pg_lock_options` | `mode_` | `pg_row_lock` | `pg_row_lock::update` | `FOR UPDATE` / `SHARE` / `NO KEY UPDATE` / `KEY SHARE` |
| | `wait_` | `db_row_lock_wait` | `db_row_lock_wait::wait` | 正常等待、`NOWAIT`、`SKIP LOCKED` 三选一 |
| | `tables_` | `borrowed_span<borrowed_text>` | `{}` | `FOR ... OF table_or_alias` 目标列表 |
| `pg_conflict_options` | — | `std::variant<db_do_update, db_do_nothing>` | 必选 | 复用 [18.3](#api-db-query-h) 的冲突目标与动作，编译期排除 `db_any_unique_key` |
| `pg_drop_options` | `if_exists_` | `bool` | `false` | `IF EXISTS` |
| | `behavior_` | `pg_drop_behavior` | `pg_drop_behavior::restrict` | `RESTRICT`（缺省省略）或 `CASCADE` |
| `pg_drop_index_options` | `concurrently_` | `bool` | `false` | `DROP INDEX CONCURRENTLY`（非事务操作，须独占批次） |
| | `if_exists_` | `bool` | `false` | `IF EXISTS` |
| | `behavior_` | `pg_drop_behavior` | `pg_drop_behavior::restrict` | `RESTRICT` 或 `CASCADE` |
| `pg_database_option` | `name_` | `borrowed_text` | `{}` | `ALTER DATABASE ... SET name = value` 参数名 |
| | `value_` | `borrowed_text` | `{}` | 参数值 |
| `pg_variable_definition` | `name_` | `borrowed_text` | `{}` | PL/pgSQL 局部变量名 |
| | `type_` | `db_type_definition` | `{}` | 变量类型 |
| | `default_value_` | `db_expr` | `{}` | 可选初始值表达式 |
| `pg_function_parameter` | `name_` | `borrowed_text` | `{}` | 函数参数名 |
| | `type_` | `db_type_definition` | `{}` | 参数类型 |
| | `default_value_` | `db_expr` | `{}` | 可选默认值表达式 |
| `pg_function_definition` | `name_` | `borrowed_text` | `{}` | 函数名 |
| | `parameters_` | `std::vector<pg_function_parameter>` | `{}` | 参数列表 |
| | `return_type_` | `db_type_definition` | `{}` | 返回类型（未设置且非 `returns_set_` 时生成 `RETURNS void`） |
| | `returns_set_` | `bool` | `false` | `RETURNS SETOF return_type_` |
| | `language_` | `pg_function_language` | `pg_function_language::plpgsql` | `LANGUAGE plpgsql` / `sql` |
| | `volatility_` | `pg_function_volatility` | `pg_function_volatility::volatile_` | `VOLATILE` / `STABLE` / `IMMUTABLE` |
| | `strict_` | `bool` | `false` | `STRICT`（`RETURNS NULL ON NULL INPUT`） |
| | `replace_` | `bool` | `false` | `CREATE OR REPLACE FUNCTION` |
| | `body_` | `borrowed_text` | `{}` | 单参 `create_function(definition)` 使用的原始函数体 |
| `pg_trigger_definition` | `name_` | `borrowed_text` | `{}` | 触发器名 |
| | `table_` | `borrowed_text` | `{}` | 目标表名 |
| | `function_` | `borrowed_text` | `{}` | 触发器函数名 |
| | `timing_` | `pg_trigger_timing` | `pg_trigger_timing::before` | `BEFORE` / `AFTER` / `INSTEAD OF` |
| | `events_` | `std::vector<pg_trigger_event>` | `{}` | 触发事件列表（`insert` / `update` / `delete_` / `truncate`） |
| | `for_each_row_` | `bool` | **`true`** | **非零默认值**：`FOR EACH ROW`（`false` 生成 `FOR EACH STATEMENT`） |
| | `update_columns_` | `std::vector<borrowed_text>` | `{}` | `UPDATE OF col1, ...` 限定列 |
| | `old_table_` | `borrowed_text` | `{}` | `REFERENCING OLD TABLE AS ...` 过渡表名 |
| | `new_table_` | `borrowed_text` | `{}` | `REFERENCING NEW TABLE AS ...` 过渡表名 |
| | `when_` | `db_expr` | `{}` | `WHEN (...)` 触发条件 |
| | `arguments_` | `std::vector<borrowed_text>` | `{}` | 传给触发器函数的字符串字面量实参 |
| `pg_schema_column` | `name_` / `type_` / `nullable_` (`false`) / `primary_key_` (`false`) / `unique_` (`false`) / `default_value_` / `generated_type_` (`none`) / `as_expression_` | 同 `db_schema_column` | 同 [18.4.3](#api-db-schema-h) | 可移植列字段 |
| | `identity_` | `pg_identity` | `pg_identity::none` | `GENERATED {BY DEFAULT \| ALWAYS} AS IDENTITY` |
| `pg_schema_constraint` | `name_` / `kind_` (`check`) / `columns_` / `referenced_table_` / `referenced_columns_` / `on_delete_` (`no_action`) / `on_update_` (`no_action`) / `check_` | 同 `db_schema_constraint` | 同 [18.4.3](#api-db-schema-h) | 可移植约束字段 |
| | `deferrable_` | `bool` | `false` | `DEFERRABLE` |
| | `initially_deferred_` | `bool` | `false` | `INITIALLY DEFERRED` |
| | `not_valid_` | `bool` | `false` | `NOT VALID`（稍后经 `validate_constraint` 校验） |
| `pg_table_definition` | `name_` | `borrowed_text` | `{}` | 表名 |
| | `columns_` | `std::vector<pg_schema_column>` | `{}` | PostgreSQL 列定义列表 |
| | `constraints_` | `std::vector<pg_schema_constraint>` | `{}` | PostgreSQL 表级约束列表 |
| | `if_not_exists_` | `bool` | `false` | `IF NOT EXISTS` |
| | `temporary_` | `bool` | `false` | `TEMPORARY`（不可与 `unlogged_` 同时为 `true`） |
| | `unlogged_` | `bool` | `false` | `UNLOGGED` |
| `pg_entity_table_options` | `defaults_` | `std::vector<db_column_default>` | `{}` | 追加列默认值 |
| | `generated_columns_` | `std::vector<db_column_generated>` | `{}` | 生成列表达式 |
| | `constraints_` | `std::vector<pg_schema_constraint>` | `{}` | 额外 PostgreSQL 约束 |
| | `if_not_exists_` / `temporary_` / `unlogged_` | `bool` | 均 `false` | `IF NOT EXISTS` / `TEMPORARY` / `UNLOGGED` |
| `pg_index_key` | `column_` | `borrowed_text` | `{}` | 列名（与 `expression_` 二选一） |
| | `expression_` | `db_expr` | `{}` | 表达式索引键 |
| | `order_` | `order_direction` | `order_direction::asc` | 排序方向 |
| | `nulls_` | `db_nulls_order` | `db_nulls_order::default_` | `NULLS FIRST` / `LAST` |
| | `operator_class_` | `borrowed_text` | `{}` | PostgreSQL 操作符类（如 `jsonb_path_ops`） |
| `pg_index_definition` | `name_` / `table_` | `borrowed_text` | `{}` | 索引名与目标表名 |
| | `keys_` | `std::vector<pg_index_key>` | `{}` | 索引键列表 |
| | `unique_` / `if_not_exists_` / `concurrently_` | `bool` | 均 `false` | `UNIQUE` / `IF NOT EXISTS` / `CONCURRENTLY`（非事务操作，须独占批次） |
| | `method_` | `pg_index_method` | `pg_index_method::btree` | `USING btree` / `hash` / `gin` / `gist` / `sp_gist` / `brin` |
| | `include_` | `std::vector<borrowed_text>` | `{}` | `INCLUDE (...)` 覆盖列 |
| | `where_` | `db_expr` | `{}` | 部分索引 `WHERE` 谓词 |
| `pg_table_option` | `name_` | `borrowed_text` | `{}` | `ALTER TABLE ... SET (name = value)` 存储参数名 |
| | `value_` | `std::variant<bool, std::int64_t, borrowed_text>` | `false` | 存储参数值 |
| `pg_hypertable_options` | `table_` | `borrowed_text` | `{}` | TimescaleDB 目标表名 |
| | `time_column_` | `borrowed_text` | `{}` | 时间分区列名 |
| | `chunk_interval_` | `db_expr` | `{}` | `chunk_time_interval` 表达式 |
| | `create_default_indexes_` | `bool` | **`true`** | **非零默认值**：`create_default_indexes => TRUE` |
| | `if_not_exists_` | `bool` | `false` | `if_not_exists => TRUE/FALSE` |
| | `migrate_data_` | `bool` | `false` | `migrate_data => TRUE/FALSE` |
| `pg_compression_order` | `column_` | `borrowed_text` | `{}` | `timescaledb.compress_orderby` 列名 |
| | `direction_` | `order_direction` | `order_direction::asc` | 排序方向 |
| | `nulls_` | `db_nulls_order` | `db_nulls_order::default_` | `NULLS FIRST` / `LAST` |
| `pg_compression_options` | `enabled_` | `bool` | **`true`** | **非零默认值**：启用或关闭 `timescaledb.compress` |
| | `segment_by_` | `std::vector<borrowed_text>` | `{}` | `timescaledb.compress_segmentby` 列列表 |
| | `order_by_` | `std::vector<pg_compression_order>` | `{}` | `timescaledb.compress_orderby` 排序列表 |

#### 18.5.3 `pg_expr` 与 `pg_field_reference`（`pg_column`）

`class pg_expr final`（`pg_expr() = delete`，全部为 `[[nodiscard]]` 静态工厂）：

| 声明 | 说明 |
| --- | --- |
| `static db_expr clock_timestamp()` / `static db_expr interval(std::string_view spec)` | `clock_timestamp()` 与 `CAST(spec AS interval)` |
| `static db_expr call(std::string_view function, argument_list<db_expr> args, argument_list<pg_named_argument> named)` | 支持 `name => value` 具名参数的函数调用 |
| `static db_expr binary(const db_expr& lhs, pg_binary_operator op, const db_expr& rhs)` | PostgreSQL 二元运算（含 JSONB / 数组 / 正则 / `inet` 算子） |
| `static db_expr extract(pg_date_part part, const db_expr& operand)` / `static db_expr over(const db_expr& function, const pg_window_options& window)` | 支持 `epoch` / `dow` / `doy` 的 `EXTRACT(part FROM operand)` 与支持 `GROUPS` 帧的窗口调用 |
| `static db_expr array(argument_list<db_expr> elements)` / `static db_expr any(const db_expr& array_value)` / `static db_expr all(const db_expr& array_value)` / `static db_expr subscript(const db_expr& array_value, const db_expr& index)` / `static db_expr subscript(const db_expr& array_value, std::int64_t index)` | `ARRAY[...]`、`ANY(...)`、`ALL(...)`、数组下标；仅由数值绑定或仅由布尔绑定组成的数组保留相应类别，均可含 `NULL`。已有 SQL 类型的元素或显式转换到数组类型（含命名类型和域）时，由 PostgreSQL 定型 |
| `static db_expr at_time_zone(const db_expr& operand, const db_expr& zone)` / `static db_expr at_time_zone(const db_expr& operand, std::string_view zone)` | `AT TIME ZONE` |
| `static db_expr ordered_aggregate(std::string_view function, argument_list<db_expr> args, argument_list<db_order_term> order, db_set_quantifier quantifier = db_set_quantifier::all)` | 带聚合内 `ORDER BY`（及可选 `DISTINCT`）的聚合调用（注意首参 `function` 为函数名 `std::string_view`） |
| `static db_expr filter(const db_expr& aggregate, const db_predicate& predicate)` | `aggregate FILTER (WHERE predicate)`（空 `predicate` 抛 `std::invalid_argument`） |
| `static db_expr within_group(const db_expr& function, argument_list<db_order_term> order)` | 有序集聚合 `function WITHIN GROUP (ORDER BY ...)`（注意首参 `function` 为 `const db_expr&` 调用表达式；`mode` 和 `percentile_disc` 按绑定值类别确定排序输入类型） |
| `static db_expr bool_and(const db_expr& arg)` / `static db_expr bool_or(const db_expr& arg)` | 布尔聚合 `bool_and` / `bool_or` |
| `static db_expr jsonb_build_object(argument_list<db_expr> args)` / `static db_expr jsonb_build_array(argument_list<db_expr> args)` / `static db_expr jsonb_set(const db_expr& target, argument_list<std::string_view> path, const db_expr& new_value, pg_jsonb_set_mode mode = pg_jsonb_set_mode::create_if_missing)` / `static db_expr jsonb_strip_nulls(const db_expr& target)` / `static db_expr jsonb_agg(const db_expr& arg, argument_list<db_order_term> order = {})` | JSONB 构建、修改与聚合函数 |
| `static db_expr json_get(const db_expr& target, std::string_view key \| std::int64_t index)` / `static db_expr json_get_text(const db_expr& target, std::string_view key \| std::int64_t index)` / `static db_expr json_path(const db_expr& target, argument_list<std::string_view> path)` / `static db_expr json_path_text(const db_expr& target, argument_list<std::string_view> path)` / `static db_expr json_delete(const db_expr& target, std::string_view key \| std::int64_t index)` / `static db_expr json_delete_path(const db_expr& target, argument_list<std::string_view> path)` / `static db_expr json_concat(const db_expr& lhs, const db_expr& rhs)` | `->` / `->>` / `#>` / `#>>` / `-` / `#-` / `\|\|` |
| `static db_predicate json_contains(const db_expr& target, std::string_view json_text \| const db_expr& rhs)` / `static db_predicate json_contained_by(const db_expr& target, std::string_view json_text \| const db_expr& rhs)` / `static db_predicate json_has_key(const db_expr& target, std::string_view key)` / `static db_predicate json_has_any_key(const db_expr& target, argument_list<std::string_view> keys)` / `static db_predicate json_has_all_keys(const db_expr& target, argument_list<std::string_view> keys)` / `static db_predicate json_text_equals(const db_expr& target, std::string_view key, std::string_view value)` / `static db_predicate json_path_text_equals(const db_expr& target, argument_list<std::string_view> path, std::string_view value)` | JSONB 包含与键存在性谓词（`@>` / `<@` / `?` / `?\|` / `?&` / `->>` / `#>>`） |
| `static db_predicate array_contains(const db_expr& lhs, const db_expr& rhs)` / `static db_predicate array_contained_by(const db_expr& lhs, const db_expr& rhs)` / `static db_predicate array_overlap(const db_expr& lhs, const db_expr& rhs)` | 数组关系谓词（`@>` / `<@` / `&&`） |
| `static db_predicate ilike(const db_expr& target, std::string_view pattern)` / `static db_predicate not_ilike(const db_expr& target, std::string_view pattern)` / `static db_predicate regex(const db_expr& target, std::string_view pattern)` / `static db_predicate iregex(const db_expr& target, std::string_view pattern)` | `ILIKE` / `NOT ILIKE` / `~` / `~*` |
| `static std::string render(const db_expr& expression)` | 以 PostgreSQL 内联字面量渲染单个表达式 |

PostgreSQL 16 起，可通过 `db_expr::aggregate` 调用 `any_value`、`json_agg_strict`、`jsonb_agg_strict`，以及 `json_object_agg` / `jsonb_object_agg` 的 `_strict`、`_unique` 和 `_unique_strict` 变体。直接绑定的实参按值类别定型，无需手写类型转换。

`abs` 保持直接绑定整数的精确值。`ceil`、`ceiling`、`floor`、`round` 和 `trunc` 对直接传入的整数使用 `NUMERIC`。`round(value, scale)`、`trunc(value, scale)` 的 `value` 和 `log(base, value)` 的两个参数均使用 `NUMERIC` 重载，直接传入浮点实参无需手写转换；单参数 `log(value)` 的重载选择不变。

`mod`、`gcd` 和 `lcm` 的直接绑定整数按其类别定型，另一实参须同为直接绑定的整数或 `NULL`；有列或显式类型转换时，仍由 PostgreSQL 根据该类型选择重载。`gcd` 和 `lcm` 需要 PostgreSQL 13 或更新版本。

`power` 和 `pow` 对两个直接传入的整数使用 `NUMERIC` 重载，绑定和内联模式均不经双精度浮点数；显式类型转换和浮点实参仍按 PostgreSQL 的规则选择重载。

`width_bucket(value, lower, upper, count)` 的值与两个边界均为直接传入的整数时，使用 `NUMERIC` 比较，避免在分桶边界附近因浮点舍入落错桶。阈值数组形式和显式数值类型保持原有语义。

`to_char(value, format)` 按直接绑定数值的类别选择 PostgreSQL 数值重载，格式化大整数时不丢失精度；日期、时间戳和区间仍由表达式的 SQL 类型选择重载。

`generate_series(start, stop [, step])` 在所有实参均为直接绑定的整数时按各自类别定型，支持精确的有符号和无符号大整数。已定型的实参（包括显式转换的步长和时间戳）仍由 PostgreSQL 决定重载。

PostgreSQL 15 起，`regexp_replace` 的起始位置和匹配序号可直接绑定整数；第四个实参为文本时，仍按原有 `flags` 重载处理。

**`template <typename e_type, fixed_string field_name> class pg_field_reference final` 与自由函数 `pg_column`**（编译期要求 `db_entity<e_type>` 且 `field_name` 为有效列名）：

| 声明 | 说明 |
| --- | --- |
| `using entity_type = e_type`<br>`using array_in_value_type = /*数组元素入参类型；非数组列为 void*/` | 所属实体类型，以及数组列谓词元素入参类型（字符串元素映射为 `std::string_view`，字节元素映射为 `byte_view`，其余标量为原值类型） |
| `constexpr pg_field_reference() noexcept = default`<br>`explicit constexpr pg_field_reference(borrowed_text alias) noexcept`<br>`explicit constexpr pg_field_reference(db_field_reference<e_type, field_name> field) noexcept` | 默认构造、指定表别名构造或从可移植 `db_field_reference` 构造 |
| `template <typename e_type, fixed_string field_name> constexpr pg_field_reference<e_type, field_name> pg_column(db_field_reference<e_type, field_name> column) noexcept`<br>`template <typename e_type, fixed_string field_name> constexpr pg_field_reference<e_type, field_name> pg_column(borrowed_text alias = {}) noexcept` | 构造 `pg_field_reference` 的自由工厂函数 |
| `constexpr db_field_reference<e_type, field_name> field() const noexcept` / `static constexpr std::string_view name() noexcept` / `static constexpr std::string_view table_name() noexcept` / `constexpr std::string_view alias() const noexcept` | 取底层可移植列引用、列名、实体表名或当前别名 |
| `constexpr pg_field_reference with_alias(borrowed_text alias) const noexcept` / `db_expr to_expr() const` / `operator db_expr() const` / `constexpr operator db_field_reference<e_type, field_name>() const noexcept` | 替换别名、转为 `db_expr` 及隐式转换 |
| `db_predicate ilike(std::string_view pattern) const` / `not_ilike(std::string_view pattern) const` / `regex(std::string_view pattern) const` / `iregex(std::string_view pattern) const` | 模式匹配谓词（`ILIKE` / `NOT ILIKE` / `~` / `~*`） |
| `db_predicate array_contains(argument_list<array_in_value_type> values) const requires is_array`（另有接受满足 `db_parameter` 元素的连续范围 `range_type&&` 重载）<br>`array_contained_by(...) const requires is_array`<br>`array_overlap(...) const requires is_array` | 数组列谓词（`@>` / `<@` / `&&`）：编译期要求实体列值类型为 `std::vector<T>`（`T` 为支持的一维映射标量，自动携带列选项的数组元素 SQL 类型、长度、精度与小数位） |
| `db_predicate json_contains(std::string_view json_text) const` / `json_contained_by(std::string_view json_text) const` / `json_has_key(std::string_view key) const` / `json_has_any_key(argument_list<std::string_view> \| const ContiguousStringRange& keys) const` / `json_has_all_keys(argument_list<std::string_view> \| const ContiguousStringRange& keys) const` / `json_text_equals(std::string_view key, std::string_view value) const` / `json_path_text_equals(argument_list<std::string_view> path, std::string_view value) const` | JSONB 列包含、键存在性与路径文本相等谓词 |

#### 18.5.4 `pg_query`、`pg_query_builder` 与 `pg_write_query_builder`

**`class pg_query final : public db_query_clauses<pg_query>`**：公有继承 `db_query_clauses<pg_query>` 共享全部可移植子句（见 [18.3.10](#api-db-query-h)），全部链式修改方法均同时提供 `& RUVIA_LIFETIMEBOUND`（返回 `pg_query&`）与 `&& RUVIA_LIFETIMEBOUND`（返回 `pg_query&&`）重载。

| 声明 | 说明 |
| --- | --- |
| `pg_query() = default` / `explicit pg_query(db_query base) noexcept` | 默认空查询或移入既有 `db_query` |
| `pg_query(const pg_query&) = delete` / `operator=(const pg_query&) = delete` / `pg_query(pg_query&&) noexcept = default` / `operator=(pg_query&&) noexcept = default` / `pg_query clone() const` | 只移不拷；显式深拷贝用 `clone()` |
| `const db_query& query() const& noexcept RUVIA_LIFETIMEBOUND` / `operator const db_query&() const& noexcept RUVIA_LIFETIMEBOUND` / `db_query take_query() && noexcept` | 借用、隐式转换（`const&&` 均 `= delete`）或移出底层 `db_query` |
| `from(std::string_view table, std::string_view alias = {}) & / &&`<br>`template <typename source_type> from(const db_query_clauses<source_type>& \| db_query_clauses<source_type>&& query, std::string_view alias, const pg_source_options& options = {}) & / &&`<br>`from_function(const db_expr& function, std::string_view alias, const pg_source_options& options = {}) & / &&` | 表、左值复制/右值接管子查询（支持 `LATERAL`）或表函数（支持 `WITH ORDINALITY` 与返回列类型）来源 |
| `join(pg_join_type type, std::string_view table, const db_expr& on = {}) & / &&`<br>`join(pg_join_type type, std::string_view table, std::string_view alias, const db_expr& on = {}) & / &&`<br>`join_using(pg_join_type type, std::string_view table, [std::string_view alias,] argument_list<std::string_view> using_columns) & / &&`<br>`template <typename source_type> join(pg_join_type type, const db_query_clauses<source_type>& \| db_query_clauses<source_type>&& query, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & / &&`<br>`join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_expr& on = {}, const pg_source_options& options = {}) & / &&` | 支持 `pg_join_type::full`、`LATERAL` 派生表与表函数的连接子句（另经 `using base_type::join` / `join_using` 保留 `db_join_type` 重载） |
| `distinct_on(argument_list<db_expr> expressions) & / &&` | `SELECT DISTINCT ON (...)` |
| `lock(const pg_lock_options& options) & / &&` | 支持 `NO KEY UPDATE` / `KEY SHARE` 与 `FOR ... OF` 的行锁子句 |
| `template <typename source_type> with(std::string_view name, const db_query_clauses<source_type>& \| db_query_clauses<source_type>&& query, const pg_cte_options& options = {}) & / &&` | 支持 `[NOT] MATERIALIZED` 的 CTE（支持左值复制或右值接管） |
| `template <typename source_type> combine(pg_set_operation operation, const db_query_clauses<source_type>& \| db_query_clauses<source_type>&& query) & / &&` | 支持 `INTERSECT ALL` / `EXCEPT ALL` 的集合运算（另保留 `db_set_operation` 重载） |
| `on_conflict(pg_conflict_options conflict) & / &&` | PostgreSQL `INSERT ... ON CONFLICT` |
| `update_from(std::string_view table, std::string_view alias = {}) & / &&`<br>`template <typename source_type> update_from(const db_query_clauses<source_type>& query, std::string_view alias) & / &&` | `UPDATE ... FROM` 表或子查询来源 |
| `delete_using(std::string_view table, std::string_view alias = {}) & / &&`<br>`template <typename source_type> delete_using(const db_query_clauses<source_type>& query, std::string_view alias) & / &&` | `DELETE ... USING` 表或子查询来源 |
| `db_statement compile(db_parameter_mode mode = db_parameter_mode::bound) const` | 固定编译为 `db_driver::postgresql` 语句 |

**`template <typename entity_type, typename executor_type = db_executor> class pg_query_builder final`** —— 借用左值 [`db_query_builder<entity_type, executor_type>`](#api-db-repository-h) 的零拷贝 PostgreSQL 适配器。由 `pg_query_builder(builder)` 推导并保留执行器类型；在 `builder()` 上调用读取、编译等终结动作，只有普通池化 Builder 支持 `stream()`：

| 声明 | 说明 |
| --- | --- |
| `explicit pg_query_builder(db_query_builder<entity_type, executor_type>& builder RUVIA_LIFETIMEBOUND) noexcept`（`db_query_builder<entity_type, executor_type>&&` 与 `const db_query_builder<entity_type, executor_type>&&` 均 `= delete`） | 绑定既有左值 ORM 查询构建器 |
| `db_query_builder<entity_type, executor_type>& builder() const noexcept` | 取回底层 `db_query_builder<entity_type, executor_type>&` 以继续链式添加可移植子句或执行终结动作 |
| `pg_query_builder from_function(const db_expr& function, std::string_view alias = {}, const pg_source_options& options = {}) const` | 将主查询源替换为表函数（`alias` 为空时沿用构建器根别名；要求无关系预加载投影） |
| `pg_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const` | 连接表函数来源 |
| `pg_query_builder distinct_on(argument_list<db_expr> expressions) const` | `DISTINCT ON (...)`（导入并重写实体限定名） |
| `template <typename joined_type> pg_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const`<br>`template <typename joined_type> pg_query_builder join_using(pg_join_type type, std::string_view alias, argument_list<std::string_view> using_columns) const` | 连接另一 `db_entity` 表 |
| `template <typename source, typename source_executor> pg_query_builder join(pg_join_type type, const db_query_builder<source, source_executor>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const`<br>`pg_query_builder join(pg_join_type type, const db_query& \| const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const` | 连接子查询（ORM Builder、`db_query` 或 `pg_query`） |
| `pg_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const`<br>`pg_query_builder join_cte_using(pg_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns) const` | 连接已注册 CTE |
| `pg_query_builder lock(const pg_lock_options& options) const` | 设置 PostgreSQL 行锁 |
| `pg_query_builder with(std::string_view name, const db_query& \| const source_type& source, const pg_cte_options& options = {}) const`<br>`pg_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const` | 注册 CTE（接受 `db_query`、`pg_query`、ORM 读写 Builder 或 [`db_values_builder`](#api-db-query-h)） |
| `template <typename source, typename source_executor> pg_query_builder combine(pg_set_operation operation, const db_query_builder<source, source_executor>& source_value) const` | 执行集合运算（含 `intersect_all` / `except_all`） |

**`template <typename entity_type> class pg_write_query_builder final`** —— 借用左值 [`db_write_query_builder<entity_type>`](#api-db-repository-h) 的零拷贝 PostgreSQL 写入适配器（`returning()` 选择返回字段，`execute()` / `get_many()` / `get_first()` / `compile()` / `query()` 同样调用取回的 `builder()`）：

| 声明 | 说明 |
| --- | --- |
| `explicit pg_write_query_builder(db_write_query_builder<entity_type>& builder RUVIA_LIFETIMEBOUND) noexcept`（`db_write_query_builder<entity_type>&&` 与 `const db_write_query_builder<entity_type>&&` 均 `= delete`） | 绑定既有左值 ORM 写入构建器 |
| `db_write_query_builder<entity_type>& builder() const noexcept` | 取回底层 `db_write_query_builder<entity_type>&` |
| `template <typename source> pg_write_query_builder update_from(std::string_view alias = {}) const`<br>`template <typename source> pg_write_query_builder update_from(const db_query_builder<source>& source_value, std::string_view alias) const`<br>`pg_write_query_builder update_from_cte(std::string_view name, std::string_view alias = {}) const` | `UPDATE ... FROM` 实体表、ORM 子查询或 CTE |
| `template <typename source> pg_write_query_builder delete_using(std::string_view alias = {}) const`<br>`template <typename source> pg_write_query_builder delete_using(const db_query_builder<source>& source_value, std::string_view alias) const`<br>`pg_write_query_builder delete_using_cte(std::string_view name, std::string_view alias = {}) const` | `DELETE ... USING` 实体表、ORM 子查询或 CTE |
| `template <typename joined_type> pg_write_query_builder join(pg_join_type type, std::string_view alias, const db_predicate& on = {}) const`<br>`template <typename source> pg_write_query_builder join(pg_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const`<br>`pg_write_query_builder join(pg_join_type type, const db_query& \| const pg_query& source_value, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const`<br>`pg_write_query_builder join_cte(pg_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {}) const`<br>`pg_write_query_builder join_function(pg_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const pg_source_options& options = {}) const` | 为 `UPDATE ... FROM` 或 `DELETE ... USING` 追加连接源 |
| `pg_write_query_builder on_conflict(pg_conflict_options options) const` | 设置 PostgreSQL `ON CONFLICT` |
| `pg_write_query_builder with(std::string_view name, const db_query& \| const source_type& source, const pg_cte_options& options = {}) const`<br>`pg_write_query_builder with(std::string_view name, const db_values_builder& values, pg_materialization materialization = pg_materialization::default_) const` | 注册 CTE |

#### 18.5.5 `pg_executor`、`pg_transaction`、`pg_session` 与 `pg_unnest_batch`

| 类型与声明 | 说明 |
| --- | --- |
| `explicit pg_executor(db_executor executor)` | 按值接管 `db_executor`（支持 `pg_executor(ruvia::db(c))` 右值直构）；构造期校验目标池为 `db_driver::postgresql`，否则抛 `std::invalid_argument` |
| `const db_executor& executor() const& noexcept RUVIA_LIFETIMEBOUND` / `db_executor take_executor() && noexcept` | 访问或移出底层 `db_executor`（右值 `executor() const&& = delete`） |
| `pg_executor with_options(operation_options options) const` / `pg_executor with_statement_policy(db_statement_policy policy) const` | 返回派生 `pg_executor` 值句柄 |
| `task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) const` | 执行 `pg_notify(channel, payload)` |
| `explicit pg_transaction(db_transaction& transaction)`<br>`explicit pg_transaction(const db_transaction_operations& operations)`<br>（`db_transaction&&`、`const db_transaction&&` 均 `= delete`） | 从事务左值或选项视图（含临时视图）复制选项并弱引用原状态；构造期校验驱动为 `db_driver::postgresql`（否则抛 `std::invalid_argument`） |
| 拷贝构造、移动构造；不可赋值 | 不阻止底层事务移动或析构；事务结束后发起操作抛 `std::logic_error` |
| `pg_transaction with_options(operation_options options) const` / `pg_transaction with_statement_policy(db_statement_policy policy) const` | 返回携带收紧选项或语句策略的派生 `pg_transaction` 借用视图 |
| `task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) const` | 在当前事务连接上发送提交通知 |
| `task<void> advisory_lock(std::int64_t key, operation_options options = {}) const`<br>`task<void> advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const`<br>`task<void> advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const` | 事务级阻塞咨询锁 `pg_advisory_xact_lock`（字符串键经确定性 64 位哈希映射） |
| `task<bool> try_advisory_lock(std::int64_t key, operation_options options = {}) const`<br>`task<bool> try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) const`<br>`task<bool> try_advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) const` | 事务级非阻塞咨询锁 `pg_try_advisory_xact_lock` |
| `task<void> declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params = {}, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const`（`std::initializer_list<db_value>` 重载 `= delete`）<br>`task<void> declare_cursor(std::string_view name, const db_query& \| const pg_query& query, pg_cursor_scroll scroll = pg_cursor_scroll::no_scroll, operation_options options = {}) const` | 声明事务内服务端游标；`db_query` / `pg_query` 重载在返回冷任务前同步编译并校验 `returns_rows()`，非返回行语句立即抛 `std::invalid_argument` |
| `task<db_rows> fetch_cursor(std::string_view name, pg_cursor_count count = pg_cursor_count{1}, operation_options options = {}) const`<br>`task<void> close_cursor(std::string_view name, operation_options options = {}) const` | 拉取 `FETCH FORWARD count`（`count` 限定在 `0..2147483647`）与关闭游标 |
| `explicit pg_session(db_session& session)` / `explicit pg_session(const db_session_operations& operations)`（右值 `db_session&&` `= delete`）<br>`with_options(...)` / `with_statement_policy(...)` / `notify(...)` / `advisory_lock(...)` / `try_advisory_lock(...)` / `advisory_unlock(...)` / `advisory_unlock_all(...)` | 独占非事务会话上的 PostgreSQL 扩展（会话级咨询锁 `pg_advisory_lock` / `pg_try_advisory_lock` / `pg_advisory_unlock` / `pg_advisory_unlock_all` 与 `NOTIFY`）；构造期校验驱动为 `postgresql` |

**`struct pg_unnest_conflict_options final`、`struct pg_unnest_insert_options final` 与 `class pg_unnest_batch final`** —— 面向高吞吐批量插入/Upsert 的类型化列式 `UNNEST` 构建器（将每列编码为单个 PostgreSQL 数组参数 `$1::type[], ...`，避免 $N \times M$ 参数爆炸）：

| 类型与声明 | 说明 |
| --- | --- |
| `struct pg_unnest_conflict_options final` | `target_columns_`（`std::vector<std::string>`，`ON CONFLICT ("c1", ...)`）、`constraint_name_`（`std::string`，`ON CONFLICT ON CONSTRAINT "name"`）、`do_nothing_`（`bool`，默认 `false`）、`update_columns_`（`std::vector<std::string>`，非 `do_nothing_` 且为空时默认更新所有不在 `target_columns_` 中的批次列） |
| `struct pg_unnest_insert_options final` | `on_conflict_`（`std::optional<pg_unnest_conflict_options>`）、`returning_all_`（`bool`，默认 `false`）、`returning_columns_`（`std::vector<std::string>`） |
| `pg_unnest_batch& add_column(std::string_view column_name, std::string_view pg_type, std::span<const db_value> values) & RUVIA_LIFETIMEBOUND`<br>`template <typename t_type> pg_unnest_batch& add_column(std::string_view column_name, std::string_view pg_type, std::span<const t_type> values) & RUVIA_LIFETIMEBOUND` | 追加一列长度 $N$ 的数据（所有列须为相同的非零行数，追加失败不留下半列）；`pg_type` 为 PostgreSQL 元素标量类型名（如 `"bigint"`、`"text"`、`"timestamptz"`、`"uuid"`） |
| `row_count()` / `column_count()` / `empty()` | 查询当前行数与列数 |
| `std::string unnest_sql(std::size_t first_param = 1) const` | 渲染 `unnest($<first>::<type>[], ...) AS t("col1", "col2", ...)` |
| `std::string insert_into_sql(std::string_view table, const pg_unnest_insert_options& options = {}) const` | 使用强类型 `pg_unnest_insert_options` / `pg_unnest_conflict_options` 渲染 `INSERT INTO <table> ("col1", ...) SELECT "col1", ... FROM unnest(...) AS t(...) [ON CONFLICT ...] [RETURNING ...]` |
| `std::span<const db_value> params() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`） | 按列顺序返回对应的数组文本参数列表，直接传给 `db.query` / `db.execute` |

#### 18.5.6 `pg_procedure`、`pg_timescale` 与 `pg_schema`

**`class pg_procedure final`** —— 结构化 PL/pgSQL 过程体构建器：

| 声明 | 说明 |
| --- | --- |
| `pg_procedure() noexcept` / `pg_procedure(pg_procedure&&) noexcept = default`<br>`pg_procedure(const pg_procedure&) = delete` / `operator=(const pg_procedure&) = delete` / `operator=(pg_procedure&&) = delete` | 默认构造与移动构造；不可拷贝，不可赋值 |
| `void declare_variable(const pg_variable_definition& variable)` / `void declare_row(std::string_view name, std::string_view table)` / `void declare_record(std::string_view name)` | 声明标量变量、`table%ROWTYPE` 行变量或 `RECORD` 变量（重名抛 `std::invalid_argument`） |
| `void assign(std::string_view target, const db_expr& value)` | `target := value;` |
| `void select_into(const db_query& \| const pg_query& query, argument_list<std::string_view> targets, pg_select_into_mode mode = pg_select_into_mode::lax)` | `SELECT ... INTO [STRICT] targets ...;` |
| `void execute(const db_query& \| const pg_query& query)` / `void perform(const db_expr& expression)` / `void apply(const pg_schema& schema)` | 追加 DML 语句、`PERFORM expression;` 或内联整个事务型 `pg_schema` 的 DDL 语句（`apply` 失败时保持原正文不变） |
| `void begin_if(const db_expr& condition)` / `void else_if(const db_expr& condition)` / `void otherwise()` / `void end_if()` | `IF ... THEN` / `ELSIF ... THEN` / `ELSE` / `END IF;` |
| `void begin_block()` / `void catch_sql_state(std::string_view state)` / `void end_block()` | 嵌套 `BEGIN ... EXCEPTION WHEN SQLSTATE '...' THEN ... END;` |
| `void begin_for_query(std::string_view target, const db_query& \| const pg_query& query)` / `void begin_foreach(std::string_view target, const db_expr& array, unsigned slice = 0)` / `void end_loop()` | 查询游标 `FOR target IN query LOOP`、数组 `FOREACH target [SLICE slice] IN ARRAY array LOOP` 与 `END LOOP;` |
| `void execute_dynamic(const db_expr& command, argument_list<db_expr> using_args = {})` | `EXECUTE command [USING ...];` |
| `void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, pg_lock_wait wait = pg_lock_wait::wait)` | `LOCK TABLE table IN mode MODE [NOWAIT];` |
| `void return_value(const db_expr& expression = {})` / `void raise_exception(std::string_view message, std::string_view sql_state = "P0001")` | `RETURN [expression];` 与 `RAISE EXCEPTION USING MESSAGE = ..., ERRCODE = ...;` |
| `[[nodiscard]] std::string body() const` | 生成完整 `DECLARE ... BEGIN ... END` 块文本（存在未闭合控制块时抛 `std::invalid_argument`） |

**`class pg_timescale final`** —— 组合在左值 `pg_schema` 上的 TimescaleDB 扩展视图：

| 声明 | 说明 |
| --- | --- |
| `explicit pg_timescale(pg_schema& schema RUVIA_LIFETIMEBOUND) noexcept`（`pg_schema&&` 与 `const pg_schema&&` 均 `= delete`） | 借用宿主左值 `pg_schema`（通常经 `schema.timescale()` 获取） |
| `void create_hypertable(const pg_hypertable_options& options)` / `void set_chunk_time_interval(std::string_view table, const db_expr& interval)` | `create_hypertable(...)` 与 `set_chunk_time_interval(...)` |
| `void set_compression(std::string_view table, const pg_compression_options& options)` | `ALTER TABLE ... SET (timescaledb.compress ...)` |
| `void add_compression_policy(std::string_view table, const db_expr& after, const db_create_options& options = {})` / `void remove_compression_policy(std::string_view table, const db_drop_options& options = {})` | 添加或移除压缩策略 |
| `void add_retention_policy(std::string_view table, const db_expr& after, const db_create_options& options = {})` / `void remove_retention_policy(std::string_view table, const db_drop_options& options = {})` | 添加或移除数据保留策略 |

**`class pg_schema final : public db_schema_clauses<pg_schema>`** —— PostgreSQL DDL 批次构建器（公有继承 `db_schema_clauses<pg_schema>` 共享 `create_schema`、`create_relation_tables<E>()`、`rename_table`、`rename_column`、`set_column_default`、`drop_column_default`、`create_view`、`execute`、`compile`，并经 `using` 同时保留可移植 `create_table`、`add_column`、`add_constraint`、`create_index` 重载）：

| 声明 | 说明 |
| --- | --- |
| `pg_schema()` / `pg_schema(pg_schema&&) noexcept = default`<br>`pg_schema(const pg_schema&) = delete` / `operator=(const pg_schema&) = delete` / `operator=(pg_schema&&) = delete` | 默认构造（固定绑定 `db_driver::postgresql`）与移动构造；不可拷贝，不可赋值 |
| `const db_schema& schema() const& noexcept RUVIA_LIFETIMEBOUND`（`const&& = delete`） | 只读借用底层 `db_schema` |
| `pg_timescale timescale() & noexcept RUVIA_LIFETIMEBOUND` | 取得绑定当前构建器的 `pg_timescale` 视图（仅左值可调用） |
| `void create_table(const pg_table_definition& table)` / `template <typename entity_type> void create_table(const pg_entity_table_options& options = {})` | PostgreSQL 表定义或实体建表（另保留 `db_table_definition` 重载） |
| `void add_column(std::string_view table, const pg_schema_column& column, const db_create_options& options = {})` / `void alter_column_type(std::string_view table, std::string_view column, const db_type_definition& type, const db_expr& using_value = {})` / `void set_column_nullable(std::string_view table, std::string_view column, pg_column_nullability nullability)` | 加列（另保留 `db_schema_column` 重载）、改列类型（可选 `USING`）与切换 `SET`/`DROP NOT NULL` |
| `void add_constraint(std::string_view table, const pg_schema_constraint& constraint)` / `void validate_constraint(std::string_view table, std::string_view name)` | 加 PostgreSQL 约束（另保留 `db_schema_constraint` 重载）与 `VALIDATE CONSTRAINT` |
| `void create_index(const pg_index_definition& index)` / `void drop_index(std::string_view name, const pg_drop_index_options& options = {})` | 建索引（另保留 `db_index_definition` 重载；`concurrently_ = true` 须独占批次）与删索引 |
| `void drop_schema(std::string_view name, const pg_drop_options& options = {})`<br>`void drop_table(std::string_view table, const pg_drop_options& options = {})`<br>`void drop_column(std::string_view table, std::string_view column, const pg_drop_options& options = {})`<br>`void drop_constraint(std::string_view table, std::string_view name, const pg_drop_options& options = {})`<br>`void drop_view(std::string_view name, const pg_drop_options& options = {})` | 支持 `pg_drop_behavior::cascade` 的删除操作 |
| `void create_enum(std::string_view name, argument_list<std::string_view> values)` / `void add_enum_value(std::string_view name, std::string_view value, const db_create_options& options = {})` / `void drop_enum(std::string_view name, const pg_drop_options& options = {})` | PostgreSQL 枚举类型管理 |
| `void create_extension(std::string_view name, const db_create_options& options = {})` | `CREATE EXTENSION [IF NOT EXISTS]` |
| `void create_materialized_view(std::string_view name, const db_query& \| const pg_query& query)` / `void drop_materialized_view(std::string_view name, const pg_drop_options& options = {})` | 物化视图创建与删除 |
| `void perform(const db_expr& expression)` / `void run(const pg_procedure& procedure)` | 在迁移 `DO` 块中执行 `PERFORM` 或自定义 `pg_procedure` |
| `void create_trigger_function(std::string_view name, const pg_procedure& procedure, const db_replace_options& options = {})` / `void drop_trigger_function(std::string_view name, const pg_drop_options& options = {})` | `RETURNS trigger` 触发器函数创建与无参删除 |
| `void create_trigger(const pg_trigger_definition& trigger)` / `void drop_trigger(std::string_view table, std::string_view name, const pg_drop_options& options = {})` | 表触发器创建与 `DROP TRIGGER ... ON table` 删除 |
| `void create_function(const pg_function_definition& function)`<br>`void create_function(const pg_function_definition& function, const pg_procedure& body)`<br>`void create_function(const pg_function_definition& function, const db_query& sql_body)`<br>`void create_function(const pg_function_definition& function, const pg_query& sql_body)`<br>`void drop_function(std::string_view name, argument_list<db_type_definition> parameter_types = {}, const pg_drop_options& options = {})` | 全部 4 个函数创建重载（原始 `function.body_`、结构化 `pg_procedure`、`db_query` 或 `pg_query` SQL 体）与按参数类型签名删函数 |
| `void lock_table(std::string_view table, pg_table_lock_mode mode = pg_table_lock_mode::access_exclusive, pg_lock_wait wait = pg_lock_wait::wait)` / `void set_table_options(std::string_view table, argument_list<pg_table_option> options)` / `void set_database_option(std::string_view database, const pg_database_option& option)` | 显式表锁、表存储参数与数据库级会话参数（`ALTER DATABASE` 为非事务操作，须独占批次） |

<a id="api-db-config-h"></a>

### 18.6 `"ruvia/db_config.h"` —— 数据库与查询缓存配置叶子头

源码：[../ruvia-web/include/ruvia/db_config.h](../ruvia-web/include/ruvia/db_config.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（[`"ruvia/db_executor.h"`](#api-db-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器）。

**枚举**

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class db_driver : std::uint8_t` | `unspecified`, `mariadb`, `postgresql` | 驱动 / SQL 方言；`unspecified` 用于“按占位符推断”与未指定配置 |
| `enum class db_transaction_isolation : std::uint8_t` | `default_`, `read_uncommitted`, `read_committed`, `repeatable_read`, `serializable` | 事务隔离级别；`default_` 沿用服务端默认 |
| `enum class db_transaction_access_mode : std::uint8_t` | `default_`, `read_write`, `read_only` | 事务读写模式 |
| `enum class db_statement_policy : std::uint8_t` | `cached`, `unnamed_one_shot` | 预处理语句策略：`cached` 维护连接级有界命名语句缓存；`unnamed_one_shot` 走匿名/即时关闭语句，适合高基数动态 SQL |

**`struct db_transaction_options final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `isolation_` | `db_transaction_isolation` | `db_transaction_isolation::default_` | 隔离级别 |
| `access_mode_` | `db_transaction_access_mode` | `db_transaction_access_mode::default_` | 读写模式 |
| `max_retries_` | `std::uint32_t` | `0` | 遇到 `is_retryable_db_error`（`serialization_failure` / `deadlock_detected`）时的最大自动重试次数；`0` 不重试 |
| `retry_base_delay_` | `timeout_duration` | `std::chrono::milliseconds(5)` | Full-Jitter 指数退避基数；必须为正（否则 `in_transaction` 在返回冷任务前同步抛 `std::invalid_argument`） |
| `retry_max_delay_` | `timeout_duration` | `std::chrono::milliseconds(200)` | Full-Jitter 指数退避上限；须 `>= retry_base_delay_` |

**`struct db_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `driver_` | `db_driver` | `db_driver::unspecified` | 必须选定 `mariadb` 或 `postgresql` |
| `host_` | `std::string` | `"127.0.0.1"` | 主机名或不带方括号的地址；端口放在 `port_` |
| `port_` | `std::optional<port_number>` | `{}` | 缺省取驱动标准端口 3306 / 5432；显式值先检查再窄化且必须非零。无 `tcp_` 策略（驱动库自行建 socket）。`port_number` 见 [`ip_address.h`](ruvia-http.md#api-ip-address-h) |
| `username_` | `std::string` | 空 | 登录用户 |
| `password_` | `std::string` | 空 | 登录密码 |
| `tls_` | `client_tls_config` | `{}` | 出站 TLS 配置，见 [`client_transport_config.h`](#api-client-transport-config-h)；PostgreSQL 与 MariaDB 支持内存 PEM、加密私钥及 `server_name_` / 主机名校验，拒绝 `insecure_skip_verify` |
| `database_` | `std::string` | 空 | 数据库名 |
| `pool_size_per_worker_` | [`positive_size`](ruvia-http.md#api-checked-integer-h) | `1` | 启动时打开；强类型保证 `>= 1`（传入 `0` 抛 `std::invalid_argument`） |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 建连期限；`std::nullopt` 关闭。整数 chrono 输入向上取整为毫秒并在窄化前饱和（以下各超时同）。`timeout_duration` 见 [`timeout_duration.h`](ruvia-core.md#api-timeout-duration-h) |
| `read_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可读等待上限（毫秒精度，含独占事务与流），两种驱动均适用 |
| `write_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可写等待上限 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 单条语句期限 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(2)` | 等待池中空闲连接的期限 |
| `transaction_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(60)` | 单次连接租约（事务 / 流）的整体截止期，语义见 [18.1.1](#api-db-executor-h)；`db_migrator` 对事务型迁移同样适用 |
| `statement_policy_` | `db_statement_policy` | `db_statement_policy::cached` | 连接池默认预处理语句策略；可由 `with_statement_policy(policy)` 覆盖，`db_pipeline` 还可按命令覆盖 |

**`struct db_cache_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `duration_` | `timeout_duration` | `std::chrono::seconds(1)` | 默认缓存时长（必须为正） |
| `ignore_errors_` | `bool` | `false` | 缓存读写错误是否被忽略（取消/关闭与分配失败始终传播） |
| `key_prefix_` | `std::string` | `"ruvia:query-result-cache"` | 键命名空间前缀；缓存层内部以 `(key_prefix_, config.driver_, config.database_)` 的 SHA-256 摘要派生实际存储前缀（`db_cache_prefix`），即使多个不同驱动或数据库共享默认前缀也天然隔离；同一驱动与数据库名下多实例共享同一存储时仍应区分 `key_prefix_` |

**`struct db_query_cache_registration final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `backend_` | `db_query_cache_backend` | `"default"` | Redis 别名，或内存 / 自定义存储指针 |
| `policy_` | `db_cache_config` | `{}` | 缓存策略 |

`db_query_cache_backend` 是 `std::variant<std::string, std::shared_ptr<db_query_cache_store>>`。字符串必须为非空 Redis 别名；`compile()` 发现该别名未注册就抛 `std::invalid_argument`，不会等到 Worker 建连。借入客户端不能满足此依赖。传入非空[内存或自定义存储](#api-db-query-cache-store-h)则不依赖 Redis。空指针不会回退到默认别名，注册时抛 `std::invalid_argument`。

**`struct db_cache_options final`**（`db_executor::with_cache` 的输入选项）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `id_` | `borrowed_text` | `{}` | 空时按 SQL 与参数派生键；非空时按 id 存储，`remove(id)` 可整体失效。`borrowed_text` 见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h) |
| `duration_` | `std::optional<timeout_duration>` | `{}` | 空取 `db_cache_config::duration_`；显式值必须为正 |
| `tags_` | `borrowed_span<std::string_view>` | `{}` | 额外失效标签（借用切片，拒绝右值临时容器；与 SQL 自动提取的读表标签合并，供 `invalidate_tags()` 与代际 CAS 校验） |

**`struct db_registration_config final`**（传给 `host.install(ruvia::use_db(config))`）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | 连接池别名 |
| `config_` | `db_config` | `{}` | 连接池与驱动配置 |
| `query_cache_` | `std::optional<db_query_cache_registration>` | `{}` | 查询结果缓存注册；未启用 Redis 时，开启此项必须在 `backend_` 中提供内存或自定义存储 |

<a id="api-db-query-cache-store-h"></a>

### 18.7 `"ruvia/db_query_cache_store.h"` —— 可插拔数据库查询缓存存储

源码：[../ruvia-web/include/ruvia/db_query_cache_store.h](../ruvia-web/include/ruvia/db_query_cache_store.h)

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

独立客户端可用 `ruvia::db_client client(loop, config, store, policy);`。`db.with_cache(...)` 的普通查询、查询加计数与 ORM 仓储共用相同的读取规则：调用仍返回冷任务，启动后命中内存时同步校验快照，不创建额外的缓存协程。返回的 `db_rows` 共享缓存帧中的文本和二进制数据，淘汰或失效不影响已取得的结果；列信息、单元格描述和 ORM 的拥有型字段仍按需解码。

**`struct db_memory_query_cache_options final`**：四个字段均为 [`positive_size`](ruvia-http.md#api-checked-integer-h)，非正数抛 `std::invalid_argument`。

| 字段 | 默认值 | 说明 |
| --- | --- | --- |
| `capacity_` | `4096` | 实例可保留的最大条目数，均分至各分片，余数分摊给前面的分片 |
| `shard_count_` | `16` | 实际分片数不超过 `capacity_`；各片独立按最近最少使用（LRU）淘汰，热点分片可能先满 |
| `max_entry_bytes_` | `1048576` | 单条编码结果的字节上限（含标签和行元数据）。超过时 `compare_and_set` 返回 `false`，不覆盖已有值 |
| `max_generation_keys_` | `65536` | 代际映射表的有界键数上限。当新增代际键超出该上限时，将 `floor_epoch_` 整体推进至当前峰值 `+ 1` 并清空代际映射表，在保持单调性的同时使所有旧缓存条目与在途 CAS 失效，杜绝高基数标签/id 导致内存无限增长 |

内存条目使用单调时钟，读取不续期，到期即未命中并惰性回收；非正 TTL 抛 `std::invalid_argument`。容量不含外部仍持有的快照或行集。常规代际计数不参与 LRU 淘汰，也不被 `clear_prefix` 删除，以免迟到的回填重新匹配旧代数；超出 `max_generation_keys_` 时经上述纪元推进机制安全回收。

**`struct db_cache_snapshot final`**：`value_` 为 `std::shared_ptr<const std::string>`，指向不可变的原始字节；未命中或只查代数时为空指针。`generations_` 为 `std::vector<std::uint64_t>`，与请求代际键一一对应（含重复键，缺席为当前纪元基线）。条目和代数取自同一个原子快照，原始字节的依赖代数仍须与当前值比较。

**`struct db_cache_generation_expectation final`**（传递给 `compare_and_set` 的单条代际期望）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `generation_key_` | `std::string` | `{}` | 拥有型代际键名（由缓存层按前缀与表/标签名派生） |
| `expected_generation_` | `std::uint64_t` | `0` | 期望当前代际号（缺席视为 `0`） |

`class db_query_cache_store`：数据库查询结果缓存的可插拔存储抽象基类（不可拷贝、不可移动）。同步 `get_shared` 以 `std::string_view` / `std::span` 零拷贝借用查询参数；所有异步虚方法统一按值接收拥有型 `std::string` 与 `std::vector`，自定义存储可直接实现为惰性 `co_await` 协程而不会产生悬垂视图。所有缓存写入统一经 `compare_and_set` 完成（不提供无条件覆写的 `set(...)` 入口，根除竞态脏写）。取消、关闭和分配失败始终传播；查询时其他存储错误遵循 `db_cache_config::ignore_errors_`。

同步 `get_shared` 和异步 `get` 使用同一个 `db_cache_snapshot` 契约。两者均可传 `key = std::nullopt` 只读取代际。查询仅在 `get_shared` 返回 `std::nullopt`（不支持同步读取）时调用 `get`，未命中或条目过期不会触发二次读取。回填时用本次快照的代际执行 CAS；拿不到有效代际时不回填。内置 Redis 存储用一次 `MGET` 读取条目和所有代际，写入前按包含代际的完整回复估算 `max_reply_bytes_`。

| 声明 | 说明 |
| --- | --- |
| `virtual ~db_query_cache_store() = default` | 虚析构（拷贝/移动构造与赋值均 `= delete`，默认构造为 `protected`） |
| `virtual std::optional<db_cache_snapshot> get_shared(std::optional<std::string_view> key, std::span<const std::string_view> generation_keys = {}) const` | 同步快照，不进行远程 I/O；默认返回 `std::nullopt`。支持的存储在未命中时仍返回包含代际的快照 |
| `virtual task<db_cache_snapshot> get(std::optional<std::string> key, std::vector<std::string> generation_keys = {}, operation_options options = {}) = 0` | 任务启动时读取快照；未命中时 `value_` 为空指针，代际仍有效 |
| `virtual task<void> remove(std::string key, operation_options options = {}) = 0` | 删除指定缓存键 |
| `virtual task<void> clear_prefix(std::string prefix, operation_options options = {}) = 0` | 删除所有以 `prefix` 开头的缓存条目 |
| `virtual bool accepts_entry_size(std::size_t size, std::size_t generation_count = 0) const noexcept = 0` | 判断存储能否安全写入并连同 `generation_count` 个代际读回 `size` 字节条目，返回 `false` 时跳过写入但不使查询失败 |
| `virtual task<bool> compare_and_set(std::string key, std::string value, std::chrono::milliseconds ttl, std::vector<db_cache_generation_expectation> expected_generations, operation_options options = {}) = 0` | 唯一的缓存写入虚方法：仅当全部 `expected_generations` 与存储当前代际号一致时原子写入；失配返回 `false` |
| `virtual task<void> advance_generations(std::vector<std::string> generation_keys, operation_options options = {}) = 0` | 原子递增 `generation_keys` 对应的代际计数 |
| `std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis, std::chrono::milliseconds generation_ttl = std::chrono::hours(24))` | 仅 `RUVIA_ENABLE_REDIS`：创建内置 Redis 查询缓存存储，借用所属 Worker 上的 `redis`。`advance_generations` 在递增每个 Redis 代际键的同时执行 `PEXPIRE` 设置 `generation_ttl`（默认 24 小时，传入非正值抛 `std::invalid_argument`），防止过期标签的代际键永久滞留 Redis |

---

<a id="db-orm"></a>

## 19. 关系型 ORM

使用统一的声明式模型宏 `RUVIA_MODEL`（附带模型级 `RUVIA_DB_TABLE("table")` 与关系选项、字段级 SQL 选项）声明 SQL 实体、关系与投影，用自由函数 `db_column<E, "name">()` / `db_relation<E, "path">()` 构造类型安全的条件、排序、赋值与预加载路径，再经 `db_repository<entity_type>` 与读写 Builder 执行。本章四个头均仅在 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 开启时安装可用（`ruvia::web` 随之 `PUBLIC` 定义 `RUVIA_ENABLE_DATABASE`）。连接、执行器、事务与 `db_statement_runner` 见 [SQL 执行 API](#api-db-executor-h)，表达式与 SQL AST 见 [`"ruvia/db_query.h"`](#api-db-query-h)，DDL 生成见 [`"ruvia/db_schema.h"`](#api-db-schema-h)。

示例：[../examples/sql_orm.cpp](../examples/sql_orm.cpp)。

<a id="api-db-entity-h"></a>

### 19.1 `"ruvia/db_entity.h"` —— 统一 `RUVIA_MODEL` SQL 实体、关系、投影与字段引用

源码：[../ruvia-web/include/ruvia/db_entity.h](../ruvia-web/include/ruvia/db_entity.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 19.1.1 定位要点

- **单一 `RUVIA_MODEL` 统一模型体系**：SQL 实体与 SQL 投影不再拥有独立宏或独立基类，全部直接由 [`RUVIA_MODEL`](#api-model-schema-h)（`model_base`）声明。带 `RUVIA_DB_TABLE("table")` 且所有字段满足 SQL 列契约的 `RUVIA_MODEL` 满足 `db_entity<E>`；任意全部字段满足 SQL 列契约的 `RUVIA_MODEL` 满足 `db_projection<P>`。同一类型可直接用于 HTTP JSON/Form 序列化、跨模型投影/补丁（[`"ruvia/model_json.h"`](#api-model-json-h)）与 SQL ORM，无需维护平行 DTO。
- **字段状态与统一谓词 `is_present`**：所有列继承 `model_base` 的三态语义（未出现 / `null` / 有值）与字段级脏位图追踪：用 `is_present<"f">()` 判断是否被水合或显式赋值（含显式 `null`），用 `is_null<"f">()` / `has_value<"f">()` / `try_get<"f">()` / `get_or<"f">(fallback)` 读取；关系通过 `model_base` 模型级扩展槽挂载，共享同一套 `get<"rel">()` / `try_get<"rel">()` / `is_present<"rel">()` / `is_null<"rel">()` / `has_value<"rel">()` / `take<"rel">()` / `reset<"rel">()` 及 `emplace<"rel">()` / `ensure<"rel">()` / `set_null<"rel">()` 访问器。
- **声明即约束**：`valid_db_column_options<T>(options)` 与 `db_entity` / `db_projection` 概念在编译期拦截非法列选项组合；特别地，**`RUVIA_DELETE_DATE` 必须与 `RUVIA_NULLABLE` 成对声明**（`(!options.delete_date_ || options.nullable_)`），不再隐式改写可空标志。
- **映射值与数组支持**：列类型受 [`db_mapped_value`](#api-db-executor-h) 与 `model_schema` 约束：原生整数/浮点、`bool`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM` 及一维 `model_array<T>` / `model_array<std::optional<T>>`（以及 `std::vector<T>` / `std::vector<std::optional<T>>`，支持含空元素的 PostgreSQL 数组列）。顶层字段禁止写 `std::optional<T>`，可空列一律使用 `RUVIA_NULLABLE`。标记 `RUVIA_DB_TYPE(db_data_type::json)` 或 `RUVIA_DB_TYPE(db_data_type::jsonb)` 的文本字段自动附带 `raw_json` 语义（与 `RUVIA_RAW_JSON` 等效）。
- **只移不拷与显式克隆**：`RUVIA_MODEL` 实体与投影禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`（同步克隆脏位图与已加载关系子树）；集合结果为 [`entity_rows<E>`](#api-entity-storage-h)。同一投影 `P` 可以通过 `db_rows::for_each_borrowed<P>` 同步读取，回调中的 `db_projection_view<P>` 不能移动或克隆。
- **自由辅助函数**：使用 `ruvia::db_table_name<E>()`、`ruvia::db_column<E, "col">(alias = {})`、`ruvia::db_relation<E, "a.b">()` 与 PostgreSQL 扩展 `ruvia::pg_column<E, "col">(alias = {})`（取代旧式成员静态方法），零侵入扩展任意 `RUVIA_MODEL`。

#### 19.1.2 使用指引

```cpp
#include "ruvia/db_pg_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/model_containers.h"

struct employee;

RUVIA_MODEL(department,
    RUVIA_DB_TABLE("departments"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string),
    RUVIA_DB_ONE_TO_MANY(employees, employee, department));

RUVIA_MODEL(employee,
    RUVIA_DB_TABLE("employees"),
    RUVIA_OPTIONAL_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_IDENTITY),
    RUVIA_REQUIRED_FIELD(department_id, std::int64_t),
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string),
    RUVIA_OPTIONAL_FIELD(notes, ruvia::model_string, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::optional<ruvia::model_string>>),
    RUVIA_OPTIONAL_FIELD(deleted_at, ruvia::utc_microseconds, RUVIA_DELETE_DATE, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(revision, std::int32_t, RUVIA_VERSION, RUVIA_DB_DEFAULT("1")),
    RUVIA_DB_MANY_TO_ONE(department, department, RUVIA_DB_JOIN_COLUMN(department_id, id)));

// 任意列合法的 RUVIA_MODEL 即可作为 SQL 投影（无需 RUVIA_DB_TABLE）
RUVIA_MODEL(employee_summary,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(label, ruvia::model_string));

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

- **宏参数与结尾**：字段名、关系名、`RUVIA_DB_JOIN_COLUMN` 的两列名与 `RUVIA_DB_ONE_TO_MANY` / `RUVIA_DB_INVERSE` 的反向关系名都写裸标识符；表名（`RUVIA_DB_TABLE`、`RUVIA_DB_JOIN_TABLE`）写字符串字面量，可带 schema 前缀（如 `"app.users"`）。`RUVIA_MODEL(...)` 调用处统一写尾随 `;`。
- **关系方向（直接作为 `RUVIA_MODEL` 模型级选项书写）**：
  - 多对一（拥有方）：`RUVIA_DB_MANY_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(local_fk, target_pk), ...)`，可列多个连接列构成复合外键。
  - 一对多（反向方）：`RUVIA_DB_ONE_TO_MANY(field, Target, inverse_field)`，`inverse_field` 必须是 `Target` 上指回本实体的拥有方多对一关系。
  - 一对一：拥有方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(...)...)`（或一个 `RUVIA_DB_JOIN_COLUMNS(...)`）；反向方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_INVERSE(owner_field))`，`owner_field` 须为拥有方一对一。
  - 多对多：拥有方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_JOIN_TABLE("join_table", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(owner_fk, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(target_fk, id))))`；反向方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_INVERSE(owner_field))`。
- **关系值访问与构造**：关系槽由 `model_base` 扩展槽统一承载，既可由预加载（[`"ruvia/db_repository.h"`](#api-db-repository-h) 的 `with<>()` / `with(db_relation<E, "a.b">())` / `with_relations(...)` Select-IN 批预加载或 `*_join_and_select` 单查询 JOIN 装配）填充，也可通过 `e.ensure<"rel">()`、`e.set_null<"rel">()`（to-one）、`e.get<"rel">()`、`e.try_get<"rel">()`、`e.is_present<"rel">()`、`e.is_null<"rel">()`、`e.has_value<"rel">()`、`std::move(e).take<"rel">()` 与 `e.reset<"rel">()` 访问与构造；`get<"rel">()` 对 to-one 返回只读目标实体引用，对集合返回 `const entity_rows<Target>&`，未加载时抛 `std::logic_error("database entity relation is not loaded")`。
- **生命周期列**：每个实体至多一个 `RUVIA_CREATE_DATE`、`RUVIA_UPDATE_DATE`、`RUVIA_DELETE_DATE`、`RUVIA_VERSION` 列。`RUVIA_CREATE_DATE` 只选择 Schema 默认值；`RUVIA_UPDATE_DATE` 写 `now()`、`RUVIA_VERSION` 加 1 由 Repository 生成的 `UPDATE` 与冲突更新统一盖章（同语句显式赋值该列时以显式值为准）；**`RUVIA_DELETE_DATE` 启用软删除过滤与 `soft_delete` / `restore`，且必须在字段上同时声明 `RUVIA_NULLABLE`**（否则编译期校验失败）。
- **计算列与只读列**：`RUVIA_DB_GENERATED(db_generated_type::stored / virtual_)` 与 `RUVIA_READ_ONLY` 列不进入 ORM 生成的 `INSERT` / `UPDATE`（亦被 [`apply_patch`](#api-model-json-h) 自动跳过），字段引用上的 `set` / `increment` 等写入成员对它们编译失败；计算列值经 `RETURNING` 回填。`RUVIA_IDENTITY`（自增标识）列仍可写：未赋值时 `INSERT` 不写该列，由数据库生成。

#### 19.1.3 枚举

**`enum class db_relation_kind : unsigned char`**

| 枚举值 | 说明 |
| --- | --- |
| `one_to_one` | 一对一 |
| `many_to_one` | 多对一 |
| `one_to_many` | 一对多 |
| `many_to_many` | 多对多 |

**`enum class db_generated_type : unsigned char`**

| 枚举值 | 说明 |
| --- | --- |
| `none` | 普通列 |
| `stored` | 存储型计算列（`GENERATED ALWAYS AS ... STORED`） |
| `virtual_` | 虚拟计算列 |

#### 19.1.4 SQL 模型/字段选项、列选项校验与类型推断

**模型级与字段级 SQL 选项宏**（全部直接书写在 [`RUVIA_MODEL`](#api-model-schema-h) 或 `RUVIA_REQUIRED_FIELD` / `RUVIA_OPTIONAL_FIELD` 内）：

| 宏 | 展开类型 | 作用域与约束说明 |
| --- | --- | --- |
| `RUVIA_DB_TABLE("table")` | `db_table_option<fixed_string{"table"}>` | 模型级：将 `RUVIA_MODEL` 绑定至 SQL 表（非空，可含 schema 前缀）；同一模型最多声明一次 |
| `RUVIA_PK` | `field_primary_key`（定义于 `model_schema.h`） | 字段级：主键成员；不能 `RUVIA_NULLABLE`，不能与 `RUVIA_DELETE_DATE` 同用 |
| `RUVIA_NULLABLE` | `field_nullable`（定义于 `model_schema.h`） | 字段级：允许 SQL `NULL`，启用 `set_null<"f">()` |
| `RUVIA_RAW_JSON` | `field_raw_json`（定义于 `model_schema.h`） | 字段级：字符串字段按原始 JSON 值嵌入序列化（`RUVIA_DB_TYPE(db_data_type::json)` / `jsonb` 亦自动隐含此标记） |
| `RUVIA_IDENTITY` | `db_column_identity_option` | 字段级：数据库自增标识；要求非数组非空整数列；与计算列、`RUVIA_READ_ONLY` 互斥 |
| `RUVIA_READ_ONLY` | `db_column_read_only_option` | 字段级：只读列，不参与写入与 `apply_patch`；不能与 `RUVIA_IDENTITY` 或计算列同用 |
| `RUVIA_CREATE_DATE` | `db_column_create_date_option` | 字段级：创建时间列（仅选择 Schema 默认值） |
| `RUVIA_UPDATE_DATE` | `db_column_update_date_option` | 字段级：更新时间列，ORM 更新时写 `now()`；须可写 |
| `RUVIA_DELETE_DATE` | `db_column_delete_date_option` | 字段级：软删除列，**必须同时声明 `RUVIA_NULLABLE`**；须可写，不能为主键 |
| `RUVIA_VERSION` | `db_column_version_option` | 字段级：乐观锁版本列，ORM 更新时加 1；要求非数组非空整数列且可写 |
| `RUVIA_DB_TYPE(t)` | `db_column_data_type_option<t>` | 字段级：显式 SQL [`db_data_type`](#api-db-query-h)；未指定时按 C++ 类型推断；`json` / `jsonb` 自动附带原始 JSON 标记 |
| `RUVIA_DB_LENGTH(n)` | `db_column_length_option<n>` | 字段级：类型长度（如 `varchar(n)`） |
| `RUVIA_DB_PRECISION(p[, s])` | `db_column_precision_option<p[, s]>` | 字段级：数值精度与可选小数位 |
| `RUVIA_DB_ENUM("name")` | `db_column_enum_option<fixed_string{"name"}>` | 字段级：数据库枚举类型名；仅可与未显式指定或 `array` 类型同用 |
| `RUVIA_DB_DEFAULT("expr")` | `db_column_default_option<fixed_string{"expr"}>` | 字段级：Schema 默认值 SQL 表达式文本 |
| `RUVIA_DB_GENERATED(kind)` | `db_column_generated_option<kind>` | 字段级：计算列（`db_generated_type::stored` / `virtual_`），不可写且跳过 `apply_patch` |

**组合规则**（经公开编译期谓词 `valid_db_column_options<t_type>(options)` 校验）：`identity_` 与计算列互斥；`read_only_` 不与 `identity_` / 计算列同用；`enum_name_` 只配 `inferred` / `array`；`identity_`、`version_` 要求非空整数；主键非空且非 `delete_date_`；**`delete_date_` 要求 `nullable_ == true`**；每列至多一个生命周期角色；每实体 `create_date_`、`update_date_`、`delete_date_`、`version_` 各至多一列；`update_date_` / `delete_date_` / `version_` 列必须可写。

**类型推断映射**：`bool` → `boolean`；`std::int8_t` / `std::uint8_t` / `std::int16_t` → `small_int`；`std::uint16_t` / `std::int32_t` → `integer`；`std::uint32_t` / `std::int64_t` → `big_int`；`std::uint64_t` / `decimal` → `numeric`；`float` → `real`；`double` → `double_`；`std::string` / `ruvia::model_string` / `RUVIA_ENUM` → `text`；`ruvia::model_bytes` → `bytea`；`uuid` → `uuid`；`civil_date` → `date`；`utc_seconds` / `utc_milliseconds` / `utc_microseconds` → `timestamp_tz`；`model_array<T>` / `std::vector<T>` → `array`；其他类型保持 `inferred`。

#### 19.1.5 关系描述符与关系宏

| 类型 / 宏 | 成员与展开 | 说明 |
| --- | --- | --- |
| `RUVIA_DB_JOIN_COLUMN(local, referenced)` → `db_join_column<fixed_string{#local}, fixed_string{#referenced}>` | `static constexpr auto local`、`static constexpr auto referenced` | 一对连接列：本侧列名 → 被引用列名 |
| `RUVIA_DB_JOIN_COLUMNS(...)` → `db_join_columns<__VA_ARGS__>` | `using tuple_type = std::tuple<j_type...>` | 连接列组 |
| `RUVIA_DB_INVERSE(name)` → `db_inverse<fixed_string{#name}>` | `static constexpr auto name` | 反向端标记，指向对方拥有方关系名 |
| `RUVIA_DB_JOIN_TABLE(table, owner, inverse)` → `db_join_table<fixed_string{table}, owner, inverse>` | `name`、`owner_columns_type`、`inverse_columns_type` | 多对多中间表；两列组为 `RUVIA_DB_JOIN_COLUMNS(...)` |
| `RUVIA_DB_MANY_TO_ONE(name, target, ...)` → `db_many_to_one<fixed_string{#name}, target, ...>` | 模型级选项与扩展槽：`name`、`target_entity_type`、`join_columns_type`、`kind = many_to_one`、`is_collection = false`、`is_owning = true` | 多对一（总是拥有方） |
| `RUVIA_DB_ONE_TO_ONE(name, target, ...)` → `db_one_to_one<fixed_string{#name}, target, ...>` | 模型级选项与扩展槽：`name`、`target_entity_type`、`kind = one_to_one`、`is_collection = false`、`is_owning`、`join_columns_type`、`inverse_name` | 一对一（拥有方传连接列，反向方传 `RUVIA_DB_INVERSE`） |
| `RUVIA_DB_ONE_TO_MANY(name, target, inverse)` → `db_one_to_many<fixed_string{#name}, target, fixed_string{#inverse}>` | 模型级选项与扩展槽：`name`、`target_entity_type`、`kind = one_to_many`、`is_collection = true`、`is_owning = false`、`inverse_name` | 一对多（总是反向方） |
| `RUVIA_DB_MANY_TO_MANY(name, target, mapping)` → `db_many_to_many<fixed_string{#name}, target, mapping>` | 模型级选项与扩展槽：`name`、`target_entity_type`、`join_table_type`、`kind = many_to_many`、`is_collection = true`、`is_owning`、`inverse_name` | 多对多（`RUVIA_DB_JOIN_TABLE` 或 `RUVIA_DB_INVERSE`） |

**消费时校验**（预加载或 Schema 使用该关系时以 `static_assert` 报错）：
- 一对多的反向关系必须是目标实体上指回源实体的拥有方多对一；反向一对一须指向拥有方一对一；反向多对多须指向带 `db_join_table` 的拥有方多对多，且目标实体为源实体。
- 直接关系的连接列非空，本侧与被引用列名各自不重复，且分别是源、目标实体的列。
- 中间表两侧列组均非空、各自唯一、两组间中间表列名互不相同，被引用列分别存在于源与目标实体。
- 关系预加载要求根实体及路径上每个目标实体都声明主键，否则抛 `std::invalid_argument`。

#### 19.1.6 概念与自由辅助函数

| 声明 | 说明 |
| --- | --- |
| `template <typename entity> concept db_entity` | `ruvia_model<entity>`，包含 `RUVIA_DB_TABLE(...)`，所有字段满足 `db_mapped_value` 与 `valid_db_column_options`，且生命周期角色与关系名合法唯一 |
| `template <typename projection> concept db_projection` | `ruvia_model<projection>` 且所有字段满足 `db_mapped_value` 与 `valid_db_column_options`（无需 `RUVIA_DB_TABLE`） |
| `template <db_entity entity_type> constexpr std::string_view db_table_name() noexcept` | 返回 `RUVIA_DB_TABLE` 声明的表名 |
| `template <db_entity entity_type, fixed_string field_name> constexpr db_field_reference<entity_type, field_name> db_column(borrowed_text alias = {}) noexcept` | 返回编译期校验的强类型列引用 `db_field_reference` |
| `template <db_entity entity_type, fixed_string relation_path> consteval db_relation_reference<entity_type, relation_path> db_relation() noexcept` | 返回编译期校验的点分关系路径引用 `db_relation_reference` |
| `template <db_mapped_value t_type> consteval bool valid_db_column_options(const auto& options) noexcept` | 编译期判定列选项组合是否合法 |
| `template <typename t_type> struct is_db_relation` | 四个关系描述符特化为 `std::true_type` |

#### 19.1.7 `template <typename e_type, fixed_string field_name> class db_field_reference final`

类型安全列引用，由自由函数 `ruvia::db_column<E, "name">(alias)` 取得。`static_assert`：`e_type` 满足 `db_entity`，`field_name` 是其列。下文“可写”指列非计算列、非 `RUVIA_READ_ONLY`（`RUVIA_IDENTITY` 自增列仍可写）；“数值”指非数组的 `small_int` / `integer` / `big_int` / `numeric` / `real` / `double_` 列。

**构造、标识与表达式**

| 声明 | 说明 |
| --- | --- |
| `using entity_type = e_type`<br>`using in_value_type = /*字符串列为 std::string_view，字节列为 byte_view，其余列为列值类型*/` | 所属实体类型及 `in` / `not_in` 列表元素入参类型（数组列 `in` / `not_in` 经 `requires(!is_array && ...)` 禁用） |
| `constexpr db_field_reference() noexcept` | 无别名；按实体表名限定 |
| `explicit constexpr db_field_reference(borrowed_text alias) noexcept` | 显式指定表别名（借用文本）；空别名时按实体表名限定 |
| `constexpr db_field_reference(const db_field_reference&) noexcept = default` / 移动与赋值 `= default` | 纯粹 Rule-of-Zero 值语义，不重载 SQL 赋值运算符 `=` / `+=` / `-=` |
| `static constexpr std::string_view name() noexcept` / `table_name() noexcept` / `constexpr std::string_view alias() const noexcept` | 列名、实体表名、当前别名 |
| `constexpr db_field_reference with_alias(borrowed_text alias) const noexcept` | 同一列换别名 |
| `db_expr to_expr() const` / `operator db_expr() const` | 转为列表达式 |
| `db_expr operator-() const` / `db_expr operator~() const` | 一元取负 / 按位取反 |
| 对称自由运算符 `+` / `-` / `*` / `/` / `%` / `&` / `\|` / `^` | 支持与 `db_expr`、另一 `db_field_reference` 或任一侧 `db_scalar_operand` 标量运算（如 `1 + col`、`col + 1`），保持左右位置 |
| 对称自由运算符 `==` / `!=` / `<` / `<=` / `>` / `>=` | 支持与 `db_expr`、另一 `db_field_reference` 或任一侧 `db_scalar_operand` 标量比较（如 `1 == col`、`col == 1`），返回 `db_predicate` |
| `db_expr excluded() const noexcept` | 冲突更新中的 `EXCLUDED.col`（MariaDB 编译为 `VALUES(col)`） |
| `db_order_term asc(db_nulls_order nulls = db_nulls_order::default_) const` | 升序排序项 |
| `db_order_term desc(db_nulls_order nulls = db_nulls_order::default_) const` | 降序排序项 |

**可移植谓词**（返回 `db_predicate`；PostgreSQL 专有模式匹配、数组与 JSONB 谓词隔离于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h) 的 `pg_field_reference` / `pg_column(...)`）

| 声明 | 说明 |
| --- | --- |
| `template <db_parameter v_type> db_predicate is_distinct_from(v_type&& value) const` | `IS DISTINCT FROM` 绑定值 |
| `template <db_parameter v_type> db_predicate is_not_distinct_from(v_type&& value) const` | `IS NOT DISTINCT FROM` 绑定值 |
| `db_predicate is_distinct_from(const db_expr& rhs) const` / `db_predicate is_not_distinct_from(const db_expr& rhs) const` | 与表达式比较 |
| `db_predicate like(std::string_view pattern) const` / `db_predicate not_like(std::string_view pattern) const` | `LIKE` / `NOT LIKE` |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate between(lower_type&& lower, upper_type&& upper) const` | `BETWEEN` |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate not_between(lower_type&& lower, upper_type&& upper) const` | `NOT BETWEEN` |
| `db_predicate is_null() const` / `is_not_null() const` / `is_true() const` / `is_false() const` / `is_not_true() const` / `is_not_false() const` | 一元判空与布尔判真谓词 |
| `db_predicate in(argument_list<in_value_type> values) const` / `template <std::ranges::contiguous_range range_type> db_predicate in(range_type&& values) const` | `IN (值列表)`（仅非数组列；`in_value_type` 对字符串列取 `std::string_view`、字节列取 `byte_view`、其余取标量值类型，同时无缝接受 `{...}`、`std::array`、`std::span` 与 `std::vector<std::string>` 等连续容器） |
| `db_predicate not_in(argument_list<in_value_type> values) const` / `template <std::ranges::contiguous_range range_type> db_predicate not_in(range_type&& values) const` | `NOT IN (值列表)`（规则同上） |
| `db_predicate in(const db_query& subquery) const` / `db_predicate not_in(const db_query& subquery) const` | `[NOT] IN (子查询)`（构造时复制） |
| `template <typename subquery_type> requires { s.query() } -> const db_query& db_predicate in(const subquery_type& subquery) const` / `not_in(const subquery_type& subquery) const` | 接受有 `query()` 的源（如 `pg_query` 或读 Builder 的左值） |

**投影**（返回 `db_selection`）

| 声明 | 说明 |
| --- | --- |
| `db_selection select() const` | 以列名为输出名 |
| `db_selection as(borrowed_text alias_name) const` | `col AS alias_name` |
| `template <db_parameter v_type> db_selection coalesce(v_type&& fallback, borrowed_text alias_name = field_name.view()) const` | `COALESCE(col, fallback) AS alias_name` |
| `db_selection coalesce_text(std::string_view fallback = {}, borrowed_text alias_name = field_name.view()) const` | 非文本列先 `CAST(... AS text)`，再 `COALESCE(..., fallback)` |

**赋值**（返回 `db_assignment`，供写 Builder / `update` 使用，不修改任何对象）

| 声明 | 约束 | 说明 |
| --- | --- | --- |
| `template <db_parameter v_type> db_assignment set(v_type&& value) const` | 可写；`nullptr` 仅可空列 | `col = value` |
| `db_assignment set(const db_expr& value) const` | 可写 | `col = expr`；空表达式抛 `std::invalid_argument` |
| `db_assignment set_null() const` | 可写且可空 | `col = NULL` |
| `db_assignment set_null_if_empty(std::string_view value) const` | 可写且可空 | `col = NULLIF(value, '')`，并按列的 `RUVIA_DB_ENUM` 或显式数据类型（长度、精度、小数位）转换 |
| `db_assignment set_default() const` | 可写 | `col = DEFAULT` |
| `db_assignment set_now() const` | 可写 | `col = now()` |
| `db_assignment set_excluded() const` | 可写 | `col = EXCLUDED.col` |
| `template <typename number_type = std::int64_t> db_assignment increment(number_type value = number_type{1}) const` | 可写、数值列；`number_type` 为整数或浮点且非 `bool` | `col = col + value` |
| `template <typename number_type = std::int64_t> db_assignment decrement(number_type value = number_type{1}) const` | 同上 | `col = col - value` |

**`template <typename e_type, fixed_string relation_path> class db_relation_reference final`**：编译期校验的点分关系路径引用，由 `ruvia::db_relation<E, "a.b">()` 返回（`static_assert` 要求 `db_entity<e_type>` 且路径每一段均指向合法关系）。

| 声明 | 说明 |
| --- | --- |
| `using entity_type = e_type` | 根实体类型 |
| `constexpr db_relation_reference() noexcept = default` | 零尺寸编译期标记对象 |
| `static constexpr std::string_view path() noexcept` | 点分关系路径文本（如 `"department.employees"`） |

<a id="api-db-entity-codec-h"></a>

### 19.2 `"ruvia/db_entity_codec.h"` —— 独立字段与行映射

源码：[../ruvia-web/include/ruvia/db_entity_codec.h](../ruvia-web/include/ruvia/db_entity_codec.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 19.2.1 定位要点

- **不依赖 Repository**：把直接查询或流式查询得到的 `db_field` / `db_row` / `db_rows`（见 [`"ruvia/db_result.h"`](#api-db-executor-h)）映射为拥有型值、实体或投影。
- **保留结果或就地消费**：`decode_db_*` 拥有文本与数组元素，解码结果可脱离原 `db_rows` 存活；只需在回调中读取时，用 `db_rows::for_each_borrowed` 直接借用结果中的文本。
- **形状规则**：`decode_db_rows` 和 `for_each_borrowed` 都先校验结果列，再处理行。即使零行，映射类型声明的每一列也必须存在且唯一；允许乱序，忽略额外列。需要子集时声明普通 `RUVIA_MODEL`（满足 `db_projection`）。结果列名恰好按声明顺序排列时直接按位置映射。
- **错误**：缺列 `conversion_error::missing_column`；需要映射的列重名 `invalid_format`；非空列遇 `NULL` `unexpected_null`；数值越界 `out_of_range`；语法错误 `invalid_format`（见 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)）。
- **PostgreSQL 数组**：接受一维数组文本及可选的 `[upper]=` 或 `[lower:upper]=` 前缀；保留元素顺序、丢弃下界。边界允许正负号，声明的长度先受实际文本长度约束再预留容量。忽略 `=` 和元素周围的语法空白，保留引号内、转义及元素内部的空白。解码 `bytea` 元素的十六进制形式时，允许在完整字节之间放置空白，不允许拆分一对十六进制数字。未引用、未转义的 `NULL`（不区分大小写）只允许映射到 `std::optional` 元素（如 `model_array<std::optional<T>>`）；多维或畸形文本抛 `conversion_error(invalid_format)`。

#### 19.2.2 使用指引

```cpp
auto raw = co_await db.query("SELECT id, label FROM employees");
auto rows = ruvia::decode_db_rows<employee_summary>(raw);        // entity_rows<employee_summary>
auto first_id = ruvia::decode_db_field<std::int64_t>(raw.front()[0]);  // 按位置：SELECT 的第一列

auto stream = co_await db.query_stream("SELECT id, label FROM employees");
while (auto row = co_await stream.read()) {
    auto item = ruvia::decode_db_row<employee_summary>(*row);   // 每行读取后立即解码
}
```

#### 19.2.3 函数

| 声明 | 说明 |
| --- | --- |
| `template <db_mapped_value value_type> value_type decode_db_field(const db_field& field)` | 解码单字段：标量、`std::string` / `ruvia::model_string`、一维数组；`value_type` 为 `std::optional<T>` 时 SQL `NULL` 得 `std::nullopt`，否则抛 `conversion_error(unexpected_null)`。SQL 空数组不是 `NULL` |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_type decode_db_row(const db_row& row)` | 映射一行为实体或投影；可空列 `NULL` 置 null 态，非空列 `NULL` 抛 `unexpected_null`；关系成员保持未加载，解码完成后自动调用 `clear_dirty()` 保持干净基态 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(const db_rows& rows)` | 批量映射，按结果集绑定一次列名。零行且列校验通过时返回空行集 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(db_rows&& rows)` | 右值便捷重载：直接转调 `decode_db_rows<entity_type>(std::as_const(rows))` 批量映射（接受临时 `db_rows` 右值；若对左值调用 `std::move(rows)` 传入，**不会移空或提前释放调用方左值 `db_rows`**） |

#### 19.2.4 同步借用投影

```cpp
#include "ruvia/db_entity_codec.h"
#include "ruvia/decimal_text.h"

RUVIA_MODEL(user_csv,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(uuid, ruvia::model_string),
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
- **类型**：复用普通 `RUVIA_MODEL` 投影，`std::string` / `model_string` 列在视图中自动变为 `std::string_view`；标准整数、`bool`、`float`、`double`、`uuid`、`decimal`、日期、时间戳和 `RUVIA_ENUM` 保持原类型。数组和字节列不适用。文本只借用已有切片；原生数值、二进制 UUID 等没有 `raw_text()` 的字段不能借为 `std::string_view`（`invalid_format`），可在 SQL 中显式转成文本。标量沿用 `db_field::as<T>()` 的转换与范围检查。结果集本身仍是缓冲查询。
- **停止与错误**：非空列收到 `NULL`、类型不匹配或越界时抛 `conversion_error`，不对出错行调用回调；回调异常原样传播。两者都立即停止，之前写入的内容不回滚。需要独立结果时以同一个 `user_csv` 调用 `get_many<user_csv>()` 或 `decode_db_rows<user_csv>(rows)`，不要把 `db_projection_view<user_csv>` 传给拥有型入口。

<a id="api-db-repository-h"></a>

### 19.3 `"ruvia/db_relations.h"` / `"ruvia/db_repository.h"` —— 关联预加载、Repository 与读写 Builder

源码：[../ruvia-web/include/ruvia/db_relations.h](../ruvia-web/include/ruvia/db_relations.h)、[../ruvia-web/include/ruvia/db_repository.h](../ruvia-web/include/ruvia/db_repository.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`；查询结果缓存（`db.with_cache(options).repository<E>()`）支持[进程内或自定义存储](#api-db-query-cache-store-h)，使用 Redis 后端需 `RUVIA_ENABLE_REDIS`，配置见 [`"ruvia/db_config.h"`](#api-db-config-h)。

#### 19.3.1 定位要点

- **分页**：`repo.page(page_number, page_size, options)` 以 1 起算，覆盖 `options` 的偏移和行数。页码或页大小为零、偏移乘法溢出均抛 `std::invalid_argument`。`db_page<E>` 含 `items_`、`total_`、`page_`、`page_size_`，可调用 `total_pages()`、`has_next()`、`has_prev()`。与 `find_and_count` 一样，返回的冷任务绑定执行器的 Worker 和能力作用域。

- **执行能力与只读缓存仓储**：`db_repository<E, executor_type>` 与 `db_query_builder<E, executor_type>` 保留执行器类型，默认是 `db_executor`。`db.with_cache(...).repository<E>()` 绑定 `db_cached_executor`，且 **`db_repository<E, db_cached_executor>` 在编译期为只读**（`static constexpr bool is_writable_executor = !std::same_as<executor_type, db_cached_executor>;` 约束全部写 Builder 工厂与写入方法）；事务和独占会话分别绑定 `db_transaction_operations`、`db_session_operations`。只有普通池化 Builder 提供 `stream()`。`E` 须满足 `db_entity`（带 `RUVIA_DB_TABLE` 的 `RUVIA_MODEL`）。
- **执行目标持有方式**：统一由非模板 [`db_statement_runner`](#api-db-executor-h) 保存执行句柄。事务仓储与 Builder 跟随事务移动，不延长租约；事务结束后发起命令抛 `std::logic_error`。子查询只组合 SQL，不继承来源 Builder 的缓存策略；写入仍按提交结果失效缓存。
- **冷任务**：所有执行入口返回 [`task<T>`](ruvia-core.md#api-task-h)。返回前编译主查询及计数查询、拥有参数并固定关系计划。Select-IN 子查询在取得上一级连接键后按批生成，不使用根查询的结果缓存。
- **软删除**：实体满足 `db_soft_deletable_entity<entity_type>`（有 `delete_date_` 列）时，`find*` / `count` / `exists` 与读 Builder 的执行入口自动追加 `delete_date IS NULL`，且 `left_join_and_select` / `inner_join_and_select` 关联目标若带 `delete_date_` 列也会在 `JOIN ... ON` 中自动追加 `<alias>.<delete_date> IS NULL`；`with_deleted_` / `with_deleted(db_soft_delete_filter::include_deleted)`（无论在 `*_join_and_select` 前后调用）统一关闭该过滤。读 Builder 作为子查询、`exists`、`join`、`combine`、`with(name, qb)` CTE 来源（含 `db_query_builder`、`db_write_query_builder`、`pg_query_builder`、`pg_write_query_builder`），或写 Builder（及 [`pg_write_query_builder`](#api-db-pg-h)）的 `update_from` / `delete_using` / `insert_from` 来源时同样带过滤；仅显式经 `query()` 借出的底层裸 AST 不带过滤。
- **编译期方言隔离**：`db_query_builder` 与 `db_write_query_builder` 仅暴露双后端可移植子句；PostgreSQL 专有子句（`from_function` / `join_function` / `distinct_on` / `update_from` / `delete_using` / `FULL JOIN` / `MATERIALIZED` CTE 等）通过轻量非拥有适配器 `pg_query_builder` / `pg_write_query_builder`（[`"ruvia/db_pg_repository.h"`](#api-db-pg-h)）提供。
- **脏追踪增量更新与显式冲突 Upsert**：解码出的实体自动 `clear_dirty()`；`repo.update(entity)` 按全部主键生成仅含已变脏可写非键列的增量 `UPDATE`（无脏列时直接短路返 `0` 不访问数据库），`update(predicate, changes)` 与 `update_builder().set(changes)` 同样只写入 `changes` 中变脏的可写列。`upsert(...)` 更新时显式选择列目标、PostgreSQL 约束或 MariaDB `db_any_unique_key`。仅 `db_do_nothing` 可省略目标。
- **两套关联预加载路线**：关联查询统一使用读 Builder。`with<"rel">()` / `with(ruvia::db_relation<E, "a.b">())` / `with_relations(...)` 采用 **Select-IN 批预加载**（主查询无 JOIN 行膨胀，每级关联按连接键以最多 500 键分块 `IN` 批查并递归支持嵌套路径与 `with_deleted(...)`）；需要单条 SQL 关联过滤或单往返时仍可使用 `left_join_and_select` / `inner_join_and_select`（按主查询 JOIN 装配）。
- **生命周期盖章**：`update_builder()` 创建即写入 `update_date_ = now()` 与 `version_ = version_ + 1`；之后对同列 `set` 覆盖盖章。`update(entity)`（存在脏列时）、`update(predicate, ...)`、`soft_delete`、`restore` 沿用此规则；`upsert()` 与 `on_conflict()` 的 `DO UPDATE` 仅在至少更新一个其他列时盖章，`db_do_nothing` 不盖章；直接 `db_query` 不盖章。
- **写安全**：`UPDATE` / `DELETE` 必须有非空条件，否则执行或借出视图时抛 `std::invalid_argument`。
- **借用参数**：`db_find_options` 的 `borrowed_span` 字段及其元素文本均为借用，入口同步复制；独立保存 options 时数组与文本 owner 必须存活到入口返回。
- **Builder 只可移动构造**：读写 Builder 不可拷贝、不可赋值；`query()` 只能在左值 Builder 上调用，借出的 `const db_query&` 是零拷贝视图，不延长 Builder 寿命。

#### 19.3.2 使用指引

```cpp
auto repo = ruvia::db(c).repository<employee>();

// 普通查询使用仓储快捷入口；关联预加载、分页与总数在同一个 Builder 上组合。
auto first = co_await repo.find_first({.where_ = ruvia::db_column<employee, "id">() == 7});
auto [page, total] = co_await repo.query_builder()
    .with<"department">()
    .where(ruvia::db_column<employee, "department_id">() == 1)
    .order_by(ruvia::db_column<employee, "id">())
    .limit(20)
    .get_many_and_count();

// 写入：INSERT / 脏字段增量 UPDATE / 显式冲突目标 Upsert
employee e;
e.set<"department_id">(1).set<"name">("Ada").set<"tags">(ruvia::model_array<std::optional<ruvia::model_string>>{});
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

- **CTE 组合**：写 Builder 的 `query()` 可作为外层 `db_query::with()` 或读 Builder `with()` 的来源，消费者在返回前克隆输入；DTO 映射（`get_many<P>()` / `get_first<P>()`）要求显式投影且不能带关系预加载。
- **关系路径与互斥规则**：`with<>()` / `with(db_relation_reference...)` / `with_relations()` 与 `*_join_and_select` 均接受点分路径（`"department.employees"`）。Select-IN 批预加载不改写主查询 `FROM`/`JOIN` 与分页行数，可与显式 `select()` 共用（须包含关联键与主键列）；`*_join_and_select` 与显式 `select()` 互斥（抛 `std::invalid_argument`），且路径首段若同时是关系名又是根别名或已加载关系的别名时抛 `std::invalid_argument`，同一路径以不同别名、连接种类或附加条件重复加载被拒绝。两类关系预加载均与子查询、`query()`、`combine`、写入 CTE 互斥（抛 `std::invalid_argument`）。
- **关系解码错误**：映射列缺失 `missing_column`，投影名重复 `invalid_format`，根主键或复合主键部分为 `NULL` `unexpected_null`，to-one 返回多个目标或单实体查询返回多个根 `unexpected_row_count`。
- **部分与通配投影**：`select()` / `returning()` 按结果列名映射。只选部分列时，未选择的字段保持 unset；含 `db_selection::star(...)` 时，通配未返回的字段保持 unset，额外列留在 raw rows。映射类型中声明的具名项是必需列。`get_many` / `get_first` 即使零行也检查必需列缺失和映射列重名，校验通过才返回空行集 / `std::nullopt`。

#### 19.3.3 软删除枚举、概念与 `struct db_find_options final`

- `enum class db_soft_delete_filter : std::uint8_t { active_only, include_deleted }`：供 `db_query_builder::with_deleted(...)` 控制软删除过滤。
- `template <typename entity_type> concept db_soft_deletable_entity`：`db_entity<entity_type>` 且声明了 `delete_date_` 列。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `select_` | `borrowed_span<db_selection>` | `{}` | 非空时作为显式投影（等价 Builder `select`） |
| `where_` | `db_predicate` | `{}` | 条件；空表示无条件 |
| `order_` | `borrowed_span<db_order_term>` | `{}` | 排序项 |
| `offset_` | `std::optional<query_row_count>` | `{}` | 偏移 |
| `limit_` | `std::optional<query_row_count>` | `{}` | 行数上限 |
| `lock_` | `std::optional<db_lock_options>` | `{}` | 行锁（`FOR UPDATE` / `FOR SHARE`） |
| `with_deleted_` | `bool` | `false` | 包含软删除行 |

`borrowed_span` / `borrowed_text` 见 [`"ruvia/borrowed_text.h"`](ruvia-http.md#api-borrowed-text-h)；`db_selection`、`db_predicate`、`db_order_term`、`db_lock_options`、`db_values_builder` 见 [`"ruvia/db_query.h"`](#api-db-query-h)；`db_cache_options` 见 [`"ruvia/db_config.h"`](#api-db-config-h)。

#### 19.3.4 `template <typename entity_type, typename executor_type = db_executor> class db_repository final`

通常从执行器或左值事务调用 `repository<E>()`。也可用 `explicit db_repository(const executor_type& executor) noexcept` 直接绑定 `db_executor`、`db_cached_executor` 或 `db_transaction_operations`，不接受擦除了执行器类型的 `db_statement_runner`。

**Builder 工厂**（写 Builder 工厂均受 `requires is_writable_executor` 约束，`db_repository<E, db_cached_executor>` 在编译期禁用）

| 声明 | 说明 |
| --- | --- |
| `db_query_builder<entity_type, executor_type> query_builder(std::string_view alias = {}) const` | 读 Builder，`SELECT` 全部实体列；空别名取去掉 schema 前缀的表名 |
| `db_write_query_builder<entity_type> update_builder(std::string_view alias = {}) const requires is_writable_executor` | `UPDATE` Builder，已带生命周期盖章 |
| `db_write_query_builder<entity_type> delete_builder(std::string_view alias = {}) const requires is_writable_executor` | `DELETE` Builder |
| `db_write_query_builder<entity_type> insert_builder(std::string_view alias = {}) const requires is_writable_executor` | 空 `INSERT` Builder，之后用 `values` 或 `insert_from` |
| `db_write_query_builder<entity_type> insert_builder(const entity_type& entity, std::string_view alias = {}) const requires is_writable_executor` | 以一个实体开始 |
| `db_write_query_builder<entity_type> insert_builder(std::span<const entity_type> entities, std::string_view alias = {}) const requires is_writable_executor` | 以一批实体开始；空批次抛 `std::invalid_argument` |

**读取**（应用软删除过滤，除非 `with_deleted_`）

| 声明 | 说明 |
| --- | --- |
| `task<entity_rows<entity_type>> find(const db_find_options& options = {}) const` | 多行 |
| `task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const` | 读取首个根匹配，使用 `LIMIT 1`，无匹配返回 `std::nullopt` |
| `task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const` | 当前页与忽略分页/排序/锁的总数 |
| `task<db_page<entity_type>> page(std::uint64_t page_number, std::uint64_t page_size, db_find_options options = {}) const` | 用指定页码和页大小查询实体并统计总数，见 19.3.1 |
| `task<std::uint64_t> count(const db_find_options& options = {}) const` | 计数 |
| `task<bool> exists(const db_find_options& options = {}) const` | `SELECT EXISTS(...)` |

**写入**（全部受 `requires is_writable_executor` 约束，`db_repository<E, db_cached_executor>` 在编译期只读）

| 声明 | 说明 |
| --- | --- |
| `task<db_exec_result> insert(const entity_type& entity) const` | `INSERT`：可写且已设置的列；unset 写 `DEFAULT`，null 写 `NULL` |
| `task<db_exec_result> insert(std::span<const entity_type> entities) const` | 多行 `INSERT`；列为任一实体设置过的可写列并集，缺失字段补 `DEFAULT` |
| `task<db_exec_result> upsert(const entity_type& entity, borrowed_text conflict_target, db_conflict_update update = {}) const` | 单列目标，第三个参数只接受更新内容，不能重复指定目标。默认更新已插入且不在目标中的非主键、非自增可写列。另有 `std::span<const entity_type>` 批量重载 |
| `task<db_exec_result> upsert(const entity_type& entity, argument_list<borrowed_text> conflict_target, db_conflict_update update = {}) const` | 多列目标，列名和列表均不得为空。另有 `std::span<const entity_type>` 批量重载 |
| `task<db_exec_result> upsert(const entity_type& entity, const db_conflict_options& options) const` | 显式选择 `db_do_update`、`db_do_nothing` 或 `db_any_unique_key`。MariaDB 也接受无谓词、无更新条件的列目标，列用于推导更新范围，实际仍按任一唯一键匹配。另有 `std::span<const entity_type>` 批量重载。**批量 `upsert` 置值一致性校验**：全部 3 个批量重载在执行更新且 `update_columns_` 为空时，要求批次内所有实体在每个未被 `update_set_` 覆盖的自动更新列上的 `is_present` 状态一致，否则同步抛 `std::invalid_argument`（防止部分未置值行将既有列覆写为 `DEFAULT`/`NULL`） |
| `task<db_exec_result> update(const entity_type& entity) const` | 按全部主键（及实体声明的所有 `RUVIA_VERSION` 乐观锁版本列，`WHERE ... AND <version> = $...`）执行脏字段增量 `UPDATE`（仅更新已变脏的可写非键非版本列并应用生命周期盖章 `version = version + 1`）；实体无主键、任一主键或 `RUVIA_VERSION` 列未设置／为 `null` 时抛 `std::invalid_argument`；无任何变脏的可写非键列时直接短路返回 `0` 影响行而不访问数据库（版本失配时返回 `affected_rows() == 0`） |
| `task<db_exec_result> update(const db_predicate& predicate, const entity_type& changes) const` | 按条件写入 `changes` 中已变脏的可写列（经 `update_builder().set(changes)`）；无脏列且实体无盖章列抛 `std::invalid_argument` |
| `task<db_exec_result> update(const db_predicate& predicate, argument_list<db_assignment> changes) const` | 按条件执行赋值列表；空列表抛 `std::invalid_argument` |
| `task<db_exec_result> delete_by(const db_predicate& predicate) const` | 硬删除；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> remove(const entity_type& entity) const` | 按全部主键硬删除；主键未设置或为 null，或实体无主键时抛 `std::invalid_argument` |
| `task<db_exec_result> soft_delete(const db_predicate& predicate) const requires(is_writable_executor && db_soft_deletable_entity<entity_type>)` | `SET delete_date = now()`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> restore(const db_predicate& predicate) const requires(is_writable_executor && db_soft_deletable_entity<entity_type>)` | `SET delete_date = NULL`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> truncate() const` | 按驱动执行显式 `TRUNCATE TABLE` 清空表 |

`db_conflict_options`、`db_assignment` 见 [`"ruvia/db_query.h"`](#api-db-query-h)；`db_exec_result` 见 [`"ruvia/db_result.h"`](#api-db-executor-h)。

#### 19.3.5 `template <typename entity_type, typename executor_type = db_executor> class db_query_builder final`

由 `db_repository::query_builder()` 创建。表达式、谓词与排序项中的实体表名限定会重绑定到 Builder 别名。

下表的链式修改方法在左值上返回 `db_query_builder&`，在右值上返回 `db_query_builder&&`。链式调用不延长宿主的生命周期；只能从左值链借用 `query()`。

| 声明 | 说明 |
| --- | --- |
| `db_query_builder(const db_query_builder&) = delete` | 拷贝构造删除：Builder 独占 AST 与关系计划 |
| `db_query_builder& operator=(const db_query_builder&) = delete` | 拷贝赋值删除 |
| `db_query_builder(db_query_builder&&) noexcept = default` | 移动构造 |
| `db_query_builder& operator=(db_query_builder&&) = delete` | 移动赋值删除：Builder 只能移动构造，不能被另一个 Builder 覆盖 |

**投影与来源**

| 声明 | 说明 |
| --- | --- |
| `db_query_builder& select(argument_list<db_selection> field_list)` | 替换投影；裸列名必须是实体列；存在 JOIN 关系装配（`*_join_and_select`）时抛 `std::invalid_argument` |
| `db_query_builder& select(const db_expr& expression, borrowed_text alias_name)` | 单个 `expr AS alias` |
| `db_query_builder& add_select(argument_list<db_selection> field_list)` | 追加投影（原无显式投影时以全部实体列为基础）；空列表抛 `std::invalid_argument` |
| `db_query_builder& add_select(const db_expr& expression, borrowed_text alias_name)` | 追加单个表达式 |
| `db_query_builder& from_nothing()` | 清除 `FROM`（如 `SELECT 1`） |
| `db_query_builder& from_cte(std::string_view name)` | 以 CTE 为来源，沿用 Builder 别名（表函数来源见 [`pg_query_builder::from_function`](#api-db-pg-h)） |

**连接**（PostgreSQL `FULL JOIN`、`LATERAL` 与表函数连接见 [`pg_query_builder`](#api-db-pg-h)）

| 声明 | 说明 |
| --- | --- |
| `template <typename joined_type> db_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {})` | 连接另一实体表（`static_assert(db_entity<joined_type>)`） |
| `template <typename joined_type> db_query_builder& join_using(db_join_type type, std::string_view alias, argument_list<std::string_view> using_columns)` | 连接另一实体表 `USING (...)` |
| `template <typename source, typename source_executor> db_query_builder& join(db_join_type type, const db_query_builder<source, source_executor>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 以另一读 Builder（含软删过滤）为子查询来源 |
| `db_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询 |
| `db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {})` | 连接 CTE |
| `db_query_builder& join_cte_using(db_join_type type, std::string_view name, std::string_view alias, argument_list<std::string_view> using_columns)` | 连接 CTE `USING (...)` |
| `db_query_builder& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按实体关系左连接（不预加载）；`relation` 支持直接关系名、`root_alias.relation` 或基于前序关系连接别名的多跳路径 `prev_alias.relation`（如 `.left_join("author", "a").left_join("a.org", "o")`）；多对多另占别名 `<alias>_junction` |
| `db_query_builder& inner_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按关系内连接（不预加载） |
| `template <typename joined_type> db_query_builder& left_join(std::string_view alias, const db_predicate& on = {})` | 等价 `join<joined_type>(db_join_type::left, ...)` |
| `template <typename joined_type> db_query_builder& inner_join(std::string_view alias, const db_predicate& on = {})` | 等价 `join<joined_type>(db_join_type::inner, ...)` |
| `template <typename source, typename source_executor> db_query_builder& left_join(const db_query_builder<source, source_executor>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | Builder 子查询左连接 |
| `template <typename source, typename source_executor> db_query_builder& inner_join(const db_query_builder<source, source_executor>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | Builder 子查询内连接 |
| `db_query_builder& left_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询左连接 |
| `db_query_builder& inner_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询内连接 |
| `db_query_builder& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按关系路径单查询左连接并装配到实体关系成员；要求无显式投影、非空别名、无写入 CTE |
| `db_query_builder& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 同上，内连接 |
| `template <fixed_string... paths> db_query_builder& with()` | 编译期校验点分关系路径并登记 Select-IN 批预加载（`sizeof...(paths) > 0`，每级按最多 500 键分块 `IN` 批查，遵循 `with_deleted_`；含写入 CTE 抛 `std::invalid_argument`） |
| `template <fixed_string... paths> db_query_builder& with(db_relation_reference<entity_type, paths>...)` | 接受 `ruvia::db_relation<E, "a.b">()` 关系引用的 Select-IN 批预加载重载 |
| `db_query_builder& with_relations(argument_list<std::string_view> paths)` | 按运行期路径列表登记 Select-IN 批预加载。整批成功后生效；路径无效抛 `std::invalid_argument`，保留原有计划，不登记有效前缀。 |

**CTE 与组合**

| 声明 | 说明 |
| --- | --- |
| `template <typename source_type> requires { source.query() } -> const db_query& db_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {})` | 以任意有 `query()` 的源（读/写 Builder 或 `pg_query`）定义 CTE |
| `db_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {})` | 以 `db_query` 定义 CTE；含写入时禁止关系预加载 |
| `db_query_builder& with(std::string_view name, const db_values_builder& values)` | `VALUES` CTE（带列名；`[NOT] MATERIALIZED` 见 [`pg_query_builder::with`](#api-db-pg-h)） |
| `template <typename source, typename source_executor> db_query_builder& combine(db_set_operation operation, const db_query_builder<source, source_executor>& source_value)` | `UNION` / `UNION ALL` / `INTERSECT` / `EXCEPT`（两侧均不可预加载）；分组与排序规则见 [18.3.1](#api-db-query-h) |
| `const db_query& query() const&` | 借出平面 AST（不含软删过滤）；有关系预加载时抛 `std::invalid_argument` |
| `const db_query& query() const&& = delete` | 删除：临时 Builder 借出的 AST 会悬垂，先保存为具名 Builder |
| `db_expr subquery() const` | 作为标量子查询（含软删过滤） |
| `db_predicate exists() const` | `EXISTS (...)`（含软删过滤） |
| `db_predicate not_exists() const` | `NOT EXISTS (...)`（含软删过滤） |

**条件、分组、排序与分页**

| 声明 | 说明 |
| --- | --- |
| `db_query_builder& where(const db_predicate& predicate)` | 设置条件 |
| `db_query_builder& and_where(const db_predicate& predicate)` | `AND` 追加条件 |
| `db_query_builder& or_where(const db_predicate& predicate)` | `OR` 追加条件 |
| `db_query_builder& clear_where()` | 清除条件 |
| `db_query_builder& group_by(argument_list<db_expr> expressions)` | 替换 `GROUP BY` |
| `db_query_builder& add_group_by(argument_list<db_expr> expressions)` | 追加 `GROUP BY` |
| `db_query_builder& having(const db_predicate& predicate)` | 设置 `HAVING` |
| `db_query_builder& and_having(const db_predicate& predicate)` | `AND` 追加 `HAVING` |
| `db_query_builder& or_having(const db_predicate& predicate)` | `OR` 追加 `HAVING` |
| `db_query_builder& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_)` | 替换排序为单项 |
| `db_query_builder& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_)` | 追加排序 |
| `db_query_builder& order_by(const db_order_term& term)` | 替换为单项 |
| `db_query_builder& order_by(argument_list<db_order_term> term_list)` | 替换为列表；任一项为空表达式时抛 `std::invalid_argument` 且不改原排序 |
| `db_query_builder& add_order_by(const db_order_term& term)` | 追加单项 |
| `db_query_builder& add_order_by(argument_list<db_order_term> term_list)` | 追加列表 |
| `db_query_builder& clear_order()` | 清除排序 |
| `db_query_builder& distinct(db_set_quantifier quantifier = db_set_quantifier::distinct)` | `DISTINCT`（PostgreSQL `DISTINCT ON` 见 [`pg_query_builder::distinct_on`](#api-db-pg-h)） |
| `db_query_builder& offset(std::optional<query_row_count> count)` | 偏移；`std::nullopt` 清除 |
| `db_query_builder& limit(std::optional<query_row_count> count)` | 行数上限；`std::nullopt` 清除 |
| `db_query_builder& with_deleted(db_soft_delete_filter filter = db_soft_delete_filter::include_deleted) noexcept` | 包含软删行（`include_deleted`）或恢复仅未删除行过滤（`active_only`） |
| `db_query_builder& lock(const db_lock_options& options)` | 设置可移植行锁（PostgreSQL `NO KEY UPDATE` / `KEY SHARE` / `OF` 见 [`pg_query_builder::lock`](#api-db-pg-h)） |
| `db_query_builder& clear_lock()` | 清除行锁 |

**执行**（均 `const`，返回冷任务）

| 声明 | 说明 |
| --- | --- |
| `template <typename output_type = entity_type> task<entity_rows<output_type>> get_many() const` | 多行；`output_type` 为投影时要求显式投影且无预加载 |
| `template <typename output_type = entity_type> task<std::optional<output_type>> get_first() const` | 读取首个根匹配：保留偏移和 `LIMIT 0`，其余情况最多读取一行；无匹配返回 `std::nullopt` |
| `task<db_rows> get_raw_many() const` | 原始结果集 |
| `template <typename output_type = entity_type> task<std::pair<entity_rows<output_type>, db_rows>> get_raw_and_entities() const` | 同一结果集的实体与原始行；允许额外具名列 |
| `template <db_mapped_value scalar_type> task<std::optional<scalar_type>> get_scalar() const` | 首行首列，行数与偏移规则同 `get_first()`；无行或 `NULL` 为 `std::nullopt`，有行但无首列抛 `conversion_error(missing_column)` |
| `template <db_mapped_value scalar_type> task<std::vector<scalar_type>> get_scalars() const` | 每行首列；遇 `NULL` 抛 `conversion_error(unexpected_null)`，有行但无首列抛 `conversion_error(missing_column)` |
| `task<db_stream_result> stream() const requires std::same_as<executor_type, db_executor>` | 流式读取；绑定事务或缓存视图时编译期不可用 |
| `task<std::uint64_t> get_count() const` | 忽略排序、锁与分页的计数；使用 `*_join_and_select` JOIN 装配时按根主键去重 |
| `task<bool> get_exists() const` | 存在性 |
| `template <typename output_type = entity_type> task<std::pair<entity_rows<output_type>, std::uint64_t>> get_many_and_count() const` | 当前页与总数；含写入 CTE 时抛 `std::invalid_argument` |
| `db_statement compile() const` | 按执行器驱动编译最终语句（含软删过滤与预加载改写） |

#### 19.3.6 `template <typename entity_type> class db_write_query_builder final`

由 `update_builder` / `delete_builder` / `insert_builder` 创建。

下表的链式修改方法在左值上返回 `db_write_query_builder&`，在右值上返回 `db_write_query_builder&&`；只能从左值链借用 `query()`。

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder(const db_write_query_builder&) = delete` | 拷贝构造删除：Builder 独占 DML AST |
| `db_write_query_builder& operator=(const db_write_query_builder&) = delete` | 拷贝赋值删除 |
| `db_write_query_builder(db_write_query_builder&&) noexcept = default` | 移动构造 |
| `db_write_query_builder& operator=(db_write_query_builder&&) = delete` | 移动赋值删除：Builder 只能移动构造，不能被另一个 Builder 覆盖 |

**条件与赋值**（`UPDATE` / `DELETE`）

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder& where(const db_predicate& predicate)` | 设置条件；在 `INSERT` Builder 上或条件为空时抛 `std::invalid_argument` |
| `db_write_query_builder& and_where(const db_predicate& predicate)` | `AND` 追加条件；约束同上 |
| `db_write_query_builder& or_where(const db_predicate& predicate)` | `OR` 追加条件；约束同上 |
| `db_write_query_builder& set(const db_assignment& assignment)` | 单个赋值；列须为可写实体列且表达式非空 |
| `db_write_query_builder& set(argument_list<db_assignment> assignment_list)` | 批量赋值，全部校验与导入完成后才发布；空列表抛 `std::invalid_argument`；重复列以最后一次为准 |
| `db_write_query_builder& set(const entity_type& changes)` | 写入 `changes` 中已变脏（`is_dirty<name>()`）的可写列；无脏列且实体无盖章列时抛 `std::invalid_argument` |

**关联来源**（仅 MariaDB `UPDATE/DELETE ... JOIN` 可移植连接；PostgreSQL `UPDATE ... FROM` / `DELETE ... USING` 与表函数连接见 [`pg_write_query_builder`](#api-db-pg-h)）

| 声明 | 说明 |
| --- | --- |
| `template <typename joined_type> db_write_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {})` | 连接实体表 |
| `template <typename source, typename source_executor> db_write_query_builder& join(db_join_type type, const db_query_builder<source, source_executor>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接读 Builder 子查询 |
| `db_write_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接无实体子查询 |
| `db_write_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {})` | 连接 CTE |

**插入**（仅 `insert_builder` 创建的 Builder，否则抛 `std::invalid_argument`）

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder& values(const entity_type& entity)` | 追加一行 |
| `db_write_query_builder& values(std::initializer_list<entity_type> entities)` | 追加多行 |
| `db_write_query_builder& values(std::span<const entity_type> entities)` | 追加多行；列按首次出现的批次合并，缺失字段补 `DEFAULT`；空批次抛 `std::invalid_argument`；失败批次不改变已有 SQL |
| `template <typename source, typename source_executor> db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source, source_executor>& source_value)` | `INSERT ... SELECT`；目标列须为可写实体列；非通配投影时源列数须等于目标列数 |
| `db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query& source_value)` | 以 `SELECT` 查询为来源 |
| `db_write_query_builder& on_conflict(const db_conflict_options& options)` | 冲突处理（默认 `SET` 为已插入的可冲突更新列，并盖章） |

**CTE、RETURNING 与执行**

| 声明 | 说明 |
| --- | --- |
| `template <typename source_type> requires { source.query() } -> const db_query& db_write_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {})` | 以有 `query()` 的源定义 CTE |
| `db_write_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {})` | 以 `db_query` 定义 CTE |
| `db_write_query_builder& with(std::string_view name, const db_values_builder& values)` | `VALUES` CTE（`[NOT] MATERIALIZED` 见 [`pg_write_query_builder::with`](#api-db-pg-h)） |
| `db_write_query_builder& returning(argument_list<db_selection> field_list = {})` | 空列表返回全部实体列；否则显式投影（裸列名须为实体列）。MariaDB 需 ≥ 10.5 且 `UPDATE ... RETURNING` 仅 PostgreSQL |
| `task<db_exec_result> execute() const` | 执行；`UPDATE` / `DELETE` 无条件时抛 `std::invalid_argument` |
| `template <typename output_type = entity_type> task<entity_rows<output_type>> get_many() const` | 映射 `RETURNING`；未调用 `returning` 抛 `std::invalid_argument`；投影类型要求显式投影 |
| `template <typename output_type = entity_type> task<std::optional<output_type>> get_first() const` | 映射首行 |
| `task<db_rows> get_raw_many() const` | 原始 `RETURNING` 行 |
| `template <db_mapped_value scalar_type> task<std::optional<scalar_type>> get_scalar() const` | 首行首列，语义同读 Builder |
| `template <db_mapped_value scalar_type> task<std::vector<scalar_type>> get_scalars() const` | 每行首列，`NULL` 抛 `conversion_error` |
| `db_statement compile() const` | 校验后按驱动编译 |
| `const db_query& query() const&` | 校验后借出完整 DML AST（含 `RETURNING` 与参数） |
| `const db_query& query() const&& = delete` | 删除：临时 Builder 借出的 AST 会悬垂，先保存为具名 Builder |

---

<a id="db-redis"></a>

## 20. Redis、RediSearch ORM 与 Redis Session

本章覆盖 Redis 客户端（配置叶子头、纯同步值与命令选项叶子头、连接池、类型化命令表、pipeline/事务、阻塞读、Streams、独立客户端与宿主绑定）、Pub/Sub 独占订阅会话、纯同步 RediSearch HASH 实体与谓词叶子头、RediSearch 索引与仓储 ORM，以及 Redis Session 存储中间件。全部 10 个头（`"ruvia/redis_pipeline.h"`、`"ruvia/redis_executor.h"`、`"ruvia/redis_client.h"`、`"ruvia/redis_installer.h"`、`"ruvia/redis_value.h"`、`"ruvia/redis_subscription.h"`、`"ruvia/redis_entity.h"`、`"ruvia/redis_repository.h"`、`"ruvia/redis_config.h"`、`"ruvia/redis_session.h"`）均仅在 `RUVIA_ENABLE_REDIS` 下安装；`ruvia::web` 以 `PUBLIC` 方式传播该宏。
注册入口为 `host.install(ruvia::use_redis(...))`（`"ruvia/redis_installer.h"`，见 [20.1.8](#api-redis-executor-h)），请求/Worker 内取句柄为 [`ruvia::redis(host)`](#api-redis-executor-h)，借给 `router` / `test_app` 使用 `target.install(ruvia::bind_client(client, alias))`。Redis 会话后端见 [`"ruvia/redis_session.h"`](#api-redis-session-h)（通用会话契约见 [`"ruvia/session.h"`](#api-session-h)）；共享的 `backend_error_code`、`conversion_error`、`order_direction`、`query_row_count`、`entity_rows` 定义于 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)。

<a id="api-redis-executor-h"></a>

### 20.1 Redis 执行 API —— 命令表、批处理、执行器、独立客户端与宿主绑定

按职责拆分 4 个公开头（全部受 `#ifdef RUVIA_ENABLE_REDIS` 保护）：
- [`"ruvia/redis_pipeline.h"`](../ruvia-web/include/ruvia/redis_pipeline.h)：`redis_direct_unpackable`、`redis_watched_callback`、`redis_command_set`、`redis_batch_slot_t`、`redis_pipeline`、`redis_transaction`、`redis_watch_session` 与 `redis_watch_queue`；
- [`"ruvia/redis_executor.h"`](../ruvia-web/include/ruvia/redis_executor.h)：`redis_executor`（公开包含 `"ruvia/redis_pipeline.h"`、`"ruvia/redis_config.h"` 与 `"ruvia/redis_value.h"`；仅前向声明 `redis_subscription`、`redis_search_mapping` 与 `redis_repository`）；
- [`"ruvia/redis_client.h"`](../ruvia-web/include/ruvia/redis_client.h)：独立客户端 `redis_client`；
- [`"ruvia/redis_installer.h"`](../ruvia-web/include/ruvia/redis_installer.h)：宿主安装器与自由函数 `redis_installer`、`use_redis`、`clear_redis` 与 `redis(host)`。

示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 20.1.1 定位要点

- **两层连接池与共享自动流水线**：每个 worker 每个别名维护 `pool_size_per_worker_` 条常规连接（同 Worker 并发普通命令在符合条件时经有界自动流水线共享池化连接、FIFO 派发回复并静默吸收中间取消成员的孤儿回复；显式 `pipeline()`、`multi()` `MULTI/EXEC` 批次与 `in_watched_transaction()` 乐观锁事务各自独占一条常规池连接租约）与 `blocking_pool_size_per_worker_` 条按需建连的阻塞连接；阻塞命令只走阻塞池，不占用常规连接。
- **唯一命令表**：类型化命令只声明于 `redis_command_set<surface_type>`；`redis_executor` 与 `redis_watch_session` 继承后逐条 `co_await` 并解码，`redis_pipeline` / `redis_transaction` 与 `redis_watch_queue` 继承后入队并返回自身。
- **执行器专有**：`command<T>`（原始命令与无中间树直通流式解码，另亦提供于 `redis_watch_session`）、`in_watched_transaction`、`blpop`、`brpop`、`xread`、`xread_group`、`pipeline`、`multi`、`subscription`、`repository`、`with_options`、`worker` 只在 `redis_executor` 上；阻塞读与订阅不进入批处理。
- **参数所有权**：每个命令入口在返回前把全部参数编码进操作或批处理自有存储；`std::string_view` / span 只需活过调用本身。
- **发送存储**：单条预编码命令（含订阅命令）直接移交连接写缓冲；写出完成后按水位回收。
- **结果自有**：类型化结果使用标准字符串与容器，独立于句柄、客户端与回复缓冲；唯一例外是 `redis_pubsub_event` 的文本，借用订阅的当前回复。
- **能力作用域**：`redis_executor`、`redis_pipeline`、`redis_transaction`、`redis_watch_session`、`redis_subscription`、`redis_repository` 都是绑定 worker 与专属操作作用域的能力；作用域结束后再使用（含对逃逸冷任务 `co_await`）确定性抛 `std::logic_error`。
- **常量性与值类别约束**：执行器的全部池化命令、原始命令、阻塞命令与工厂均可经 `const` 句柄调用；`redis_pipeline` / `redis_transaction`、`redis_watch_session` 与 `redis_watch_queue` 的命令入口为可变成员（`const` 实例不可调用），且不可移动的 `redis_watch_session` 与 `redis_watch_queue` 仅提供可变左值 `& RUVIA_LIFETIMEBOUND` 命令重载（不支持右值调用）。

#### 20.1.2 使用指引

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

**有界等待规则**

| 场景 | 要求 | 违例 |
| --- | --- | --- |
| `redis_block_wait::indefinitely()`（`blpop` / `brpop` / `xread` / `xread_group`） | 句柄的 `operation_options` 有有限 `timeout_` 或可停止的 `stop_token_`（请求句柄自带请求取消） | 调用处抛 `std::invalid_argument` |
| 原始 `command()` 中的阻塞命令（`BLPOP`、`BRPOP`、`BRPOPLPUSH`、`BLMOVE`、`BLMPOP`、`BZMPOP`、`BZPOPMIN`、`BZPOPMAX`、含 `BLOCK` 的 `XREAD` / `XREADGROUP`） | 同上；自动走阻塞池 | 同上 |
| `subscription()` | 同上 | 同上 |
| pipeline 中的 `WAIT` / `WAITAOF` | 继承的选项有 `timeout_` 或可停止令牌 | 同上 |
| 有限阻塞等待 | 回复期限 = Redis 等待时长 + 1 秒宽限，自命令写出时起算；取池槽（`acquire_timeout_`）与懒建连（`connect_timeout_`）不消耗该窗口；阻塞池不继承 `command_timeout_` | — |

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
- **exec 语义**：`exec() &&` 同步消费 builder 后返回 lazy 任务，任务独立拥有全部命令；结果按入队顺序为原始 `redis_value`，每个元素与执行器上同名命令解码前的回复一致。
- **pipeline 驱动**：仅在链接两个不同且可停止的取消源时保留包装协程；其他情况直接进入连接池任务。
- **pipeline 错误**：整批共用普通池一次租约与同一连接；命令级错误回复保留在对应 `redis_value`（`kind_type::error_reply`），其余回复照常读取。
- **transaction 错误**：`MULTI` / 排队 / `EXEC` 阶段任一错误回复抛 `redis_error(command_failed)`（消息含回复序号）；返回 `EXEC` 数组的元素，执行期错误仍以 `kind_type::error_reply` 元素出现。
- **屏障范围**：`WAIT` / `WAITAOF` 只保护同一 pipeline 中位于其前的写入，不保护此前独立调用的写入；`WAITAOF` 写作 `.command("WAITAOF", "1", "1", "1000")`，检查返回数组的本地与副本 fsync 计数。
- **屏障超时**：整批继承 `operation_options` 的总超时与取消；普通池 `command_timeout_` 仍约束整批写出与全部回复，不因屏障停用或逐条重启；Redis 参数里的 `0` 只表示服务端无限等待，不绕过客户端限制。
- **屏障结果**：服务端超时仍返回计数（可能小于目标），不抛超时；先检查写入回复，再检查计数。
- **事务内屏障**：`redis_transaction` 拒绝 `WAIT` / `WAITAOF`（Redis 在 `MULTI` 内不阻塞等待）。
- **一致性边界**：`WAIT` / `WAITAOF` 提升持久性，不使 Redis 成为强一致存储；参见 [WAIT](https://redis.io/docs/latest/commands/wait/)、[WAITAOF](https://redis.io/docs/latest/commands/waitaof/)。
- **失败处理**：超时、取消、传输或协议失败关闭该连接并释放租约，残留回复不交给后续操作；已完成写入不回滚。

**`command<T>()` 直通流式解码与乐观锁事务 `in_watched_transaction`**

```cpp
// 跳过中间 redis_value 树，直接从 RESP 流解包为强类型容器或标量
auto score_map = co_await ruvia::redis(c).command<std::unordered_map<std::string, double>>(
    "ZRANGE", "leaderboard", "0", "9", "WITHSCORES");

// WATCH + 读后判条件 + MULTI ... EXEC 乐观锁事务（冲突中止时返回 std::nullopt / false）
auto updated = co_await ruvia::redis(c).in_watched_transaction("wallet:42",
    [](ruvia::redis_watch_session& tx) -> ruvia::task<std::int64_t> {
        const auto raw = co_await tx.get("wallet:42");
        const auto next = (raw ? std::stoll(*raw) : 0) + 10;
        tx.queue().set("wallet:42", std::to_string(next));
        co_return next;
    });
```

- **直通流式解码**：`command<T>(...)` 在显式指定 `T != redis_value`（满足公开概念 `redis_direct_unpackable<T>`：`void`、拥有型标量、`std::pair`、`redis_key_value`、`redis_scored_value`、`std::vector`、关联映射及顶层 `std::optional`）时，直接从 RESP 线流逐 token 解码到目标类型，不分配中间 `redis_value` 树；遇到服务端错误回复抛 `redis_error(command_failed)`，回复形状不符（或非 `std::optional` 遇到 `nil`）抛 `redis_error(protocol_error)`，**标量文本格式非法、整数/浮点溢出目标类型范围或布尔整数非 `0`/`1` 抛 `conversion_error`（`invalid_format` / `out_of_range`）**；浮点直通解包（`command<float/double>()` 及其容器元素）支持 `"inf"`、`"+inf"`、`"-inf"`、`"nan"`。
- **乐观锁事务**：`in_watched_transaction(keys, fn)` 在返回冷任务/入队前同步校验 `keys` 非空且命令不含连接状态控制命令、阻塞命令或 `WAIT`/`WAITAOF`（违例立即抛 `std::invalid_argument`）；执行时独占一条常规池连接并建立本次会话专属的子 `capability_scope` 与单在途操作车道守卫（`acquire_lane`）：先发 `WATCH <keys...>`，再运行 `fn(tx)`（直接调 `tx.get(...)` / `tx.command<T>(...)` 在该连接上即时执行，同会话并发启动多条在途命令立即抛 `std::logic_error`；回调退出时先 `tx.invalidate()` 再 `co_await scope.close_and_join()`，任何逃逸到回调外的未启动冷任务之后 `co_await` 确定性抛 `std::logic_error`）；经 `tx.queue()`（`redis_watch_queue`）排队的命令在回调正常返回后统一以 `MULTI ... EXEC` 提交（若队列为空则自动发送 `UNWATCH` 归还干净连接，无返回值版返 `true`、有返回值版正常返回 `std::optional<R>`）；若被监视键并发修改导致 `EXEC` 返回 `nil` 中止，对 `task<void>` 回调返回 `false`、对 `task<R>` 回调返回 `std::nullopt`；回调或执行抛异常时，仅在 `WATCH` 已激活且连接仍干净空闲时尝试发 `UNWATCH` 回收连接，一旦 `UNWATCH` 失败、超时、取消、I/O 异常或连接已污染，**立即断连淘汰后再释放池槽位**并重抛原异常。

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
ruvia::redis_client client(loop, config);     // 同步校验并拥有配置，不发起 I/O
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto redis = client.executor();               // 复用该句柄执行一串命令
co_await redis.set("k", "v");
client.request_stop();
co_await client.shutdown();
```

- **建连预算**：`connect(options)` 在调用处拥有选项，返回 lazy、单次启动、worker 亲和的任务；相对预算从被等待时开始，覆盖全部常规连接的 DNS、凭据／默认 CA 准备、TCP/TLS、`AUTH`、`HELLO`（若配置 `protocol_version_`）与 `SELECT`；配置超时仍生效。构造／注册不读取凭据；成功后复用不可变 TLS 快照，已启动准备须 join 后才返回超时／取消，详见 [11.1](#api-client-transport-config-h)。
- **就绪前置**：`executor()` 须在绑定事件循环上、`connect()` 完成后调用，否则抛 `std::logic_error`。
- **默认取消**：`executor()` 返回的句柄不带操作选项，但以客户端生命周期令牌作为默认取消，因此无限阻塞与订阅无需额外令牌；`with_options()` 提供的令牌会替换它，客户端关闭仍独立取消全部池与订阅。
- **停止与回收**：`request_stop()` 立即、非阻塞、线程安全，socket I/O 只在绑定循环上执行；在绑定循环上 `co_await shutdown()` 取消并等待全部已启动操作与能力作用域退休。
- **结果寿命**：命令结果可跨客户端退休与销毁保存；`redis_pubsub_event` 文本除外。
- **借给路由与测试**：`target.install(ruvia::bind_client(client, alias))`（见 [4.5](#api-worker-capability-h)）把同 Worker 的独立客户端按别名借给独立 [`router`](#api-router-h) 或 [`test_app`](#api-test-app-h)；客户端须活过全部相关请求。

**建连握手顺序、ACL `nopass`、凭据擦除与错误脱敏**：每条新连接固定按 **`TCP 建连` $\rightarrow$ `可选 TLS 握手（无 ALPN）` $\rightarrow$ `AUTH` $\rightarrow$ `HELLO 2/3` $\rightarrow$ `SELECT`** 顺序完成握手：
1. 只要 `username_` 或 `password_` **任一非空**即发送 `AUTH`：`username_` 为空发 `AUTH <password>`；`username_` 非空（**含 `password_` 为空的 ACL `nopass` 用户**）发 `AUTH <username> <password>`，绝不静默退回 `default` 用户，并确保开启保护或 ACL 的 Redis 6+ 服务端不会以 `NOAUTH` 拒绝后续 `HELLO`。序列化后的认证请求在写出完毕（含异常栈展开）后立即经 **`OPENSSL_cleanse` 清零擦除发送缓冲中的凭据明文**；
2. 配置了 `redis_config::protocol_version_`（构造/注册期同步校验属于 `{resp2, resp3}`，非法枚举底层值立即抛 `std::invalid_argument`）时，在 `AUTH` 之后发送 `HELLO 2` 或 `HELLO 3` 并校验返回的协议映射；未设置时不发送 `HELLO`（保持与不支持 `HELLO` 命令的服务端兼容）；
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

- **原始回复不抛**：默认 `redis_executor::command()`（返回 `redis_value`）、`eval`、`eval_sha` 与 batch `exec()` 把服务端错误保留为 `kind_type::error_reply` 的 `redis_value`，由调用方检查；显式指定 `command<T>()`（`T != redis_value`）时服务端错误直接抛 `redis_error(command_failed)`。
- **参数误用**：各命令条目标注的参数误用（空键/字段列表、非正 TTL、NaN 分数、非法枚举值）在调用处同步抛 `std::invalid_argument`。

#### 20.1.3 依赖叶子头与执行器概念

- 连接配置 `redis_config` 定义于叶子头 [`"ruvia/redis_config.h"`](#api-redis-config-h)（本头包含之），完整字段与校验规则见 [20.6](#api-redis-config-h)。
- 命令选项、脚本、结果与回复值类型（`redis_block_wait`、`redis_set_*`、`redis_scan_*`、`redis_stream_*`、`redis_ttl`、`redis_key_value`、`redis_scored_value`、`redis_error`、`redis_value`、`redis_script`、`redis_compiled_command`、`redis_argument*`）定义于纯同步叶子头 [`"ruvia/redis_value.h"`](#api-redis-value-h)（本头包含之），完整接口见 [20.2](#api-redis-value-h)。
- Pub/Sub 会话 `redis_subscription` 与事件类型定义于 [`"ruvia/redis_subscription.h"`](#api-redis-subscription-h)（本头仅前向声明 `class redis_subscription;`，使用 `subscription()` 时显式包含该头），完整接口见 [20.3](#api-redis-subscription-h)。

**执行器概念与回调结果别名**：

| 概念 / 类型别名 | 约束定义与支持类型 |
| --- | --- |
| `template <typename t_type> concept redis_direct_unpackable` | `command<T>()` 直通流式解包目标约束，精确支持 6 大类拥有型目标：<br>1. `void`；<br>2. 拥有型标量：`bool`、非 `bool`/非字符整数、`float` / `double`、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`（显式排除 `redis_value`、`std::string_view`、`borrowed_text`）；<br>3. 二元组与带分值项：`std::pair<K, V>`（两侧为上述标量或 `std::optional<标量>`）、`redis_key_value`、`redis_scored_value`；<br>4. 连续数组 `std::vector<E>`：`E` 为上述标量、`std::optional<标量>` 或二元组/带分值项（如 `std::vector<std::string>`、`std::vector<std::optional<std::string>>`）；<br>5. 关联映射（支持 `.clear()` 与 `.emplace(k, v)`）：`key_type` 为拥有型标量、`mapped_type` 为标量或 `std::optional<标量>`；<br>6. 顶层 `std::optional<inner>`（`inner` 为上述任一非 `void` 类型） |
| `template <typename fn_type> concept redis_watched_callback`<br>`template <redis_watched_callback fn_type> using redis_watched_result_t` | `std::move_constructible<fn_type> && std::invocable<fn_type&, redis_watch_session&>` 且返回 `task<R>`；`redis_watched_result_t<fn_type>` 在 `R = void` 时为 `bool`，否则为 `std::optional<R>` |

#### 20.1.4 类型化命令表 `redis_command_set<surface_type>`

`template <typename surface_type> class redis_command_set` 是 `redis_executor`、`redis_pipeline` / `redis_transaction`、`redis_watch_session` 与 `redis_watch_queue` 四个命令面的公共基类；构造、拷贝、移动与析构均为 `protected`，用户不能直接构造。命令成员由头内临时宏生成，宏在头内 `#undef`，不属于用户接口。

**生成规则**：头内命令表宏按 `surface_type` 的所有权与可移动性分类生成受限的重载集合；其中 `reply<R>` 在 `redis_executor` / `redis_watch_session` 上是 `task<R>`，在 `redis_pipeline` / `redis_transaction`（下文记作 `batch_type`）上是 `batch_type&`，在 `redis_watch_queue` 上是 `redis_watch_queue&`：

| `surface_type` | 生成的公开签名 | 值类别与生命期契约 |
| --- | --- | --- |
| `redis_executor` | `[[nodiscard]] task<R> name(params) const` | `const` 成员，左值/右值执行器均可调用；返回拥有参数且绑定句柄作用域的冷任务 |
| `redis_watch_session` | `[[nodiscard]] task<R> name(params) & RUVIA_LIFETIMEBOUND` | 仅可变左值可调用，绑定本次乐观锁会话专属 `capability_scope` |
| `redis_watch_queue` | `redis_watch_queue& name(params) & RUVIA_LIFETIMEBOUND` | 仅可变左值可入队并返回自身引用 |
| `redis_pipeline` / `redis_transaction`（`batch_type`） | `batch_type& name(params) & RUVIA_LIFETIMEBOUND`<br>`batch_type&& name(params) && RUVIA_LIFETIMEBOUND` | 可变左值与临时右值链均可入队并保持原值类别 |

下文各族表格中的每条命令均按上表规则在四个命令面上展开（表格首列以基础签名 `reply<R> name(params)` 记述）：

- **batch 回复**：batch 上不解码；`exec()` 结果中对应元素是该命令的原始 `redis_value`。
- **结果为 `void`**：执行器与乐观锁事务返回 `task<void>`，`OK` / `PONG` 以外的状态回复抛 `redis_error(command_failed)`。
- **类型化解码失败**：错误回复抛 `redis_error(command_failed)`；种类或形状不符、字符串数组中出现 nil、布尔回复不是 `0`/`1` 抛 `redis_error(protocol_error)`。允许缺失值的命令以 `std::optional` 表示 nil。

**连接与服务端信息**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<void> ping()` | `PING`，期望 `PONG` |
| `reply<std::string> ping(std::string_view message)` | `PING message`，返回回显 |
| `reply<std::string> info(std::string_view section = {})` | `INFO [section]`，返回服务端信息文本 |

**String**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::optional<std::string>> get(std::string_view key)` | `GET`；键不存在为 `std::nullopt` |
| `reply<std::vector<std::optional<std::string>>> mget(std::span<const std::string_view> keys)` | `MGET`；位置与键一一对应；空列表抛 `std::invalid_argument` |
| `reply<redis_set_result> set(std::string_view key, std::string_view value, redis_set_options options = {})` | `SET`，选项见 [20.2.1](#api-redis-value-h) |
| `reply<void> mset(std::span<const std::pair<std::string_view, std::string_view>> items)` | `MSET`；空列表抛 `std::invalid_argument` |
| `reply<std::optional<std::string>> get_del(std::string_view key)` | `GETDEL` |
| `reply<std::int64_t> append(std::string_view key, std::string_view value)` | `APPEND`；返回新长度 |
| `reply<std::int64_t> strlen(std::string_view key)` | `STRLEN` |
| `reply<std::int64_t> incr(std::string_view key)` | `INCR`；返回新值 |
| `reply<std::int64_t> incr_by(std::string_view key, std::int64_t value)` | `INCRBY` |
| `reply<std::int64_t> decr(std::string_view key)` | `DECR` |
| `reply<std::int64_t> decr_by(std::string_view key, std::int64_t value)` | `DECRBY` |

**Key**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> del(std::string_view key)` | `DEL`；返回删除数 |
| `reply<std::int64_t> del(std::span<const std::string_view> keys)` | `DEL k1 k2 …`；空列表抛 `std::invalid_argument` |
| `reply<std::int64_t> unlink(std::string_view key)` | `UNLINK` |
| `reply<std::int64_t> unlink(std::span<const std::string_view> keys)` | `UNLINK k1 k2 …`；空列表抛 `std::invalid_argument` |
| `reply<bool> exists(std::string_view key)` | `EXISTS` |
| `reply<bool> touch(std::string_view key)` | `TOUCH`；键存在时为 `true` |
| `reply<std::string> type(std::string_view key)` | `TYPE`；如 `"string"`、`"hash"`、`"none"` |
| `reply<void> rename(std::string_view key, std::string_view new_key)` | `RENAME` |
| `reply<bool> rename_nx(std::string_view key, std::string_view new_key)` | `RENAMENX`；目标已存在时为 `false` |
| `reply<bool> expire(std::string_view key, timeout_duration ttl)` | `EXPIRE`；正小数秒向上取整，非正 `ttl` 抛 `std::invalid_argument` |
| `reply<bool> pexpire(std::string_view key, timeout_duration ttl)` | `PEXPIRE`；正小数毫秒向上取整，非正 `ttl` 抛 `std::invalid_argument` |
| `reply<bool> expire_at(std::string_view key, std::chrono::system_clock::time_point expires_at)` | 以 `PEXPIREAT` 发送，时间点向上取整到毫秒 |
| `reply<bool> persist(std::string_view key)` | `PERSIST`；移除了 TTL 时为 `true` |
| `reply<redis_ttl> ttl(std::string_view key)` | `TTL`（秒精度） |
| `reply<redis_ttl> pttl(std::string_view key)` | `PTTL`（毫秒精度） |

**Hash**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::optional<std::string>> hget(std::string_view key, std::string_view field)` | `HGET` |
| `reply<std::int64_t> hset(std::string_view key, std::string_view field, std::string_view value)` | `HSET`；返回新增字段数 |
| `reply<std::int64_t> hset(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields)` | `HSET key f1 v1 …`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::span<const std::string_view> fields)` | `HMGET`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<redis_key_value>> hget_all(std::string_view key)` | `HGETALL` |
| `reply<std::int64_t> hdel(std::string_view key, std::string_view field)`<br>`reply<std::int64_t> hdel(std::string_view key, std::span<const std::string_view> fields)` | `HDEL`（单字段或批量字段；空列表抛 `std::invalid_argument`） |
| `reply<bool> hexists(std::string_view key, std::string_view field)` | `HEXISTS` |
| `reply<std::int64_t> hlen(std::string_view key)` | `HLEN` |
| `reply<std::vector<std::string>> hkeys(std::string_view key)` | `HKEYS` |
| `reply<std::vector<std::string>> hvals(std::string_view key)` | `HVALS` |
| `reply<std::int64_t> hincr_by(std::string_view key, std::string_view field, std::int64_t value)` | `HINCRBY` |

**List**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> lpush(std::string_view key, std::string_view value)`<br>`reply<std::int64_t> lpush(std::string_view key, std::span<const std::string_view> values)` | `LPUSH`（单值或批量值；空列表抛 `std::invalid_argument`）；返回新长度 |
| `reply<std::int64_t> rpush(std::string_view key, std::string_view value)`<br>`reply<std::int64_t> rpush(std::string_view key, std::span<const std::string_view> values)` | `RPUSH`（单值或批量值；空列表抛 `std::invalid_argument`） |
| `reply<std::optional<std::string>> lpop(std::string_view key)` | `LPOP` |
| `reply<std::optional<std::string>> rpop(std::string_view key)` | `RPOP` |
| `reply<std::int64_t> llen(std::string_view key)` | `LLEN` |
| `reply<std::vector<std::string>> lrange(std::string_view key, std::int64_t start, std::int64_t stop)` | `LRANGE` |
| `reply<std::optional<std::string>> lindex(std::string_view key, std::int64_t index)` | `LINDEX` |
| `reply<void> lset(std::string_view key, std::int64_t index, std::string_view value)` | `LSET` |
| `reply<void> ltrim(std::string_view key, std::int64_t start, std::int64_t stop)` | `LTRIM` |
| `reply<std::int64_t> lrem(std::string_view key, std::int64_t count, std::string_view value)` | `LREM` |

**Set**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> sadd(std::string_view key, std::string_view member)`<br>`reply<std::int64_t> sadd(std::string_view key, std::span<const std::string_view> members)` | `SADD`（单成员或批量成员；空列表抛 `std::invalid_argument`） |
| `reply<std::int64_t> srem(std::string_view key, std::string_view member)`<br>`reply<std::int64_t> srem(std::string_view key, std::span<const std::string_view> members)` | `SREM`（单成员或批量成员；空列表抛 `std::invalid_argument`） |
| `reply<std::vector<std::string>> smembers(std::string_view key)` | `SMEMBERS` |
| `reply<std::int64_t> scard(std::string_view key)` | `SCARD` |
| `reply<bool> sis_member(std::string_view key, std::string_view member)` | `SISMEMBER` |
| `reply<std::optional<std::string>> spop(std::string_view key)` | `SPOP` |
| `reply<std::optional<std::string>> srand_member(std::string_view key)` | `SRANDMEMBER` |
| `reply<std::vector<std::string>> sinter(std::span<const std::string_view> keys)` | `SINTER`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::string>> sunion(std::span<const std::string_view> keys)` | `SUNION`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::string>> sdiff(std::span<const std::string_view> keys)` | `SDIFF`；空列表抛 `std::invalid_argument` |

**Sorted Set**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> zadd(std::string_view key, double score, std::string_view member)`<br>`reply<std::int64_t> zadd(std::string_view key, std::span<const std::pair<double, std::string_view>> items)` | `ZADD`（单成员或批量 `(score, member)`，空列表或 NaN 抛 `std::invalid_argument`；无穷分数编码为 `+inf` / `-inf`） |
| `reply<std::int64_t> zrem(std::string_view key, std::string_view member)`<br>`reply<std::int64_t> zrem(std::string_view key, std::span<const std::string_view> members)` | `ZREM`（单成员或批量成员；空列表抛 `std::invalid_argument`） |
| `reply<std::vector<std::string>> zrange(std::string_view key, std::int64_t start, std::int64_t stop)` | `ZRANGE`（按索引） |
| `reply<std::vector<redis_scored_value>> zrange_with_scores(std::string_view key, std::int64_t start, std::int64_t stop)` | `ZRANGE … WITHSCORES` |
| `reply<std::optional<double>> zscore(std::string_view key, std::string_view member)` | `ZSCORE` |
| `reply<std::int64_t> zcard(std::string_view key)` | `ZCARD` |
| `reply<std::int64_t> zcount(std::string_view key, double min, double max)` | `ZCOUNT`（闭区间；边界编码同 `zadd`） |

**游标迭代**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<redis_scan_result> scan(redis_scan_options options = {})` | `SCAN cursor [MATCH p] [COUNT n]` |
| `reply<redis_hscan_result> hscan(std::string_view key, redis_scan_options options = {})` | `HSCAN` |
| `reply<redis_scan_result> sscan(std::string_view key, redis_scan_options options = {})` | `SSCAN` |
| `reply<redis_zscan_result> zscan(std::string_view key, redis_scan_options options = {})` | `ZSCAN` |

**脚本**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<redis_value> eval(std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {})` | `EVAL script numkeys keys… args…`；原样返回回复（错误回复不抛） |
| `reply<redis_value> eval_sha(std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {})` | `EVALSHA`；原样返回回复（`NOSCRIPT` 以错误值返回） |
| `reply<std::string> script_load(std::string_view script)` | `SCRIPT LOAD`；返回 SHA1 |
| `reply<std::vector<bool>> script_exists(std::span<const std::string_view> sha1s)` | `SCRIPT EXISTS`；空列表抛 `std::invalid_argument` |

**Pub/Sub 发布**

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> publish(std::string_view channel, std::string_view payload)` | `PUBLISH`；返回接收者数 |

**可变参数重载**：以下模板把多个文本实参收集为 span 后转调对应 span 重载（按前表四类命令面的 `const` / `& RUVIA_LIFETIMEBOUND` / `&& RUVIA_LIFETIMEBOUND` 规则展开）；公开概念 `redis_argument_pack<args_type...>` 要求实参个数大于零且每个实参（`arg_type&&`）可转换为 `std::string_view`，`redis_pair_argument_pack<args_type...>` 另要求个数为偶数。`std::string` 临时对象安全——调用返回前已复制。span 不可转换为 `std::string_view`，因此不会误选这些重载。

| 基础声明（按 6.1.4 生成规则在四个命令面展开） | 实参约束 | 命令与转调 |
| --- | --- | --- |
| `template <typename... keys_type> requires redis_argument_pack<keys_type...> reply<std::vector<std::optional<std::string>>> mget(keys_type&&... keys)` | 至少 1 个 | `MGET`，转调 `mget(span)` |
| `template <typename... keys_type> requires (redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) reply<std::int64_t> del(keys_type&&... keys)` | 至少 2 个（单键用 `del(std::string_view)`） | `DEL`，转调 `del(span)` |
| `template <typename... keys_type> requires (redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) reply<std::int64_t> unlink(keys_type&&... keys)` | 至少 2 个（单键用 `unlink(std::string_view)`） | `UNLINK`，转调 `unlink(span)` |
| `template <typename... args_type> requires redis_pair_argument_pack<args_type...> reply<void> mset(args_type&&... args)` | 非零偶数个，按 键, 值, 键, 值… 交替 | `MSET`，转调 `mset(span<pair>)` |
| `template <typename... args_type> requires (redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4) reply<std::int64_t> hset(std::string_view key, args_type&&... args)` | 字段-值实参至少 4 个且为偶数（2 个用三参 `hset`） | `HSET`，转调 `hset(key, span<pair>)` |
| `template <typename... fields_type> requires redis_argument_pack<fields_type...> reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, fields_type&&... fields)` | 字段至少 1 个 | `HMGET`，转调 `hmget(key, span)` |
| `template <typename... fields_type> requires (redis_argument_pack<fields_type...> && sizeof...(fields_type) >= 2) reply<std::int64_t> hdel(std::string_view key, fields_type&&... fields)` | 字段至少 2 个（单字段用二参 `hdel`） | `HDEL`，转调 `hdel(key, span)` |
| `template <typename... values_type> requires (redis_argument_pack<values_type...> && sizeof...(values_type) >= 2) reply<std::int64_t> lpush/rpush(std::string_view key, values_type&&... values)` | 值至少 2 个（单值用二参 `lpush`/`rpush`） | `LPUSH` / `RPUSH`，转调 `span` 重载 |
| `template <typename... members_type> requires (redis_argument_pack<members_type...> && sizeof...(members_type) >= 2) reply<std::int64_t> sadd/srem/zrem(std::string_view key, members_type&&... members)` | 成员至少 2 个（单成员用二参重载） | `SADD` / `SREM` / `ZREM`，转调 `span` 重载 |
| `template <typename... keys_type> requires redis_argument_pack<keys_type...> reply<std::vector<std::string>> sinter(keys_type&&... keys)` | 至少 1 个 | `SINTER`，转调 `sinter(span)` |
| `template <typename... keys_type> requires redis_argument_pack<keys_type...> reply<std::vector<std::string>> sunion(keys_type&&... keys)` | 至少 1 个 | `SUNION`，转调 `sunion(span)` |
| `template <typename... keys_type> requires redis_argument_pack<keys_type...> reply<std::vector<std::string>> sdiff(keys_type&&... keys)` | 至少 1 个 | `SDIFF`，转调 `sdiff(span)` |
| `template <typename... sha1s_type> requires redis_argument_pack<sha1s_type...> reply<std::vector<bool>> script_exists(sha1s_type&&... sha1s)` | 至少 1 个 | `SCRIPT EXISTS`，转调 `script_exists(span)` |

- **奇数个配对实参**：`mset` / `hset` 的配对实参个数为奇数（如 `mset("a", "1", "b")`）时不满足约束，编译期拒绝，而非留给服务端报错。

**删除的花括号列表重载**：以下 `const = delete` 重载拒绝 `std::initializer_list` 实参，花括号列表调用编译失败。

| 声明 | 说明 |
| --- | --- |
| `reply<std::vector<std::optional<std::string>>> mget(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `mget({…})` 花括号列表；改用可变参数 `mget(…)` 或具名数组转 span |
| `reply<void> mset(std::initializer_list<std::pair<std::string_view, std::string_view>> items) const = delete` | 拒绝 `mset({…})` 花括号列表；改用可变参数 `mset(…)` 或具名数组转 span |
| `reply<std::int64_t> del(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `del({…})` 花括号列表；改用可变参数 `del(…)` 或具名数组转 span |
| `reply<std::int64_t> unlink(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `unlink({…})` 花括号列表；改用可变参数 `unlink(…)` 或具名数组转 span |
| `reply<std::int64_t> hset(std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> fields) const = delete` | 拒绝 `hset({…})` 花括号列表；改用可变参数 `hset(…)` 或具名数组转 span |
| `reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::initializer_list<std::string_view> fields) const = delete` | 拒绝 `hmget({…})` 花括号列表；改用可变参数 `hmget(…)` 或具名数组转 span |
| `reply<std::vector<std::string>> sinter(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `sinter({…})` 花括号列表；改用可变参数 `sinter(…)` 或具名数组转 span |
| `reply<std::vector<std::string>> sunion(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `sunion({…})` 花括号列表；改用可变参数 `sunion(…)` 或具名数组转 span |
| `reply<std::vector<std::string>> sdiff(std::initializer_list<std::string_view> keys) const = delete` | 拒绝 `sdiff({…})` 花括号列表；改用可变参数 `sdiff(…)` 或具名数组转 span |
| `reply<std::vector<bool>> script_exists(std::initializer_list<std::string_view> sha1s) const = delete` | 拒绝 `script_exists({…})` 花括号列表；改用可变参数 `script_exists(…)` 或具名数组转 span |

#### 20.1.5 批处理 `redis_pipeline` / `redis_transaction` 与乐观锁事务 `redis_watch_session`

批处理仅以公开类型别名 `redis_pipeline` 与 `redis_transaction` 暴露（底层共享模板与模式枚举位于 `ruvia::detail` 私有命名空间）；两者分别由 `redis_executor::pipeline()` / `multi()` 创建，继承创建句柄的 `operation_options` 与请求取消，类型化命令见 20.1.4。

| 公开类型别名 | 说明 |
| --- | --- |
| `redis_pipeline` | 非事务流水线批处理：一次独占连接租约、按序发送 |
| `redis_transaction` | 事务批处理：以 `MULTI` / `EXEC` 包裹 |
| `template <typename result_type> using redis_batch_slot_t` | 批处理槽位解码结果类型别名：将 `void` 映射为 `std::monostate`，其余类型保持不变（用于 `exec_as()` 与 `exec_each()`） |

下表以 `batch_type` 统称 `redis_pipeline` 与 `redis_transaction`。只有流水线支持 `WAIT` / `WAITAOF` 及 `eval_script(script, keys, args)`：脚本在入队位置直接执行 `EVAL`，不依赖脚本缓存，不在批末补发。脚本错误保留在原回复槽位，后续命令和屏障不会越过它。

| 声明 | 说明 |
| --- | --- |
| `batch_type(const batch_type&) = delete` | 不可拷贝（命令与能力登记只有一份） |
| `batch_type& operator=(const batch_type&) = delete` | 不可拷贝赋值 |
| `batch_type(batch_type&& other) noexcept` | 移动；转移命令与能力登记 |
| `batch_type& operator=(batch_type&&) = delete` | 不可移动赋值 |
| `batch_type& command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND` | 追加原始命令；`redis_pipeline` 接受 `WAIT` / `WAITAOF`（需继承选项有 `timeout_` 或可停止令牌），其他阻塞命令、连接状态命令及 `redis_transaction` 内屏障抛 `std::invalid_argument` |
| `batch_type&& command(std::span<const std::string_view> args) && RUVIA_LIFETIMEBOUND` | 同上，返回右值以继续链式调用 |
| `batch_type& command(std::initializer_list<std::string_view> args) & = delete` / `&& = delete` | 拒绝花括号列表；改用可变参数或具名数组转 span |
| `template <typename... args_type> requires redis_argument_pack<args_type...> batch_type& command(args_type&&... args) & RUVIA_LIFETIMEBOUND` | 至少 1 个、每个可转 `std::string_view`；返回前复制参数 |
| `template <typename... args_type> requires redis_argument_pack<args_type...> batch_type&& command(args_type&&... args) && RUVIA_LIFETIMEBOUND` | 同上，返回右值以继续链式调用 |
| `task<std::vector<redis_value>> exec() &&` | 同步消费 batch 后返回 lazy 任务；按入队顺序返回原始回复；错误语义见 20.1.2 |
| `template <typename... results_type> task<std::tuple<redis_batch_slot_t<results_type>...>> exec_as() &&` | 同步校验命令条数与各槽位静态类型键（`redis_batch_slot_t<T>` 将 `void` 映射为 `std::monostate`，`redis_value` 保留任意槽位未解码），执行后按入队顺序以零闭包分配函数指针逐槽解码返回 `std::tuple`；条数或类型不匹配立即抛 `std::invalid_argument` 且保留原 batch |
| `template <typename result_type> task<std::vector<redis_batch_slot_t<result_type>>> exec_each() &&` | 同构批次类型化执行与解码（`void` 命令产出 `std::vector<std::monostate>`）；槽位类型不匹配抛 `std::invalid_argument` 且保留原 batch |

- **消费后不可用**：`exec()` / `exec_as()` / `exec_each()` 成功消费之后（或能力过期后）再追加命令或再次执行抛 `std::logic_error`。

**`class redis_watch_queue final : public redis_command_set<redis_watch_queue>`** —— 乐观锁事务的 `MULTI ... EXEC` 写命令队列（由 `redis_watch_session::queue()` 借出；不可拷贝、不可移动；仅提供可变左值 `&` 命令重载；事务作用域结束后失效，再入队抛 `std::logic_error`）。

| 声明 | 说明 |
| --- | --- |
| `redis_watch_queue& command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND` | 追加原始命令到 `MULTI ... EXEC` 队列；阻塞、连接状态或屏障命令抛 `std::invalid_argument`（`initializer_list` 左值重载 `= delete`） |
| `template <typename... args_type> requires redis_argument_pack<args_type...> redis_watch_queue& command(args_type&&... args) & RUVIA_LIFETIMEBOUND` | 可变参数追加原始命令 |
| `bool empty() const noexcept` / `std::size_t size() const noexcept` | 查询已排队写入命令数 |

**`class redis_watch_session final : public redis_command_set<redis_watch_session>`** —— 传给 `redis_executor::in_watched_transaction()` 回调的连接亲和乐观锁事务句柄（定义于 `"ruvia/redis_pipeline.h"`；不可拷贝、不可移动；仅提供可变左值 `&` 命令重载；回调退出后失效）。直接在其上调用的类型化命令（20.1.4）与 `command<T>()` 在 `WATCH` 绑定的独占连接上立即执行并绑定会话专属 `capability_scope`（同事务并发发起多条在途命令或回调退出后等待逃逸冷任务均抛 `std::logic_error`）；经 `queue()` 排队的命令在回调正常返回后原子执行于 `MULTI ... EXEC`。

| 声明 | 说明 |
| --- | --- |
| `redis_watch_queue& queue() & noexcept RUVIA_LIFETIMEBOUND` | 获取待在 `MULTI ... EXEC` 中提交的写命令队列 |
| `template <typename result_type = redis_value> requires(std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) task<result_type> command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND` | 在 `WATCH` 绑定的独占连接上立即执行原始命令（支持直通流式解码；`initializer_list` 左值重载 `= delete`） |
| `template <typename result_type = redis_value, typename... args_type> requires((std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>) task<result_type> command(args_type&&... args) & RUVIA_LIFETIMEBOUND` | 可变参数形式（同样约束 `redis_direct_unpackable`） |

#### 20.1.6 执行器 `redis_executor`

`class redis_executor final : public redis_command_set<redis_executor>` —— 请求或独立客户端作用域内对 Redis 连接池的视图（类比 sqlx 的 Executor）；类型化命令见 20.1.4。

| 声明 | 说明 |
| --- | --- |
| `redis_executor(const redis_executor& other) noexcept` | 拷贝出同作用域的新句柄（登记新能力）；未声明移动构造，移动即拷贝 |
| `redis_executor& operator=(const redis_executor&) = delete` | 不可赋值 |
| `redis_executor with_options(operation_options options) const` | 派生句柄：其策略作用于每条类型化命令并被 `pipeline()` / `multi()` / `in_watched_transaction()` / `subscription()` 继承；空令牌继承，提供的令牌替换用户取消；超时只能收紧；不能替换请求取消 |
| `const worker_ref& worker() const& RUVIA_LIFETIMEBOUND` | 借用所属 worker（[`worker_ref`](ruvia-core.md#api-worker-ref-h)）；能力过期后抛 `std::logic_error` |
| `const worker_ref& worker() const&& = delete` | 禁止从临时句柄借用 |
| `template <typename result_type = redis_value> requires(std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) task<result_type> command(std::span<const std::string_view> args) const` | 原始池化命令；拒绝规则见 20.1.2，阻塞命令自动走阻塞池；`result_type != redis_value` 时直通流式解包（不构造中间 `redis_value` 树，错误回复抛 `redis_error(command_failed)`，形状不符抛 `redis_error(protocol_error)`，标量文本语法非法或数值越界抛 `conversion_error`） |
| `template <typename result_type = redis_value> task<result_type> command(std::initializer_list<std::string_view> args) const = delete` | 拒绝花括号列表 |
| `template <typename result_type = redis_value> requires(std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) task<result_type> command(const redis_compiled_command& compiled) const` | 返回冷任务前同步将已编译命令参数编码进自有线上缓冲（支持直通流式解包）；已被取空的命令抛 `std::invalid_argument` |
| `template <typename result_type = redis_value, typename... args_type> requires((std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>) task<result_type> command(args_type&&... args) const` | 至少 1 个、每个可转 `std::string_view`；返回前复制参数（支持直通流式解包） |
| `template <redis_watched_callback fn_type> task<redis_watched_result_t<fn_type>> in_watched_transaction(std::string_view key, fn_type fn) const`<br>`in_watched_transaction(argument_list<std::string_view> keys, fn_type fn) const`<br>`in_watched_transaction(std::span<const std::string> keys, fn_type fn) const` | 在独占池连接上执行乐观锁事务（公开概念 `redis_watched_callback` 要求 `fn(redis_watch_session&)` 返回 `task<T>`，`redis_watched_result_t` 对 `task<void>` 为 `bool`、对 `task<T>` 为 `std::optional<T>`）：`WATCH <keys...>` $\rightarrow$ `fn(tx)` $\rightarrow$ `MULTI ... EXEC`（空队列发 `UNWATCH`）。空键列表抛 `std::invalid_argument`；`EXEC` 因并发修改中止时返回 `false` / `std::nullopt`；异常退出尽力 `UNWATCH` 归还连接或关闭淘汰异常连接 |
| `task<redis_value> eval_script(const redis_script& script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const` | 返回冷任务前共享脚本所有权并复制全部键 / 参数（`script.empty()` 移后空态抛 `std::logic_error`）；先发 `EVALSHA <sha1> <numkeys> keys… args…`，回复错误恰为 `NOSCRIPT` 或以 `NOSCRIPT ` 开头时改发 `EVAL <body>` 同参数重试一次，两次尝试共用本句柄选项决定的同一截止期。其他回复（含其他错误回复）原样返回；能力过期抛 `std::logic_error`，键与参数总数不可表示时抛 `std::length_error` |
| `eval_script` 的全部 `std::initializer_list<std::string_view>` 组合重载 `= delete` | 拒绝花括号键列表或参数列表（共 3 个删除重载），改用具名数组或 `std::span` |
| `task<std::int64_t> incr_with_expire(std::string_view key, timeout_duration ttl, std::int64_t delta = 1) const` | 原子增量；只在键无有效过期时间时设置 TTL。返回精确的有符号 64 位新值，不经浮点数舍入 |
| `task<std::optional<redis_key_value>> blpop(std::string_view key, redis_block_wait wait) const` / `blpop(std::span<const std::string_view> keys, redis_block_wait wait) const` | 单键 / 多键 `BLPOP`；阻塞池；超时返回 `std::nullopt`；空列表抛 `std::invalid_argument`（`initializer_list` 重载 `= delete`） |
| `task<std::optional<redis_key_value>> brpop(std::string_view key, redis_block_wait wait) const` / `brpop(std::span<const std::string_view> keys, redis_block_wait wait) const` | 单键 / 多键 `BRPOP`；空列表抛 `std::invalid_argument`（`initializer_list` 重载 `= delete`） |
| `task<std::optional<std::vector<redis_stream_read_result>>> xread(std::span<const redis_stream_read_view> streams, redis_xread_options options = {}) const` | `XREAD [COUNT n] [BLOCK ms] STREAMS …`；`streams` 为空或任一 ID 为空时抛 `std::invalid_argument`（`initializer_list` 重载 `= delete`） |
| `task<std::optional<std::vector<redis_stream_read_result>>> xread_group(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, redis_xread_group_options options = {}) const` | `XREADGROUP GROUP g c [COUNT n] [BLOCK ms] [NOACK] STREAMS …`；`group` / `consumer` 须非空（`initializer_list` 重载 `= delete`） |
| `redis_pipeline pipeline() const` | 新建非事务流水线 batch，继承本句柄选项 |
| `redis_transaction multi() const` | 新建 `MULTI` / `EXEC` 事务 batch，继承本句柄选项 |
| `redis_subscription subscription() const` | 新建独占 Pub/Sub 连接（首次订阅时打开，完整定义见 [`"ruvia/redis_subscription.h"`](#api-redis-subscription-h)），绑定本句柄作用域、令牌与超时；无可停止令牌且无有限超时抛 `std::invalid_argument` |
| `template <typename entity_type> redis_repository<entity_type> repository(const redis_search_mapping<entity_type>& mapping RUVIA_LIFETIMEBOUND) const` | 借用强类型 `mapping` 创建 ORM repository（自动由 `mapping` 推导 `entity_type`，调用侧直接写 `redis.repository(mapping)`，无需重复 `<Entity>`，见 [20.5](#api-redis-repository-h)）；`mapping` 须活过 repository |
| `template <typename entity_type> redis_repository<entity_type> repository(redis_search_mapping<entity_type>&& mapping) const = delete` / `repository(const redis_search_mapping<entity_type>&& mapping) const = delete` | 拒绝临时 mapping，防止悬空借用 |
| `template <typename entity_type> redis_repository<entity_type> repository() const` | 使用实体的无索引共享默认映射，只适合按主键读写 |

#### 20.1.7 独立客户端 `redis_client`（`"ruvia/redis_client.h"`）

一个绑定单个 [`event_loop_ref`](ruvia-core.md#api-event-loop-ref-h) 的 Redis 客户端，独立于 HTTP 与 `application`。

| 声明 | 说明 |
| --- | --- |
| `redis_client(event_loop_ref loop, const redis_config& config)` | 同步校验并拥有配置，不发起网络 I/O；非法配置抛 `std::invalid_argument` |
| `~redis_client()` | 请求关闭 |
| `redis_client(const redis_client&) = delete` / `redis_client& operator=(const redis_client&) = delete` | 不可拷贝：客户端拥有连接池与能力作用域 |
| `redis_client(redis_client&&) = delete` / `redis_client& operator=(redis_client&&) = delete` | 不可移动：句柄与在途操作绑定其身份 |
| `task<void> connect(operation_options options = {}) &` | 建立全部常规连接（DNS、TCP/TLS、`AUTH`、`HELLO`、`SELECT`）；lazy、单次启动、worker 亲和；相对预算自被等待时开始（仅可变左值可调用） |
| `redis_executor executor() const& RUVIA_LIFETIMEBOUND` | 返回执行器句柄（每次调用登记一个无分配能力）；不带操作选项，以客户端生命周期令牌作默认取消；未连接或不在绑定循环上抛 `std::logic_error`（`const&& = delete`） |
| `void request_stop() noexcept` | 立即、非阻塞、线程安全地请求停止 |
| `task<void> shutdown() &` | 在绑定循环上等待：取消并等待全部已启动操作，退休能力作用域（仅可变左值可调用） |
| `const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND` | 绑定的 worker（`const&& = delete`） |

#### 20.1.8 宿主安装器与自由函数（`"ruvia/redis_installer.h"`：`redis_installer` / `use_redis` / `clear_redis` / `redis`）

| 声明 | 说明 |
| --- | --- |
| `class redis_installer final` | `void operator()(worker_capability_catalog&) const` 配置目录，由宿主 `install` 发布；已有 `redis_client` 可用 [`bind_client`](#api-worker-capability-h) 借入 |
| `redis_installer use_redis(redis_registration_config config) noexcept`<br>`redis_installer use_redis(redis_config config) noexcept`<br>`redis_installer clear_redis() noexcept` | 在独立能力目录或[支持目录安装的宿主](#db-host-integration)上通过 `host.install(ruvia::use_redis(...))` 注册 Worker 本地 Redis 连接池，经 `host.install(ruvia::clear_redis())` 清空已注册的全部 Redis 别名；注册别名由安装器借用至安装时，之后由宿主持有副本 |
| `template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host)`<br>`template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`worker_services_access`](#api-worker-services-h) 左值宿主 获取当前 Worker 本地 `redis_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-redis-value-h"></a>

### 20.2 `"ruvia/redis_value.h"` —— Redis 同步值、命令选项、脚本与错误叶子头

源码：[../ruvia-web/include/ruvia/redis_value.h](../ruvia-web/include/ruvia/redis_value.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，不引入 `task.h`、`worker_ref.h`、`capability_scope.h`、`stop_token.h` 或 `redis_executor.h`；[`"ruvia/redis_executor.h"`](#api-redis-executor-h)、[`"ruvia/redis_subscription.h"`](#api-redis-subscription-h) 与 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 均公开包含本头）。

#### 20.2.1 命令选项与参数概念

**`redis_block_wait`** —— 阻塞命令的服务端等待窗口。

| 声明 | 说明 |
| --- | --- |
| `template <std::integral rep_type, typename period_type> static redis_block_wait for_duration(std::chrono::duration<rep_type, period_type> duration)` | 泛型整数 `std::chrono::duration` 有限等待；正的小数毫秒向上取整，超出毫秒范围饱和；非正时长抛 `std::invalid_argument` |
| `static redis_block_wait for_duration(timeout_duration duration)` | `timeout_duration` 有限等待；向上取整至毫秒，非正时长抛 `std::invalid_argument`。发送时有限等待最多为 `INT64_MAX / 2` 毫秒，为 Redis 计算绝对截止时间预留空间 |
| `static redis_block_wait indefinitely() noexcept` | 无限等待（线上为 `0`）；使用时句柄须有有限超时或可停止令牌 |
| `bool infinite() const noexcept` | 是否无限等待 |
| `std::optional<std::chrono::milliseconds> duration() const noexcept` | 取整后的毫秒时长，尚未应用发送上限；`std::nullopt` 表示无限 |

**`redis_stream_read_view`** —— `xread` / `xread_group` 的一个流及起始 ID。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `stream_` | [`borrowed_text`](ruvia-http.md#api-borrowed-text-h) | `{}` | 流键，可为空字符串 |
| `id_` | `borrowed_text` | `{}` | 非空起始 ID，如 `xread` 的 `"0"` 或 `xread_group` 的 `">"` |

**`enum class redis_xread_group_acknowledgement_policy : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `track_pending` | 默认：读取的消息进入消费组 PEL，需 `XACK` |
| `no_ack` | 发送 `NOACK`，不进入 PEL |

**`redis_positive_count`** —— 严格为正、位于有符号 64 位线上范围（`1..9223372036854775807`）的批量计数：`class redis_positive_count final : public checked_integer<redis_positive_count, std::uint64_t, redis_positive_count_policy>`。基类契约见 [`checked_integer`](ruvia-http.md#api-checked-integer-h)；可平凡复制、大小等于 `std::uint64_t`。

| 声明 | 说明 |
| --- | --- |
| `using checked_integer::checked_integer;` | 继承基类构造函数，即下一行的检查构造 |
| `template <standard_integer integer_type> constexpr redis_positive_count(integer_type value)`（继承自 `explicit(false) constexpr checked_integer(integer_type value)`，隐式） | 窄化前检查；零、负数或越界抛 `std::invalid_argument`；只接受标准整数（排除 `bool`、字符类、浮点与枚举） |
| `template <standard_integer integer_type> static constexpr bool is_valid_value(integer_type value) noexcept`（继承） | 是否在 `1..INT64_MAX` |
| `template <standard_integer integer_type> static constexpr std::optional<redis_positive_count> try_from_value(integer_type value) noexcept`（继承） | 无异常探测；越界为 `std::nullopt` |
| `constexpr std::uint64_t value() const noexcept`（继承） | 解包 |
| `friend constexpr bool operator==(const redis_positive_count& left, const redis_positive_count& right) noexcept`（继承） | 按值相等 |
| `friend constexpr std::strong_ordering operator<=>(const redis_positive_count& left, const redis_positive_count& right) noexcept`（继承） | 按值排序 |

**`redis_xread_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `count_` | `std::optional<redis_positive_count>` | `{}` | 有值时发送 `COUNT n` |
| `block_` | `std::optional<redis_block_wait>` | `{}` | 有值时发送 `BLOCK ms` 并走阻塞池；无值走常规池 |

**`redis_xread_group_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `count_` | `std::optional<redis_positive_count>` | `{}` | 有值时发送 `COUNT n` |
| `block_` | `std::optional<redis_block_wait>` | `{}` | 有值时发送 `BLOCK ms` 并走阻塞池；无值走常规池 |
| `acknowledgement_` | `redis_xread_group_acknowledgement_policy` | `redis_xread_group_acknowledgement_policy::track_pending` | `no_ack` 时发送 `NOACK`；非法值抛 `std::invalid_argument` |

**`enum class redis_set_condition : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `if_absent` | `NX`：仅在键不存在时写入 |
| `if_present` | `XX`：仅在键存在时写入 |

**`redis_set_expiration`** —— `SET` 的过期策略（不可默认构造，只能经工厂创建）。

| 声明 | 说明 |
| --- | --- |
| `static redis_set_expiration expires_after(timeout_duration duration)` | 发送 `PX ms`；向上取整至毫秒，非正时长抛 `std::invalid_argument` |
| `static redis_set_expiration keep_existing() noexcept` | 发送 `KEEPTTL`，保留原 TTL |
| `std::optional<std::chrono::milliseconds> duration() const noexcept` | 按值返回有限过期毫秒时长；`keep_existing` 时为 `std::nullopt`（与 `redis_block_wait::duration()` / `redis_ttl::remaining()` 一致） |
| `bool keeps_existing() const noexcept` | 是否为 `KEEPTTL` |

**`enum class redis_set_previous_value_policy : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `discard` | 默认：不取回旧值 |
| `return_` | 发送 `GET`，在 `redis_set_result::previous()` 返回旧值 |

**`redis_set_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `condition_` | `std::optional<redis_set_condition>` | `{}` | 无值表示无条件写入 |
| `expiration_` | `std::optional<redis_set_expiration>` | `{}` | 无值时 `SET` 清除原 TTL（Redis 默认语义） |
| `previous_value_` | `redis_set_previous_value_policy` | `redis_set_previous_value_policy::discard` | 是否取回旧值 |

- **线上顺序**：`SET key value [PX ms] [NX|XX] [GET] [KEEPTTL]`。

**`redis_scan_cursor`** —— SCAN 族不透明游标；无公开构造函数，只能从 `redis_scan_page::next_cursor()` 取得。

| 声明 | 说明 |
| --- | --- |
| `friend constexpr bool operator==(redis_scan_cursor, redis_scan_cursor) noexcept = default` | 按值比较 |

**`redis_scan_options`** —— `scan` / `hscan` / `sscan` / `zscan` 共用。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cursor_` | `std::optional<redis_scan_cursor>` | `{}` | 无值从游标 `0` 开始；续扫传上一页的 `next_cursor()` |
| `match_` | `std::optional<::ruvia::borrowed_text>` | `{}` | `std::nullopt` 不发送 `MATCH`；有值的空串发送 `MATCH ""`，只匹配空名；清除过滤用 `match_ = std::nullopt` 或 `match_.reset()`，不要赋 `""` |
| `count_` | `std::optional<redis_positive_count>` | `{}` | 有值时发送 `COUNT n`（服务端提示值） |

- **借用规则**：`match_` 用 `borrowed_text` 拒绝拥有型字符串右值；命令入口同步复制模式，但保存 options 时仍须保持被借文本有效。依据 [SCAN MATCH](https://redis.io/docs/latest/commands/scan/#the-match-option)。

**公开参数概念**：

| 概念 | 约束定义与支持类型 |
| --- | --- |
| `template <typename arg_type> concept redis_argument` | `std::convertible_to<arg_type&&, std::string_view>`（编译期天然拒绝 `nullptr`、`std::span` 与非文本标量） |
| `template <typename... args_type> concept redis_argument_pack` | `sizeof...(args_type) > 0 && (redis_argument<args_type> && ...)` |
| `template <typename... args_type> concept redis_pair_argument_pack` | `redis_argument_pack<args_type...> && sizeof...(args_type) % 2 == 0`（用于 `mset` / `hset` 键值交替变参） |

#### 20.2.2 结果、回复、脚本与错误类型

**`redis_compiled_command`** —— 拥有全部二进制安全参数的已编译命令；只由 [`redis_search_mapping`](#api-redis-repository-h) 的 `compile_*` 创建。

| 声明 | 说明 |
| --- | --- |
| `redis_compiled_command(const redis_compiled_command&) = default` | 深拷贝参数 |
| `redis_compiled_command(redis_compiled_command&&) noexcept = default` | 移动 |
| `redis_compiled_command& operator=(const redis_compiled_command&) = default` | 拷贝赋值 |
| `redis_compiled_command& operator=(redis_compiled_command&& other) noexcept` | 移动赋值；源参数被清空 |
| `std::span<const std::string> arguments() const& noexcept RUVIA_LIFETIMEBOUND` | 只读借用全部参数（含命令名），可交给其他 Redis 驱动 |
| `std::span<const std::string> arguments() const&& = delete` | 禁止从临时对象借用 |
| `std::vector<std::string> take_arguments() && noexcept` | 取出拥有型参数容器 |

**`redis_set_result`** —— `set` 的结果；不借用回复缓冲。

| 声明 | 说明 |
| --- | --- |
| `redis_set_result(const redis_set_result&) = default` | 拷贝构造；复制 `previous()` 文本 |
| `redis_set_result(redis_set_result&&) noexcept = default` | 移动构造；转移存储 |
| `redis_set_result& operator=(const redis_set_result&) = default` | 拷贝赋值；失败时保持原结果 |
| `redis_set_result& operator=(redis_set_result&&) noexcept = default` | 移动赋值 |
| `constexpr bool applied() const noexcept` | 本次是否写入：`NX` / `XX` 条件不满足时为 `false` |
| `const std::optional<std::string>& previous() const& noexcept RUVIA_LIFETIMEBOUND` | 旧值（仅 `previous_value_ = return_` 时可能有值）；`std::nullopt`（键不存在）与空串保持区分 |
| `const std::optional<std::string>& previous() const&& = delete` | 禁止从临时结果借用旧值引用（临时对象销毁后引用悬空） |
| `std::optional<std::string> take_previous() && noexcept` | 移出旧值并清空源 |

**`enum class redis_ttl_state : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `missing` | 键不存在（回复 `-2`） |
| `persistent` | 键存在但无过期（回复 `-1`） |
| `expiring` | 键有剩余 TTL |

**`redis_ttl`**（无公开构造函数）

| 声明 | 说明 |
| --- | --- |
| `constexpr redis_ttl_state state() const noexcept` | TTL 状态 |
| `constexpr std::optional<std::chrono::milliseconds> remaining() const noexcept` | `expiring` 时的剩余时长（`ttl` 为秒精度换算，`pttl` 为毫秒精度） |

**`redis_key_value`** —— 键值对（`blpop` / `brpop` 的键与元素、`hget_all` / HSCAN 的字段与值、流条目字段）。

| 声明 | 说明 |
| --- | --- |
| `redis_key_value(const redis_key_value&) = default` | 拷贝构造（复制两段文本） |
| `redis_key_value& operator=(const redis_key_value&) = default` | 拷贝赋值 |
| `redis_key_value(redis_key_value&&) noexcept = default` | 移动构造 |
| `redis_key_value& operator=(redis_key_value&&) noexcept = default` | 移动赋值 |
| `std::string_view key() const& noexcept RUVIA_LIFETIMEBOUND` | 键或字段名 |
| `std::string_view key() const&& = delete` | 禁止从临时对象取视图（视图会悬空） |
| `std::string take_key() && noexcept` | 移出键名并清空源 |
| `std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND` | 值 |
| `std::string_view value() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_value() && noexcept` | 移出值并清空源 |

**`redis_scored_value`** —— 有序集合成员与分数。

| 声明 | 说明 |
| --- | --- |
| `redis_scored_value(const redis_scored_value&) = default` | 拷贝构造 |
| `redis_scored_value& operator=(const redis_scored_value&) = default` | 拷贝赋值 |
| `redis_scored_value(redis_scored_value&&) noexcept = default` | 移动构造 |
| `redis_scored_value& operator=(redis_scored_value&&) noexcept = default` | 移动赋值 |
| `std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND` | 成员 |
| `std::string_view value() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_value() && noexcept` | 移出成员字符串并清空源 |
| `double score() const noexcept` | 分数 |

**`template <typename entry_type> class redis_scan_page`** —— SCAN 族的一页：本页条目与续扫游标。

| 声明 | 说明 |
| --- | --- |
| `redis_scan_page(const redis_scan_page&) = delete` | 不可拷贝 |
| `redis_scan_page& operator=(const redis_scan_page&) = delete` | 不可拷贝赋值 |
| `redis_scan_page(redis_scan_page&&) noexcept = default` | 移动构造 |
| `redis_scan_page& operator=(redis_scan_page&& other) noexcept = default` | 移动赋值 |
| `bool done() const noexcept` | 服务端报告迭代完成（无续扫游标） |
| `std::optional<redis_scan_cursor> next_cursor() const noexcept` | 续扫游标；完成时为 `std::nullopt` |
| `std::span<const entry_type> entries() const& noexcept RUVIA_LIFETIMEBOUND` | 本页条目（可能为空页但未完成） |
| `std::span<const entry_type> entries() const&& = delete` | 禁止从临时页借用条目（span 会悬空） |
| `std::vector<entry_type> take_entries() && noexcept` | 移出本页条目并清空源 |

| 别名 | 定义 | 用途 |
| --- | --- | --- |
| `redis_scan_result` | `redis_scan_page<std::string>` | `scan`（键）、`sscan`（成员） |
| `redis_hscan_result` | `redis_scan_page<redis_key_value>` | `hscan`（字段-值） |
| `redis_zscan_result` | `redis_scan_page<redis_scored_value>` | `zscan`（成员-分数） |

```cpp
ruvia::redis_scan_options options{.match_ = "user:*", .count_ = 100};
for (;;) {
    auto page = co_await redis.scan(options);
    for (const auto& key : page.entries()) { /* … */ }
    if (page.done()) break;
    options.cursor_ = page.next_cursor();
}
```

**`redis_stream_entry`** —— 一个流条目。

| 声明 | 说明 |
| --- | --- |
| `redis_stream_entry(const redis_stream_entry&) = default` | 拷贝构造 |
| `redis_stream_entry& operator=(const redis_stream_entry&) = default` | 拷贝赋值 |
| `redis_stream_entry(redis_stream_entry&&) noexcept = default` | 移动构造 |
| `redis_stream_entry& operator=(redis_stream_entry&&) noexcept = default` | 移动赋值 |
| `std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND` | 条目 ID |
| `std::string_view id() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_id() && noexcept` | 移出条目 ID 并清空源 |
| `std::span<const redis_key_value> fields() const& noexcept RUVIA_LIFETIMEBOUND` | 字段-值；`XREADGROUP` 重读已删除的待确认消息时保留 ID、字段为空 |
| `std::span<const redis_key_value> fields() const&& = delete` | 禁止从临时对象借用字段 |
| `std::vector<redis_key_value> take_fields() && noexcept` | 移出字段列表并清空源 |

**`redis_stream_read_result`** —— 一个流的读取结果。

| 声明 | 说明 |
| --- | --- |
| `redis_stream_read_result(const redis_stream_read_result&) = default` | 拷贝构造 |
| `redis_stream_read_result& operator=(const redis_stream_read_result&) = default` | 拷贝赋值 |
| `redis_stream_read_result(redis_stream_read_result&&) noexcept = default` | 移动构造 |
| `redis_stream_read_result& operator=(redis_stream_read_result&&) noexcept = default` | 移动赋值 |
| `std::string_view stream() const& noexcept RUVIA_LIFETIMEBOUND` | 流键 |
| `std::string_view stream() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_stream() && noexcept` | 移出流键并清空源 |
| `std::span<const redis_stream_entry> entries() const& noexcept RUVIA_LIFETIMEBOUND` | 条目 |
| `std::span<const redis_stream_entry> entries() const&& = delete` | 禁止从临时对象借用条目 |
| `std::vector<redis_stream_entry> take_entries() && noexcept` | 移出条目列表并清空源 |

**`redis_error`** —— Redis 失败异常，派生自 `std::system_error`。

| 声明 | 说明 |
| --- | --- |
| `redis_error(backend_error_code code, std::string_view message)` | 构造；经 `make_error_code(code)` 初始化基类；`code` 取值见 [`backend_error_code`](#api-entity-storage-h)，来源见 [6.1.2 错误模型](#api-redis-executor-h) |
| `const std::error_code& code() const noexcept`（继承自 `std::system_error`） | 错误码；与 `backend_error_code` 可直接比较，超时／取消使用 generic 标准错误码 |

**`redis_value`** —— 原始 RESP2 / RESP3 回复（原始命令、`eval` / `eval_sha` 与 batch `exec()` 的结果）。支持默认构造（`null`）；嵌套值与字符串由该值独立拥有。映射条目类型为 `struct redis_map_entry final { redis_value key_; redis_value value_; friend bool operator==(const redis_map_entry&, const redis_map_entry&); }`。

`enum class redis_value::kind_type : std::uint8_t`（完整 13 项，覆盖 RESP2 与 RESP3 全量回复类型）

| 枚举值 | 说明 |
| --- | --- |
| `null` | nil 回复 |
| `boolean` | RESP3 布尔值（`#t` / `#f`） |
| `integer` | 整数 |
| `double_` | RESP3 浮点值 |
| `big_number` | RESP3 大整数文本表示 |
| `simple_string` | 简单字符串 |
| `bulk_string` | 批量字符串 |
| `verbatim_string` | RESP3 原样字符串（带 3 字节 `verbatim_format()` 与正文 `string()`） |
| `array` | 数组 |
| `map` | RESP3 键值映射（元素为 `redis_map_entry`） |
| `set` | RESP3 集合 |
| `pushed` | RESP3 带外推送序列 |
| `error_reply` | 服务端错误回复 |

| 声明 | 说明 |
| --- | --- |
| `redis_value() noexcept` / `redis_value(const redis_value& other)` / `operator=` / `redis_value(redis_value&&) noexcept` | 默认构造（`null`）、深拷贝构造/赋值与移动 |
| `kind_type kind() const noexcept` | 回复种类 |
| `is_null()`、`is_boolean()`、`is_integer()`、`is_double()`、`is_big_number()`、`is_simple_string()`、`is_bulk_string()`、`is_verbatim_string()`、`is_string()`、`is_array()`、`is_map()`、`is_set()`、`is_pushed()`、`is_error()` | 种类谓词（`is_string()` 对 `simple_string` / `bulk_string` / `verbatim_string` 均为真） |
| `bool boolean() const` / `std::int64_t integer() const` / `double double_value() const` | 标量取值；种类不符抛 `std::logic_error` |
| `std::string_view string() const& RUVIA_LIFETIMEBOUND` / `std::string take_string() &&` / `std::string_view verbatim_format() const& RUVIA_LIFETIMEBOUND` | 字符串与 RESP3 `verbatim_string` 3 字节格式标签视图（借用访问器均 `const&& = delete`） |
| `std::string_view big_number() const& RUVIA_LIFETIMEBOUND` / `std::string take_big_number() &&` | RESP3 大整数文本表示（`const&& = delete`） |
| `std::string_view error() const& RUVIA_LIFETIMEBOUND` / `std::string take_error() &&` | 服务端错误文本（`const&& = delete`） |
| `std::span<const redis_value> array() const& RUVIA_LIFETIMEBOUND` / `std::vector<redis_value> take_array() &&` | 数组元素（`const&& = delete`） |
| `std::span<const redis_map_entry> map() const& RUVIA_LIFETIMEBOUND` / `std::vector<redis_map_entry> take_map() &&` | RESP3 映射条目（`const&& = delete`） |
| `std::span<const redis_value> set() const& RUVIA_LIFETIMEBOUND` / `std::vector<redis_value> take_set() &&` | RESP3 集合元素（`const&& = delete`） |
| `std::span<const redis_value> pushed() const& RUVIA_LIFETIMEBOUND` / `std::vector<redis_value> take_pushed() &&` | RESP3 推送元素（`const&& = delete`） |
| `template <text_scalar t_type> tl::expected<std::optional<t_type>, conversion_error> try_as() const&` | 无异常标量转换（`t_type = std::string_view` 重载带 `RUVIA_LIFETIMEBOUND`；`const&& = delete`）：`null` → `std::nullopt`；`boolean` 回复仅可转 `bool`；`integer` 回复转 `bool`（`0` / `1`）、受检整数或浮点；`double_` 回复仅可转浮点（保留非有限值，转 `float` 检查有限值范围）；`big_number` 与字符串种类按共享有限文本标量语法转换；种类/语法不匹配返回 `invalid_format`，数值溢出返回 `out_of_range` |
| `template <text_scalar t_type> std::optional<t_type> as() const&` | 便捷抛错标量转换（`t_type = std::string_view` 带 `RUVIA_LIFETIMEBOUND`；`const&& = delete`）：复用 `try_as<t_type>()`，失败时抛出对应的 [`conversion_error`](#api-entity-storage-h)（而 `boolean()` / `integer()` / `double_value()` / `string()` 等直接种类访问器在 `kind()` 不匹配时抛 `std::logic_error`） |
| `friend bool operator==(const redis_value& left, const redis_value& right)` | 按种类与内容深度判等 |

- **借用访问器**：`string()`、`big_number()`、`verbatim_format()`、`error()`、`array()`、`map()`、`set()`、`pushed()` 与 `try_as<std::string_view>()` / `as<std::string_view>()` 借用该值；`const&&` 重载删除，禁止从临时 `redis_value` 取视图。

**`class redis_script final`**：不可变的拥有型 Lua 源码，构造时一次计算 SHA-1；隐式复制共享同一不可变存储，冷操作各自持有脚本所有权。执行入口为 [20.1.6](#api-redis-executor-h) 的 `redis_executor::eval_script`。

| 声明 | 说明 |
| --- | --- |
| `explicit redis_script(std::string_view body)` | 复制 `body` 并计算 SHA-1；摘要失败抛 `std::runtime_error`，分配失败抛 `std::bad_alloc` |
| `template <std::same_as<std::string> string_type> explicit redis_script(string_type&& body)` | 仅接受 `std::string` 右值，零拷贝接管文本；失败同上 |
| `redis_script(const redis_script&) noexcept = default` / `redis_script(redis_script&&) noexcept = default` / `operator=`（均 `noexcept = default`） | `noexcept` 复制共享存储或移动转移；移后对象处于有效空态（`empty() == true`），可安全析构或重赋值，对其调用 `body()` / `sha1()` 或传给 `eval_script()` 确定性抛 `std::logic_error` |
| `bool empty() const noexcept` / `explicit operator bool() const noexcept` | 查询脚本是否处于移后空态 / 是否持有源码存储 |
| `std::string_view body() const& RUVIA_LIFETIMEBOUND` | Lua 源码，借用共享存储；移后空态抛 `std::logic_error` |
| `std::string_view body() const&& = delete` | 禁止从临时脚本借用 |
| `std::string_view sha1() const& RUVIA_LIFETIMEBOUND` | 40 个小写十六进制字符的 SHA-1，即 `EVALSHA` 摘要；移后空态抛 `std::logic_error` |
| `std::string_view sha1() const&& = delete` | 禁止从临时脚本借用 |


<a id="api-redis-subscription-h"></a>

### 20.3 `"ruvia/redis_subscription.h"` —— Redis Pub/Sub 独占订阅会话

源码：[../ruvia-web/include/ruvia/redis_subscription.h](../ruvia-web/include/ruvia/redis_subscription.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不反向依赖 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)；创建会话仍经 `redis_executor::subscription()`）。
示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 20.3.1 定位与使用指引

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
- **借用边界**：事件中的频道、模式、名称与正文借用当前回复，下一次 `read()` 开始或订阅销毁后失效；需保留时复制。
- **空闲探活**：`redis_config::subscription_ping_interval_` 在 `read()` 等待期间计时（起点为本次 `read()` 开始，收到任何字节都重置）；一个间隔无输入且没有在途用户命令时发送 `PING`，有在途命令则以其回复作存活证明；再满一个间隔仍无输入则关闭订阅，等待中的 `read()` 抛 `redis_error(timeout)`。`PING` 回复在内部消费，从不作为事件返回；启用 ACL 时订阅用户须允许 `PING`，否则其错误回复以 `redis_error(command_failed)` 出现在 `read()`，此时应关闭探活。
- **整次截止期**：探活与 `operation_options::timeout_` 相互独立；需要整次读取截止期时仍设置超时。
- **Worker 亲和与独立作用域**：`redis_subscription` 内置自身专属的 `capability_scope`（与父级句柄作用域联动）。须在所属 worker 上使用与销毁，并早于父级句柄作用域结束；带在途操作销毁会调用 `std::terminate()` 终止进程，而未启动的残留冷任务在订阅销毁后再 `co_await` 确定性抛 `std::logic_error`。

#### 20.3.2 Pub/Sub 事件类型与 `redis_subscription`

**`enum class redis_pubsub_confirmation_kind : std::uint8_t`**

| 枚举值 | 对应推送 |
| --- | --- |
| `subscribed` | `subscribe` |
| `pattern_subscribed` | `psubscribe` |
| `unsubscribed` | `unsubscribe` |
| `pattern_unsubscribed` | `punsubscribe` |

**`redis_pubsub_confirmation`**（只可移动，不可拷贝；无公开构造函数）

| 声明 | 说明 |
| --- | --- |
| `redis_pubsub_confirmation_kind kind() const noexcept` | 确认种类 |
| `std::optional<std::string_view> name() const& noexcept RUVIA_LIFETIMEBOUND` | 频道或模式名（`const&&` 已删除）；有值的空串是合法空名；`std::nullopt` 是退订全部而无订阅可退时的 nil 确认 |
| `std::int64_t subscription_count() const noexcept` | 该连接当前订阅数 |

**`redis_pubsub_message`**（只可移动，不可拷贝；无公开构造函数）

| 声明 | 说明 |
| --- | --- |
| `std::string_view channel() const& noexcept RUVIA_LIFETIMEBOUND` | 实际频道（`const&&` 已删除） |
| `std::optional<std::string_view> pattern() const& noexcept RUVIA_LIFETIMEBOUND` | `const&&` 已删除；`std::nullopt` 为直接投递；有值（含空串）为模式投递 |
| `std::string_view payload() const& noexcept RUVIA_LIFETIMEBOUND` | 消息正文（`const&&` 已删除） |

**`redis_pubsub_event`** —— 只可移动，恰为一个确认或一条消息，按线上顺序；文本借用订阅当前回复直到下一次 `read()` 开始或订阅销毁。

| 声明 | 说明 |
| --- | --- |
| `const redis_pubsub_confirmation* confirmation() const& noexcept RUVIA_LIFETIMEBOUND` | 是确认时非空 |
| `const redis_pubsub_confirmation* confirmation() const&& = delete` | 禁止从临时事件取指针 |
| `const redis_pubsub_message* message() const& noexcept RUVIA_LIFETIMEBOUND` | 是消息时非空 |
| `const redis_pubsub_message* message() const&& = delete` | 同上 |

线上 `message` / `pmessage` 与确认格式见 [Redis Pub/Sub 推送格式](https://redis.io/docs/latest/develop/pubsub/#format-of-pushed-messages)。

**`redis_subscription`** —— 一条专用 Pub/Sub 连接，由 `redis_executor::subscription()` 创建；频道与模式在其上多路复用。

| 声明 | 说明 |
| --- | --- |
| `redis_subscription(const redis_subscription&) = delete` | 不可拷贝：一条独占连接只有一个所有者 |
| `redis_subscription& operator=(const redis_subscription&) = delete` | 不可拷贝赋值 |
| `redis_subscription(redis_subscription&&) = delete` | 不可移动：在途任务与能力登记借用其固定地址 |
| `redis_subscription& operator=(redis_subscription&&) = delete` | 不可移动赋值 |
| `~redis_subscription()` | 关闭连接并清理订阅专属 `capability_scope`（失效未启动冷任务）；带已启动在途写命令或 `read()` 销毁、或跨非所属 Worker 线程析构会直接调用 `std::terminate()` 终止进程 |
| `task<void> subscribe(std::span<const std::string_view> channels) & RUVIA_LIFETIMEBOUND` | `SUBSCRIBE`；名称列表须非空、二进制安全。写完即完成，确认由 `read()` 读取（仅可变左值可调用） |
| `task<void> psubscribe(std::span<const std::string_view> patterns) & RUVIA_LIFETIMEBOUND` | `PSUBSCRIBE`；列表须非空（仅可变左值可调用） |
| `task<void> unsubscribe(std::span<const std::string_view> channels = {}) & RUVIA_LIFETIMEBOUND` | `UNSUBSCRIBE`；空列表退订该连接的全部频道（仅可变左值可调用） |
| `task<void> punsubscribe(std::span<const std::string_view> patterns = {}) & RUVIA_LIFETIMEBOUND` | `PUNSUBSCRIBE`；空列表退订全部模式（仅可变左值可调用） |
| `template <typename... channels_type> requires redis_argument_pack<channels_type...> task<void> subscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND` | 至少 1 个、每个可转 `std::string_view`；转调 span 重载（仅可变左值可调用） |
| `template <typename... patterns_type> requires redis_argument_pack<patterns_type...> task<void> psubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND` | 同上约束（仅可变左值可调用） |
| `template <typename... channels_type> requires redis_argument_pack<channels_type...> task<void> unsubscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND` | 同上约束（仅可变左值可调用） |
| `template <typename... patterns_type> requires redis_argument_pack<patterns_type...> task<void> punsubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND` | 同上约束（仅可变左值可调用） |
| `task<std::optional<redis_pubsub_event>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND` | 读取下一个确认或消息（仅可变左值可调用）。如果首个 `SUBSCRIBE` 或 `PSUBSCRIBE` 尚未写完，启动读取时抛 `std::logic_error`；建连或仅写出退订命令不开放读取。 |
| `void abort() noexcept` | 立即关闭连接（须在所属 Worker 线程调用，跨线程调用触发 `std::terminate()`）；等待中的 `read()` 以 `std::nullopt` 完成 |

`read()` 结果与失败：

| 情形 | 结果 |
| --- | --- |
| 收到确认或消息 | 返回事件 |
| 订阅被 `abort()`、自身令牌或 worker 关闭结束 | `std::nullopt` |
| 尚未完成任何订阅 | 抛 `std::logic_error` |
| 服务端关闭连接 | 抛 `redis_error(io_error)` |
| 错误回复（如频道被拒） | 抛 `redis_error(command_failed)`，连接保持打开 |
| 畸形推送 | 关闭连接，抛 `redis_error(protocol_error)` |
| 空闲探活无应答 | 关闭连接，抛 `redis_error(timeout)` |
| `operation.timeout_` 非正 | 调用处抛 `std::invalid_argument` |
| `operation.stop_token_` 启动前已停止 | 抛 `redis_error(cancelled)`，订阅保持打开 |
| 启动后 `operation` 或订阅超时 / 取消 | 关闭连接（中途中断的 Redis 连接不复用），抛 `redis_error(timeout)` / `redis_error(cancelled)` |

- **逐次选项**：`operation` 只约束本次读取，超时只能收紧订阅自身超时；其令牌只取消本次读取，订阅自身令牌仍以 `std::nullopt` 结束事件流。
- **关闭后**：订阅关闭后 `read()` 返回 `std::nullopt`，订阅命令抛 `redis_error(closing)`。

<a id="api-redis-entity-h"></a>

### 20.4 `"ruvia/redis_entity.h"` —— RediSearch HASH 实体、列、谓词与排序叶子头

源码：[../ruvia-web/include/ruvia/redis_entity.h](../ruvia-web/include/ruvia/redis_entity.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，公开包含 [`"ruvia/entity_storage.h"`](#api-entity-storage-h) 与 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不引入 `redis_executor.h`、`task.h`、`worker_ref.h` 或 `capability_scope.h`；实体头仅需包含本头，仓储与索引操作再包含 [`"ruvia/redis_repository.h"`](#api-redis-repository-h)）。
示例：[../examples/redis_orm.cpp](../examples/redis_orm.cpp)。

#### 20.4.1 统一 `RUVIA_MODEL` Redis 实体与选项宏

Redis 实体同样使用统一的 [`RUVIA_MODEL`](#api-model-schema-h)（`model_base`）声明，无需独立实体宏或基类：

- **模型级前缀选项**：`RUVIA_REDIS_PREFIX("prefix")` 展开为 `::ruvia::redis_prefix_option<::ruvia::fixed_string{"prefix"}>`（编译期要求非空）。同一模型最多声明一次。
- **字段级选项**：主键使用 `RUVIA_PK`，可空列使用 `RUVIA_NULLABLE`（均定义于 `"ruvia/model_schema.h"`）；其余读写、脏位追踪与出现性判定统一使用 `model_base` 的 `get` / `try_get` / `get_or` / `take` / `set` / `set_null` / `reset` / `is_present` / `is_null` / `has_value` / `is_dirty` / `mark_dirty` / `clear_dirty` / `clone`。
- **自由辅助函数**：
  - `template <redis_entity entity_type> constexpr std::string_view redis_key_prefix() noexcept`：返回 `RUVIA_REDIS_PREFIX` 声明的前缀原文；
  - `template <redis_entity entity_type, fixed_string field_name> constexpr redis_field_reference<entity_type, field_name> redis_column() noexcept`：返回编译期校验的强类型字段引用，用于构建谓词与排序。
- **组合约束**（编译期）：满足 `ruvia_model`，含 `RUVIA_REDIS_PREFIX`，恰好一个非空主键列（`RUVIA_PK` 且非 `RUVIA_NULLABLE`，类型为字符串、`uuid`、`RUVIA_ENUM` 或非字符整数），所有字段均为支持的 Redis 标量。
- **运行期约束**（构造 `redis_search_mapping<Entity>` 时）：前缀非空且不含 NUL；列名不得以 `__ruvia_` 开头。
- **所有权**：`RUVIA_MODEL` 实体禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与 `clone() const`；行集合为 [`entity_rows<Entity>`](#api-entity-storage-h)。

**公开概念（`redis_entity` / `redis_predicate_argument`）**：

| 概念 | 约束定义与语义 |
| --- | --- |
| `template <typename entity> concept redis_entity` | `ruvia_model<entity>`，包含 `RUVIA_REDIS_PREFIX(...)`，所有字段满足 Redis 标量约束且恰有一个非空 `RUVIA_PK` 主键列 |
| `template <typename value_type> concept redis_predicate_argument` | 能构造 Redis 谓词字面量的类型：`std::nullptr_t`、`std::string_view`、`const char*`（空指针抛 `std::invalid_argument`）、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`byte_view`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符整数与浮点 |


#### 20.4.2 列值类型与编码规则

- **允许的值类型**：[`ruvia::model_string`](#api-model-scalars-h)、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符类整数、`float`、`double`（以及 `std::string`）。
- **主键约束**：主键列须声明 `RUVIA_PK`、不可设 `RUVIA_NULLABLE`，且类型为字符串、`uuid`、`RUVIA_ENUM` 或非字符整数。
- **线上编码**：`bool` 存 `"1"` / `"0"`；整数为十进制；浮点以 `max_digits10` 有效位通用格式编码，非有限值抛 `std::invalid_argument`；`uuid` / `decimal` / 日期时间戳 / `RUVIA_ENUM` 以规范文本编码，`ruvia::model_bytes` 原样存储二进制安全字节。

#### 20.4.3 谓词与排序

**`redis_predicate`** —— 拥有型过滤树；字面量文本在构建时复制，谓词可活得比构建它的字符串更久；编译结果独立拥有全部参数。

| 声明 | 说明 |
| --- | --- |
| `redis_predicate() noexcept = default` | 空谓词（`find` 时匹配全部，查询为 `*`） |
| `redis_predicate(const redis_predicate& other)` | 拷贝构造（深拷贝） |
| `redis_predicate& operator=(const redis_predicate& other)` | 拷贝赋值（深拷贝） |
| `redis_predicate(redis_predicate&&) noexcept = default` | 移动构造 |
| `redis_predicate& operator=(redis_predicate&&) noexcept = default` | 移动赋值 |
| `bool empty() const noexcept` | 是否为空 |
| `redis_predicate& and_where(const redis_predicate& other) & RUVIA_LIFETIMEBOUND` / `redis_predicate&& and_where(const redis_predicate& other) && RUVIA_LIFETIMEBOUND` | 与 `other` 取 AND；自身为空时变为 `other` 的拷贝；`other` 为空抛 `std::invalid_argument` |
| `redis_predicate& or_where(const redis_predicate& other) & RUVIA_LIFETIMEBOUND` / `redis_predicate&& or_where(const redis_predicate& other) && RUVIA_LIFETIMEBOUND` | 取 OR；空值规则同上 |
| `friend redis_predicate operator&&(redis_predicate left, const redis_predicate& right)` | AND；任一侧为空抛 `std::invalid_argument` |
| `friend redis_predicate operator\|\|(redis_predicate left, const redis_predicate& right)` | OR；任一侧为空抛 `std::invalid_argument` |
| `redis_predicate operator!() const` | 取反；空谓词抛 `std::invalid_argument` |

**`template <typename entity_type, fixed_string name> class redis_field_reference final`** —— 由 `ruvia::redis_column<Entity, "name">()` 取得；`entity_type` 须满足 `redis_entity`、`name` 须为其列（`static_assert`）。

谓词实参须满足公开概念 `redis_predicate_argument`（能构造 Redis 字面量）：`nullptr`、`std::string_view`、`const char*`（空指针抛 `std::invalid_argument`）、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`byte_view`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符类整数、浮点。

| 声明 | 说明 |
| --- | --- |
| `constexpr redis_field_reference() noexcept = default` | 默认构造零开销字段引用 |
| `template <redis_predicate_argument value_type> redis_predicate operator==(value_type&& value) const` | 等于 |
| `template <redis_predicate_argument value_type> redis_predicate operator!=(value_type&& value) const` | 不等于 |
| `template <redis_predicate_argument value_type> redis_predicate operator<(value_type&& value) const` | 小于（仅 NUMERIC） |
| `template <redis_predicate_argument value_type> redis_predicate operator<=(value_type&& value) const` | 小于等于（仅 NUMERIC） |
| `template <redis_predicate_argument value_type> redis_predicate operator>(value_type&& value) const` | 大于（仅 NUMERIC） |
| `template <redis_predicate_argument value_type> redis_predicate operator>=(value_type&& value) const` | 大于等于（仅 NUMERIC） |
| `redis_predicate is_null() const` | 字段缺失（等价 `== nullptr`） |
| `redis_predicate is_not_null() const` | 字段存在（等价 `!= nullptr`） |
| `template <redis_predicate_argument lower_type, redis_predicate_argument upper_type> redis_predicate between(lower_type&& lower, upper_type&& upper) const` | 闭区间；仅 NUMERIC 索引列，`nullptr` 边界抛 `std::invalid_argument` |
| `redis_predicate in(argument_list<in_value_type> values) const`<br>`template <typename elem_type> requires(std::same_as<elem_type, bool> && !std::same_as<in_value_type, bool>) redis_predicate in(std::initializer_list<elem_type> values) const`<br>`template <std::ranges::contiguous_range range_type> redis_predicate in(range_type&& values) const` | 属于列表（`in_value_type` 对字符串列取 `std::string_view`、字节列取 `byte_view`、其余取标量值类型，同时无缝接受 `{...}`、`std::array`、`std::span` 与 `std::vector<std::string>` 等连续容器；当 `!std::same_as<in_value_type, bool>` 时另提供 `std::initializer_list<bool>` 重载，避免 `{true, false}` 被窄化为整数并在编译期与运行期按列类型校验） |
| `redis_predicate not_in(argument_list<in_value_type> values) const`<br>`template <typename elem_type> requires(std::same_as<elem_type, bool> && !std::same_as<in_value_type, bool>) redis_predicate not_in(std::initializer_list<elem_type> values) const`<br>`template <std::ranges::contiguous_range range_type> redis_predicate not_in(range_type&& values) const` | 不属于列表且字段存在（规则同上） |
| `redis_predicate matches(std::string_view query) const` | RediSearch `TEXT` 全文词元匹配（`@col:(tokens)`，自动转义特殊字符；空或全空白抛 `std::invalid_argument`） |
| `redis_predicate contains(std::string_view term) const` | RediSearch `TEXT` 中缀匹配（`@col:*tokens*`；空或全空白抛 `std::invalid_argument`） |
| `redis_predicate starts_with(std::string_view prefix) const` | RediSearch `TEXT` 前缀匹配（`@col:tokens*`；空或全空白抛 `std::invalid_argument`） |
| `redis_order_term asc() const noexcept` | 升序排序键 |
| `redis_order_term desc() const noexcept` | 降序排序键 |

**`redis_order_term`** —— 只由 `redis_field_reference::asc()` / `desc()` 创建。

| 声明 | 说明 |
| --- | --- |
| `std::string_view column() const noexcept` | 排序列名 |
| `order_direction direction() const noexcept` | 方向（[`order_direction`](#api-entity-storage-h)） |

<a id="api-redis-repository-h"></a>

### 20.5 `"ruvia/redis_repository.h"` —— RediSearch 映射、索引与 `redis_repository<T>`

源码：[../ruvia-web/include/ruvia/redis_repository.h](../ruvia-web/include/ruvia/redis_repository.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 与 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)）。
示例：[../examples/redis_orm.cpp](../examples/redis_orm.cpp)。

#### 20.5.1 定位要点

- `repository.key_prefix()` 返回映射前缀的借用视图，仅可通过左值调用；能力失效时抛 `std::logic_error`。它与自由函数 `ruvia::redis_key_prefix<Entity>()` 对应同一前缀。

- **存储布局与零额外元数据字段**：HASH 键为 `<转义前缀>:<主键>`。前缀中每个 `:` 编为 `%3A`，每个 `%` 编为 `%25`，只在末尾附加一个分隔符 `:`；主键字节原样保留。各实体的 HASH 命名空间互不包含，按主键操作与 RediSearch 的 `PREFIX` 使用同一前缀；不额外写入实体类型或列存在性标记字段（空值查询由 RediSearch `INDEXMISSING` + `ismissing(@...)` 与 NUMERIC `-@col:[-inf +inf]` 原生支持）。索引名为 `<原始前缀>:idx`。
- **TAG 精确匹配按需影子字段与独立排序别名**：HASH 始终保留原始列值供读取与 `RETURN <col>` 投影返回原字节。由于 RediSearch 对 TAG token 存在 4096 字节截断、按逗号拆分、裁剪空白与 NUL 截断限制，ORM 写入**仅为映射配置中索引种类为 `redis_index_kind::tag` 的列**原子维护 2000 字节分块十六进制影子字段 `__ruvia_tag_<列名>`（未索引列或 `numeric` / `text` 列不写影子字段，避免冗余存储开销；首块 `x<hex>[z]`、后续块 `p<pos>x<hex>[z]`，逗号分隔；空串编码为 `x`；null 则删除影子字段；实体列名禁止以 `__ruvia_` 开头）。当 TAG 索引配置 `sortable_ = true` 时，`FT.CREATE` 另声明 `<列名> AS __ruvia_sort_<列名> TAG SORTABLE NOINDEX`，`SORTBY` 使用 `__ruvia_sort_<列名>`，从而保证 `RETURN <列名>` 始终返回未规范化的原始字节。外部直接对 HASH 执行 `HSET` / `HDEL` 不会维护影子字段，单独 `create_index()` 也不会补写影子字段；请统一经使用同一 `redis_search_mapping<Entity>` 的 repository 写入方法更新实体。
- **前缀单一来源**：前缀只来自实体上的 `RUVIA_REDIS_PREFIX("...")`；`redis_repository_config` 只描述索引列。
- **强类型映射复用**：`redis_search_mapping<entity_type>` 以实体类型为模板参数，在启动期以 `redis_search_mapping<Entity>::create(config)`（或 `redis_search_mapping<Entity>(config)`）构建一次并长期持有；请求内直接调用 `ruvia::redis(c).repository(mapping)`（自动推导 `entity_type`，编译期消除映射与实体不匹配的可能）；不需要连接即可编译查询。
- **显式建索引**：获取 repository 从不建索引；`create_index()` 须显式调用（通常启动时一次），已存在时由 Redis 报错。
- **脚本写入**：`insert` / `upsert` / `update` / 删除由原子 Lua 脚本执行，先发 `EVALSHA`，收到 `NOSCRIPT` 后在同一操作超时与取消边界内以 `EVAL` 正文重试；脚本先校验后写入。
- **分页**：FT.SEARCH 总是分页；`find()` / `find_and_count()` 未设 `limit_` 时返回 `offset_` 之后 `redis_find_default_limit`（100）条。见 [FT.SEARCH](https://redis.io/docs/latest/commands/ft.search/)。
- **数值精度**：RediSearch NUMERIC 字段是 double；谓词字面量与写入 NUMERIC 索引列的值必须有限且绝对值不超过 2^53−1（`9007199254740991`），否则抛 `std::invalid_argument`。写入和查询都先将 `float` 精确提升为 `double`，不窄化 `double`。

#### 20.5.2 使用指引

```cpp
#include "ruvia/redis_entity.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_repository.h"

RUVIA_MODEL(cached_user,
    RUVIA_REDIS_PREFIX("user"),
    RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(role, ruvia::model_string),
    RUVIA_REQUIRED_FIELD(score, std::int64_t),
    RUVIA_OPTIONAL_FIELD(bio, ruvia::model_string, RUVIA_NULLABLE));

const ruvia::redis_search_mapping<cached_user>& cached_user_mapping() {
    static const auto mapping = ruvia::redis_search_mapping<cached_user>::create({
        .indexes_ = {
            {.column_ = "role", .kind_ = ruvia::redis_index_kind::tag},
            {.column_ = "score", .kind_ = ruvia::redis_index_kind::numeric, .sortable_ = true},
            {.column_ = "bio", .kind_ = ruvia::redis_index_kind::text},
        },
    });
    return mapping;
}

auto repo = ruvia::redis(c).repository(cached_user_mapping());  // 自动推导 cached_user
co_await repo.create_index();                                   // 启动时一次

cached_user user;
user.set<"id">("42").set<"role">("admin").set<"score">(90).set_null<"bio">();
co_await repo.insert(user, {.ttl_ = std::chrono::minutes(10)});

// 过滤、TEXT 全文谓词与列投影（FT.SEARCH RETURN）
const std::array<ruvia::borrowed_text, 2> projection{"id", "role"};
auto rows = co_await repo.find({
    .select_ = projection,
    .where_ = (ruvia::redis_column<cached_user, "role">() == "admin")
        && (ruvia::redis_column<cached_user, "score">() >= 80)
        && ruvia::redis_column<cached_user, "bio">().starts_with("eng"),
    .order_ = ruvia::redis_column<cached_user, "score">().desc(),
    .limit_ = 20,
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

- **主键直达与列投影（`HMGET`）**：未投影的 `find_by_id(id)` 与带 `select_fields` 的 `find_by_id(id, select_fields)`（以及主键直达的 `find_first`）统一发送 `HMGET`：未投影时按实体声明的全部列名精确拉取（不拉取 `__ruvia_tag_*` 影子字段或外部无关字段），列投影时仅拉取所选列并自动补取主键校验归属（未选中列保持未出现）。带 `select_` 的 `find` / `find_and_count` 生成 `FT.SEARCH ... RETURN <n> <fields...>`。`find_first` / `exists` 在无 `order_` / `offset_` / `limit_` 且 `where_` 恰为 `主键 == 字面量` 时同样不经索引直达。`update_by_id`、`delete_by_id`、`expire_by_id`、`ttl_by_id`、`find_by_id` 直接接收满足 `redis_primary_key_id` 的主键值（主键列支持 `std::string`、`ruvia::model_string`、`uuid`、`RUVIA_ENUM` 与有符号/无符号原生整数）：**字符串主键 ID 二进制安全，允许包含内嵌 NUL 字节**，仅拒绝空字符串 `""` 或空指针 `const char* == nullptr`（抛 `std::invalid_argument`，注意实体前缀 `RUVIA_REDIS_PREFIX` 仍禁止含 NUL）；**整数主键 ID 按 `!std::in_range<pk_value_type>(id)` 在 `pk_value_type` 全范围（上下界）校验**，任何越界整数均同步抛 `std::invalid_argument`。
- **默认映射**：`repository<Entity>()` 使用无索引的共享映射，只适合按主键读写；在其上查询未索引列抛 `std::invalid_argument`，`create_index()` 抛 `std::invalid_argument`。
- **离线编译**：`mapping.compile_find(options)` / `compile_create_index()` / `compile_drop_index()` 产出 `redis_compiled_command`，可交 `redis_executor::command(std::move(command))` 执行，或用 `arguments()` / `take_arguments()` 交给其他驱动。

```cpp
auto command = cached_user_mapping().compile_find({.where_ = ruvia::redis_column<cached_user, "role">() == "admin"});
auto reply = co_await redis.command(std::move(command));
```

**谓词与索引种类**

| 索引种类 | 允许的列类型 | 支持的谓词 | 排序 |
| --- | --- | --- | --- |
| `tag` | 字符串、`bool`、整数（含超 $2^{53}-1$ 的 64 位有符号/无符号整数，如 Snowflake ID） | `==`、`!=`、`in`、`not_in`、`is_null`、`is_not_null`；按完整字节串比较，区分大小写，不按逗号拆分或忽略首尾空白；空串不同于缺失；字面量类型须与列相容（字符串列配字符串、`bool` 列配 `bool`、整数列配受检范围内的标准整数） | `sortable_ = true` 时按独立 `__ruvia_sort_<col>` 排序，保持原字段字节不变 |
| `numeric` | 整数、`float`、`double` | `==`、`!=`、`<`、`<=`、`>`、`>=`、`between`（闭区间）、`in`、`not_in`、`is_null`、`is_not_null` | `sortable_ = true` 时可排序 |
| `text` | 字符串 | `==`、`!=`、`in`、`not_in`（短语匹配）、`matches`（词元查询 `@col:(tokens)`）、`contains`（中缀通配 `@col:*tokens*`）、`starts_with`（前缀通配 `@col:tokens*`）、`is_null`、`is_not_null`（`ismissing(@<field>)`）；`matches` / `contains` / `starts_with` 空串或全空白抛 `std::invalid_argument` | `sortable_ = true` 时可排序 |
| 未索引列 | — | 除主键直达外抛 `std::invalid_argument` | 不可排序 |

- **组合**：`&&` / `||` / `!` 与 `and_where` / `or_where` 组合；嵌套深度上限 64，超出抛 `std::invalid_argument`。
- **空值语义**：`!=` 与 `not_in` 只匹配该列存在的实体（列为 null 的实体不匹配）；`in({})` 不匹配任何实体，`not_in({})` 匹配该列存在的全部实体；`in` / `not_in` 列表中的 `nullptr` 抛 `std::invalid_argument`。
- **主键空值**：比较中空字符串主键或 `nullptr` 主键抛 `std::invalid_argument`。
- **实体隔离**：谓词绑定其实体前缀；用于其他实体的 mapping 时抛 `std::invalid_argument`。
- **排序要求**：`order_` 列须为 `sortable_` 索引列，否则抛 `std::invalid_argument`；`count` 模式仍校验排序列但不排序。

**写入语义**

| 方法 | 键不存在 | 键已存在 | `affected_entities()` |
| --- | --- | --- | --- |
| `insert` | 创建；全部非空列必须已设置 | 不写入，也不检查未设置的必填列 | 创建为 `1`，已存在为 `0` |
| `upsert` | 创建；全部非空列必须已设置 | 只写入已设置的列；未设置的非空列须已存在于 HASH | `1` |
| `update` / `update_by_id` | 不写入 | 仅写入变脏且已设置的非主键列（无脏列且未设 `ttl_` / `persist_` 时校验主键未改后直接短路返回 `0` 不访问 Redis） | 存在并执行写入为 `1`，否则 `0` |
| `delete_by_id` / `remove` | — | `DEL` | 删除为 `1`，不存在为 `0` |

- **列状态**：已设置为值的列写入；已设置为 null 的可空列删除该字段；未设置（unset）或 `update` 路径下未变脏的列保持不变。
- **主键不可改**：`update_by_id` 的 `changes` 若设置了主键且与参数主键不同，抛 `std::invalid_argument`。
- **类型与必需列保护**：目标键不是 HASH 时脚本拒绝，抛 `redis_error(command_failed)`；缺少必需列同样以 `redis_error(command_failed)` 报告。
- **TTL**：`redis_write_options::ttl_` 在写入后 `PEXPIRE`；`persist_` 在写入后 `PERSIST`；两者都缺省时保留现有 TTL（新实体为持久）；未发生写入（如 `insert` 遇已存在或 `update` 脏位短路）时不改变 TTL。

**读取解码**：解码完成的实体自动调用 `clear_dirty()` 保持干净基态。键前缀不匹配、字段重复、必需列缺失（非投影路径）、存储主键与键不符抛 `redis_error(protocol_error)`；标量文本无法转换抛 [`conversion_error`](#api-entity-storage-h)；`find` 在索引匹配与加载之间过期的文档被跳过，因此一页可能少于 `limit`。

#### 20.5.3 查询、索引与写入配置及主键概念

**主键概念**：

| 概念 | 约束定义与语义 |
| --- | --- |
| `template <typename id_type, typename pk_value_type> concept redis_primary_key_id` | 文本类主键（`std::string`、`ruvia::model_string`、`uuid`、`RUVIA_ENUM`）接受 `pk_value_type` 原值或任意非 `nullptr_t` 的 `std::string_view` 可转换类型（二进制安全允许内嵌 NUL，空串或 `nullptr` 抛 `std::invalid_argument`）；整数主键接受任意非 `bool`/非字符标准整数并在运行期按 `std::in_range<pk_value_type>(id)` 校验全范围 |

**`inline constexpr std::uint64_t redis_find_default_limit = 100`** —— 未设 `limit_` 时的页大小。

**`redis_find_options`** —— Redis 列投影、过滤与分页（字段顺序与 `db_find_options` 对齐：`select_` 首字段；无 SQL 关系、锁或缓存选项）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `select_` | `borrowed_span<borrowed_text>` | `{}` | 可选列投影；非空时 `FT.SEARCH` 追加 `RETURN <n> <fields...>`（主键直达走 `HMGET`），仅解码所选列，其余列保持 unset |
| `where_` | `redis_predicate` | `{}` | 过滤条件；空为全部 |
| `order_` | `std::optional<redis_order_term>` | `{}` | 排序键（须为可排序索引列） |
| `offset_` | `std::optional<query_row_count>` | `{}` | 跳过条数；缺省为 0 |
| `limit_` | `std::optional<query_row_count>` | `{}` | 页大小；缺省为 `redis_find_default_limit` |

- **范围**：`offset_` / `limit_` 使用 [`query_row_count`](#api-entity-storage-h)（`0..INT64_MAX`，构造时检查）。

**`enum class redis_index_kind : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `none` | 未索引（仅内部表示；作为 `redis_index_config::kind_` 抛 `std::invalid_argument`） |
| `tag` | TAG 精确匹配索引（`CASESENSITIVE`、`INDEXMISSING`）；使用 ORM 维护的编码字段，读取的仍是原始列值 |
| `text` | TEXT 全文字段（`INDEXMISSING`）；支持全文短语/词元谓词与 `ismissing(@<field>)` 空值判定 |
| `numeric` | NUMERIC 字段 |

**`redis_index_config`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `column_` | `borrowed_text` | `{}` | 实体列名；须存在、唯一、仅含 `[A-Za-z0-9_]` |
| `kind_` | `redis_index_kind` | `redis_index_kind::tag` | 索引种类；须与列类型相容（见 20.5.2） |
| `sortable_` | `bool` | `false` | 是否可用于 `order_` |

**`redis_repository_config`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `indexes_` | `std::vector<redis_index_config>` | 空 | 索引列；键前缀只来自实体上的 `RUVIA_REDIS_PREFIX` |

**`enum class redis_search_mode : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `rows` | 普通分页查询：`LIMIT offset (limit_ 或 100)` |
| `first` | 页大小封顶为 1 |
| `count` | 只计数：`LIMIT 0 0`，校验全部选项但忽略分页 |

**`redis_write_options`** —— 缺省保留现有 TTL；新实体为持久。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `ttl_` | `std::optional<timeout_duration>` | `{}` | 写入后 `PEXPIRE`（向上取整至毫秒）；须为正且不超过 2^53−1 毫秒，且不可与 `persist_` 同用，否则抛 `std::invalid_argument` |
| `persist_` | `bool` | `false` | 写入后 `PERSIST` 清除 TTL |

**`redis_write_result`**

| 声明 | 说明 |
| --- | --- |
| `explicit constexpr redis_write_result(std::uint64_t affected_entities) noexcept` | 构造 |
| `constexpr std::uint64_t affected_entities() const noexcept` | 受影响实体数（0 或 1，见 20.5.2 写入语义） |

#### 20.5.4 `template <typename entity_type> class redis_search_mapping final`

以实体类型参数化的已校验、拥有型索引配置（`static_assert(redis_entity<entity_type>)`）；不需要连接、worker、`context` 或 `application`。

| 声明 | 说明 |
| --- | --- |
| `explicit redis_search_mapping(const redis_repository_config& config = {})`<br>`static redis_search_mapping create(const redis_repository_config& config = {})` | 构造或静态工厂创建强类型映射（`entity_type` 满足 `redis_entity`，即带 `RUVIA_REDIS_PREFIX` 与唯一非空 `RUVIA_PK` 的 `RUVIA_MODEL`）。校验前缀与索引列（未知列、重复列、非安全标识符、种类与列类型不符、列名以 `__ruvia_` 开头）并抛 `std::invalid_argument` |
| `redis_search_mapping(const redis_search_mapping& other)` | 拷贝构造（深拷贝） |
| `redis_search_mapping& operator=(const redis_search_mapping& other)` | 拷贝赋值（深拷贝） |
| `redis_search_mapping(redis_search_mapping&&) noexcept = default` | 移动；被移出的 mapping 再使用抛 `std::logic_error` |
| `redis_search_mapping& operator=(redis_search_mapping&& other) noexcept` | 移动赋值（交换内容） |
| `redis_compiled_command compile_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows) const` | 编译 `FT.SEARCH <prefix>:idx <query> LIMIT … [RETURN n fields…] [SORTBY col\|__ruvia_sort_<col> ASC\|DESC] DIALECT 2`；谓词/排序/投影误用抛 `std::invalid_argument` |
| `redis_compiled_command compile_create_index() const` | 编译 `FT.CREATE <prefix>:idx ON HASH PREFIX 1 <转义前缀>: SCHEMA …`，TAG 列在 `__ruvia_tag_<col>` 上建 `TAG CASESENSITIVE INDEXMISSING`（`sortable_ = true` 另追加 `<col> AS __ruvia_sort_<col> TAG SORTABLE NOINDEX`），TEXT 含 `INDEXMISSING`；没有索引列抛 `std::invalid_argument` |
| `redis_compiled_command compile_drop_index() const` | 编译 `FT.DROPINDEX <prefix>:idx`；只删除索引，从不删除文档 |

- **参数寿命**：编译结果独立拥有全部参数字节，不借用配置、谓词或 mapping。
- **Redis Search 兼容性**：`FT.CREATE` 可能把后一个 HASH 字段名当作前一列的选项（例如 Redis 8.10.3 中的 `sortable`）。需要建索引的实体列应避开 `SCHEMA` 字段选项名；`AS` 别名不能消除原始字段名的歧义。

#### 20.5.5 `redis_repository<entity_type>`

由 `redis_executor::repository(mapping)`（自动由 `redis_search_mapping<entity_type>` 推导 `entity_type`）或无索引 `repository<Entity>()` 创建（见 [20.1.6](#api-redis-executor-h)）；`entity_type` 须满足 `redis_entity`（`static_assert`）。repository 绑定所属 worker 的操作作用域并借用 mapping；作用域结束后调用抛 `std::logic_error`。全部操作方法为 `const`，返回 lazy `task`，失败语义同 [20.1.2 错误模型](#api-redis-executor-h)。

| 声明 | 说明 |
| --- | --- |
| `redis_repository(const redis_repository&) = delete` | 不可拷贝：每个 repository 持有一份作用域登记 |
| `redis_repository& operator=(const redis_repository&) = delete` | 不可拷贝赋值 |
| `redis_repository(redis_repository&& other) noexcept` | 移动：转移能力登记与借用的 mapping |
| `redis_repository& operator=(redis_repository&&) = delete` | 不可移动赋值 |
| `task<redis_write_result> insert(const entity_type& entity, redis_write_options options = {}) const` | 仅在不存在时创建；实体须有非空主键（否则抛 `std::invalid_argument`） |
| `task<redis_write_result> upsert(const entity_type& entity, redis_write_options options = {}) const` | 创建或更新已设置的列 |
| `task<redis_write_result> update(const entity_type& entity, redis_write_options options = {}) const` | 按实体主键执行脏字段增量更新（仅写已变脏且已设置的非主键列）；无脏列且未设 `ttl_` / `persist_` 时直接短路返回 `0` 不访问 Redis |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<redis_write_result> update_by_id(const id_type& id, const entity_type& changes, redis_write_options options = {}) const` | 按主键值对已存在实体执行脏字段增量更新（公开概念 `redis_primary_key_id` 约束 `id_type` 匹配主键文本、`uuid`、`RUVIA_ENUM` 或整型；无脏列且无 TTL 选项时短路返回 `0`） |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<std::optional<entity_type>> find_by_id(const id_type& id) const` | 按主键值 `HMGET` 直读实体全部声明列（无需索引，不拉取 `__ruvia_tag_*` 等影子字段） |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<std::optional<entity_type>> find_by_id(const id_type& id, argument_list<std::string_view> select_fields) const` | 按主键值 `HMGET` 列投影直读实体（未选中列保持未出现，自动校验主键归属） |
| `task<entity_rows<entity_type>> find(const redis_find_options& options = {}) const` | 一页实体（`rows` 模式，支持 `select_` 列投影，兼容 RESP2 与 RESP3 搜索回复） |
| `task<std::optional<entity_type>> find_first(const redis_find_options& options = {}) const` | 首个匹配；主键直达时统一走 `HMGET`（未投影拉取全部声明列，带 `select_` 仅拉取投影列），否则 `first` 模式 |
| `task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const redis_find_options& options = {}) const` | 一页实体与匹配总数（总数不受分页影响） |
| `task<std::uint64_t> count(const redis_find_options& options = {}) const` | 匹配总数（`count` 模式） |
| `task<bool> exists(const redis_find_options& options = {}) const` | 是否存在匹配；主键直达时 `EXISTS` |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<redis_write_result> delete_by_id(const id_type& id) const` | 按主键值删除 |
| `task<redis_write_result> remove(const entity_type& entity) const` | 按实体主键删除 |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<bool> expire_by_id(const id_type& id, timeout_duration ttl) const` | 按主键值 `EXPIRE`（向上取整为秒）；非正 `ttl` 抛 `std::invalid_argument`；键不存在为 `false` |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<redis_ttl> ttl_by_id(const id_type& id) const` | 按主键值 `PTTL`，返回 [`redis_ttl`](#api-redis-value-h) |
| `task<void> create_index() const` | 执行 `compile_create_index()`；服务端错误回复（包括索引已存在）抛 `redis_error(command_failed)` |
| `task<void> drop_index() const` | 执行 `compile_drop_index()`，保留文档 |

<a id="api-redis-config-h"></a>

### 20.6 `"ruvia/redis_config.h"` —— Redis 连接池配置叶子头

源码：[../ruvia-web/include/ruvia/redis_config.h](../ruvia-web/include/ruvia/redis_config.h)

编译门槛：仅 `RUVIA_ENABLE_REDIS`（[`"ruvia/redis_executor.h"`](#api-redis-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器与命令表）。

**枚举**

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class redis_protocol_version : std::uint8_t` | `resp2 = 2`, `resp3 = 3` | 建连阶段 `HELLO` 协商的 RESP 协议版本 |

**`struct redis_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `host_` | `std::string` | `"127.0.0.1"` | 经校验的不带方括号的传输主机；DNS 名可保留一个结尾点；非 IP 字面量在事件循环阻塞池上解析 |
| `port_` | [`port_number`](ruvia-http.md#api-ip-address-h) | `6379` | 窄化前检查范围；必须非零 |
| `username_` | `std::string` | 空 | ACL 用户名；非空时连接建立后首先发送 `AUTH username password` |
| `password_` | `std::string` | 空 | 口令；非空时连接建立后首先发送 `AUTH [username] password` |
| `tls_` | [`client_tls_config`](#api-client-transport-config-h) | `{}` | TLS 必须验证服务端身份；显式明文用 `disabled`，`insecure_skip_verify` 在配置时抛 `std::invalid_argument` |
| `database_` | `std::uint32_t` | `0` | 逻辑库编号；非零时在 `AUTH` 与可选 `HELLO` 之后发送 `SELECT` |
| `pool_size_per_worker_` | `positive_size` | `4` | 每 worker 常规连接数（强类型保证 `>= 1`）；普通命令符合条件时通过有界自动流水线共享池连接，显式 `pipeline()`、`multi()` 与 `in_watched_transaction()` 各自独占一条池连接租约 |
| `blocking_pool_size_per_worker_` | `std::size_t` | `1` | 每 worker 阻塞池连接数（同别名下独立、懒建连；设为 `0` 时禁用阻塞池，阻塞命令返回 `backend_error_code::not_configured`） |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 一个截止期统一覆盖 DNS、凭据／默认 CA 准备、TCP/TLS 建立、`AUTH`、`HELLO` 与 `SELECT`；`std::nullopt` 关闭 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 常规池上整条逻辑命令或整个 pipeline（写出与全部回复读取）的总期限，不按 I/O 等待重启；启动命令取两者较早者；阻塞池不继承；`std::nullopt` 关闭 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(1)` | 获取连接槽的期限；`std::nullopt` 关闭 |
| `max_reply_bytes_` | `std::optional<positive_size>` | `64 * 1024 * 1024` | 单个回复字节上限；`std::nullopt` 关闭；强类型保证配置值 `>= 1` |
| `max_array_depth_` | `positive_size` | `64` | 回复数组嵌套深度上限；强类型保证 `>= 1` |
| `tcp_` | [`client_tcp_config`](#api-client-transport-config-h) | `{.keep_alive_ = tcp_keep_alive_policy::system_default}` | TCP 选项 |
| `subscription_ping_interval_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 订阅连接在 `read()` 等待期间的空闲探活间隔（语义见 [20.3.1 Pub/Sub](#api-redis-subscription-h)）；`std::nullopt` 关闭；配置值必须大于零 |
| `protocol_version_` | `std::optional<redis_protocol_version>` | `std::nullopt` | 可选建连阶段在 `AUTH` 之后、`SELECT` 之前经 `HELLO 2` / `HELLO 3` 协商 RESP 版本（严格校验属于 `{resp2, resp3}`）；未设置时不发送 `HELLO` |

- **校验时机**：构造 `redis_client` 或注册别名时校验；端口为零、池大小/字节上限/深度为零（`positive_size` 构造处拦截）、配置的超时/探活间隔非正或非法 `protocol_version_` 枚举值均抛 `std::invalid_argument`。
- **超时类型**：`timeout_duration` 见 [`"ruvia/timeout_duration.h"`](ruvia-core.md#api-timeout-duration-h)。

**`struct redis_registration_config final`**（传给 `host.install(ruvia::use_redis(config))`）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | 连接池别名 |
| `config_` | `redis_config` | `{}` | 连接池配置 |

<a id="api-redis-session-h"></a>

### 20.7 `"ruvia/redis_session.h"` —— Redis Session 存储与中间件

源码：[../ruvia-web/include/ruvia/redis_session.h](../ruvia-web/include/ruvia/redis_session.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/session.h"`](#api-session-h)）。
示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 20.7.1 定位要点

- **职责分离**：[`"ruvia/session.h"`](#api-session-h) 不含任何 Redis 依赖，仅提供通用 `session_store`、`run_session` 与 `session_middleware`；本头提供开箱即用的 Redis 后端工厂 `make_redis_session_store` 与按需解析 Worker Redis 能力的 `redis_session_middleware`。
- **per-worker 绑定与不可变拷贝安全**：`redis_session_middleware` 无默认构造（强制显式传入含有效签名密钥的 `redis_session_config`），自身持不可变配置且支持拷贝构造、`const` `invoke`，内部通过 `run_session` 在每个请求上按需调用 `ruvia::redis(c, config.redis_alias_)` 解析当前 Worker 本地 Redis 连接池，适用于路由修饰器、`application::use<redis_session_middleware>(config)` / `use_at<redis_session_middleware>(scope, config)` 与 `router::use<redis_session_middleware>(config)`。

```cpp
#include "ruvia/app.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_session.h"
#include "ruvia/routes.h"

class session_controller final {
public:
    ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
        co_return ruvia::response::text(ruvia::session(c).payload());
    }
};

void register_session_routes(ruvia::routes& r) {
    r.get("/session", &session_controller::read);
}

// 启动前挂载（显式传入非空签名密钥）：
app.routes(register_session_routes)
    .use_at<ruvia::redis_session_middleware>(
        {.prefix_ = "/session"},
        ruvia::redis_session_config{.session_ = {.secret_ = session_secret}});
```

#### 20.7.2 配置、工厂与中间件

**`struct redis_session_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `redis_alias_` | `std::string` | `"default"` | Worker 本地 Redis 连接池别名 |
| `key_prefix_` | `std::string` | `"sess:"` | Redis 键前缀（不得为空） |
| `session_` | [`session_config`](#api-session-h) | `{}` | Cookie 名称、HMAC 签名密钥（必填）、TTL、安全属性、并发冲突策略等通用会话配置 |

**工厂函数与 `class redis_session_middleware final`**

| 声明 | 说明 |
| --- | --- |
| `std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix = "sess:")` | 创建借用所属 Worker `redis` 能力的内置 Redis `session_store`；`key_prefix` 为空抛 `std::invalid_argument`，`redis` 能力过期后调用存储方法抛 `std::logic_error` |
| `explicit redis_session_middleware(const redis_session_config& config)` | 唯一公开配置构造（无无参默认构造）；同步校验 `key_prefix_` 与 `session_`（空 `secret_` 等非法配置抛 `std::invalid_argument`） |
| `redis_session_middleware(const redis_session_middleware&) = default` | 可拷贝构造（配置字段全 `const`）；拷贝赋值与移动赋值均 `= delete` |
| `task<void> invoke(context& c, next& next) const` | 加载/提交服务端会话状态并继续中间件链 |

---

