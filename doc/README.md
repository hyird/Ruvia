# Ruvia 文档索引

每个 CMake target 对应一份公开 API 手册，跨四库共享的公开契约规范统一定义于 [api-contract.md](api-contract.md)。无论通过安装包还是 `add_subdirectory` 接入，下游都只应使用目标公开的头文件和非 `detail` 符号。

## 1. API 契约规范与 Target 手册

- **全局公开契约规范**：[api-contract.md](api-contract.md) —— 公开边界与单向分层、契约明界与边界单检、所有权/借用/集合传参与移动后状态、协程与等待物生命期、Worker 亲和/单车道并发/回调三要素、四级错误分流与声明式宏契约。

| CMake Target | 完整公开 API 与使用指南 | 公开头目录 |
| --- | --- | --- |
| `ruvia::core` | [ruvia-core.md](ruvia-core.md) | [`ruvia-core/include/ruvia/`](../ruvia-core/include/ruvia) |
| `ruvia::http` | [ruvia-http.md](ruvia-http.md) | [`ruvia-http/include/ruvia/`](../ruvia-http/include/ruvia) |
| `ruvia::web` | [ruvia-web.md](ruvia-web.md) | [`ruvia-web/include/ruvia/`](../ruvia-web/include/ruvia) |
| `ruvia::db` | [ruvia-db.md](ruvia-db.md) | [`ruvia-db/include/ruvia/`](../ruvia-db/include/ruvia) |

手册按公开头组织，包含类型、函数与重载、公开成员、枚举、常量、概念和宏及其前置条件、借用期、移动后状态、并发车道与错误/终止分支；条件功能在所属 target 中说明，不另设平行手册。核心生命周期、协议状态机与 Web 驱动的契约分别在其定义 target 中维护，跨层只链接引用。

---

## 2. 构建、安装与 CMake 接入

### 2.1 CMake 选项与条件编译宏

项目提供以下构建与功能开关：

| CMake 选项 | 默认值 | 公开编译宏 | 说明 |
| --- | --- | --- | --- |
| `RUVIA_BUILD_CORE` | `ON` | `ASIO_STANDALONE`、`ASIO_NO_DEPRECATED`、`ASIO_DISABLE_SMALL_BLOCK_RECYCLING`、`ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING`（`ruvia::core`） | 构建 `ruvia::core` |
| `RUVIA_CORE_USE_SYSTEM_ALLOCATOR` | `OFF` | — | 用系统分配器替代 Core 默认的 mimalloc；可由最终链接目标覆盖，见下文 |
| `RUVIA_BUILD_HTTP` | `ON` | — | 构建 `ruvia::http` |
| `RUVIA_BUILD_WEB` | `ON` | — | 构建 `ruvia::web`（需开启 `CORE` 与 `HTTP`；零 DB/Redis 依赖与宏） |
| `RUVIA_BUILD_DB` | `OFF` | — | 构建并安装可选 `ruvia::db`（安装 `"ruvia/entity_storage.h"` / `"ruvia/entity_interop.h"` 及已启用驱动公开头）；开启任一 DB/Redis 驱动即构建此组件，不改写该缓存开关；需 `RUVIA_BUILD_WEB=ON` 且至少启用一个驱动 |
| `RUVIA_BUILD_EXAMPLES` | `OFF` | — | 构建 `examples/` 下的示例程序（需开启 `WEB`） |
| `RUVIA_BUILD_TESTS` | `OFF` | — | 构建 `tests/` 测试套件 |
| `RUVIA_ENABLE_HTTP2` | `ON` | `RUVIA_ENABLE_HTTP2`（`ruvia::http`，经链接传递给 `ruvia::web`） | 启用 nghttp2 会话与 HTTP/2 公开 API；与 `RUVIA_ENABLE_HTTP3` 相互独立 |
| `RUVIA_ENABLE_HTTP3` | `ON` | `RUVIA_ENABLE_HTTP3`（`ruvia::http`，经链接传递给 `ruvia::web`） | 启用 nghttp3/ngtcp2 协议层与 Web QUIC TLS 接入；与 `RUVIA_ENABLE_HTTP2` 相互独立 |
| `RUVIA_ENABLE_MARIADB` | `OFF` | `RUVIA_ENABLE_MARIADB`、`RUVIA_ENABLE_DATABASE`（`ruvia::db`） | 归属 `ruvia::db`（自动开启 `RUVIA_BUILD_DB`）；启用 MariaDB 驱动与 13 个可移植 SQL/ORM 公开头（`"ruvia/db_config.h"` / `"ruvia/db_result.h"` / `"ruvia/db_sql_literal.h"` / `"ruvia/db_executor.h"` / `"ruvia/db_migration.h"` / `"ruvia/db_expr.h"` / `"ruvia/db_query.h"` / `"ruvia/db_query_cache_store.h"` / `"ruvia/db_schema.h"` / `"ruvia/db_entity.h"` / `"ruvia/db_entity_codec.h"` / `"ruvia/db_relations.h"` / `"ruvia/db_repository.h"`） |
| `RUVIA_ENABLE_POSTGRESQL` | `OFF` | `RUVIA_ENABLE_POSTGRESQL`、`RUVIA_ENABLE_DATABASE`（`ruvia::db`） | 归属 `ruvia::db`（自动开启 `RUVIA_BUILD_DB`）；启用 PostgreSQL 驱动、ORM、上述 13 个可移植 SQL/ORM 公开头及 4 个 PostgreSQL 专有公开头（`"ruvia/db_pg_types.h"` / `"ruvia/db_pg_query.h"` / `"ruvia/db_pg_schema.h"` / `"ruvia/db_pg_repository.h"`） |
| `RUVIA_ENABLE_REDIS` | `OFF` | `RUVIA_ENABLE_REDIS`（`ruvia::db`） | 归属 `ruvia::db`（自动开启 `RUVIA_BUILD_DB`）；启用 `"ruvia/redis_config.h"` / `"ruvia/redis_value.h"` / `"ruvia/redis_executor.h"` / `"ruvia/redis_subscription.h"` / `"ruvia/redis_entity.h"` / `"ruvia/redis_repository.h"` / `"ruvia/redis_session.h"`（含 `make_redis_session_store` 与 `redis_session_middleware`；`"ruvia/session.h"` 留在 `ruvia::web` 且零 Redis 依赖）与 Redis 查询缓存后端 |

