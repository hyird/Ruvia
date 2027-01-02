# Ruvia 文档索引

按任务查用法，按头文件查声明。安装包与 `add_subdirectory` 都只使用公开头中的非 `detail` 接口。

## 1. API 契约规范与 Target 手册

[公共契约](api-contract.md)：借用与移动、协程寿命、Worker 亲和、回调和错误处理。

| CMake Target | 使用指南 | 公开头目录 |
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

| CMake 选项 | 默认值 | 公开编译宏 | 说明 |
| --- | --- | --- | --- |
| `RUVIA_BUILD_CORE` | `ON` | `ASIO_STANDALONE`、`ASIO_NO_DEPRECATED`、`ASIO_DISABLE_SMALL_BLOCK_RECYCLING`、`ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING`（`ruvia::core`） | 构建 `ruvia::core` |
| `RUVIA_CORE_USE_SYSTEM_ALLOCATOR` | `OFF` | — | 用系统分配器替代 Core 默认的 mimalloc；可由最终链接目标覆盖，见下文 |
| `RUVIA_BUILD_HTTP` | `ON` | — | 构建 `ruvia::http` |
| `RUVIA_BUILD_WEB` | `ON` | — | 构建 `ruvia::web`（需开启 `CORE` 与 `HTTP`；未启用数据开关时零 DB/Redis 依赖与宏） |
| `RUVIA_BUILD_EXAMPLES` | `OFF` | — | 构建 `examples/` 下的示例程序（需开启 `WEB`） |
| `RUVIA_BUILD_TESTS` | `OFF` | — | 构建 `tests/` 测试套件 |
| `RUVIA_USE_SPLIT_DWARF` | `ON`（仅 Linux Debug） | — | Linux Debug 构建下启用 `-gsplit-dwarf` 以加快编译链接速度 |
| `RUVIA_ENABLE_HTTP2` | `ON` | 同名 | nghttp2 会话 |
| `RUVIA_ENABLE_HTTP3` | `ON` | 同名 | HTTP 用 nghttp3，Web 用 ngtcp2/OpenSSL 接入 QUIC |
| `RUVIA_ENABLE_MARIADB` | `OFF` | 同名及 `RUVIA_ENABLE_DATABASE` | MariaDB 和可移植 SQL/ORM |
| `RUVIA_ENABLE_POSTGRESQL` | `OFF` | 同名及 `RUVIA_ENABLE_DATABASE` | PostgreSQL、可移植 SQL/ORM 和专有方言 |
| `RUVIA_ENABLE_REDIS` | `OFF` | 同名 | Redis、RediSearch ORM、Session；同时启用 SQL 可用查询缓存 |

HTTP/2 和 HTTP/3 独立开关，宏由 `ruvia::http` 传给 `ruvia::web`。数据功能要求 Web，`RUVIA_ENABLE_DATABASE` 由 SQL 驱动推导。链接时自动继承公开宏，不要改写。关闭功能后宏未定义，而非 `0`。

各组件还会传递以下编译要求：

| 条件 | PUBLIC 编译定义 / 选项 | 说明 |
| --- | --- | --- |
| 全部编译器 | `cxx_std_20`（编译特性） | 使用方至少以 C++20 编译 |
| MSVC | `_WIN32_WINNT=0x0A00` | 以 Windows 10 API 为目标 |
| MSVC | `/utf-8`、`/Zc:preprocessor`、`/permissive-` | 源码与执行字符集为 UTF-8；符合标准的预处理器与语言模式 |

包含 Asio 的翻译单元须使用表中全部四个 `ASIO_*` 定义，两个分配器后端都禁用 Asio 小块及帧缓存。

顶层未指定 `CMAKE_TOOLCHAIN_FILE` 时从 `VCPKG_ROOT` 选取 vcpkg，加载项目 triplet 并按开关选择 manifest 特性。

- **裁剪**：关闭功能会移除对应源码、公开头和依赖。关闭 HTTP/2 或 HTTP/3 仍保留共用帧和变长整数原语。仅启用 Redis 不安装 SQL/ORM，仅启用 MariaDB 不安装 PostgreSQL 专有接口。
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

下游 `CMakeLists.txt`（SQL/Redis 也使用 `web` 组件）：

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

