# `ruvia-db` 完整 API 参考

`ruvia-db`（CMake target `ruvia::db`）是 Ruvia 的可选数据访问层，建立在 [`ruvia-web`](ruvia-web.md)（及其传递的 [`ruvia-core`](ruvia-core.md) 与 [`ruvia-http`](ruvia-http.md)）之上，提供 PostgreSQL / MariaDB 异步连接池与事务、跨方言 SQL AST / DDL 构建器、编译期隔离的 PostgreSQL 专有方言与 TimescaleDB 扩展、启动期单语句迁移、关系型 ORM、查询结果缓存、Redis / RediSearch ORM 与 Redis Session 存储。

核心边界：`ruvia-web` 零数据库与零 Redis 依赖，也不导出任何 DB/Redis 条件宏；所有 SQL / Redis 驱动链接、配置、池化与宿主集成入口均收口于 `ruvia-db`，通过一等自由函数（`ruvia::use_db` / `ruvia::use_redis` / `ruvia::bind_db` / `ruvia::bind_redis` / `ruvia::db(host)` / `ruvia::redis(host)`）无缝接入 `application`、`router`、`test_app` 与 `worker_services_access`（`context` / `request_stream` / `web_worker_context`）。

本文档覆盖 `ruvia-db/include/ruvia/` 下全部 16 个公开头（命名空间 `ruvia`，`detail` 内部实现符号除外）。其余三层参见 [`doc/README.md`](README.md)、[`ruvia-core.md`](ruvia-core.md)、[`ruvia-http.md`](ruvia-http.md) 与 [`ruvia-web.md`](ruvia-web.md)。

---

## 目录