本表是公开编译定义与选项的唯一来源；“公开编译宏”列均为 `PUBLIC` 编译定义，下游链接对应 target 即继承，不得取消或改写。此外每个组件 target（`ruvia::core`、`ruvia::http`、`ruvia::web`、`ruvia::db`）无条件传播：

| 条件 | PUBLIC 编译定义 / 选项 | 说明 |
| --- | --- | --- |
| 全部编译器 | `cxx_std_20`（编译特性） | 使用方至少以 C++20 编译 |
| MSVC | `_WIN32_WINNT=0x0A00` | 以 Windows 10 API 为目标 |
| MSVC | `/utf-8`、`/Zc:preprocessor`、`/permissive-` | 源码与执行字符集为 UTF-8；符合标准的预处理器与语言模式 |

- **Asio 定义一致**：凡包含 Asio 的翻译单元都必须看到 `ruvia::core` 的四个 `ASIO_*` 定义；两个分配器后端均关闭 Asio 处理器小块缓存与 awaitable 帧缓存，并禁用 Asio 弃用接口。

顶层构建在未指定 `CMAKE_TOOLCHAIN_FILE` 时从环境变量 `VCPKG_ROOT` 选择 vcpkg，并加载项目 triplet、按开关选择 manifest 特性。子项目由宿主提供工具链与依赖清单。未启用功能不编译对应源码，也不安装相应公开头文件。

- **协议裁剪单一来源**：HTTP/2、HTTP/3 的源码与安装头共用同一套协议路径选择规则。

依赖使用当前 vcpkg 端口；Core 要求 mimalloc 3.5+，HTTP 公开依赖 `tl-expected`（`tl::expected`），HTTP/3 要求 ngtcp2 1.26.0+ 与 nghttp3 1.18.0+。非 Windows 静态 mimalloc 必须启用 `override`，不得叠加其他全局分配器替换。

### 2.2 在下游 CMake 项目中使用

安装 Ruvia：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    -DRUVIA_ENABLE_POSTGRESQL=ON -DRUVIA_ENABLE_REDIS=ON
cmake --build build --config Release -j$(nproc)
cmake --install build --config Release --prefix /path/to/install
```

在下游项目的 `CMakeLists.txt` 中按需引入（纯 Web 服务无需 DB/Redis 依赖；需要 SQL/Redis 时额外请求 `db` 组件并链接 `ruvia::db`）：

```cmake
cmake_minimum_required(VERSION 3.28)

if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

