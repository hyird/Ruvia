# Ruvia

Ruvia 是基于 C++20 协程的 HTTP/Web 框架。可以用 `ruvia::app()` 托管路由、监听和 Worker，也可以在自己的事件循环上运行独立客户端或服务器。协议解析与 I/O 分离，只处理报文时只需链接 `ruvia::http`。

| 库目录 | CMake Target | 职责与公开依赖 |
| --- | --- | --- |
| `ruvia-core` | `ruvia::core` | 协程任务与任务组、事件循环、跨 Worker 通道、取消与超时、槽位池与阻塞卸载池；依赖 standalone Asio、`Threads::Threads` 与 mimalloc。 |
| `ruvia-http` | `ruvia::http` | 独立纯 Sans-I/O 的 HTTP/1.0、HTTP/1.1、可选 HTTP/2 与 HTTP/3、首部块（`http_header_block`）、Cookie/Multipart、内容压缩、Capsule 及 WebSocket 帧协议层；公开依赖 `tl::expected`（`tl-expected`），HTTP/2 会话与 HPACK 内部封装 nghttp2，HTTP/3 帧与 QPACK 内部封装 nghttp3（零 QUIC/OS 文件/池依赖）。 |
| `ruvia-web` | `ruvia::web` | 服务端、出站客户端、路由与控制器装配、中间件、统一声明式 `RUVIA_MODEL`/JSON/Form/Schema 与校验、Session/JWT、OpenSSL 3.0+ TLS 与 QUIC（启用 HTTP/3 时内部封装 ngtcp2），以及按需编译期启用的 PostgreSQL/MariaDB SQL/ORM、查询缓存与 Redis/RediSearch ORM；依赖 `ruvia::core`、`ruvia::http` 与 OpenSSL 3.0+，未启用数据开关时零 DB/Redis 依赖与宏。 |

## 构建与接入

需要 CMake 3.28+、支持 C++20 的编译器，以及已引导的 vcpkg 检出目录（设置环境变量 `VCPKG_ROOT`）。Linux 可使用 glibc 或 musl，macOS 支持 Apple Clang，Windows 使用 MSVC 与静态运行时。

已安装 Ruvia 2.0.0 时，Web 应用只需请求 `web` 组件：

```cmake
find_package(ruvia 2.0.0 EXACT CONFIG REQUIRED COMPONENTS web)
target_link_libraries(my_service PRIVATE ruvia::web)
```