- [1. 模块定位、CMake 开关与公开头索引](#db-overview)
  - [1.1 架构分层与宿主集成边界](#db-architecture)
  - [1.2 CMake 编译开关与条件宏](#db-cmake-options)
  - [1.3 公开头索引（16 个）](#db-header-index)
- [2. 宿主集成与最短接入](#db-host-integration)
  - [2.1 应用托管模式：`use_db` / `use_redis` / `db(host)` / `redis(host)`](#db-app-integration)
  - [2.2 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_db` / `bind_redis`](#db-standalone-integration)
  - [2.3 `task<T>` 与能力生命周期契约](#db-scoped-task-contract)
- [3. 后端共享存储与实体序列化](#db-entity-storage)
  - [3.1 `"ruvia/entity_storage.h"` —— 错误码、排序方向、实体存储、实体集合、JSON 序列化与模型映射](#api-entity-storage-h)
- [4. SQL 数据库、迁移、SQL 构建与 PostgreSQL 方言](#db-database)
  - [4.1 `"ruvia/db_sql_scan.h"` —— SQL 词法跳读（内部依赖）](#api-db-sql-scan-h)
  - [4.2 `"ruvia/db_executor.h"` —— 执行器、事务、流、客户端与宿主绑定](#api-db-executor-h)
  - [4.3 `"ruvia/db_migration.h"` —— 启动期迁移](#api-db-migration-h)
  - [4.4 `"ruvia/db_query.h"` —— 跨方言 SQL AST 构建器](#api-db-query-h)
  - [4.5 `"ruvia/db_schema.h"` —— 跨方言 DDL 构建器](#api-db-schema-h)
  - [4.6 `"ruvia/db_pg.h"` —— PostgreSQL 专有查询、DDL、PL/pgSQL 与 TimescaleDB](#api-db-pg-h)
  - [4.7 `"ruvia/db_config.h"` —— 数据库与查询缓存配置叶子头](#api-db-config-h)
  - [4.8 `"ruvia/db_query_cache_store.h"` —— 可插拔数据库查询缓存存储](#api-db-query-cache-store-h)
- [5. 关系型 ORM](#db-orm)
  - [5.1 `"ruvia/db_entity.h"` —— 实体、列、关系、投影与字段引用](#api-db-entity-h)
  - [5.2 `"ruvia/db_entity_codec.h"` —— 独立字段与行映射](#api-db-entity-codec-h)
  - [5.3 `"ruvia/db_repository.h"` —— Repository 与读写 Builder](#api-db-repository-h)
- [6. Redis、RediSearch ORM 与 Redis Session](#db-redis)
  - [6.1 `"ruvia/redis_executor.h"` —— Redis 客户端、命令表、批处理、Pub/Sub 与宿主绑定](#api-redis-executor-h)
  - [6.2 `"ruvia/redis_orm.h"` —— RediSearch HASH 实体 ORM](#api-redis-orm-h)
  - [6.3 `"ruvia/redis_config.h"` —— Redis 连接池配置叶子头](#api-redis-config-h)
  - [6.4 `"ruvia/redis_session.h"` —— Redis Session 存储与中间件](#api-redis-session-h)

---

<a id="db-overview"></a>

## 1. 模块定位、CMake 开关与公开头索引

<a id="db-architecture"></a>

### 1.1 架构分层与宿主集成边界

```mermaid
flowchart TB
    subgraph db ["ruvia-db (ruvia::db) — 可选数据访问与存储层"]
        d_sql["SQL 连接池 / 事务 / 迁移 / 跨方言 AST & DDL / 关系型 ORM / 查询缓存"]
        d_pg["ruvia/db_pg.h — 编译期隔离的 PostgreSQL / PL/pgSQL / TimescaleDB 方言"]
        d_redis["Redis 连接池 / 批处理 / Pub/Sub / RediSearch ORM / redis_session_middleware"]
        d_host["宿主集成: .install(use_db / use_redis / bind_db / bind_redis) / db(host) / redis(host)"]
    end
    web["ruvia-web (ruvia::web) — 零 DB/Redis 依赖的纯 Web 框架与 I/O 驱动"]
    drivers["原生驱动: PostgreSQL (libpq) / MariaDB (libmariadb) / Redis (hiredis) + OpenSSL 3.0+"]

    db -->|"PUBLIC 链接，扩展 application / router / test_app / worker_services_access"| web
    db -->|"PRIVATE 链接，按需启用"| drivers
```

- **单向可选依赖**：`ruvia::db` `PUBLIC` 链接 `ruvia::web`，`PRIVATE` 链接启用的原生驱动（`PostgreSQL::PostgreSQL`、`unofficial::libmariadb`、`hiredis::hiredis`）与 OpenSSL；下游纯 Web 项目只需 `find_package(ruvia REQUIRED COMPONENTS core http web)`，完全不引入任何数据库或 Redis 依赖。
- **Worker-Local Share-Nothing 连接池**：每个 Worker 独占本地数据库与 Redis 连接池，无跨线程共享连接锁竞争；数据库与 Redis 句柄均为 Worker 亲和能力对象，通过 `operation_scope` 绑定宿主生命周期。
- **零侵入宿主集成**：宿主类型（`application`、`router`、`test_app`、`context`、`request_stream`、`web_worker_context`）不持有任何 DB/Redis 成员函数或条件宏，统一经由链式安装器 `.install(ruvia::use_db(...))` / `.install(ruvia::use_redis(...))` / `.install(ruvia::bind_db(...))` / `.install(ruvia::bind_redis(...))`（或对应自由函数）及 `ruvia::db(host)` / `ruvia::redis(host)` 接入。
- **编译期方言隔离**：[`"ruvia/db_query.h"`](#api-db-query-h) 与 [`"ruvia/db_schema.h"`](#api-db-schema-h) 仅暴露 PostgreSQL 与 MariaDB 共同支持的可移植子集；PostgreSQL 专有表达式、查询子句、DDL、PL/pgSQL 与 TimescaleDB 扩展全部收口于 [`"ruvia/db_pg.h"`](#api-db-pg-h)（`pg_expr` / `pg_query` / `pg_schema` / `pg_procedure` / `pg_timescale`）。

<a id="db-cmake-options"></a>

### 1.2 CMake 编译开关与条件宏

| CMake 选项 | 默认值 | 说明 |
| :--- | :---: | :--- |
| `RUVIA_BUILD_DB` | `OFF` | 构建并安装 `ruvia::db`；开启以下任一驱动时自动强制置为 `ON`；须同时启用 `RUVIA_BUILD_WEB=ON` 且至少启用一个驱动 |
| `RUVIA_ENABLE_MARIADB` | `OFF` | 启用 MariaDB 驱动（`libmariadb`）并安装全部 11 个 SQL/ORM 公开头 |
| `RUVIA_ENABLE_POSTGRESQL` | `OFF` | 启用 PostgreSQL 驱动（`libpq`）并安装全部 11 个 SQL/ORM 公开头（含 `"ruvia/db_pg.h"`） |
| `RUVIA_ENABLE_REDIS` | `OFF` | 启用 Redis 驱动（`hiredis`）并安装全部 4 个 Redis 公开头（含 `"ruvia/redis_session.h"`） |

各选项导出的 PUBLIC 编译宏见 [公开编译定义与选项](README.md#21-cmake-选项与条件编译宏)。

<a id="db-header-index"></a>

### 1.3 公开头索引（16 个）

| 公开头（`ruvia-db/include/ruvia/`） | 安装条件 | 职责摘要 | 对应章节 |
| :--- | :--- | :--- | :--- |
| [`"ruvia/entity_storage.h"`](../ruvia-db/include/ruvia/entity_storage.h) | `RUVIA_BUILD_DB` | 后端错误码、排序方向、`conversion_error`、`query_row_count`、实体值存储 `entity_value_storage` 与 CRTP 宿主 `entity_owner`、`entity_rows<T>`、实体 JSON 序列化与 `RUVIA_MODEL` 互转 | [3.1](#api-entity-storage-h) |
| [`"ruvia/db_sql_scan.h"`](../ruvia-db/include/ruvia/db_sql_scan.h) | `RUVIA_ENABLE_DATABASE` | SQL 字面量/注释/标识符词法跳读 | [4.1](#api-db-sql-scan-h) |
| [`"ruvia/db_executor.h"`](../ruvia-db/include/ruvia/db_executor.h) | `RUVIA_ENABLE_DATABASE` | `db_error`、`db_value`、`db_rows`、`db_stream_result`、`db_executor`、`db_transaction`、`db_query_result_cache`、`db_statement_runner`、`db_client` 与 `use_db` / `bind_db` / `db(host)` | [4.2](#api-db-executor-h) |
| [`"ruvia/db_migration.h"`](../ruvia-db/include/ruvia/db_migration.h) | `RUVIA_ENABLE_DATABASE` | 启动期版本化单语句 SQL 迁移（`db_migration`、`db_migrator`） | [4.3](#api-db-migration-h) |
| [`"ruvia/db_query.h"`](../ruvia-db/include/ruvia/db_query.h) | `RUVIA_ENABLE_DATABASE` | 跨方言可移植 SQL AST 构建器（`db_expr`、`db_predicate`、`db_tuple`、`db_query`、`db_statement`） | [4.4](#api-db-query-h) |
| [`"ruvia/db_schema.h"`](../ruvia-db/include/ruvia/db_schema.h) | `RUVIA_ENABLE_DATABASE` | 跨方言可移植 DDL 构建器（`db_schema`） | [4.5](#api-db-schema-h) |
| [`"ruvia/db_pg.h"`](../ruvia-db/include/ruvia/db_pg.h) | `RUVIA_ENABLE_DATABASE` | 编译期隔离的 PostgreSQL 专有表达式、查询、DDL、PL/pgSQL 与 TimescaleDB（`pg_expr`、`pg_query`、`pg_schema`、`pg_procedure`、`pg_timescale`） | [4.6](#api-db-pg-h) |
| [`"ruvia/db_config.h"`](../ruvia-db/include/ruvia/db_config.h) | `RUVIA_ENABLE_DATABASE` | `db_config`、`db_registration_config`、`db_cache_config`、`db_query_cache_registration`、`db_cache_options` 配置叶子头 | [4.7](#api-db-config-h) |
| [`"ruvia/db_query_cache_store.h"`](../ruvia-db/include/ruvia/db_query_cache_store.h) | `RUVIA_ENABLE_DATABASE` | 可插拔数据库查询结果缓存后端接口 `db_query_cache_store` | [4.8](#api-db-query-cache-store-h) |
| [`"ruvia/db_entity.h"`](../ruvia-db/include/ruvia/db_entity.h) | `RUVIA_ENABLE_DATABASE` | 声明式关系型实体宏（`RUVIA_DB_ENTITY`）、实体存储 `db_entity_storage` 与 CRTP 宿主 `db_entity_base` / `db_projection_base`、列/关系描述符与类型安全字段引用 `db_field_reference` | [5.1](#api-db-entity-h) |
| [`"ruvia/db_entity_codec.h"`](../ruvia-db/include/ruvia/db_entity_codec.h) | `RUVIA_ENABLE_DATABASE` | 独立字段编解码与 `db_row` / `db_rows` 到实体映射 | [5.2](#api-db-entity-codec-h) |
| [`"ruvia/db_repository.h"`](../ruvia-db/include/ruvia/db_repository.h) | `RUVIA_ENABLE_DATABASE` | 关系型 ORM `db_repository<T>`、`db_query_builder<T>`、`db_write_query_builder<T>` 与关联加载 | [5.3](#api-db-repository-h) |
| [`"ruvia/redis_executor.h"`](../ruvia-db/include/ruvia/redis_executor.h) | `RUVIA_ENABLE_REDIS` | `redis_error`、`redis_value`、`redis_command_set`、`redis_batch`、`redis_executor`、`redis_subscription`、`redis_client` 与 `use_redis` / `bind_redis` / `redis(host)` | [6.1](#api-redis-executor-h) |
| [`"ruvia/redis_orm.h"`](../ruvia-db/include/ruvia/redis_orm.h) | `RUVIA_ENABLE_REDIS` | RediSearch HASH 实体宏（`RUVIA_REDIS_ENTITY`）、CRTP 宿主 `redis_entity_base` 与 `redis_repository<T>` | [6.2](#api-redis-orm-h) |
| [`"ruvia/redis_config.h"`](../ruvia-db/include/ruvia/redis_config.h) | `RUVIA_ENABLE_REDIS` | `redis_config` 与 `redis_registration_config` 配置叶子头 | [6.3](#api-redis-config-h) |
| [`"ruvia/redis_session.h"`](../ruvia-db/include/ruvia/redis_session.h) | `RUVIA_ENABLE_REDIS` | `redis_session_config`、`make_redis_session_store` 与 `redis_session_middleware` | [6.4](#api-redis-session-h) |

---

<a id="db-host-integration"></a>

## 2. 宿主集成与最短接入

<a id="db-app-integration"></a>

### 2.1 应用托管模式：`use_db` / `use_redis` / `db(host)` / `redis(host)`

在应用启动前通过自由函数向全局单例 `ruvia::app()` 注册一个或多个命名连接池，并在路由处理器、中间件、`request_stream` 或 `web_worker_context` 中通过 `ruvia::db(host)` / `ruvia::redis(host)` 取出当前 Worker 本地能力句柄：

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/db_executor.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"

class account_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/accounts", ruvia::redis_session_middleware)
    RUVIA_ROUTES_BEGIN(account_controller)
    RUVIA_GET("/:id", show);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> show(ruvia::context& c) {
        const auto db = ruvia::db(c);                    // 默认别名 "default"
        const auto cache = ruvia::redis(c, "cache");     // 命名别名 "cache"
        const auto rows = co_await db.query(
            "SELECT name FROM users WHERE id = $1",
            std::array<ruvia::db_value, 1>{c.request().param("id")});
        co_await cache.set("last_seen", rows.empty() ? "miss" : rows[0][0].value().value_or(""));
        co_return c.text(rows.empty() ? "not found" : rows[0][0].value().value_or(""));
    }
};

int main() {
    ruvia::app()
        .install(ruvia::use_redis(ruvia::redis_registration_config{
            .alias_ = "cache",
            .config_ = {.host_ = "127.0.0.1", .port_ = ruvia::port_number{6379}},
        }))
        .install(ruvia::use_db(ruvia::db_registration_config{
            .alias_ = "default",
            .config_ = {.driver_ = ruvia::db_driver::postgresql, .host_ = "127.0.0.1", .database_ = "app"},
            .query_cache_ = ruvia::db_query_cache_registration{.redis_alias_ = "cache"},
        }))
        .listen({.http_ = ruvia::port_number{8080}})
        .run();
}
```

- **宿主集成安装器与自由函数表**：

| 自由函数 / 安装器 | 头文件 | 作用 |
| :--- | :--- | :--- |
| `use_db(db_registration_config / db_config / std::nullptr_t)`<br>`use_db(application& / test_app&, ...)` | `"ruvia/db_executor.h"` | 生成链式安装器（供 `app.install(...)` / `test_app.install(...)` 调用）或直接在停机态 `application` / `test_app` 上注册数据库池别名；传 `nullptr` 清空已注册别名（右值宿主 `= delete`） |
| `use_redis(redis_registration_config / redis_config / std::nullptr_t)`<br>`use_redis(application& / test_app&, ...)` | `"ruvia/redis_executor.h"` | 生成链式安装器或直接在停机态 `application` / `test_app` 上注册 Redis 池别名；传 `nullptr` 清空已注册别名（右值宿主 `= delete`） |
| `bind_db(std::string_view alias, const db_client&)`<br>`bind_db(router& / test_app&, std::string_view alias, const db_client&)` | `"ruvia/db_executor.h"` | 生成链式安装器（供 `target.install(...)` 调用）或直接将独立 `db_client` 按别名借用绑定到 `router` 或 `test_app`（右值目标或右值客户端 `= delete`） |
| `bind_redis(std::string_view alias, const redis_client&)`<br>`bind_redis(router& / test_app&, std::string_view alias, const redis_client&)` | `"ruvia/redis_executor.h"` | 生成链式安装器或直接将独立 `redis_client` 按别名借用绑定到 `router` 或 `test_app`（右值目标或右值客户端 `= delete`） |
| `db(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/db_executor.h"` | 从 `context`、`request_stream` 或 `web_worker_context` 解析 Worker 本地 `db_executor`（默认 `"default"`；右值宿主 `= delete`） |
| `redis(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/redis_executor.h"` | 从 `context`、`request_stream` 或 `web_worker_context` 解析 Worker 本地 `redis_executor`（默认 `"default"`；右值宿主 `= delete`） |

<a id="db-standalone-integration"></a>

### 2.2 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_db` / `bind_redis`

无需启动 HTTP `application` 时，可直接在任意 `ruvia::event_loop` 上构造 `db_client` / `redis_client`：

- 调用 `co_await client.connect()` 在绑定 Worker 上懒惰建连；调用 `client.db()` / `client.redis()` 获取能力句柄；退出前调用 `co_await client.shutdown()` 取消并汇合所有在途操作。
- 单元测试或自定义嵌入式路由可将已连接的 `db_client` / `redis_client` 经 `ruvia::bind_db(app_or_router, "default", client)` / `ruvia::bind_redis(...)` 借用挂载到 `test_app` 或独立 `router`，使业务控制器代码零修改复用 `ruvia::db(c)` / `ruvia::redis(c)`。

<a id="db-scoped-task-contract"></a>

### 2.3 `task<T>` 与能力生命周期契约

- **全部异步执行入口统一返回 8 字节 `task<T>`**：`db_executor`、`db_transaction`、`db_transaction_operations`、`db_stream_result`、`db_query_result_cache`、`db_statement_runner`、`db_repository<T>`、`db_query_builder<T>`、`db_write_query_builder<T>`、`redis_executor`、`redis_batch<mode>`、`redis_subscription`、`redis_repository<T>` 的全部异步数据操作均通过 [`operation_scope::attach`](ruvia-core.md#api-operation-scope-h) 在协程帧前缀挂接操作域并返回统一的 [`ruvia::task<T>`](ruvia-core.md#api-task-h)。
- **作用域自动汇合**：挂接宿主 `operation_scope` 的冷任务或运行中协程在宿主 `shutdown()` 或停机清理阶段自动取消并等待完成，防止悬空访问。
- **句柄不跨请求、不跨线程**：`db_executor` / `redis_executor` 轻量可拷贝，但仅在所属 Worker 与宿主存活期内有效；`db_transaction` / `db_stream_result` / `redis_subscription` 独占底层连接租约，析构或异常退出前必须确保连接被归还或淘汰。

---

<a id="db-entity-storage"></a>

## 3. 后端共享存储与实体序列化

SQL ORM（[第 5 章](#db-orm)）与 Redis ORM（[第 6 章](#db-redis)）共用的错误分类、排序方向、文本转换异常、行数类型、实体集合，以及实体到 JSON 序列化与 `RUVIA_MODEL` 双向映射。本章头属于 `ruvia::db` 基础安装集（启用 `RUVIA_BUILD_DB` 即安装）；它不声明任何后端连接或查询入口。

<a id="api-entity-storage-h"></a>

### 3.1 `"ruvia/entity_storage.h"` —— 错误码、排序方向、实体存储、实体集合、JSON 序列化与模型映射

源码：[../ruvia-db/include/ruvia/entity_storage.h](../ruvia-db/include/ruvia/entity_storage.h)

#### 3.1.1 定位要点

- **共享错误分类**：`db_error`（[`"ruvia/db_executor.h"`](#api-db-executor-h)）与 `redis_error`（[`"ruvia/redis_executor.h"`](#api-redis-executor-h)）都继承 `std::system_error`，继承的 `code()` 返回 `const std::error_code&`；可直接与 `backend_error_code` 比较，也可用一个 `std::system_error` 处理器处理两者。不得把 `code()` 当枚举做 `switch`。
- **排序方向唯一来源**：SQL 构建器、ORM Builder 与 RediSearch 查询使用同一 `order_direction`。
- **文本转换失败**：数据库字段、Redis 回复、实体解码在值无法变成目标类型时统一抛 `conversion_error`；Redis 回复“形状”错误仍属 `redis_error(protocol_error)`，不在此类。
- **文本标量语法**：数据库结果与 Redis 回复共用同一文本→标量规则：布尔接受 `1`/`t`/`true`/`TRUE` 与 `0`/`f`/`false`/`FALSE`；整数为严格十进制（`std::from_chars`，不允许空白或前导 `+`）；浮点须为有限值；另统一支持 RFC 9562 [`uuid`](ruvia-http.md#api-model-value-h)、精确十进制 [`decimal`](ruvia-http.md#api-model-value-h)、ISO 8601 / SQL 日期与时间戳（`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`）、[`RUVIA_ENUM`](ruvia-http.md#api-model-value-h) 线面名称与 [`ruvia::bytes`](ruvia-http.md#api-model-value-h)。语法完整但不可表示的数为 `out_of_range`，其余拒绝（含非有限浮点）为 `invalid_format`。
- **行数与偏移**：SQL `limit`/`offset`、窗口边界偏移、SQL 与 Redis Repository 的 `offset_`/`limit_` 统一使用 `query_row_count`，构造前检查 `0..INT64_MAX`，负整数不会回绕成巨大计数。
- **只移不拷与显式克隆**：实体、投影与 `entity_rows<E>` 均禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`；元素访问只允许左值集合，临时集合上的访问在编译期被拒绝。
- **统一 JSON 与模型互转**：`to_json` / `append_json` 直接序列化任意 SQL 实体、SQL 投影、Redis 实体及其 `entity_rows<E>`（含已预加载的关系树与原样校验输出的 JSON/JSONB 列），因此可直接传入 `c.json(entity)` / `c.json(rows)`；`apply_model_patch`（仅暂存补丁实际出现的列，不克隆未触碰列与已预加载关系）与 `from_entity` 提供与 [`RUVIA_MODEL`](ruvia-http.md#api-model-schema-h) 的两阶段事务补丁和结构化映射。
- **实体存储积木**：`entity_value_storage<columns...>` 是三态列值存储，`entity_owner<derived_type, storage_type>` 是零开销 CRTP 宿主，统一提供 `clone`/`get`/`take`/`set`/`set_null`/`reset`/`is_set`/`is_null`/`has_value` 与 `column_index`/`column_name`；SQL 实体、SQL 投影与 Redis 实体的宿主基类（[`db_entity_base`](#api-db-entity-h)、[`db_projection_base`](#api-db-entity-h)、[`redis_entity_base`](#api-redis-orm-h)）均建于其上，三个声明宏只展开为对应基类派生。

#### 3.1.2 使用指引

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

#### 3.1.3 枚举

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

#### 3.1.4 `class conversion_error final : public std::runtime_error`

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

#### 3.1.5 `class query_row_count final`

`class query_row_count final : public checked_integer<query_row_count, std::uint64_t, /*policy*/>` —— SQL 与 RediSearch 共用的非负行数或偏移，取值 `0..9223372036854775807`（`INT64_MAX`）。

| 声明 / 属性 | 说明 |
| --- | --- |
| `using checked_integer::checked_integer;` | 继承 `checked_integer` 的全部构造函数；策略允许整数隐式转换 |
| 默认值 | `0` |
| 校验 | 构造前对整数做 `>= 0` 且落在 `std::int64_t` 范围的检查，失败抛 `std::invalid_argument`，消息 `"query row count must be in 0..9223372036854775807"` |
| 布局 | `std::is_trivially_copyable_v<query_row_count>`，`sizeof(query_row_count) == sizeof(std::uint64_t)`（头内 `static_assert` 保证） |

`value()`、`try_from_value()`、比较等继承成员的契约见 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)。不隐式接受浮点或枚举。

#### 3.1.6 `template <typename entity_type> class entity_rows final`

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
| `void reserve(std::size_t count) &` | 预留容量（右值重载 `= delete`） |
| `void push_back(entity_type&& entity) &` | 移入一个实体（实体只可移动，不接受左值；右值容器 `= delete`） |
| `entity_rows clone() const` | 逐元素调用 `row.clone()` 深拷贝整个集合 |
| `std::span<const entity_type> rows() const& noexcept RUVIA_LIFETIMEBOUND` | 借出只读连续元素 span（`const&& = delete`） |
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

#### 3.1.7 `template <typename... columns> class entity_value_storage final`

拥有型三态（unset / null / value）列值存储。每个列描述符提供 `static constexpr auto name`（`fixed_string`）与 `using value_type`；`set_null` 另要求 `options.nullable_`。列名重复以 `static_assert` 拒绝。

| 声明 | 说明 |
| --- | --- |
| `using columns_type = std::tuple<columns...>` | 列描述符元组（声明顺序） |
| `template <fixed_string name> static consteval std::size_t column_index()` | 列位置；未知列编译失败 |
| `template <fixed_string name> static consteval std::string_view column_name() noexcept` | 列名 |
| `entity_value_storage() = default` | 全部列 unset |
| `entity_value_storage(const entity_value_storage&) = delete` / `operator=(const entity_value_storage&) = delete` | 禁止隐式拷贝 |
| `entity_value_storage(entity_value_storage&&) noexcept = default` / `operator=(entity_value_storage&&) noexcept = default` | 移动构造与移动赋值 |
| `entity_value_storage clone() const` | 深拷贝全部列值与状态 |
| `template <fixed_string name> const auto& get() const& RUVIA_LIFETIMEBOUND` | 只读列值引用；非 value 态抛 `std::logic_error("entity value is not set")`（`const&& = delete`） |
| `template <fixed_string name> auto take() &&` | 移出列值并置回 unset；非 value 态抛 `std::logic_error` |
| `template <fixed_string name, typename value_type> void set(value_type&& value)` | 受检转换写入并置 value 态；整数越界或浮点溢出抛 `std::out_of_range`，失败保留原值与状态 |
| `template <fixed_string name> void set_null() noexcept(/*清值不抛*/) requires(/*列 options.nullable_*/)` | 清值并置 null 态 |
| `template <fixed_string name> void reset() noexcept(/*清值不抛*/)` | 清值并置回 unset |
| `template <fixed_string name> bool is_set() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 非 unset / null 态 / value 态 |

#### 3.1.8 `template <typename derived_type, typename storage_type> class entity_owner`

零开销 CRTP 实体宿主：拥有一个 `storage_type`（`entity_value_storage` 或 [`db_entity_storage`](#api-db-entity-h)，须提供上表同名成员），把值接口转发到存储，修改器返回 `derived_type&` 以链式调用。`clone()` 只复制存储，派生宿主不声明自身数据成员。

| 声明 | 说明 |
| --- | --- |
| `using columns_type = typename storage_type::columns_type` | 列描述符元组 |
| `entity_owner() = default` / `entity_owner(entity_owner&&) noexcept = default` / `entity_owner& operator=(entity_owner&&) noexcept = default` | 默认构造、移动构造与移动赋值（拷贝构造与拷贝赋值 `= delete`） |
| `derived_type clone() const` | 默认构造 `derived_type` 并写入 `storage().clone()` |
| `template <fixed_string name> static consteval std::size_t column_index()` / `static consteval std::string_view column_name() noexcept` | 转发存储的列查找 |
| `template <fixed_string name> const auto& get() const& RUVIA_LIFETIMEBOUND` | 转发 `get`（`const&& = delete`） |
| `template <fixed_string name> auto take() &&` | 转发 `take` |
| `template <fixed_string name, typename value_type> derived_type& set(value_type&& value) & RUVIA_LIFETIMEBOUND` | 转发 `set`，返回 `*this`（`&& = delete`） |
| `template <fixed_string name> derived_type& set_null() & noexcept(/*同存储*/) RUVIA_LIFETIMEBOUND requires(/*存储 set_null<name>() 可用*/)` | 转发 `set_null`，返回 `*this`（`&& = delete`） |
| `template <fixed_string name> derived_type& reset() & noexcept(/*同存储*/) RUVIA_LIFETIMEBOUND` | 转发 `reset`，返回 `*this`（`&& = delete`） |
| `template <fixed_string name> bool is_set() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 转发状态查询 |
| `protected: storage_type& storage() & noexcept` | 供派生宿主扩展后端专有操作（如 SQL 关系装载） |

#### 3.1.9 实体概念、JSON 序列化与 `RUVIA_MODEL` 互转

| 符号 / 声明 | 说明 |
| --- | --- |
| `template <typename t_type> concept any_entity` | 有 `columns_type`，且 `db_entity_type`、`db_projection_type` 或 `redis_entity_type` 之一等于自身的无 cvref 类型；即 `db_entity_base`、`db_projection_base` 或 `redis_entity_base` 的派生宿主（含对应宏） |
| `template <typename t_type> concept writable_entity` | 除 `db_projection` 外的可写实体（`db_entity_base` 或 `redis_entity_base` 派生宿主） |
| `template <any_entity entity_type> void append_json(std::string& output, const entity_type& entity, bytes_encoding binary_encoding = bytes_encoding::base64)` | 将已设置（`is_set`）的列与已加载的 SQL 关系追加序列化为 JSON 对象；`null` 态写 `null`，unset 列与未加载关系省略；标记为 `db_data_type::json` / `jsonb` 的字符串列经单值 JSON 语法校验后原样嵌入（非法 JSON 抛 `std::invalid_argument`） |
| `template <any_entity entity_type> void append_json(std::string& output, const entity_rows<entity_type>& rows, bytes_encoding binary_encoding = bytes_encoding::base64)` | 将实体行集序列化为 JSON 数组 |
| `template <any_entity entity_type> std::string to_json(const entity_type& entity, bytes_encoding binary_encoding = bytes_encoding::base64)` / `to_json(const entity_rows<entity_type>& rows, ...)` | 返回独立拥有的 JSON 字符串（可直接用于 `context::json(...)` 与 `test_request::json(...)`） |
| `template <writable_entity entity_type, typename model_type> requires detail::is_model<model_type> void apply_model_patch(entity_type& target, const model_type& patch)` | 从 `RUVIA_MODEL` 到实体的两阶段事务补丁：先在 `target.clone()` 副本上应用变更——缺失模型字段保持原列不变，显式 `null` 调用 `set_null()`（目标列不可空抛 `std::invalid_argument`），有值字段按范围检查转换写入可写列（自动跳过 `read_only_` 与计算列）；任一步抛异常时 `target` 原封不动 |
| `template <typename model_type, any_entity entity_type> requires detail::is_model<model_type> model_type from_entity(const entity_type& source)` | 将实体/投影中已设置的列及已加载的 SQL 关系递归映射为 `RUVIA_MODEL`（含嵌套关系模型、数组与 `json_value` / `json_object` 解析）；unset 列与未加载关系保持模型对应字段未设置，不可空模型字段遇到实体 `null` 抛 `conversion_error(unexpected_null)` |

---

<a id="db-database"></a>

## 4. SQL 数据库、迁移与 SQL 构建

本章覆盖 MariaDB / PostgreSQL 连接池、直接 SQL 命令面、事务与流式结果、启动期迁移、跨方言 SQL AST / DDL 构建器与编译期隔离的 PostgreSQL 专有方言 / PL/pgSQL / TimescaleDB 生成器。全部 11 个 SQL 头仅在 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 开启时安装（`ruvia::db` 随之 `PUBLIC` 定义 `RUVIA_ENABLE_DATABASE`）。应用注册与宿主绑定入口见 [`ruvia::use_db` / `bind_db` / `db(host)`](#api-db-executor-h)，共享错误码与行数类型见 [第 3 章](#api-entity-storage-h)，实体 ORM 见 [第 5 章](#db-orm)。

示例：[../examples/database.cpp](../examples/database.cpp)、[../examples/event_loop_backends.cpp](../examples/event_loop_backends.cpp)、[../examples/sql_queries.cpp](../examples/sql_queries.cpp)。

<a id="api-db-sql-scan-h"></a>

### 4.1 `"ruvia/db_sql_scan.h"` —— SQL 词法跳读（内部依赖）

源码：[../ruvia-db/include/ruvia/db_sql_scan.h](../ruvia-db/include/ruvia/db_sql_scan.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

- **无公开符号**：头内全部声明位于 `ruvia::detail`，作为 [`db_executor.h`](#api-db-executor-h) 的传递依赖安装；用户代码不应直接包含或调用。
- **用户可见效果**：参数占位符计数与迁移单语句校验都按方言跳过字符串字面量、引号标识符与普通注释；其中的 `?`、`$1`、`;` 不算语法。MariaDB 迁移中的版本条件注释按可执行 SQL 判断。
- **MariaDB 规则**：`'...'` / `"..."` 支持反斜杠转义与双写引号；`` `...` `` 标识符；`#` 行注释；`--` 后接空白、控制字节或位于末尾时才是注释（`balance--1`、`--?` 仍是 SQL）；`/* */` 不嵌套。连接报告 `NO_BACKSLASH_ESCAPES` 时绑定器按该模式扫描，无连接的检查按默认模式。
- **PostgreSQL 规则**：普通字面量与引号标识符只认双写定界符；`E'...'` 支持反斜杠；`$$...$$` / `$tag$...$tag$` 美元引号（紧跟标识符字节的 `$` 属于标识符）；`--` 行注释以 CR 或 LF 结束；`/* */` 可嵌套；`#` 是运算符。

<a id="api-db-executor-h"></a>

### 4.2 `"ruvia/db_executor.h"` —— 执行器、事务、流、客户端与宿主绑定

源码：[../ruvia-db/include/ruvia/db_executor.h](../ruvia-db/include/ruvia/db_executor.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（`RUVIA_ENABLE_DATABASE` 随前者自动定义）；公开包含 [`"ruvia/db_config.h"`](#api-db-config-h) 与 [`"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。`db_query_result_cache`、`db_executor::query_result_cache()` 与 `db_client` 接受自定义 `db_query_cache_store` 的构造重载随 `RUVIA_ENABLE_DATABASE` 始终可用；`db_client` 直接借用 `redis_executor` 的缓存构造重载需 `RUVIA_ENABLE_REDIS`。

#### 4.2.1 定位与使用指引

- **执行器来源**：请求内或 Worker 回调中用自由函数 `ruvia::db(host)` / `ruvia::db(host, "alias")`（`host` 为 [`context`](ruvia-web.md#api-context-h)、[`request_stream`](ruvia-web.md#api-request-stream-h) 或 [`web_worker_context`](ruvia-web.md#api-web-worker-h)），独立事件循环用 `db_client::db()`；应用侧通过 `ruvia::use_db(app, db_registration_config / db_config)` 注册，独立 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h) 通过 `ruvia::bind_db(target, alias, client)` 借用独立客户端。
- **池模型**：每个 Worker 每个别名持有固定池，总连接数 = `worker_count * pool_size_per_worker_`；事务与流式结果在完成或释放前独占一条连接。
- **共享连接**：事务外的 `query()` / `execute()` 在同一 Worker 上共享连接（PostgreSQL 管线模式与 MariaDB 多在途语句队列，各自隐式事务；遇独占事务/流等待者立即停止并入以防饥饿，等待者取消后立刻解锁并入）；改变会话状态的语句（`SET`、单独 `BEGIN`）会被其他调用看到，应放入事务。
- **二进制协议与预处理缓存**：MariaDB 含参语句（含 `query_stream` 非缓冲参数化流）一律经原生 `MYSQL_STMT` 二进制协议绑定与取回（可缓存语句首次命中即缓存，不可缓存语句执行完毕立即 `COM_STMT_CLOSE`），彻底消除客户端 SQL 文本拼接；PostgreSQL 与 MariaDB 无参语句采用“二次命中才 prepare”与每连接代际 LRU 淘汰。流式查询在 PostgreSQL 上使用匿名语句，在 MariaDB 上支持无参 `mysql_use_result` 与含参非缓冲 `MYSQL_STMT`（>256B 宽列按需拉取，>64 KiB 缓冲用后收缩）。
- **MariaDB 列变更**：预处理查询返回本次执行的列名。结构变更导致旧语句的列名失效时，当前结果仍可读取，下一次调用才重新准备；不会重放本次 SQL。若列数变更导致驱动拒绝当前结果，则返回命令错误，下一次调用重新准备。
- **句柄不带选项**：取得的 `db_executor` 不带操作选项；超时与取消只经 `with_options(operation_options)` 派生，只能收紧，规则见 [`operation_options.h`](ruvia-core.md#api-operation-options-h)。请求绑定句柄始终链接请求取消，`with_options()` 不能替换。
- **唯一命令面**：`query` / `execute` 的 span、参数包、编译期 `fixed_string` 三种形式只声明于 `db_command_set<surface_type>`，由 `db_executor`、`db_transaction`、`db_transaction_operations` 继承。执行器与选项视图经 `const&`（含临时量）调用；`db_transaction` 本体只接受可变左值。
- **参数寿命**：每个入口在返回冷任务前校验 SQL 并把参数克隆进语句，实参临时量只需活过调用表达式，不必活到 `co_await`。
- **专有入口**：`query_stream`、`begin_transaction`、`query_result_cache` 仅 `db_executor`；提交、回滚、保存点、咨询锁、游标仅 `db_transaction`。
- **raw 借用路线**：`db_field::value()` 与 `as<std::string_view>()` 只在所属行存储存活期间有效；需要独立结果时用 `as<std::string>()` / `as<ruvia::string>()`。ORM 映射入口要求 `db_mapped_value`。
- **按列名取值**：`row.find(name)` 不抛异常，返回 `unique_lookup`：缺列报告 `absent`，重名列报告 `repeated` 而不择一，仅 `found` 时 `value_` 指向该列；按位置取值用 `row[index]`。
- **错误分类**：`db_error` 继承 `std::system_error`，`code()` 为 `std::error_code`，可与 [`backend_error_code`](#api-entity-storage-h) 或标准中断错误码比较；driver、原生错误码、SQLSTATE 与约束名独立保留。文本转换失败抛 `conversion_error`。
- **连接准备**：构造／注册只拥有配置并做纯校验，不读取凭据。`connect()` 的绝对预算与取消范围覆盖 DNS、TLS 准备与全部原生启动；PostgreSQL / MariaDB 可能读取文件的原生 startup 调用逐步卸载至绑定 `blocking_pool`，连接准备状态独立转移所有权，网络就绪等待仍在所属 worker，不占阻塞线程等网络。已启动的不可抢占步骤须 join 后才返回超时／取消，过期结果不发布；数据库驱动不接受加密私钥。
- **租约截止期**：`transaction_timeout_` 覆盖事务（从持有连接、`BEGIN` 之前起至 `commit()` / `rollback()`）与流（`query_stream()` 至读尽或关闭），操作之间的空闲时间也计入；每条语句取自身期限、`command_timeout_` 与租约剩余时间中最早者。语句执行中到期：该语句以 `timeout` 失败并结束事务/流；空闲时到期：立即关闭连接（服务端回滚并释放锁），下一次操作（含 `commit()`）以 `timeout` 失败。到期连接永不归还连接池。不要在事务中等待远程 I/O。

```cpp
#include "ruvia/db_executor.h"

ruvia::task<void> handler(ruvia::db_executor db, std::int64_t id) {
    auto fast = db.with_options({.timeout_ = std::chrono::milliseconds(200)});

    // 运行期 SQL + 参数包
    auto rows = co_await fast.query("SELECT id, name FROM users WHERE id = $1", id);
    for (const auto& row : rows) {
        if (const auto name = row.find("name"); name.status_ == ruvia::unique_lookup_status::found) {
            auto text = name.value_->as<std::string>();
        }
    }

    // 编译期校验占位符数量（$n → PostgreSQL）
    auto active = co_await db.query<"SELECT id FROM users WHERE active = $1 AND score >= $2">(true, 100);

    // 流式读取
    auto stream = co_await db.query_stream("SELECT id FROM events");
    while (auto row = co_await stream.read()) {
        // 使用 *row；字段只借用到下一次 read()/close()
    }
    co_await stream.close();

    // 事务与保存点
    auto tx = co_await db.begin_transaction({.isolation_ = ruvia::db_transaction_isolation::repeatable_read});
    co_await tx.execute("UPDATE accounts SET balance = balance - 100 WHERE id = $1", 1);
    co_await tx.savepoint("sp_bonus");
    co_await tx.execute("UPDATE accounts SET balance = balance + 100 WHERE id = $1", 2);
    co_await tx.commit();
}
```

- **编译期 SQL**：`query<"...">(args...)` / `execute<"...">` / `query_stream<"...">` 在编译期检查占位符数等于实参数、SQL 不含 NUL；`driver` 缺省 `db_driver::unspecified` 时按占位符推断方言（`?` 为 MariaDB，`$n` 为 PostgreSQL，二者混用必须显式指定 `driver`），与连接驱动不符时运行期抛 `std::invalid_argument`。PostgreSQL 重复引用同一 `$n` 绑定同一值，占位符数取最大编号；PostgreSQL 下 `?` 是运算符。
- **流式结果**：持续 `read()` 到返回 `std::nullopt` 才算消费完（空结果也需读一次），之后 `close()` 可重复调用。`read` / `close` 的 `operation` 只能收紧本次超时，提供的令牌替换继承令牌；非正超时在调用处抛 `std::invalid_argument`；已停止的令牌抛 `db_error(cancelled)` 且流仍可用；运行中超时或取消关闭连接（中途中断的池连接不复用）并以 `timeout` / `cancelled` 结束流。
- **事务**：未 `commit()` 即析构时回滚并回收连接。语句与完成操作都是惰性的；冷操作可在语句运行时准备，只有“启动重叠操作”抛 `std::logic_error`，且被拒绝的操作不中止已持有事务的语句。
- **逐次事务选项**：`tx.with_options(options)` 派生 `db_transaction_operations` 视图，支持全部 `query` / `execute` 形式与 `.repository<E>()`；视图按值复制选项、不复制租约，视图存活期间不得移动或销毁事务。
- **PostgreSQL 专属**：`db_executor::notify`、`db_transaction::notify`、全部 `advisory_lock` / `try_advisory_lock`（事务级 `pg_advisory_xact_lock`，字符串键经 `hashtextextended(key, seed)`）与游标操作在 MariaDB 连接上抛 `std::invalid_argument`。
- **查询结果缓存**：注册时经 [`db_query_cache_registration`](#api-db-config-h) 指向已注册的 Redis 别名（需 `RUVIA_ENABLE_REDIS`）或提供自定义 [`db_query_cache_store`](#api-db-query-cache-store-h)（无需开启 Redis）；单条查询以 `db_query::cache(db_cache_options)` 或 ORM 选项开启。被存储拒绝（`accepts_entry_size()` 返回 `false`，如超出 Redis `max_reply_bytes_`）的条目照常返回但不写入；同一 Worker 上同键并发未命中只执行一次数据库查询，其余调用方在各自超时与停止令牌内等待。

#### 4.2.2 枚举

`db_driver`、`db_transaction_isolation`、`db_transaction_access_mode` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（本头仍包含之）。本头定义：

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class db_value_type : std::uint8_t` | `null`, `string`, `signed_value`, `unsigned_value`, `double_`, `bool_`, `bytes` | `db_value::type()` 的判别结果 |

#### 4.2.3 配置结构

`db_transaction_options`、`db_config`、`db_cache_config`、`db_query_cache_registration`、`db_cache_options`、`db_registration_config` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（本头仍包含之），详细字段与契约见 [4.7](#api-db-config-h)；可插拔缓存存储接口 `db_query_cache_store` 见 [4.8 `"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。

#### 4.2.4 `db_error`

`class db_error final : public std::system_error`，数据库操作失败的统一异常。

| 声明 | 说明 |
| --- | --- |
| `db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message, std::optional<std::int64_t> native_code = std::nullopt, std::string_view sql_state = {}, std::string_view constraint_name = {})` | 构造；经 `make_error_code(code)` 初始化 `std::system_error`，`message` 为 `what()` 的上下文文本 |
| `db_error(const db_error& other)` | 拷贝构造 |
| `db_error(db_error&&) = default` | 移动构造 |
| `db_error& operator=(const db_error&) = default` | 拷贝赋值 |
| `db_error& operator=(db_error&&) = default` | 移动赋值 |
| `const std::error_code& code() const noexcept`（继承自 `std::system_error`） | 失败错误码；类别与 generic 中断映射见 [3.1](#api-entity-storage-h) |
| `std::optional<db_driver> driver() const noexcept` | 产生错误的驱动 |
| `std::optional<std::int64_t> native_code() const noexcept` | 驱动原生错误码 |
| `std::optional<std::string_view> sql_state() const& noexcept` | SQLSTATE；空时 `std::nullopt`；视图借用异常对象 |
| `std::optional<std::string_view> sql_state() const&& = delete` | 禁止从临时异常取出悬垂视图 |
| `std::optional<std::string_view> constraint_name() const& noexcept` | 违反的约束名；空时 `std::nullopt` |
| `std::optional<std::string_view> constraint_name() const&& = delete` | 禁止从临时异常取出悬垂的约束名视图 |

- **可重试错误**：`bool is_retryable_db_error(const db_error&) noexcept` 仅识别 `command_failed` 中已知的服务端事务冲突：MariaDB 原生码 `1213` / `1205` 或 SQLSTATE `40001`；PostgreSQL SQLSTATE `40P01` / `40001`。连接错误、客户端超时与唯一键冲突不重试。
- **显式重试**：`retry_deadlock(worker, stop, fn, max_attempts = 4)` 在指定 worker 上运行冷任务，按值保存无参工厂 `fn`；每次调用工厂创建新的 `task<T>`，支持 `T = void`。总尝试次数必须为正，首次不等待，其余从 15 ms 起倍增退避，封顶 15.36 s。非重试错误或最后一次失败直接上抛；尝试前或退避时停止，抛 `db_error(cancelled)`。
- **事务边界**：每次尝试都在 `fn` 内新建事务并覆盖到提交，不复用失败的事务，不执行 HTTP 等不能安全重放的副作用。令牌控制开始和退避；尝试内的 I/O 仍由调用方传递令牌。

```cpp
co_await ruvia::retry_deadlock(worker, stop, [db, stop]() -> ruvia::task<void> {
    auto tx = co_await db.with_options({.stop_token_ = stop}).begin_transaction();
    (void)co_await tx.execute("UPDATE counters SET value = value + 1 WHERE id = 1");
    co_await tx.commit();
});
```

#### 4.2.5 参数值 `db_value` 与 `db_mapped_value`

**`template <typename t_type> concept db_mapped_value`**：独立于 `db_rows` 拥有文本或字节的映射值类型——原生整数/浮点、`bool`、`std::string`、`ruvia::string`、`ruvia::bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`，以及它们的一维 `std::vector`；`std::optional` 包装（含可空数组元素）保持成立；`std::string_view`、`byte_view`、引用与嵌套数组不满足。ORM 映射结果使用此约束。

**`class db_value final`**：一个 SQL 参数值。文本与字节形态借用源缓冲，直到数据库操作同步克隆参数；读取与存储形态不同的取值函数抛 `std::bad_variant_access`，从不隐式转换。

| 声明 | 说明 |
| --- | --- |
| `db_value(std::nullptr_t)` | SQL `NULL` |
| `db_value(const char* value)` / `db_value(std::string_view value)` | 借用文本；`std::string` 左值经此借用，拥有型字符串右值重载 `= delete` |
| `db_value(byte_view value)` / `db_value(const ruvia::bytes& value)` / `db_value(const std::vector<std::byte>& value)` | 二进制字节参数（PostgreSQL `BYTEA` / MariaDB `BLOB`）；借用源字节，`ruvia::bytes&&` 与 `std::vector<std::byte>&&` 重载 `= delete` |
| `db_value(bool value)` | 布尔 |
| `db_value(const uuid& value)` / `db_value(const decimal& value)` / `db_value(civil_date value)` / `db_value(utc_seconds / utc_milliseconds / utc_microseconds value)` | 富值类型参数（[`model_value.h`](ruvia-http.md#api-model-value-h)），格式化为拥有文本或标准线面表示 |
| `template <typename enum_type> requires detail::is_ruvia_enum<std::remove_cvref_t<enum_type>> db_value(enum_type value)` | `RUVIA_ENUM` 枚举值，绑定其静态线面名称 |
| `template <typename t_type> requires detail::is_model_integer<std::remove_cvref_t<t_type>> db_value(t_type value)` | 整数（不含 `bool` 与字符类型）；有符号存为 `std::int64_t`，无符号存为 `std::uint64_t` |
| `template <typename t_type> requires std::is_floating_point_v<std::remove_cvref_t<t_type>> db_value(t_type value)` | 浮点存为 `double`；有限输入超出 `double` 范围时构造即抛 `std::out_of_range` |
| `db_value(const db_value& other)` / `db_value(db_value&&) noexcept = default` | 拷贝与移动构造（拷贝/移动赋值均 `= delete`） |
| `db_value_type type() const noexcept` | 当前形态 |
| `std::string_view text() const& RUVIA_LIFETIMEBOUND` / `std::string take_text() &&` | 文本借用与提取（`const&&` 与 `&` 重载分别 `= delete`） |
| `byte_view bytes() const& RUVIA_LIFETIMEBOUND` / `ruvia::bytes take_bytes() &&` | 二进制字节借用与提取（`const&&` 与 `&` 重载分别 `= delete`） |
| `std::int64_t signed_value() const` / `std::uint64_t unsigned_value() const` / `double double_value() const` / `bool bool_value() const` | 数值与布尔读取 |

**参数包约束**（签名中的 `detail::db_parameter` / `detail::db_parameter_pack`）：一个实参可构造 `db_value`，或是任意拥有型字符字符串（`std::string`、`ruvia::string`）或拥有型字节容器（`ruvia::bytes`、`std::vector<std::byte>`）——命令入口在返回冷任务前同步克隆或零拷贝接管右值，因此参数包调用可直接传临时拥有容器；参数包要求至少一个实参。`std::span`、`std::array`、`std::vector<db_value>` 始终匹配 span 重载。

#### 4.2.6 结果类型

**`class db_field final`**：结果集中的一个字段。

| 声明 | 说明 |
| --- | --- |
| `db_field(db_field&& other) noexcept` / `operator=(db_field&& other) noexcept` | 移动构造与移动赋值（拷贝构造与拷贝赋值 `= delete`） |
| `db_value_type type() const noexcept` | 当前字段存储形态（`null`、`string`、`signed_value`、`unsigned_value`、`double_`、`bool_`、`bytes`）；PostgreSQL `bytea` 在缓冲和流式结果中均为 `bytes`；MariaDB 二进制结果与 `RUVIAQC` 查询缓存保留内联标量形态 |
| `std::optional<std::string_view> value() const& noexcept RUVIA_LIFETIMEBOUND` | 原始文本视图（标量形态按需延迟格式化缓存）；`NULL` 为 `std::nullopt`；只在行存储存活期间有效（`const&& = delete`） |
| `std::optional<byte_view> bytes() const& noexcept RUVIA_LIFETIMEBOUND` | 原始二进制字节视图；`NULL` 为 `std::nullopt`；只在行存储存活期间有效（`const&& = delete`） |
| `bool is_null() const noexcept` | 是否 `NULL` |
| `template <typename t_type> std::optional<t_type> as() const&` | 转换为 `bool`、整数、浮点、`std::string`、`ruvia::string`、`ruvia::bytes`、`uuid`、`decimal`、`civil_date`、`utc_*`、`RUVIA_ENUM` 或原始借用 `std::string_view` / `byte_view`（`RUVIA_LIFETIMEBOUND`）；内联标量形态直接做受检数值转换而不经文本往返；`NULL` 为 `std::nullopt`，转换失败抛 [`conversion_error`](#api-entity-storage-h)（`const&& = delete`） |

PostgreSQL 的 ISO `DATE` 和时间戳保留结果原文。转换为 `civil_date` 或 `utc_*` 时，`0001-… BC` 对应天文纪年的 `0000` 年；无时区时间戳按 UTC 解释。`timestamptz` 的历史偏移可精确到秒，会话显示年份可为 `BC` 或五位年份，只要换算后的 UTC 年份仍在 `0000..9999`。

转换为 `decimal` 时，合法 NUMERIC 超出精度或标度范围报告 `out_of_range`；`NaN` 和不符合十进制语法的文本仍报告 `invalid_format`。

**`using db_field_lookup = unique_lookup<const db_field*>`**：`db_row::find()` 的结果；`status_` 为 `unique_lookup_status::absent` / `found` / `repeated`，仅 `found` 时 `value_` 有效并借用行存储。模板见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h)。

**`class db_row final`**：借用 `db_rows`（或流）存储的一行。

| 声明 | 说明 |
| --- | --- |
| `db_row(db_row&& other) noexcept` | 移动构造 |
| `db_row& operator=(db_row&& other) noexcept` | 移动赋值 |
| `db_row(const db_row&) = delete` | 不可拷贝构造：行只借用结果集存储 |
| `db_row& operator=(const db_row&) = delete` | 不可拷贝赋值 |
| `bool empty() const noexcept` | 无字段 |
| `std::size_t size() const noexcept` | 字段数 |
| `const db_field& operator[](std::size_t index) const& noexcept` | 按下标 |
| `const db_field& operator[](std::size_t index) const&& = delete` | 禁止临时行 |
| `const db_field& operator[](std::string_view column) const&` | 按列名取唯一字段。缺列抛 `conversion_error(missing_column)`，重名抛 `conversion_error(invalid_format)` |
| `const db_field& operator[](std::string_view column) const&& = delete` | 禁止临时行 |
| `db_field_lookup find(std::string_view column) const& noexcept` | 按列名唯一查找，不抛异常：缺列 `absent`，重名 `repeated`（不择一），`found` 时 `value_` 指向字段 |
| `db_field_lookup find(std::string_view column) const&& = delete` | 禁止临时行 |
| `std::span<const std::string> column_names() const& noexcept` | 列名 |
| `std::span<const std::string> column_names() const&& = delete` | 禁止临时行 |
| `const db_field* begin() const& noexcept` | 字段起始 |
| `const db_field* begin() const&& = delete` | 禁止临时行：迭代器会悬垂 |
| `const db_field* end() const& noexcept` | 字段末尾 |
| `const db_field* end() const&& = delete` | 禁止临时行：迭代器会悬垂 |

**`class db_rows final`**：缓冲结果集，拥有全部行与字段存储。

| 声明 | 说明 |
| --- | --- |
| `db_rows(const db_rows&) = delete` | 不可拷贝构造 |
| `db_rows& operator=(const db_rows&) = delete` | 不可拷贝赋值 |
| `db_rows(db_rows&& other) noexcept` | 移动构造 |
| `db_rows& operator=(db_rows&& other) noexcept` | 移动赋值（释放旧存储并转移所有权） |
| `~db_rows()` | 释放存储（含驱动原生结果） |
| `bool empty() const noexcept` | 是否无行 |
| `std::size_t size() const noexcept` | 行数 |
| `const db_row& operator[](std::size_t index) const& noexcept` | 按下标取行 |
| `const db_row& operator[](std::size_t index) const&& = delete` | 禁止从临时结果集取出悬垂的行引用 |
| `const db_row* begin() const& noexcept` | 行起始 |
| `const db_row* begin() const&& = delete` | 禁止临时结果集：迭代器会悬垂 |
| `const db_row* end() const& noexcept` | 行末尾 |
| `const db_row* end() const&& = delete` | 禁止临时结果集：迭代器会悬垂 |
| `const db_row& front() const& noexcept` | 首行 |
| `const db_row& front() const&& = delete` | 禁止从临时结果集取出悬垂的行引用 |
| `const db_row& back() const& noexcept` | 末行 |
| `const db_row& back() const&& = delete` | 禁止从临时结果集取出悬垂的行引用 |
| `std::span<const std::string> column_names() const& noexcept` | 列名 |
| `std::span<const std::string> column_names() const&& = delete` | 禁止从临时结果集取出悬垂的列名视图 |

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
| `~db_stream_result()` | 释放租约 |
| `bool active() const noexcept` | 流是否仍持有连接 |
| `std::span<const std::string> column_names() const&` | `query_stream()` 完成即可用（含零行）；读取、EOF、关闭后仍有效，直到流对象销毁 |
| `std::span<const std::string> column_names() const&& = delete` | 禁止临时流 |
| `task<std::optional<db_row>> read(operation_options operation = {}) &` | 读一行；`std::nullopt` 表示结束；单次期限包含 EOF / 尾部结果排空；行字段借用至下一次 `read()` / `close()` |
| `task<std::optional<db_row>> read(operation_options = {}) && = delete` | 禁止在临时流上读 |
| `task<void> close(operation_options operation = {}) &` | 关闭；可重复调用，使用独立期限 |
| `task<void> close(operation_options = {}) && = delete` | 禁止在临时流上关闭 |

#### 4.2.7 命令面 `db_command_set<surface_type>`

`template <typename surface_type> class db_command_set`：`db_executor`、`db_transaction`、`db_transaction_operations` 的公共基类（构造函数为 `protected`，不可独立构造）。下表“可复制面”指 `db_executor` 与 `db_transaction_operations`（仅 `const&` 重载可用），“事务本体”指 `db_transaction`（仅 `&` 重载可用）。全部异步入口返回 [`task<T>`](ruvia-core.md#api-operation-scope-h)。

| 声明 | 可用于 | 说明 |
| --- | --- | --- |
| `task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const&` | 可复制面 | 参数化查询 |
| `task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) &` | 事务本体 | 同上 |
| `task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete` | — | 拒绝花括号临时参数表（`db_value` 借用其中临时文本）；改用参数包或具名数组 |
| `task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const&` | 可复制面 | 执行无结果集语句 |
| `task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) &` | 事务本体 | 同上 |
| `task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete` | — | 同 `query` |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_rows> query(std::string_view sql, params_type&&... params) const&` | 可复制面 | 参数包形式：`query(sql, id, name)` |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_rows> query(std::string_view sql, params_type&&... params) &` | 事务本体 | 同上 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_exec_result> execute(std::string_view sql, params_type&&... params) const&` | 可复制面 | 参数包形式 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_exec_result> execute(std::string_view sql, params_type&&... params) &` | 事务本体 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_rows> query(params_type&&... params) const&` | 可复制面 | 编译期校验 SQL 字面量（`fixed_string` 见 [`fixed_string.h`](ruvia-http.md#api-fixed-string-h)） |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_rows> query(params_type&&... params) &` | 事务本体 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_exec_result> execute(params_type&&... params) const&` | 可复制面 | 同上 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_exec_result> execute(params_type&&... params) &` | 事务本体 | 同上 |
| `task<db_rows> query(const db_query& query) const& requires detail::db_copyable_surface<surface_type>` | 可复制面 | 返回冷任务前按连接方言编译 `db_query` 并拥有 SQL 与参数，不把已编译 SQL 送回占位符扫描；语句不返回行时抛 `std::invalid_argument` |
| `task<db_rows> query(const db_query& query) & requires (!detail::db_copyable_surface<surface_type>)` | 事务本体 | 同上 |
| `task<db_exec_result> execute(const db_query& query) const& requires detail::db_copyable_surface<surface_type>` | 可复制面 | 同上，返回执行进度；语句返回行时抛 `std::invalid_argument` |
| `task<db_exec_result> execute(const db_query& query) & requires (!detail::db_copyable_surface<surface_type>)` | 事务本体 | 同上 |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const& requires detail::db_copyable_surface<surface_type>` | 可复制面 | 返回前编译并拥有两条语句（任一不返回行抛 `std::invalid_argument`）；执行时依次运行 `query` 与 `count` 两条独立语句（不是单次往返，也不合并为一条 SQL），共用同一截止期；池路径每条语句独立取池连接、各自适用查询缓存策略（命中即不访问数据库），两者不保证同一快照。`count` 结果须恰好一行（否则 `conversion_error(unexpected_row_count)`），且 `count` 列非 NULL（否则 `conversion_error(unexpected_null)`）并可转 `std::uint64_t` |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) & requires (!detail::db_copyable_surface<surface_type>)` | 事务本体 | 同上，但两条语句在同一事务连接上执行且绕过共享缓存 |

编译期校验的诊断：SQL 含 NUL、`?` 与 `$n` 混用而 `driver` 为 `unspecified`、`$0` / 溢出等非法编号、占位符数与实参数不符，均为 `static_assert` 失败；方言与连接驱动不符在运行期抛 `std::invalid_argument`。校验只检查绑定契约，不检查语法或 schema。

- **查询契约**：上述构建器入口返回前完成编译与参数拥有化；池路径保留查询缓存，事务路径绕过共享缓存。

#### 4.2.8 `db_executor`

`class db_executor final : public db_command_set<db_executor>`：池化执行器，可复制的命令能力。

| 声明 | 说明 |
| --- | --- |
| `db_executor(const db_executor& other) noexcept` | 复制句柄 |
| `db_executor& operator=(const db_executor&) = delete` | 不可赋值 |
| `db_executor with_options(operation_options options) const` | 派生带选项的句柄；继承空令牌，提供的令牌替换用户取消，超时只能收紧；累积请用 `linked_operation_options`；请求链接的取消不可替换 |
| `const worker_ref& worker() const&` | 所属 Worker（[`worker_ref.h`](ruvia-core.md#api-worker-ref-h)） |
| `const worker_ref& worker() const&& = delete` | 禁止临时句柄 |
| `db_query_result_cache query_result_cache() const` | 本别名的结果缓存控制器（支持自定义 `db_query_cache_store` 或 Redis 后端） |
| `template <typename entity_type> db_repository<entity_type> repository() const` | 实体仓储，见 [`db_repository.h`](#api-db-repository-h) |
| `task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const` | 流式查询 |
| `task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete` | 拒绝花括号临时参数表 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_stream_result> query_stream(params_type&&... params) const` | 编译期校验的流式查询 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const` | 参数包流式查询 |
| `task<db_transaction> begin_transaction(db_transaction_options options = {}) const` | 开启事务 |
| `template <typename fn_type, typename result_type = typename std::invoke_result_t<fn_type&, db_transaction&>::value_type> task<result_type> in_transaction(fn_type fn, db_transaction_options options = {}) const` | 开启事务并运行 `fn(tx)`（`fn` 返回 `task<result_type>`）：正常返回且 `tx.active()` 时自动 `commit()`；抛出异常且 `tx.active()` 时自动尽力 `rollback()` 后重抛原异常 |
| `task<void> notify(std::string_view channel, std::string_view payload = {}) const` | 仅 PostgreSQL；发送 `NOTIFY` |

另继承 [4.2.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。

#### 4.2.9 `db_transaction` 与 `db_transaction_operations`

`class db_transaction final : public db_command_set<db_transaction>`：拥有一条连接租约。所有操作接受尾参 `operation_options`（SQL 参数与选项不混入同一参数包）。提交或回滚失败、会令整个事务回滚的语句错误均使事务失效；可恢复的语句错误只有在保存点与事务仍有效时才保留租约。连接未被触及时拒绝已停止的操作，不改变事务状态。

| 声明 | 说明 |
| --- | --- |
| `db_transaction(const db_transaction&) = delete` | 不可拷贝构造：事务独占一条连接租约 |
| `db_transaction& operator=(const db_transaction&) = delete` | 不可拷贝赋值 |
| `db_transaction(db_transaction&& other) noexcept` | 移动转移地址稳定状态 |
| `db_transaction& operator=(db_transaction&&) = delete` | 不可移动赋值 |
| `~db_transaction()` | 未提交时回滚并回收连接；仍有冷操作或在途操作借用该事务时销毁直接 `std::terminate()` |
| `bool active() const noexcept` | 是否仍可用 |
| `db_transaction_operations with_options(operation_options options) &` | 借用事务的选项视图；视图、其仓储与冷任务都不得超过事务寿命 |
| `db_transaction_operations with_options(operation_options) && = delete` | 禁止临时事务 |
| `template <typename entity_type> db_repository<entity_type> repository() & RUVIA_LIFETIMEBOUND` | 事务内实体仓储 |
| `template <typename entity_type> db_repository<entity_type> repository() && = delete` | 禁止临时事务 |
| `task<void> commit(operation_options options = {}) &` | 提交 |
| `task<void> commit(operation_options = {}) && = delete` | 禁止在临时事务上提交：操作借用事务的地址稳定状态 |
| `task<void> rollback(operation_options options = {}) &` | 回滚 |
| `task<void> rollback(operation_options = {}) && = delete` | 禁止在临时事务上回滚 |
| `task<void> savepoint(std::string_view name, operation_options options = {}) &` | `SAVEPOINT name` |
| `task<void> savepoint(std::string_view, operation_options = {}) && = delete` | 禁止在临时事务上操作 |
| `task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) &` | 回滚到保存点 |
| `task<void> rollback_to_savepoint(std::string_view, operation_options = {}) && = delete` | 禁止在临时事务上操作 |
| `task<void> release_savepoint(std::string_view name, operation_options options = {}) &` | 释放保存点 |
| `task<void> release_savepoint(std::string_view, operation_options = {}) && = delete` | 禁止在临时事务上操作 |
| `template <typename fn_type, typename result_type = typename std::invoke_result_t<fn_type&>::value_type> task<result_type> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) &` | 在具名保存点 `name` 内运行 `fn()`（`fn` 返回 `task<result_type>`）。只要事务仍活跃，正常完成后释放保存点；异常时回滚到保存点、释放后重抛。移动事务所有权不改变作用域的收尾行为（`&& = delete`）。 |
| `task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) &` | 仅 PostgreSQL；事务内 `NOTIFY` |
| `task<void> notify(std::string_view, std::string_view = {}, operation_options = {}) && = delete` | 禁止在临时事务上操作 |
| `task<void> advisory_lock(std::int64_t key, operation_options options = {}) &` | 仅 PostgreSQL；事务级咨询锁（阻塞） |
| `task<void> advisory_lock(std::int64_t, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<void> advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) &` | 仅 PostgreSQL；双键形式 |
| `task<void> advisory_lock(std::int32_t, std::int32_t, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<void> advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) &` | 仅 PostgreSQL；字符串键经 `hashtextextended(key, seed)` |
| `task<void> advisory_lock(std::string_view, std::int64_t = 0, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<bool> try_advisory_lock(std::int64_t key, operation_options options = {}) &` | 仅 PostgreSQL；非阻塞尝试，返回是否获得 |
| `task<bool> try_advisory_lock(std::int64_t, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<bool> try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) &` | 同上，双键 |
| `task<bool> try_advisory_lock(std::int32_t, std::int32_t, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<bool> try_advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) &` | 同上，字符串键 |
| `task<bool> try_advisory_lock(std::string_view, std::int64_t = 0, operation_options = {}) && = delete` | 禁止在临时事务上加锁 |
| `task<void> declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params = {}, bool scroll = false, operation_options options = {}) &` | 仅 PostgreSQL；声明服务端游标 |
| `task<void> declare_cursor(std::string_view, std::string_view, std::span<const db_value> = {}, bool = false, operation_options = {}) && = delete` | 禁止在临时事务上声明游标 |
| `task<void> declare_cursor(std::string_view, std::string_view, std::initializer_list<db_value>, bool = false, operation_options = {}) & = delete` | 拒绝花括号临时参数表：`db_value` 会借用其中的临时文本 |
| `task<void> declare_cursor(std::string_view, std::string_view, std::initializer_list<db_value>, bool = false, operation_options = {}) && = delete` | 同时拒绝临时事务与临时参数表 |
| `task<db_rows> fetch_cursor(std::string_view name, std::uint64_t count = 1, operation_options options = {}) &` | 仅 PostgreSQL；取接下来的 `count` 行，`0` 按 PostgreSQL 语义重读当前行；大于 `2147483647` 在发送命令前抛 `std::invalid_argument` |
| `task<db_rows> fetch_cursor(std::string_view, std::uint64_t = 1, operation_options = {}) && = delete` | 禁止在临时事务上取行 |
| `task<void> close_cursor(std::string_view name, operation_options options = {}) &` | 仅 PostgreSQL；关闭游标 |
| `task<void> close_cursor(std::string_view, operation_options = {}) && = delete` | 禁止在临时事务上操作 |

另继承 [4.2.7](#api-db-executor-h) 的全部 `&` 形式 `query` / `execute`。

`class db_transaction_operations final : public db_command_set<db_transaction_operations>`：事务的借用选项视图。复制只登记借用并复制选项，不复制租约；仓储 / Builder 按值保存视图，返回的冷任务只借用事务、不借用视图。

| 声明 | 说明 |
| --- | --- |
| `db_transaction_operations(const db_transaction_operations& other) noexcept` | 复制并登记一次借用 |
| `db_transaction_operations& operator=(const db_transaction_operations&) = delete` | 不可赋值 |
| `~db_transaction_operations()` | 注销借用 |
| `db_transaction_operations with_options(operation_options options) const` | 在当前选项上再派生（只能收紧）；事务已失效时拒绝 |
| `template <typename entity_type> db_repository<entity_type> repository() const` | 带选项的事务内仓储 |

另继承 [4.2.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。

#### 4.2.10 `db_query_result_cache`

`class db_query_result_cache final`：由 `db_executor::query_result_cache()` 取得的缓存控制器（作用于已配置的 Redis 或自定义 [`db_query_cache_store`](#api-db-query-cache-store-h)）。

| 声明 | 说明 |
| --- | --- |
| `db_query_result_cache(const db_query_result_cache& other) noexcept` | 复制 |
| `db_query_result_cache& operator=(const db_query_result_cache&) = delete` | 不可赋值 |
| `task<void> remove(std::span<const std::string_view> ids) const` | 删除以这些 `db_cache_options::id_` 缓存的条目，含仓储 Builder 由其派生的 `get_first` / `get_exists` / `get_count` 结果 |
| `template <typename... ids_type> requires (sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...)) task<void> remove(ids_type&&... ids) const` | 变参形式；键视图在删除命令取得自有参数后即可释放（`std::initializer_list<std::string_view>` 重载已删除） |
| `task<void> clear() const` | 清空本别名（`key_prefix_` 下）的全部缓存条目 |

- **失效时机**：`remove()` 和 `clear()` 返回的任务在执行时才生效。成功返回前，本 Worker 已禁止旧查询向失效条目写入，并等待已开始的相关缓存写入结束后再删除；其他 Worker 或进程各自执行填充。

#### 4.2.11 `db_statement_runner`

`class db_statement_runner final`：轻量、非模板的语句执行句柄，由 ORM 单参 [`db_repository<entity_type>`](#api-db-repository-h) 及读写 Builder 跨池化执行器、事务与事务选项视图统一共享（消除对执行器类型的二次模板展开）。

| 声明 | 说明 |
| --- | --- |
| `explicit db_statement_runner(const db_executor& executor) noexcept` | 绑定池化执行器（按值复制能力句柄） |
| `explicit db_statement_runner(db_transaction& transaction) noexcept` / `db_statement_runner(db_transaction&&) = delete` | 借用事务指针（`runner` 及基于它的仓储/Builder 存活期间不得移动或销毁事务） |
| `explicit db_statement_runner(const db_transaction_operations& transaction) noexcept` | 绑定带选项的事务视图（按值复制视图） |
| `db_statement_runner(const db_statement_runner&) noexcept = default` / `db_statement_runner(db_statement_runner&&) noexcept = default` | 可拷贝/移动构造；拷贝赋值与移动赋值均 `= delete` |
| `db_driver query_driver() const` | 返回底层连接池/事务的驱动方言 |
| `task<db_rows> query(const db_query& query) const` / `task<db_exec_result> execute(const db_query& query) const` / `task<db_exec_result> execute_prepared(std::string sql) const` / `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const` | 执行 AST 查询、写入、已编译 SQL 或查询+计数 |
| `void require_streamable() const` / `task<db_stream_result> query_stream_prepared(std::string sql, std::vector<db_value> params) const` | 校验并执行池化流式查询；非池化 `db_executor` 目标抛 `std::logic_error` |
| `template <typename result_type, typename mapper_type> task<result_type> query_mapped(const db_query& query, mapper_type mapper) const`<br>`template <typename result_type, typename mapper_type> task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const` | 执行查询并在宿主操作域内直接运行结果映射器 |

#### 4.2.12 `db_client`（`RUVIA_ENABLE_DATABASE`）

`class db_client final`：绑定到一个 Ruvia 事件循环的单池独立客户端，是 Worker 资源 `db()` 的独立对应物。

| 声明 | 说明 |
| --- | --- |
| `db_client(event_loop loop, const db_config& config)` | 构造时仅拥有配置并纯校验（[`event_loop.h`](ruvia-core.md#api-event-loop-h)），不读取凭据；连接时的 DNS、TLS 与原生启动使用循环的阻塞池 |
| `db_client(event_loop loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy)` | 缓存操作委托给同一 Worker 上的调用方 [`db_query_cache_store`](#api-db-query-cache-store-h)；在回收 `cache_store` 依赖前先关闭本客户端 |
| `db_client(event_loop loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy)` | 仅 `RUVIA_ENABLE_REDIS`；缓存操作借用同一 Worker 上已有的 Redis 能力（[`redis_executor.h`](#api-redis-executor-h)）：先连接 Redis，并在其拥有者之前关闭本客户端 |
| `~db_client()` | 销毁 |
| `db_client(const db_client&) = delete` | 不可拷贝构造：句柄与操作借用客户端生命周期 |
| `db_client& operator=(const db_client&) = delete` | 不可拷贝赋值 |
| `db_client(db_client&&) = delete` | 不可移动构造：客户端固定绑定其事件循环与生命周期 |
| `db_client& operator=(db_client&&) = delete` | 不可移动赋值 |
| `task<void> connect(operation_options options = {}) &` | 惰性、Worker 亲和；选项在调用时拥有，超时随任务启动开始计时，覆盖 DNS、凭据准备、连接与原生初始化，只能收紧配置；仅第一个启动者可连接 |
| `task<void> connect(operation_options = {}) && = delete` | 禁止临时客户端 |
| `db_executor db() const& RUVIA_LIFETIMEBOUND` | 取执行器；每次调用登记一个免分配能力，应保留句柄执行多条命令；句柄不带选项 |
| `db_executor db() const&& = delete` | 临时客户端会在完整表达式末尾开始关池 |
| `void request_stop() noexcept` | 幂等、任意线程可调；池拆除在绑定循环上进行 |
| `task<void> shutdown() &` | 请求取消、汇合 Worker 拥有的操作，并在拆除完成后于绑定循环上完成；挂起的池等待者报告 `closing`（区别于用户取消 `cancelled`） |
| `task<void> shutdown() && = delete` | 禁止临时客户端 |
| `const worker_ref& worker() const& noexcept` | 绑定 Worker |
| `const worker_ref& worker() const&& = delete` | 禁止临时客户端 |

```cpp
ruvia::event_loop_pool loops({.loop_count_ = 1});
auto loop = loops.loop(0);
ruvia::db_client client(loop, config);
// 在 loop 上运行：
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto db = client.db().with_options({.timeout_ = std::chrono::seconds(5)});
auto rows = co_await db.query("SELECT 1");
co_await client.shutdown();
```

#### 4.2.13 宿主集成自由函数（`use_db` / `bind_db` / `db`）

| 声明 | 说明 |
| --- | --- |
| `application& use_db(application& app, db_registration_config / db_config / std::nullptr_t)`<br>`test_app& use_db(test_app& app, db_registration_config / db_config / std::nullptr_t)`<br>`auto use_db(db_registration_config / db_config / std::nullptr_t) noexcept` | 在停机态 [`application`](ruvia-web.md#api-app-h) 或 [`test_app`](ruvia-web.md#api-test-app-h) 上注册/清空 Worker 本地 SQL 连接池（单参重载返回供 `.install(...)` 消费的临时安装器）；右值宿主 `= delete` |
| `router& bind_db(router& target, std::string_view alias, const db_client& client)`<br>`test_app& bind_db(test_app& target, std::string_view alias, const db_client& client)`<br>`auto bind_db(std::string_view alias, const db_client& client) noexcept` | 将独立 `db_client` 按别名借用给 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h)（双参重载返回供 `.install(...)` 消费的临时安装器）；客户端须同 Worker 且晚于宿主关闭；右值目标与右值客户端均 `= delete` |
| `template <typename host_type> db_executor db(const worker_services_access<host_type>& host)`<br>`template <typename host_type> db_executor db(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`context`](ruvia-web.md#api-context-h)、[`request_stream`](ruvia-web.md#api-request-stream-h) 或 [`web_worker_context`](ruvia-web.md#api-web-worker-h) 获取当前 Worker 本地 `db_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-db-migration-h"></a>

### 4.3 `"ruvia/db_migration.h"` —— 启动期迁移

源码：[../ruvia-db/include/ruvia/db_migration.h](../ruvia-db/include/ruvia/db_migration.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.3.1 定位与使用指引

- **有序迁移**：`db_migrator` 在调用方事件循环上开一条独立连接（不属于任何池，与 `pool_size_per_worker_` 无关），持后端锁（MariaDB `GET_LOCK`、PostgreSQL 会话级咨询锁）串行化并发部署者，按顺序执行未应用的迁移并记入迁移表（默认 `ruvia_schema_migrations`）。
- **锁作用域**：PostgreSQL 以实际连接的数据库名确定锁键。同一数据库的迁移共用这把锁，即使历史表名不同。从使用表级锁的 1.2.2 升级时，先停止启动旧版迁移，待在途迁移结束后再启动新版迁移。
- **单语句**：每个 `db_migration::sql()` 恰为一条语句（允许尾随 `;` 及方言空白）。预检不解析含内部分号的例程体；需要多条语句的变更拆成多个迁移。
- **id**：在 schema 生命周期内标识一次已应用迁移；按迁移表排序规则比较，因此仅大小写不同的 id 直接拒绝。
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

#### 4.3.2 API 目录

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
| `std::span<const std::string> applied() const& noexcept` | 本次应用的 id |
| `std::span<const std::string> applied() const&& = delete` | 禁止从临时报告取出悬垂的 id 视图 |
| `std::vector<std::string> take_applied() && noexcept` | 移出本次应用的 id 列表，源置空 |
| `std::span<const std::string> skipped() const& noexcept` | 已应用而跳过的 id |
| `std::span<const std::string> skipped() const&& = delete` | 禁止从临时报告取出悬垂的 id 视图 |
| `std::vector<std::string> take_skipped() && noexcept` | 移出已应用而跳过的 id 列表，源置空 |
| `bool changed() const noexcept` | 本次是否应用了迁移 |

**`class db_migrator final`**

| 声明 | 说明 |
| --- | --- |
| `db_migrator(event_loop loop, const db_config& config, const db_migrator_options& options = {})` | 复制配置与表名；无效循环，或 DNS 主机而循环无阻塞池时抛 `std::invalid_argument` |
| `~db_migrator()` | 销毁 |
| `db_migrator(const db_migrator&) = delete` | 不可拷贝构造 |
| `db_migrator& operator=(const db_migrator&) = delete` | 不可拷贝赋值 |
| `db_migrator(db_migrator&&) noexcept` | 移动构造 |
| `db_migrator& operator=(db_migrator&&) noexcept` | 移动赋值 |
| `task<db_migration_report> migrate(std::span<const db_migration> migrations, operation_options operation = {}) const&` | 返回冷任务前校验并复制迁移列表；必须在绑定循环上运行（否则 `std::logic_error`）。`operation` 限定整次运行（含建连）：非正超时在调用处抛 `std::invalid_argument`，已停止令牌在建连前抛 `db_error(cancelled)`；到期或取消关闭专用连接（释放锁）并抛 `db_error(timeout / cancelled)`，已提交的迁移保留记录 |
| `task<db_migration_report> migrate(std::span<const db_migration>, operation_options = {}) const&& = delete` | 禁止在临时迁移器上运行 |
| `static db_migration_report run(const db_config& config, std::span<const db_migration> migrations, const db_migrator_options& options = {}, operation_options operation = {})` | 宿主线程启动桥：在临时单循环 `event_loop_pool`（带阻塞池解析 DNS）上运行并汇合，返回报告或重抛失败；不得在事件循环 Worker 上调用 |

<a id="api-db-query-h"></a>

### 4.4 `"ruvia/db_query.h"` —— 跨方言 SQL AST 构建器

源码：[../ruvia-db/include/ruvia/db_query.h](../ruvia-db/include/ruvia/db_query.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.4.1 定位与使用指引

- **同步 AST**：`db_query` 不连接数据库；每个入口在返回前导入 `db_expr` 实参并复制值、标识符与嵌套查询，源对象之后可销毁。`compile(driver, mode)` 是唯一生成 SQL 与分配参数位置的地方。
- **执行**：`auto stmt = query.compile(driver); co_await db.query(stmt.sql(), stmt.params());`。外部项目也可把 `db_statement` 交给自己的驱动，`params()` 元素按 `db_value::type()` 读取。
- **表达式**：`db_expr` 是直接 Query、ORM Builder 与 [`db_schema`](#api-db-schema-h) 共用的唯一表达式工厂；条件为 `db_predicate`（`&&`、`||`、`!` 组合）。`expr.expression(query)` 把表达式绑定为本 Query 的节点句柄 `db_expression`，同一节点（及其绑定值的 `$n`）可在多个子句复用；其他 Query 的句柄会被复制导入。
- **借用选项**：`db_source_options`、`db_cte_options`、`db_lock_options`、`db_window_options`、`db_conflict_options` 的集合字段是 [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h)，用具名 `const std::array`、C 数组或左值容器保存元素；单独保存 options 时，数组与文本 owner 必须存活到入口同步消费完成。列表参数 `argument_list<T>` 接受花括号列表、span、数组或连续容器（含临时量），入口返回前消费完毕。
- **组合与所有权**：`from` / `join` / `with` / `combine` / `insert_from` 的 `const db_query&` 重载复制输入；`db_query&&` 重载直接接管，实参变为 moved-from（传入自身时按复制）。校验或分配失败不消费源查询、不改变目标；`select` / `group_by` / `returning` / `lock` / `set` 批量替换失败时保留旧子句。
- **语句类型切换**：`insert_into`、`update`、`delete_from` 仅在 Query 只持有 `WHERE` 与 `WITH` 时切换语句种类，否则抛 `std::invalid_argument`（避免残留 `FROM` 静默扩大目标）；PostgreSQL 的 `UPDATE ... FROM` / `DELETE ... USING` 与表函数来源见 [`"ruvia/db_pg.h"`](#api-db-pg-h) 中的 `pg_query`。
- **标识符**：`FROM` / `JOIN` 别名、写入目标别名、CTE 名、锁目标都是不含 `.` 的单个标识符（表名本身可带 schema 限定）。
- **原始 SQL**：`db_expr::raw_sql` 片段是可信语法，值必须经 `value()` 参数传入；`parts.size() == args.size() + 1`。PostgreSQL 绑定模式下片段不得包含 `$1` 式位置参数（抛 `std::invalid_argument`）。
- **PostgreSQL 绑定类型**：绑定值在上下文能定型处（另一操作数、目标列、函数 / 运算符重载、布尔上下文、显式 `cast()`）不带类型；无法定型处（`json_build_object`、`concat`、`array_agg` 等多态参数，两个值的算术运算〔含与 `NULL` 运算〕，一元 `-` / `~`，`IS [NOT] NULL`，只含绑定值的 `GREATEST` 等）按 C++ 类别标注：有符号 `$n::int8`、无符号 `$n::numeric`、`double` `::float8`、`bool` `::bool`、文本 `::text`；整数位运算及 `bit_and`、`bit_or`、`bit_xor` 的裸整数参数缺少定型上下文时使用 `bigint`；仅接受 int4 的内置参数（`left()`、`round(x, n)`、`jsonb -> n`）渲染为 `$n::int4`。`SUM`、`AVG`、`MIN` 和 `MAX` 的数值绑定按 C++ 类别选定重载，SQL 列及显式转换不受影响。
- **上限**：PostgreSQL 绑定模式每个参数节点只编号一次，单语句超过 65535 个参数时 `compile()` 抛 `std::length_error`；表达式与子查询嵌套上限 256 层，同一运算符的 `AND` / `OR` 链只算一层。
- **NULL 比较**：`expr == nullptr` / `expr != nullptr` 绑定 `NULL` 值；判空请用 `is_null()` / `is_not_null()`。
- **LIKE 字面量**：`std::string escape_like_pattern(std::string_view input)` 按默认反斜杠规则转义输入中的 `\`、`%`、`_`，不加 SQL 引号或通配符。子串搜索可用 `column.like("%" + escape_like_pattern(keyword) + "%")`，PostgreSQL 不区分大小写匹配可用 `pg_expr::ilike(...)`（[`"ruvia/db_pg.h"`](#api-db-pg-h)）。结果仍须作为参数绑定，不拼入 SQL 语句。
- **编译期方言隔离**：`db_expr` 与 `db_query` 仅保留 PostgreSQL 与 MariaDB 共同支持的可移植子集；PostgreSQL 专有表达式（`ilike` / `regex` / JSONB / 数组 / 具名参数 / `FILTER` / `WITHIN GROUP` / `AT TIME ZONE`）与专有子句（`DISTINCT ON` / `from_function` / `join_function` / `update_from` / `delete_using`）均移至 [`"ruvia/db_pg.h"`](#api-db-pg-h)（`pg_expr` / `pg_query`）。
- **RETURNING**：MariaDB 需 ≥ 10.5 才支持 `INSERT ... RETURNING` 与 `DELETE ... RETURNING`；`UPDATE ... RETURNING` 仅 PostgreSQL。
- **Upsert**：`db_conflict_options` 字段按 PostgreSQL `INSERT ... ON CONFLICT` 语法命名；MariaDB 只支持 `any_unique_key_ = true`（`ON DUPLICATE KEY UPDATE`），其中 `db_expr::excluded(col)` 编译为 `VALUES(col)`。

```cpp
#include "ruvia/db_query.h"

using ruvia::db_expr;
ruvia::db_query q;
q.select({"id", "name", db_expr::count().over({}).as("total")})
    .from("users", "u")
    .where(db_expr::column("active", "u") == true)
    .and_where(db_expr::column("score", "u") >= 100)
    .order_by(db_expr::column("id", "u"), ruvia::order_direction::desc)
    .limit(20);
auto stmt = q.compile(ruvia::db_driver::postgresql);
auto rows = co_await db.query(stmt.sql(), stmt.params());

ruvia::db_query ins;
const std::array<ruvia::borrowed_text, 1> target{"email"};
const std::array<ruvia::borrowed_text, 1> update{"name"};
ins.insert_into("users", {"email", "name"})
    .values({db_expr::value(email), db_expr::value(name)})
    .on_conflict({.conflict_target_ = target, .update_columns_ = update})
    .returning({"id"});
```

#### 4.4.2 枚举

| 枚举 | 枚举值 |
| --- | --- |
| `enum class db_data_type : unsigned char` | `inferred`, `boolean`, `small_int`, `integer`, `big_int`, `real`, `double_`, `text`, `char_`, `varchar`, `numeric`, `json`, `jsonb`, `uuid`, `date`, `timestamp`, `timestamp_tz`, `interval`, `inet`, `cidr`, `bytea`, `array` |
| `enum class db_parameter_mode : std::uint8_t` | `bound`（参数化）、`literal`（全部内联为字面量，用于 DDL / 函数体） |
| `enum class db_binary_operator : std::uint8_t` | `equal`, `not_equal`, `less`, `less_equal`, `greater`, `greater_equal`, `and_`, `or_`, `add`, `subtract`, `multiply`, `divide`, `modulo`, `concat`, `like`, `not_like`, `i_like`, `not_i_like`, `in`, `not_in`, `is_distinct_from`, `is_not_distinct_from`, `bit_and`, `bit_or`, `bit_xor`, `json_get`, `json_get_text`, `json_path`, `json_path_text`, `json_contains`, `json_contained_by`, `json_has_key`, `json_has_any_key`, `json_has_all_keys`, `json_concat`, `json_delete`, `json_delete_path`, `array_contains`, `array_contained_by`, `array_overlap`, `regex`, `regex_insensitive`, `inet_contains`, `inet_contains_or_equal`, `inet_contained_by`, `inet_contained_by_or_equal`, `inet_overlap` |
| `enum class db_unary_operator : std::uint8_t` | `not_`, `negate`, `bit_not`, `is_null`, `is_not_null`, `is_true`, `is_false`, `is_not_true`, `is_not_false` |
| `enum class db_join_type : std::uint8_t` | `inner`, `left`, `right`, `full`, `cross` |
| `enum class db_nulls_order : std::uint8_t` | `default_`, `first`, `last` |
| `enum class db_row_lock : std::uint8_t` | `update`, `no_key_update`, `share`, `key_share` |
| `enum class db_materialization : std::uint8_t` | `default_`, `materialized`, `not_materialized` |
| `enum class db_set_operation : std::uint8_t` | `union_`, `union_all`, `intersect`, `intersect_all`, `except`, `except_all` |
| `enum class db_window_frame : std::uint8_t` | `rows`, `range`, `groups` |
| `enum class db_frame_boundary : std::uint8_t` | `unbounded_preceding`, `preceding`, `current_row`, `following`, `unbounded_following` |
| `enum class db_date_part : std::uint8_t` | `epoch`, `year`, `month`, `day`, `hour`, `minute`, `second`, `dow`, `doy`, `week`, `quarter` |

排序方向使用 [`order_direction`](#api-entity-storage-h)，行数使用 [`query_row_count`](#api-entity-storage-h)。

#### 4.4.3 选项与值结构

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
| `db_source_column` | `name_` | `borrowed_text` | `{}` | 函数来源的列定义名 |
| | `type_` | `db_type_definition` | `{}` | 列类型 |
| `db_source_options` | `lateral_` | `bool` | `false` | `LATERAL` |
| | `with_ordinality_` | `bool` | `false` | `WITH ORDINALITY` |
| | `columns_` | `borrowed_span<db_source_column>` | `{}` | 列别名 / 列定义 |
| `db_cte_options` | `recursive_` | `bool` | `false` | `WITH RECURSIVE` |
| | `materialization_` | `db_materialization` | `db_materialization::default_` | `[NOT] MATERIALIZED` |
| | `columns_` | `borrowed_span<borrowed_text>` | `{}` | CTE 列名 |
| `db_lock_options` | `mode_` | `db_row_lock` | `db_row_lock::update` | `FOR UPDATE` 等 |
| | `nowait_` | `bool` | `false` | `NOWAIT` |
| | `skip_locked_` | `bool` | `false` | `SKIP LOCKED` |
| | `tables_` | `borrowed_span<borrowed_text>` | `{}` | `OF` 目标（未限定的 FROM 名或别名） |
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
| `db_conflict_options` | `conflict_target_` | `borrowed_span<borrowed_text>` | `{}` | `ON CONFLICT (cols)` |
| | `constraint_` | `borrowed_text` | `{}` | `ON CONFLICT ON CONSTRAINT name` |
| | `index_predicate_` | `db_predicate` | `{}` | 冲突目标的 `WHERE` |
| | `do_nothing_` | `bool` | `false` | `DO NOTHING` |
| | `update_columns_` | `borrowed_span<borrowed_text>` | `{}` | 每列赋 `EXCLUDED.column` |
| | `update_set_` | `borrowed_span<db_assignment>` | `{}` | 任意赋值 |
| | `update_where_` | `db_predicate` | `{}` | `DO UPDATE ... WHERE` |
| | `skip_update_if_no_values_changed_` | `bool` | `false` | 并入 `target.col IS DISTINCT FROM value OR ...`，未变化行不改写 |
| | `any_unique_key_` | `bool` | `false` | MariaDB 匹配任一唯一键（不模拟 PostgreSQL 目标语义） |

`db_assignment` 方法：

| 声明 | 说明 |
| --- | --- |
| `bool empty() const noexcept` | `value_` 为空 |
| `db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const` | 把 `value_` 导入 `target`；空时返回空句柄 |

ORM 仓储的 `upsert` / `on_conflict` 也消费 `db_conflict_options`，空 PostgreSQL 目标默认主键、SET 列默认插入的非键列，见 [`db_repository.h`](#api-db-repository-h)。

#### 4.4.4 `db_expression`

`class db_expression final`：一个 Query 地址稳定 AST 内的节点句柄，由 `db_expr::expression(query)` 等产生；任何操作在返回冷异步操作后不保留此视图。

| 声明 | 说明 |
| --- | --- |
| `db_expression() noexcept = default` | 空句柄 |
| `bool empty() const noexcept` | 是否为空 |

#### 4.4.5 `db_predicate`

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
| `db_predicate& and_where(const db_predicate& other)` | 原地 `AND`；`other` 为空抛 `std::invalid_argument`；自身为空时取 `other` |
| `db_predicate& or_where(const db_predicate& other)` | 原地 `OR`；规则同上 |
| `friend db_predicate operator&&(db_predicate left, const db_predicate& right)` | `AND`；任一侧为空抛 `std::invalid_argument` |
| `friend db_predicate operator\|\|(db_predicate left, const db_predicate& right)` | `OR`；规则同上 |
| `friend db_predicate operator!(db_predicate value)` | `NOT`；空条件抛 `std::invalid_argument` |

#### 4.4.6 `db_expr`

`class db_expr final`：唯一的表达式工厂族。构造时复制字面量与嵌套查询；入口把它导入目标 Query。

构造与转换：

| 声明 | 说明 |
| --- | --- |
| `db_expr() noexcept = default` | 空表达式 |
| `db_expr(db_expression expression, borrowed_text table = {}, bool aliased = false) noexcept` | 借用节点句柄；`table` 仅在导入方未指定表名时参与限定名重写；`table` 为借用文本，拒绝拥有型字符串右值 |
| `db_expr(const db_predicate& predicate)` | 复制条件作为表达式 |
| `db_expr(db_predicate&& predicate) noexcept` | 接管条件作为表达式；源条件变为空 |
| `static db_expr clone_expression(db_expression expression, std::string_view table = {}, bool aliased = false)` | 复制节点句柄为拥有型表达式 |
| `bool empty() const noexcept` | 是否为空 |
| `db_expression expression(db_query& target, std::string_view table = {}, std::string_view alias = {}) const` | 导入为 `target` 的节点；空表达式抛 `std::invalid_argument` |
| `db_selection as(borrowed_text alias_name) const` | 生成 `expr AS alias` 投影项 |

静态工厂（可移植子集；PostgreSQL 专有工厂见 [`pg_expr`](#api-db-pg-h)）：

| 声明 | 说明 |
| --- | --- |
| `template <detail::db_parameter v_type> static db_expr value(v_type&& val)` | 绑定值（参数约束见 [4.2.5](#api-db-executor-h)） |
| `static db_expr null() noexcept` | `NULL` |
| `static db_expr default_value() noexcept` | `DEFAULT` |
| `static db_expr star(std::string_view table = {})` | `*` / `table.*` |
| `static db_expr column(std::string_view name, std::string_view table = {})` | 列引用 |
| `static db_expr excluded(std::string_view name)` | `EXCLUDED.name`（MariaDB `VALUES(name)`） |
| `static db_expr raw_sql(std::string_view expression)` | 无参数的可信 SQL 片段 |
| `static db_expr raw_sql(argument_list<std::string_view> parts, argument_list<db_expr> args)` | 片段与表达式交错；`parts.size() == args.size() + 1` |
| `static db_expr now()` | `now()` |
| `static db_expr call(std::string_view function, argument_list<db_expr> args = {})` | 普通函数调用；PostgreSQL 渲染时用双引号包裹函数标识符，无 schema 限定的 `COALESCE`、`NULLIF`、`GREATEST`、`LEAST` 不论大小写均抛出 `std::invalid_argument`，应改用下列专用工厂 |
| `static db_expr binary(const db_expr& lhs, db_binary_operator op, const db_expr& rhs)` | 任意二元运算 |
| `static db_expr unary(db_unary_operator op, const db_expr& operand)` | 任意一元运算 |
| `static db_expr list(argument_list<db_expr> elements)` | 括号表达式列表（`IN` / `NOT IN` 右操作数） |
| `static db_expr subquery(const db_query& query)` | 标量或 `IN` 子查询（复制）；`EXISTS` 用 `db_predicate::exists` |
| `static db_expr coalesce(argument_list<db_expr> args)` | `COALESCE` |
| `static db_expr null_if(const db_expr& lhs, const db_expr& rhs)` | `NULLIF` |
| `static db_expr greatest(argument_list<db_expr> args)` / `static db_expr least(argument_list<db_expr> args)` | `GREATEST` / `LEAST` |
| `static db_expr case_when(argument_list<db_case_branch> branches, const db_expr& otherwise = {})` | `CASE WHEN ... ELSE ... END`；PostgreSQL 保留仅由数值绑定组成的结果分支的数值语义，不按文本比较或排序 |
| `static db_expr aggregate(std::string_view function, argument_list<db_expr> args, bool distinct = false)` | 通用聚合（支持 `DISTINCT`；聚合内 `ORDER BY` 见 `pg_expr::ordered_aggregate`） |
| `static db_expr count()` | `count(*)` |
| `static db_expr count(const db_expr& arg, bool distinct = false)` | `count(arg)` |
| `static db_expr sum(const db_expr& arg, bool distinct = false)` | `sum` |
| `static db_expr min(const db_expr& arg)` / `static db_expr max(const db_expr& arg)` | `min` / `max` |
| `static db_expr avg(const db_expr& arg, bool distinct = false)` | `avg` |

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
| `template <detail::db_parameter v_type> db_predicate is_distinct_from(v_type&& rhs) const` / `template <detail::db_parameter v_type> db_predicate is_not_distinct_from(v_type&& rhs) const` | 右侧为绑定值 |
| `db_predicate is_null() const` | `IS NULL` |
| `db_predicate is_not_null() const` | `IS NOT NULL` |
| `db_predicate is_true() const` | `IS TRUE` |
| `db_predicate is_false() const` | `IS FALSE` |
| `db_predicate is_not_true() const` | `IS NOT TRUE` |
| `db_predicate is_not_false() const` | `IS NOT FALSE` |
| `db_predicate like(std::string_view pattern) const` | `LIKE` |
| `db_predicate not_like(std::string_view pattern) const` | `NOT LIKE` |
| `template <detail::db_parameter lower_type, detail::db_parameter upper_type> db_predicate between(lower_type&& lower, upper_type&& upper) const` | `BETWEEN` 绑定值 |
| `template <detail::db_parameter lower_type, detail::db_parameter upper_type> db_predicate not_between(lower_type&& lower, upper_type&& upper) const` | `NOT BETWEEN` 绑定值 |
| `db_predicate between(const db_expr& lower, const db_expr& upper) const` / `db_predicate not_between(const db_expr& lower, const db_expr& upper) const` | 表达式边界 |

自由运算符（`namespace ruvia`，ADL 可见）：

| 声明 | 说明 |
| --- | --- |
| `db_expr operator+(const db_expr& lhs, const db_expr& rhs)` | 加 |
| `db_expr operator-(const db_expr& lhs, const db_expr& rhs)` | 减 |
| `db_expr operator*(const db_expr& lhs, const db_expr& rhs)` | 乘 |
| `db_expr operator/(const db_expr& lhs, const db_expr& rhs)` | 除 |
| `db_expr operator%(const db_expr& lhs, const db_expr& rhs)` | 取模 |
| `db_expr operator&(const db_expr& lhs, const db_expr& rhs)` | 按位与 |
| `db_expr operator\|(const db_expr& lhs, const db_expr& rhs)` | 按位或 |
| `db_expr operator^(const db_expr& lhs, const db_expr& rhs)` | 按位异或 |
| `template <detail::db_parameter v_type> db_expr operator+(const db_expr& lhs, v_type&& rhs)` | 右侧自动 `db_expr::value(rhs)` |
| `template <detail::db_parameter v_type> db_expr operator-(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator*(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator/(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator%(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator&(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator\|(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_expr operator^(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `db_predicate operator==(const db_expr& lhs, const db_expr& rhs)` | `=` |
| `db_predicate operator!=(const db_expr& lhs, const db_expr& rhs)` | `<>` |
| `db_predicate operator<(const db_expr& lhs, const db_expr& rhs)` | `<` |
| `db_predicate operator<=(const db_expr& lhs, const db_expr& rhs)` | `<=` |
| `db_predicate operator>(const db_expr& lhs, const db_expr& rhs)` | `>` |
| `db_predicate operator>=(const db_expr& lhs, const db_expr& rhs)` | `>=` |
| `template <detail::db_parameter v_type> db_predicate operator==(const db_expr& lhs, v_type&& rhs)` | 右侧自动绑定值 |
| `template <detail::db_parameter v_type> db_predicate operator!=(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_predicate operator<(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_predicate operator<=(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_predicate operator>(const db_expr& lhs, v_type&& rhs)` | 同上 |
| `template <detail::db_parameter v_type> db_predicate operator>=(const db_expr& lhs, v_type&& rhs)` | 同上 |

#### 4.4.7 `db_selection`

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

#### 4.4.8 `db_tuple`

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

#### 4.4.9 `db_statement`

`class db_statement final`：`compile()` 的结果，拥有 SQL 与参数文本。

| 声明 | 说明 |
| --- | --- |
| `db_statement(const db_statement&) = delete` | 不可拷贝构造 |
| `db_statement& operator=(const db_statement&) = delete` | 不可拷贝赋值 |
| `db_statement(db_statement&&) noexcept = default` | 移动构造 |
| `db_statement& operator=(db_statement&& other) noexcept` | 移动赋值 |
| `std::string_view sql() const& noexcept` | SQL 文本 |
| `std::string_view sql() const&& = delete` | 禁止从临时语句取视图：SQL 视图不得超过语句寿命 |
| `std::string take_sql() && noexcept` | 移出 SQL 文本，源置空 |
| `std::span<const db_value> params() const& noexcept` | 参数 |
| `std::span<const db_value> params() const&& = delete` | 禁止从临时语句取视图：参数视图不得超过语句寿命 |
| `std::vector<db_value> take_params() && noexcept` | 移出参数列表，源置空 |
| `bool returns_rows() const noexcept` | 是否返回行集 |

#### 4.4.10 `db_query`

`class db_query final : public db_query_clauses<db_query>`：同步关系查询 AST（可移植子句定义于零开销 CRTP 混入基类 `db_query_clauses<derived_type>`，与 [`pg_query`](#api-db-pg-h) 唯一共享，本头不含任何 `pg_*` 前置声明或友元）。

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
| `db_query& cache(const db_cache_options& options = {}) RUVIA_LIFETIMEBOUND` | 设置结果缓存（需别名注册自定义 `db_query_cache_store` 或启用 Redis 缓存） |
| `static std::string render_expression(const db_expr& expression, db_driver driver)` | 以内联字面量渲染单个表达式 |
| `db_query& select(std::span<const db_selection> projections) RUVIA_LIFETIMEBOUND` / `db_query& select(std::initializer_list<db_selection> projections) RUVIA_LIFETIMEBOUND` / `db_query& select(const db_selection& projection) RUVIA_LIFETIMEBOUND` | 替换投影 |
| `db_query& add_select(const db_selection& projection) RUVIA_LIFETIMEBOUND` | 追加投影 |
| `db_query& from(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 表来源 |
| `db_query& from(const db_query& query, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` / `db_query& from(db_query&& query, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` | 子查询来源（复制 / 接管） |
| `db_query& clear_source() RUVIA_LIFETIMEBOUND` | 清除来源 |
| `db_query& join(db_join_type type, std::string_view table, const db_expr& on = {}, std::string_view alias = {}, argument_list<std::string_view> using_columns = {}) RUVIA_LIFETIMEBOUND` | 表连接（`ON` 或 `USING`） |
| `db_query& join(db_join_type type, const db_query& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` / `db_query& join(db_join_type type, db_query&& query, const db_expr& on, std::string_view alias, const db_source_options& options = {}) RUVIA_LIFETIMEBOUND` | 子查询连接 |
| `db_query& where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `and_where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `or_where(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `clear_where() RUVIA_LIFETIMEBOUND` | `WHERE` |
| `db_query& group_by(argument_list<db_expr> expressions) RUVIA_LIFETIMEBOUND` / `add_group_by(const db_expr& expression) RUVIA_LIFETIMEBOUND` | `GROUP BY` |
| `db_query& having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `and_having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `or_having(const db_expr& predicate) RUVIA_LIFETIMEBOUND` / `clear_having() RUVIA_LIFETIMEBOUND` | `HAVING` |
| `db_query& order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) RUVIA_LIFETIMEBOUND` | 替换排序 |
| `db_query& add_order_by(const db_expr& expression, order_direction direction = order_direction::asc, db_nulls_order nulls = db_nulls_order::default_) RUVIA_LIFETIMEBOUND` | 追加排序 |
| `db_query& clear_order() RUVIA_LIFETIMEBOUND` | 清除排序 |
| `db_query& limit(std::optional<query_row_count> count) RUVIA_LIFETIMEBOUND` | `LIMIT`；`std::nullopt` 清除 |
| `template <std::integral integer_type> requires (!std::same_as<integer_type, bool>) db_query& limit(integer_type count) RUVIA_LIFETIMEBOUND` | 整数 `LIMIT`；负数抛 `std::invalid_argument` |
| `db_query& offset(std::optional<query_row_count> count) RUVIA_LIFETIMEBOUND` | `OFFSET` |
| `template <std::integral integer_type> requires (!std::same_as<integer_type, bool>) db_query& offset(integer_type count) RUVIA_LIFETIMEBOUND` | 整数 `OFFSET`；负数抛 `std::invalid_argument` |
| `db_query& distinct(bool enabled = true) RUVIA_LIFETIMEBOUND` | `DISTINCT` |
| `db_query& returning(argument_list<db_selection> expressions) RUVIA_LIFETIMEBOUND` | `RETURNING` |
| `db_query& insert_into(std::string_view table, argument_list<std::string_view> columns = {}, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `INSERT`；已有位置行不能换列表重解释 |
| `db_query& values(argument_list<db_expr> row) RUVIA_LIFETIMEBOUND` | 追加一行 `VALUES` |
| `db_query& insert_rows(std::span<const std::string_view> columns, std::span<const db_expr> values, std::size_t row_count) RUVIA_LIFETIMEBOUND` | 按列名追加行优先批次，扩展列并集；缺失字段为 `DEFAULT`；`values.size() == columns.size() * row_count`；只支持一行显式全默认行，多行全默认需至少一个具名列；拒绝的批次保持原语义 |
| `db_query& insert_from(const db_query& query) RUVIA_LIFETIMEBOUND` / `db_query& insert_from(db_query&& query) RUVIA_LIFETIMEBOUND` | `INSERT ... SELECT` |
| `db_query& on_conflict(const db_conflict_options& conflict) RUVIA_LIFETIMEBOUND` | 可移植 Upsert |
| `db_query& update(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `UPDATE` |
| `db_query& set(std::string_view column, const db_expr& value) RUVIA_LIFETIMEBOUND` / `db_query& set(const db_assignment& assignment) RUVIA_LIFETIMEBOUND` | 单项赋值 |
| `db_query& set(std::span<const db_assignment> assignments) RUVIA_LIFETIMEBOUND` / `db_query& set(std::initializer_list<db_assignment> assignments) RUVIA_LIFETIMEBOUND` | 批量赋值；全部准备好才发布，失败保留旧赋值，重复列取最后一个 |
| `db_query& delete_from(std::string_view table, std::string_view alias = {}) RUVIA_LIFETIMEBOUND` | 切换为 `DELETE` |
| `db_query& lock(const db_lock_options& options) RUVIA_LIFETIMEBOUND` | 行锁子句；完整构造后才替换旧锁 |
| `db_query& clear_lock() RUVIA_LIFETIMEBOUND` | 清除锁 |
| `db_query& with(std::string_view name, const db_query& query, const db_cte_options& options = {}) RUVIA_LIFETIMEBOUND` / `db_query& with(std::string_view name, db_query&& query, const db_cte_options& options = {}) RUVIA_LIFETIMEBOUND` | CTE；写入 CTE 应留在顶层 |
| `db_query& combine(db_set_operation operation, const db_query& query) RUVIA_LIFETIMEBOUND` / `db_query& combine(db_set_operation operation, db_query&& query) RUVIA_LIFETIMEBOUND` | `UNION` / `INTERSECT` / `EXCEPT`；含写入 CTE 的集合操作不能作为只读来源 |
| `db_statement compile(db_driver driver, db_parameter_mode mode = db_parameter_mode::bound) const` | 生成目标方言语句；限制见 [4.4.1](#api-db-query-h) |

<a id="api-db-schema-h"></a>

### 4.5 `"ruvia/db_schema.h"` —— 跨方言 DDL 构建器

源码：[../ruvia-db/include/ruvia/db_schema.h](../ruvia-db/include/ruvia/db_schema.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.5.1 定位与使用指引

- **显式、版本化、跨方言**：`db_schema` 仅承载 PostgreSQL 与 MariaDB 共同支持的显式 DDL，不连接数据库，也不同步运行中应用的 schema；每个操作同步消费表达式。`compile(id)` 产出 [`db_migration`](#api-db-migration-h) 列表交给 `db_migrator`。
- **PostgreSQL 专有 DDL 隔离**：枚举、扩展、物化视图、`CONCURRENTLY` 索引、`DEFERRABLE` / `NOT VALID` 约束、`CASCADE` 删除、`UNLOGGED` 表、`ALTER COLUMN TYPE` / `SET NOT NULL`、PL/pgSQL 过程/函数/触发器、表/库选项、显式表锁及 TimescaleDB 扩展全部隔离于 [`"ruvia/db_pg.h"`](#api-db-pg-h)（`pg_schema` / `pg_procedure` / `pg_timescale`）。
- **批次规则**：PostgreSQL 一个批次编译为一条原子 `DO` 语句（单个 `id`）；非事务操作必须是批次唯一操作，否则 `compile` 抛 `std::invalid_argument`。MariaDB DDL 隐式提交，每条生成语句得到稳定编号的 id。`id` 为空抛 `std::invalid_argument`。
- **实体建表**：`create_table<Entity>()` 从实体描述生成列、主键与拥有方外键 / 一对一唯一约束，`create_relation_tables<Entity>()` 生成多对多关系表（实体声明见 [`db_entity.h`](#api-db-entity-h)）。约束名使用去掉 schema 前缀的表名：`<表>_pkey`、`<表>_<关系>_fkey`、`<表>_<关系>_key`；关系表为 `<表>_owner_fkey`、`<表>_inverse_fkey`、`<表>_pkey`。实体列的 `default_expression`、`create_date` / `update_date`（`now()`）、`version`（`1`）、`identity_` 自动成为默认值或标识列；`db_entity_table_options` 可补充默认值、生成列表达式与额外约束（含实体 `enum_name` 列时须为 PostgreSQL 方言）。
- **标识符长度**：自动生成的约束名在超出方言长度限制时缩短并保留区分后缀；显式名称不改写。
- **列类型**：MariaDB 单精度声明为 `FLOAT`，`DECIMAL` 小数位最多 38；PostgreSQL 的 `NUMERIC` 见 [`db_type_definition`](#443-选项与值结构)。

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

#### 4.5.2 枚举

| 枚举 | 枚举值 |
| --- | --- |
| `enum class db_referential_action : std::uint8_t` | `no_action`, `restrict`, `cascade`, `set_null`, `set_default` |
| `enum class db_constraint_kind : std::uint8_t` | `primary_key`, `unique`, `foreign_key`, `check` |

#### 4.5.3 定义结构

所有 `borrowed_text` / `std::vector<borrowed_text>` 字段借用文本，在入口同步消费；`db_type_definition` 见 [4.4](#api-db-query-h)，`order_direction` 见 [3.1](#api-entity-storage-h)，`db_generated_type`（`none`、`stored`、`virtual_`）见 [`db_entity.h`](#api-db-entity-h)。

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

#### 4.5.4 `db_schema`

`class db_schema final : public db_schema_clauses<db_schema>`：跨方言可移植 DDL 批次（可移植 DDL 子句定义于零开销 CRTP 混入基类 `db_schema_clauses<derived_type>`，与 [`pg_schema`](#api-db-pg-h) 唯一共享，本头不含任何 `pg_*` 前置声明或友元）。

| 声明 | 说明 |
| --- | --- |
| `explicit db_schema(db_schema_options options)` | 构造 |
| `db_schema(const db_schema&) = delete` / `db_schema& operator=(const db_schema&) = delete` | 不可拷贝 |
| `db_schema(db_schema&&) noexcept = default` / `db_schema& operator=(db_schema&&) = delete` | 可移动构造，不可移动赋值 |
| `void create_schema(std::string_view name, bool if_not_exists = false)` | `CREATE SCHEMA` |
| `void drop_schema(std::string_view name, bool if_exists = false)` | `DROP SCHEMA` |
| `void create_table(const db_table_definition& table)` | `CREATE TABLE` |
| `template <typename entity_type> void create_table(const db_entity_table_options& options = {})` | 由实体生成表（含 `enum_name` 列时须为 PostgreSQL） |
| `template <typename entity_type> void create_relation_tables()` | 为拥有方多对多关系生成关系表 |
| `void drop_table(std::string_view table, bool if_exists = false)` | `DROP TABLE` |
| `void rename_table(std::string_view table, std::string_view name)` | 重命名表 |
| `void add_column(std::string_view table, const db_schema_column& column, bool if_not_exists = false)` | 加列 |
| `void drop_column(std::string_view table, std::string_view column, bool if_exists = false)` | 删列 |
| `void rename_column(std::string_view table, std::string_view column, std::string_view name)` | 重命名列 |
| `void set_column_default(std::string_view table, std::string_view column, const db_expr& expression)` | 设默认值 |
| `void drop_column_default(std::string_view table, std::string_view column)` | 删默认值 |
| `void add_constraint(std::string_view table, const db_schema_constraint& constraint)` | 加约束 |
| `void drop_constraint(std::string_view table, std::string_view name, bool if_exists = false)` | 删约束 |
| `void create_index(const db_index_definition& index)` | 建索引 |
| `template <typename query_type> void create_view(std::string_view name, const db_query_clauses<query_type>& query, bool replace = false)` | 视图（同时接受 `db_query` 与 `pg_query`） |
| `void drop_view(std::string_view name, bool if_exists = false)` | 删视图 |
| `void execute(const db_query& query)` | 追加一条无结果命令；返回行的查询抛 `std::invalid_argument` |
| `std::vector<db_migration> compile(std::string_view id) const` | 生成迁移（批次规则见 [4.5.1](#api-db-schema-h)） |
| `db_driver driver() const noexcept` | 目标方言 |

<a id="api-db-pg-h"></a>

### 4.6 `"ruvia/db_pg.h"` —— PostgreSQL 专有查询、DDL、PL/pgSQL 与 TimescaleDB

源码：[../ruvia-db/include/ruvia/db_pg.h](../ruvia-db/include/ruvia/db_pg.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（纯 SQL/DDL 生成，无需运行时连接）。

#### 4.6.1 定位与编译期方言隔离

- **编译期隔离**：将 PostgreSQL 独占能力从跨方言核心（`db_expr` / `db_query` / `db_schema`）剥离，避免在 MariaDB 路径上误用 PostgreSQL 专有子句、类型或选项；例如 `pg_conflict_options` 在编译期即排除 MariaDB 的 `any_unique_key_`。
- **自由组合**：`pg_expr` 产出标准 `db_expr` / `db_predicate`，可与可移植运算符及 `pg_query` 子句无缝组合；`pg_query` 包装 `db_query` 并固定编译至 `db_driver::postgresql`（经 `query()` / `take_query()` 交付给执行器或 `pg_schema`）；`pg_schema` 包装 `db_schema`，同时暴露可移植 DDL 与全部 PostgreSQL 独占 DDL；`pg_timescale` 以轻量借用视图组合于宿主 `pg_schema`（`schema.timescale()`，右值宿主 `= delete`）。
- **PL/pgSQL 事务安全**：`pg_procedure` 结构化构建迁移 `DO` 块或触发器/函数体；`begin_block()` 与 `apply(pg_schema)` 失败时保持原正文与控制栈不变，支持捕获分配失败后重试。

```cpp
#include "ruvia/db_pg.h"

ruvia::pg_query q;
q.select({"id", ruvia::pg_expr::json_get_text(ruvia::db_expr::column("meta"), "role").as("role")})
    .distinct_on({ruvia::db_expr::column("tenant_id")})
    .from("users")
    .where(ruvia::pg_expr::ilike(ruvia::db_expr::column("email"), "%@example.com"));
auto stmt = q.compile();

ruvia::pg_schema schema;
schema.create_extension("timescaledb");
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

#### 4.6.2 枚举与定义结构

| 枚举 | 枚举值 |
| --- | --- |
| `enum class pg_table_lock_mode : std::uint8_t` | `access_share`, `row_share`, `row_exclusive`, `share_update_exclusive`, `share`, `share_row_exclusive`, `exclusive`, `access_exclusive` |
| `enum class pg_drop_behavior : std::uint8_t` | `restrict`, `cascade` |
| `enum class pg_identity : std::uint8_t` | `none`, `by_default`, `always` |
| `enum class pg_index_method : std::uint8_t` | `btree`, `hash`, `gin`, `gist`, `sp_gist`, `brin` |
| `enum class pg_trigger_timing : std::uint8_t` | `before`, `after`, `instead_of` |
| `enum class pg_trigger_event : std::uint8_t` | `insert`, `update`, `delete_`, `truncate` |
| `enum class pg_function_language : std::uint8_t` | `plpgsql`, `sql` |
| `enum class pg_function_volatility : std::uint8_t` | `volatile_`, `stable`, `immutable` |

| 结构 | 核心字段 | 说明 |
| --- | --- | --- |
| `pg_named_argument` | `name_`, `value_` | 具名函数实参（`name => value`） |
| `pg_conflict_options` | `conflict_target_`, `constraint_`, `index_predicate_`, `do_nothing_`, `update_columns_`, `update_set_`, `update_where_`, `skip_update_if_no_values_changed_` | PostgreSQL 专属 `ON CONFLICT` 选项（编译期不含 MariaDB `any_unique_key_`） |
| `pg_variable_definition` / `pg_function_parameter` | `name_`, `type_`, `default_value_` | PL/pgSQL 变量与函数参数定义 |
| `pg_function_definition` | `name_`, `parameters_`, `return_type_`, `returns_set_`, `language_`, `volatility_`, `strict_`, `replace_`, `body_` | 函数元数据定义 |
| `pg_trigger_definition` | `name_`, `table_`, `function_`, `timing_`, `events_`, `for_each_row_`, `update_columns_`, `old_table_`, `new_table_`, `when_`, `arguments_` | 触发器定义 |
| `pg_schema_column` | 同 `db_schema_column`，但 `identity_` 为 `pg_identity`（`none` / `by_default` / `always`） | PostgreSQL 列定义 |
| `pg_schema_constraint` | 同 `db_schema_constraint`，另加 `deferrable_`、`initially_deferred_`、`not_valid_` | PostgreSQL 约束定义 |
| `pg_table_definition` / `pg_entity_table_options` | 同可移植版本，另加 `unlogged_`（不可与 `temporary_` 同时） | PostgreSQL 建表定义与实体建表选项 |
| `pg_index_key` / `pg_index_definition` | 键支持 `expression_`、`nulls_`、`operator_class_`；定义另加 `concurrently_`、`method_`、`include_`、`where_` | PostgreSQL 索引（`concurrently_` 为非事务操作，须独占批次） |
| `pg_table_option` | `name_`, `value_` (`std::variant<bool, std::int64_t, borrowed_text>`) | `ALTER TABLE ... SET (...)` 存储参数 |
| `pg_hypertable_options` | `table_`, `time_column_`, `chunk_interval_`, `create_default_indexes_`, `if_not_exists_`, `migrate_data_` | TimescaleDB 超表选项 |
| `pg_compression_order` / `pg_compression_options` | `enabled_`, `segment_by_`, `order_by_`（含 `column_` / `direction_` / `nulls_`） | TimescaleDB 压缩策略选项 |

#### 4.6.3 `pg_expr`

`class pg_expr final`（不可实例化，全部为静态工厂）：

| 声明 | 说明 |
| --- | --- |
| `clock_timestamp()` / `interval(std::string_view spec)` | `clock_timestamp()` 与 `CAST(spec AS interval)` |
| `call(std::string_view function, std::span<const db_expr> args, std::span<const pg_named_argument> named)` | 支持 `name => value` 具名参数的函数调用 |
| `array(argument_list<db_expr>)` / `any(const db_expr&)` / `all(const db_expr&)` / `subscript(const db_expr&, const db_expr& \| std::int64_t)` | `ARRAY[...]`、`ANY(...)`、`ALL(...)`、数组下标；仅由数值绑定或仅由布尔绑定组成的数组保留相应类别，均可含 `NULL`。已有 SQL 类型的元素或显式转换到数组类型（含命名类型和域）时，由 PostgreSQL 定型 |
| `at_time_zone(const db_expr&, const db_expr& \| std::string_view)` | `AT TIME ZONE` |
| `ordered_aggregate(function, args, order, distinct = false)` / `filter(aggregate, predicate)` / `within_group(function, order)` / `bool_and(arg)` / `bool_or(arg)` | 聚合内 `ORDER BY`、`FILTER (WHERE ...)`、`WITHIN GROUP (ORDER BY ...)` 与布尔聚合；`mode` 和 `percentile_disc` 在 `WITHIN GROUP` 中按绑定值类别确定排序输入的类型 |
| `jsonb_build_object(args)` / `jsonb_build_array(args)` / `jsonb_set(target, path, new_value, create_if_missing = true)` / `jsonb_strip_nulls(target)` / `jsonb_agg(arg, order = {})` | JSONB 构建、修改与聚合函数 |
| `json_get(target, key \| index)` / `json_get_text(target, key \| index)` / `json_path(target, path)` / `json_path_text(target, path)` / `json_delete(target, key \| index)` / `json_delete_path(target, path)` / `json_concat(lhs, rhs)` | `->` / `->>` / `#>` / `#>>` / `-` / `#-` / `\|\|` |
| `ilike(target, pattern)` / `not_ilike(target, pattern)` / `regex(target, pattern)` / `iregex(target, pattern)` | `ILIKE` / `NOT ILIKE` / `~` / `~*`（返回 `db_predicate`） |
| `render(const db_expr& expression)` | 以 PostgreSQL 内联字面量渲染单个表达式 |

PostgreSQL 16 起，可通过 `db_expr::aggregate` 调用 `any_value`、`json_agg_strict`、`jsonb_agg_strict`，以及 `json_object_agg` / `jsonb_object_agg` 的 `_strict`、`_unique` 和 `_unique_strict` 变体。直接绑定的实参按值类别定型，无需手写类型转换。

`abs` 保持直接绑定整数的精确值。`ceil`、`ceiling`、`floor`、`round` 和 `trunc` 对直接传入的整数使用 `NUMERIC`。`round(value, scale)`、`trunc(value, scale)` 的 `value` 和 `log(base, value)` 的两个参数均使用 `NUMERIC` 重载，直接传入浮点实参无需手写转换；单参数 `log(value)` 的重载选择不变。

`mod`、`gcd` 和 `lcm` 的直接绑定整数按其类别定型，另一实参须同为直接绑定的整数或 `NULL`；有列或显式类型转换时，仍由 PostgreSQL 根据该类型选择重载。`gcd` 和 `lcm` 需要 PostgreSQL 13 或更新版本。

`power` 和 `pow` 对两个直接传入的整数使用 `NUMERIC` 重载，绑定和内联模式均不经双精度浮点数；显式类型转换和浮点实参仍按 PostgreSQL 的规则选择重载。

`width_bucket(value, lower, upper, count)` 的值与两个边界均为直接传入的整数时，使用 `NUMERIC` 比较，避免在分桶边界附近因浮点舍入落错桶。阈值数组形式和显式数值类型保持原有语义。

`to_char(value, format)` 按直接绑定数值的类别选择 PostgreSQL 数值重载，格式化大整数时不丢失精度；日期、时间戳和区间仍由表达式的 SQL 类型选择重载。

`generate_series(start, stop [, step])` 在所有实参均为直接绑定的整数时按各自类别定型，支持精确的有符号和无符号大整数。已定型的实参（包括显式转换的步长和时间戳）仍由 PostgreSQL 决定重载。

PostgreSQL 15 起，`regexp_replace` 的起始位置和匹配序号可直接绑定整数；第四个实参为文本时，仍按原有 `flags` 重载处理。

#### 4.6.4 `pg_query`

`class pg_query final : public db_query_clauses<pg_query>`：可移动、不可拷贝（用 `clone()` 显式复制），可由 `db_query` 构造并通过 `query()`（左值）或 `take_query() &&` 访问底层 `db_query`。

- **CRTP 复用可移植子句**：直接公有继承 `db_query_clauses<pg_query>`，零包装暴露全部 `select` / `from` / `join` / `where` / `group_by` / `having` / `order_by` / `limit` / `offset` / `distinct` / `returning` / `insert_*` / `update` / `set` / `delete_from` / `lock` / `with` / `combine` / `cache`（另补充接受 `pg_query` 的 `from` / `join` / `insert_from` / `with` / `combine` 重载）。
- **PostgreSQL 专有子句**：
  - `from_function(const db_expr& function, std::string_view alias, const db_source_options& options = {})` / `join_function(...)`：表函数来源与连接；
  - `distinct_on(argument_list<db_expr> expressions)`：`DISTINCT ON (...)`；
  - `on_conflict(const pg_conflict_options& conflict)`：PostgreSQL 专属 Upsert；
  - `update_from(table, alias = {})` / `update_from(const db_query& \| const pg_query&, alias)`：`UPDATE ... FROM`；
  - `delete_using(table, alias = {})` / `delete_using(const db_query& \| const pg_query&, alias)`：`DELETE ... USING`；
  - `db_statement compile(db_parameter_mode mode = db_parameter_mode::bound) const`：固定编译至 `db_driver::postgresql`。

#### 4.6.5 `pg_procedure`、`pg_timescale` 与 `pg_schema`

- **`class pg_procedure final`**：结构化 PL/pgSQL 构建器（不可拷贝、可移动构造）。提供 `declare_variable` / `declare_row` / `declare_record`、`assign`、`select_into`（接受 `db_query` 或 `pg_query`）、`execute`、`perform`、`apply(const pg_schema&)`、`begin_if` / `else_if` / `otherwise` / `end_if`、`begin_block` / `catch_sql_state` / `end_block`、`begin_for_query` / `begin_foreach` / `end_loop`、`execute_dynamic`、`lock_table`、`return_value`、`raise_exception` 与 `body()`。
- **`class pg_timescale final`**：由 `pg_schema::timescale() &` 构造的 TimescaleDB 视图（右值 `pg_schema&&` 均 `= delete`）。提供 `create_hypertable`、`set_chunk_time_interval`、`set_compression`、`add_compression_policy` / `remove_compression_policy`、`add_retention_policy` / `remove_retention_policy`。
- **`class pg_schema final : public db_schema_clauses<pg_schema>`**：PostgreSQL DDL 批次构建器（默认构造即绑定 `db_driver::postgresql`，继承 `db_schema_clauses<pg_schema>` 共享全部可移植 DDL，`schema() const&` 访问底层 `db_schema`，`compile(id)` 生成 `std::vector<db_migration>`）。在可移植 DDL 与 `pg_*` 重载之外，提供：
  - `drop_schema` / `drop_table` / `drop_column` / `drop_constraint` / `drop_view` 的 `pg_drop_behavior`（`restrict` / `cascade`）；
  - `alter_column_type`（`USING`）、`set_column_nullable`、`validate_constraint`、`drop_index(name, concurrently, if_exists)`；
  - `create_enum` / `add_enum_value` / `drop_enum`、`create_extension`；
  - `create_materialized_view` / `drop_materialized_view`；
  - `perform`、`run(const pg_procedure&)`、`create_trigger_function` / `drop_trigger_function`、`create_trigger` / `drop_trigger`、`create_function`（原始正文 / `pg_procedure` / `db_query` / `pg_query`）与 `drop_function`；
  - `lock_table`、`set_table_options`、`set_database_option`。

<a id="api-db-config-h"></a>

### 4.7 `"ruvia/db_config.h"` —— 数据库与查询缓存配置叶子头

源码：[../ruvia-db/include/ruvia/db_config.h](../ruvia-db/include/ruvia/db_config.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（[`"ruvia/db_executor.h"`](#api-db-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器）。

**枚举**

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class db_driver : std::uint8_t` | `unspecified`, `mariadb`, `postgresql` | 驱动 / SQL 方言；`unspecified` 用于“按占位符推断”与未指定配置 |
| `enum class db_transaction_isolation : std::uint8_t` | `default_`, `read_uncommitted`, `read_committed`, `repeatable_read`, `serializable` | 事务隔离级别；`default_` 沿用服务端默认 |
| `enum class db_transaction_access_mode : std::uint8_t` | `default_`, `read_write`, `read_only` | 事务读写模式 |

**`struct db_transaction_options final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `isolation_` | `db_transaction_isolation` | `db_transaction_isolation::default_` | 隔离级别 |
| `access_mode_` | `db_transaction_access_mode` | `db_transaction_access_mode::default_` | 读写模式 |

**`struct db_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `driver_` | `db_driver` | `db_driver::unspecified` | 必须选定 `mariadb` 或 `postgresql` |
| `host_` | `std::string` | `"127.0.0.1"` | 主机名或不带方括号的地址；端口放在 `port_` |
| `port_` | `std::optional<port_number>` | `{}` | 缺省取驱动标准端口 3306 / 5432；显式值先检查再窄化且必须非零。无 `tcp_` 策略（驱动库自行建 socket）。`port_number` 见 [`ip_address.h`](ruvia-http.md#api-ip-address-h) |
| `username_` | `std::string` | 空 | 登录用户 |
| `password_` | `std::string` | 空 | 登录密码 |
| `tls_` | `client_tls_config` | `{}` | 出站 TLS 配置，见 [`client_transport_config.h`](ruvia-web.md#api-client-transport-config-h) |
| `database_` | `std::string` | 空 | 数据库名 |
| `pool_size_per_worker_` | `std::size_t` | `1` | 启动时打开；必须为正 |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 建连期限；`std::nullopt` 关闭。整数 chrono 输入向上取整为毫秒并在窄化前饱和（以下各超时同）。`timeout_duration` 见 [`timeout_duration.h`](ruvia-core.md#api-timeout-duration-h) |
| `read_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可读等待上限（毫秒精度，含独占事务与流），两种驱动均适用 |
| `write_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可写等待上限 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 单条语句期限 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 等待池中空闲连接的期限 |
| `transaction_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(60)` | 单次连接租约（事务 / 流）的整体截止期，语义见 [4.2.1](#api-db-executor-h)；`db_migrator` 对事务型迁移同样适用 |

**`struct db_cache_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `duration_` | `std::chrono::milliseconds` | `1000` | 默认缓存时长 |
| `always_enabled_` | `bool` | `false` | `true` 时所有可缓存查询默认走缓存 |
| `ignore_errors_` | `bool` | `false` | 缓存读写错误是否被忽略（取消/关闭与分配失败始终传播） |
| `key_prefix_` | `std::string` | `"ruvia:query-result-cache"` | 键前缀；多个数据库共用同一底层存储时应区分 |

**`struct db_query_cache_registration final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `redis_alias_` | `std::string` | `"default"` | 应用启动时解析为同一 Worker 上已注册的 Redis 别名；当设置 `store_` 时忽略 |
| `policy_` | `db_cache_config` | `{}` | 缓存策略 |
| `store_` | `std::shared_ptr<db_query_cache_store>` | `{}` | 可选自定义缓存存储（[`"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)）；非空时忽略 `redis_alias_` |

**`struct db_cache_options final`**（单条查询缓存设置）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `id_` | `borrowed_text` | `{}` | 空时按 SQL 与参数派生键；非空时按 id 存储，`remove(id)` 可整体失效。`borrowed_text` 见 [`borrowed_text.h`](ruvia-http.md#api-borrowed-text-h) |
| `duration_` | `std::optional<std::chrono::milliseconds>` | `{}` | 空取 `db_cache_config::duration_`；必须为正 |
| `enabled_` | `bool` | `true` | `false` 使本查询退出缓存，即使 `always_enabled_` |

**`struct db_registration_config final`**（传给 `ruvia::use_db(app, config)`）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | 连接池别名 |
| `config_` | `db_config` | `{}` | 连接池与驱动配置 |
| `query_cache_` | `std::optional<db_query_cache_registration>` | `{}` | 查询结果缓存注册；未启用 Redis 时，开启此项必须设置自定义 `store_` |

<a id="api-db-query-cache-store-h"></a>

### 4.8 `"ruvia/db_query_cache_store.h"` —— 可插拔数据库查询缓存存储

源码：[../ruvia-db/include/ruvia/db_query_cache_store.h](../ruvia-db/include/ruvia/db_query_cache_store.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`（[`"ruvia/db_executor.h"`](#api-db-executor-h) 仍包含本头）；`make_redis_query_cache_store` 另需 `RUVIA_ENABLE_REDIS`。

`class db_query_cache_store`：数据库查询结果缓存的可插拔存储抽象基类（不可拷贝、不可移动）。所有虚操作按值接收拥有型键/值参数，以便派生类直接实现为惰性协程而不悬垂视图。致命取消/关闭错误（`backend_error_code::cancelled` / `closing`、`std::errc::operation_canceled`）与分配失败始终传播；其余存储错误遵循 `db_cache_config::ignore_errors_`。

| 声明 | 说明 |
| --- | --- |
| `virtual ~db_query_cache_store() = default` | 虚析构（拷贝/移动构造与赋值均 `= delete`） |
| `virtual task<std::optional<std::string>> get(std::string key, operation_options options) = 0` | 读取 `key` 对应的原始缓存字节；未命中返回 `std::nullopt` |
| `virtual task<void> set(std::string key, std::string value, std::chrono::milliseconds ttl, operation_options options) = 0` | 按正 `ttl` 写入原始缓存字节；查询结果的剩余寿命为正时向上取整至毫秒 |
| `virtual task<void> remove(std::vector<std::string> keys, operation_options options) = 0` | 删除给定的非空精确键集合 |
| `virtual task<void> clear_prefix(std::string prefix, operation_options options) = 0` | 删除所有以 `prefix` 开头的缓存条目 |
| `virtual bool accepts_entry_size(std::size_t encoded_bytes) const noexcept` | 默认返回 `true`；判断存储能否安全写入并读回 `encoded_bytes` 字节条目，返回 `false` 时跳过写入但不使查询失败 |
| `std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis)` | 仅 `RUVIA_ENABLE_REDIS`：创建内置 Redis 查询缓存存储，借用所属 Worker 上的 `redis` |

---

<a id="db-orm"></a>

## 5. 关系型 ORM

以宏（或等价的 CRTP 宿主基类）声明 SQL 实体、列、关系与投影，用 `Entity::column<"name">()` 构造类型安全的条件、排序与赋值，再经 `db_repository<entity_type>` 与读写 Builder 执行。本章三个头均仅在 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 开启时安装可用（`ruvia::db` 随之 PUBLIC 定义 `RUVIA_ENABLE_DATABASE`）。连接、执行器、事务与 `db_statement_runner` 见 [`"ruvia/db_executor.h"`](#api-db-executor-h)，表达式与 SQL AST 见 [`"ruvia/db_query.h"`](#api-db-query-h)，DDL 生成见 [`"ruvia/db_schema.h"`](#api-db-schema-h)。

示例：[../examples/orm.cpp](../examples/orm.cpp)、[../examples/orm_columns.cpp](../examples/orm_columns.cpp)、[../examples/orm_relations.cpp](../examples/orm_relations.cpp)。

<a id="api-db-entity-h"></a>

### 5.1 `"ruvia/db_entity.h"` —— 实体、列、关系、投影与字段引用

源码：[../ruvia-db/include/ruvia/db_entity.h](../ruvia-db/include/ruvia/db_entity.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 5.1.1 定位要点

- **声明即约束**：列选项的非法组合不构成合法 `db_column` 类型，在声明处编译失败；实体成员名（列与关系）必须唯一。
- **映射值必须拥有数据**：列类型受 [`db_mapped_value`](#api-db-executor-h) 约束：原生整数/浮点、`bool`、`std::string`、`ruvia::string`、`ruvia::bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM` 及其一维 `std::vector`；数组元素可为 `std::optional<T>` 表示元素 `NULL`。`std::string_view`、`byte_view`、引用、嵌套数组在编译期被拒绝。
- **可空列不用 optional**：顶层列类型写值类型，在 `db_column_options` 中设 `.nullable_ = true`，以 `set_null<"x">()` / `is_null<"x">()` 表示 SQL `NULL`；顶层 `std::optional` 由 `static_assert` 拒绝。
- **三态字段**：每列处于 unset / null / value 之一。unset 列在 `INSERT` 时写 `DEFAULT`、在 `UPDATE(entity)` 时不写；`get` 只读 value 态。
- **只移不拷与显式克隆**：实体与投影禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`；集合结果为 [`entity_rows<E>`](#api-entity-storage-h)。
- **关系惰性校验**：关系目标元数据只在被消费（关系预加载、Schema 生成）时检查，因此相互引用与自引用实体可以先前置声明 `struct x;` 再定义。
- **字段引用即表达式**：`column<"x">()` 可隐式转换为 `db_expr`，并直接提供针对 `db_expr`、另一 `db_field_reference` 与 `db_parameter` 绑定值的 `==` / `!=` / `<` / `<=` / `>` / `>=` 比较重载，与 `&&` / `||` / `!` 直接组合。

#### 5.1.2 使用指引

```cpp
#include "ruvia/db_repository.h"

struct employee;

RUVIA_DB_ENTITY(department, "departments",
    RUVIA_DB_COLUMN(id, std::int64_t, ruvia::db_column_options{.primary_key_ = true}),
    RUVIA_DB_COLUMN(name, std::string),
    RUVIA_DB_ONE_TO_MANY(employees, employee, department))

RUVIA_DB_ENTITY(employee, "employees",
    RUVIA_DB_COLUMN(id, std::int64_t, ruvia::db_column_options{.primary_key_ = true, .identity_ = true}),
    RUVIA_DB_COLUMN(department_id, std::int64_t),
    RUVIA_DB_COLUMN(name, std::string),
    RUVIA_DB_COLUMN(notes, std::string, ruvia::db_column_options{.nullable_ = true}),
    RUVIA_DB_COLUMN(tags, std::vector<std::string>),
    RUVIA_DB_COLUMN(revision, std::int32_t, ruvia::db_column_options{.version_ = true, .default_expression_ = ruvia::fixed_string{"1"}}),
    RUVIA_DB_MANY_TO_ONE(department, department, RUVIA_DB_JOIN_COLUMN(department_id, id)))

RUVIA_DB_PROJECTION(employee_summary,
    RUVIA_DB_COLUMN(id, std::int64_t),
    RUVIA_DB_COLUMN(label, std::string))

employee e;
e.set<"department_id">(1).set<"name">("Ada").set_null<"notes">();

auto where = employee::column<"department_id">() == 1
    && employee::column<"name">().like("A%")
    && employee::column<"tags">().array_contains({"oncall"});
auto bump = employee::column<"revision">() += 1;      // db_assignment，不修改任何对象
auto order = employee::column<"id">().desc(ruvia::db_nulls_order::last);
```

- **宏参数**：列名、关系名、`RUVIA_DB_JOIN_COLUMN` 的两列名与 `RUVIA_DB_ONE_TO_MANY` / `RUVIA_DB_INVERSE` 的反向关系名都写裸标识符（宏内 `#` 字符串化）；表名（`RUVIA_DB_ENTITY`、`RUVIA_DB_JOIN_TABLE`）写字符串字面量，可带 schema 前缀（如 `"app.users"`）。
- **宏结尾**：`RUVIA_DB_ENTITY` / `RUVIA_DB_PROJECTION` 展开已含 `};`，调用后不再加分号。
- **无宏声明**：宏只展开为宿主基类派生，可直接手写等价声明，所得类型同样满足 `db_entity` / `db_projection` 并用于 `db_repository`、`decode_db_rows` 与 Schema 生成，例如 `struct employee_summary final : ruvia::db_projection_base<employee_summary, ruvia::db_column<"id", std::int64_t>, ruvia::db_column<"label", std::string>> {};`（见 [5.1.9](#api-db-entity-h)）。
- **关系方向**：
  - 多对一（拥有方）：`RUVIA_DB_MANY_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(local_fk, target_pk), ...)`，可列多个连接列构成复合外键。
  - 一对多（反向方）：`RUVIA_DB_ONE_TO_MANY(field, Target, inverse_field)`，`inverse_field` 必须是 `Target` 上指回本实体的拥有方多对一关系。
  - 一对一：拥有方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(...)...)`（或一个 `RUVIA_DB_JOIN_COLUMNS(...)`）；反向方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_INVERSE(owner_field))`，`owner_field` 须为拥有方一对一。
  - 多对多：拥有方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_JOIN_TABLE("join_table", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(owner_fk, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(target_fk, id))))`；反向方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_INVERSE(owner_field))`。
- **关系值访问与构造**：关系成员既可由预加载（[#api-db-repository-h](#api-db-repository-h) 的 `relations_` / `*_join_and_select`）填充，也可在内存组装或测试中经 `emplace_relation<"rel">()`（to-one）、`set_relation_null<"rel">()`（to-one 置 null）与 `ensure_relation_collection<"rel">()`（集合）直接构造，并经 `relation<"rel">()` 可变访问已加载关系；`get<"rel">()` 对 to-one 返回只读目标实体引用，对集合返回 `const entity_rows<Target>&`，未加载时抛 `std::logic_error("database entity relation is not loaded")`；to-one 外连接无匹配时状态为 null。`set<"rel">()` 编译失败。
- **数值输入**：`set<"x">()` 先检查整数范围与有限浮点溢出，超界抛 `std::out_of_range` 并保留原值与 unset/null 状态；数组与 optional 元素递归同一规则，部分失败不发布新数组。整数列不隐式接受浮点（含数组元素）。此检查不拦截经显式转换自行完成的赋值。
- **生命周期列**：每个实体至多一个 `create_date_`、`update_date_`、`delete_date_`、`version_` 列。`create_date_` 只选择 Schema 默认值；`update_date_` 写 `now()`、`version_` 加 1 由 Repository 生成的 `UPDATE` 与冲突更新统一盖章（同语句显式赋值该列时以显式值为准）；`delete_date_` 启用软删除过滤与 `soft_delete` / `restore`，且自动视为可空。
- **计算列与只读列**：`.generated_type_ != none`（计算列）与 `.read_only_` 列不进入 ORM 生成的 `INSERT` / `UPDATE`，字段引用上的 `set` / `increment` 等写入成员对它们编译失败；计算列值经 `RETURNING`（如 `save()`）回填。`.identity_`（自增标识）列仍可写：unset 时 `INSERT` 不写该列，由数据库生成。

#### 5.1.3 枚举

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

#### 5.1.4 列选项与列描述符

**`template <typename enum_name_type = fixed_string<1>, typename default_expression_type = fixed_string<1>> struct db_column_options final`**

可在模板实参中直接写聚合初始化（类模板实参推导决定两个 `fixed_string` 长度）；`constexpr bool operator==(const db_column_options&) const = default`。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `data_type_` | [`db_data_type`](#api-db-query-h) | `db_data_type::inferred` | 显式 SQL 类型；`inferred` 时按 C++ 类型推断（见下表） |
| `primary_key_` | `bool` | `false` | 主键成员；不能 `nullable_`，不能是 `delete_date_` |
| `identity_` | `bool` | `false` | 数据库自增标识；要求非数组整数列且非空；与计算列、`read_only_` 互斥 |
| `generated_type_` | `db_generated_type` | `db_generated_type::none` | 计算列类型；非 `none` 时不可写 |
| `nullable_` | `bool` | `false` | 允许 SQL `NULL`，启用 `set_null` |
| `read_only_` | `bool` | `false` | 只读列，不参与写入；不能与 `identity_` 或计算列同用 |
| `create_date_` | `bool` | `false` | 创建时间列（仅选择 Schema 默认值） |
| `update_date_` | `bool` | `false` | 更新时间列，ORM 更新时写 `now()`；须可写 |
| `delete_date_` | `bool` | `false` | 软删除列；自动规范化为 `nullable_ = true`；须可写 |
| `version_` | `bool` | `false` | 乐观版本列，ORM 更新时加 1；要求非空整数列且可写 |
| `length_` | `std::size_t` | `0` | 类型长度（`varchar(n)` 等） |
| `precision_` | `unsigned` | `0` | 数值精度 |
| `scale_` | `unsigned` | `0` | 数值小数位 |
| `enum_name_` | `enum_name_type` | `""` | 数据库枚举类型名；仅可与 `data_type_` 为 `inferred` 或 `array` 同用 |
| `default_expression_` | `default_expression_type` | `""` | Schema 默认值表达式文本 |

**组合规则**（违反即 `db_column` 约束不满足）：`identity_` 与计算列互斥；`read_only_` 不与 `identity_` / 计算列同用；`enum_name_` 只配 `inferred` / `array`；`identity_`、`version_` 要求非空整数；主键非空且非 `delete_date_`；每列至多一个生命周期角色；`update_date_` / `delete_date_` / `version_` 列必须可写。

**`template <fixed_string field_name, db_mapped_value t_type, db_column_options options_type = db_column_options{}> requires(/*选项组合合法*/) struct db_column final`**

| 成员 | 说明 |
| --- | --- |
| `static constexpr auto name` | `field_name` |
| `using value_type` | `t_type`（不能是 `std::optional`） |
| `static constexpr auto options` | 规范化后的选项（`delete_date_` 时 `nullable_ = true`） |
| `static constexpr db_data_type data_type` | `options_type.data_type_` 非 `inferred` 时取之，否则按类型推断 |
| `static consteval auto normalize_options(auto opts) noexcept` | 上述规范化函数 |

推断映射：`bool` → `boolean`；`std::int8_t` / `std::uint8_t` / `std::int16_t` → `small_int`；`std::uint16_t` / `std::int32_t` → `integer`；`std::uint32_t` / `std::int64_t` → `big_int`；`std::uint64_t` / `decimal` → `numeric`；`float` → `real`；`double` → `double_`；`std::string` / `ruvia::string` / `RUVIA_ENUM` → `text`；`ruvia::bytes` → `bytea`；`uuid` → `uuid`；`civil_date` → `date`；`utc_seconds` / `utc_milliseconds` / `utc_microseconds` → `timestamp_tz`；`std::vector<T>` → `array`；其他类型保持 `inferred`。

**类型特征**

| 声明 | 说明 |
| --- | --- |
| `template <typename t_type> struct is_db_column` | `db_column<...>` 特化为 `std::true_type`，否则 `std::false_type` |
| `template <typename t_type> struct is_db_relation` | `db_many_to_one`、`db_one_to_one`、`db_one_to_many`、`db_many_to_many` 特化为 `std::true_type`，否则 `std::false_type` |

#### 5.1.5 关系描述符

| 类型 | 成员 | 说明 |
| --- | --- | --- |
| `template <fixed_string local_name, fixed_string referenced_name> struct db_join_column final` | `static constexpr auto local`、`static constexpr auto referenced` | 一对连接列：本侧列名 → 被引用列名 |
| `template <typename... j_type> struct db_join_columns final` | `using tuple_type = std::tuple<j_type...>` | 连接列组 |
| `template <fixed_string field_name> struct db_inverse final` | `static constexpr auto name` | 反向端标记，指向对方拥有方关系名 |
| `template <fixed_string table, typename owner, typename inverse_type> struct db_join_table final` | `static constexpr auto name`；`using owner_columns_type = typename owner::tuple_type`；`using inverse_columns_type = typename inverse_type::tuple_type` | 多对多中间表；`owner` / `inverse_type` 为 `db_join_columns<...>`，`db_join_column::local` 为中间表列、`referenced` 为对应实体列 |
| `template <fixed_string field_name, typename target_type, typename... js_type> struct db_many_to_one final` | `name`；`using target_entity_type = target_type`；`using join_columns_type = std::tuple<js_type...>`；`kind = db_relation_kind::many_to_one`；`is_collection = false`；`is_owning = true`；`inverse_name = fixed_string{""}` | 多对一（总是拥有方） |
| `template <fixed_string field_name, typename target_type, typename... mapping_type> struct db_one_to_one final` | `name`；`target_entity_type`；`kind = one_to_one`；`is_collection = false`；`is_owning`：除“仅一个 `db_inverse`”外为 `true`；`join_columns_type`：单个含 `tuple_type` 的实参取其元组，否则 `std::tuple<mapping_type...>`；`inverse_name`：首个 `db_inverse` 的名字或 `""` | 一对一 |
| `template <fixed_string field_name, typename target_type, fixed_string inverse> struct db_one_to_many final` | `name`；`target_entity_type`；`kind = one_to_many`；`is_collection = true`；`is_owning = false`；`inverse_name = inverse`；`join_columns_type = std::tuple<>` | 一对多（总是反向方） |
| `template <fixed_string field_name, typename target_type, typename mapping_type> struct db_many_to_many final` | `name`；`target_entity_type`；`using join_table_type = mapping_type`；`kind = many_to_many`；`is_collection = true`；`is_owning`：`mapping_type` 为 `db_join_table` 时 `true`；`inverse_name`：`mapping_type` 为 `db_inverse` 时取其名，否则 `""`；`join_columns_type = std::tuple<>` | 多对多 |

**消费时校验**（预加载或 Schema 使用该关系时以 `static_assert` 报错）：
- 一对多的反向关系必须是目标实体上指回源实体的拥有方多对一；反向一对一须指向拥有方一对一；反向多对多须指向带 `db_join_table` 的拥有方多对多，且目标实体为源实体。
- 直接关系的连接列非空，本侧与被引用列名各自不重复，且分别是源、目标实体的列。
- 中间表两侧列组均非空、各自唯一、两组间中间表列名互不相同，被引用列分别存在于源与目标实体。
- 关系预加载要求根实体及路径上每个目标实体都声明主键，否则抛 `std::invalid_argument`。

#### 5.1.6 概念

| 声明 | 满足条件 |
| --- | --- |
| `template <typename entity> concept db_entity` | 有 `columns_type`、`relations_type`、`db_entity_type`（等于自身），`columns_type` 全为 `db_column`，`entity::table_name()` 可转为 `std::string_view`；即 `db_entity_base` 的派生宿主（含 `RUVIA_DB_ENTITY`） |
| `template <typename projection> concept db_projection` | 有 `columns_type`、`db_projection_type`（等于自身），`columns_type` 全为 `db_column`；即 `db_projection_base` 的派生宿主（含 `RUVIA_DB_PROJECTION`） |

#### 5.1.7 `template <typename e_type, fixed_string field_name> class db_field_reference final`

类型安全列引用，通常由 `Entity::column<"name">(alias)` 取得。`static_assert`：`e_type` 满足 `db_entity`，`field_name` 是其列。下文“可写”指列非计算列、非 `read_only_`（`identity_` 自增列仍可写）；“数值”指非数组的 `small_int` / `integer` / `big_int` / `numeric` / `real` / `double_` 列。

**构造、标识与表达式**

| 声明 | 说明 |
| --- | --- |
| `constexpr db_field_reference(borrowed_text alias = {}) noexcept` | 可选表别名（借用文本）；空别名时按实体表名限定 |
| `constexpr db_field_reference(const db_field_reference&) noexcept = default` | 拷贝构造（引用只含借用别名，复制廉价） |
| `constexpr db_field_reference(db_field_reference&&) noexcept = default` | 移动构造 |
| `constexpr db_field_reference& operator=(const db_field_reference&) noexcept = default` | 拷贝赋值（改变的是引用对象本身，不生成 `db_assignment`） |
| `constexpr db_field_reference& operator=(db_field_reference&&) noexcept = default` | 移动赋值 |
| `static constexpr std::string_view name() noexcept` | 列名 |
| `static constexpr std::string_view table_name() noexcept` | 实体表名 |
| `constexpr std::string_view alias() const noexcept` | 当前别名 |
| `constexpr db_field_reference with_alias(borrowed_text alias) const noexcept` | 同一列换别名 |
| `db_expr to_expr() const` | 转为列表达式 |
| `operator db_expr() const` | 隐式转换；算术、位运算等运算符由 [`db_expr`](#api-db-query-h) 提供 |
| `operator==` / `operator!=` / `operator<` / `operator<=` / `operator>` / `operator>=` | 直接接受 `const db_expr&`、另一 `db_field_reference<other_entity, other_field>` 或 `detail::db_parameter` 绑定值并返回 `db_predicate` |
| `db_expr excluded() const noexcept` | 冲突更新中的 `EXCLUDED.col`（MariaDB 编译为 `VALUES(col)`） |
| `db_order_term asc(db_nulls_order nulls = db_nulls_order::default_) const` | 升序排序项 |
| `db_order_term desc(db_nulls_order nulls = db_nulls_order::default_) const` | 降序排序项 |

**谓词**（返回 `db_predicate`；`detail::db_parameter` 指可构造为 `db_value` 的值或拥有型字符串，见 [#api-db-executor-h](#api-db-executor-h)）

| 声明 | 说明 |
| --- | --- |
| `template <db_parameter v_type> db_predicate is_distinct_from(v_type&& value) const` | `IS DISTINCT FROM` 值 |
| `template <db_parameter v_type> db_predicate is_not_distinct_from(v_type&& value) const` | `IS NOT DISTINCT FROM` 值 |
| `db_predicate is_distinct_from(const db_expr& rhs) const` | 与表达式比较 |
| `db_predicate is_not_distinct_from(const db_expr& rhs) const` | 与表达式比较 |
| `db_predicate like(std::string_view pattern) const` | `LIKE` |
| `db_predicate not_like(std::string_view pattern) const` | `NOT LIKE` |
| `db_predicate ilike(std::string_view pattern) const` | 大小写不敏感 `LIKE` |
| `db_predicate not_ilike(std::string_view pattern) const` | 大小写不敏感 `NOT LIKE` |
| `db_predicate regex(std::string_view pattern) const` | 正则匹配 |
| `db_predicate iregex(std::string_view pattern) const` | 大小写不敏感正则匹配 |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate between(lower_type&& lower, upper_type&& upper) const` | `BETWEEN` |
| `template <db_parameter lower_type, db_parameter upper_type> db_predicate not_between(lower_type&& lower, upper_type&& upper) const` | `NOT BETWEEN` |
| `db_predicate is_null() const` | `IS NULL` |
| `db_predicate is_not_null() const` | `IS NOT NULL` |
| `db_predicate is_true() const` | `IS TRUE` |
| `db_predicate is_false() const` | `IS FALSE` |
| `db_predicate is_not_true() const` | `IS NOT TRUE` |
| `db_predicate is_not_false() const` | `IS NOT FALSE` |
| `template <typename t_type> db_predicate in(std::span<const t_type> values) const` | `IN (值列表)` |
| `template <typename t_type> db_predicate in(std::initializer_list<t_type> values) const` | 花括号列表 |
| `template <typename t_type> db_predicate not_in(std::span<const t_type> values) const` | `NOT IN` |
| `template <typename t_type> db_predicate not_in(std::initializer_list<t_type> values) const` | 花括号列表 |
| `db_predicate in(const db_query& subquery) const` | `IN (子查询)`（构造时复制） |
| `db_predicate not_in(const db_query& subquery) const` | `NOT IN (子查询)`（构造时复制） |
| `template <typename subquery_type> requires { s.query() } -> const db_query& db_predicate in(const subquery_type& subquery) const` | 接受有 `query()` 的源（如读 Builder 的借用视图） |
| `template <typename subquery_type> requires { s.query() } -> const db_query& db_predicate not_in(const subquery_type& subquery) const` | 同上，`NOT IN` |
| `template <typename t_type> db_predicate array_contains(std::span<const t_type> values) const` | PostgreSQL `@>`；仅数组列（否则 `static_assert`），数组类型取列元素类型与长度/精度 |
| `template <typename t_type> db_predicate array_contains(std::initializer_list<t_type> values) const` | 花括号列表，同上 |
| `template <typename t_type> db_predicate array_contained_by(std::span<const t_type> values) const` | `<@` |
| `template <typename t_type> db_predicate array_contained_by(std::initializer_list<t_type> values) const` | 花括号列表，`<@` |
| `template <typename t_type> db_predicate array_overlap(std::span<const t_type> values) const` | `&&` |
| `template <typename t_type> db_predicate array_overlap(std::initializer_list<t_type> values) const` | 花括号列表，`&&` |
| `db_predicate json_contains(std::string_view json_text) const` | `@> json_text::jsonb` |
| `db_predicate json_contained_by(std::string_view json_text) const` | `<@ json_text::jsonb` |
| `db_predicate json_has_key(std::string_view key) const` | `? key` |
| `db_predicate json_has_any_key(argument_list<std::string_view> keys) const` | `?|` |
| `db_predicate json_has_all_keys(argument_list<std::string_view> keys) const` | `?&` |
| `db_predicate json_text_equals(std::string_view key, std::string_view value) const` | `col ->> key = value` |
| `db_predicate json_path_text_equals(argument_list<std::string_view> path, std::string_view value) const` | `col #>> path = value` |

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
| `template <db_parameter v_type> db_assignment operator=(v_type&& value) const` | 同上 | 等价 `set(value)` |
| `db_assignment set(const db_expr& value) const` | 可写 | `col = expr`；空表达式抛 `std::invalid_argument` |
| `db_assignment operator=(const db_expr& value) const` | 可写 | 等价 `set(expr)` |
| `db_assignment set_null() const` | 可写且可空 | `col = NULL` |
| `db_assignment set_null_if_empty(std::string_view value) const` | 可写且可空 | `col = NULLIF(value, '')`，并按列的 `enum_name_` 或显式数据类型（长度、精度、小数位）转换 |
| `db_assignment set_default() const` | 可写 | `col = DEFAULT` |
| `db_assignment set_now() const` | 可写 | `col = now()` |
| `db_assignment set_excluded() const` | 可写 | `col = EXCLUDED.col` |
| `template <typename number_type = std::int64_t> db_assignment increment(number_type value = number_type{1}) const` | 可写、数值列；`number_type` 为整数或浮点且非 `bool` | `col = col + value` |
| `template <typename number_type> db_assignment operator+=(number_type value) const` | 同上 | 等价 `increment(value)` |
| `template <typename number_type = std::int64_t> db_assignment decrement(number_type value = number_type{1}) const` | 同上 | `col = col - value` |
| `template <typename number_type> db_assignment operator-=(number_type value) const` | 同上 | 等价 `decrement(value)` |

#### 5.1.8 声明宏

| 宏 | 展开 | 约束 |
| --- | --- | --- |
| `RUVIA_DB_COLUMN(name, value_type, ...)` | `::ruvia::db_column<fixed_string{"name"}, value_type [, options]>` | 可选第三参数为 `db_column_options{...}` |
| `RUVIA_DB_JOIN_COLUMN(local, referenced)` | `::ruvia::db_join_column<"local", "referenced">` | 两参数为裸标识符 |
| `RUVIA_DB_JOIN_COLUMNS(...)` | `::ruvia::db_join_columns<__VA_ARGS__>` | 实参为 `RUVIA_DB_JOIN_COLUMN` |
| `RUVIA_DB_INVERSE(name)` | `::ruvia::db_inverse<"name">` | 反向端标记 |
| `RUVIA_DB_JOIN_TABLE(table, owner_columns_type, inverse_columns_type)` | `::ruvia::db_join_table<fixed_string{table}, owner, inverse>` | `table` 为字符串字面量；两列组为 `RUVIA_DB_JOIN_COLUMNS` |
| `RUVIA_DB_MANY_TO_ONE(name, target, ...)` | `::ruvia::db_many_to_one<"name", target, __VA_ARGS__>` | 至少一个 `RUVIA_DB_JOIN_COLUMN` |
| `RUVIA_DB_ONE_TO_ONE(name, target, ...)` | `::ruvia::db_one_to_one<"name", target, __VA_ARGS__>` | 拥有方传连接列（或一个 `RUVIA_DB_JOIN_COLUMNS`），反向方传一个 `RUVIA_DB_INVERSE` |
| `RUVIA_DB_ONE_TO_MANY(name, target, inverse)` | `::ruvia::db_one_to_many<"name", target, "inverse">` | `inverse` 为裸标识符 |
| `RUVIA_DB_MANY_TO_MANY(name, target, mapping_type)` | `::ruvia::db_many_to_many<"name", target, mapping_type>` | `mapping_type` 为 `RUVIA_DB_JOIN_TABLE(...)` 或 `RUVIA_DB_INVERSE(...)` |
| `RUVIA_DB_ENTITY(name, table, ...)` | `struct name final : ::ruvia::db_entity_base<name, fixed_string{table}, __VA_ARGS__> {};` | `table` 为字符串字面量；成员为列与关系描述符 |
| `RUVIA_DB_PROJECTION(name, ...)` | `struct name final : ::ruvia::db_projection_base<name, __VA_ARGS__> {};` | 成员只能是 `db_column` |

#### 5.1.9 实体存储与宿主基类

**`template <fixed_string table, typename... members_type> class db_entity_storage final`** —— SQL 实体的拥有型存储：列值（[`entity_value_storage`](#api-entity-storage-h)）加关系槽（to-one 目标或 `entity_rows<Target>`，各自处于未加载 / null / 已加载）。编译期 `static_assert`：成员须为列或关系描述符；成员名唯一；`create_date_`、`update_date_`、`delete_date_`、`version_` 各至多一列。

| 成员 | 说明 |
| --- | --- |
| `using columns_type` / `using relations_type` | 列 / 关系描述符元组（声明顺序） |
| `static constexpr std::string_view table_name() noexcept` | 表名 |
| `template <fixed_string name> static consteval std::size_t column_index()` / `static consteval std::string_view column_name() noexcept` | 列位置与列名；未知列编译失败 |
| `db_entity_storage() = default` / 移动构造与移动赋值 `noexcept = default` | 所有列 unset、关系未加载；拷贝构造与拷贝赋值 `= delete` |
| `db_entity_storage clone() const` | 深拷贝全部已设置列与已加载关系子树 |
| `template <fixed_string name> const auto& get() const& RUVIA_LIFETIMEBOUND` | 列返回值引用（非 value 态抛 `std::logic_error("entity value is not set")`），关系返回目标实体或 `entity_rows<Target>`（未加载抛 `std::logic_error`）；`const&& = delete` |
| `template <fixed_string name> auto take() &&` | 移出列值并置回 unset，或移出已加载关系并复位 |
| `template <fixed_string name, typename v_type> void set(v_type&& value)` | 写列并置 value 态；关系成员 `static_assert` 失败 |
| `template <fixed_string name> void set_null() noexcept(/*同列存储*/) requires(/*可空列*/)` | 清值并置 null 态 |
| `template <fixed_string name> void reset() noexcept(/*按成员种类*/)` | 列回到 unset；关系回到未加载 |
| `template <fixed_string name> bool is_set() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 列：非 unset / null / value；关系：已加载或已置 null / 已置 null / 已加载非空 |
| `template <fixed_string name> auto& emplace_relation() & RUVIA_LIFETIMEBOUND requires(/*to-one 关系*/)` | 原位构造目标实体并置为已加载，返回可变 `Target&`（`&& = delete`） |
| `template <fixed_string name> auto& ensure_relation_collection() & RUVIA_LIFETIMEBOUND requires(/*集合关系*/)` | 未加载时初始化空 `entity_rows<Target>` 并置为已加载，返回可变集合（`&& = delete`） |
| `template <fixed_string name> auto& relation() & RUVIA_LIFETIMEBOUND requires(/*关系*/)` | 可变访问已加载关系：to-one 返回 `Target&`，集合返回 `entity_rows<Target>&`；未加载或已置 null 抛 `std::logic_error("database entity relation is not loaded")`（`&& = delete`） |
| `template <fixed_string name> void set_relation_null() noexcept requires(/*to-one 关系*/)` | 清空目标并置为已加载 null 态 |

**`template <typename derived_type, fixed_string table, typename... members_type> class db_entity_base : public entity_owner<derived_type, db_entity_storage<table, members_type...>>`** —— SQL 实体的零开销 CRTP 宿主；`struct name final : db_entity_base<name, "table", members...> {};` 即满足 `db_entity`。值接口、`clone()`、`column_index` / `column_name` 继承自 [`entity_owner`](#api-entity-storage-h)，语义同上表。

| 成员 | 说明 |
| --- | --- |
| `using db_entity_type = derived_type` | 概念标记 |
| `using relations_type` | 关系描述符元组 |
| `static constexpr std::string_view table_name() noexcept` | 表名 |
| `template <fixed_string field_name> static constexpr db_field_reference<derived_type, field_name> column(borrowed_text alias = {}) noexcept` | 字段引用 |
| `template <fixed_string relation_name> auto& emplace_relation() & RUVIA_LIFETIMEBOUND` | 转发存储 `emplace_relation`（`&& = delete`） |
| `template <fixed_string relation_name> auto& ensure_relation_collection() & RUVIA_LIFETIMEBOUND` | 转发存储 `ensure_relation_collection`（`&& = delete`） |
| `template <fixed_string relation_name> auto& relation() & RUVIA_LIFETIMEBOUND` | 转发存储 `relation`（`&& = delete`） |
| `template <fixed_string relation_name> derived_type& set_relation_null() & noexcept RUVIA_LIFETIMEBOUND` | 转发存储 `set_relation_null`，返回 `*this`（`&& = delete`） |

**`template <typename derived_type, typename... columns> class db_projection_base : public entity_owner<derived_type, entity_value_storage<columns...>>`** —— SQL 投影的零开销 CRTP 宿主；成员只能是 `db_column`（`static_assert`）。唯一新增成员 `using db_projection_type = derived_type`（概念标记）；无表名、无关系、无 `column<>()`，其余成员继承自 [`entity_owner`](#api-entity-storage-h)。

<a id="api-db-entity-codec-h"></a>

### 5.2 `"ruvia/db_entity_codec.h"` —— 独立字段与行映射

源码：[../ruvia-db/include/ruvia/db_entity_codec.h](../ruvia-db/include/ruvia/db_entity_codec.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 5.2.1 定位要点

- **不依赖 Repository**：把直接查询或流式查询得到的 `db_field` / `db_row` / `db_rows`（[#api-db-executor-h](#api-db-executor-h)）映射为拥有型值、实体或投影。
- **结果完全拥有**：文本与数组元素逐个复制，解码结果可脱离原 `db_rows` 存活。
- **形状规则**：映射类型声明的每一列都必需且在结果中唯一；结果中多余的列忽略；需要子集时声明 `RUVIA_DB_PROJECTION`。结果列名恰好按声明顺序排列时直接按位置映射。
- **错误**：缺列 `conversion_error::missing_column`；需要映射的列重名 `invalid_format`；非空列遇 `NULL` `unexpected_null`；数值越界 `out_of_range`；语法错误 `invalid_format`（[#api-entity-storage-h](#api-entity-storage-h)）。
- **PostgreSQL 数组**：接受一维数组文本及可选的 `[upper]=` 或 `[lower:upper]=` 前缀；保留元素顺序、丢弃下界。边界允许正负号，声明的长度先受实际文本长度约束再预留容量。忽略 `=` 和元素周围的语法空白，保留引号内、转义及元素内部的空白。解码 `bytea` 元素的十六进制形式时，允许在完整字节之间放置空白，不允许拆分一对十六进制数字。未引用、未转义的 `NULL`（不区分大小写）只允许映射到 `std::optional` 元素；多维或畸形文本抛 `conversion_error(invalid_format)`。

#### 5.2.2 使用指引

```cpp
auto raw = co_await db.query("SELECT id, label FROM employees");
auto rows = ruvia::decode_db_rows<employee_summary>(raw);        // entity_rows<employee_summary>
auto first_id = ruvia::decode_db_field<std::int64_t>(raw.front()[0]);  // 按位置：SELECT 的第一列

auto stream = co_await db.query_stream("SELECT id, label FROM employees");
while (auto row = co_await stream.read()) {
    auto item = ruvia::decode_db_row<employee_summary>(*row);   // 每行读取后立即解码
}
```

#### 5.2.3 函数

| 声明 | 说明 |
| --- | --- |
| `template <db_mapped_value value_type> value_type decode_db_field(const db_field& field)` | 解码单字段：标量、`std::string` / `ruvia::string`、一维数组；`value_type` 为 `std::optional<T>` 时 SQL `NULL` 得 `std::nullopt`，否则抛 `conversion_error(unexpected_null)`。SQL 空数组不是 `NULL` |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_type decode_db_row(const db_row& row)` | 映射一行为实体或投影；可空列 `NULL` 置 null 态，非空列 `NULL` 抛 `unexpected_null`；关系成员保持未加载 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(const db_rows& rows)` | 批量映射，结果集内复用列索引解析 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(db_rows&& rows)` | 右值重载：移入拥有行存储后批量映射并在返回前释放行结果 |

<a id="api-db-repository-h"></a>

### 5.3 `"ruvia/db_repository.h"` —— Repository 与读写 Builder

源码：[../ruvia-db/include/ruvia/db_repository.h](../ruvia-db/include/ruvia/db_repository.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`；查询结果缓存（`cache_` / `cache()`）支持自定义 [`db_query_cache_store`](#api-db-query-cache-store-h) 或 `RUVIA_ENABLE_REDIS` 后端，配置见 [`"ruvia/db_config.h"`](#api-db-config-h)。

#### 5.3.1 定位要点

- **单参模板与非模板执行句柄**：`db_repository<entity_type>`、`db_query_builder<entity_type>` 与 `db_write_query_builder<entity_type>` 仅以实体类型为模板参数，内部统一持有非模板的 [`db_statement_runner`](#api-db-executor-h)。既可通过 `db_executor::repository<E>() const`、`db_transaction::repository<E>() &`（`&&` 删除）、`db_transaction_operations::repository<E>() const` 取得，也可直接由 `db_statement_runner` 构造。`E` 须由 `RUVIA_DB_ENTITY` 声明（`static_assert(db_entity<E>)`）。
- **执行目标持有方式**：经 `db_statement_runner` 包装后，`db_executor` 与 `db_transaction_operations` 按值复制进 Repository 与 Builder；`db_transaction` 按指针借用，Repository / Builder 存活期间事务不得移动或销毁。
- **冷任务**：所有执行入口返回 [`task<T>`](ruvia-core.md#api-operation-scope-h)，入口在返回前完成 SQL 构建与参数复制。
- **软删除**：实体有 `delete_date_` 列时，`find*` / `count` / `exists` 与读 Builder 的执行入口自动追加 `delete_date IS NULL`；`with_deleted_` / `with_deleted()` 关闭该过滤。读 Builder 作为子查询、`exists`、`join`、`combine` 来源，或写 Builder 的 `update_from` / `delete_using` / `insert_from` 来源时同样带过滤；经 `query()` 借出的 AST 不带过滤。
- **生命周期盖章**：`update_builder()` 创建即写入 `update_date_ = now()` 与 `version_ = version_ + 1`；之后对同列 `set` 覆盖盖章。`update(...)`、`soft_delete`、`restore` 沿用此规则；`save()` 冲突分支、`upsert()` 与 `on_conflict()` 的 `DO UPDATE` 仅在至少更新一个其他列时盖章，`do_nothing_` 不盖章；直接 `db_query` 不盖章。
- **写安全**：`UPDATE` / `DELETE` 必须有非空条件，否则执行或借出视图时抛 `std::invalid_argument`。
- **借用参数**：`db_find_options` 的 `borrowed_span` 字段及其元素文本均为借用，入口同步复制；独立保存 options 时数组与文本 owner 必须存活到入口返回。
- **Builder 只可移动构造**：读写 Builder 不可拷贝、不可赋值；`query()` 只能在左值 Builder 上调用，借出的 `const db_query&` 是零拷贝视图，不延长 Builder 寿命。

#### 5.3.2 使用指引

```cpp
auto repo = ruvia::db(c).repository<employee>();

// 查询：borrowed_span 字段用具名数组
const std::array order{employee::column<"id">().asc()};
const std::array<ruvia::borrowed_text, 1> relations{"department"};
auto [page, total] = co_await repo.find_and_count({
    .where_ = employee::column<"department_id">() == 1,
    .relations_ = relations,
    .order_ = order,
    .offset_ = 0,
    .limit_ = 20,
});

// 写入
employee e;
e.set<"department_id">(1).set<"name">("Ada").set<"tags">(std::vector<std::string>{});
auto saved = co_await repo.save(e);                         // INSERT ... RETURNING，有主键时冲突更新
co_await repo.update(employee::column<"id">() == saved.get<"id">(),
    {employee::column<"name">().set("Ada L."), employee::column<"revision">().increment()});
co_await repo.upsert(e, {.skip_update_if_no_values_changed_ = true});

// 读 Builder：关系预加载 + 分页计数
auto q = repo.query_builder("e");
q.left_join_and_select("department", "d").where(employee::column<"name">().like("A%")).limit(10);
auto [rows, count] = co_await q.get_many_and_count();

// 写 Builder + RETURNING 映射到投影
auto w = repo.update_builder();
w.set(employee::column<"name">().set("X"))
    .where(employee::column<"id">() == 7)
    .returning({{"id"}, employee::column<"name">().as("label")});
auto changed = co_await w.get_first<employee_summary>();
```

- **CTE 组合**：写 Builder 的 `query()` 可作为外层 `db_query::with()` 或读 Builder `with()` 的来源，消费者在返回前克隆输入；DTO 映射（`get_many<P>()` / `get_first<P>()`）要求显式投影。
- **关系路径**：`relations_` 与 `*_join_and_select` 接受点分路径（`"department.employees"`）；路径首段若同时是关系名又是根别名或已加载关系的别名，抛 `std::invalid_argument`。同一路径以不同别名、连接种类或附加条件重复加载被拒绝。关系预加载与显式投影、子查询、`query()`、`combine` 互斥（抛 `std::invalid_argument`）；含写入 CTE 时也不能预加载。
- **关系解码错误**：映射列缺失 `missing_column`，投影名重复 `invalid_format`，根主键或复合主键部分为 `NULL` `unexpected_null`，to-one 返回多个目标或单实体查询返回多个根 `unexpected_row_count`。
- **通配投影**：`select()` / `returning()` 可含 `db_selection::star(...)`；按结果列名映射，通配未返回的字段保持 unset，额外列留在 raw rows；具名项在映射类型中声明时为必需列。

#### 5.3.3 `struct db_find_options final`

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `select_` | `borrowed_span<db_selection>` | `{}` | 非空时作为显式投影（等价 Builder `select`） |
| `where_` | `db_predicate` | `{}` | 条件；空表示无条件 |
| `relations_` | `borrowed_span<borrowed_text>` | `{}` | 要预加载的关系路径（自动生成别名，左连接） |
| `order_` | `borrowed_span<db_order_term>` | `{}` | 排序项 |
| `offset_` | `std::optional<query_row_count>` | `{}` | 偏移 |
| `limit_` | `std::optional<query_row_count>` | `{}` | 行数上限 |
| `lock_` | `std::optional<db_lock_options>` | `{}` | 行锁（`FOR UPDATE` / `FOR SHARE` 等） |
| `cache_` | `std::optional<db_cache_options>` | `{}` | 查询结果缓存；空表示沿用配置 |
| `with_deleted_` | `bool` | `false` | 包含软删除行 |

`borrowed_span` / `borrowed_text` 见 [ruvia-http.md#api-borrowed-text-h](ruvia-http.md#api-borrowed-text-h)；`db_selection`、`db_predicate`、`db_order_term`、`db_lock_options` 见 [#api-db-query-h](#api-db-query-h)；`db_cache_options` 见 [#api-db-config-h](#api-db-config-h)。

#### 5.3.4 `class db_values_builder final`

构造 `VALUES` 行集合，用作 Builder `with(name, values)` 的具名 CTE（带列名列表）。

| 声明 | 说明 |
| --- | --- |
| `explicit db_values_builder(std::span<const std::string_view> columns)` | 复制列名；空列表抛 `std::invalid_argument` |
| `explicit db_values_builder(std::initializer_list<std::string_view> columns)` | 花括号列名 |
| `db_values_builder& row(argument_list<db_expr> values)` | 追加一行；宽度与列数不同抛 `std::invalid_argument` |
| `const db_query& query() const& noexcept` | 借出 `VALUES` 查询 |
| `const db_query& query() const&& = delete` | 删除：临时对象借出的查询视图会悬垂 |
| `db_query take_query() && noexcept` | 移出 `VALUES` 查询存储（左值重载 `& = delete`） |
| `std::span<const std::string> columns() const& noexcept RUVIA_LIFETIMEBOUND` | 借出列名视图 |
| `std::span<const std::string> columns() const&& = delete` | 删除：临时对象借出的列名会悬垂 |
| `std::vector<std::string> take_columns() && noexcept` | 移出列名存储（左值重载 `& = delete`） |

#### 5.3.5 `template <typename entity_type> class db_repository final`

通过非模板 [`db_statement_runner`](#api-db-executor-h) 统一承接 `db_executor`、`db_transaction` 与 `db_transaction_operations`；构造入口：`explicit db_repository(db_statement_runner runner) noexcept`。

**Builder 工厂**

| 声明 | 说明 |
| --- | --- |
| `db_query_builder<entity_type> query_builder(std::string_view alias = {}) const` | 读 Builder，`SELECT` 全部实体列；空别名取去掉 schema 前缀的表名 |
| `db_write_query_builder<entity_type> update_builder(std::string_view alias = {}) const` | `UPDATE` Builder，已带生命周期盖章 |
| `db_write_query_builder<entity_type> delete_builder(std::string_view alias = {}) const` | `DELETE` Builder |
| `db_write_query_builder<entity_type> insert_builder(std::string_view alias = {}) const` | 空 `INSERT` Builder，之后用 `values` 或 `insert_from` |
| `db_write_query_builder<entity_type> insert_builder(const entity_type& entity, std::string_view alias = {}) const` | 以一个实体开始 |
| `db_write_query_builder<entity_type> insert_builder(std::span<const entity_type> entities, std::string_view alias = {}) const` | 以一批实体开始；空批次抛 `std::invalid_argument` |

**读取**（应用软删除过滤，除非 `with_deleted_`）

| 声明 | 说明 |
| --- | --- |
| `task<entity_rows<entity_type>> find(const db_find_options& options = {}) const` | 多行 |
| `task<std::optional<entity_type>> find_first(const db_find_options& options = {}) const` | 读取首个根匹配，使用 `LIMIT 1`，无匹配返回 `std::nullopt` |
| `task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const` | 当前页与忽略分页/排序/锁的总数；有关系预加载时按根主键去重计数 |
| `task<std::uint64_t> count(const db_find_options& options = {}) const` | 计数 |
| `task<bool> exists(const db_find_options& options = {}) const` | `SELECT EXISTS(...)` |

**写入**

| 声明 | 说明 |
| --- | --- |
| `task<entity_type> save(const entity_type& entity) const` | `INSERT ... RETURNING` 全部列并回填；实体全部主键已设且非 null 时追加冲突更新（PostgreSQL 冲突目标为主键，MariaDB 为 `ON DUPLICATE KEY`）。PostgreSQL 没有可更新的非键列时仍返回已存在的行，执行冲突更新但不生成生命周期盖章。返回行数不为 1 抛 `conversion_error(unexpected_row_count)` |
| `task<entity_rows<entity_type>> save(std::span<const entity_type> entities) const` | 批量 `save`，冲突行为同单行。冲突更新分支要求每个自动更新列在所有实体中同时设置或同时未设置，否则抛 `std::invalid_argument` |
| `task<db_exec_result> insert(const entity_type& entity) const` | `INSERT`：可写且已设置的列；unset 写 `DEFAULT`，null 写 `NULL` |
| `task<db_exec_result> insert(std::span<const entity_type> entities) const` | 多行 `INSERT`；列为任一实体设置过的可写列并集，缺失字段补 `DEFAULT` |
| `task<db_exec_result> upsert(const entity_type& entity, const db_conflict_options& options = {}) const` | `INSERT ... ON CONFLICT`；PostgreSQL 有更新动作且未给冲突目标时默认主键；默认 `SET` 为已插入的非主键、非自增可写列 |
| `task<db_exec_result> upsert(std::span<const entity_type> entities, const db_conflict_options& options = {}) const` | 批量；未给 `update_columns_` 且非 `do_nothing_` 时同 `save` 的一致设置要求 |
| `task<db_exec_result> update(const db_predicate& predicate, const entity_type& changes) const` | 按条件写入 `changes` 中已设置的可写列；无可写列且实体无盖章列抛 `std::invalid_argument` |
| `task<db_exec_result> update(const db_predicate& predicate, std::span<const db_assignment> changes) const` | 按条件执行赋值列表；空列表抛 `std::invalid_argument` |
| `task<db_exec_result> update(const db_predicate& predicate, std::initializer_list<db_assignment> changes) const` | 花括号赋值列表 |
| `task<db_exec_result> delete_by(const db_predicate& predicate) const` | 硬删除；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> remove(const entity_type& entity) const` | 按全部主键硬删除；主键未设置或为 null，或实体无主键时抛 `std::invalid_argument` |
| `task<db_exec_result> soft_delete(const db_predicate& predicate) const requires(/*有 delete_date_ 列*/)` | `SET delete_date = now()`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> restore(const db_predicate& predicate) const requires(/*有 delete_date_ 列*/)` | `SET delete_date = NULL`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> clear() const` | 按驱动生成的清空表语句（`TRUNCATE`） |

`db_conflict_options`、`db_assignment` 见 [#api-db-query-h](#api-db-query-h)；`db_exec_result` 见 [#api-db-executor-h](#api-db-executor-h)。

#### 5.3.6 `template <typename entity_type> class db_query_builder final`

由 `db_repository::query_builder()` 创建。表达式、谓词与排序项中的实体表名限定会重绑定到 Builder 别名。

| 声明 | 说明 |
| --- | --- |
| `db_query_builder(const db_query_builder&) = delete` | 拷贝构造删除：Builder 独占 AST 与关系计划 |
| `db_query_builder& operator=(const db_query_builder&) = delete` | 拷贝赋值删除 |
| `db_query_builder(db_query_builder&&) = default` | 移动构造 |
| `db_query_builder& operator=(db_query_builder&&) = delete` | 移动赋值删除：Builder 只能移动构造，不能被另一个 Builder 覆盖 |

**投影与来源**

| 声明 | 说明 |
| --- | --- |
| `db_query_builder& select(argument_list<db_selection> field_list)` | 替换投影；裸列名必须是实体列；有关系预加载时抛 `std::invalid_argument` |
| `db_query_builder& select(const db_expr& expression, borrowed_text alias_name)` | 单个 `expr AS alias` |
| `db_query_builder& add_select(argument_list<db_selection> field_list)` | 追加投影（原无显式投影时以全部实体列为基础）；空列表抛 `std::invalid_argument` |
| `db_query_builder& add_select(const db_expr& expression, borrowed_text alias_name)` | 追加单个表达式 |
| `db_query_builder& from_nothing()` | 清除 `FROM`（如 `SELECT 1`） |
| `db_query_builder& from_cte(std::string_view name)` | 以 CTE 为来源，沿用 Builder 别名 |
| `db_query_builder& from_function(const db_expr& function, std::string_view alias = {}, const db_source_options& options = {})` | 以表函数为来源；空别名用 Builder 别名 |

**连接**

| 声明 | 说明 |
| --- | --- |
| `template <typename joined_type> db_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {})` | 连接另一实体表（`static_assert(db_entity<joined_type>)`） |
| `template <typename joined_type> db_query_builder& join(db_join_type type, std::string_view alias, std::span<const std::string_view> using_columns)` | `USING (...)` |
| `template <typename joined_type> db_query_builder& join(db_join_type type, std::string_view alias, std::initializer_list<std::string_view> using_columns)` | 花括号 `USING` 列 |
| `template <typename source> db_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 以另一读 Builder（含软删过滤）为子查询来源 |
| `db_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询；`.lateral_ = true` 生成 `JOIN LATERAL` |
| `db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {})` | 连接 CTE |
| `db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, std::span<const std::string_view> using_columns)` | CTE `USING` |
| `db_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, std::initializer_list<std::string_view> using_columns)` | 花括号 `USING` 列 |
| `db_query_builder& join_function(db_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接表函数 |
| `db_query_builder& left_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按实体关系左连接（不预加载）；`relation` 为直接关系名或 `root_alias.relation`；多对多另占别名 `<alias>_junction` |
| `db_query_builder& inner_join(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按关系内连接（不预加载） |
| `template <typename joined_type> db_query_builder& left_join(std::string_view alias, const db_predicate& on = {})` | 等价 `join<joined_type>(db_join_type::left, ...)` |
| `template <typename joined_type> db_query_builder& inner_join(std::string_view alias, const db_predicate& on = {})` | 等价 `join<joined_type>(db_join_type::inner, ...)` |
| `template <typename source> db_query_builder& left_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | Builder 子查询左连接 |
| `template <typename source> db_query_builder& inner_join(const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | Builder 子查询内连接 |
| `db_query_builder& left_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询左连接 |
| `db_query_builder& inner_join(const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 无实体子查询内连接 |
| `db_query_builder& left_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 按关系路径左连接并预加载到实体关系成员；要求无显式投影、非空别名、无写入 CTE |
| `db_query_builder& inner_join_and_select(std::string_view relation, std::string_view alias, const db_predicate& condition = {})` | 同上，内连接 |

**CTE 与组合**

| 声明 | 说明 |
| --- | --- |
| `template <typename source_type> requires { source.query() } -> const db_query& db_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {})` | 以任意有 `query()` 的源（读/写 Builder）定义 CTE |
| `db_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {})` | 以 `db_query` 定义 CTE；含写入时禁止关系预加载 |
| `db_query_builder& with(std::string_view name, const db_values_builder& values, db_materialization materialization = db_materialization::default_)` | `VALUES` CTE（带列名） |
| `template <typename source> db_query_builder& combine(db_set_operation operation, const db_query_builder<source>& source_value)` | `UNION` / `INTERSECT` / `EXCEPT`（两侧均不可预加载） |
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
| `db_query_builder& order_by(std::span<const db_order_term> terms)` | 替换为列表；任一项为空表达式时抛 `std::invalid_argument` 且不改原排序 |
| `db_query_builder& order_by(std::initializer_list<db_order_term> terms)` | 花括号列表 |
| `db_query_builder& add_order_by(const db_order_term& term)` | 追加单项 |
| `db_query_builder& add_order_by(std::span<const db_order_term> terms)` | 追加列表 |
| `db_query_builder& add_order_by(std::initializer_list<db_order_term> terms)` | 追加花括号列表 |
| `db_query_builder& clear_order()` | 清除排序 |
| `db_query_builder& distinct(bool enabled = true)` | `DISTINCT` |
| `db_query_builder& distinct_on(argument_list<db_expr> expressions)` | PostgreSQL `DISTINCT ON` |
| `db_query_builder& offset(std::optional<query_row_count> count)` | 偏移；`std::nullopt` 清除 |
| `db_query_builder& limit(std::optional<query_row_count> count)` | 行数上限；`std::nullopt` 清除 |
| `db_query_builder& with_deleted(bool enabled = true) noexcept` | 关闭 / 恢复软删过滤 |
| `db_query_builder& cache(const db_cache_options& options = {})` | 启用查询结果缓存（`get_first` / `get_count` / `get_exists` 按派生结果形状区分键） |
| `db_query_builder& lock(const db_lock_options& options)` | 设置行锁 |
| `db_query_builder& clear_lock()` | 清除行锁 |

**执行**（均 `const`，返回冷任务）

| 声明 | 说明 |
| --- | --- |
| `template <typename output_type = entity_type> task<entity_rows<output_type>> get_many() const` | 多行；`output_type` 为投影时要求显式投影且无预加载 |
| `template <typename output_type = entity_type> task<std::optional<output_type>> get_first() const` | 读取首个根匹配：保留偏移和 `LIMIT 0`，其余情况最多读取一行；无匹配返回 `std::nullopt` |
| `task<db_rows> get_raw_many() const` | 原始结果集 |
| `template <typename output_type = entity_type> task<std::pair<entity_rows<output_type>, db_rows>> get_raw_and_entities() const` | 同一结果集的实体与原始行；允许额外具名列 |
| `template <db_mapped_value scalar_type> task<std::optional<scalar_type>> get_scalar() const` | 首行首列，行数与偏移规则同 `get_first()`；无行或 `NULL` 为 `std::nullopt` |
| `template <db_mapped_value scalar_type> task<std::vector<scalar_type>> get_scalars() const` | 每行首列；遇 `NULL` 抛 `conversion_error(unexpected_null)` |
| `task<db_stream_result> stream() const` | 流式读取（运行时经 `db_statement_runner::require_streamable()` 校验仅池化 `db_executor` 可用，事务路径抛 `std::logic_error`） |
| `task<std::uint64_t> get_count() const` | 忽略排序、锁与分页的计数；预加载时按根主键去重 |
| `task<bool> get_exists() const` | 存在性 |
| `template <typename output_type = entity_type> task<std::pair<entity_rows<output_type>, std::uint64_t>> get_many_and_count() const` | 当前页与总数；含写入 CTE 时抛 `std::invalid_argument` |
| `db_statement compile() const` | 按执行器驱动编译最终语句（含软删过滤与预加载改写） |

#### 5.3.7 `template <typename entity_type> class db_write_query_builder final`

由 `update_builder` / `delete_builder` / `insert_builder` 创建。

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder(const db_write_query_builder&) = delete` | 拷贝构造删除：Builder 独占 DML AST |
| `db_write_query_builder& operator=(const db_write_query_builder&) = delete` | 拷贝赋值删除 |
| `db_write_query_builder(db_write_query_builder&&) = default` | 移动构造 |
| `db_write_query_builder& operator=(db_write_query_builder&&) = delete` | 移动赋值删除：Builder 只能移动构造，不能被另一个 Builder 覆盖 |

**条件与赋值**（`UPDATE` / `DELETE`）

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder& where(const db_predicate& predicate)` | 设置条件；在 `INSERT` Builder 上或条件为空时抛 `std::invalid_argument` |
| `db_write_query_builder& and_where(const db_predicate& predicate)` | `AND` 追加条件；约束同上 |
| `db_write_query_builder& or_where(const db_predicate& predicate)` | `OR` 追加条件；约束同上 |
| `db_write_query_builder& set(const db_assignment& assignment)` | 单个赋值；列须为可写实体列且表达式非空 |
| `db_write_query_builder& set(std::span<const db_assignment> assignments)` | 批量赋值，全部校验与导入完成后才发布；空列表抛 `std::invalid_argument`；重复列以最后一次为准 |
| `db_write_query_builder& set(std::initializer_list<db_assignment> assignments)` | 花括号赋值 |
| `db_write_query_builder& set(const entity_type& changes)` | 写入 `changes` 中已设置的可写列；无列且实体无盖章列时抛 `std::invalid_argument` |

**关联来源**

| 声明 | 说明 |
| --- | --- |
| `template <typename source> db_write_query_builder& update_from(std::string_view alias = {})` | `UPDATE ... FROM` 实体表 |
| `template <typename source> db_write_query_builder& update_from(const db_query_builder<source>& source_value, std::string_view alias)` | 以读 Builder（含软删过滤）为来源 |
| `db_write_query_builder& update_from_cte(std::string_view name, std::string_view alias = {})` | 以 CTE 为来源 |
| `template <typename source> db_write_query_builder& delete_using(std::string_view alias = {})` | `DELETE ... USING` 实体表 |
| `template <typename source> db_write_query_builder& delete_using(const db_query_builder<source>& source_value, std::string_view alias)` | 以读 Builder 为来源 |
| `db_write_query_builder& delete_using_cte(std::string_view name, std::string_view alias = {})` | 以 CTE 为来源 |
| `template <typename joined_type> db_write_query_builder& join(db_join_type type, std::string_view alias, const db_predicate& on = {})` | 连接实体表 |
| `template <typename source> db_write_query_builder& join(db_join_type type, const db_query_builder<source>& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接读 Builder 子查询 |
| `db_write_query_builder& join(db_join_type type, const db_query& source_value, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接无实体子查询 |
| `db_write_query_builder& join_cte(db_join_type type, std::string_view name, std::string_view alias, const db_predicate& on = {})` | 连接 CTE |
| `db_write_query_builder& join_function(db_join_type type, const db_expr& function, std::string_view alias, const db_predicate& on = {}, const db_source_options& options = {})` | 连接表函数 |

**插入**（仅 `insert_builder` 创建的 Builder，否则抛 `std::invalid_argument`）

| 声明 | 说明 |
| --- | --- |
| `db_write_query_builder& values(const entity_type& entity)` | 追加一行 |
| `db_write_query_builder& values(std::initializer_list<entity_type> entities)` | 追加多行 |
| `db_write_query_builder& values(std::span<const entity_type> entities)` | 追加多行；列按首次出现的批次合并，缺失字段补 `DEFAULT`；空批次抛 `std::invalid_argument`；失败批次不改变已有 SQL |
| `template <typename source> db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query_builder<source>& source_value)` | `INSERT ... SELECT`；目标列须为可写实体列；非通配投影时源列数须等于目标列数 |
| `db_write_query_builder& insert_from(argument_list<std::string_view> column_list, const db_query& source_value)` | 以 `SELECT` 查询为来源 |
| `db_write_query_builder& on_conflict(const db_conflict_options& options)` | 冲突处理（默认 `SET` 为已插入的可冲突更新列，并盖章） |

**CTE、RETURNING 与执行**

| 声明 | 说明 |
| --- | --- |
| `template <typename source_type> requires { source.query() } -> const db_query& db_write_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {})` | 以有 `query()` 的源定义 CTE |
| `db_write_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {})` | 以 `db_query` 定义 CTE |
| `db_write_query_builder& with(std::string_view name, const db_values_builder& values, db_materialization materialization = db_materialization::default_)` | `VALUES` CTE |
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

## 6. Redis、RediSearch ORM 与 Redis Session

本章覆盖 Redis 客户端（配置叶子头、连接池、类型化命令表、pipeline/事务、阻塞读、Streams、Pub/Sub、独立客户端与宿主绑定）、基于 RediSearch 的 HASH 实体 ORM 与 Redis Session 存储中间件。四个头（`"ruvia/redis_config.h"`、`"ruvia/redis_executor.h"`、`"ruvia/redis_orm.h"`、`"ruvia/redis_session.h"`）均仅在 `RUVIA_ENABLE_REDIS` 下安装；`ruvia::db` 以 `PUBLIC` 方式传播该宏。
注册入口为 [`ruvia::use_redis`](#api-redis-executor-h)，请求/Worker 内取句柄为 [`ruvia::redis(host)`](#api-redis-executor-h)，独立客户端借给 `router` / `test_app` 为 [`ruvia::bind_redis`](#api-redis-executor-h)，Redis 会话后端见 [`"ruvia/redis_session.h"`](#api-redis-session-h)（通用会话契约见 [`"ruvia/session.h"`](ruvia-web.md#api-session-h)）；共享的 `backend_error_code`、`conversion_error`、`order_direction`、`query_row_count`、`entity_rows` 定义于 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)。

<a id="api-redis-executor-h"></a>

### 6.1 `"ruvia/redis_executor.h"` —— Redis 客户端、命令表、批处理、Pub/Sub 与宿主绑定

源码：[../ruvia-db/include/ruvia/redis_executor.h](../ruvia-db/include/ruvia/redis_executor.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_config.h"`](#api-redis-config-h)；头仅在该选项下安装，`redis_client` 另位于头内 `#ifdef RUVIA_ENABLE_REDIS`）。
示例：[../examples/redis.cpp](../examples/redis.cpp)、[../examples/redis_pubsub.cpp](../examples/redis_pubsub.cpp)、[../examples/redis_streams.cpp](../examples/redis_streams.cpp)。

#### 6.1.1 定位要点

- **两层连接池与共享自动流水线**：每个 worker 每个别名维护 `pool_size_per_worker_` 条常规连接（同 Worker 并发普通命令与 `pipeline()` 在共享连接上自动聚合并发写、FIFO 派发回复并静默吸收中间取消成员的孤儿回复；`transaction()` `MULTI/EXEC` 批次独占连接）与 `blocking_pool_size_per_worker_` 条按需建连的阻塞连接；阻塞命令只走阻塞池，不占用常规连接。
- **唯一命令表**：类型化命令只声明于 `redis_command_set<surface_type>`；`redis_executor` 继承后逐条 `co_await` 并解码，`redis_pipeline` / `redis_transaction` 继承后入队并返回自身。
- **执行器专有**：`command`（原始命令）、`blpop`、`brpop`、`xread_group`、`pipeline`、`transaction`、`subscription`、`repository`、`with_options`、`worker` 只在 `redis_executor` 上；阻塞读与订阅不进入批处理。
- **参数所有权**：每个命令入口在返回前把全部参数编码进操作或批处理自有存储；`std::string_view` / span 只需活过调用本身。
- **发送存储**：单条预编码命令（含订阅命令）直接移交连接写缓冲；写出完成后按水位回收。
- **结果自有**：类型化结果使用标准字符串与容器，独立于句柄、客户端与回复缓冲；唯一例外是 `redis_pubsub_event` 的文本，借用订阅的当前回复。
- **能力作用域**：`redis_executor`、`redis_batch`、`redis_subscription`、`redis_repository` 都是绑定 worker 与操作作用域（请求或独立客户端）的能力；作用域结束后再使用抛 `std::logic_error`。
- **常量性**：执行器的全部池化命令、原始命令、阻塞命令与工厂均可经 `const` 句柄调用；batch 追加命令会修改自身，`const redis_pipeline` / `const redis_transaction` 不能追加。

#### 6.1.2 使用指引

**注册与获取句柄**

```cpp
#include "ruvia/app.h"
#include "ruvia/redis_executor.h"

ruvia::redis_config config{
    .host_ = "127.0.0.1",
    .port_ = 6379,
    .blocking_pool_size_per_worker_ = 2,
};
auto& app = ruvia::app();
ruvia::use_redis(app, ruvia::redis_registration_config{.config_ = config});                    // 别名 "default"
ruvia::use_redis(app, ruvia::redis_registration_config{.alias_ = "cache", .config_ = config}); // 命名别名

// 处理函数内：
auto value = co_await ruvia::redis(c).get("user:42");                 // std::optional<std::string>
auto hits = co_await ruvia::redis(c, "cache").incr("hits");           // std::int64_t
co_await ruvia::redis(c).with_options({.timeout_ = std::chrono::seconds(2)}).ping();
```

- **取句柄**：`ruvia::redis(host)` / `ruvia::redis(host, alias)` 接受任意 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 宿主（`context`、`request_stream`、`web_worker_context`）；别名未注册抛 `redis_error(not_configured)`。
- **请求绑定**：请求句柄把请求取消链接到每个操作，`with_options()` 不能替换它；`with_options()` 的超时只能收紧，空令牌继承，提供的令牌替换用户取消源；累积多个来源用 [`linked_operation_options`](ruvia-core.md#api-operation-options-h)。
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
- **XREAD / XREADGROUP 语法**：`STREAMS` 之前只接受 `COUNT n`、`BLOCK ms`，以及仅 `XREADGROUP` 的 `CLAIM min-idle-time`（Redis 8.4+）与 `NOACK`；其他选项、缺参数或 `STREAMS` 后键/ID 数不成对同步抛 `std::invalid_argument`，不会被猜测为非阻塞命令。依据 [XREADGROUP](https://redis.io/docs/latest/commands/xreadgroup/)。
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
- **pipeline 错误**：整批共用普通池一次租约与同一连接；命令级错误回复保留在对应 `redis_value`（`kind_type::error`），其余回复照常读取。
- **transaction 错误**：`MULTI` / 排队 / `EXEC` 阶段任一错误回复抛 `redis_error(command_failed)`（消息含回复序号）；返回 `EXEC` 数组的元素，执行期错误仍以 `kind_type::error` 元素出现。
- **屏障范围**：`WAIT` / `WAITAOF` 只保护同一 pipeline 中位于其前的写入，不保护此前独立调用的写入；`WAITAOF` 写作 `.command("WAITAOF", "1", "1", "1000")`，检查返回数组的本地与副本 fsync 计数。
- **屏障超时**：整批继承 `operation_options` 的总超时与取消；普通池 `command_timeout_` 仍约束整批写出与全部回复，不因屏障停用或逐条重启；Redis 参数里的 `0` 只表示服务端无限等待，不绕过客户端限制。
- **屏障结果**：服务端超时仍返回计数（可能小于目标），不抛超时；先检查写入回复，再检查计数。
- **事务内屏障**：`redis_transaction` 拒绝 `WAIT` / `WAITAOF`（Redis 在 `MULTI` 内不阻塞等待）。
- **一致性边界**：`WAIT` / `WAITAOF` 提升持久性，不使 Redis 成为强一致存储；参见 [WAIT](https://redis.io/docs/latest/commands/wait/)、[WAITAOF](https://redis.io/docs/latest/commands/waitaof/)。
- **失败处理**：超时、取消、传输或协议失败关闭该连接并释放租约，残留回复不交给后续操作；已完成写入不回滚。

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

**Pub/Sub**

```cpp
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

- **独占连接**：每个 `redis_subscription` 拥有一条专用连接，首次 `subscribe` / `psubscribe` 时打开；关闭后不重连——Pub/Sub 至多一次投递，关闭期间的消息已丢失，由应用决定恢复策略。
- **写读分离**：订阅命令只写出；确认按线上顺序与消息交错经 `read()` 返回；同一时刻最多一个命令与一个读取在途（第二个抛 `std::logic_error`），未启动的操作可并存。
- **先订阅后读取**：未完成任何 `subscribe` / `psubscribe` 就 `read()` 抛 `std::logic_error`。
- **借用边界**：事件中的频道、模式、名称与正文借用当前回复，下一次 `read()` 开始或订阅销毁后失效；需保留时复制。
- **空闲探活**：`redis_config::subscription_ping_interval_` 在 `read()` 等待期间计时（起点为本次 `read()` 开始，收到任何字节都重置）；一个间隔无输入且没有在途用户命令时发送 `PING`，有在途命令则以其回复作存活证明；再满一个间隔仍无输入则关闭订阅，等待中的 `read()` 抛 `redis_error(timeout)`。`PING` 回复在内部消费，从不作为事件返回；启用 ACL 时订阅用户须允许 `PING`，否则其错误回复以 `redis_error(command_failed)` 出现在 `read()`，此时应关闭探活。
- **整次截止期**：探活与 `operation_options::timeout_` 相互独立；需要整次读取截止期时仍设置超时。
- **Worker 亲和**：在所属 worker 上使用与销毁，并早于句柄作用域结束；带在途操作销毁会终止进程。

**独立客户端**

```cpp
ruvia::redis_client client(loop, config);     // 同步校验并拥有配置，不发起 I/O
co_await client.connect({.timeout_ = std::chrono::seconds(5)});
auto redis = client.redis();                  // 复用该句柄执行一串命令
co_await redis.set("k", "v");
client.request_stop();
co_await client.shutdown();
```

- **建连预算**：`connect(options)` 在调用处拥有选项，返回 lazy、单次启动、worker 亲和的任务；相对预算从被等待时开始，覆盖全部常规连接的 DNS、凭据／默认 CA 准备、TCP/TLS、`AUTH` 与 `SELECT`；配置超时仍生效。构造／注册不读取凭据；成功后复用不可变 TLS 快照，已启动准备须 join 后才返回超时／取消，详见 [11.1](ruvia-web.md#api-client-transport-config-h)。
- **就绪前置**：`redis()` 须在绑定事件循环上、`connect()` 完成后调用，否则抛 `std::logic_error`。
- **默认取消**：`redis()` 返回的句柄不带操作选项，但以客户端生命周期令牌作为默认取消，因此无限阻塞与订阅无需额外令牌；`with_options()` 提供的令牌会替换它，客户端关闭仍独立取消全部池与订阅。
- **停止与回收**：`request_stop()` 立即、非阻塞、线程安全，socket I/O 只在绑定循环上执行；在绑定循环上 `co_await shutdown()` 取消并等待全部已启动操作与能力作用域退休。
- **结果寿命**：命令结果可跨客户端退休与销毁保存；`redis_pubsub_event` 文本除外。
- **借给路由与测试**：[`ruvia::bind_redis(target, alias, client)`](#api-redis-executor-h) 把同 worker 的独立客户端按别名借给独立 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h)；客户端须活过并晚于宿主关闭。

**认证与凭据**：配置了 `username_` 或 `password_` 时每条新连接先发送 `AUTH`，`database_` 非零时发送 `SELECT`；序列化后的 `AUTH` 请求写出后立即从连接写缓冲擦除，口令只保留在配置副本中供重连使用。

**错误模型**

| `redis_error::code()`（`std::error_code` 比较值） | 典型来源 |
| --- | --- |
| `backend_error_code::not_configured` | 按别名取句柄时该别名未注册 |
| `backend_error_code::connect_failed` | DNS、TCP/TLS 建连、`AUTH` 或 `SELECT` 失败 |
| `backend_error_code::io_error` | 传输失败；服务端关闭订阅连接 |
| `backend_error_code::protocol_error` | 回复类型或形状与命令不符；字符串数组中出现 nil；畸形推送；ORM 存储数据不一致 |
| `backend_error_code::command_failed` | 类型化命令收到错误回复；事务排队/`EXEC` 阶段错误；订阅命令被拒；ORM 脚本错误 |
| `std::errc::timed_out` | 建连、取池槽、`command_timeout_`、操作超时、阻塞回复期限、订阅探活无应答 |
| `std::errc::operation_canceled` | 操作或订阅读取被 `stop_token` 取消 |
| `backend_error_code::closing` | 池、客户端或订阅正在关闭 |

- **原始回复不抛**：`redis_executor::command()`、`eval`、`eval_sha` 与 batch `exec()` 把服务端错误保留为 `kind_type::error` 的 `redis_value`，由调用方检查。
- **参数误用**：各命令条目标注的参数误用（空键/字段列表、非正 TTL、NaN 分数、非法枚举值）在调用处同步抛 `std::invalid_argument`。

#### 6.1.3 连接配置 `redis_config`

`redis_config` 定义于叶子头 [`"ruvia/redis_config.h"`](#api-redis-config-h)（本头仍包含之），完整字段与校验规则见 [6.3](#api-redis-config-h)。

#### 6.1.4 命令选项与参数类型

**`redis_block_wait`** —— 阻塞命令的服务端等待窗口。

| 声明 | 说明 |
| --- | --- |
| `static redis_block_wait for_duration(timeout_duration duration)` | 有限等待；正的小数毫秒向上取整，超出毫秒范围饱和；非正时长抛 `std::invalid_argument`。发送时有限等待最多为 `INT64_MAX / 2` 毫秒，为 Redis 计算绝对截止时间预留空间 |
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

**`redis_positive_count`** —— 严格为正、位于有符号 64 位线上范围（`1..9223372036854775807`）的批量计数：`class redis_positive_count final : public checked_integer<redis_positive_count, std::uint64_t, detail::redis_positive_count_policy>`。基类契约见 [`checked_integer`](ruvia-http.md#api-checked-integer-h)；可平凡复制、大小等于 `std::uint64_t`。

| 声明 | 说明 |
| --- | --- |
| `using checked_integer::checked_integer;` | 继承基类构造函数，即下一行的检查构造 |
| `template <std::integral integer_type> constexpr redis_positive_count(integer_type value)`（继承自 `explicit(false) constexpr checked_integer(integer_type value)`，隐式） | 窄化前检查；零、负数或越界抛 `std::invalid_argument`；只接受整数（不接受浮点或枚举） |
| `template <std::integral integer_type> static constexpr bool is_valid_value(integer_type value) noexcept`（继承） | 是否在 `1..INT64_MAX` |
| `template <std::integral integer_type> static constexpr std::optional<redis_positive_count> try_from_value(integer_type value) noexcept`（继承） | 无异常探测；越界为 `std::nullopt` |
| `constexpr std::uint64_t value() const noexcept`（继承） | 解包 |
| `friend constexpr bool operator==(const redis_positive_count& left, const redis_positive_count& right) noexcept`（继承） | 按值相等 |
| `friend constexpr std::strong_ordering operator<=>(const redis_positive_count& left, const redis_positive_count& right) noexcept`（继承） | 按值排序 |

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
| `static redis_set_expiration expires_after(std::chrono::milliseconds duration)` | 发送 `PX ms`；非正时长抛 `std::invalid_argument` |
| `static redis_set_expiration keep_existing() noexcept` | 发送 `KEEPTTL`，保留原 TTL |
| `const std::chrono::milliseconds* duration() const& noexcept` | 有限过期时长；`keep_existing` 时为 `nullptr` |
| `const std::chrono::milliseconds* duration() const&& = delete` | 禁止从临时对象取指针 |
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

#### 6.1.5 结果与回复类型

**`redis_compiled_command`** —— 拥有全部二进制安全参数的已编译命令；只由 [`redis_search_mapping`](#api-redis-orm-h) 的 `compile_*` 创建。

| 声明 | 说明 |
| --- | --- |
| `redis_compiled_command(const redis_compiled_command&) = default` | 深拷贝参数 |
| `redis_compiled_command(redis_compiled_command&&) noexcept = default` | 移动 |
| `redis_compiled_command& operator=(const redis_compiled_command&) = default` | 拷贝赋值 |
| `redis_compiled_command& operator=(redis_compiled_command&& other) noexcept` | 移动赋值；源参数被清空 |
| `std::span<const std::string> arguments() const& noexcept` | 只读借用全部参数（含命令名），可交给其他 Redis 驱动 |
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
| `const std::optional<std::string>& previous() const& noexcept` | 旧值（仅 `previous_value_ = return_` 时可能有值）；`std::nullopt`（键不存在）与空串保持区分 |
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
| `std::string_view key() const& noexcept` | 键或字段名 |
| `std::string_view key() const&& = delete` | 禁止从临时对象取视图（视图会悬空） |
| `std::string take_key() && noexcept` | 移出键名并清空源 |
| `std::string_view value() const& noexcept` | 值 |
| `std::string_view value() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_value() && noexcept` | 移出值并清空源 |

**`redis_scored_value`** —— 有序集合成员与分数。

| 声明 | 说明 |
| --- | --- |
| `redis_scored_value(const redis_scored_value&) = default` | 拷贝构造 |
| `redis_scored_value& operator=(const redis_scored_value&) = default` | 拷贝赋值 |
| `redis_scored_value(redis_scored_value&&) noexcept = default` | 移动构造 |
| `redis_scored_value& operator=(redis_scored_value&&) noexcept = default` | 移动赋值 |
| `std::string_view value() const& noexcept` | 成员 |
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
| `std::span<const entry_type> entries() const& noexcept` | 本页条目（可能为空页但未完成） |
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
| `std::string_view id() const& noexcept` | 条目 ID |
| `std::string_view id() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_id() && noexcept` | 移出条目 ID 并清空源 |
| `std::span<const redis_key_value> fields() const& noexcept` | 字段-值；`XREADGROUP` 重读已删除的待确认消息时保留 ID、字段为空 |
| `std::span<const redis_key_value> fields() const&& = delete` | 禁止从临时对象借用字段 |
| `std::vector<redis_key_value> take_fields() && noexcept` | 移出字段列表并清空源 |

**`redis_stream_read_result`** —— 一个流的读取结果。

| 声明 | 说明 |
| --- | --- |
| `redis_stream_read_result(const redis_stream_read_result&) = default` | 拷贝构造 |
| `redis_stream_read_result& operator=(const redis_stream_read_result&) = default` | 拷贝赋值 |
| `redis_stream_read_result(redis_stream_read_result&&) noexcept = default` | 移动构造 |
| `redis_stream_read_result& operator=(redis_stream_read_result&&) noexcept = default` | 移动赋值 |
| `std::string_view stream() const& noexcept` | 流键 |
| `std::string_view stream() const&& = delete` | 禁止从临时对象取视图 |
| `std::string take_stream() && noexcept` | 移出流键并清空源 |
| `std::span<const redis_stream_entry> entries() const& noexcept` | 条目 |
| `std::span<const redis_stream_entry> entries() const&& = delete` | 禁止从临时对象借用条目 |
| `std::vector<redis_stream_entry> take_entries() && noexcept` | 移出条目列表并清空源 |

**`redis_error`** —— Redis 失败异常，派生自 `std::system_error`。

| 声明 | 说明 |
| --- | --- |
| `redis_error(backend_error_code code, std::string_view message)` | 构造；经 `make_error_code(code)` 初始化基类；`code` 取值见 [`backend_error_code`](#api-entity-storage-h)，来源见 6.1.2 错误模型 |
| `const std::error_code& code() const noexcept`（继承自 `std::system_error`） | 错误码；与 `backend_error_code` 可直接比较，超时／取消使用 generic 标准错误码 |

**`redis_value`** —— 原始 RESP 回复（原始命令、`eval` / `eval_sha` 与 batch `exec()` 的结果）。无公开默认构造；嵌套值与字符串由该值独立拥有。

`enum class redis_value::kind_type : std::uint8_t`

| 枚举值 | 说明 |
| --- | --- |
| `null` | nil 回复 |
| `string` | 简单字符串或批量字符串 |
| `integer` | 整数 |
| `array` | 数组 |
| `error` | 服务端错误回复 |

| 声明 | 说明 |
| --- | --- |
| `redis_value(const redis_value& other) = default` | 拷贝构造（深拷贝） |
| `redis_value& operator=(const redis_value& other)` | 拷贝赋值（深拷贝）；失败时保持原值 |
| `redis_value(redis_value&&) noexcept = default` | 移动构造 |
| `redis_value& operator=(redis_value&& other) noexcept` | 移动赋值 |
| `kind_type kind() const noexcept` | 回复种类 |
| `bool is_null() const noexcept` | `kind() == kind_type::null` |
| `bool is_string() const noexcept` | `kind() == kind_type::string` |
| `bool is_integer() const noexcept` | `kind() == kind_type::integer` |
| `bool is_array() const noexcept` | `kind() == kind_type::array` |
| `bool is_error() const noexcept` | `kind() == kind_type::error` |
| `std::string_view string() const&` | 字符串内容；种类不符抛 `std::logic_error` |
| `std::string_view string() const&& = delete` | 禁止从临时值取视图（视图会悬空） |
| `std::string take_string() &&` | 移出字符串并复位为 `null`；种类不符抛 `std::logic_error` |
| `std::string_view error() const&` | 错误文本；种类不符抛 `std::logic_error` |
| `std::string_view error() const&& = delete` | 禁止从临时值取视图 |
| `std::string take_error() &&` | 移出错误文本并复位为 `null`；种类不符抛 `std::logic_error` |
| `std::int64_t integer() const` | 整数；种类不符抛 `std::logic_error` |
| `std::span<const redis_value> array() const&` | 元素；种类不符抛 `std::logic_error` |
| `std::span<const redis_value> array() const&& = delete` | 禁止从临时值借用元素 |
| `std::vector<redis_value> take_array() &&` | 移出元素数组并复位为 `null`；种类不符抛 `std::logic_error` |
| `template <detail::text_scalar t_type> std::optional<t_type> as() const&` | 标量转换：`null` → `std::nullopt`；`integer` 回复转 `bool`（仅 `0` / `1`，否则 `conversion_error(invalid_format)`）、整数（越界 `conversion_error(out_of_range)`）或浮点；其余按字符串文本以共享文本标量语法转换；非字符串种类抛 `std::logic_error`。`t_type` 限 `bool`、非字符类整数、浮点、`std::string`、`ruvia::string`、`std::string_view`、`ruvia::bytes`、`uuid`、`decimal`、`civil_date`、`utc_*`、`RUVIA_ENUM`（无 cv 限定） |
| `template <detail::text_scalar t_type> std::optional<t_type> as() const&& = delete` | 禁止从临时值转换（`std::string_view` 结果会悬空） |

- **借用访问器**：`string()`、`error()`、`array()` 借用该值；`const&&` 重载删除，禁止从临时 `redis_value` 取视图。

**`class redis_script final`**：不可变的拥有型 Lua 源码，构造时一次计算 SHA-1；隐式复制共享同一不可变存储，冷操作各自持有脚本所有权。执行入口为 [6.1.8](#api-redis-executor-h) 的 `redis_executor::eval_script`。

| 声明 | 说明 |
| --- | --- |
| `explicit redis_script(std::string_view body)` | 复制 `body` 并计算 SHA-1；摘要失败抛 `std::runtime_error`，分配失败抛 `std::bad_alloc` |
| `template <std::same_as<std::string> string_type> explicit redis_script(string_type&& body)` | 仅接受 `std::string` 右值，零拷贝接管文本；失败同上 |
| 隐式复制 / 移动构造与赋值、析构 | 复制共享存储；移出后的对象只可析构或被赋值，调用 `body()` / `sha1()` 是未定义行为 |
| `std::string_view body() const& noexcept` | Lua 源码，借用共享存储 |
| `std::string_view body() const&& = delete` | 禁止从临时脚本借用 |
| `std::string_view sha1() const& noexcept` | 40 个小写十六进制字符的 SHA-1，即 `EVALSHA` 摘要 |
| `std::string_view sha1() const&& = delete` | 禁止从临时脚本借用 |


#### 6.1.6 类型化命令表 `redis_command_set<surface_type>`

`template <typename surface_type> class redis_command_set` 是 `redis_executor` 与 `redis_batch<mode>` 的公共基类；构造、拷贝、移动与析构均为 `protected`，用户不能直接构造。命令成员由头内临时宏生成，宏在头内 `#undef`，不属于用户接口。

**生成规则**：头内命令表宏为每个命令生成下列三个重载；其中 `reply<R>` 在 `redis_executor` 上是 `task<R>`，在 `redis_batch<mode>` 上是 `redis_batch<mode>&`。下文各族表格逐条写出每个命令的三个完整签名。

| 生成的重载形式 | `surface_type = redis_executor` | `surface_type = redis_batch<mode>` |
| --- | --- | --- |
| `reply<R> name(params) &` | 返回 `task<R>`，`co_await` 得解码结果 | 入队并返回 `redis_batch<mode>&` |
| `decltype(auto) name(params) &&` | 返回 `task<R>` | 入队并返回 `redis_batch<mode>&&`（可在临时 batch 上继续链式调用） |
| `reply<R> name(params) const& requires std::same_as<surface_type, redis_executor>` | 返回 `task<R>`（`const` 句柄可调用） | 约束不满足，不存在 |

- **batch 回复**：batch 上不解码；`exec()` 结果中对应元素是该命令的原始 `redis_value`。
- **结果为 `void`**：执行器返回 `task<void>`，`OK` / `PONG` 以外的状态回复抛 `redis_error(command_failed)`。
- **类型化解码失败**：错误回复抛 `redis_error(command_failed)`；种类或形状不符、字符串数组中出现 nil、布尔回复不是 `0`/`1` 抛 `redis_error(protocol_error)`。允许缺失值的命令以 `std::optional` 表示 nil。

**连接**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<void> ping() &`<br>`decltype(auto) ping() &&`<br>`reply<void> ping() const& requires std::same_as<surface_type, redis_executor>` | `PING`，期望 `PONG` |
| `reply<std::string> ping(std::string_view message) &`<br>`decltype(auto) ping(std::string_view message) &&`<br>`reply<std::string> ping(std::string_view message) const& requires std::same_as<surface_type, redis_executor>` | `PING message`，返回回显 |

**String**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::optional<std::string>> get(std::string_view key) &`<br>`decltype(auto) get(std::string_view key) &&`<br>`reply<std::optional<std::string>> get(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `GET`；键不存在为 `std::nullopt` |
| `reply<std::vector<std::optional<std::string>>> mget(std::span<const std::string_view> keys) &`<br>`decltype(auto) mget(std::span<const std::string_view> keys) &&`<br>`reply<std::vector<std::optional<std::string>>> mget(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `MGET`；位置与键一一对应；空列表抛 `std::invalid_argument` |
| `reply<redis_set_result> set(std::string_view key, std::string_view value, redis_set_options options = {}) &`<br>`decltype(auto) set(std::string_view key, std::string_view value, redis_set_options options = {}) &&`<br>`reply<redis_set_result> set(std::string_view key, std::string_view value, redis_set_options options = {}) const& requires std::same_as<surface_type, redis_executor>` | `SET`，选项见 6.1.4 |
| `reply<void> mset(std::span<const std::pair<std::string_view, std::string_view>> items) &`<br>`decltype(auto) mset(std::span<const std::pair<std::string_view, std::string_view>> items) &&`<br>`reply<void> mset(std::span<const std::pair<std::string_view, std::string_view>> items) const& requires std::same_as<surface_type, redis_executor>` | `MSET`；空列表抛 `std::invalid_argument` |
| `reply<std::optional<std::string>> get_del(std::string_view key) &`<br>`decltype(auto) get_del(std::string_view key) &&`<br>`reply<std::optional<std::string>> get_del(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `GETDEL` |
| `reply<std::int64_t> append(std::string_view key, std::string_view value) &`<br>`decltype(auto) append(std::string_view key, std::string_view value) &&`<br>`reply<std::int64_t> append(std::string_view key, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `APPEND`；返回新长度 |
| `reply<std::int64_t> strlen(std::string_view key) &`<br>`decltype(auto) strlen(std::string_view key) &&`<br>`reply<std::int64_t> strlen(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `STRLEN` |
| `reply<std::int64_t> incr(std::string_view key) &`<br>`decltype(auto) incr(std::string_view key) &&`<br>`reply<std::int64_t> incr(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `INCR`；返回新值 |
| `reply<std::int64_t> incr_by(std::string_view key, std::int64_t value) &`<br>`decltype(auto) incr_by(std::string_view key, std::int64_t value) &&`<br>`reply<std::int64_t> incr_by(std::string_view key, std::int64_t value) const& requires std::same_as<surface_type, redis_executor>` | `INCRBY` |
| `reply<std::int64_t> decr(std::string_view key) &`<br>`decltype(auto) decr(std::string_view key) &&`<br>`reply<std::int64_t> decr(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `DECR` |
| `reply<std::int64_t> decr_by(std::string_view key, std::int64_t value) &`<br>`decltype(auto) decr_by(std::string_view key, std::int64_t value) &&`<br>`reply<std::int64_t> decr_by(std::string_view key, std::int64_t value) const& requires std::same_as<surface_type, redis_executor>` | `DECRBY` |

**Key**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> del(std::string_view key) &`<br>`decltype(auto) del(std::string_view key) &&`<br>`reply<std::int64_t> del(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `DEL`；返回删除数 |
| `reply<std::int64_t> del(std::span<const std::string_view> keys) &`<br>`decltype(auto) del(std::span<const std::string_view> keys) &&`<br>`reply<std::int64_t> del(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `DEL k1 k2 …`；空列表抛 `std::invalid_argument` |
| `reply<std::int64_t> unlink(std::string_view key) &`<br>`decltype(auto) unlink(std::string_view key) &&`<br>`reply<std::int64_t> unlink(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `UNLINK` |
| `reply<std::int64_t> unlink(std::span<const std::string_view> keys) &`<br>`decltype(auto) unlink(std::span<const std::string_view> keys) &&`<br>`reply<std::int64_t> unlink(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `UNLINK k1 k2 …`；空列表抛 `std::invalid_argument` |
| `reply<bool> exists(std::string_view key) &`<br>`decltype(auto) exists(std::string_view key) &&`<br>`reply<bool> exists(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `EXISTS` |
| `reply<bool> touch(std::string_view key) &`<br>`decltype(auto) touch(std::string_view key) &&`<br>`reply<bool> touch(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `TOUCH`；键存在时为 `true` |
| `reply<std::string> type(std::string_view key) &`<br>`decltype(auto) type(std::string_view key) &&`<br>`reply<std::string> type(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `TYPE`；如 `"string"`、`"hash"`、`"none"` |
| `reply<void> rename(std::string_view key, std::string_view new_key) &`<br>`decltype(auto) rename(std::string_view key, std::string_view new_key) &&`<br>`reply<void> rename(std::string_view key, std::string_view new_key) const& requires std::same_as<surface_type, redis_executor>` | `RENAME` |
| `reply<bool> rename_nx(std::string_view key, std::string_view new_key) &`<br>`decltype(auto) rename_nx(std::string_view key, std::string_view new_key) &&`<br>`reply<bool> rename_nx(std::string_view key, std::string_view new_key) const& requires std::same_as<surface_type, redis_executor>` | `RENAMENX`；目标已存在时为 `false` |
| `reply<bool> expire(std::string_view key, std::chrono::seconds ttl) &`<br>`decltype(auto) expire(std::string_view key, std::chrono::seconds ttl) &&`<br>`reply<bool> expire(std::string_view key, std::chrono::seconds ttl) const& requires std::same_as<surface_type, redis_executor>` | `EXPIRE`；非正 `ttl` 抛 `std::invalid_argument` |
| `reply<bool> pexpire(std::string_view key, std::chrono::milliseconds ttl) &`<br>`decltype(auto) pexpire(std::string_view key, std::chrono::milliseconds ttl) &&`<br>`reply<bool> pexpire(std::string_view key, std::chrono::milliseconds ttl) const& requires std::same_as<surface_type, redis_executor>` | `PEXPIRE`；非正 `ttl` 抛 `std::invalid_argument` |
| `reply<bool> expire_at(std::string_view key, std::chrono::system_clock::time_point expires_at) &`<br>`decltype(auto) expire_at(std::string_view key, std::chrono::system_clock::time_point expires_at) &&`<br>`reply<bool> expire_at(std::string_view key, std::chrono::system_clock::time_point expires_at) const& requires std::same_as<surface_type, redis_executor>` | 以 `PEXPIREAT` 发送，时间点向上取整到毫秒 |
| `reply<bool> persist(std::string_view key) &`<br>`decltype(auto) persist(std::string_view key) &&`<br>`reply<bool> persist(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `PERSIST`；移除了 TTL 时为 `true` |
| `reply<redis_ttl> ttl(std::string_view key) &`<br>`decltype(auto) ttl(std::string_view key) &&`<br>`reply<redis_ttl> ttl(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `TTL`（秒精度） |
| `reply<redis_ttl> pttl(std::string_view key) &`<br>`decltype(auto) pttl(std::string_view key) &&`<br>`reply<redis_ttl> pttl(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `PTTL`（毫秒精度） |

**Hash**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::optional<std::string>> hget(std::string_view key, std::string_view field) &`<br>`decltype(auto) hget(std::string_view key, std::string_view field) &&`<br>`reply<std::optional<std::string>> hget(std::string_view key, std::string_view field) const& requires std::same_as<surface_type, redis_executor>` | `HGET` |
| `reply<std::int64_t> hset(std::string_view key, std::string_view field, std::string_view value) &`<br>`decltype(auto) hset(std::string_view key, std::string_view field, std::string_view value) &&`<br>`reply<std::int64_t> hset(std::string_view key, std::string_view field, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `HSET`；返回新增字段数 |
| `reply<std::int64_t> hset(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields) &`<br>`decltype(auto) hset(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields) &&`<br>`reply<std::int64_t> hset(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields) const& requires std::same_as<surface_type, redis_executor>` | `HSET key f1 v1 …`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::span<const std::string_view> fields) &`<br>`decltype(auto) hmget(std::string_view key, std::span<const std::string_view> fields) &&`<br>`reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::span<const std::string_view> fields) const& requires std::same_as<surface_type, redis_executor>` | `HMGET`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<redis_key_value>> hget_all(std::string_view key) &`<br>`decltype(auto) hget_all(std::string_view key) &&`<br>`reply<std::vector<redis_key_value>> hget_all(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `HGETALL` |
| `reply<std::int64_t> hdel(std::string_view key, std::string_view field) &`<br>`decltype(auto) hdel(std::string_view key, std::string_view field) &&`<br>`reply<std::int64_t> hdel(std::string_view key, std::string_view field) const& requires std::same_as<surface_type, redis_executor>` | `HDEL` |
| `reply<bool> hexists(std::string_view key, std::string_view field) &`<br>`decltype(auto) hexists(std::string_view key, std::string_view field) &&`<br>`reply<bool> hexists(std::string_view key, std::string_view field) const& requires std::same_as<surface_type, redis_executor>` | `HEXISTS` |
| `reply<std::int64_t> hlen(std::string_view key) &`<br>`decltype(auto) hlen(std::string_view key) &&`<br>`reply<std::int64_t> hlen(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `HLEN` |
| `reply<std::vector<std::string>> hkeys(std::string_view key) &`<br>`decltype(auto) hkeys(std::string_view key) &&`<br>`reply<std::vector<std::string>> hkeys(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `HKEYS` |
| `reply<std::vector<std::string>> hvals(std::string_view key) &`<br>`decltype(auto) hvals(std::string_view key) &&`<br>`reply<std::vector<std::string>> hvals(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `HVALS` |
| `reply<std::int64_t> hincr_by(std::string_view key, std::string_view field, std::int64_t value) &`<br>`decltype(auto) hincr_by(std::string_view key, std::string_view field, std::int64_t value) &&`<br>`reply<std::int64_t> hincr_by(std::string_view key, std::string_view field, std::int64_t value) const& requires std::same_as<surface_type, redis_executor>` | `HINCRBY` |

**List**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> lpush(std::string_view key, std::string_view value) &`<br>`decltype(auto) lpush(std::string_view key, std::string_view value) &&`<br>`reply<std::int64_t> lpush(std::string_view key, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `LPUSH`；返回新长度 |
| `reply<std::int64_t> rpush(std::string_view key, std::string_view value) &`<br>`decltype(auto) rpush(std::string_view key, std::string_view value) &&`<br>`reply<std::int64_t> rpush(std::string_view key, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `RPUSH` |
| `reply<std::optional<std::string>> lpop(std::string_view key) &`<br>`decltype(auto) lpop(std::string_view key) &&`<br>`reply<std::optional<std::string>> lpop(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `LPOP` |
| `reply<std::optional<std::string>> rpop(std::string_view key) &`<br>`decltype(auto) rpop(std::string_view key) &&`<br>`reply<std::optional<std::string>> rpop(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `RPOP` |
| `reply<std::int64_t> llen(std::string_view key) &`<br>`decltype(auto) llen(std::string_view key) &&`<br>`reply<std::int64_t> llen(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `LLEN` |
| `reply<std::vector<std::string>> lrange(std::string_view key, std::int64_t start, std::int64_t stop) &`<br>`decltype(auto) lrange(std::string_view key, std::int64_t start, std::int64_t stop) &&`<br>`reply<std::vector<std::string>> lrange(std::string_view key, std::int64_t start, std::int64_t stop) const& requires std::same_as<surface_type, redis_executor>` | `LRANGE` |
| `reply<std::optional<std::string>> lindex(std::string_view key, std::int64_t index) &`<br>`decltype(auto) lindex(std::string_view key, std::int64_t index) &&`<br>`reply<std::optional<std::string>> lindex(std::string_view key, std::int64_t index) const& requires std::same_as<surface_type, redis_executor>` | `LINDEX` |
| `reply<void> lset(std::string_view key, std::int64_t index, std::string_view value) &`<br>`decltype(auto) lset(std::string_view key, std::int64_t index, std::string_view value) &&`<br>`reply<void> lset(std::string_view key, std::int64_t index, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `LSET` |
| `reply<void> ltrim(std::string_view key, std::int64_t start, std::int64_t stop) &`<br>`decltype(auto) ltrim(std::string_view key, std::int64_t start, std::int64_t stop) &&`<br>`reply<void> ltrim(std::string_view key, std::int64_t start, std::int64_t stop) const& requires std::same_as<surface_type, redis_executor>` | `LTRIM` |
| `reply<std::int64_t> lrem(std::string_view key, std::int64_t count, std::string_view value) &`<br>`decltype(auto) lrem(std::string_view key, std::int64_t count, std::string_view value) &&`<br>`reply<std::int64_t> lrem(std::string_view key, std::int64_t count, std::string_view value) const& requires std::same_as<surface_type, redis_executor>` | `LREM` |

**Set**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> sadd(std::string_view key, std::string_view member) &`<br>`decltype(auto) sadd(std::string_view key, std::string_view member) &&`<br>`reply<std::int64_t> sadd(std::string_view key, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `SADD` |
| `reply<std::int64_t> srem(std::string_view key, std::string_view member) &`<br>`decltype(auto) srem(std::string_view key, std::string_view member) &&`<br>`reply<std::int64_t> srem(std::string_view key, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `SREM` |
| `reply<std::vector<std::string>> smembers(std::string_view key) &`<br>`decltype(auto) smembers(std::string_view key) &&`<br>`reply<std::vector<std::string>> smembers(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `SMEMBERS` |
| `reply<std::int64_t> scard(std::string_view key) &`<br>`decltype(auto) scard(std::string_view key) &&`<br>`reply<std::int64_t> scard(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `SCARD` |
| `reply<bool> sis_member(std::string_view key, std::string_view member) &`<br>`decltype(auto) sis_member(std::string_view key, std::string_view member) &&`<br>`reply<bool> sis_member(std::string_view key, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `SISMEMBER` |
| `reply<std::optional<std::string>> spop(std::string_view key) &`<br>`decltype(auto) spop(std::string_view key) &&`<br>`reply<std::optional<std::string>> spop(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `SPOP` |
| `reply<std::optional<std::string>> srand_member(std::string_view key) &`<br>`decltype(auto) srand_member(std::string_view key) &&`<br>`reply<std::optional<std::string>> srand_member(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `SRANDMEMBER` |
| `reply<std::vector<std::string>> sinter(std::span<const std::string_view> keys) &`<br>`decltype(auto) sinter(std::span<const std::string_view> keys) &&`<br>`reply<std::vector<std::string>> sinter(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `SINTER`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::string>> sunion(std::span<const std::string_view> keys) &`<br>`decltype(auto) sunion(std::span<const std::string_view> keys) &&`<br>`reply<std::vector<std::string>> sunion(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `SUNION`；空列表抛 `std::invalid_argument` |
| `reply<std::vector<std::string>> sdiff(std::span<const std::string_view> keys) &`<br>`decltype(auto) sdiff(std::span<const std::string_view> keys) &&`<br>`reply<std::vector<std::string>> sdiff(std::span<const std::string_view> keys) const& requires std::same_as<surface_type, redis_executor>` | `SDIFF`；空列表抛 `std::invalid_argument` |

**Sorted Set**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> zadd(std::string_view key, double score, std::string_view member) &`<br>`decltype(auto) zadd(std::string_view key, double score, std::string_view member) &&`<br>`reply<std::int64_t> zadd(std::string_view key, double score, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `ZADD`；无穷分数编码为 `+inf` / `-inf`，NaN 抛 `std::invalid_argument` |
| `reply<std::int64_t> zrem(std::string_view key, std::string_view member) &`<br>`decltype(auto) zrem(std::string_view key, std::string_view member) &&`<br>`reply<std::int64_t> zrem(std::string_view key, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `ZREM` |
| `reply<std::vector<std::string>> zrange(std::string_view key, std::int64_t start, std::int64_t stop) &`<br>`decltype(auto) zrange(std::string_view key, std::int64_t start, std::int64_t stop) &&`<br>`reply<std::vector<std::string>> zrange(std::string_view key, std::int64_t start, std::int64_t stop) const& requires std::same_as<surface_type, redis_executor>` | `ZRANGE`（按索引） |
| `reply<std::vector<redis_scored_value>> zrange_with_scores(std::string_view key, std::int64_t start, std::int64_t stop) &`<br>`decltype(auto) zrange_with_scores(std::string_view key, std::int64_t start, std::int64_t stop) &&`<br>`reply<std::vector<redis_scored_value>> zrange_with_scores(std::string_view key, std::int64_t start, std::int64_t stop) const& requires std::same_as<surface_type, redis_executor>` | `ZRANGE … WITHSCORES` |
| `reply<std::optional<double>> zscore(std::string_view key, std::string_view member) &`<br>`decltype(auto) zscore(std::string_view key, std::string_view member) &&`<br>`reply<std::optional<double>> zscore(std::string_view key, std::string_view member) const& requires std::same_as<surface_type, redis_executor>` | `ZSCORE` |
| `reply<std::int64_t> zcard(std::string_view key) &`<br>`decltype(auto) zcard(std::string_view key) &&`<br>`reply<std::int64_t> zcard(std::string_view key) const& requires std::same_as<surface_type, redis_executor>` | `ZCARD` |
| `reply<std::int64_t> zcount(std::string_view key, double min, double max) &`<br>`decltype(auto) zcount(std::string_view key, double min, double max) &&`<br>`reply<std::int64_t> zcount(std::string_view key, double min, double max) const& requires std::same_as<surface_type, redis_executor>` | `ZCOUNT`（闭区间；边界编码同 `zadd`） |

**游标迭代**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<redis_scan_result> scan(redis_scan_options options = {}) &`<br>`decltype(auto) scan(redis_scan_options options = {}) &&`<br>`reply<redis_scan_result> scan(redis_scan_options options = {}) const& requires std::same_as<surface_type, redis_executor>` | `SCAN cursor [MATCH p] [COUNT n]` |
| `reply<redis_hscan_result> hscan(std::string_view key, redis_scan_options options = {}) &`<br>`decltype(auto) hscan(std::string_view key, redis_scan_options options = {}) &&`<br>`reply<redis_hscan_result> hscan(std::string_view key, redis_scan_options options = {}) const& requires std::same_as<surface_type, redis_executor>` | `HSCAN` |
| `reply<redis_scan_result> sscan(std::string_view key, redis_scan_options options = {}) &`<br>`decltype(auto) sscan(std::string_view key, redis_scan_options options = {}) &&`<br>`reply<redis_scan_result> sscan(std::string_view key, redis_scan_options options = {}) const& requires std::same_as<surface_type, redis_executor>` | `SSCAN` |
| `reply<redis_zscan_result> zscan(std::string_view key, redis_scan_options options = {}) &`<br>`decltype(auto) zscan(std::string_view key, redis_scan_options options = {}) &&`<br>`reply<redis_zscan_result> zscan(std::string_view key, redis_scan_options options = {}) const& requires std::same_as<surface_type, redis_executor>` | `ZSCAN` |

**脚本**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<redis_value> eval(std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) &`<br>`decltype(auto) eval(std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) &&`<br>`reply<redis_value> eval(std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const& requires std::same_as<surface_type, redis_executor>` | `EVAL script numkeys keys… args…`；原样返回回复（错误回复不抛） |
| `reply<redis_value> eval_sha(std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) &`<br>`decltype(auto) eval_sha(std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) &&`<br>`reply<redis_value> eval_sha(std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const& requires std::same_as<surface_type, redis_executor>` | `EVALSHA`；原样返回回复（`NOSCRIPT` 以错误值返回） |
| `reply<std::string> script_load(std::string_view script) &`<br>`decltype(auto) script_load(std::string_view script) &&`<br>`reply<std::string> script_load(std::string_view script) const& requires std::same_as<surface_type, redis_executor>` | `SCRIPT LOAD`；返回 SHA1 |
| `reply<std::vector<bool>> script_exists(std::span<const std::string_view> sha1s) &`<br>`decltype(auto) script_exists(std::span<const std::string_view> sha1s) &&`<br>`reply<std::vector<bool>> script_exists(std::span<const std::string_view> sha1s) const& requires std::same_as<surface_type, redis_executor>` | `SCRIPT EXISTS`；空列表抛 `std::invalid_argument` |

**Pub/Sub 发布**

| 声明（`&` / `&&` / `const&` 三个生成重载） | 命令与语义 |
| --- | --- |
| `reply<std::int64_t> publish(std::string_view channel, std::string_view payload) &`<br>`decltype(auto) publish(std::string_view channel, std::string_view payload) &&`<br>`reply<std::int64_t> publish(std::string_view channel, std::string_view payload) const& requires std::same_as<surface_type, redis_executor>` | `PUBLISH`；返回接收者数 |

**可变参数重载**：以下模板把多个文本实参收集为 span 后转调对应 span 重载；`detail::redis_argument_pack` 要求实参个数大于零且每个实参（`arg_type&&`）可转换为 `std::string_view`，`detail::redis_pair_argument_pack` 另要求个数为偶数。`std::string` 临时对象安全——调用返回前已复制。span 不可转换为 `std::string_view`，因此不会误选这些重载。

| 声明（`&` / `&&` / `const&` 三个生成重载） | 实参约束 | 命令与转调 |
| --- | --- | --- |
| `template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> reply<std::vector<std::optional<std::string>>> mget(keys_type&&... keys) &`<br>`template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> decltype(auto) mget(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<keys_type...>) reply<std::vector<std::optional<std::string>>> mget(keys_type&&... keys) const&` | 至少 1 个 | `MGET`，转调 `mget(span)` |
| `template <typename... keys_type> requires (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) reply<std::int64_t> del(keys_type&&... keys) &`<br>`template <typename... keys_type> requires (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) decltype(auto) del(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)) reply<std::int64_t> del(keys_type&&... keys) const&` | 至少 2 个（单键用 `del(std::string_view)`） | `DEL`，转调 `del(span)` |
| `template <typename... keys_type> requires (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) reply<std::int64_t> unlink(keys_type&&... keys) &`<br>`template <typename... keys_type> requires (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2) decltype(auto) unlink(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && (detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)) reply<std::int64_t> unlink(keys_type&&... keys) const&` | 至少 2 个（单键用 `unlink(std::string_view)`） | `UNLINK`，转调 `unlink(span)` |
| `template <typename... args_type> requires detail::redis_pair_argument_pack<args_type...> reply<void> mset(args_type&&... args) &`<br>`template <typename... args_type> requires detail::redis_pair_argument_pack<args_type...> decltype(auto) mset(args_type&&... args) &&`<br>`template <typename... args_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_pair_argument_pack<args_type...>) reply<void> mset(args_type&&... args) const&` | 非零偶数个，按 键, 值, 键, 值… 交替 | `MSET`，转调 `mset(span<pair>)` |
| `template <typename... args_type> requires (detail::redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4) reply<std::int64_t> hset(std::string_view key, args_type&&... args) &`<br>`template <typename... args_type> requires (detail::redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4) decltype(auto) hset(std::string_view key, args_type&&... args) &&`<br>`template <typename... args_type> requires(std::same_as<surface_type, redis_executor> && (detail::redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)) reply<std::int64_t> hset(std::string_view key, args_type&&... args) const&` | 字段-值实参至少 4 个且为偶数（2 个用三参 `hset`） | `HSET`，转调 `hset(key, span<pair>)` |
| `template <typename... fields_type> requires detail::redis_argument_pack<fields_type...> reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, fields_type&&... fields) &`<br>`template <typename... fields_type> requires detail::redis_argument_pack<fields_type...> decltype(auto) hmget(std::string_view key, fields_type&&... fields) &&`<br>`template <typename... fields_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<fields_type...>) reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, fields_type&&... fields) const&` | 字段至少 1 个 | `HMGET`，转调 `hmget(key, span)` |
| `template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> reply<std::vector<std::string>> sinter(keys_type&&... keys) &`<br>`template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> decltype(auto) sinter(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<keys_type...>) reply<std::vector<std::string>> sinter(keys_type&&... keys) const&` | 至少 1 个 | `SINTER`，转调 `sinter(span)` |
| `template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> reply<std::vector<std::string>> sunion(keys_type&&... keys) &`<br>`template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> decltype(auto) sunion(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<keys_type...>) reply<std::vector<std::string>> sunion(keys_type&&... keys) const&` | 至少 1 个 | `SUNION`，转调 `sunion(span)` |
| `template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> reply<std::vector<std::string>> sdiff(keys_type&&... keys) &`<br>`template <typename... keys_type> requires detail::redis_argument_pack<keys_type...> decltype(auto) sdiff(keys_type&&... keys) &&`<br>`template <typename... keys_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<keys_type...>) reply<std::vector<std::string>> sdiff(keys_type&&... keys) const&` | 至少 1 个 | `SDIFF`，转调 `sdiff(span)` |
| `template <typename... sha1s_type> requires detail::redis_argument_pack<sha1s_type...> reply<std::vector<bool>> script_exists(sha1s_type&&... sha1s) &`<br>`template <typename... sha1s_type> requires detail::redis_argument_pack<sha1s_type...> decltype(auto) script_exists(sha1s_type&&... sha1s) &&`<br>`template <typename... sha1s_type> requires(std::same_as<surface_type, redis_executor> && detail::redis_argument_pack<sha1s_type...>) reply<std::vector<bool>> script_exists(sha1s_type&&... sha1s) const&` | 至少 1 个 | `SCRIPT EXISTS`，转调 `script_exists(span)` |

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

#### 6.1.7 批处理 `redis_batch<mode>`

**`enum class redis_batch_mode : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `pipeline` | 非事务流水线：一次租约、同一连接按序发送 |
| `transaction` | 以 `MULTI` / `EXEC` 包裹 |

| 别名 | 定义 |
| --- | --- |
| `redis_pipeline` | `redis_batch<redis_batch_mode::pipeline>` |
| `redis_transaction` | `redis_batch<redis_batch_mode::transaction>` |

`template <redis_batch_mode mode> class redis_batch final : public redis_command_set<redis_batch<mode>>` —— 由 `redis_executor::pipeline()` / `transaction()` 创建，继承创建它的句柄的 `operation_options` 与请求取消；类型化命令见 6.1.6。

| 声明 | 说明 |
| --- | --- |
| `redis_batch(const redis_batch&) = delete` | 不可拷贝（命令与能力登记只有一份） |
| `redis_batch& operator=(const redis_batch&) = delete` | 不可拷贝赋值 |
| `redis_batch(redis_batch&& other) noexcept` | 移动；转移命令与能力登记 |
| `redis_batch& operator=(redis_batch&&) = delete` | 不可移动赋值 |
| `redis_batch& command(std::span<const std::string_view> args) &` | 追加原始命令；pipeline 接受 `WAIT` / `WAITAOF`（需继承选项有 `timeout_` 或可停止令牌），其他阻塞命令、连接状态命令及事务内屏障抛 `std::invalid_argument` |
| `redis_batch&& command(std::span<const std::string_view> args) &&` | 同上，返回右值以继续链式调用 |
| `redis_batch& command(std::initializer_list<std::string_view> args) & = delete` | 拒绝花括号列表；改用可变参数或具名数组转 span |
| `redis_batch&& command(std::initializer_list<std::string_view> args) && = delete` | 同上（右值 batch） |
| `template <typename... args_type> requires detail::redis_argument_pack<args_type...> redis_batch& command(args_type&&... args) &` | 至少 1 个、每个可转 `std::string_view`；返回前复制参数 |
| `template <typename... args_type> requires detail::redis_argument_pack<args_type...> redis_batch&& command(args_type&&... args) &&` | 同上，返回右值以继续链式调用 |
| `task<std::vector<redis_value>> exec() &&` | 同步消费 batch 后返回 lazy 任务；按入队顺序返回原始回复；错误语义见 6.1.2 |
| `template <typename... results_type> task<std::tuple<...>> exec_as() &&` | 同步校验命令条数与各槽位静态类型键（`void` 命令映射为 `std::monostate`，`redis_value` 保留任意槽位未解码），执行后按入队顺序以零闭包分配函数指针逐槽解码返回 `std::tuple`；条数或类型不匹配立即抛 `std::invalid_argument` 且保留原 batch |
| `template <typename result_type> task<std::vector<...>> exec_each() &&` | 同构批次类型化执行与解码（`void` 命令产出 `std::vector<std::monostate>`）；槽位类型不匹配抛 `std::invalid_argument` 且保留原 batch |

- **消费后不可用**：`exec()` / `exec_as()` / `exec_each()` 成功消费之后（或能力过期后）再追加命令或再次执行抛 `std::logic_error`。

#### 6.1.8 执行器 `redis_executor`

`class redis_executor final : public redis_command_set<redis_executor>` —— 请求或独立客户端作用域内对 Redis 连接池的视图（类比 sqlx 的 Executor）；类型化命令见 6.1.6。

| 声明 | 说明 |
| --- | --- |
| `redis_executor(const redis_executor& other) noexcept` | 拷贝出同作用域的新句柄（登记新能力）；未声明移动构造，移动即拷贝 |
| `redis_executor& operator=(const redis_executor&) = delete` | 不可赋值 |
| `redis_executor with_options(operation_options options) const` | 派生句柄：其策略作用于每条类型化命令并被 `pipeline()` / `transaction()` / `subscription()` 继承；空令牌继承，提供的令牌替换用户取消；超时只能收紧；不能替换请求取消 |
| `const worker_ref& worker() const&` | 借用所属 worker（[`worker_ref`](ruvia-core.md#api-worker-ref-h)）；能力过期后抛 `std::logic_error` |
| `const worker_ref& worker() const&& = delete` | 禁止从临时句柄借用 |
| `task<redis_value> command(std::span<const std::string_view> args) const` | 原始池化命令；拒绝规则见 6.1.2；阻塞命令自动走阻塞池 |
| `task<redis_value> command(std::initializer_list<std::string_view> args) const = delete` | 拒绝花括号列表 |
| `task<redis_value> command(redis_compiled_command command) const` | 同步接管已编译命令后返回冷任务；已被取空的命令抛 `std::invalid_argument` |
| `template <typename... args_type> requires detail::redis_argument_pack<args_type...> task<redis_value> command(args_type&&... args) const` | 至少 1 个、每个可转 `std::string_view`；返回前复制参数 |
| `task<redis_value> eval_script(const redis_script& script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const` | 返回冷任务前共享脚本所有权并复制全部键 / 参数（实参只需活过本调用）；先发 `EVALSHA <sha1> <numkeys> keys… args…`，回复错误恰为 `NOSCRIPT` 或以 `NOSCRIPT ` 开头时改发 `EVAL <body>` 同参数重试一次，两次尝试共用本句柄选项决定的同一截止期。摘要与源码直接编码到发送缓冲，不复制到参数列表；Redis ORM 写入 / 删除复用同一主链。其他回复（含其他错误回复）原样返回；能力过期抛 `std::logic_error`，键与参数总数不可表示时抛 `std::length_error` |
| `task<redis_value> eval_script(const redis_script&, std::initializer_list<std::string_view>, std::span<const std::string_view> = {}) const = delete` | 拒绝花括号键列表（与 `command` 一致），改用具名数组或 `std::span` |
| `task<redis_value> eval_script(const redis_script&, std::span<const std::string_view>, std::initializer_list<std::string_view>) const = delete` | 拒绝花括号参数列表，理由同上 |
| `task<std::optional<redis_key_value>> blpop(std::string_view key, redis_block_wait wait) const` | 单键 `BLPOP`；阻塞池；超时返回 `std::nullopt`；结果 `key()` 为弹出所在键、`value()` 为元素 |
| `task<std::optional<redis_key_value>> blpop(std::span<const std::string_view> keys, redis_block_wait wait) const` | 多键 `BLPOP`；空列表抛 `std::invalid_argument`（`std::initializer_list<std::string_view>` 重载已删除） |
| `task<std::optional<redis_key_value>> brpop(std::string_view key, redis_block_wait wait) const` | 单键 `BRPOP` |
| `task<std::optional<redis_key_value>> brpop(std::span<const std::string_view> keys, redis_block_wait wait) const` | 多键 `BRPOP`；空列表抛 `std::invalid_argument`（`std::initializer_list<std::string_view>` 重载已删除） |
| `task<std::optional<std::vector<redis_stream_read_result>>> xread(std::span<const redis_stream_read_view> streams, redis_xread_options options = {}) const` | `XREAD [COUNT n] [BLOCK ms] STREAMS …`；`streams` 为空或任一 ID 为空时抛 `std::invalid_argument`；`std::initializer_list<redis_stream_read_view>` 重载已删除 |
| `task<std::optional<std::vector<redis_stream_read_result>>> xread_group(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, redis_xread_group_options options = {}) const` | `XREADGROUP GROUP g c [COUNT n] [BLOCK ms] [NOACK] STREAMS …`；除 `xread` 的约束外，`group` / `consumer` 须非空 |
| `redis_pipeline pipeline() const` | 新建 pipeline，继承本句柄选项 |
| `redis_transaction transaction() const` | 新建事务 batch |
| `redis_subscription subscription() const` | 新建独占 Pub/Sub 连接（首次订阅时打开），绑定本句柄作用域、令牌与超时；无可停止令牌且无有限超时抛 `std::invalid_argument` |
| `template <typename entity_type> redis_repository<entity_type> repository(const redis_search_mapping& mapping RUVIA_LIFETIMEBOUND) const` | 借用 `mapping` 的 ORM repository（见 [6.2](#api-redis-orm-h)）；mapping 须活过 repository；为其他实体创建的 mapping 抛 `std::invalid_argument` |
| `template <typename entity_type> redis_repository<entity_type> repository(redis_search_mapping&& mapping) const = delete` / `repository(const redis_search_mapping&& mapping) const = delete` | 拒绝临时 mapping，防止悬空借用 |
| `template <typename entity_type> redis_repository<entity_type> repository() const` | 使用实体的无索引共享默认映射，只适合按主键读写 |

#### 6.1.9 Pub/Sub 类型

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
| `const redis_pubsub_confirmation* confirmation() const& noexcept` | 是确认时非空 |
| `const redis_pubsub_confirmation* confirmation() const&& = delete` | 禁止从临时事件取指针 |
| `const redis_pubsub_message* message() const& noexcept` | 是消息时非空 |
| `const redis_pubsub_message* message() const&& = delete` | 同上 |

线上 `message` / `pmessage` 与确认格式见 [Redis Pub/Sub 推送格式](https://redis.io/docs/latest/develop/pubsub/#format-of-pushed-messages)。

**`redis_subscription`** —— 一条专用 Pub/Sub 连接，由 `redis_executor::subscription()` 创建；频道与模式在其上多路复用。

| 声明 | 说明 |
| --- | --- |
| `redis_subscription(const redis_subscription&) = delete` | 不可拷贝：一条独占连接只有一个所有者 |
| `redis_subscription& operator=(const redis_subscription&) = delete` | 不可拷贝赋值 |
| `redis_subscription(redis_subscription&&) = delete` | 不可移动：在途任务与能力登记借用其固定地址 |
| `redis_subscription& operator=(redis_subscription&&) = delete` | 不可移动赋值 |
| `~redis_subscription()` | 关闭连接；带在途操作销毁会终止进程 |
| `task<void> subscribe(std::span<const std::string_view> channels) &` | `SUBSCRIBE`；名称列表须非空、二进制安全；只写出命令，确认经 `read()` 到达 |
| `task<void> subscribe(std::span<const std::string_view>) && = delete` | 禁止在临时订阅上发起（任务会借用已销毁的订阅） |
| `task<void> psubscribe(std::span<const std::string_view> patterns) &` | `PSUBSCRIBE`；列表须非空 |
| `task<void> psubscribe(std::span<const std::string_view>) && = delete` | 同上限制 |
| `task<void> unsubscribe(std::span<const std::string_view> channels = {}) &` | `UNSUBSCRIBE`；空列表退订该连接的全部频道 |
| `task<void> unsubscribe(std::span<const std::string_view> = {}) && = delete` | 同上限制 |
| `task<void> punsubscribe(std::span<const std::string_view> patterns = {}) &` | `PUNSUBSCRIBE`；空列表退订全部模式 |
| `task<void> punsubscribe(std::span<const std::string_view> = {}) && = delete` | 同上限制 |
| `template <typename... channels_type> requires detail::redis_argument_pack<channels_type...> task<void> subscribe(channels_type&&... channels) &` | 至少 1 个、每个可转 `std::string_view`；转调 span 重载 |
| `template <typename... channels_type> requires detail::redis_argument_pack<channels_type...> task<void> subscribe(channels_type&&...) && = delete` | 禁止在临时订阅上发起 |
| `template <typename... patterns_type> requires detail::redis_argument_pack<patterns_type...> task<void> psubscribe(patterns_type&&... patterns) &` | 同上约束 |
| `template <typename... patterns_type> requires detail::redis_argument_pack<patterns_type...> task<void> psubscribe(patterns_type&&...) && = delete` | 禁止在临时订阅上发起 |
| `template <typename... channels_type> requires detail::redis_argument_pack<channels_type...> task<void> unsubscribe(channels_type&&... channels) &` | 同上约束 |
| `template <typename... channels_type> requires detail::redis_argument_pack<channels_type...> task<void> unsubscribe(channels_type&&...) && = delete` | 禁止在临时订阅上发起 |
| `template <typename... patterns_type> requires detail::redis_argument_pack<patterns_type...> task<void> punsubscribe(patterns_type&&... patterns) &` | 同上约束 |
| `template <typename... patterns_type> requires detail::redis_argument_pack<patterns_type...> task<void> punsubscribe(patterns_type&&...) && = delete` | 禁止在临时订阅上发起 |
| `task<std::optional<redis_pubsub_event>> read(operation_options operation = {}) &` | 读取下一个确认或消息；语义见下 |
| `task<std::optional<redis_pubsub_event>> read(operation_options = {}) && = delete` | 禁止在临时订阅上读取（事件借用订阅的当前回复） |
| `void abort() noexcept` | 立即关闭连接；等待中的 `read()` 以 `std::nullopt` 完成 |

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

#### 6.1.10 独立客户端 `redis_client`

仅 `RUVIA_ENABLE_REDIS`（头内 `#ifdef`）。一个绑定单个 [`event_loop`](ruvia-core.md#api-event-loop-h) 的 Redis 客户端，独立于 HTTP 与 `application`。

| 声明 | 说明 |
| --- | --- |
| `redis_client(event_loop loop, const redis_config& config)` | 同步校验并拥有配置，不发起网络 I/O；非法配置抛 `std::invalid_argument` |
| `~redis_client()` | 请求关闭 |
| `redis_client(const redis_client&) = delete` | 不可拷贝：客户端拥有连接池与能力作用域 |
| `redis_client& operator=(const redis_client&) = delete` | 不可拷贝赋值 |
| `redis_client(redis_client&&) = delete` | 不可移动：句柄与在途操作绑定其身份 |
| `redis_client& operator=(redis_client&&) = delete` | 不可移动赋值 |
| `task<void> connect(operation_options options = {}) &` | 建立全部常规连接（DNS、TCP/TLS、`AUTH`、`SELECT`）；lazy、单次启动、worker 亲和；相对预算自被等待时开始 |
| `task<void> connect(operation_options = {}) && = delete` | 禁止在临时客户端上建连 |
| `redis_executor redis() const& RUVIA_LIFETIMEBOUND` | 返回句柄（每次调用登记一个无分配能力）；不带操作选项，以客户端生命周期令牌作默认取消；未连接或不在绑定循环上抛 `std::logic_error` |
| `redis_executor redis() const&& = delete` | 禁止从临时客户端取句柄 |
| `void request_stop() noexcept` | 立即、非阻塞、线程安全地请求停止 |
| `task<void> shutdown() &` | 在绑定循环上等待：取消并等待全部已启动操作，退休能力作用域 |
| `task<void> shutdown() && = delete` | 禁止在临时客户端上关闭 |
| `const worker_ref& worker() const& noexcept` | 绑定的 worker |
| `const worker_ref& worker() const&& = delete` | 禁止从临时客户端借用 |

#### 6.1.11 宿主集成自由函数（`use_redis` / `bind_redis` / `redis`）

| 声明 | 说明 |
| --- | --- |
| `application& use_redis(application& app, redis_registration_config / redis_config / std::nullptr_t)`<br>`test_app& use_redis(test_app& app, redis_registration_config / redis_config / std::nullptr_t)`<br>`auto use_redis(redis_registration_config / redis_config / std::nullptr_t) noexcept` | 在停机态 [`application`](ruvia-web.md#api-app-h) 或 [`test_app`](ruvia-web.md#api-test-app-h) 上注册/清空 Worker 本地 Redis 连接池（单参重载返回供 `.install(...)` 消费的临时安装器）；右值宿主 `= delete` |
| `router& bind_redis(router& target, std::string_view alias, const redis_client& client)`<br>`test_app& bind_redis(test_app& target, std::string_view alias, const redis_client& client)`<br>`auto bind_redis(std::string_view alias, const redis_client& client) noexcept` | 将独立 `redis_client` 按别名借用给 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h)（双参重载返回供 `.install(...)` 消费的临时安装器）；客户端须同 Worker 且晚于宿主关闭；右值目标与右值客户端均 `= delete` |
| `template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host)`<br>`template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`context`](ruvia-web.md#api-context-h)、[`request_stream`](ruvia-web.md#api-request-stream-h) 或 [`web_worker_context`](ruvia-web.md#api-web-worker-h) 获取当前 Worker 本地 `redis_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-redis-orm-h"></a>

### 6.2 `"ruvia/redis_orm.h"` —— RediSearch HASH 实体 ORM

源码：[../ruvia-db/include/ruvia/redis_orm.h](../ruvia-db/include/ruvia/redis_orm.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（头仅在该选项下安装）。
示例：[../examples/redis_orm.cpp](../examples/redis_orm.cpp)。

#### 6.2.1 定位要点

- **存储布局**：实体存为 HASH，键为 `ruvia:orm:<hex(prefix)>:<主键>`（`prefix` 为 `redis_entity_base` / `RUVIA_REDIS_ENTITY` 键前缀的小写十六进制编码）；RediSearch 索引名为 `<prefix>:idx`。
- **保留字段**：HASH 中 `__ruvia_entity = "1"` 标记实体归属；索引列另写 `__ruvia_present_<列>`（存在标记）与 TAG 影子字段；实体列名不得以 `__ruvia_` 开头。
- **前缀单一来源**：前缀只来自实体宿主（`redis_entity_base` / `RUVIA_REDIS_ENTITY`）；`redis_repository_config` 只描述索引列。
- **映射复用**：启动期以 `redis_search_mapping::create<Entity>(config)` 构建一次并长期持有，请求内 `ruvia::redis(c).repository<Entity>(mapping)` 借用；不需要连接即可编译查询。
- **显式建索引**：获取 repository 从不建索引；`create_index()` 须显式调用（通常启动时一次），已存在时由 Redis 报错。
- **脚本写入**：`insert` / `upsert` / `update` / 删除由原子 Lua 脚本执行，先发 `EVALSHA`，收到 `NOSCRIPT` 后在同一操作超时与取消边界内以 `EVAL` 正文重试；脚本先校验后写入。
- **分页**：FT.SEARCH 总是分页；`find()` / `find_and_count()` 未设 `limit_` 时返回 `offset_` 之后 `redis_find_default_limit`（100）条。见 [FT.SEARCH](https://redis.io/docs/latest/commands/ft.search/)。
- **数值精度**：RediSearch NUMERIC 字段是 double；谓词字面量与写入 NUMERIC 索引列的值必须有限且绝对值不超过 2^53−1（`9007199254740991`），否则抛 `std::invalid_argument`。写入和查询都先将 `float` 精确提升为 `double`，不窄化 `double`。升级后须用 ORM 重写旧版写入的 `float` 数值索引列；单独重建索引不会更新 HASH 中的旧数值文本。

#### 6.2.2 使用指引

```cpp
#include "ruvia/redis_orm.h"

RUVIA_REDIS_ENTITY(cached_user, "user",
    RUVIA_REDIS_COLUMN(id, std::string, ruvia::redis_column_options{.primary_key_ = true}),
    RUVIA_REDIS_COLUMN(role, std::string),
    RUVIA_REDIS_COLUMN(score, std::int64_t),
    RUVIA_REDIS_COLUMN(bio, std::string, ruvia::redis_column_options{.nullable_ = true})
);

const ruvia::redis_search_mapping& cached_user_mapping() {
    static const auto mapping = ruvia::redis_search_mapping::create<cached_user>({
        .indexes_ = {
            {.column_ = "role", .kind_ = ruvia::redis_index_kind::tag},
            {.column_ = "score", .kind_ = ruvia::redis_index_kind::numeric, .sortable_ = true},
        },
    });
    return mapping;
}

auto repo = ruvia::redis(c).repository<cached_user>(cached_user_mapping());
co_await repo.create_index();                                   // 启动时一次

cached_user user;
user.set<"id">("42").set<"role">("admin").set<"score">(90).set_null<"bio">();
co_await repo.insert(user, {.ttl_ = std::chrono::minutes(10)});

auto rows = co_await repo.find({
    .where_ = (cached_user::column<"role">() == "admin") && (cached_user::column<"score">() >= 80),
    .order_ = cached_user::column<"score">().desc(),
    .limit_ = 20,
});
auto one = co_await repo.find_first({.where_ = cached_user::column<"id">() == "42"});  // 主键直读 HGETALL
cached_user changes;                                           // set() 在右值实体上被删除
changes.set<"score">(95);
co_await repo.update_by_id("42", changes);
```

- **主键直达**：`find_first` / `exists` 在无 `order_` / `offset_` / `limit_` 且 `where_` 恰为 `主键 == 字面量` 时直接 `HGETALL` / `EXISTS`，不需要索引；`update_by_id`、`delete_by_id`、`expire_by_id`、`ttl_by_id` 直接接收受类型约束的主键值（字符串或整型），空/含 NUL 字符串或越界整数抛 `std::invalid_argument`。
- **默认映射**：`repository<Entity>()` 使用无索引的共享映射，只适合按主键读写；在其上查询未索引列抛 `std::invalid_argument`，`create_index()` 抛 `std::invalid_argument`。
- **离线编译**：`mapping.compile_find(options)` / `compile_create_index()` / `compile_drop_index()` 产出 `redis_compiled_command`，可交 `redis_executor::command(std::move(command))` 执行，或用 `arguments()` / `take_arguments()` 交给其他驱动。

```cpp
auto command = cached_user_mapping().compile_find({.where_ = cached_user::column<"role">() == "admin"});
auto reply = co_await redis.command(std::move(command));
```

**谓词与索引种类**

| 索引种类 | 允许的列类型 | 支持的谓词 | 排序 |
| --- | --- | --- | --- |
| `tag` | 字符串、`bool` | `==`、`!=`、`in`、`not_in`、`is_null`、`is_not_null`；值区分大小写、二进制安全的精确匹配；字面量类型须与列一致（字符串列配字符串、`bool` 列配 `bool`） | `sortable_ = true` 时可排序 |
| `numeric` | 整数、`float`、`double` | `==`、`!=`、`<`、`<=`、`>`、`>=`、`between`（闭区间）、`in`、`not_in`、`is_null`、`is_not_null` | `sortable_ = true` 时可排序 |
| `text` | 字符串 | 仅 `is_null` / `is_not_null`；其他比较与 `in` 抛 `std::invalid_argument` | `sortable_ = true` 时可排序 |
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
| `update` | 不写入 | 只写入 `changes` 中已设置的列 | 存在为 `1`，否则 `0` |
| `delete_by` / `remove` | — | `DEL` | 删除为 `1`，不存在为 `0` |

- **列状态**：已设置为值的列写入（同时更新存在标记与 TAG 影子）；已设置为 null 的可空列删除该字段；未设置（unset）的列保持不变。
- **主键不可改**：`update` 的 `changes` 若设置了主键且与谓词主键不同，抛 `std::invalid_argument`。
- **归属保护**：目标键不是 HASH 或缺少 `__ruvia_entity` 标记时脚本拒绝，抛 `redis_error(command_failed)`；缺少必需列同样以 `redis_error(command_failed)` 报告。
- **TTL**：`redis_write_options::ttl_` 在写入后 `PEXPIRE`；`persist_` 在写入后 `PERSIST`；两者都缺省时保留现有 TTL（新实体为持久）；未发生写入（如 `insert` 遇已存在）时不改变 TTL。

**读取解码**：HASH 缺少实体标记、字段重复、必需列缺失、存储主键与键不符抛 `redis_error(protocol_error)`；标量文本无法转换抛 [`conversion_error`](#api-entity-storage-h)；`find` 在索引匹配与加载之间过期的文档被跳过，因此一页可能少于 `limit`。

#### 6.2.3 实体宿主与宏

**`RUVIA_REDIS_COLUMN(name, value_type, ...)`** —— 展开为 `::ruvia::redis_column<::ruvia::fixed_string{#name}, value_type [, options]>`；`name` 为不加引号的标识符（字符串化为列名），可选第三参数是 `redis_column_options` 常量表达式。

**`template <typename derived_type, fixed_string prefix, typename... columns> class redis_entity_base : public entity_owner<derived_type, entity_value_storage<columns...>>`** —— Redis 实体的零开销 CRTP 宿主；`struct name final : redis_entity_base<name, "prefix", columns...> {};` 即满足 `redis_entity`，可直接用于 `redis_search_mapping::create` 与 `redis_repository`。值接口（`get` / `take` / `set` / `set_null` / `reset` / `is_set` / `is_null` / `has_value`）、`clone()`、`column_index` / `column_name` 与 `columns_type` 继承自 [`entity_owner`](#api-entity-storage-h)；`set` 检查整数范围与有限浮点溢出，整数列不隐式接受浮点，失败时保留原值与 unset/null 状态。

| 成员 | 说明 |
| --- | --- |
| `using redis_entity_type = derived_type` | Redis 实体标识（`redis_entity` 概念检查用） |
| `static constexpr std::string_view key_prefix() noexcept` | `prefix` 原文 |
| `template <fixed_string field_name> static constexpr redis_field_reference<derived_type, field_name> column() noexcept` | 类型安全字段引用，用于谓词与排序 |

**`RUVIA_REDIS_ENTITY(name, key_prefix, ...)`** —— 展开为 `struct name final : ::ruvia::redis_entity_base<name, ::ruvia::fixed_string{key_prefix}, __VA_ARGS__> {};`，`key_prefix` 为字符串字面量，可变参数为一个或多个 `RUVIA_REDIS_COLUMN(...)`。

- **组合约束**（编译期）：每个列参数必须是 `redis_column` 描述符；恰好一个主键列；列名唯一；列类型须为 Redis 标量。
- **运行期约束**（`redis_search_mapping::create` 时）：前缀非空且不含 NUL；列名不得以 `__ruvia_` 开头。
- **放置位置**：在命名空间作用域使用，宏展开以 `};` 结束。
- **所有权**：实体禁止拷贝（`= delete`），提供移动构造、移动赋值与 `clone() const`；行集合为 [`entity_rows<Entity>`](#api-entity-storage-h)。

#### 6.2.4 列描述

**`redis_column_options`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `primary_key_` | `bool` | `false` | 主键列；须非空且为字符串、`uuid`、`RUVIA_ENUM` 或整数类型 |
| `nullable_` | `bool` | `false` | 可空列：允许 `set_null`，缺失字段解码为 null；非空列为写入必需列 |

**`template <fixed_string field_name, typename t_type, redis_column_options options_type = {}> struct redis_column final`**

| 成员 | 说明 |
| --- | --- |
| `static constexpr auto name = field_name` | 列名（[`fixed_string`](ruvia-http.md#api-fixed-string-h)） |
| `using value_type = t_type` | 值类型 |
| `static constexpr auto options = options_type` | 列选项 |

- **允许的值类型**（`static_assert`）：`std::string`、[`ruvia::string`](ruvia-http.md#api-model-value-h)、`ruvia::bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符类整数、`float`、`double`。
- **主键约束**（`static_assert`）：主键列须为字符串、`uuid`、`RUVIA_ENUM` 或整数且不可空。
- **线上编码**：`bool` 存 `"1"` / `"0"`；整数为十进制；浮点以 `max_digits10` 有效位通用格式编码，非有限值抛 `redis_error(protocol_error)`；`uuid` / `decimal` / 日期时间戳 / `RUVIA_ENUM` 以规范文本编码，`ruvia::bytes` 原样存储二进制安全字节。

#### 6.2.5 谓词与排序

**`redis_predicate`** —— 拥有型过滤树；字面量文本在构建时复制，谓词可活得比构建它的字符串更久；编译结果独立拥有全部参数。

| 声明 | 说明 |
| --- | --- |
| `redis_predicate() noexcept = default` | 空谓词（`find` 时匹配全部，查询为 `*`） |
| `redis_predicate(const redis_predicate& other)` | 拷贝构造（深拷贝） |
| `redis_predicate& operator=(const redis_predicate& other)` | 拷贝赋值（深拷贝） |
| `redis_predicate(redis_predicate&&) noexcept = default` | 移动构造 |
| `redis_predicate& operator=(redis_predicate&&) noexcept = default` | 移动赋值 |
| `bool empty() const noexcept` | 是否为空 |
| `redis_predicate& and_where(const redis_predicate& other) RUVIA_LIFETIMEBOUND` | 与 `other` 取 AND；自身为空时变为 `other` 的拷贝；`other` 为空抛 `std::invalid_argument` |
| `redis_predicate& or_where(const redis_predicate& other) RUVIA_LIFETIMEBOUND` | 取 OR；空值规则同上 |
| `friend redis_predicate operator&&(redis_predicate left, const redis_predicate& right)` | AND；任一侧为空抛 `std::invalid_argument` |
| `friend redis_predicate operator\|\|(redis_predicate left, const redis_predicate& right)` | OR；任一侧为空抛 `std::invalid_argument` |
| `redis_predicate operator!() const` | 取反；空谓词抛 `std::invalid_argument` |

**`template <typename entity_type, fixed_string name> class redis_field_reference final`** —— 由 `Entity::column<"name">()` 取得；`entity_type` 须为 `redis_entity` 实体、`name` 须为其列（`static_assert`）。

谓词实参须满足 `detail::redis_predicate_argument`（能构造 Redis 字面量）：`nullptr`、`std::string_view`、`const char*`（空指针抛 `std::invalid_argument`）、`std::string`、`ruvia::string`、`bool`、非字符类整数、浮点。

| 声明 | 说明 |
| --- | --- |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator==(value_type&& value) const` | 等于 |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator!=(value_type&& value) const` | 不等于 |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator<(value_type&& value) const` | 小于（仅 NUMERIC） |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator<=(value_type&& value) const` | 小于等于（仅 NUMERIC） |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator>(value_type&& value) const` | 大于（仅 NUMERIC） |
| `template <detail::redis_predicate_argument value_type> redis_predicate operator>=(value_type&& value) const` | 大于等于（仅 NUMERIC） |
| `redis_predicate is_null() const` | 字段缺失（等价 `== nullptr`） |
| `redis_predicate is_not_null() const` | 字段存在（等价 `!= nullptr`） |
| `template <detail::redis_predicate_argument lower_type, detail::redis_predicate_argument upper_type> redis_predicate between(lower_type&& lower, upper_type&& upper) const` | 闭区间；仅 NUMERIC 索引列，`nullptr` 边界抛 `std::invalid_argument` |
| `template <typename value_type> requires detail::redis_predicate_argument<const value_type&> redis_predicate in(std::span<const value_type> values) const` | 属于列表 |
| `template <typename value_type> requires detail::redis_predicate_argument<const value_type&> redis_predicate in(std::initializer_list<value_type> values) const` | 同上（花括号列表；构建时立即复制） |
| `template <typename value_type> requires detail::redis_predicate_argument<const value_type&> redis_predicate not_in(std::span<const value_type> values) const` | 不属于列表（且字段存在） |
| `template <typename value_type> requires detail::redis_predicate_argument<const value_type&> redis_predicate not_in(std::initializer_list<value_type> values) const` | 同上（花括号列表） |
| `redis_order_term asc() const noexcept` | 升序排序键 |
| `redis_order_term desc() const noexcept` | 降序排序键 |

**`redis_order_term`** —— 只由 `redis_field_reference::asc()` / `desc()` 创建。

| 声明 | 说明 |
| --- | --- |
| `std::string_view column() const noexcept` | 排序列名 |
| `order_direction direction() const noexcept` | 方向（[`order_direction`](#api-entity-storage-h)） |

#### 6.2.6 查询、索引与写入配置

**`inline constexpr std::uint64_t redis_find_default_limit = 100`** —— 未设 `limit_` 时的页大小。

**`redis_find_options`** —— Redis 过滤与分页（无 SQL 关系、锁或缓存选项）。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `where_` | `redis_predicate` | `{}` | 过滤条件；空为全部 |
| `order_` | `std::optional<redis_order_term>` | `{}` | 排序键（须为可排序索引列） |
| `offset_` | `std::optional<query_row_count>` | `{}` | 跳过条数；缺省为 0 |
| `limit_` | `std::optional<query_row_count>` | `{}` | 页大小；缺省为 `redis_find_default_limit` |

- **范围**：`offset_` / `limit_` 使用 [`query_row_count`](#api-entity-storage-h)（`0..INT64_MAX`，构造时检查）。

**`enum class redis_index_kind : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `none` | 未索引（仅内部表示；作为 `redis_index_config::kind_` 抛 `std::invalid_argument`） |
| `tag` | TAG（`CASESENSITIVE`）；值以十六进制影子字段索引，精确匹配 |
| `text` | TEXT 全文字段；谓词只支持存在性测试 |
| `numeric` | NUMERIC 字段 |

**`redis_index_config`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `column_` | `borrowed_text` | `{}` | 实体列名；须存在、唯一、仅含 `[A-Za-z0-9_]` |
| `kind_` | `redis_index_kind` | `redis_index_kind::tag` | 索引种类；须与列类型相容（见 6.2.2） |
| `sortable_` | `bool` | `false` | 是否可用于 `order_` |

**`redis_repository_config`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `indexes_` | `std::vector<redis_index_config>` | 空 | 索引列；键前缀只来自实体宿主 `key_prefix()` |

**`enum class redis_search_mode : std::uint8_t`**

| 枚举值 | 说明 |
| --- | --- |
| `rows` | 普通分页查询：`LIMIT offset (limit_ 或 100)` |
| `first` | 页大小封顶为 1 |
| `count` | 只计数：`LIMIT 0 0`，校验全部选项但忽略分页 |

**`redis_write_options`** —— 缺省保留现有 TTL；新实体为持久。

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `ttl_` | `std::optional<std::chrono::milliseconds>` | `{}` | 写入后 `PEXPIRE`；须为正且不超过 2^53−1 毫秒，且不可与 `persist_` 同用，否则抛 `std::invalid_argument` |
| `persist_` | `bool` | `false` | 写入后 `PERSIST` 清除 TTL |

**`redis_write_result`**

| 声明 | 说明 |
| --- | --- |
| `explicit constexpr redis_write_result(std::uint64_t affected_entities) noexcept` | 构造 |
| `constexpr std::uint64_t affected_entities() const noexcept` | 受影响实体数（0 或 1，见 6.2.2 写入语义） |

#### 6.2.7 `redis_search_mapping`

已校验、拥有型的实体索引配置；不需要连接、worker、`context` 或 `application`。

| 声明 | 说明 |
| --- | --- |
| `template <typename entity_type> requires redis_entity<entity_type> static redis_search_mapping create(const redis_repository_config& config = {})` | 约束：`entity_type` 满足 `redis_entity`（`redis_entity_base` 派生宿主，含 `RUVIA_REDIS_ENTITY`）。校验前缀与索引列（未知列、重复列、非安全标识符、种类与列类型不符、列名以 `__ruvia_` 开头）并抛 `std::invalid_argument` |
| `redis_search_mapping(const redis_search_mapping& other)` | 拷贝构造（深拷贝） |
| `redis_search_mapping& operator=(const redis_search_mapping& other)` | 拷贝赋值（深拷贝） |
| `redis_search_mapping(redis_search_mapping&&) noexcept = default` | 移动；被移出的 mapping 再使用抛 `std::logic_error` |
| `redis_search_mapping& operator=(redis_search_mapping&& other) noexcept` | 移动赋值（交换内容） |
| `redis_compiled_command compile_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows) const` | 编译 `FT.SEARCH <prefix>:idx <query> LIMIT … [SORTBY col ASC\|DESC] DIALECT 2`；谓词/排序误用抛 `std::invalid_argument` |
| `redis_compiled_command compile_create_index() const` | 编译 `FT.CREATE <prefix>:idx ON HASH PREFIX 1 ruvia:orm:<hex(prefix)>: SCHEMA …`；没有索引列抛 `std::invalid_argument` |
| `redis_compiled_command compile_drop_index() const` | 编译 `FT.DROPINDEX <prefix>:idx`；只删除索引，从不删除文档 |

- **参数寿命**：编译结果独立拥有全部参数字节，不借用配置、谓词或 mapping。
- **Redis Search 兼容性**：`FT.CREATE` 可能把后一个 HASH 字段名当作前一列的选项（例如 Redis 8.10.3 中的 `sortable`）。需要建索引的实体列应避开 `SCHEMA` 字段选项名；`AS` 别名不能消除原始字段名的歧义。

#### 6.2.8 `redis_repository<entity_type>`

由 `redis_executor::repository<Entity>(mapping)` / `repository<Entity>()` 创建（见 [6.1.8](#api-redis-executor-h)）；`entity_type` 须满足 `redis_entity`（`static_assert`）。repository 绑定所属 worker 的操作作用域并借用 mapping；作用域结束后调用抛 `std::logic_error`。全部操作方法为 `const`，返回 lazy `task`，失败语义同 [6.1.2 错误模型](#api-redis-executor-h)。

| 声明 | 说明 |
| --- | --- |
| `redis_repository(const redis_repository&) = delete` | 不可拷贝：每个 repository 持有一份作用域登记 |
| `redis_repository& operator=(const redis_repository&) = delete` | 不可拷贝赋值 |
| `redis_repository(redis_repository&& other) noexcept` | 移动：转移能力登记与借用的 mapping |
| `redis_repository& operator=(redis_repository&&) = delete` | 不可移动赋值 |
| `task<redis_write_result> insert(const entity_type& entity, redis_write_options options = {}) const` | 仅在不存在时创建；实体须有非空主键（否则抛 `std::invalid_argument`） |
| `task<redis_write_result> upsert(const entity_type& entity, redis_write_options options = {}) const` | 创建或更新已设置的列 |
| `template <typename id_type> task<redis_write_result> update_by_id(const id_type& id, const entity_type& changes, redis_write_options options = {}) const` | 按主键值更新已存在实体（`id_type` 须匹配主键文本或整型） |
| `task<entity_rows<entity_type>> find(const redis_find_options& options = {}) const` | 一页实体（`rows` 模式） |
| `task<std::optional<entity_type>> find_first(const redis_find_options& options = {}) const` | 首个匹配；主键直达时 `HGETALL`，否则 `first` 模式 |
| `task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const redis_find_options& options = {}) const` | 一页实体与匹配总数（总数不受分页影响） |
| `task<std::uint64_t> count(const redis_find_options& options = {}) const` | 匹配总数（`count` 模式） |
| `task<bool> exists(const redis_find_options& options = {}) const` | 是否存在匹配；主键直达时 `EXISTS` |
| `template <typename id_type> task<redis_write_result> delete_by_id(const id_type& id) const` | 按主键值删除 |
| `task<redis_write_result> remove(const entity_type& entity) const` | 按实体主键删除 |
| `template <typename id_type> task<bool> expire_by_id(const id_type& id, std::chrono::seconds ttl) const` | 按主键值 `EXPIRE`；非正 `ttl` 抛 `std::invalid_argument`；键不存在为 `false` |
| `template <typename id_type> task<redis_ttl> ttl_by_id(const id_type& id) const` | 按主键值 `PTTL`，返回 [`redis_ttl`](#api-redis-executor-h) |
| `task<void> create_index() const` | 执行 `compile_create_index()`；服务端错误回复（包括索引已存在）抛 `redis_error(command_failed)` |
| `task<void> drop_index() const` | 执行 `compile_drop_index()`，保留文档 |

<a id="api-redis-config-h"></a>

### 6.3 `"ruvia/redis_config.h"` —— Redis 连接池配置叶子头

源码：[../ruvia-db/include/ruvia/redis_config.h](../ruvia-db/include/ruvia/redis_config.h)

编译门槛：仅 `RUVIA_ENABLE_REDIS`（[`"ruvia/redis_executor.h"`](#api-redis-executor-h) 包含本头；仅需配置类型的调用方可单独包含本头而不引入完整执行器与命令表）。

**`struct redis_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `host_` | `std::string` | `"127.0.0.1"` | 经校验的不带方括号的传输主机；DNS 名可保留一个结尾点；非 IP 字面量在事件循环阻塞池上解析 |
| `port_` | [`port_number`](ruvia-http.md#api-ip-address-h) | `6379` | 窄化前检查范围；必须非零 |
| `username_` | `std::string` | 空 | ACL 用户名；非空时连接后发送 `AUTH` |
| `password_` | `std::string` | 空 | 口令；非空时连接后发送 `AUTH` |
| `tls_` | [`client_tls_config`](ruvia-web.md#api-client-transport-config-h) | `{}` | 出站 TLS 配置 |
| `database_` | `std::uint32_t` | `0` | 逻辑库编号；非零时连接后 `SELECT` |
| `pool_size_per_worker_` | `std::size_t` | `4` | 每 worker 常规连接数；必须大于零；每条普通命令或显式 pipeline/transaction 批次在其持续期间独占一条池化连接租约 |
| `blocking_pool_size_per_worker_` | `std::size_t` | `1` | 每 worker 阻塞池连接数（同别名下独立、懒建连）；必须大于零 |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 一个截止期统一覆盖 DNS、凭据／默认 CA 准备、TCP/TLS 建立、`AUTH` 与 `SELECT`；`std::nullopt` 关闭 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 常规池上整条逻辑命令或整个 pipeline（写出与全部回复读取）的总期限，不按 I/O 等待重启；启动命令取两者较早者；阻塞池不继承；`std::nullopt` 关闭 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 获取连接槽的期限；`std::nullopt` 关闭 |
| `max_reply_bytes_` | `std::optional<std::size_t>` | `64 * 1024 * 1024` | 单个回复字节上限；`std::nullopt` 关闭；配置值必须大于零 |
| `max_array_depth_` | `std::size_t` | `64` | 回复数组嵌套深度上限；必须大于零 |
| `tcp_` | [`client_tcp_config`](ruvia-web.md#api-client-transport-config-h) | `{.keep_alive_ = tcp_keep_alive_policy::system_default}` | TCP 选项 |
| `subscription_ping_interval_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 订阅连接在 `read()` 等待期间的空闲探活间隔（语义见 6.1.2 Pub/Sub）；`std::nullopt` 关闭；配置值必须大于零 |

- **校验时机**：构造 `redis_client` 或注册别名时校验；端口为零、池大小为零、配置的超时/字节上限/深度/探活间隔非正抛 `std::invalid_argument`。
- **超时类型**：`timeout_duration` 见 [ruvia-core.md#api-timeout-duration-h](ruvia-core.md#api-timeout-duration-h)。

**`struct redis_registration_config final`**（传给 `ruvia::use_redis(app, config)`）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | 连接池别名 |
| `config_` | `redis_config` | `{}` | 连接池配置 |

<a id="api-redis-session-h"></a>

### 6.4 `"ruvia/redis_session.h"` —— Redis Session 存储与中间件

源码：[../ruvia-db/include/ruvia/redis_session.h](../ruvia-db/include/ruvia/redis_session.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/session.h"`](ruvia-web.md#api-session-h)）。
示例：[../examples/sessions.cpp](../examples/sessions.cpp)。

#### 6.4.1 定位要点

- **职责分离**：[`"ruvia/session.h"`](ruvia-web.md#api-session-h) 不含任何 Redis 依赖，仅提供通用 `session_store`、`run_session` 与 `session_middleware`；本头提供开箱即用的 Redis 后端工厂 `make_redis_session_store` 与按需解析 Worker Redis 能力的 `redis_session_middleware`。
- **per-worker 绑定**：`redis_session_middleware` 内部通过 `run_session` 在每个请求上按需调用 `ruvia::redis(c, config.redis_alias_)` 解析当前 Worker 本地 Redis 连接池，适用于 `RUVIA_CONTROLLER_GROUP`、路由修饰器、`application::use<redis_session_middleware>(...)` 与 `router::use<redis_session_middleware>(...)`。

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"

class session_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/session", ruvia::redis_session_middleware)
    RUVIA_ROUTES_BEGIN(session_controller)
    RUVIA_GET("/", read);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> read(ruvia::context& c) {
        co_return c.text(c.session().payload());
    }
};
```

#### 6.4.2 配置、工厂与中间件

**`struct redis_session_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `redis_alias_` | `std::string` | `"default"` | Worker 本地 Redis 连接池别名 |
| `key_prefix_` | `std::string` | `"sess:"` | Redis 键前缀（不得为空） |
| `session_` | [`session_config`](ruvia-web.md#api-session-h) | `{}` | Cookie 名称、TTL、安全属性、并发冲突策略等通用会话配置 |

**工厂函数与 `class redis_session_middleware final`**

| 声明 | 说明 |
| --- | --- |
| `std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix = "sess:")` | 创建借用所属 Worker `redis` 能力的内置 Redis `session_store`；`key_prefix` 为空抛 `std::invalid_argument` |
| `redis_session_middleware()` | 以默认 `redis_session_config` 构造（别名 `"default"`、前缀 `"sess:"`） |
| `explicit redis_session_middleware(const redis_session_config& config)` | 按指定配置构造；校验 `key_prefix_` 与 `session_` 配置 |
| 拷贝 / 移动构造与赋值 `= delete` | 不可拷贝、不可移动（符合 per-worker `final` 中间件契约） |
| `task<void> invoke(context& c, next& next)` | 加载/提交服务端会话状态并继续中间件链 |

---

