# Ruvia 文档索引

每个 CMake target 对应一份公开 API 手册，跨三库共享的公开契约规范统一定义于 [api-contract.md](api-contract.md)。无论通过安装包还是 `add_subdirectory` 接入，下游都只应使用目标公开的头文件和非 `detail` 符号。

## 1. API 契约规范与 Target 手册

- **全局公开契约规范**：[api-contract.md](api-contract.md) —— 公开边界与单向分层、契约明界与边界单检、所有权/借用/集合传参与移动后状态、协程与等待物生命期、Worker 亲和/单车道并发/回调三要素、四级错误分流与声明式宏契约。

| CMake Target | 完整公开 API 与使用指南 | 公开头目录 |
| --- | --- | --- |
| `ruvia::core` | [ruvia-core.md](ruvia-core.md) | [`ruvia-core/include/ruvia/`](../ruvia-core/include/ruvia) |
| `ruvia::http` | [ruvia-http.md](ruvia-http.md) | [`ruvia-http/include/ruvia/`](../ruvia-http/include/ruvia) |
| `ruvia::web` | [ruvia-web.md](ruvia-web.md) | [`ruvia-web/include/ruvia/`](../ruvia-web/include/ruvia) |

### 按任务查阅

| 任务 | 入口 |
| --- | --- |
| 并发执行、等待首个结果或切换 Worker | [任务组合](ruvia-core.md#api-task-combinators-h) · [有界通道与一次性交付](ruvia-core.md#api-worker-channel-h) · [进程信号](ruvia-core.md#api-process-signal-h) |
| 接入 HTTP 服务、路由装配、后台任务与日志 | [应用](ruvia-web.md#api-app-h) · [监听配置](ruvia-web.md#api-listen-config-h) · [路由声明与装配](ruvia-web.md#api-routes-h) · [结构化日志](ruvia-web.md#api-log-h) |
| 编码或传输大正文 | [增量 Base64](ruvia-http.md#api-binary-text-encoding-h) · [分段正文](ruvia-http.md#api-response-body-sequence) · [等待发送](ruvia-web.md#api-response-send-h) · [流式响应与 SSE](ruvia-web.md#api-streaming-h) |
| 解析和修改 JSON、统一模型与鉴权 | [统一模型与实体](ruvia-web.md#api-model-schema-h) · [可变 JSON 与合并补丁](ruvia-web.md#api-json-builder-h) · [JWT 声明与鉴权](ruvia-web.md#api-jwt-model-h) |
| 访问数据、复用连接或订阅通知 | [SQL 执行与独占连接](ruvia-web.md#api-db-executor-h) · [PostgreSQL](ruvia-web.md#api-db-pg-h) · [关系型 ORM](ruvia-web.md#api-db-repository-h) · [Redis](ruvia-web.md#api-redis-executor-h) |

---

## 2. 构建、安装与 CMake 接入

### 2.1 CMake 选项与条件编译宏

项目提供以下构建与功能开关：

| CMake 选项 | 默认值 | 公开编译宏 | 说明 |
| --- | --- | --- | --- |
| `RUVIA_BUILD_CORE` | `ON` | `ASIO_STANDALONE`、`ASIO_NO_DEPRECATED`、`ASIO_DISABLE_SMALL_BLOCK_RECYCLING`、`ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING`（`ruvia::core`） | 构建 `ruvia::core` |
| `RUVIA_CORE_USE_SYSTEM_ALLOCATOR` | `OFF` | — | 用系统分配器替代 Core 默认的 mimalloc；可由最终链接目标覆盖，见下文 |
| `RUVIA_BUILD_HTTP` | `ON` | — | 构建 `ruvia::http` |
| `RUVIA_BUILD_WEB` | `ON` | — | 构建 `ruvia::web`（需开启 `CORE` 与 `HTTP`；未启用数据开关时零 DB/Redis 依赖与宏） |
| `RUVIA_BUILD_EXAMPLES` | `OFF` | — | 构建 `examples/` 下的示例程序（需开启 `WEB`） |
| `RUVIA_BUILD_TESTS` | `OFF` | — | 构建 `tests/` 测试套件 |
| `RUVIA_USE_SPLIT_DWARF` | `ON`（仅 Linux Debug） | — | Linux Debug 构建下启用 `-gsplit-dwarf` 以加快编译链接速度 |
| `RUVIA_ENABLE_HTTP2` | `ON` | `RUVIA_ENABLE_HTTP2`（`ruvia::http`，经链接传递给 `ruvia::web`） | 启用 nghttp2 会话与 HTTP/2 公开 API；与 `RUVIA_ENABLE_HTTP3` 相互独立 |
| `RUVIA_ENABLE_HTTP3` | `ON` | `RUVIA_ENABLE_HTTP3`（`ruvia::http`，经链接传递给 `ruvia::web`） | 启用 `ruvia::http` 的 nghttp3 HTTP/3 协议层与 `ruvia::web` 的 ngtcp2/OpenSSL QUIC 传输接入；与 `RUVIA_ENABLE_HTTP2` 相互独立 |
| `RUVIA_ENABLE_MARIADB` | `OFF` | `RUVIA_ENABLE_MARIADB`、`RUVIA_ENABLE_DATABASE`（`ruvia::web`） | MariaDB 驱动与可移植 SQL/ORM |
| `RUVIA_ENABLE_POSTGRESQL` | `OFF` | `RUVIA_ENABLE_POSTGRESQL`、`RUVIA_ENABLE_DATABASE`（`ruvia::web`） | PostgreSQL 驱动、可移植 SQL/ORM 与 PostgreSQL 专有方言 |
| `RUVIA_ENABLE_REDIS` | `OFF` | `RUVIA_ENABLE_REDIS`（`ruvia::web`） | Redis 驱动、RediSearch ORM 与 Redis Session；同时启用 SQL 时可用 Redis 查询缓存 |

SQL 与 Redis 驱动作为 [`ruvia::web`](ruvia-web.md) 的编译期可选特性启用（要求 `RUVIA_BUILD_WEB=ON`）。`RUVIA_ENABLE_DATABASE` 由 SQL 驱动推导，不是独立开关。

表中“公开编译宏”均为 `PUBLIC` 编译定义，下游链接对应 target 即继承，不得取消或改写。未启用的功能宏不定义，并非定义为 `0`。此外每个组件 target（`ruvia::core`、`ruvia::http`、`ruvia::web`）无条件传播：

| 条件 | PUBLIC 编译定义 / 选项 | 说明 |
| --- | --- | --- |
| 全部编译器 | `cxx_std_20`（编译特性） | 使用方至少以 C++20 编译 |
| MSVC | `_WIN32_WINNT=0x0A00` | 以 Windows 10 API 为目标 |
| MSVC | `/utf-8`、`/Zc:preprocessor`、`/permissive-` | 源码与执行字符集为 UTF-8；符合标准的预处理器与语言模式 |

- **Asio 定义一致**：凡包含 Asio 的翻译单元都必须看到 `ruvia::core` 的四个 `ASIO_*` 定义；两个分配器后端均关闭 Asio 处理器小块缓存与 awaitable 帧缓存，并禁用 Asio 弃用接口。

顶层构建在未指定 `CMAKE_TOOLCHAIN_FILE` 时从环境变量 `VCPKG_ROOT` 选择 vcpkg，并加载项目 triplet、按开关选择 manifest 特性。子项目由宿主提供工具链与依赖清单。未启用功能不编译对应源码，也不安装相应公开头文件。

- **按功能裁剪**：各库按功能统一选择源码、公开头、编译定义、vcpkg 特性和安装包依赖。禁用 HTTP/2 或 HTTP/3 会移除相应会话接口，不移除共用的帧与变长整数原语。仅启用 Redis 时不安装 SQL/ORM 接口，仅启用 MariaDB 时不安装 PostgreSQL 专有接口。
- **独立构建**：纯 Core 设置 `-DRUVIA_BUILD_HTTP=OFF -DRUVIA_BUILD_WEB=OFF`，纯 HTTP 设置 `-DRUVIA_BUILD_CORE=OFF -DRUVIA_BUILD_WEB=OFF`。两者均无需开启任何 DB 驱动。启用 `RUVIA_BUILD_TESTS` 后，可用 `ctest --test-dir build -C Debug -R '^ruvia_package_lookup$' --output-on-failure` 检验安装包；每个组件只与其必需的组件一起安装并独立消费，逐头以 C++20、无 PCH 编译，同时检查关闭的功能没有泄漏公开类型、头文件、宏或依赖。CI 使用[同一份裁剪矩阵](../.github/trimmed-builds.json)记录并执行这些配置。

依赖使用当前 vcpkg 端口；Core 要求 mimalloc 3.5+，HTTP 公开依赖 `tl-expected`（`tl::expected`），HTTP/3 在 `ruvia::http` 侧要求 nghttp3 1.18.0+，在 `ruvia::web` 侧要求 ngtcp2 1.26.0+。非 Windows 静态 mimalloc 必须启用 `override`，不得叠加其他全局分配器替换。

macOS 顶层构建使用仓库的 `arm64-osx` 或 `x64-osx` triplet。作为子项目接入时，请将 `cmake/triplets` 加入宿主的 `VCPKG_OVERLAY_TRIPLETS`，以便 Brotli 编码器在内存分配失败时返回错误。Apple Clang 构建使用 libc++ 和系统自带的浮点转换函数。

### 2.2 在下游 CMake 项目中使用

安装 Ruvia：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    -DRUVIA_ENABLE_POSTGRESQL=ON -DRUVIA_ENABLE_REDIS=ON
cmake --build build --config Release --parallel
cmake --install build --config Release --prefix /path/to/install
```

在下游项目的 `CMakeLists.txt` 中按需引入（无论是否启用 SQL/Redis，统一请求 `web` 组件并链接 `ruvia::web`）：

```cmake
cmake_minimum_required(VERSION 3.28)

if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

project(my_service LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(ruvia 2.0 CONFIG REQUIRED COMPONENTS web)

add_library(business STATIC src/user_controller.cpp)
target_link_libraries(business PUBLIC ruvia::web)

add_executable(my_web_service src/main.cpp)
target_link_libraries(my_web_service PRIVATE business)
```

`find_package` 只需指定所用组件，例如 `COMPONENTS core`、`COMPONENTS http` 或 `COMPONENTS web`；`web` 自动引入 `core` 与 `http`。路由通过普通 C++ 成员函数指针显式装配，业务静态库直接 `target_link_libraries` 即可，无需 `WHOLE_ARCHIVE` 或特殊链接宏。使用 `cmake --install ... --component` 分组件安装时，须同时安装 `Development` 和这些传递依赖组件。

消费方提供与 Ruvia 匹配的依赖清单和工具链：非 Windows 为 mimalloc 启用普通 `override` 特性；Windows 使用普通 mimalloc 依赖与上述静态 CRT，不需要 overlay、对象导出或 EXE 后处理，也不覆盖宿主的标准分配接口。独立 HTTP 组件不依赖 mimalloc。`add_subdirectory` 宿主自行提供依赖清单和工具链。

启用 ASan、TSan 等会拦截内存分配的 Sanitizer 时，对最终链接 Core 的目标显式选择系统分配器。普通安装包同时提供两个后端，不必为此重建 Ruvia：

```cmake
set_property(TARGET my_web_service PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
```

该属性设置在可执行文件或实际链接 Core 的动态库上，不设置在中间静态库上。进程内实际链接 Core 的目标须选择一致的分配器；该属性无法移除其他库已引入的全局分配器。CMake 不会根据编译或链接选项自动选择后端，Sanitizer 的编译和链接选项仍由下游设置。默认使用 mimalloc；构建 Ruvia 源码（包括 `add_subdirectory`）时可用 `-DRUVIA_CORE_USE_SYSTEM_ALLOCATOR=ON` 更改源码构建及其安装包的默认值。单个最终链接目标上的属性优先。安装包仍要求能找到 mimalloc 依赖，但系统分配器目标不链接它。选择系统分配器不会给预编译的 Ruvia 代码补充 Sanitizer 插桩。

- **重编译**：不同版本、编译器或功能开关的库、对象文件与头文件不能混用，不承诺跨版本或跨开关 ABI；版本升级或更改开关后须重新编译并链接下游。
- **CMake 版本**：`find_package(ruvia 2.0 CONFIG REQUIRED COMPONENTS web)` 接受主版本为 `2` 且不低于请求版本的安装包。精确指定版本使用 `find_package(ruvia 2.0.0 EXACT CONFIG REQUIRED COMPONENTS web)`。

---

## 3. 示例程序全集索引

仓库 `examples/` 下的示例程序可独立运行（开启 `-DRUVIA_BUILD_EXAMPLES=ON` 构建）：

后端示例通过 `backend_config.h` 共享启动配置：先加载可执行文件旁的 `.env`，进程环境优先；`RUVIA_DB_*` 选择 SQL 连接，`RUVIA_REDIS_*` 选择 Redis 连接（包括 `DATABASE`、认证与 TLS）。ORM 查询缓存使用独立前缀 `RUVIA_ORM_CACHE_REDIS_*`。

示例的 TLS 文件路径可不设，不可设为空字符串；证书和私钥必须成对提供。`runtime_ops` 缺少主身份时拒绝启动已配置的 HTTPS、SNI 或客户端证书策略，不回退到明文。`sql_core` 的 `RUVIA_DB_DRIVER` 如显式设置，须为本次构建启用的 `mariadb` 或 `postgresql`。

`http_server` 的受保护管理路由（`/api/admin/status`）默认拒绝访问，通过进程环境变量 `RUVIA_ADMIN_TOKEN` 设置令牌。它和演示 JWT 签发的 `auth_jwt` 只监听回环地址。示例签发的 JWT 和签名 Cookie 在进程重启后失效。

独立服务使用各自默认端口：`http_server` 为 `8080`（可选 TLS/H3 `8444`）、`models --serve` 为 `8081`、`files_static` 为 `8083`、`realtime_tunnels` 为 `8084`（可选 TLS `8445`）、`auth_jwt` 为 `8085`、`sql_core --serve` 为 `8086`、`runtime_ops` 为 `8087`（可选 TLS `8443`）、`workers_blocking` 与 `redis_core` 为 `8090`、`redis_orm` 为 `8091`、`http_client` 网关模式为 `8099`。客户端模式的上游地址保持各自注释所述配置。

| 示例文件 | CMake Target | 所需开关 | 核心演示内容 |
| --- | --- | --- | --- |
| [http_server.cpp](../examples/http_server.cpp) | `ruvia_example_http_server` | 默认 | `ruvia::routes` 路由声明与嵌套路由组、普通 `final` 控制器、中间件职责链与短路拦截、`body_limit{N}` / `c.state()` / `c.dispatch()` / `csrf_middleware`、多方法路由 `r.all()` / `r.on()`、`negotiate` 内容协商、签名 Cookie、流式请求体/Multipart/分块响应/SSE、以及 `103 Early Hints` / RFC 9218 优先级 / HTTP/2 Server Push / `ORIGIN` & `ALTSVC` 通告 |
| [runtime_ops.cpp](../examples/runtime_ops.cpp) | `ruvia_example_runtime_ops` | 默认 | `.env` 加载、全局与前缀中间件、连接与缓冲预算限制、协商压缩、`cors_middleware`、TLS / mTLS / SNI / 自动跳转 HTTPS、`security_headers_middleware`、全局与路由级 `rate_limit`、健康与就绪探针、`trusted_proxies`、`stats()`、生命周期与日志钩子 |
| [models.cpp](../examples/models.cpp) | `ruvia_example_models` | 默认 | 默认运行离线 `parse_json` / `to_json` / `parse_form`、`std::string` / `std::vector<std::byte>` / `model_array` / `model_boxed_array`、`json_value` / `json_object` 演示；`--serve` 启动 `RUVIA_MODEL` 声明校验、`json_body` / `form_body` / `query_model` / `path_model` / `header_model` / `cookie_model` 路由绑定与 `read_json_if` / `read_form_if` 服务 |
| [http_client.cpp](../examples/http_client.cpp) | `ruvia_example_http_client` | 默认 | 默认启动控制器内 `ruvia::http(c)` 网关，演示 `pipe_to` 响应转发及 `proxy_to` 双向流式代理；传入 `1` 或 `2` 在独立 `worker_pool` 上演练 HTTP/1.1 或 HTTP/2 流式上传、Trailer、`100-continue`、Server Push、`ORIGIN` / `ALTSVC` 通告、手动重定向与 `result_budget_` |
| [realtime_tunnels.cpp](../examples/realtime_tunnels.cpp) | `ruvia_example_realtime_tunnels` | 默认 | 默认启动 WebSocket 服务端路由（`r.websocket(...)`、子协议协商、心跳与回显）、HTTP/1.1 & HTTP/2 `CONNECT` 字节流隧道与 RFC 9298 `CONNECT-UDP` 数据报隧道；`--client [1\|2]` 在独立 `worker_pool` 上运行出站 WebSocket 客户端 |
| [auth_jwt.cpp](../examples/auth_jwt.cpp) | `ruvia_example_auth_jwt` | 默认 | HMAC-SHA256 JWT 签发 `sign_jwt`、Bearer 提取 `extract_bearer_token`、值语义校验 `verify_jwt` 与鉴权中间件 |
| [files_static.cpp](../examples/files_static.cpp) | `ruvia_example_files_static` | 默认 | 等待文件写出 `c.response().send_file()`、观察发送耗时 `c.response().send_progress()`、不可变静态快照 `static_root_snapshot` 与 `c.response().static_file()`、定时刷新 `static_root_publisher`、Range、ETag 与预压缩 |
| [testing.cpp](../examples/testing.cpp) | `ruvia_example_testing` | 默认 | 使用 `test_app`、`test_request`、`dispatch_response` 在内存内无 Socket 测试完整路由与中间件管线 |
| [workers_blocking.cpp](../examples/workers_blocking.cpp) | `ruvia_example_workers_blocking` | 默认 | Worker 局部状态 `use_worker_state<T>()`、跨 Worker 任务投递 `worker.post(...)` 与 `c.run_blocking(...)` 阻塞池卸载 |
| [sql_core.cpp](../examples/sql_core.cpp) | `ruvia_example_sql_core` | `MARIADB` 或 `POSTGRESQL` | 默认离线生成跨方言 `db_query` / `db_schema` 与 PostgreSQL 专有 `pg_query` / `pg_schema` / `pg_procedure` / `pg_timescale` SQL；`--serve` 启动连接池、启动迁移 `db_migrator::run`、参数化查询、流式游标 `query_stream` 与显式事务服务；`--loops` 在自管 `worker_pool` 上运行独立 `db_client` / `redis_client` |
| [sql_orm.cpp](../examples/sql_orm.cpp) | `ruvia_example_sql_orm` | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 强类型 ORM：统一 `RUVIA_MODEL` 实体与投影、Upsert / FindAndCount / Update / Increment、`query_builder`、窗口函数、`RETURNING`、`STORED` 生成列、事务隔离级别与只读事务、1:N / 1:1 / M:N 关系预加载（`preload`）与 `left_join_and_select`、以及可选 Redis 查询缓存 |
| [redis_core.cpp](../examples/redis_core.cpp) | `ruvia_example_redis_core` | `RUVIA_ENABLE_REDIS` | Redis 默认与命名别名池、String/Hash/List/Set/ZSet、SCAN 游标、`pipeline()`、`multi()`、Lua 脚本、`blpop`、Streams 消费者组与 `xread_group`、Pub/Sub `subscription()` SSE 推送，以及 `session_middleware` + `redis_session_store_resolver()` + `csrf_middleware` 服务端会话 |
| [redis_orm.cpp](../examples/redis_orm.cpp) | `ruvia_example_redis_orm` | `RUVIA_ENABLE_REDIS` | `RUVIA_MODEL` + `RUVIA_REDIS_PREFIX` + `RUVIA_REDIS_INDEX` 声明、RediSearch 索引创建、带 TTL 写入与条件/排序分页检索 |
