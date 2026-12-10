# Ruvia

Ruvia 是基于 C++20 协程的 HTTP/Web 框架，提供协程路由处理、声明式类型化模型、中间件、流式传输、WebSocket、HTTP 隧道、JWT，以及可选的 SQL（MariaDB / PostgreSQL）、ORM 和 Redis 支持。

| 库目录 | CMake Target | 职责与公开依赖 |
| --- | --- | --- |
| `ruvia-core` | `ruvia::core` | 协程任务、事件循环、有界通道、连接槽位池与阻塞卸载池；依赖 standalone Asio、`Threads::Threads` 与 mimalloc。 |
| `ruvia-http` | `ruvia::http` | 独立 sans-I/O 的 HTTP/1.0、HTTP/1.1、可选 HTTP/2 与 HTTP/3、首部/字段块（`http_field_block`）、Cookie/Multipart、内容压缩、Capsule 及 WebSocket 帧协议层；公开依赖 `tl::expected`（`tl-expected`），HTTP/2 会话与 HPACK 内部封装 nghttp2，HTTP/3 的 QPACK/QUIC 内部封装 nghttp3 与 ngtcp2。 |
| `ruvia-web` | `ruvia::web` | 服务端、出站客户端、路由、中间件、声明式类型化 Model/JSON/Form/Schema 与校验、Session 抽象、TLS 与 JWT；零 DB/Redis 依赖与宏，依赖 `ruvia::core`、`ruvia::http` 与 OpenSSL 3.0+，HTTP/3 通过 ngtcp2 的 OpenSSL 适配层接入 QUIC TLS。 |
| `ruvia-db` | `ruvia::db` | 可选数据访问层：PostgreSQL / MariaDB 连接池、事务、迁移、跨方言 SQL/DDL 与 PostgreSQL 专有方言、关系型 ORM、查询缓存、Redis / RediSearch ORM 与 Redis Session；依赖 `ruvia::web` 及按需启用的 PostgreSQL / MariaDB / hiredis 驱动。 |

## 构建与接入

需要 CMake 3.28+、支持 C++20 的编译器，以及已引导的 vcpkg 检出目录（设置环境变量 `VCPKG_ROOT`）。Linux 可使用 glibc 或项目的 musl 工具链；Windows 要求 MSVC 与静态运行时。

构建选项、依赖要求与安装包/子项目接入统一见[构建、安装与 CMake 接入](doc/README.md#2-构建安装与-cmake-接入)。

从 `1.3.x` 试用 `2.0.0-b1` 时，先阅读 [2.0 Beta 升级指南](doc/README.md#从-13x-升级到-20-beta)。

## 快速开始与最小上手

Linux（POSIX shell，已设置 `VCPKG_ROOT`）：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DRUVIA_BUILD_TESTS=ON -DRUVIA_BUILD_EXAMPLES=ON
cmake --build build --config Release -j$(nproc)
ctest --test-dir build -C Release --output-on-failure
./build/examples/ruvia_example_basic_http
```

Windows（PowerShell，已安装 MSVC 并设置 `$env:VCPKG_ROOT`）：

```powershell
cmake -S . -B build -DRUVIA_BUILD_TESTS=ON -DRUVIA_BUILD_EXAMPLES=ON
cmake --build build --config Release "-j$([Environment]::ProcessorCount)"
ctest --test-dir build -C Release --output-on-failure
.\build\examples\Release\ruvia_example_basic_http.exe
```


示例服务监听 `http://127.0.0.1:8080/api/hello`，按 Ctrl+C 停止。

最小 HTTP 服务片段（完整可运行示例见 [examples/basic_http.cpp](examples/basic_http.cpp)）：

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"

class basic_http_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/api")

    RUVIA_ROUTES_BEGIN(basic_http_controller)
    RUVIA_GET("/hello", hello);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> hello(ruvia::context& c) {
        co_return c.text(ruvia::static_text("hello from ruvia\n"));
    }
};

int main() {
    ruvia::app()
        .listen({.address_ = "127.0.0.1", .http_ = 8080})
        .run();
}
```


## 示例导航与文档

- 基础与 Web 服务：从 [basic_http.cpp](examples/basic_http.cpp) 开始，进阶用法见 [api_surface.cpp](examples/api_surface.cpp)、[models_validation.cpp](examples/models_validation.cpp)、[model_values.cpp](examples/model_values.cpp)、[middleware_next.cpp](examples/middleware_next.cpp)、[files_static.cpp](examples/files_static.cpp)、[runtime_config.cpp](examples/runtime_config.cpp)、[ops.cpp](examples/ops.cpp)、[workers_blocking.cpp](examples/workers_blocking.cpp)、[request_policies.cpp](examples/request_policies.cpp)、[auth_jwt.cpp](examples/auth_jwt.cpp) 与 [testing.cpp](examples/testing.cpp)。
- 流式、HTTP/2、WebSocket 与隧道：见 [streaming.cpp](examples/streaming.cpp)、[http_features.cpp](examples/http_features.cpp)、[websocket.cpp](examples/websocket.cpp) 与 [tunnels.cpp](examples/tunnels.cpp)。
- 独立入站与原始出站 TCP/TLS：见 [`http_server` 手册](doc/ruvia-web.md#api-http-server-h) 与 [`tcp_client` 手册](doc/ruvia-web.md#api-tcp-client-h)。
- 出站 HTTP、WebSocket 与隧道：见 [客户端手册](doc/ruvia-web.md#api-http-client-h)、[http_client.cpp](examples/http_client.cpp)、[http_client_advanced.cpp](examples/http_client_advanced.cpp) 与 [websocket_client.cpp](examples/websocket_client.cpp)。
- 数据库、ORM 与 Redis（需启用对应 CMake 选项）：见 [database.cpp](examples/database.cpp)、[sql_queries.cpp](examples/sql_queries.cpp)、[orm.cpp](examples/orm.cpp)、[orm_columns.cpp](examples/orm_columns.cpp)、[orm_relations.cpp](examples/orm_relations.cpp)、[redis.cpp](examples/redis.cpp)、[redis_orm.cpp](examples/redis_orm.cpp)、[redis_streams.cpp](examples/redis_streams.cpp)、[redis_pubsub.cpp](examples/redis_pubsub.cpp)、[sessions.cpp](examples/sessions.cpp) 与 [event_loop_backends.cpp](examples/event_loop_backends.cpp)。
- 浏览 [examples](examples) 查看全部示例源码，构建 target 列表见 [examples/CMakeLists.txt](examples/CMakeLists.txt)。
- 跨库公开契约总纲见 [公开 API 契约规范](doc/api-contract.md)；完整公开 API 按 target 查阅：[ruvia-core](doc/ruvia-core.md)、[ruvia-http](doc/ruvia-http.md)、[ruvia-web](doc/ruvia-web.md)、[ruvia-db](doc/ruvia-db.md)；构建接入与示例索引见 [doc/README.md](doc/README.md)。

## 许可证

[MIT License](LICENSE)。