project(my_service LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 纯 Web 服务（零 DB / Redis 依赖）：
find_package(ruvia 2.0 CONFIG REQUIRED COMPONENTS core http web)

add_executable(my_web_service src/main.cpp)
target_link_libraries(my_web_service PRIVATE ruvia::web)

# 启用数据库 / ORM / Redis 时额外请求 db 组件并链接 ruvia::db：
# find_package(ruvia 2.0 CONFIG REQUIRED COMPONENTS core http web db)
# target_link_libraries(my_data_service PRIVATE ruvia::db)
```

消费方提供与 Ruvia 匹配的依赖清单和工具链：非 Windows 为 mimalloc 启用普通 `override` 特性；Windows 使用普通 mimalloc 依赖与上述静态 CRT，不需要 overlay、对象导出或 EXE 后处理，也不覆盖宿主的标准分配接口。独立 HTTP 组件不依赖 mimalloc。`add_subdirectory` 宿主自行提供依赖清单和工具链。

启用 ASan、TSan 等会拦截内存分配的 Sanitizer 时，对最终链接 Core 的目标显式选择系统分配器。普通安装包同时提供两个后端，不必为此重建 Ruvia：

```cmake
set_property(TARGET my_web_service PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
```

该属性设置在可执行文件或实际链接 Core 的动态库上，不设置在中间静态库上。进程内实际链接 Core 的目标须选择一致的分配器；该属性无法移除其他库已引入的全局分配器。CMake 不会根据编译或链接选项自动选择后端，Sanitizer 的编译和链接选项仍由下游设置。默认使用 mimalloc；构建 Ruvia 源码（包括 `add_subdirectory`）时可用 `-DRUVIA_CORE_USE_SYSTEM_ALLOCATOR=ON` 更改源码构建及其安装包的默认值。单个最终链接目标上的属性优先。安装包仍要求能找到 mimalloc 依赖，但系统分配器目标不链接它。选择系统分配器不会给预编译的 Ruvia 代码补充 Sanitizer 插桩。

- **重编译**：升级后重新编译并链接下游；不同版本的库、对象文件与头不能混用，不承诺跨版本 ABI。
- **CMake 版本**：安装包版本不得低于请求版本。`0.x` 要求主版本和次版本相同，`1.x` 起要求主版本相同。`2.0.0` 满足 `2.0` 请求，不满足 `1.x` 请求；需要锁定 `2.0.0` 时用 `find_package(ruvia 2.0.0 EXACT CONFIG REQUIRED COMPONENTS web)`。

#### 从 1.3.x 升级到 2.0

- **Core**：按[迁移指南](ruvia-core.md#15-从旧版-core-迁移)调整停止钩子、`timeout_duration`（移除裸整数毫秒构造）、`deferred_wake`、`request_stop()`、`acquire_lane`、`one_shot<void>`、外部 Asio 循环和 Windows 异步汇合。`submit`、`spawn`、`async_start`、`as_awaitable` 以 `task&&` 接管，普通临时值或 `std::move(task)` 调用不变；显式声明的函数指针类型须更新。
- **HTTP**：按 [api-contract.md](api-contract.md) 统一 `bytes()`/`text()`/`take_bytes()`/`take_text()` 命名、`codec_state`、`take_parsed_request() &&`、`extract_trailers() &`、H2/H3/QUIC 服务端/客户端拆分选项、`editable_http_headers::transact()` 全容器回滚及 `try_http2_error()`/`try_http3_error()`；`http3_request_head.h` 已移除，改用 `ruvia/http_multiplexed_stream.h` 的 `http_stream_request_head_event`。
- **Web**：Model、JSON、Form、Schema 与校验头改由 `ruvia::web` 提供（`RUVIA_MIN_BYTES`/`MAX_BYTES` 与 `RUVIA_MIN_CHARS`/`MAX_CHARS` 拆分，`RUVIA_ENUM(...);` 统一带末尾 `;`）；请求体读取迁至可变 `context&`（`c.read_body`/`read_body_text_view`/`read_body_bytes_view`/`read_json*`/`read_form*`/`read_multipart`/`body_stream`/`multipart_stream`），`c.request()` 回归纯只读；升级路由统一为 `upgraded_context&`；应用错误改为 `http_error_view`/`http_error_value`；跨宿主配置统一为 `append_listener`/`set_listeners`/`clear_listeners` 及 `set_*`/`add_*`/`clear_*`/`disable_*` 动词；会话句柄正名 `request_session` 且彻底剥离 Redis 依赖；`http_client`（`http_executor`）与 `resolve_dns` 全面迁移至 `tl::expected<..., http_client_failure>`；JWT 改为 `std::variant` 封闭凭据并支持 RS256/ES256/EdDSA 与多密钥 `kid` 轮换。
- **DB**：宿主挂载移除自由函数双轨，统一为 `host.install(use_db/clear_db/use_redis/clear_redis/bind_db/bind_redis)`，`redis_session_middleware` 位于 `"ruvia/redis_session.h"`；执行器入口正名 `client.executor()`、`db_repository::truncate()`、`redis_executor::multi()`、`db_expr::column(col)` + `table_column(table, col)`；PostgreSQL 专属算子/子句/锁/游标全量收口至 `"ruvia/db_pg_types.h"` / `"ruvia/db_pg_query.h"` / `"ruvia/db_pg_schema.h"` / `"ruvia/db_pg_repository.h"`；DDL 与查询选项全面移除裸 `bool`；实体宏 `RUVIA_DB_ENTITY(...);` / `RUVIA_DB_PROJECTION(...);` / `RUVIA_REDIS_ENTITY(...);` 统一要求末尾 `;`；自定义 `db_query_cache_store` 须更新[插件接口](ruvia-db.md#api-db-query-cache-store-h)，相关部署还须核对 [SQL 迁移锁](ruvia-db.md#api-db-migration-h)及 [Redis ORM 键和索引迁移](ruvia-db.md#api-redis-repository-h)。

安装消费回归 `ruvia_package_lookup` 用 `2.0.0` 精确版本查找已安装的 `ruvia::web`，运行从 `v1.3.0` 示例移植的路由，覆盖实际 PUT 正文与路由参数、中间件、JSON 模型和错误响应。

#### 从 2.0.0-b1 升级到 2.0.0

`http_known_length_request_content` 同时提供 `bytes()`（返回 `std::optional<byte_view>`）与 `text()`（返回 `std::optional<std::string_view>`），`http_request_content_plan::bytes(...)` 工厂不变。

#### 静态库中的控制器链接（`ruvia_link_controllers`）

控制器通过 `RUVIA_ROUTES_BEGIN(Controller)` 宏在 `main()` 之前注册路由。若可执行文件未直接引用控制器符号，普通链接可能丢弃静态库中的控制器目标文件。通过 `find_package(ruvia REQUIRED COMPONENTS web)` 或启用 Web 的 `add_subdirectory` 接入后，均可用 `ruvia_link_controllers` 链接静态库或对象库，并保留其链接依赖。其他库已间接链接同一控制器静态库时，用法不变：

```cmake
add_library(user_controllers STATIC src/user_controller.cpp)
target_link_libraries(user_controllers PUBLIC ruvia::web)

add_executable(my_service src/main.cpp)
target_link_libraries(my_service PRIVATE ruvia::web)
ruvia_link_controllers(my_service user_controllers)
```

---

## 3. 示例程序全集索引

仓库 `examples/` 下包含 30 个可独立运行的示例程序（开启 `-DRUVIA_BUILD_EXAMPLES=ON` 构建）：

后端示例通过 `backend_config.h` 共享启动配置：先加载可执行文件旁的 `.env`，进程环境优先；`RUVIA_DB_*` 选择 SQL 连接，`RUVIA_REDIS_*` 选择 Redis 连接（包括 `DATABASE`、认证与 TLS）。ORM 查询缓存使用独立前缀 `RUVIA_ORM_CACHE_REDIS_*`。

示例的 TLS 文件路径可不设，不可设为空字符串；证书和私钥必须成对提供。`runtime_config` 缺少主身份时拒绝启动已配置的 HTTPS、SNI 或客户端证书策略，不回退到明文。`database` 的 `RUVIA_DB_DRIVER` 如显式设置，须为本次构建启用的 `mariadb` 或 `postgresql`。

`basic_http` 和 `middleware_next` 的受保护路由默认拒绝访问，分别通过进程环境变量 `RUVIA_ADMIN_TOKEN` 和 `RUVIA_DEMO_KEY` 设置令牌。它们和演示 JWT 签发的 `auth_jwt` 只监听回环地址。示例签发的 JWT 和签名 Cookie 在进程重启后失效。

独立服务使用不同端口：基础 HTTP `8080`、请求策略 `8097`、运维 `8098`、HTTP 客户端网关 `8099`。客户端示例的上游地址保持各自注释所述配置。

| 示例文件 | CMake Target | 所需开关 | 核心演示内容 |
| --- | --- | --- | --- |
| [basic_http.cpp](../examples/basic_http.cpp) | `ruvia_example_basic_http` | 默认 | 控制器与嵌套路由组、中间件、路径参数 `:id` 与通配符 `*`、Query/Header/Cookie 读取、文本/JSON/重定向/错误响应、`url_for`、全局与前缀级 `on_error` / `on_not_found` |
| [api_surface.cpp](../examples/api_surface.cpp) | `ruvia_example_api_surface` | 默认 | `context` / `context_request` / `http_response` 完整接口：`negotiate` 内容协商、多方法路由 `RUVIA_ALL` / `RUVIA_ON`、缓冲式 `read_multipart()`、签名 Cookie、流式 `PUT` / `PATCH` |
| [models_validation.cpp](../examples/models_validation.cpp) | `ruvia_example_models_validation` | 默认 | `RUVIA_MODEL` 原生标量与富类型声明、`RUVIA_MIN_BYTES` / `RUVIA_MAX_BYTES` / `RUVIA_MIN_CHARS` / `RUVIA_MAX_CHARS` 校验规则、递归模型 `model_boxed_array`、`ruvia::model_bytes`（Base64）、`json_body` / `form_body` / `query_model` / `path_model` / `header_model` / `cookie_model` 等自动请求绑定校验与 `json_if` / `form_if` |
| [model_values.cpp](../examples/model_values.cpp) | `ruvia_example_model_values` | 默认 | 使用 `ruvia::web` 的 `parse_json` / `to_json` / `append_json` / `parse_form`、`ruvia::model_string` / `ruvia::model_bytes` / `ruvia::model_array` / `ruvia::model_boxed_array`、`model_parse_options` 与动态 JSON 视图（`json_value` / `json_object` / `visit_pointer`） |
| [middleware_next.cpp](../examples/middleware_next.cpp) | `ruvia_example_middleware_next` | 默认 | 中间件职责链、前置/后置响应头处理、`co_await next_value()` 与 `c.respond(...)` 短路拦截 |
| [request_policies.cpp](../examples/request_policies.cpp) | `ruvia_example_request_policies` | 默认 | 路由级请求体大小限制 `body_limit<N>`、请求级状态 `c.state()`、子请求 `c.dispatch(...)` 与 `csrf_middleware` |
| [files_static.cpp](../examples/files_static.cpp) | `ruvia_example_files_static` | 默认 | 单文件响应 `c.file()`、不可变静态快照 `static_root_snapshot` 与 `c.static_file()`、定时刷新 `static_root_publisher`、Range、ETag 与预压缩 |
| [streaming.cpp](../examples/streaming.cpp) | `ruvia_example_streaming` | 默认 | 流式请求体 `body_stream()`、流式 Multipart `multipart_stream()`、分块文本流 `stream_text()` 与 SSE `stream_sse()` |
| [http_features.cpp](../examples/http_features.cpp) | `ruvia_example_http_features` | 默认 | `103 Early Hints`（`c.inform`）、RFC 9218 优先级（`response_options::priority_`）、HTTP/2 Server Push（`c.push`）、`ORIGIN` / `ALTSVC` 通告与请求/响应 Trailer |
| [websocket.cpp](../examples/websocket.cpp) | `ruvia_example_websocket` | 默认 | WebSocket 服务端路由（`RUVIA_GET_WS`）、子协议协商、心跳与关闭握手、零拷贝帧回显 |
| [http_client.cpp](../examples/http_client.cpp) | `ruvia_example_http_client` | 默认 | 控制器内 `c.http_client()` 出站请求与 `pipe_to` 流式响应透传 |
| [http_client_advanced.cpp](../examples/http_client_advanced.cpp) | `ruvia_example_http_client_advanced` | 默认 | 独立 `worker_pool` 上的 `http_client`：流式上传、Trailer、`100-continue`、Server Push、`ORIGIN` / `ALTSVC` 通告、重定向观测与 `result_budget_` |
| [websocket_client.cpp](../examples/websocket_client.cpp) | `ruvia_example_websocket_client` | 默认 | 出站 WebSocket 会话 |
| [tunnels.cpp](../examples/tunnels.cpp) | `ruvia_example_tunnels` | 默认 | HTTP/1.1 & HTTP/2 `CONNECT` 字节流隧道与 RFC 9298 `CONNECT-UDP` 数据报隧道 |
| [runtime_config.cpp](../examples/runtime_config.cpp) | `ruvia_example_runtime_config` | 默认 | `.env` 加载、全局与前缀中间件、连接与入站缓冲预算限制、协商压缩、CORS、TLS / mTLS / SNI 与 HTTP 自动跳转 HTTPS |
| [ops.cpp](../examples/ops.cpp) | `ruvia_example_ops` | 默认 | `security_headers_middleware`、全局与路由级 `rate_limit`、健康与就绪探针、`trusted_proxies`、`stats()`、生命周期与日志钩子 |
| [workers_blocking.cpp](../examples/workers_blocking.cpp) | `ruvia_example_workers_blocking` | 默认 | Worker 局部状态 `use_worker_state<T>()`、跨 Worker 任务投递 `worker.post(...)` 与 `c.run_blocking(...)` 阻塞池卸载 |
| [testing.cpp](../examples/testing.cpp) | `ruvia_example_testing` | 默认 | 使用 `test_app`、`test_request`、`dispatch_response` 在内存内无 Socket 测试完整路由与中间件管线 |
| [auth_jwt.cpp](../examples/auth_jwt.cpp) | `ruvia_example_auth_jwt` | 默认 | HMAC-SHA256/384/512 JWT 签发 `sign_jwt` / `sign_jwt_claims`、Bearer 提取 `extract_bearer_token`、值语义校验 `verify_jwt` / `verify_jwt_claims` 与鉴权中间件 |
| [database.cpp](../examples/database.cpp) | `ruvia_example_database` | `MARIADB` 或 `POSTGRESQL` | 数据库连接池配置、启动迁移 `db_migrator::run`、参数化查询、编译期 SQL 校验模板、流式游标 `query_stream` 与显式事务 |
| [sql_queries.cpp](../examples/sql_queries.cpp) | `ruvia_example_sql_queries` | `MARIADB` 或 `POSTGRESQL` | 跨方言 SQL/DDL 构建器 `db_query` / `db_schema`，以及 `"ruvia/db_pg_query.h"` / `"ruvia/db_pg_schema.h"` 的 PostgreSQL 专有 `pg_query` / `pg_schema` / `pg_procedure` 与 `pg_timescale` 策略生成 |
| [orm.cpp](../examples/orm.cpp) | `ruvia_example_orm` | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 强类型 ORM：实体与投影宏、Upsert / FindAndCount / Update / Increment、`query_builder`、窗口函数、`RETURNING`、事务抢占与 Redis 查询缓存 |
| [orm_columns.cpp](../examples/orm_columns.cpp) | `ruvia_example_orm_columns` | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL `STORED` 生成列与事务隔离级别（`repeatable_read`）/ 只读事务模式（`read_only`） |
| [orm_relations.cpp](../examples/orm_relations.cpp) | `ruvia_example_orm_relations` | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL ORM 实体关系：一对多、多对一、一对一、多对多（含连接表）、`.relations_` 预加载与 `left_join_and_select` |
| [event_loop_backends.cpp](../examples/event_loop_backends.cpp) | `ruvia_example_event_loop_backends` | `POSTGRESQL` + `REDIS` | 在自管 `worker_pool` 上独立运行 `db_client` 与 `redis_client` 并执行 ORM 操作 |
| [sessions.cpp](../examples/sessions.cpp) | `ruvia_example_sessions` | `RUVIA_ENABLE_REDIS` | 基于 Redis 的服务端会话中间件 `redis_session_middleware`（`"ruvia/redis_session.h"`）、自动轮换会话 ID 与 `csrf_middleware` |
| [redis.cpp](../examples/redis.cpp) | `ruvia_example_redis` | `RUVIA_ENABLE_REDIS` | Redis 默认与命名别名池、String/Hash/List/Set/ZSet、SCAN 游标、`pipeline()`、`multi()` / `in_watched_transaction()`、Lua 脚本与 `blpop` / `brpop` |
| [redis_orm.cpp](../examples/redis_orm.cpp) | `ruvia_example_redis_orm` | `RUVIA_ENABLE_REDIS` | `RUVIA_REDIS_ENTITY` 声明、RediSearch 索引创建、带 TTL 写入与条件/排序分页检索 |
| [redis_streams.cpp](../examples/redis_streams.cpp) | `ruvia_example_redis_streams` | `RUVIA_ENABLE_REDIS` | Redis Streams 消费者组、`xread_group` 阻塞拉取与通用 `command(...)` 接口 |
| [redis_pubsub.cpp](../examples/redis_pubsub.cpp) | `ruvia_example_redis_pubsub` | `RUVIA_ENABLE_REDIS` | Redis `publish` 与独占连接 `subscription()` 订阅频道/模式并实时推送到 SSE 流 |