`find_package` 只需指定 `core`、`http` 或 `web`。`web` 自动引入前两者。分组件安装还须安装 `Development` 和传递依赖。进入 `main()` 后，在宿主上逐个调用 [`host.controller<T>()`](ruvia-web.md#api-routes-h) 装配控制器，业务静态库无需 `WHOLE_ARCHIVE`。

下游（含 `add_subdirectory` 宿主）提供匹配的依赖清单和工具链。Windows 使用普通 mimalloc 和静态 CRT，不需要 overlay、对象导出或 EXE 后处理，不替换宿主标准分配接口。独立 HTTP 不依赖 mimalloc。

启用 ASan、TSan 等会拦截内存分配的 Sanitizer 时，对最终链接 Core 的目标显式选择系统分配器。普通安装包同时提供两个后端，不必为此重建 Ruvia：

```cmake
set_property(TARGET my_web_service PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
```

该属性设置在可执行文件或实际链接 Core 的动态库上，不设置在中间静态库上。进程内实际链接 Core 的目标须选择一致的分配器；该属性无法移除其他库已引入的全局分配器。CMake 不会根据编译或链接选项自动选择后端，Sanitizer 的编译和链接选项仍由下游设置。默认使用 mimalloc；构建 Ruvia 源码（包括 `add_subdirectory`）时可用 `-DRUVIA_CORE_USE_SYSTEM_ALLOCATOR=ON` 更改源码构建及其安装包的默认值。单个最终链接目标上的属性优先。安装包仍要求能找到 mimalloc 依赖，但系统分配器目标不链接它。选择系统分配器不会给预编译的 Ruvia 代码补充 Sanitizer 插桩。

- 切换版本、编译器或功能开关后重新编译并链接下游，不能混用旧头文件、库或对象文件。
- 上例接受版本 ≥ 2.0 的 2.x 安装包。锁定版本用 `find_package(ruvia 2.0.0 EXACT CONFIG REQUIRED COMPONENTS web)`。

---

## 3. 示例程序全集索引

开启 `-DRUVIA_BUILD_EXAMPLES=ON`。目标名为 `ruvia_example_` 加文件名（去掉 `.cpp`），如 `ruvia_example_http_server`。下表开关省略 `RUVIA_ENABLE_`；端口为服务模式默认值，客户端上游见各示例注释。

后端示例由 `backend_config.h` 加载可执行文件旁的 `.env`，进程环境优先。SQL、Redis（含库号、认证和 TLS）、ORM 查询缓存分别用 `RUVIA_DB_*`、`RUVIA_REDIS_*`、`RUVIA_ORM_CACHE_REDIS_*`。

示例的 TLS 文件路径可不设，不可设为空字符串；证书和私钥必须成对提供。`runtime_ops` 缺少主身份时拒绝启动已配置的 HTTPS、SNI 或客户端证书策略，不回退到明文。`sql_core` 的 `RUVIA_DB_DRIVER` 如显式设置，须为本次构建启用的 `mariadb` 或 `postgresql`。

`http_server` 的受保护管理路由（`/api/admin/status`）默认拒绝访问，通过进程环境变量 `RUVIA_ADMIN_TOKEN` 设置令牌。它和演示 JWT 签发的 `auth_jwt` 只监听回环地址。示例签发的 JWT 和签名 Cookie 在进程重启后失效。

| 示例 | 额外开关 | 端口 | 用法 |
| --- | --- | --- | --- |
| [http_server.cpp](../examples/http_server.cpp) | — | 8080，TLS/H3 8444 | 路由组、控制器、中间件、CSRF、签名 Cookie、内容协商、Multipart、SSE、103、优先级与推送 |
| [runtime_ops.cpp](../examples/runtime_ops.cpp) | — | 8087，TLS 8443 | 连接预算、压缩、CORS、mTLS、SNI、限流、探针、可信代理与日志 |
| [models.cpp](../examples/models.cpp) | — | 8081 | 默认离线 JSON/Form 编解码；`--serve` 演示模型校验和请求绑定 |
| [http_client.cpp](../examples/http_client.cpp) | — | 8099 | 默认网关转发和双向代理；`1` / `2` 选择 HTTP/1.1 或 HTTP/2 上传、Trailer、推送和重定向 |
| [realtime_tunnels.cpp](../examples/realtime_tunnels.cpp) | — | 8084，TLS 8445 | WebSocket、CONNECT、CONNECT-UDP；`--client [1\|2]` 启动 WebSocket 客户端 |
| [auth_jwt.cpp](../examples/auth_jwt.cpp) | — | 8085 | HMAC-SHA256 JWT 签发、Bearer 提取、验证与鉴权中间件 |
| [files_static.cpp](../examples/files_static.cpp) | — | 8083 | 文件发送进度、静态快照刷新、Range、ETag 和预压缩 |
| [testing.cpp](../examples/testing.cpp) | — | — | 用 `test_app` 在内存中测试路由和中间件 |
| [workers_blocking.cpp](../examples/workers_blocking.cpp) | — | 8090 | Worker 局部状态、跨 Worker 投递与阻塞卸载 |
| [sql_core.cpp](../examples/sql_core.cpp) | `MARIADB` 或 `POSTGRESQL` | 8086 | 默认离线生成 SQL；`--serve` 演示迁移、游标与事务（`POST /db/transfer` 从账户 1 向账户 2 转账 100，任一账户缺失则回滚并返回 409）；`--loops` 自管数据库和 Redis 客户端 |
| [sql_orm.cpp](../examples/sql_orm.cpp) | `POSTGRESQL` | — | 实体与投影、窗口函数、生成列、事务隔离、关系预加载和可选 Redis 缓存 |
| [redis_core.cpp](../examples/redis_core.cpp) | `REDIS` | 8090 | 连接池、数据类型、流水线、事务、Lua、Streams、订阅推送与 Session |
| [redis_orm.cpp](../examples/redis_orm.cpp) | `REDIS` | 8091 | 模型声明、RediSearch 索引、TTL 写入和分页检索 |