使用 SQL 或 Redis 时，在构建 Ruvia 时启用相应驱动（`-DRUVIA_ENABLE_POSTGRESQL=ON` / `-DRUVIA_ENABLE_MARIADB=ON` / `-DRUVIA_ENABLE_REDIS=ON`），下游仍统一请求 `web` 组件并链接 `ruvia::web`。详见[构建选项、安装与 CMake 接入](doc/README.md#2-构建安装与-cmake-接入)。

## 快速开始

Linux 或 macOS（POSIX shell，已设置 `VCPKG_ROOT`）：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DRUVIA_BUILD_TESTS=ON -DRUVIA_BUILD_EXAMPLES=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
./build/examples/ruvia_example_http_server
```

Windows（PowerShell，已安装 MSVC 并设置 `$env:VCPKG_ROOT`）：

```powershell
cmake -S . -B build -DRUVIA_BUILD_TESTS=ON -DRUVIA_BUILD_EXAMPLES=ON
cmake --build build --config Release "-j$([Environment]::ProcessorCount)"
ctest --test-dir build -C Release --output-on-failure
.\build\examples\Release\ruvia_example_http_server.exe
```

启动后访问 `http://127.0.0.1:8080/api/hello`，按 Ctrl+C 停止服务。

最小 HTTP 服务片段（完整可运行示例见 [examples/http_server.cpp](examples/http_server.cpp)）：

```cpp
#include "ruvia/app.h"
#include "ruvia/routes.h"

class http_server_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto api = r.group("/api");
        api.get("/hello", &http_server_controller::hello);
    }

private:
    ruvia::http_response hello(ruvia::buffered_context&) {
        return ruvia::response::text(ruvia::static_text("hello from ruvia\n"));
    }
};

int main() {
    ruvia::app()
        .controller<http_server_controller>()
        .append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}})
        .run();
}
```

所有宿主都只用 `host.controller<T>()` 装配路由。`T` 是可默认构造的 `final` 类，只公开 `static void routes(ruvia::routes&)`。HTTP、流式响应、WebSocket 和隧道路由都用 `&T::方法名` 绑定本类的私有非静态成员。多个控制器在宿主上逐个注册，见[路由与控制器](doc/ruvia-web.md#api-routes-h)。

## 选择响应方式

- **返回完整响应**：处理器接收 `buffered_context&`，返回 `http_response` 或 `task<http_response>`。正文由多块内存或外部正文组成时，可用 [`response_body_sequence`](doc/ruvia-http.md#api-response-body-sequence) 混合追加拥有缓冲、共享切片与外部正文段（`http_external_body`），不必先拼成一个字符串。
- **等待本地发送完成**：处理器接收 `stream_context&`，用 [`send()`、`send_file()` 或 `send_static_file()`](doc/ruvia-web.md#api-response-send-h) 等待写出，通过 `send_progress()` 查看进度。完成不代表对端已读取。
- **逐块生成正文**：用 [`stream_text()` 或 `stream_sse()`](doc/ruvia-web.md#api-streaming-h) 提交响应头。`commit()` 返回写入器时才生成正文；每次写入都可以等待背压解除。双向代理见 [`proxy_to()` 示例](examples/http_client.cpp)。

## 示例导航与文档

- Web 服务：从 [http_server.cpp](examples/http_server.cpp) 开始了解路由、中间件、请求上下文与 SSE。其他示例：[运行配置](examples/runtime_ops.cpp)、[模型绑定](examples/models.cpp)、[文件服务](examples/files_static.cpp)、[Worker 与阻塞卸载](examples/workers_blocking.cpp)、[JWT 鉴权](examples/auth_jwt.cpp)、[内存测试](examples/testing.cpp)。
- WebSocket、隧道与出站客户端：见 [realtime_tunnels.cpp](examples/realtime_tunnels.cpp)（WebSocket 服务端/客户端、`CONNECT` 与 `CONNECT-UDP`）、[http_client.cpp](examples/http_client.cpp)（网关转发与独立 HTTP/1 & HTTP/2 客户端）以及 [客户端手册](doc/ruvia-web.md#api-http-client-h)。
- 独立入站与原始出站 TCP/TLS：见 [`http_server` 手册](doc/ruvia-web.md#api-http-server-h) 与 [`tcp_client` 手册](doc/ruvia-web.md#api-tcp-client-h)。
- 数据库、ORM 与 Redis（需启用对应 CMake 选项）：见 [sql_core.cpp](examples/sql_core.cpp)（SQL/DDL 构建、直连查询与 `--loops` 独立 `worker_pool` 后端）、[sql_orm.cpp](examples/sql_orm.cpp)、[redis_core.cpp](examples/redis_core.cpp)（含 Streams、Pub/Sub 与 Redis Session）与 [redis_orm.cpp](examples/redis_orm.cpp)。
- 浏览 [examples](examples) 查看全部示例源码，构建 target 列表见 [examples/CMakeLists.txt](examples/CMakeLists.txt)。
- 跨库公开契约总纲见 [公开 API 契约规范](doc/api-contract.md)；完整公开 API 按 target 查阅：[ruvia-core](doc/ruvia-core.md)、[ruvia-http](doc/ruvia-http.md)、[ruvia-web](doc/ruvia-web.md)；构建接入与示例索引见 [doc/README.md](doc/README.md)。

## 许可证

[MIT License](LICENSE)。
