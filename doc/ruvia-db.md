# `ruvia-db` 完整 API 参考

`ruvia-db`（CMake target `ruvia::db`）是 Ruvia 的可选数据访问层，建立在 [`ruvia-web`](ruvia-web.md)（及其传递的 [`ruvia-core`](ruvia-core.md) 与 [`ruvia-http`](ruvia-http.md)）之上，提供 PostgreSQL / MariaDB 异步连接池与事务、跨方言 SQL AST / DDL 构建器、编译期隔离的 PostgreSQL 专有方言与 TimescaleDB 扩展、启动期单语句迁移、关系型 ORM、查询结果缓存、Redis / RediSearch ORM 与 Redis Session 存储。

`ruvia-web` 不依赖数据库或 Redis，也不导出相关条件宏。`ruvia-db` 提供驱动、连接池、安装器与执行器。通过 `host.install(...)` 配置宿主，使用 `ruvia::db(host)` / `ruvia::redis(host)` 获取当前 Worker 的执行器。

本文档覆盖 `ruvia-db/include/ruvia/` 下的公开头（命名空间 `ruvia`，`detail` 内部实现符号除外）；跨四库共享的所有权、生命周期、并发与错误分流准则见 [全局公开 API 契约规范](api-contract.md)，其余三层参见 [`doc/README.md`](README.md)、[`ruvia-core.md`](ruvia-core.md)、[`ruvia-http.md`](ruvia-http.md) 与 [`ruvia-web.md`](ruvia-web.md)。

---

## 目录

- [1. 模块定位、CMake 开关与公开头索引](#db-overview)
  - [1.1 架构分层与宿主集成边界](#db-architecture)
  - [1.2 CMake 编译开关与条件宏](#db-cmake-options)
  - [1.3 公开头索引](#db-header-index)
- [2. 宿主集成与最短接入](#db-host-integration)
  - [2.1 应用托管模式：`use_db` / `use_redis` / `db(host)` / `redis(host)`](#db-app-integration)
  - [2.2 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_db` / `bind_redis`](#db-standalone-integration)
  - [2.3 通用运行与错误契约](#db-scoped-task-contract)
- [3. 后端共享存储与实体序列化](#db-entity-storage)
  - [3.1 `"ruvia/entity_storage.h"` —— 错误码、排序方向、受检行数、实体存储与实体集合](#api-entity-storage-h)
  - [3.2 `"ruvia/entity_interop.h"` —— 实体 JSON 序列化与 `RUVIA_MODEL` 互转](#api-entity-interop-h)
- [4. SQL 数据库、迁移、SQL 构建与 PostgreSQL 方言](#db-database)
  - [4.1 SQL 执行 API —— 查询结果、编译期 SQL 校验、执行器、独占会话、事务、流水线与流式查询](#api-db-executor-h)
  - [4.2 `"ruvia/db_migration.h"` —— 启动期迁移](#api-db-migration-h)
  - [4.3 `"ruvia/db_expr.h"` / `"ruvia/db_query.h"` —— 跨方言表达式与 SQL AST 构建器](#api-db-query-h)
  - [4.4 `"ruvia/db_schema.h"` —— 跨方言 DDL 构建器](#api-db-schema-h)
  - [4.5 PostgreSQL 专有类型、查询、批量写入、通知订阅、ORM 扩展、DDL、PL/pgSQL 与 TimescaleDB](#api-db-pg-h)
  - [4.6 `"ruvia/db_config.h"` —— 数据库与查询缓存配置叶子头](#api-db-config-h)
  - [4.7 `"ruvia/db_query_cache_store.h"` —— 可插拔数据库查询缓存存储](#api-db-query-cache-store-h)
- [5. 关系型 ORM](#db-orm)
  - [5.1 `"ruvia/db_entity.h"` —— 实体、列、关系、投影与字段引用](#api-db-entity-h)
  - [5.2 `"ruvia/db_entity_codec.h"` —— 独立字段与行映射](#api-db-entity-codec-h)
  - [5.3 `"ruvia/db_relations.h"` / `"ruvia/db_repository.h"` —— 关联预加载、Repository 与读写 Builder](#api-db-repository-h)
- [6. Redis、RediSearch ORM 与 Redis Session](#db-redis)
  - [6.1 `"ruvia/redis_executor.h"` —— Redis 客户端、命令表、批处理与宿主绑定](#api-redis-executor-h)
  - [6.2 `"ruvia/redis_value.h"` —— Redis 同步值、命令选项、脚本与错误叶子头](#api-redis-value-h)
  - [6.3 `"ruvia/redis_subscription.h"` —— Redis Pub/Sub 独占订阅会话](#api-redis-subscription-h)
  - [6.4 `"ruvia/redis_entity.h"` —— RediSearch HASH 实体、列、谓词与排序叶子头](#api-redis-entity-h)
  - [6.5 `"ruvia/redis_repository.h"` —— RediSearch 映射、索引与 `redis_repository<T>`](#api-redis-repository-h)
  - [6.6 `"ruvia/redis_config.h"` —— Redis 连接池配置叶子头](#api-redis-config-h)
  - [6.7 `"ruvia/redis_session.h"` —— Redis Session 存储与中间件](#api-redis-session-h)

---

<a id="db-overview"></a>

## 1. 模块定位、CMake 开关与公开头索引

<a id="db-architecture"></a>

### 1.1 架构分层与宿主集成边界

```mermaid
flowchart TB
    subgraph db ["ruvia-db (ruvia::db) — 可选数据访问与存储层"]
        d_sql["SQL 连接池 / 事务 / 迁移 / 跨方言 AST & DDL / 关系型 ORM / 查询缓存"]
        d_pg["ruvia/db_pg_*.h — PostgreSQL 方言 / 批量写入 / 通知订阅 / PL/pgSQL / TimescaleDB"]
        d_redis["Redis 连接池 / 批处理 / Pub/Sub / RediSearch ORM / redis_session_middleware"]
        d_host["宿主集成: .install(use_db / use_redis / bind_db / bind_redis) / db(host) / redis(host)"]
    end
    web["ruvia-web (ruvia::web) — 零 DB/Redis 依赖的纯 Web 框架与 I/O 驱动"]
    drivers["原生驱动: PostgreSQL (libpq) / MariaDB (libmariadb) / Redis (hiredis) + OpenSSL 3.0+"]

    db -->|"PUBLIC 链接，扩展 application / router / test_app / worker_services_access"| web
    db -->|"PRIVATE 链接，按需启用"| drivers
```

- **单向可选依赖**：`ruvia::db` `PUBLIC` 链接 `ruvia::web`，`PRIVATE` 链接启用的原生驱动（`PostgreSQL::PostgreSQL`、`unofficial::libmariadb`、`hiredis::hiredis`）与 OpenSSL；下游纯 Web 项目只需 `find_package(ruvia REQUIRED COMPONENTS web)`，不引入数据库或 Redis 依赖。
- **Worker-Local Share-Nothing 连接池**：每个 Worker 独占本地数据库与 Redis 连接池，无跨线程共享连接锁竞争；数据库与 Redis 句柄均为 Worker 亲和能力对象，通过 `capability_scope` 绑定宿主生命周期。
- **宿主集成**：`application`、`test_app` 与独立的 [`worker_capability_catalog`](ruvia-web.md#api-worker-capability-h) 通过 `.install(ruvia::use_db(...))` / `.install(ruvia::use_redis(...))` 注册连接池，传入 `clear_db()` / `clear_redis()` 清空对应配置。`router` 和 `test_app` 还可通过 `.install(ruvia::bind_db(alias, client))` / `.install(ruvia::bind_redis(alias, client))` 借用同一 Worker 上的独立客户端。
- **编译期方言隔离**：[SQL 构建器](#api-db-query-h)、[DDL](#api-db-schema-h)、[实体](#api-db-entity-h)、[关系与 Repository](#api-db-repository-h) 和[执行器](#api-db-executor-h) 提供 PostgreSQL 与 MariaDB 共同支持的可移植接口。[PostgreSQL 专有头](#api-db-pg-h)负责方言表达式、批量写入、通知订阅、服务端游标、咨询锁、ORM 扩展、PL/pgSQL 与 TimescaleDB。

<a id="db-cmake-options"></a>

### 1.2 CMake 编译开关与条件宏

驱动开关、默认值和导出的编译宏见[构建选项](README.md#21-cmake-选项与条件编译宏)。下表按编译宏标注安装条件：共享实体头随 `ruvia::db` 安装，其余头同时受对应宏保护。实际安装集合由 [`ruvia-db/src/sources.cmake`](../ruvia-db/src/sources.cmake) 的 `PUBLIC_HEADERS` 决定。

<a id="db-header-index"></a>

### 1.3 公开头索引

| 公开头（`ruvia-db/include/ruvia/`） | 安装条件 | 职责摘要 | 对应章节 |
| :--- | :--- | :--- | :--- |
| [`"ruvia/entity_storage.h"`](../ruvia-db/include/ruvia/entity_storage.h) | 任一驱动 | 后端错误码、排序方向、`conversion_error`、`query_row_count`、`text_scalar`、实体值存储 `entity_value_storage` 与 CRTP 宿主 `entity_owner`、`entity_rows<T>`（包含 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)；零 JSON / `model_schema` 依赖） | [3.1](#api-entity-storage-h) |
| [`"ruvia/entity_interop.h"`](../ruvia-db/include/ruvia/entity_interop.h) | 任一驱动 | 实体、行集与响应投影（`entity_view`、`entity_projection`、`project_as`）、JSON 序列化，以及 `RUVIA_MODEL` 互转（`apply_model_patch`、`from_entity`、`from_entity_view`） | [3.2](#api-entity-interop-h) |
| [`"ruvia/db_result.h"`](../ruvia-db/include/ruvia/db_result.h) | `RUVIA_ENABLE_DATABASE` | 纯同步值/结果叶子头（零协程、零事件循环、零 `db_executor.h`）：`db_error_kind`、`db_error_info`、`db_error`、`db_value_type`、`db_value`、`db_parameter` / `db_parameter_pack`、`db_mapped_value`、`db_field` / `db_field_lookup`、`db_row`、`db_rows`、`db_exec_result` | [4.1](#api-db-executor-h) |
| [`"ruvia/db_command_set.h"`](../ruvia-db/include/ruvia/db_command_set.h) | `RUVIA_ENABLE_DATABASE` | `db_command_set`、`db_copyable_surface`：执行器、事务与选项视图的统一 SQL 命令面 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_executor.h"`](../ruvia-db/include/ruvia/db_executor.h) | `RUVIA_ENABLE_DATABASE` | `db_executor` / `db_cached_executor`：池化执行、查询结果缓存、流式查询、事务回调与重试 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_client.h"`](../ruvia-db/include/ruvia/db_client.h) | `RUVIA_ENABLE_DATABASE` | `db_client`：独立连接池与生命周期 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_installer.h"`](../ruvia-db/include/ruvia/db_installer.h) | `RUVIA_ENABLE_DATABASE` | `db_installer` / `borrowed_db_installer` 与 `use_db` / `clear_db` / `bind_db` / `db(host)` | [4.1](#api-db-executor-h) |
| [`"ruvia/db_transaction.h"`](../ruvia-db/include/ruvia/db_transaction.h) | `RUVIA_ENABLE_DATABASE` | `db_transaction`、`db_transaction_operations`、`db_transaction_callback` / `db_savepoint_callback` 与结果类型别名 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_session.h"`](../ruvia-db/include/ruvia/db_session.h) | `RUVIA_ENABLE_DATABASE` | `db_session`、`db_session_operations`、`db_session_callback`：经 `db_executor::in_session(...)` 获取的独占非事务连接会话，退出时强制关闭淘汰物理连接以杜绝会话态泄漏 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_pipeline.h"`](../ruvia-db/include/ruvia/db_pipeline.h) | `RUVIA_ENABLE_DATABASE` | `db_pipeline`、`db_pipeline_result`：批量命令与结果 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_stream_result.h"`](../ruvia-db/include/ruvia/db_stream_result.h) | `RUVIA_ENABLE_DATABASE` | `db_stream_result`：独占连接的流式结果 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_query_result_cache.h"`](../ruvia-db/include/ruvia/db_query_result_cache.h) | `RUVIA_ENABLE_DATABASE` | `db_query_result_cache`：移除条目、按标签失效与清空 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_statement_runner.h"`](../ruvia-db/include/ruvia/db_statement_runner.h) | `RUVIA_ENABLE_DATABASE` | `db_statement_runner`：统一池化与事务执行的 ORM 语句句柄 | [4.1](#api-db-executor-h) |
| [`"ruvia/db_migration.h"`](../ruvia-db/include/ruvia/db_migration.h) | `RUVIA_ENABLE_DATABASE` | 启动期版本化单语句 SQL 迁移（`db_migration`、`db_migrator`） | [4.2](#api-db-migration-h) |
| [`"ruvia/db_expr.h"`](../ruvia-db/include/ruvia/db_expr.h) | `RUVIA_ENABLE_DATABASE` | 纯同步可移植 SQL 表达式 AST 叶子头（`escape_like_pattern`、`db_expr_operand`、`db_scalar_operand`、`db_expression`、`db_expr`、`db_predicate`、`db_selection`、`db_assignment`、`db_tuple` 与跨方言统一运算符重载） | [4.3](#api-db-query-h) |
| [`"ruvia/db_query.h"`](../ruvia-db/include/ruvia/db_query.h) | `RUVIA_ENABLE_DATABASE` | 纯同步跨方言 SQL AST 构建器（`db_query_clauses`、`db_query`、`db_values_builder`、`db_statement`，零 `db_executor.h` 依赖） | [4.3](#api-db-query-h) |
| [`"ruvia/db_schema.h"`](../ruvia-db/include/ruvia/db_schema.h) | `RUVIA_ENABLE_DATABASE` | 跨方言可移植 DDL 构建器（`db_schema_clauses`、`db_schema`） | [4.4](#api-db-schema-h) |
| [`"ruvia/db_pg_types.h"`](../ruvia-db/include/ruvia/db_pg_types.h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有纯同步叶子类型、枚举与查询/游标/冲突选项（`pg_binary_operator`、`pg_join_type`、`pg_row_lock`、`pg_materialization`、`pg_set_operation`、`pg_window_frame`、`pg_date_part`、`pg_cursor_count`、`pg_source_options`、`pg_cte_options`、`pg_lock_options`、`pg_conflict_options` 等） | [4.5](#api-db-pg-h) |
| [`"ruvia/db_pg_query.h"`](../ruvia-db/include/ruvia/db_pg_query.h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有表达式、ORM 列谓词、查询构建、批量 `pg_unnest_batch` 与执行器/事务/会话扩展（`pg_expr`、`pg_field_reference` / `pg_column`、`pg_query`、`pg_executor`、`pg_transaction`、`pg_session`、`pg_unnest_batch`） | [4.5](#api-db-pg-h) |
| [`"ruvia/db_pg_listener.h"`](../ruvia-db/include/ruvia/db_pg_listener.h) | `RUVIA_ENABLE_POSTGRESQL` | `pg_notification`、`pg_listener`：绑定事件循环的独立非池化 PostgreSQL `LISTEN / NOTIFY` 异步订阅连接 | [4.5](#api-db-pg-h) |
| [`"ruvia/db_pg_schema.h"`](../ruvia-db/include/ruvia/db_pg_schema.h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有 DDL、PL/pgSQL 与 TimescaleDB 扩展（`pg_schema`、`pg_procedure`、`pg_timescale` 及 DDL 选项结构，零 `db_pg_query.h` / `db_executor.h` 依赖） | [4.5](#api-db-pg-h) |
| [`"ruvia/db_pg_repository.h"`](../ruvia-db/include/ruvia/db_pg_repository.h) | `RUVIA_ENABLE_POSTGRESQL` | PostgreSQL 专有 ORM 读写 Builder 非拥有适配器（`pg_query_builder<T>`、`pg_write_query_builder<T>`） | [4.5](#api-db-pg-h) |
| [`"ruvia/db_config.h"`](../ruvia-db/include/ruvia/db_config.h) | `RUVIA_ENABLE_DATABASE` | `db_statement_policy`、`db_transaction_options`、`db_config`、`db_registration_config`、`db_cache_config`、`db_query_cache_registration`、`db_cache_options` 配置叶子头 | [4.6](#api-db-config-h) |
| [`"ruvia/db_query_cache_store.h"`](../ruvia-db/include/ruvia/db_query_cache_store.h) | `RUVIA_ENABLE_DATABASE` | 进程内查询缓存 `make_memory_query_cache_store`、可插拔存储 `db_query_cache_store` 与代际 CAS | [4.7](#api-db-query-cache-store-h) |
| [`"ruvia/db_entity.h"`](../ruvia-db/include/ruvia/db_entity.h) | `RUVIA_ENABLE_DATABASE` | 声明式关系型实体宏（`RUVIA_DB_ENTITY`、`RUVIA_DB_RELATIONS`）、`db_relation_pack`、`valid_db_column_options`、实体存储 `db_entity_storage` 与 CRTP 宿主 `db_entity_base` / `db_projection_base`、列/关系描述符与类型安全引用 `db_field_reference` / `db_relation_reference`（纯同步，零 `db_executor.h` / `db_query.h` 依赖） | [5.1](#api-db-entity-h) |
| [`"ruvia/db_entity_codec.h"`](../ruvia-db/include/ruvia/db_entity_codec.h) | `RUVIA_ENABLE_DATABASE` | 纯同步独立字段编解码与 `db_row` / `db_rows` 到实体映射（零 `db_executor.h` 依赖） | [5.2](#api-db-entity-codec-h) |
| [`"ruvia/db_relations.h"`](../ruvia-db/include/ruvia/db_relations.h) | `RUVIA_ENABLE_DATABASE` | ORM 关联图规划、JOIN 解码与 Select-IN 批预加载引擎（`db_soft_delete_filter`） | [5.3](#api-db-repository-h) |
| [`"ruvia/db_repository.h"`](../ruvia-db/include/ruvia/db_repository.h) | `RUVIA_ENABLE_DATABASE` | 关系型 ORM `db_repository<T>`、`db_query_builder<T>`、`db_write_query_builder<T>` 与 Select-IN / JOIN 关联预加载 | [5.3](#api-db-repository-h) |
| [`"ruvia/redis_executor.h"`](../ruvia-db/include/ruvia/redis_executor.h) | `RUVIA_ENABLE_REDIS` | `redis_direct_unpackable`、`redis_watched_callback`、`redis_command_set`、`redis_batch_slot_t`、`redis_pipeline` / `redis_transaction`、`redis_watch_session` / `redis_watch_queue`、`redis_executor`、`redis_client`、`redis_installer` / `borrowed_redis_installer` 与 `use_redis` / `clear_redis` / `bind_redis` / `redis(host)`（前向声明 `redis_subscription`） | [6.1](#api-redis-executor-h) |
| [`"ruvia/redis_value.h"`](../ruvia-db/include/ruvia/redis_value.h) | `RUVIA_ENABLE_REDIS` | 纯同步叶子头（零协程/事件循环依赖）：`redis_script`、`redis_compiled_command`、`redis_block_wait`、`redis_set_*`、`redis_scan_*`、`redis_stream_*`、`redis_ttl`、`redis_key_value`、`redis_scored_value`、`redis_error`、`redis_value` / `redis_map_entry` 与 `redis_argument*` 概念 | [6.2](#api-redis-value-h) |
| [`"ruvia/redis_subscription.h"`](../ruvia-db/include/ruvia/redis_subscription.h) | `RUVIA_ENABLE_REDIS` | Pub/Sub 独占订阅会话与事件类型（`redis_pubsub_confirmation_kind`、`redis_pubsub_confirmation`、`redis_pubsub_message`、`redis_pubsub_event`、`redis_subscription`） | [6.3](#api-redis-subscription-h) |
| [`"ruvia/redis_entity.h"`](../ruvia-db/include/ruvia/redis_entity.h) | `RUVIA_ENABLE_REDIS` | 纯同步叶子头（零执行器/协程依赖）：`RUVIA_REDIS_COLUMN` / `RUVIA_REDIS_ENTITY`、`redis_column_options`、`redis_column`、`redis_entity_base`、`redis_entity`、`redis_predicate_argument`、`redis_field_reference`、`redis_predicate` 与 `redis_order_term` | [6.4](#api-redis-entity-h) |
| [`"ruvia/redis_repository.h"`](../ruvia-db/include/ruvia/redis_repository.h) | `RUVIA_ENABLE_REDIS` | RediSearch 索引与读写仓储：`redis_primary_key_id`、`redis_find_options`、`redis_index_*`、`redis_repository_config`、`redis_search_mode`、`redis_write_*`、`redis_search_mapping` 与 `redis_repository<T>` | [6.5](#api-redis-repository-h) |
| [`"ruvia/redis_config.h"`](../ruvia-db/include/ruvia/redis_config.h) | `RUVIA_ENABLE_REDIS` | `redis_protocol_version`、`redis_config` 与 `redis_registration_config` 配置叶子头 | [6.6](#api-redis-config-h) |
| [`"ruvia/redis_session.h"`](../ruvia-db/include/ruvia/redis_session.h) | `RUVIA_ENABLE_REDIS` | `redis_session_config`、`make_redis_session_store` 与 `redis_session_middleware` | [6.7](#api-redis-session-h) |

---

<a id="db-host-integration"></a>

## 2. 宿主集成与最短接入

<a id="db-app-integration"></a>

### 2.1 应用托管模式：`use_db` / `use_redis` / `db(host)` / `redis(host)`

在应用启动前通过 `host.install(ruvia::use_db(...))` / `host.install(ruvia::use_redis(...))` 向 `ruvia::app()` 或 `test_app` 注册命名连接池。`ruvia::db(host)` / `ruvia::redis(host)` 接受 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主：`context`、`upgraded_context`、`request_stream`、`web_worker_context` 或已启动的 [`worker_capability_runtime`](ruvia-web.md#api-worker-capability-h)。

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/db_installer.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"

class account_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/accounts")
    RUVIA_ROUTES_BEGIN(account_controller)
    RUVIA_GET("/:id", show);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> show(ruvia::buffered_context& c) {
        const auto db = ruvia::db(c);                    // 默认别名 "default"
        const auto cache = ruvia::redis(c, "cache");     // 命名别名 "cache"
        const auto rows = co_await db.query(
            "SELECT name FROM users WHERE id = $1",
            c.request().param("id").value_or(""));
        const auto name = rows.empty() ? std::string_view{} : rows[0][0].raw_text().value_or("");
        (void)co_await cache.set("last_seen", rows.empty() ? "miss" : name);
        co_return c.text(rows.empty() ? "not found" : name);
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
| `use_db(db_registration_config / db_config) -> db_installer`<br>`clear_db() -> db_installer` | `"ruvia/db_installer.h"` | 生成 `db_installer`，可直接应用于 `worker_capability_catalog`，或经 `app.install(...)` / `test_app.install(...)` 在停机态宿主上注册数据库池别名；`clear_db()` 清空已注册数据库别名 |
| `use_redis(redis_registration_config / redis_config) -> redis_installer`<br>`clear_redis() -> redis_installer` | `"ruvia/redis_executor.h"` | 生成 `redis_installer`，可直接应用于 `worker_capability_catalog`，或经 `app.install(...)` / `test_app.install(...)` 注册 Redis 池别名；`clear_redis()` 清空已注册 Redis 别名 |
| `bind_db(borrowed_text alias, const db_client& RUVIA_LIFETIMEBOUND) -> borrowed_db_installer` | `"ruvia/db_installer.h"` | 生成只可右值消费的 `borrowed_db_installer`，经 `target.install(...)` 按别名将独立 `db_client` 借给 `router` 或 `test_app`；安装器在安装前借用别名，宿主在安装时复制别名（`borrowed_text` 编译期拒绝临时 `std::string`，右值 `const db_client&&` `= delete`） |
| `bind_redis(borrowed_text alias, const redis_client& RUVIA_LIFETIMEBOUND) -> borrowed_redis_installer` | `"ruvia/redis_executor.h"` | 生成只可右值消费的 `borrowed_redis_installer`，经 `target.install(...)` 按别名将独立 `redis_client` 借给 `router` 或 `test_app`；安装器在安装前借用别名，宿主在安装时复制别名（`borrowed_text` 编译期拒绝临时 `std::string`，右值 `const redis_client&&` `= delete`） |
| `db(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/db_installer.h"` | 从 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主 解析 Worker 本地 `db_executor`（默认 `"default"`；右值宿主 `= delete`） |
| `redis(const worker_services_access<H>& host [, std::string_view alias])` | `"ruvia/redis_executor.h"` | 从 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主 解析 Worker 本地 `redis_executor`（默认 `"default"`；右值宿主 `= delete`） |

<a id="db-standalone-integration"></a>

### 2.2 独立客户端与借用挂载：`db_client` / `redis_client` / `bind_db` / `bind_redis`

无需启动 HTTP `application` 时，可直接在任意 `ruvia::event_loop_ref` 上构造 `db_client` / `redis_client`。独立 SQL 客户端包含 `"ruvia/db_client.h"`，只有借用挂载或从宿主解析执行器时才需另含 `"ruvia/db_installer.h"`。

- 调用 `co_await client.connect()` 在绑定 Worker 上懒惰建连；调用 `client.executor()` 获取能力句柄（`db_executor` / `redis_executor`）；退出前调用 `co_await client.shutdown()` 取消并汇合所有在途操作。
- 单元测试或自定义嵌入式路由可将已连接的 `db_client` / `redis_client` 经 `app_or_router.install(ruvia::bind_db("default", client))` / `app_or_router.install(ruvia::bind_redis("default", client))` 借用挂载到 `test_app` 或独立 `router`，使业务控制器代码零修改复用 `ruvia::db(c)` / `ruvia::redis(c)`。

<a id="db-scoped-task-contract"></a>

### 2.3 通用运行与错误契约

`ruvia::db` 遵循 [全局公开 API 契约规范](api-contract.md)，与 [`ruvia-core.md`](ruvia-core.md#2-运行模型与通用契约)、[`ruvia-http.md`](ruvia-http.md#2-通用契约) 及 [`ruvia-web.md`](ruvia-web.md#web-lifecycle) 保持对称的生命周期、并发与错误契约。全部异步执行入口统一通过 [`capability_scope::attach`](ruvia-core.md#api-capability-scope-h) 在协程帧前缀挂接操作域，并返回单指针大小（`sizeof(task<T>) == sizeof(void*)`）的冷启动 [`ruvia::task<T>`](ruvia-core.md#api-task-h)；全部能力句柄均严格绑定所属 Worker 事件循环，不可跨线程调用或析构。

#### 2.3.1 四级错误分流与异常总表

| 级别 | 触发场景 | 返回形状 / 异常类型 |
| :--- | :--- | :--- |
| **第一级：预期内业务缺席、流结束与乐观锁冲突** | 查询首行无匹配（`find_first` / `find_by_id` / `get_first`）、`db_stream_result::read()` 到达 EOF、`redis_subscription::read()` 因宿主订阅正常关闭结束、Redis `nil` 回复（`get` / `hget` / `lpop` / `blpop` / `zscore` 等）、有返回值 `in_watched_transaction` 遇 `EXEC` 返回 `nil` 放弃；存在性探测、条件写入与无返回值乐观锁结果；Redis 命令的原始错误回复 | `std::optional<T>`（`std::nullopt`）；`bool`（`exists` / `get_exists`、`redis_set_result::applied()`、无返回值 `in_watched_transaction` 提交或空队列 `UNWATCH` 返 `true`、冲突返 `false`）；`redis_value`（`kind_type::error_reply`，由原始 `command()`、`eval*()`、pipeline 的命令回复、transaction 的 `EXEC` 数组元素作为值返回；`exec_as<...>()` / `exec_each<T>()` 仅在结果槽选用 `redis_value` 时保留原始错误，类型化解码和 `MULTI`、排队或 `EXEC` 本身报错抛 `redis_error(command_failed)`） |
| **第二级：网络/对端故障、不可信输入与类型转换失败** | 连接建立/握手失败、I/O 断开、协议错误、服务端拒绝 SQL/Redis 命令、超时或取消；结果字段/回复标量格式非法、数值越界、非空目标遇 `NULL`、缺列或行数不符 | [`db_error`](#api-db-executor-h) 与 [`redis_error`](#api-redis-value-h)（均继承 `std::system_error`，`code()` 可直接与 [`backend_error_code`](#api-entity-storage-h) 或 `std::errc::timed_out` / `std::errc::operation_canceled` 比较；`db_error` 另带 `driver()` / `kind()` / `sqlstate()` / `vendor_code()` 与 `is_retryable_db_error`）；[`conversion_error`](#api-entity-storage-h)（`db_field::as<T>()`、`decode_db_row*`、`redis_value::as<T>()`、`command<T>()` 及 Redis ORM 解码抛出；`db_field::try_as<T>()` 与 `redis_value::try_as<T>()` 将转换失败作为 `tl::expected<std::optional<T>, conversion_error>` 的错误值返回，但函数不是 `noexcept`，内存分配失败等异常仍可传播） |
| **第三级：本地编程契约违例与分配失败** | 非法配置/枚举底层值、空或含 NUL 的 SQL/标识符/前缀、未知列名、参数类型/范围不符、Redis 池化入口传入有状态或非法阻塞命令；下标/列访问越界；SQL 标识符/参数槽位或 RESP 序列化超上限；`db_pipeline_result` 取错分支；跨出 `capability_scope`、未连接/已关闭客户端、移后/消费后句柄、同连接并发冲突；内存不足；`redis_script` SHA1 摘要失败 | `std::invalid_argument`；`std::out_of_range`（`db_rows::at`、`db_row::operator[]` / `at`、`entity_value_storage::set` 越界）；`std::length_error`；`std::bad_variant_access`；`std::logic_error`；`std::bad_alloc`（含 hiredis `REDIS_ERR_OOM`）；`std::runtime_error`（`redis_script` OpenSSL SHA1 失败） |
| **第四级：不可恢复生命周期违例** | 销毁已启动未完成的 `task<T>`；仍有冷任务或在途操作借用独占状态时销毁 `db_transaction` 或 `db_stream_result` 的最后一个所有者（仅持有事务视图、排队批次或未启动的事务 `flush()` 不在此限）；`redis_subscription` 在仍有在途写命令或 `read()` 时析构，或跨非所属 Worker 线程调用 `abort()` / 析构 | 直接调用 `std::terminate()` |

#### 2.3.2 冷任务同步校验拥有化 vs 借用宿主冷任务

- **调用时拥有参数的操作**（`db_executor`、`db_transaction_operations`、`db_query_result_cache`、`db_repository`、`db_*_query_builder`、`pg_executor`、`redis_executor`、`redis_pipeline::exec*()` / `redis_transaction::exec*()`、`redis_repository`）：在返回冷 `task<T>` **之前**同步完成宿主活跃态检查、SQL/标识符/命令准入校验、AST 编译及参数深拷贝拥有化（`db_value::owned` / 自拥有 Redis 命令帧），**绝不跨挂起借用调用方临时实参**；非事务操作返回的冷任务挂接所属请求、客户端或独立运行时的 `capability_scope`，作用域关闭后未启动或晚启动的冷任务在 `co_await` 时确定性抛 `std::logic_error`。
- **独占状态与批次**：`db_transaction`、`db_stream_result`、`redis_watch_session`、`redis_subscription` 的借用型异步入口只接受左值。`db_pipeline` 的入队和 `flush()` 也接受右值；`flush()` 接管批次，不借用流水线对象。
  - 事务选项视图、事务仓储、Builder 和 `pg_transaction` 只弱引用原事务状态，不阻止事务移动或析构。普通事务语句、完成操作、保存点与流式读写产生的冷任务则已借用独占状态；移动所有者可转移该状态，但在冷任务销毁或操作完成前销毁最后的所有者直接触发 `std::terminate()`。事务批次的 `flush()` 例外：启动前仍为弱引用，启动后才借用独占状态。
  - `in_watched_transaction` 与 `redis_subscription` 内聚**专属子 `capability_scope`**：事务回调退出时执行 `tx.invalidate()` + `co_await scope.close_and_join()`，订阅能力随宿主作用域过期时关闭子作用域。之后等待逃逸的未启动冷任务抛 `std::logic_error`，不会悬垂访问连接。`redis_subscription::abort()` 只中止连接，不关闭子作用域；宿主作用域仍有效时，等待未启动的 `read()` 返回 `std::nullopt`，未启动的控制命令以订阅已关闭的 `redis_error` 结束。

#### 2.3.3 单车道与双车道并发守卫（`acquire_lane`）

- **单车道独占句柄**：`db_transaction`（含借用它的 `db_transaction_operations`、`pg_transaction`、`db_pipeline::flush()`、`db_statement_runner`、`db_repository` 与读写 Builder）、`db_stream_result`、`redis_watch_session` 同一时刻至多允许 **1 个已启动在途异步操作**。
- **双车道订阅句柄**：`redis_subscription` 分设独立写车道与读车道，同一时刻至多允许 **1 个订阅/退订控制命令 + 1 个 `read()`** 并行。
- 多个未启动冷 `task<T>` 可并存；在前序同车道操作完成前 `co_await` 启动第二个同车道操作，新操作立即抛 `std::logic_error` 且不破坏已在途的操作。

#### 2.3.4 移动后对象（Moved-From）两类确定性状态

- **纯值、AST 与结果容器**（`db_predicate`、`db_expr`、`db_statement`、`db_migration_report`、`entity_rows`、`entity_value_storage`、`db_entity_storage`、`redis_value`、`redis_predicate`、`redis_compiled_command`、`redis_set_result`、`redis_key_value`、`redis_scored_value`、`redis_scan_page`、`redis_stream_entry`、`redis_stream_read_result`）：移后仍可安全析构或按类型支持的方式重赋值，不统一保证源对象为空。`take_*() &&` 取出指定字段，不重置其余字段；例如 `redis_set_result::take_previous()` 清空旧值但保留 `applied()`，`redis_scan_page::take_entries()` 清空条目但保留续扫游标。执行无参数的 `redis_compiled_command` 抛 `std::invalid_argument`。
- **有状态能力与句柄**（`db_transaction`、`db_stream_result`、`db_pipeline`、`redis_pipeline` / `redis_transaction`、`redis_script`、`redis_search_mapping`、`redis_repository`）：移后或消费后均可安全析构（支持移动赋值的类型可重赋值）；继续发起业务操作确定性抛 `std::logic_error`（状态探测方法除外：`db_transaction::active()` / `db_stream_result::active()` 返回 `false`，`redis_script::empty()` 返回 `true` 且 `operator bool()` 返回 `false`；`redis_subscription` 不可拷贝不可移动，关闭后调用 `abort()` 为空操作）。

#### 2.3.5 连接池共享自动流水线 vs 独占租约与异常淘汰

- **共享自动流水线**：事务外的 `db_executor::query/execute` 与 `redis_executor` 非阻塞单命令走 Worker 本地有界共享自动流水线；一旦出现更早排队的独占等待者或流水线组处于 `stalled`，立即停止共享并入以防饥饿；非当前读者成员取消后由后继读者吸收孤儿响应，全组成员均取消或超时则直接断连。
- **独占槽位与专用连接**：`db_transaction`、`db_stream_result`、池化 `db_pipeline::flush()`、`redis_pipeline`、`redis_transaction`、`in_watched_transaction` 独占常规池槽位；Redis 阻塞命令走独立懒连接 `blocking_pool_size_per_worker_` 池（不受 `command_timeout_` 截断）；`redis_subscription` 使用池外专用连接。
- **超时/取消/异常立即断连淘汰**：除服务端已完整排空响应、连接回到干净空闲态的应用层命令拒绝（SQL `backend_error_code::command_failed` / 调用方结果形状 `std::invalid_argument`，或 Redis 普通错误回复）外，**任何超时（含 `db_config::transaction_timeout_` 空闲超时）、取消、I/O 错误、协议错误或半途退出，均在归还池槽位前立即关闭并淘汰该物理连接**。未提交的 `db_transaction` 析构时仅在连接干净空闲时向池排入异步 `ROLLBACK` 回收，否则直接断连淘汰。

#### 2.3.6 事务与远程网络 I/O / 查询缓存隔离铁律

- **严禁等外部远程 I/O 或同别名重入**：持有 `db_transaction` 独占槽位期间，严禁在事务内 `co_await` 外部远程网络 I/O（HTTP、Redis、外部 RPC）或重入同一数据库别名的外层池化 `db_executor`（同 Worker 池满时重入外层 `db_executor` 将造成确定性自死锁）。
- **事务和流水线没有结果缓存入口**：只有池化 `db_executor` 提供 `with_cache(...)`。`db_query` / `pg_query` 只描述 SQL，同一个查询可交给不同执行器。事务、事务选项视图及其 ORM 均不提供结果缓存或流式读取；`db_pipeline` 只接收未绑定执行策略的 SQL 和查询。
- **先释放槽位再远程失效缓存**：普通池化写、池化 `db_pipeline::flush()`、`tx.commit()`、MariaDB 事务内发生隐式 DDL 提交后的失败/回滚/析构，以及 `tx.commit()` 因非 `command_failed` 异常导致提交结果未知（`commit_outcome_ambiguous`）时，一律**先释放或关闭数据库池槽位**，再以独立 `5s` 超时预算（忽略调用方取消令牌）远程递增缓存表代际。
- **停机顺序**：先停止普通缓存操作，再收回数据库池连接；已提交或可能已提交的写入仍在独立预算内完成缓存失效，包括在途操作及事务退役时移交的失效。宿主正常停机时，托管 Redis 保持可用至借用它的 SQL 能力汇合。独立 `db_client` 的外部缓存存储由调用方保活至 `shutdown()` 完成。

#### 2.3.7 集合与切片入参三分规则

- **命令与批量执行入口（`std::span<const T>` + `initializer_list = delete`）**：同步拷贝编码并返回冷 `task<T>` 的入口接收 `std::span<const T>`，同时显式 `= delete` `std::initializer_list<T>` 重载以防跨协程悬垂。
- **选项聚合非拥有留存切片（`borrowed_span<T>` / `borrowed_text`）**：随选项结构体留存但不深拷贝的切片使用 [`borrowed_span<T>`](ruvia-http.md#api-borrowed-text-h) / [`borrowed_text`](ruvia-http.md#api-borrowed-text-h)，编译期拒绝右值临时容器与 `initializer_list`。
- **AST / DDL 同步拷入列表（`argument_list<T>`）**：构建器在调用期同步拷入内部存储的列表参数接收 [`argument_list<T>`](ruvia-http.md#api-borrowed-text-h)，同时支持左值容器与 `{...}` 临时初始化列表。

---

<a id="db-entity-storage"></a>

## 3. 后端共享存储与实体序列化

SQL ORM（[第 5 章](#db-orm)）与 Redis ORM（[第 6 章](#db-redis)）共用的错误分类、排序方向、文本转换异常、行数类型与实体存储/集合定义于 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)（不引入 `json_codec.h` / `json_value.h` / `model_schema.h`）；实体到 JSON 序列化与 `RUVIA_MODEL` 双向映射定义于独立头 [`"ruvia/entity_interop.h"`](#api-entity-interop-h)。两头均属于 `ruvia::db` 基础安装集，不声明任何后端连接或查询入口。

<a id="api-entity-storage-h"></a>

### 3.1 `"ruvia/entity_storage.h"` —— 错误码、排序方向、受检行数、实体存储与实体集合

源码：[../ruvia-db/include/ruvia/entity_storage.h](../ruvia-db/include/ruvia/entity_storage.h)

#### 3.1.1 定位要点

- **共享错误分类**：`db_error`（[`"ruvia/db_result.h"`](#api-db-executor-h)）与 `redis_error`（[`"ruvia/redis_value.h"`](#api-redis-value-h)）都继承 `std::system_error`，继承的 `code()` 返回 `const std::error_code&`；可直接与 `backend_error_code` 比较，也可用一个 `std::system_error` 处理器处理两者。不得把 `code()` 当枚举做 `switch`。
- **排序方向唯一来源**：SQL 构建器、ORM Builder 与 RediSearch 查询使用同一 `order_direction`。
- **文本转换失败**：数据库字段、Redis 回复、实体解码在值无法变成目标类型时统一抛 `conversion_error`；Redis 回复“形状”错误仍属 `redis_error(protocol_error)`，不在此类。
- **文本标量语法**：数据库结果与 Redis 回复共用同一文本→标量规则：布尔接受 `1`/`t`/`true`/`TRUE` 与 `0`/`f`/`false`/`FALSE`；整数为严格十进制（`std::from_chars`，不允许空白或前导 `+`）；浮点须为有限值；另统一支持 RFC 9562 [`uuid`](ruvia-web.md#api-model-scalars-h)、精确十进制 [`decimal`](ruvia-web.md#api-model-scalars-h)、ISO 8601 / SQL 日期与时间戳（`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`）、[`RUVIA_ENUM`](ruvia-web.md#api-model-scalars-h) 线面名称与 [`ruvia::model_bytes`](ruvia-web.md#api-model-scalars-h)。语法完整但不可表示的数为 `out_of_range`，其余拒绝（含非有限浮点）为 `invalid_format`。
- **行数与偏移**：SQL `limit`/`offset`、窗口边界偏移、SQL 与 Redis Repository 的 `offset_`/`limit_` 统一使用 `query_row_count`，构造前检查 `0..INT64_MAX`，负整数不会回绕成巨大计数。
- **只移不拷与显式克隆**：实体、投影与 `entity_rows<E>` 均禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`；元素访问只允许左值集合，临时集合上的访问在编译期被拒绝。
- **实体存储积木**：`entity_value_storage<columns...>` 是带字段级脏位图追踪的三态列值存储，`entity_owner<derived_type, storage_type>` 是零开销 CRTP 宿主，统一提供 `clone`/`get`/`take`/`set`/`set_null`/`reset`/`is_set`/`is_loaded`/`is_null`/`has_value`/`is_dirty`/`is_column_dirty`/`mark_dirty`/`clear_dirty` 与 `column_index`/`column_name`；SQL 实体、SQL 投影与 Redis 实体的宿主基类（[`db_entity_base`](#api-db-entity-h)、[`db_projection_base`](#api-db-entity-h)、[`redis_entity_base`](#api-redis-entity-h)）均建于其上，三个声明宏只展开为对应基类派生。
- **零 JSON / Schema 依赖**：本头不包含 `"ruvia/json_codec.h"`、`"ruvia/json_value.h"` 或 `"ruvia/model_schema.h"`；需要实体 JSON 序列化或 `RUVIA_MODEL` 双向互操作时直接包含 [`"ruvia/entity_interop.h"`](#api-entity-interop-h)。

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

#### 3.1.5 受检行数 `query_row_count`

**`class query_row_count final : public checked_integer<query_row_count, std::uint64_t, /*policy*/>`** —— SQL 与 RediSearch 共用的非负行数或偏移，取值 `0..9223372036854775807`（`INT64_MAX`）。

| 声明 / 属性 | 说明 |
| --- | --- |
| `using checked_integer::checked_integer;` | 继承 `checked_integer` 的全部构造函数；策略允许整数隐式转换 |
| 默认值 | `0` |
| 校验 | 构造前对整数做 `>= 0` 且落在 `std::int64_t` 范围的检查，失败抛 `std::invalid_argument`，消息 `"query row count must be in 0..9223372036854775807"` |
| 布局 | `std::is_trivially_copyable_v<query_row_count>`，`sizeof(query_row_count) == sizeof(std::uint64_t)`（头内 `static_assert` 保证） |

`value()`、`try_from_value()`、`is_valid_value()`、比较等继承成员的完整契约见 `ruvia::http` 的 [`"ruvia/checked_integer.h"`](ruvia-http.md#api-checked-integer-h)。`db_config::pool_size_per_worker_` 与 `redis_config` 容量字段使用的受检正容量类型 [`positive_size`](ruvia-http.md#api-checked-integer-h) 定义于 `ruvia::http` 的 `"ruvia/checked_integer.h"`（本头与 `"ruvia/db_config.h"`、`"ruvia/redis_config.h"` 均包含该头）。两者均不隐式接受 `bool`、字符、浮点或枚举。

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

#### 3.1.7 `template <typename... columns> class entity_value_storage final`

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
| `template <fixed_string name> bool is_set() const noexcept` / `is_loaded() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 非 unset（`is_loaded` 等价 `is_set`）/ null 态 / value 态 |
| `bool is_dirty() const noexcept` / `template <fixed_string name> bool is_dirty() const noexcept` / `bool is_column_dirty(std::size_t index) const noexcept` | 查询整行是否有任一脏列 / 指定列是否变脏 / 按索引查询脏位（越界返 `false`） |
| `template <fixed_string name> void mark_dirty() noexcept` | 手动置脏指定列 |
| `void clear_dirty() noexcept` / `template <fixed_string name> void clear_dirty() noexcept` | 清除全部列或指定列的脏位 |

#### 3.1.8 `template <typename derived_type, typename storage_type> class entity_owner`

零开销 CRTP 实体宿主：拥有一个 `storage_type`（`entity_value_storage` 或 [`db_entity_storage`](#api-db-entity-h)，须提供上表同名成员），把值与脏位接口转发到存储，修改器返回 `derived_type&` 以链式调用。`clone()` 只复制存储，派生宿主不声明自身数据成员。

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
| `template <fixed_string name> bool is_set() const noexcept` / `is_loaded() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 转发状态查询 |
| `bool is_dirty() const noexcept` / `template <fixed_string name> bool is_dirty() const noexcept` / `bool is_column_dirty(std::size_t index) const noexcept` | 转发脏位查询 |
| `template <fixed_string name> derived_type& mark_dirty() & noexcept RUVIA_LIFETIMEBOUND` | 转发 `mark_dirty`，返回 `*this`（仅左值可调用） |
| `derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND` / `template <fixed_string name> derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND` | 转发全部或单列 `clear_dirty`，返回 `*this`（仅左值可调用） |
| `protected: storage_type& storage() & noexcept` | 供派生宿主扩展后端专有操作（如 SQL 关系装载） |

#### 3.1.9 文本标量概念 `text_scalar`

| 符号 / 声明 | 说明 |
| --- | --- |
| `template <typename t_type> concept text_scalar` | 支持与数据库结果 / Redis 标量按统一文本标量语法互转的值类型（`bool`、非字符整数、浮点、`std::string`、`std::string_view`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds` 与 `enum_model`） |

<a id="api-entity-interop-h"></a>

### 3.2 `"ruvia/entity_interop.h"` —— 实体 JSON 序列化与 `RUVIA_MODEL` 互转

源码：[../ruvia-db/include/ruvia/entity_interop.h](../ruvia-db/include/ruvia/entity_interop.h)

安装条件：启用任一 SQL 或 Redis 驱动（公开包含 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)、[`"ruvia/json_codec.h"`](ruvia-web.md#api-json-codec-h)、[`"ruvia/json_value.h"`](ruvia-web.md#api-json-value-h) 与 [`"ruvia/model_schema.h"`](ruvia-web.md#api-model-schema-h)；未包含本头的纯实体/存储调用方不承担 JSON 与模型 Schema 模板解析开销）。

**先选返回值的寿命，再选字段。** `c.json(...)` 在调用时编码完成，返回的正文独立拥有字节。处理器如果直接返回模型或 `task<模型>`，框架会在处理器返回后才编码；这时让返回值持有实体或行集，不要借用局部变量。

```cpp
RUVIA_DB_ENTITY(user, "users",
    RUVIA_DB_COLUMN(id, std::int64_t),
    RUVIA_DB_COLUMN(name, std::string),
    RUVIA_DB_COLUMN(internal_note, std::string));
RUVIA_MODEL(user_out,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string_view));

template <typename T>
RUVIA_TEMPLATE_MODEL(data_response, data_response<T>, RUVIA_REQUIRED_FIELD(data, T));

// 同步编码，只输出 user_out 所声明的字段。
ruvia::http_response show(ruvia::buffered_context& c, const user& row) {
    return c.json(ruvia::from_entity_view<user_out>(row));
}

// 返回值持有原始行集。框架编码时才逐行投影，不建立第二份 DTO 数组。
auto public_page(ruvia::entity_rows<user> rows) {
    using page = ruvia::entity_projection<user_out, ruvia::entity_rows<user>>;
    data_response<page> result;
    result.set<"data">(std::move(rows));
    return result;
}
```

- **完整输出**：`E` 和 `entity_rows<E>` 本身可作输出字段。`data_response<ruvia::entity_rows<user>> result; result.set<"data">(std::move(rows));` 移交整批存储，**所有已设置的列和已加载的关系都会输出**，包括 `internal_note`。只想输出白名单字段时用上例的投影。借用已有对象而不转移所有权时，单个实体用 `entity_view<E>`，连续行集用 `std::span<const E>`，可直接传 `rows` 左值。
- **只选部分字段**：同步借用零拷贝传参直接传左值（无需 `std::move`），如 `return c.json(ruvia::project_as<user_out>(row));`、`return c.json(ruvia::project_as<user_out>(rows));` 或传入 `std::span<const user>`（返回 `entity_projection_view`，标记 `borrows_storage = true`，编译期禁止作为延迟编码的处理器返回值逃逸）；若处理器直接返回投影让框架稍后编码，则传非 `const` 右值移交所有权：`return ruvia::project_as<user_out>(std::move(row));` 或 `return ruvia::project_as<user_out>(std::move(rows));`（返回拥有型 `entity_projection`）。移动返回值不会保存指向旧地址的视图，短字符串也可安全跨越挂起点。映射与格式错误在编码时报告。投影只控制输出，不改变 SQL 选列。
- **立即借用**：`from_entity_view<Out>(row)` 返回实际 `Out`。`model_string_view`、只读 `span`、`entity_view`、`json_value_view` / `json_object_view` 可借用列或嵌套关系；即使用这个入口，`json_value` / `json_object` 仍持有原文。动态 JSON 两种模式都要建立索引。实体右值不可借用；源及借用的存储须存活、地址稳定且内容不变，直到最后一次使用。可用 `return c.json(from_entity_view<Out>(row));` 在源销毁前编码。
- **独立 DTO**：`from_entity<Model>(row)` 复制，`from_entity<Model>(std::move(row))` 移出匹配成员。`from_entity` 与 `apply_model_patch` 只接受 `model_input_field` 模型。`std::string` 与 `model_string` 之间可转移长文本；字节、同元素类型的连续数组和独占、完整的 JSON 原文可以交接缓冲区。元素布局不同的数组仍须逐个转换；位压缩的 `std::vector<bool>`、共享文档或 JSON 子树不保证转移原地址。

| 符号 / 声明 | 说明 |
| --- | --- |
| `template <typename t_type> concept any_entity` | 有 `columns_type`，且 `db_entity_type`、`db_projection_type` 或 `redis_entity_type` 之一等于自身的无 cvref 类型；即 `db_entity_base`、`db_projection_base` 或 `redis_entity_base` 的派生宿主（含对应宏） |
| `template <typename t_type> concept writable_entity` | 除 `db_projection` 外的可写实体（`db_entity_base` 或 `redis_entity_base` 派生宿主） |
| `append_json(output, source[, binary_encoding])` / `to_json(source[, binary_encoding])` | `source` 为 SQL 实体、SQL 投影、Redis 实体或其 `entity_rows<E>`。对象按声明顺序输出已设置列及已加载关系，`null` 写 `null`，未设置成员省略；行集输出数组。JSON/JSONB 字符串校验为单个 JSON 值后嵌入，非法时抛 `std::invalid_argument`；字节默认 Base64。默认编码与 `c.json`、`json_value::from`、嵌套字段相同 |
| `entity_view<E>(const E& source)` | 只读借用单个实体；`get()` 返回 `const E&`；禁止临时所有者。行集直接借用 `rows.rows()` 或 `std::span<const E>` |
| `project_as<Out>(const Source& source)` / `project_as<Out>(std::span<const E>)` / `entity_projection_view<Out, Source>` | 左值 `E`、`entity_rows<E>` 或 `std::span<const E>` 的零拷贝借用投影（无需 `std::move`，拒绝右值临时所有者；`borrows_storage = true`，供 `c.json(...)` / `to_json(...)` 同步编码或嵌入借用输出模型字段，编译期禁止作为处理器延迟返回值逃逸） |
| `project_as<Out>(Source&& source)` / `entity_projection<Out, Source>` | 接收非 `const` 右值 `E` 或 `entity_rows<E>`；持有源、编码时逐个调用 `from_entity_view<Out>`。`source() const&` 只读访问源；`.clone()` 深拷贝源。可作为响应根值或嵌套在模型、容器中 |
| `apply_model_patch(E& target, const Model& patch)` / `apply_model_patch(E& target, Model&& patch)` | 只更新输入或业务代码中显式出现（`is_present`，含线面解析与 C++ `.set<"f">(...)` / `.set_null<"f">()` / `.ensure<"f">()`）、同名且可写的列；跳过只读和计算列。`RUVIA_DEFAULT` 与 `RUVIA_INITIAL` 不会置位 `is_present`，因此不会把缺席字段回填进实体；`.reset<"f">()` 清除出现位与值后跳过，显式 `null` 置空，非空列收到 `null` 抛 `std::invalid_argument`。左值复制，右值可移出已匹配的值。先暂存所有转换再提交，失败保证目标列、脏位及关系不变；不保证恢复右值源 |
| `from_entity<Model>(const E& source)` / `from_entity<Model>(E&& source)` / `from_entity_view<Out>(const E& source)` | 按模型成员名递归映射列、已加载关系与数组，不按线名匹配。未设置或未加载的成员若模型字段声明了 `RUVIA_DEFAULT` 则回填默认值，否则保持未设置；`NULL` 映射到 `RUVIA_NULLABLE` 字段置为 `null`，映射到可选非空字段（`!required && !nullable`）保持未设置（或回填 `RUVIA_DEFAULT`），映射到必填非空字段（`required && !nullable`）报 `conversion_error(unexpected_null)`；动态 JSON 格式错误报 `invalid_format`，固定长度 `span` 长度不符报 `out_of_range`。右值源的已移出成员复位，未匹配成员保留；失败时源可能已部分移出 |

**实体到模型的数值转换**：标量和数组元素采用相同规则。`bool` 只接受 `bool`，整数只接受标准整数，浮点接受标准整数或浮点；不合规的来源在编译期拒绝。整数越界或有限浮点缩窄溢出抛 `conversion_error`，`code()` 为 `conversion_error::code_type::out_of_range`。非有限浮点仍按 JSON 规则输出 `null`。`project_as` 在编码时执行相同检查。

---

<a id="db-database"></a>

## 4. SQL 数据库、迁移、SQL 构建与 PostgreSQL 方言

本章覆盖 MariaDB / PostgreSQL 连接池、直接 SQL 命令面、事务与流式结果、启动期迁移、跨方言 SQL AST / DDL 构建器与编译期隔离的 PostgreSQL 专有方言 / PL/pgSQL / TimescaleDB 生成器。安装条件见[公开头索引](#db-header-index)。应用注册与宿主绑定入口见 [`ruvia::use_db` / `bind_db` / `db(host)`](#api-db-executor-h)，共享错误码与行数类型见 [第 3 章](#api-entity-storage-h)，实体 ORM 见 [第 5 章](#db-orm)。

示例：[../examples/sql_core.cpp](../examples/sql_core.cpp)。

<a id="api-db-executor-h"></a>

### 4.1 SQL 执行 API —— 查询结果、编译期 SQL 校验、执行器、独占会话、事务、流水线与流式查询

按使用点选择公开头：独立客户端用 [`db_client.h`](../ruvia-db/include/ruvia/db_client.h)，宿主集成用 [`db_installer.h`](../ruvia-db/include/ruvia/db_installer.h)，池化执行器用 [`db_executor.h`](../ruvia-db/include/ruvia/db_executor.h)。接收独占会话、事务、流水线或流式结果的函数可分别包含 [`db_session.h`](../ruvia-db/include/ruvia/db_session.h)、[`db_transaction.h`](../ruvia-db/include/ruvia/db_transaction.h)、[`db_pipeline.h`](../ruvia-db/include/ruvia/db_pipeline.h)、[`db_stream_result.h`](../ruvia-db/include/ruvia/db_stream_result.h)。查询结果类型见 [`db_result.h`](../ruvia-db/include/ruvia/db_result.h)。

编译门槛：启用 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 中的任一个即定义 `RUVIA_ENABLE_DATABASE`。配置见 [`"ruvia/db_config.h"`](#api-db-config-h)，使用内存缓存或实现自定义存储需单独包含 [`"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。`db_query_result_cache`、`db_executor::query_result_cache()` 与 `db_client` 接受 `db_query_cache_store` 的构造重载随 `RUVIA_ENABLE_DATABASE` 始终可用；`db_client` 直接借用 `redis_executor` 的缓存构造重载需 `RUVIA_ENABLE_REDIS`。

#### 4.1.1 定位与使用指引

- **执行器来源**：请求、Worker 回调或独立能力运行时中用自由函数 `ruvia::db(host)` / `ruvia::db(host, "alias")`（`host` 为 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主），独立事件循环用 `db_client::executor()`；应用侧通过 `app.install(ruvia::use_db(db_registration_config / db_config))` 注册（`app.install(ruvia::clear_db())` 清空），独立 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h) 通过 `target.install(ruvia::bind_db(alias, client))` 借用独立客户端。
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
- **流式结果**：持续 `read()` 到返回 `std::nullopt` 才算消费完（空结果也需读一次），之后 `close()` 可重复调用。`read` / `close` 的 `operation` 只能收紧本次超时，提供的令牌替换继承令牌；非正超时在调用处抛 `std::invalid_argument`；已停止的令牌抛 `db_error(cancelled)` 且流仍可用；运行中超时或取消关闭连接（中途中断的池连接不复用）并以 `timeout` / `cancelled` 结束流。
- **事务**：`db_executor::in_transaction(...)` 为唯一公开事务入口；未 `commit()` 即析构（遗弃事务）时，若连接处于干净空闲态则自动向连接池排入异步 `ROLLBACK` 回收连接，否则直接关闭淘汰连接。语句与完成操作都是惰性的；冷操作可在语句运行时准备，只有“启动重叠操作”抛 `std::logic_error`，且被拒绝的操作不中止已持有事务的语句。
- **逐次事务选项**：`tx.with_options(options)` 与 `tx.with_statement_policy(policy)` 派生 `db_transaction_operations` 视图，支持全部 `query` / `execute` 形式、`.pipeline()` 与 `.repository<E>()`；视图按值复制选项与策略，随事务状态移动，不延长租约。原事务结束后，使用视图发起操作会抛 `std::logic_error`，不会重新取池连接。
- **PostgreSQL 专属执行扩展**：`NOTIFY`、事务级咨询锁（`pg_advisory_xact_lock`）与服务端游标（`DECLARE` / `FETCH` / `CLOSE`）定义于 [`"ruvia/db_pg_query.h"`](#api-db-pg-h) 的 `pg_executor`（按值持有 `db_executor`）与 `pg_transaction`（弱引用活跃事务状态），在构造期即校验连接池驱动为 `postgresql`（MariaDB 连接上抛 `std::invalid_argument`）。
- **查询结果缓存**：[`db_query_cache_registration`](#api-db-config-h) 可直接接入 [`make_memory_query_cache_store()`](#api-db-query-cache-store-h)、自定义存储或已注册的 Redis 别名（需 `RUVIA_ENABLE_REDIS`）。用 `db.with_cache(options).query(q)` 或 `db.with_cache(options).repository<E>()` 选择池化查询结果缓存，不改变 `db` 和 `q`。同一 Worker 上同键并发未命中只执行一次数据库查询；等待者使用各自的超时和停止令牌。条目超过存储上限时照常返回结果，不写入缓存。普通提交与隐式 DDL 提交均在**释放/关闭数据库连接池槽位之后**再执行缓存失效。读写标签与失效时机见下文 `db_query_result_cache`。

- **SQL 词法跳读（内部实现）**：参数占位符计数与迁移单语句校验共享方言词法跳读，跳过字符串字面量、引号标识符与普通注释（MariaDB 遵循 `NO_BACKSLASH_ESCAPES` 与 `--` 后接空白规则，PostgreSQL 支持双写定界符、`E'...'`、`$$...$$`/`$tag$` 美元引号及嵌套 `/* */` 注释），其中的 `?`、`$1`、`;` 不计为语法。

#### 4.1.2 枚举

`db_driver`、`db_transaction_isolation`、`db_transaction_access_mode`、`db_statement_policy` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（执行器、客户端与事务头均包含该头）。`"ruvia/db_result.h"` 定义：

| 枚举 | 枚举值 | 说明 |
| --- | --- | --- |
| `enum class db_error_kind : std::uint8_t` | `unique_violation`, `foreign_key_violation`, `check_violation`, `not_null_violation`, `serialization_failure`, `deadlock_detected`, `lock_timeout`, `statement_timeout`, `connection_lost`, `syntax_or_schema_error`, `data_conversion_error`, `protocol_mismatch`, `other` | `db_error::kind()` 的 13 类跨方言语义错误分类 |
| `enum class db_value_type : std::uint8_t` | `null`, `string`, `signed_value`, `unsigned_value`, `double_`, `bool_`, `bytes`, `civil_date`, `utc_microseconds`, `uuid`, `decimal` | `db_value::type()` 与 `db_field::type()` 的判别结果 |

#### 4.1.3 配置结构

`db_transaction_options`、`db_config`、`db_cache_config`、`db_query_cache_registration`、`db_cache_options`、`db_registration_config` 定义于叶子头 [`"ruvia/db_config.h"`](#api-db-config-h)（`"ruvia/db_executor.h"` 包含该头），详细字段与契约见 [4.6](#api-db-config-h)；可插拔缓存存储接口 `db_query_cache_store` 与 `db_cache_generation_expectation` 见 [4.7 `"ruvia/db_query_cache_store.h"`](#api-db-query-cache-store-h)。

#### 4.1.4 `db_error_info`、`db_error` 与可重试事务冲突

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
| `const std::error_code& code() const noexcept`（继承自 `std::system_error`） | 失败错误码；类别与 generic 中断映射见 [3.1](#api-entity-storage-h) |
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

#### 4.1.5 参数值 `db_value` 与 `db_mapped_value`

**`template <typename t_type> concept db_mapped_value`**：独立于 `db_rows` 拥有文本或字节的映射值类型——原生整数/浮点、`bool`、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`，以及它们的一维 `std::vector`；`std::optional` 包装（含可空数组元素）保持成立；`std::string_view`、`byte_view`、引用与嵌套数组不满足。ORM 映射结果使用此约束。

**`class db_value final`**：一个 SQL 参数值。文本与字节形态借用源缓冲，直到数据库操作同步克隆参数；读取与存储形态不同的取值函数抛 `std::bad_variant_access`，从不隐式转换。

| 声明 | 说明 |
| --- | --- |
| `db_value(std::nullptr_t)` | SQL `NULL` |
| `db_value(const char* value)` / `db_value(std::string_view value)` | 借用文本；`std::string` 左值经此借用，拥有型字符串右值隐式构造重载 `= delete` |
| `db_value(byte_view value)` / `db_value(const ruvia::model_bytes& value)` / `db_value(const std::vector<std::byte>& value)` | 二进制字节参数（PostgreSQL `BYTEA` / MariaDB `BLOB`）；借用源字节，`ruvia::model_bytes&&` 与 `std::vector<std::byte>&&` 隐式构造重载 `= delete` |
| `static db_value owned(std::string value) noexcept`<br>`static db_value owned(model_string value) noexcept`<br>`static db_value owned(std::string_view value)`<br>`static db_value owned(const char* value)`<br>`static db_value owned(ruvia::model_bytes value) noexcept`<br>`template <typename allocator_type> static db_value owned(std::vector<std::byte, allocator_type> value)`<br>`static db_value owned(byte_view value)`<br>`static db_value owned(db_value value)` | 全部 8 个 `[[nodiscard]]` 显式拥有化静态工厂：零拷贝接管拥有型容器或深拷贝文本/字节视图（`const char* == nullptr` 转为 SQL `NULL`；`owned(db_value)` 将借用文本/字节视图克隆为自拥有副本，标量与 `NULL` 原样返回），可安全存入跨表达式存活的 `std::vector<db_value>` |
| `db_value(bool value)` | 布尔 |
| `db_value(const uuid& value)` / `db_value(const decimal& value)` / `db_value(civil_date value)` / `db_value(utc_seconds / utc_milliseconds / utc_microseconds value)` | 类型化富值参数（[`model_scalars.h`](ruvia-web.md#api-model-scalars-h)），保留强类型变体（`uuid`、`decimal`、`civil_date`、`utc_microseconds`）供驱动按二进制或文本线格式绑定 |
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

#### 4.1.6 结果类型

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
| `template <typename Projection, typename F> void for_each_borrowed(F&& visit) const&` | 按结果顺序同步调用 `visit(const db_projection_view<Projection>&)`，只接受返回 `void` 的回调；`const&& = delete`。须包含 [`"ruvia/db_entity_codec.h"`](#api-db-entity-codec-h)，借用规则与示例见 5.2.4 |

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
| `std::span<const std::string> column_names() const& RUVIA_LIFETIMEBOUND` | `query_stream()` 完成即可用（含零行）；读取、EOF、关闭后仍有效，直到流对象销毁 |
| `std::span<const std::string> column_names() const&& = delete` | 禁止临时流 |
| `task<std::optional<db_row>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND` | 读一行（仅左值可调用）；`std::nullopt` 表示结束；单次期限包含 EOF / 尾部结果排空；行字段借用至下一次 `read()` / `close()` |
| `task<void> close(operation_options operation = {}) & RUVIA_LIFETIMEBOUND` | 关闭（仅左值可调用）；可重复调用，使用独立期限 |

#### 4.1.7 命令面 `db_command_set<surface_type>`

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

#### 4.1.8 `db_executor`

`class db_executor final : public db_command_set<db_executor>`：池化执行器，可复制的命令能力。

**独占非事务会话**（[`db_session.h`](../ruvia-db/include/ruvia/db_session.h)）：`co_await db.in_session(fn, options)` 在一个池槽位上等待 `fn(db_session&) -> task<T>`，返回 `T` 或传播异常。不启动事务，回调失败不会回滚已提交的语句。`db_session&` 不能复制或移动，`with_options()`、`with_statement_policy()`、`pipeline()`、`repository<E>()` 以及尚未启动的命令都不能跨回调使用。持有槽位期间禁止等待其他远程 I/O 或重入同别名的外层执行器。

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
| `db_pipeline pipeline(operation_options options = {}) const` | 创建绑定池化执行器的批量流水线（见 4.1.10） |
| `template <typename entity_type> db_repository<entity_type> repository() const` | 实体仓储，见 [`db_repository.h`](#api-db-repository-h) |
| `task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const` | 流式查询 |
| `query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete` | 拒绝花括号临时参数表 |
| `template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type> requires (db_parameter<params_type> && ...) task<db_stream_result> query_stream(params_type&&... params) const` | 编译期校验的流式查询 |
| `template <typename... params_type> requires db_parameter_pack<params_type...> task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const` | 参数包流式查询 |
| `template <db_transaction_callback fn_type> task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options options = {}) const` | 唯一公开事务入口。需要超时或取消时用 `db.with_options(opts).in_transaction(fn, tx_options)`。同步校验 `retry_base_delay_` / `retry_max_delay_` 后返回冷任务，执行时开启并持有事务、运行 `fn(tx)`（`db_transaction_callback` 约束 `fn(tx)` 返回 `task<T>`）；正常返回且 `tx.active()` 时自动 `commit()`，异常且 `tx.active()` 时尽力 `rollback()`；若错误满足 `is_retryable_db_error` 且未达 `options.max_retries_`，按 Full-Jitter 指数退避重试。回调内严禁等待外部远程 I/O 或重入同别名外层 `db_executor` |

另继承 [4.1.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。PostgreSQL `NOTIFY` 见 [`pg_executor::notify`](#api-db-pg-h)。

**`class db_cached_executor final`**：可复制、不可赋值的池化查询视图。视图继承 `db_executor` 的操作域、请求取消、超时和语句策略，在调用 `with_cache` 时复制 `id_`、`tags_` 并校验有效期；也可在视图上继续调用 `with_options(...)` / `with_statement_policy(...)` 派生收紧期限或调整预处理策略的子视图。更改或销毁原始输入不会影响视图及其返回的冷任务。

| 声明 | 说明 |
| --- | --- |
| `db_cached_executor with_options(operation_options options) const` | 派生附加用户取消或更紧超时的缓存视图（契约同 `db_executor::with_options`） |
| `db_cached_executor with_statement_policy(db_statement_policy policy) const` | 派生使用指定语句预处理策略的缓存视图 |
| `db_statement_policy statement_policy() const noexcept` | 当前缓存视图生效的语句预处理策略 |
| `const worker_ref& worker() const& RUVIA_LIFETIMEBOUND`（`const&& = delete`） | 所属 Worker |
| `task<db_rows> query(const db_query& query) const` | 查询并缓存可复用的行集；写入、含写入 CTE 或行锁的语句仍执行 SQL，不读写结果条目 |
| `task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const` | 共享一个截止期，分别查询行集和计数；两步单独判定能否缓存、是否命中 |
| `template <typename E> db_repository<E, db_cached_executor> repository() const` | 绑定缓存策略的仓储，见 [5.3](#api-db-repository-h) |

```cpp
ruvia::db_query q;
q.select(ruvia::db_selection::star()).from("users");
auto direct = co_await db.query(q);
auto cached = db.with_cache({.duration_ = std::chrono::seconds(30)});
auto rows = co_await cached.query(q);
auto page = co_await cached.repository<user>().find_and_count({.limit_ = 20});
```

视图不提供原始 SQL、事务、流水线或流式读取入口。`id_` 为空时按 SQL 与参数区分条目；非空时同一别名下的相同 id 按行集、单行、存在性、计数分别缓存，**同一形状不再区分 SQL 和参数**。请勿在不同用户、权限、筛选条件或分页之间复用同一个显式 id。`remove(id)` 一次移除全部形状。

#### 4.1.9 `db_transaction` 与 `db_transaction_operations`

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

另继承 [4.1.7](#api-db-executor-h) 的全部 `&` 形式 `query` / `execute`。PostgreSQL 事务内 `NOTIFY`、咨询锁与服务端游标见 [`pg_transaction`](#api-db-pg-h)。

`class db_transaction_operations final : public db_command_set<db_transaction_operations>`：事务的借用选项视图。复制选项与语句策略，不复制或续持租约；仓储 / Builder 按值保存视图。提交、回滚、事务失败、所有者销毁或所属作用域关闭后，派生视图或发起命令同步抛 `std::logic_error`。已返回的普通冷任务只借用事务状态，不借用视图；须在销毁事务所有者之前完成或丢弃。

| 声明 | 说明 |
| --- | --- |
| `db_transaction_operations(const db_transaction_operations& other) noexcept` | 复制弱引用与选项快照 |
| `db_transaction_operations& operator=(const db_transaction_operations&) = delete` | 不可赋值 |
| `db_transaction_operations with_options(operation_options options) const` | 在当前选项上再派生（只能收紧）；事务已失效时拒绝 |
| `db_transaction_operations with_statement_policy(db_statement_policy policy) const` | 在当前视图上覆盖语句预处理策略；事务已失效时拒绝 |
| `db_pipeline pipeline(operation_options options = {}) const` | 继承当前选项与语句策略创建事务内批量流水线 |
| `template <typename entity_type> db_repository<entity_type, db_transaction_operations> repository() const` | 带选项的事务内仓储 |

另继承 [4.1.7](#api-db-executor-h) 的全部 `const&` 形式 `query` / `execute`。

#### 4.1.10 `db_pipeline_result` 与 `db_pipeline`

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

#### 4.1.11 `db_query_result_cache`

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

#### 4.1.12 `db_statement_runner`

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

#### 4.1.13 `db_client`（`RUVIA_ENABLE_DATABASE`）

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

#### 4.1.14 宿主安装器与能力解析函数（`db_installer` / `borrowed_db_installer` / `use_db` / `bind_db` / `db`）

| 声明 | 说明 |
| --- | --- |
| `class db_installer final`<br>`void operator()(worker_capability_catalog& catalog) const`<br>`void operator()(application& app) &&` / `void operator()(test_app& app) &&`（宿主重载仅右值可调用，`void operator&() const = delete`）<br>`db_installer use_db(db_registration_config config) noexcept`<br>`db_installer use_db(db_config config) noexcept`<br>`db_installer clear_db() noexcept` | 直接配置能力目录，或通过 `app.install(...)` / `test_app.install(...)` 在停机态宿主上注册（`use_db`）或清空（`clear_db`）Worker 本地 SQL 连接池；注册别名由安装器借用至安装时，之后由目录持有副本 |
| `class borrowed_db_installer final`<br>`void operator()(router& target) &&` / `void operator()(test_app& target) &&`（仅右值可调用，`void operator&() const = delete`）<br>`borrowed_db_installer bind_db(borrowed_text alias, const db_client& client RUVIA_LIFETIMEBOUND) noexcept`（`const db_client&& = delete`） | 面向 `router.install(...)` / `test_app.install(...)` 的一次性右值安装器，按别名借用独立 `db_client`；安装器借用别名至安装时，宿主随后持有别名副本（`borrowed_text` 编译期拒绝临时 `std::string`；客户端须同 Worker 且晚于宿主关闭） |
| `template <typename host_type> db_executor db(const worker_services_access<host_type>& host)`<br>`template <typename host_type> db_executor db(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主 获取当前 Worker 本地 `db_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-db-migration-h"></a>

### 4.2 `"ruvia/db_migration.h"` —— 启动期迁移

源码：[../ruvia-db/include/ruvia/db_migration.h](../ruvia-db/include/ruvia/db_migration.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.2.1 定位与使用指引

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

#### 4.2.2 API 目录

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

### 4.3 `"ruvia/db_expr.h"` / `"ruvia/db_query.h"` —— 跨方言表达式与 SQL AST 构建器

源码：[../ruvia-db/include/ruvia/db_expr.h](../ruvia-db/include/ruvia/db_expr.h)、[../ruvia-db/include/ruvia/db_query.h](../ruvia-db/include/ruvia/db_query.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.3.1 定位与使用指引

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

#### 4.3.2 枚举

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

#### 4.3.3 选项与值结构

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

#### 4.3.4 `db_expression`

`class db_expression final`：一个 Query 地址稳定 AST 内的节点句柄，由 `db_expr::expression(query)` 等产生；任何操作在返回冷异步操作后不保留此视图。

| 声明 | 说明 |
| --- | --- |
| `db_expression() noexcept = default` | 空句柄 |
| `bool empty() const noexcept` | 是否为空 |

#### 4.3.5 `db_predicate`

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

#### 4.3.6 `db_expr`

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
| `template <db_parameter v_type> static db_expr value(v_type&& val)` | 绑定值（参数约束见 [4.1.5](#api-db-executor-h)） |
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

#### 4.3.7 `db_selection`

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

#### 4.3.8 `db_tuple`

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

#### 4.3.9 `db_statement`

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

#### 4.3.10 `db_query_clauses` 与 `db_query`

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
| `db_statement compile(db_driver driver, db_parameter_mode mode = db_parameter_mode::bound) const` | 生成目标方言语句；限制见 [4.3.1](#api-db-query-h) |

#### 4.3.11 `class db_values_builder final`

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

### 4.4 `"ruvia/db_schema.h"` —— 跨方言 DDL 构建器

源码：[../ruvia-db/include/ruvia/db_schema.h](../ruvia-db/include/ruvia/db_schema.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 4.4.1 定位与使用指引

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

#### 4.4.2 枚举

| 枚举 | 枚举值 |
| --- | --- |
| `enum class db_referential_action : std::uint8_t` | `no_action`, `restrict`, `cascade`, `set_null`, `set_default` |
| `enum class db_constraint_kind : std::uint8_t` | `primary_key`, `unique`, `foreign_key`, `check` |

#### 4.4.3 定义结构

所有 `borrowed_text` / `std::vector<borrowed_text>` 字段借用文本，在入口同步消费；`db_type_definition` 见 [4.3](#api-db-query-h)，`order_direction` 见 [3.1](#api-entity-storage-h)，`db_generated_type`（`none`、`stored`、`virtual_`）见 [`db_entity.h`](#api-db-entity-h)。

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

#### 4.4.4 `db_schema_clauses` 与 `db_schema`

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
| `std::vector<db_migration> compile(std::string_view id) const` | 生成迁移（批次规则见 [4.4.1](#api-db-schema-h)） |
| `db_driver driver() const noexcept` | 目标方言 |

<a id="api-db-pg-h"></a>

### 4.5 PostgreSQL 专有类型、查询、批量写入、通知订阅、ORM 扩展、DDL、PL/pgSQL 与 TimescaleDB

源码：[db_pg_types.h](../ruvia-db/include/ruvia/db_pg_types.h)、[db_pg_query.h](../ruvia-db/include/ruvia/db_pg_query.h)、[db_pg_listener.h](../ruvia-db/include/ruvia/db_pg_listener.h)、[db_pg_schema.h](../ruvia-db/include/ruvia/db_pg_schema.h)、[db_pg_repository.h](../ruvia-db/include/ruvia/db_pg_repository.h)

编译门槛：`RUVIA_ENABLE_POSTGRESQL`（纯 SQL/DDL 生成无需运行时连接；`pg_executor` / `pg_transaction` / `pg_session` 运行时要求目标池驱动为 `db_driver::postgresql`）。按职责选择公开头：
- `"ruvia/db_pg_types.h"`：纯同步叶子头（`pg_*` 枚举、`pg_cursor_count`、查询/游标/冲突选项结构）；
- `"ruvia/db_pg_query.h"`：`pg_expr`、`pg_field_reference` / `pg_column`、`pg_query`、`pg_executor`、`pg_transaction`、`pg_session` 和 `pg_unnest_batch`；批量列须等长，追加失败不留下半列。日期按 PostgreSQL 标量规则编码，支持 BC 和扩展年份，非法日期抛 `std::invalid_argument`；
- `"ruvia/db_pg_listener.h"`：`pg_listener(loop, config)` 持有池外专用连接。按顺序等待 `connect()`、`listen(channel)`、`receive()`，退订用 `unlisten(channel)` / `unlisten_all()`。任务必须在所属 Worker 上启动，同一时刻只能有一个在途操作；
  - `receive()` 返回的 `pg_notification` 包含 `channel_`、`payload_` 和 `backend_pid_`。任意线程调用 `close()` 或 Worker 停止时，接收返回 `std::nullopt`。
  - 等待通知时取消或超时抛 `db_error`，保留订阅且不消费已排队的通知。传输失败或中断已发送但尚未收完结果的订阅命令会断开连接，须重新连接并订阅。
- `"ruvia/db_pg_schema.h"`：DDL/过程/TimescaleDB 选项结构、`pg_procedure`、`pg_timescale`、`pg_schema`（零 `db_pg_query.h` / `db_executor.h` 依赖）；
- `"ruvia/db_pg_repository.h"`：`pg_query_builder<E>`、`pg_write_query_builder<E>`。

`receive(options)` 返回 `std::optional<pg_notification>`（`channel_`、`payload_`、`backend_pid_`）。关闭或 Worker 停止返回空；取消和过期优先于已排队的通知，不消费它。每次等待读取还受 `read_timeout_` 限制。接收超时或取消抛 `db_error` 并保留订阅；传输故障或已发送、尚未排空的订阅命令中断则断开，须重新连接并订阅。`close()` 幂等，可跨线程调用。析构后先前取得的冷任务不再访问原对象：接收返回空，建连或订阅报告 `backend_error_code::closing`。

#### 4.5.1 定位与编译期方言隔离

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

#### 4.5.2 枚举、强类型计数与定义结构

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
| `pg_conflict_options` | — | `std::variant<db_do_update, db_do_nothing>` | 必选 | 复用 [4.3](#api-db-query-h) 的冲突目标与动作，编译期排除 `db_any_unique_key` |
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
| `pg_schema_column` | `name_` / `type_` / `nullable_` (`false`) / `primary_key_` (`false`) / `unique_` (`false`) / `default_value_` / `generated_type_` (`none`) / `as_expression_` | 同 `db_schema_column` | 同 [4.4.3](#api-db-schema-h) | 可移植列字段 |
| | `identity_` | `pg_identity` | `pg_identity::none` | `GENERATED {BY DEFAULT \| ALWAYS} AS IDENTITY` |
| `pg_schema_constraint` | `name_` / `kind_` (`check`) / `columns_` / `referenced_table_` / `referenced_columns_` / `on_delete_` (`no_action`) / `on_update_` (`no_action`) / `check_` | 同 `db_schema_constraint` | 同 [4.4.3](#api-db-schema-h) | 可移植约束字段 |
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

#### 4.5.3 `pg_expr` 与 `pg_field_reference`（`pg_column`）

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

#### 4.5.4 `pg_query`、`pg_query_builder` 与 `pg_write_query_builder`

**`class pg_query final : public db_query_clauses<pg_query>`**：公有继承 `db_query_clauses<pg_query>` 共享全部可移植子句（见 [4.3.10](#api-db-query-h)），全部链式修改方法均同时提供 `& RUVIA_LIFETIMEBOUND`（返回 `pg_query&`）与 `&& RUVIA_LIFETIMEBOUND`（返回 `pg_query&&`）重载。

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

#### 4.5.5 `pg_executor` 与 `pg_transaction`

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

#### 4.5.6 `pg_procedure`、`pg_timescale` 与 `pg_schema`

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

### 4.6 `"ruvia/db_config.h"` —— 数据库与查询缓存配置叶子头

源码：[../ruvia-db/include/ruvia/db_config.h](../ruvia-db/include/ruvia/db_config.h)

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
| `tls_` | `client_tls_config` | `{}` | 出站 TLS 配置，见 [`client_transport_config.h`](ruvia-web.md#api-client-transport-config-h)；PostgreSQL 与 MariaDB 支持内存 PEM、加密私钥及 `server_name_` / 主机名校验，拒绝 `insecure_skip_verify` |
| `database_` | `std::string` | 空 | 数据库名 |
| `pool_size_per_worker_` | [`positive_size`](ruvia-http.md#api-checked-integer-h) | `1` | 启动时打开；强类型保证 `>= 1`（传入 `0` 抛 `std::invalid_argument`） |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 建连期限；`std::nullopt` 关闭。整数 chrono 输入向上取整为毫秒并在窄化前饱和（以下各超时同）。`timeout_duration` 见 [`timeout_duration.h`](ruvia-core.md#api-timeout-duration-h) |
| `read_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可读等待上限（毫秒精度，含独占事务与流），两种驱动均适用 |
| `write_timeout_` | `std::optional<timeout_duration>` | `{}` | 单次 socket 可写等待上限 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 单条语句期限 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(2)` | 等待池中空闲连接的期限 |
| `transaction_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(60)` | 单次连接租约（事务 / 流）的整体截止期，语义见 [4.1.1](#api-db-executor-h)；`db_migrator` 对事务型迁移同样适用 |
| `statement_policy_` | `db_statement_policy` | `db_statement_policy::cached` | 连接池默认预处理语句策略；可由 `with_statement_policy(policy)` 覆盖，`db_pipeline` 还可按命令覆盖 |

**`struct db_cache_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `duration_` | `timeout_duration` | `std::chrono::seconds(1)` | 默认缓存时长（必须为正） |
| `ignore_errors_` | `bool` | `false` | 缓存读写错误是否被忽略（取消/关闭与分配失败始终传播） |
| `key_prefix_` | `std::string` | `"ruvia:query-result-cache"` | 键前缀；多个数据库共用同一底层存储时应区分 |

**`struct db_query_cache_registration final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `backend_` | `db_query_cache_backend` | `"default"` | Redis 别名，或内存 / 自定义存储指针 |
| `policy_` | `db_cache_config` | `{}` | 缓存策略 |

`db_query_cache_backend` 是 `std::variant<std::string, std::shared_ptr<db_query_cache_store>>`。字符串必须为非空 Redis 别名，启动时解析到同一 Worker 已注册的 Redis；传入非空[内存或自定义存储](#api-db-query-cache-store-h)则不依赖 Redis。空指针不会回退到默认别名，注册时抛 `std::invalid_argument`。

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

### 4.7 `"ruvia/db_query_cache_store.h"` —— 可插拔数据库查询缓存存储

源码：[../ruvia-db/include/ruvia/db_query_cache_store.h](../ruvia-db/include/ruvia/db_query_cache_store.h)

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

**`struct db_memory_query_cache_options final`**：三个字段均为 [`positive_size`](ruvia-http.md#api-checked-integer-h)，非正数抛 `std::invalid_argument`。

| 字段 | 默认值 | 说明 |
| --- | --- | --- |
| `capacity_` | `4096` | 实例可保留的最大条目数，均分至各分片，余数分摊给前面的分片 |
| `shard_count_` | `16` | 实际分片数不超过 `capacity_`；各片独立按最近最少使用（LRU）淘汰，热点分片可能先满 |
| `max_entry_bytes_` | `1048576` | 单条编码结果的字节上限（含标签和行元数据）。超过时 `set` / `compare_and_set` 返回 `false`，不覆盖已有值 |

内存条目使用单调时钟，读取不续期，到期即未命中并惰性回收；非正 TTL 抛 `std::invalid_argument`。容量不含外部仍持有的快照或行集。代际计数不参与淘汰，也不被 `clear_prefix` 删除，以免迟到的回填重新匹配旧代数；应控制显式失效的标签和 id 的种类数。

**`struct db_cache_snapshot final`**：`value_` 为 `std::shared_ptr<const std::string>`，指向不可变的原始字节；未命中或只查代数时为空指针。`generations_` 为 `std::vector<std::uint64_t>`，与请求代际键一一对应（含重复键，缺席为 `0`）。条目和代数取自同一个原子快照，原始字节的依赖代数仍须与当前值比较。

**`struct db_cache_generation_expectation final`**（传递给 `compare_and_set` 的单条代际期望）：

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `generation_key_` | `std::string` | `{}` | 拥有型代际键名（由缓存层按前缀与表/标签名派生） |
| `expected_generation_` | `std::uint64_t` | `0` | 期望当前代际号（缺席视为 `0`） |

`class db_query_cache_store`：数据库查询结果缓存的可插拔存储抽象基类（不可拷贝、不可移动）。同步 `get_shared` 以 `std::string_view` / `std::span` 零拷贝借用查询参数；所有异步虚方法统一按值接收拥有型 `std::string` 与 `std::vector`，自定义存储可直接实现为惰性 `co_await` 协程而不会产生悬垂视图。取消、关闭和分配失败始终传播；查询时其他存储错误遵循 `db_cache_config::ignore_errors_`。

同步 `get_shared` 和异步 `get` 使用同一个 `db_cache_snapshot` 契约。两者均可传 `key = std::nullopt` 只读取代际。查询仅在 `get_shared` 返回 `std::nullopt`（不支持同步读取）时调用 `get`，未命中或条目过期不会触发二次读取。回填时用本次快照的代际执行 CAS；拿不到有效代际时不回填。内置 Redis 存储用一次 `MGET` 读取条目和所有代际，写入前按包含代际的完整回复估算 `max_reply_bytes_`。

| 声明 | 说明 |
| --- | --- |
| `virtual ~db_query_cache_store() = default` | 虚析构（拷贝/移动构造与赋值均 `= delete`，默认构造为 `protected`） |
| `virtual std::optional<db_cache_snapshot> get_shared(std::optional<std::string_view> key, std::span<const std::string_view> generation_keys = {}) const` | 同步快照，不进行远程 I/O；默认返回 `std::nullopt`。支持的存储在未命中时仍返回包含代际的快照 |
| `virtual task<db_cache_snapshot> get(std::optional<std::string> key, std::vector<std::string> generation_keys = {}, operation_options options = {}) = 0` | 任务启动时读取快照；未命中时 `value_` 为空指针，代际仍有效 |
| `virtual task<bool> set(std::string key, std::string value, std::chrono::milliseconds ttl, operation_options options = {}) = 0` | 按正 `ttl` 写入原始缓存字节；返回是否写入成功 |
| `virtual task<void> remove(std::string key, operation_options options = {}) = 0` | 删除指定缓存键 |
| `virtual task<void> clear_prefix(std::string prefix, operation_options options = {}) = 0` | 删除所有以 `prefix` 开头的缓存条目 |
| `virtual bool accepts_entry_size(std::size_t size, std::size_t generation_count = 0) const noexcept = 0` | 判断存储能否安全写入并连同 `generation_count` 个代际读回 `size` 字节条目，返回 `false` 时跳过写入但不使查询失败 |
| `virtual task<bool> compare_and_set(std::string key, std::string value, std::chrono::milliseconds ttl, std::vector<db_cache_generation_expectation> expected_generations, operation_options options = {}) = 0` | 仅当全部 `expected_generations` 与存储当前代际号一致时原子写入；失配返回 `false` |
| `virtual task<void> advance_generations(std::vector<std::string> generation_keys, operation_options options = {}) = 0` | 原子递增 `generation_keys` 对应的代际计数 |
| `std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis)` | 仅 `RUVIA_ENABLE_REDIS`：创建内置 Redis 查询缓存存储，借用所属 Worker 上的 `redis` |

---

<a id="db-orm"></a>

## 5. 关系型 ORM

以宏（或等价的 CRTP 宿主基类）声明 SQL 实体、列、关系与投影，用 `Entity::column<"name">()` 构造类型安全的条件、排序与赋值，再经 `db_repository<entity_type>` 与读写 Builder 执行。本章四个头均仅在 `RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL` 开启时安装可用（`ruvia::db` 随之 PUBLIC 定义 `RUVIA_ENABLE_DATABASE`）。连接、执行器、事务与 `db_statement_runner` 见 [SQL 执行 API](#api-db-executor-h)，表达式与 SQL AST 见 [`"ruvia/db_query.h"`](#api-db-query-h)，DDL 生成见 [`"ruvia/db_schema.h"`](#api-db-schema-h)。

示例：[../examples/sql_orm.cpp](../examples/sql_orm.cpp)。

<a id="api-db-entity-h"></a>

### 5.1 `"ruvia/db_entity.h"` —— 实体、列、关系、投影与字段引用

源码：[../ruvia-db/include/ruvia/db_entity.h](../ruvia-db/include/ruvia/db_entity.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 5.1.1 定位要点

- **带回退的读取**：`get_or<"field">(fallback)` 返回拥有型值。关系已加载时深克隆实体或集合；未加载时可用左值默认关系而不消耗它。
- **声明即约束**：`db_column` 类体内经顶层 `std::optional` 拒绝断言及统一的 `static_assert(detail::valid_db_column_options<t_type>(options_type), "invalid db_column options")` 在编译期拦截非法列选项组合（同时公开编译期谓词 `valid_db_column_options<T>(opts)`）；实体成员名（列与关系）必须唯一。
- **映射值必须拥有数据**：列类型受 [`db_mapped_value`](#api-db-executor-h) 约束：原生整数/浮点、`bool`、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM` 及其一维 `std::vector`；数组元素可为 `std::optional<T>` 表示元素 `NULL`。`std::string_view`、`byte_view`、引用、嵌套数组在编译期被拒绝。
- **可空列不用 optional**：顶层列类型写值类型，在 `db_column_options` 中设 `.nullable_ = true`，以 `set_null<"x">()` / `is_null<"x">()` 表示 SQL `NULL`；顶层 `std::optional` 由 `static_assert` 拒绝。
- **三态字段与脏位追踪**：每列处于 unset / null / value 之一，并由紧凑脏位图追踪自解码或 `clear_dirty()` 以来的写入变更。unset 列在 `INSERT` 时写 `DEFAULT`，`repo.update(entity)` 与 `set(changes)` 仅将变脏的可写列写入 `UPDATE`；`get` 只读 value 态。
- **只移不拷与显式克隆**：实体与拥有型投影禁止隐式拷贝（`= delete`），提供移动构造、移动赋值与深拷贝 `clone() const`（同步克隆脏位图与已加载关系子树）；集合结果为 [`entity_rows<E>`](#api-entity-storage-h)。同一投影 `P` 可以通过 `db_rows::for_each_borrowed<P>` 同步读取，回调中的 `db_projection_view<P>` 不能移动或克隆。
- **关系分组与惰性校验**：多个关系可用 `RUVIA_DB_RELATIONS(...)` 分组展开（便于把列声明与关系声明视觉分离）；关系目标元数据只在被消费（关系预加载、Schema 生成）时检查，因此相互引用与自引用实体可以先前置声明 `struct x;` 再定义。
- **类型安全列引用与关系引用**：`Entity::column<"x">()` 返回 `db_field_reference`（可隐式转换为 `db_expr`，并提供与 `db_expr`、另一 `db_field_reference` 及 `db_parameter` 绑定值的比较重载与赋值工厂）；`Entity::relation<"a.b">()` 在编译期校验点分关系路径并返回 `db_relation_reference`（可隐式转为 `borrowed_text` 或直接传给 `query_builder.with(...)`）。

#### 5.1.2 使用指引

```cpp
#include "ruvia/db_pg_query.h"
#include "ruvia/db_repository.h"

struct employee;

RUVIA_DB_ENTITY(department, "departments",
    RUVIA_DB_COLUMN(id, std::int64_t, ruvia::db_column_options{.primary_key_ = true}),
    RUVIA_DB_COLUMN(name, std::string),
    RUVIA_DB_RELATIONS(
        RUVIA_DB_ONE_TO_MANY(employees, employee, department)));

RUVIA_DB_ENTITY(employee, "employees",
    RUVIA_DB_COLUMN(id, std::int64_t, ruvia::db_column_options{.primary_key_ = true, .identity_ = true}),
    RUVIA_DB_COLUMN(department_id, std::int64_t),
    RUVIA_DB_COLUMN(name, std::string),
    RUVIA_DB_COLUMN(notes, std::string, ruvia::db_column_options{.nullable_ = true}),
    RUVIA_DB_COLUMN(tags, std::vector<std::string>),
    RUVIA_DB_COLUMN(revision, std::int32_t, ruvia::db_column_options{.version_ = true, .default_expression_ = ruvia::fixed_string{"1"}}),
    RUVIA_DB_RELATIONS(
        RUVIA_DB_MANY_TO_ONE(department, department, RUVIA_DB_JOIN_COLUMN(department_id, id))));

RUVIA_DB_PROJECTION(employee_summary,
    RUVIA_DB_COLUMN(id, std::int64_t),
    RUVIA_DB_COLUMN(label, std::string));

employee e;
e.set<"department_id">(1).set<"name">("Ada").set_null<"notes">();

auto where = employee::column<"department_id">() == 1
    && employee::column<"name">().like("A%")
    && ruvia::pg_column(employee::column<"tags">()).array_contains({"oncall"});
auto bump = employee::column<"revision">().increment(1); // db_assignment，不修改任何对象
auto order = employee::column<"id">().desc(ruvia::db_nulls_order::last);
constexpr auto rel = employee::relation<"department">(); // 编译期校验的关系路径引用
```

- **宏参数**：列名、关系名、`RUVIA_DB_JOIN_COLUMN` 的两列名与 `RUVIA_DB_ONE_TO_MANY` / `RUVIA_DB_INVERSE` 的反向关系名都写裸标识符（宏内 `#` 字符串化）；表名（`RUVIA_DB_ENTITY`、`RUVIA_DB_JOIN_TABLE`）写字符串字面量，可带 schema 前缀（如 `"app.users"`）。`RUVIA_DB_RELATIONS(...)` 可选，用于将一组关系描述符打包后展平到实体中。
- **宏结尾**：`RUVIA_DB_ENTITY(...)` / `RUVIA_DB_PROJECTION(...)` 展开不含末尾分号（与 `RUVIA_MODEL` / `RUVIA_ENUM` 一致），调用处统一写尾随 `;`（零 `-Wextra-semi` 警告）。
- **无宏声明**：宏只展开为宿主基类派生，可直接手写等价声明，所得类型同样满足 `db_entity` / `db_projection` 并用于 `db_repository`、`decode_db_rows` 与 Schema 生成，例如 `struct employee_summary final : ruvia::db_projection_base<employee_summary, ruvia::db_column<"id", std::int64_t>, ruvia::db_column<"label", std::string>> {};`（见 [5.1.9](#api-db-entity-h)）。
- **关系方向**：
  - 多对一（拥有方）：`RUVIA_DB_MANY_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(local_fk, target_pk), ...)`，可列多个连接列构成复合外键。
  - 一对多（反向方）：`RUVIA_DB_ONE_TO_MANY(field, Target, inverse_field)`，`inverse_field` 必须是 `Target` 上指回本实体的拥有方多对一关系。
  - 一对一：拥有方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_JOIN_COLUMN(...)...)`（或一个 `RUVIA_DB_JOIN_COLUMNS(...)`）；反向方 `RUVIA_DB_ONE_TO_ONE(field, Target, RUVIA_DB_INVERSE(owner_field))`，`owner_field` 须为拥有方一对一。
  - 多对多：拥有方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_JOIN_TABLE("join_table", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(owner_fk, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(target_fk, id))))`；反向方 `RUVIA_DB_MANY_TO_MANY(field, Target, RUVIA_DB_INVERSE(owner_field))`。
- **关系值访问与构造**：关系成员既可由预加载（[`"ruvia/db_repository.h"`](#api-db-repository-h) 的 `with<>()` / `with_relations(...)` Select-IN 批预加载或 `*_join_and_select` 单查询 JOIN 装配）填充，也可在内存组装或测试中经 `emplace_relation<"rel">()`（to-one）、`set_relation_null<"rel">()`（to-one 置 null）与 `ensure_relation_collection<"rel">()`（集合）直接构造，并经 `mutable_relation<"rel">()` 可变访问已加载关系；`get<"rel">()` 对 to-one 返回只读目标实体引用，对集合返回 `const entity_rows<Target>&`，未加载时抛 `std::logic_error("database entity relation is not loaded")`；to-one 无匹配时状态为 null。`set<"rel">()` 编译失败。静态 `Entity::relation<"a.b">()` 专用于构造编译期校验的 `db_relation_reference`。
- **数值输入**：`set<"x">()` 的 `bool` 列只接受 `bool`，整数列只接受标准整数，浮点列接受标准整数或浮点。数组与 optional 元素递归应用同一规则。整数越界与有限浮点溢出抛 `std::out_of_range`，保留原值与 unset/null 状态，部分失败不发布新数组。先自行显式转换会绕过对原值的检查。
- **生命周期列**：每个实体至多一个 `create_date_`、`update_date_`、`delete_date_`、`version_` 列。`create_date_` 只选择 Schema 默认值；`update_date_` 写 `now()`、`version_` 加 1 由 Repository 生成的 `UPDATE` 与冲突更新统一盖章（同语句显式赋值该列时以显式值为准）；`delete_date_` 启用软删除过滤与 `soft_delete` / `restore`，且自动视为可空。
- **计算列与只读列**：`.generated_type_ != none`（计算列）与 `.read_only_` 列不进入 ORM 生成的 `INSERT` / `UPDATE`，字段引用上的 `set` / `increment` 等写入成员对它们编译失败；计算列值经 `RETURNING`（如 `insert_builder(...).returning(...)`）回填。`.identity_`（自增标识）列仍可写：unset 时 `INSERT` 不写该列，由数据库生成。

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

**组合规则**（违反即触发 `db_column` 类体内统一的 `static_assert(detail::valid_db_column_options<t_type>(options_type), "invalid db_column options")`，也可由公开谓词 `valid_db_column_options<t_type>(options)` 编译期查询）：`identity_` 与计算列互斥；`read_only_` 不与 `identity_` / 计算列同用；`enum_name_` 只配 `inferred` / `array`；`identity_`、`version_` 要求非空整数；主键非空且非 `delete_date_`；每列至多一个生命周期角色；`update_date_` / `delete_date_` / `version_` 列必须可写。

**`template <fixed_string field_name, db_mapped_value t_type, db_column_options options_type = db_column_options{}> struct db_column final`**

| 成员 | 说明 |
| --- | --- |
| `static constexpr auto name` | `field_name` |
| `using value_type` | `t_type`（不能是 `std::optional`） |
| `static constexpr auto options` | 规范化后的选项（`delete_date_` 时 `nullable_ = true`） |
| `static constexpr db_data_type data_type` | `options_type.data_type_` 非 `inferred` 时取之，否则按类型推断 |
| `static consteval auto normalize_options(auto opts) noexcept` | 上述规范化函数 |

推断映射：`bool` → `boolean`；`std::int8_t` / `std::uint8_t` / `std::int16_t` → `small_int`；`std::uint16_t` / `std::int32_t` → `integer`；`std::uint32_t` / `std::int64_t` → `big_int`；`std::uint64_t` / `decimal` → `numeric`；`float` → `real`；`double` → `double_`；`std::string` / `ruvia::model_string` / `RUVIA_ENUM` → `text`；`ruvia::model_bytes` → `bytea`；`uuid` → `uuid`；`civil_date` → `date`；`utc_seconds` / `utc_milliseconds` / `utc_microseconds` → `timestamp_tz`；`std::vector<T>` → `array`；其他类型保持 `inferred`。

**类型特征与编译期校验函数**

| 声明 | 说明 |
| --- | --- |
| `template <db_mapped_value t_type> [[nodiscard]] consteval bool valid_db_column_options(const auto& options) noexcept` | 编译期判定 `db_column_options` 对列值类型 `t_type` 的组合是否合法（满足全部互斥、可空与生命周期角色规则） |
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
| `template <typename... relations_type> struct db_relation_pack final` | 空标记类型（无公开成员） | `RUVIA_DB_RELATIONS(...)` 生成的关系分组包，在 `db_entity_storage` 中展平并统一校验各元素均满足 `is_db_relation` |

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
| `using entity_type = e_type`<br>`using in_value_type = /*字符串列为 std::string_view，字节列为 byte_view，其余列（含数组列 std::vector<T>）为列值类型*/` | 所属实体类型及 `in` / `not_in` 列表元素入参类型（数组列仍为 `std::vector<T>`，但 `in` / `not_in` 经 `requires(!is_array && ...)` 禁用） |
| `constexpr db_field_reference() noexcept` | 无别名；按实体表名限定 |
| `explicit constexpr db_field_reference(borrowed_text alias) noexcept` | 显式指定表别名（借用文本）；空别名时按实体表名限定 |
| `constexpr db_field_reference(const db_field_reference&) noexcept = default` | 拷贝构造（引用只含借用别名，复制廉价） |
| `constexpr db_field_reference(db_field_reference&&) noexcept = default` | 移动构造 |
| `constexpr db_field_reference& operator=(const db_field_reference&) noexcept = default` | 拷贝赋值（纯粹 Rule-of-Zero 值语义，不重载 SQL 赋值运算符 `=` / `+=` / `-=`） |
| `constexpr db_field_reference& operator=(db_field_reference&&) noexcept = default` | 移动赋值 |
| `static constexpr std::string_view name() noexcept` | 列名 |
| `static constexpr std::string_view table_name() noexcept` | 实体表名 |
| `constexpr std::string_view alias() const noexcept` | 当前别名 |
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
| `db_assignment set_null_if_empty(std::string_view value) const` | 可写且可空 | `col = NULLIF(value, '')`，并按列的 `enum_name_` 或显式数据类型（长度、精度、小数位）转换 |
| `db_assignment set_default() const` | 可写 | `col = DEFAULT` |
| `db_assignment set_now() const` | 可写 | `col = now()` |
| `db_assignment set_excluded() const` | 可写 | `col = EXCLUDED.col` |
| `template <typename number_type = std::int64_t> db_assignment increment(number_type value = number_type{1}) const` | 可写、数值列；`number_type` 为整数或浮点且非 `bool` | `col = col + value` |
| `template <typename number_type = std::int64_t> db_assignment decrement(number_type value = number_type{1}) const` | 同上 | `col = col - value` |

**`template <typename e_type, fixed_string relation_path> class db_relation_reference final`**：编译期校验的点分关系路径引用，由 `Entity::relation<"a.b">()` 返回（`static_assert` 要求 `db_entity<e_type>` 且路径每一段均指向合法关系）。

| 声明 | 说明 |
| --- | --- |
| `using entity_type = e_type` | 根实体类型 |
| `constexpr db_relation_reference() noexcept = default` | 零尺寸编译期标记对象 |
| `static constexpr std::string_view path() noexcept` | 点分关系路径文本（如 `"department.employees"`） |

#### 5.1.8 声明宏

| 宏 | 展开 | 约束 |
| --- | --- | --- |
| `RUVIA_DB_COLUMN(name, value_type, ...)` | `::ruvia::db_column<::ruvia::fixed_string{#name}, value_type [, options]>` | 可选第三参数为 `db_column_options{...}` |
| `RUVIA_DB_JOIN_COLUMN(local, referenced)` | `::ruvia::db_join_column<::ruvia::fixed_string{#local}, ::ruvia::fixed_string{#referenced}>` | 两参数为裸标识符 |
| `RUVIA_DB_JOIN_COLUMNS(...)` | `::ruvia::db_join_columns<__VA_ARGS__>` | 实参为 `RUVIA_DB_JOIN_COLUMN` |
| `RUVIA_DB_INVERSE(name)` | `::ruvia::db_inverse<::ruvia::fixed_string{#name}>` | 反向端标记 |
| `RUVIA_DB_JOIN_TABLE(table, owner_columns_type, inverse_columns_type)` | `::ruvia::db_join_table<::ruvia::fixed_string{table}, owner_columns_type, inverse_columns_type>` | `table` 为字符串字面量；两列组为 `RUVIA_DB_JOIN_COLUMNS` |
| `RUVIA_DB_MANY_TO_ONE(name, target, ...)` | `::ruvia::db_many_to_one<::ruvia::fixed_string{#name}, target, __VA_ARGS__>` | 至少一个 `RUVIA_DB_JOIN_COLUMN` |
| `RUVIA_DB_ONE_TO_ONE(name, target, ...)` | `::ruvia::db_one_to_one<::ruvia::fixed_string{#name}, target, __VA_ARGS__>` | 拥有方传连接列（或一个 `RUVIA_DB_JOIN_COLUMNS`），反向方传一个 `RUVIA_DB_INVERSE` |
| `RUVIA_DB_ONE_TO_MANY(name, target, inverse)` | `::ruvia::db_one_to_many<::ruvia::fixed_string{#name}, target, ::ruvia::fixed_string{#inverse}>` | `inverse` 为裸标识符 |
| `RUVIA_DB_MANY_TO_MANY(name, target, mapping_type)` | `::ruvia::db_many_to_many<::ruvia::fixed_string{#name}, target, mapping_type>` | `mapping_type` 为 `RUVIA_DB_JOIN_TABLE(...)` 或 `RUVIA_DB_INVERSE(...)` |
| `RUVIA_DB_RELATIONS(...)` | `::ruvia::db_relation_pack<__VA_ARGS__>` | 将多个关系描述符分组包装，在 `db_entity_storage` 中自动展平 |
| `RUVIA_DB_ENTITY(name, table, ...)` | `struct name final : ::ruvia::db_entity_base<name, ::ruvia::fixed_string{table}, __VA_ARGS__> {}` | `table` 为字符串字面量；成员为列、关系或 `RUVIA_DB_RELATIONS(...)`；调用处加尾随 `;` |
| `RUVIA_DB_PROJECTION(name, ...)` | `struct name final : ::ruvia::db_projection_base<name, __VA_ARGS__> {}` | 成员只能是 `db_column`；调用处加尾随 `;` |

#### 5.1.9 实体存储与宿主基类

**`template <fixed_string table, typename... members_type> class db_entity_storage final`** —— SQL 实体的拥有型存储：列值（[`entity_value_storage`](#api-entity-storage-h)，含字段级脏位图）加关系槽（to-one 目标或 `entity_rows<Target>`，各自处于未加载 / null / 已加载）。编译期 `static_assert`：成员须为列、关系或 `RUVIA_DB_RELATIONS(...)` 分组；成员名唯一；`create_date_`、`update_date_`、`delete_date_`、`version_` 各至多一列。

| 成员 | 说明 |
| --- | --- |
| `using columns_type` / `using relations_type` | 列 / 关系描述符元组（声明顺序） |
| `template <fixed_string name> using member_value_type = ...`<br>`template <fixed_string name> using field_value_type = member_value_type<name>`<br>`template <fixed_string name> using relation_value_type = ...` | 按编译期成员名提取列或关系值类型（to-one 关系为 `Target`，集合关系为 `entity_rows<Target>`） |
| `static constexpr std::string_view table_name() noexcept` | 表名 |
| `template <fixed_string name> static consteval std::size_t column_index()` / `static consteval std::string_view column_name() noexcept` | 列位置与列名；未知列编译失败 |
| `db_entity_storage() = default` / 移动构造与移动赋值 `noexcept = default` | 所有列 unset、脏位清零、关系未加载；拷贝构造与拷贝赋值 `= delete` |
| `db_entity_storage clone() const` | 深拷贝全部已设置列、脏位图与已加载关系子树 |
| `template <fixed_string name> const member_value_type<name>& get() const& RUVIA_LIFETIMEBOUND` | 列返回值引用（unset 抛 `std::logic_error("entity column is not loaded")`，null 抛 `std::logic_error("entity column is null")`），关系返回目标实体或 `entity_rows<Target>`（未加载抛 `std::logic_error("database entity relation is not loaded")`）；`const&& = delete` |
| `template <fixed_string name> member_value_type<name> take() &&` | 移出列值、置回 unset 并清除该列脏位，或移出已加载关系并复位 |
| `template <fixed_string name, typename v_type> void set(v_type&& value)` | 写列、置 value 态并置脏该列；关系成员 `static_assert` 失败 |
| `template <fixed_string name> void set_null() noexcept(/*同列存储*/) requires(/*可空列*/)` | 清值、置 null 态并置脏该列 |
| `template <fixed_string name> void reset() noexcept(/*按成员种类*/)` | 列回到 unset 并清除该列脏位；关系回到未加载 |
| `template <fixed_string name> bool is_set() const noexcept` / `is_loaded() const noexcept` / `is_null() const noexcept` / `has_value() const noexcept` | 列：非 unset（`is_loaded` 等价 `is_set`）/ null / value；关系：已加载或已置 null / 已置 null / 已加载非空 |
| `bool is_dirty() const noexcept` / `template <fixed_string name> bool is_dirty() const noexcept requires(!is_relation<name>())` / `bool is_column_dirty(std::size_t index) const noexcept` | 查询整行是否有脏列 / 指定列是否变脏 / 按列下标查询脏位 |
| `template <fixed_string name> void mark_dirty() noexcept requires(!is_relation<name>())` / `void clear_dirty() noexcept` / `template <fixed_string name> void clear_dirty() noexcept requires(!is_relation<name>())` | 手动置脏指定列 / 清除全部列或指定列脏位 |
| `template <fixed_string name> relation_value_type<name>& emplace_relation() & RUVIA_LIFETIMEBOUND requires(/*to-one 关系*/)` | 原位构造目标实体并置为已加载，返回可变 `Target&`（仅可变左值可调用） |
| `template <fixed_string name> relation_value_type<name>& ensure_relation_collection() & RUVIA_LIFETIMEBOUND requires(/*集合关系*/)` | 未加载时初始化空 `entity_rows<Target>` 并置为已加载，返回可变集合（仅可变左值可调用） |
| `template <fixed_string name> relation_value_type<name>& mutable_relation() & RUVIA_LIFETIMEBOUND requires(/*关系*/)` | 可变访问已加载关系：to-one 返回 `Target&`，集合返回 `entity_rows<Target>&`；未加载或已置 null 抛 `std::logic_error("database entity relation is not loaded")`（仅可变左值可调用） |
| `template <fixed_string name> void set_relation_null() noexcept requires(/*to-one 关系*/)` | 清空目标并置为已加载 null 态 |

**`template <typename derived_type, fixed_string table, typename... members_type> class db_entity_base : public entity_owner<derived_type, db_entity_storage<table, members_type...>>`** —— SQL 实体的零开销 CRTP 宿主；`struct name final : db_entity_base<name, "table", members...> {};` 即满足 `db_entity`。值与脏位接口、`clone()`、`column_index` / `column_name` 继承自 [`entity_owner`](#api-entity-storage-h)，语义同上表。

| 成员 | 说明 |
| --- | --- |
| `using db_entity_type = derived_type` | 概念标记 |
| `using relations_type` / `template <fixed_string relation_name> using relation_value_type = ...` | 关系描述符元组与按关系名提取的目标值类型 |
| `static constexpr std::string_view table_name() noexcept` | 表名 |
| `template <fixed_string field_name> static constexpr db_field_reference<derived_type, field_name> column(borrowed_text alias = {}) noexcept` | 字段引用 |
| `template <fixed_string relation_path> static consteval db_relation_reference<derived_type, relation_path> relation() noexcept` | 编译期校验的点分关系路径引用（供 `with(...)` 使用） |
| `template <fixed_string relation_name> relation_value_type<relation_name>& emplace_relation() & RUVIA_LIFETIMEBOUND` | 转发存储 `emplace_relation`（仅可变左值可调用） |
| `template <fixed_string relation_name> relation_value_type<relation_name>& ensure_relation_collection() & RUVIA_LIFETIMEBOUND` | 转发存储 `ensure_relation_collection`（仅可变左值可调用） |
| `template <fixed_string relation_name> relation_value_type<relation_name>& mutable_relation() & RUVIA_LIFETIMEBOUND` | 转发存储 `mutable_relation`（仅可变左值可调用） |
| `template <fixed_string relation_name> derived_type& set_relation_null() & noexcept RUVIA_LIFETIMEBOUND` | 转发存储 `set_relation_null`，返回 `*this`（仅可变左值可调用） |

**`template <typename derived_type, typename... columns> class db_projection_base : public entity_owner<derived_type, entity_value_storage<columns...>>`** —— SQL 投影的零开销 CRTP 宿主；成员只能是 `db_column`（`static_assert`）。唯一新增成员 `using db_projection_type = derived_type`（概念标记）；无表名、无关系、无 `column<>()`，其余成员继承自 [`entity_owner`](#api-entity-storage-h)。

<a id="api-db-entity-codec-h"></a>

### 5.2 `"ruvia/db_entity_codec.h"` —— 独立字段与行映射

源码：[../ruvia-db/include/ruvia/db_entity_codec.h](../ruvia-db/include/ruvia/db_entity_codec.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`。

#### 5.2.1 定位要点

- **不依赖 Repository**：把直接查询或流式查询得到的 `db_field` / `db_row` / `db_rows`（见 [`"ruvia/db_result.h"`](#api-db-executor-h)）映射为拥有型值、实体或投影。
- **保留结果或就地消费**：`decode_db_*` 拥有文本与数组元素，解码结果可脱离原 `db_rows` 存活；只需在回调中读取时，用 `db_rows::for_each_borrowed` 直接借用结果中的文本。
- **形状规则**：`decode_db_rows` 和 `for_each_borrowed` 都先校验结果列，再处理行。即使零行，映射类型声明的每一列也必须存在且唯一；允许乱序，忽略额外列。需要子集时声明 `RUVIA_DB_PROJECTION`。结果列名恰好按声明顺序排列时直接按位置映射。
- **错误**：缺列 `conversion_error::missing_column`；需要映射的列重名 `invalid_format`；非空列遇 `NULL` `unexpected_null`；数值越界 `out_of_range`；语法错误 `invalid_format`（见 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)）。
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
| `template <db_mapped_value value_type> value_type decode_db_field(const db_field& field)` | 解码单字段：标量、`std::string` / `ruvia::model_string`、一维数组；`value_type` 为 `std::optional<T>` 时 SQL `NULL` 得 `std::nullopt`，否则抛 `conversion_error(unexpected_null)`。SQL 空数组不是 `NULL` |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_type decode_db_row(const db_row& row)` | 映射一行为实体或投影；可空列 `NULL` 置 null 态，非空列 `NULL` 抛 `unexpected_null`；关系成员保持未加载，解码完成后自动调用 `clear_dirty()` 保持干净基态 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(const db_rows& rows)` | 批量映射，按结果集绑定一次列名。零行且列校验通过时返回空行集 |
| `template <typename entity_type> requires(db_entity<entity_type> \|\| db_projection<entity_type>) entity_rows<entity_type> decode_db_rows(db_rows&& rows)` | 右值便捷重载：直接转调 `decode_db_rows<entity_type>(std::as_const(rows))` 批量映射（接受临时 `db_rows` 右值；若对左值调用 `std::move(rows)` 传入，**不会移空或提前释放调用方左值 `db_rows`**） |

#### 5.2.4 同步借用投影

```cpp
#include "ruvia/db_entity_codec.h"
#include "ruvia/decimal_text.h"

RUVIA_DB_PROJECTION(user_csv,
    RUVIA_DB_COLUMN(id, std::int64_t),
    RUVIA_DB_COLUMN(uuid, std::string),
    RUVIA_DB_COLUMN(speed_limit, std::uint32_t),
    RUVIA_DB_COLUMN(device_limit, std::uint16_t, ruvia::db_column_options{.nullable_ = true}));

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
- **类型**：复用普通 `RUVIA_DB_PROJECTION`，`std::string` / `model_string` 列在视图中自动变为 `std::string_view`；标准整数、`bool`、`float`、`double`、`uuid`、`decimal`、日期、时间戳和 `RUVIA_ENUM` 保持原类型。数组和字节列不适用。文本只借用已有切片；原生数值、二进制 UUID 等没有 `raw_text()` 的字段不能借为 `std::string_view`（`invalid_format`），可在 SQL 中显式转成文本。标量沿用 `db_field::as<T>()` 的转换与范围检查。结果集本身仍是缓冲查询。
- **停止与错误**：非空列收到 `NULL`、类型不匹配或越界时抛 `conversion_error`，不对出错行调用回调；回调异常原样传播。两者都立即停止，之前写入的内容不回滚。需要独立结果时以同一个 `user_csv` 调用 `get_many<user_csv>()` 或 `decode_db_rows<user_csv>(rows)`，不要把 `db_projection_view<user_csv>` 传给拥有型入口。

<a id="api-db-repository-h"></a>

### 5.3 `"ruvia/db_relations.h"` / `"ruvia/db_repository.h"` —— 关联预加载、Repository 与读写 Builder

源码：[../ruvia-db/include/ruvia/db_relations.h](../ruvia-db/include/ruvia/db_relations.h)、[../ruvia-db/include/ruvia/db_repository.h](../ruvia-db/include/ruvia/db_repository.h)

编译门槛：`RUVIA_ENABLE_MARIADB` 或 `RUVIA_ENABLE_POSTGRESQL`；查询结果缓存（`db.with_cache(options).repository<E>()`）支持[进程内或自定义存储](#api-db-query-cache-store-h)，使用 Redis 后端需 `RUVIA_ENABLE_REDIS`，配置见 [`"ruvia/db_config.h"`](#api-db-config-h)。

#### 5.3.1 定位要点

- **分页**：`repo.page(page_number, page_size, options)` 以 1 起算，覆盖 `options` 的偏移和行数。页码或页大小为零、偏移乘法溢出均抛 `std::invalid_argument`。`db_page<E>` 含 `items_`、`total_`、`page_`、`page_size_`，可调用 `total_pages()`、`has_next()`、`has_prev()`。与 `find_and_count` 一样，返回的冷任务绑定执行器的 Worker 和能力作用域。

- **执行能力**：`db_repository<E, executor_type>` 与 `db_query_builder<E, executor_type>` 保留执行器类型，默认是 `db_executor`。`db.with_cache(...).repository<E>()` 绑定 `db_cached_executor`；事务和独占会话分别绑定 `db_transaction_operations`、`db_session_operations`。只有普通池化 Builder 提供 `stream()`。`E` 须由 `RUVIA_DB_ENTITY` 声明。
- **执行目标持有方式**：统一由非模板 [`db_statement_runner`](#api-db-executor-h) 保存执行句柄。事务仓储与 Builder 跟随事务移动，不延长租约；事务结束后发起命令抛 `std::logic_error`。子查询只组合 SQL，不继承来源 Builder 的缓存策略；写入仍按提交结果失效缓存。
- **冷任务**：所有执行入口返回 [`task<T>`](ruvia-core.md#api-task-h)。返回前编译主查询及计数查询、拥有参数并固定关系计划。Select-IN 子查询在取得上一级连接键后按批生成，不使用根查询的结果缓存。
- **软删除**：实体满足 `db_soft_deletable_entity<entity_type>`（有 `delete_date_` 列）时，`find*` / `count` / `exists` 与读 Builder 的执行入口自动追加 `delete_date IS NULL`，且 `left_join_and_select` / `inner_join_and_select` 关联目标若带 `delete_date_` 列也会在 `JOIN ... ON` 中自动追加 `<alias>.<delete_date> IS NULL`；`with_deleted_` / `with_deleted(db_soft_delete_filter::include_deleted)`（无论在 `*_join_and_select` 前后调用）统一关闭该过滤。读 Builder 作为子查询、`exists`、`join`、`combine`、`with(name, qb)` CTE 来源（含 `db_query_builder`、`db_write_query_builder`、`pg_query_builder`、`pg_write_query_builder`），或写 Builder（及 [`pg_write_query_builder`](#api-db-pg-h)）的 `update_from` / `delete_using` / `insert_from` 来源时同样带过滤；仅显式经 `query()` 借出的底层裸 AST 不带过滤。
- **编译期方言隔离**：`db_query_builder` 与 `db_write_query_builder` 仅暴露双后端可移植子句；PostgreSQL 专有子句（`from_function` / `join_function` / `distinct_on` / `update_from` / `delete_using` / `FULL JOIN` / `MATERIALIZED` CTE 等）通过轻量非拥有适配器 `pg_query_builder` / `pg_write_query_builder`（[`"ruvia/db_pg_repository.h"`](#api-db-pg-h)）提供。
- **脏追踪增量更新与显式冲突 Upsert**：解码出的实体自动 `clear_dirty()`；`repo.update(entity)` 按全部主键生成仅含已变脏可写非键列的增量 `UPDATE`（无脏列时直接短路返 `0` 不访问数据库），`update(predicate, changes)` 与 `update_builder().set(changes)` 同样只写入 `changes` 中变脏的可写列。`upsert(...)` 更新时显式选择列目标、PostgreSQL 约束或 MariaDB `db_any_unique_key`。仅 `db_do_nothing` 可省略目标。
- **两套关联预加载路线**：关联查询统一使用读 Builder。`with<"rel">()` / `with(Entity::relation<"a.b">())` / `with_relations(...)` 采用 **Select-IN 批预加载**（主查询无 JOIN 行膨胀，每级关联按连接键以最多 500 键分块 `IN` 批查并递归支持嵌套路径与 `with_deleted(...)`）；需要单条 SQL 关联过滤或单往返时仍可使用 `left_join_and_select` / `inner_join_and_select`（按主查询 JOIN 装配）。
- **生命周期盖章**：`update_builder()` 创建即写入 `update_date_ = now()` 与 `version_ = version_ + 1`；之后对同列 `set` 覆盖盖章。`update(entity)`（存在脏列时）、`update(predicate, ...)`、`soft_delete`、`restore` 沿用此规则；`upsert()` 与 `on_conflict()` 的 `DO UPDATE` 仅在至少更新一个其他列时盖章，`db_do_nothing` 不盖章；直接 `db_query` 不盖章。
- **写安全**：`UPDATE` / `DELETE` 必须有非空条件，否则执行或借出视图时抛 `std::invalid_argument`。
- **借用参数**：`db_find_options` 的 `borrowed_span` 字段及其元素文本均为借用，入口同步复制；独立保存 options 时数组与文本 owner 必须存活到入口返回。
- **Builder 只可移动构造**：读写 Builder 不可拷贝、不可赋值；`query()` 只能在左值 Builder 上调用，借出的 `const db_query&` 是零拷贝视图，不延长 Builder 寿命。

#### 5.3.2 使用指引

```cpp
auto repo = ruvia::db(c).repository<employee>();

// 普通查询使用仓储快捷入口；关联预加载、分页与总数在同一个 Builder 上组合。
auto first = co_await repo.find_first({.where_ = employee::column<"id">() == 7});
auto [page, total] = co_await repo.query_builder()
    .with<"department">()
    .where(employee::column<"department_id">() == 1)
    .order_by(employee::column<"id">())
    .limit(20)
    .get_many_and_count();

// 写入：INSERT / 脏字段增量 UPDATE / 显式冲突目标 Upsert
employee e;
e.set<"department_id">(1).set<"name">("Ada").set<"tags">(std::vector<std::string>{});
auto saved = (co_await repo.insert_builder(e).returning(ruvia::db_selection::star()).get_first()).value(); // 解码后为干净态
saved.set<"name">("Ada L.");                                                                               // 仅 name 列变脏
co_await repo.update(saved);                                                                               // 仅 UPDATE name + 生命周期盖章
co_await repo.upsert(e, "id", {.skip_update_if_no_values_changed_ = true});

// 写 Builder + RETURNING 映射到投影
auto w = repo.update_builder();
w.set(employee::column<"name">().set("X"))
    .where(employee::column<"id">() == 7)
    .returning({{"id"}, employee::column<"name">().as("label")});
auto changed = co_await w.get_first<employee_summary>();
```

- **CTE 组合**：写 Builder 的 `query()` 可作为外层 `db_query::with()` 或读 Builder `with()` 的来源，消费者在返回前克隆输入；DTO 映射（`get_many<P>()` / `get_first<P>()`）要求显式投影且不能带关系预加载。
- **关系路径与互斥规则**：`with<>()` / `with(db_relation_reference...)` / `with_relations()` 与 `*_join_and_select` 均接受点分路径（`"department.employees"`）。Select-IN 批预加载不改写主查询 `FROM`/`JOIN` 与分页行数，可与显式 `select()` 共用（须包含关联键与主键列）；`*_join_and_select` 与显式 `select()` 互斥（抛 `std::invalid_argument`），且路径首段若同时是关系名又是根别名或已加载关系的别名时抛 `std::invalid_argument`，同一路径以不同别名、连接种类或附加条件重复加载被拒绝。两类关系预加载均与子查询、`query()`、`combine`、写入 CTE 互斥（抛 `std::invalid_argument`）。
- **关系解码错误**：映射列缺失 `missing_column`，投影名重复 `invalid_format`，根主键或复合主键部分为 `NULL` `unexpected_null`，to-one 返回多个目标或单实体查询返回多个根 `unexpected_row_count`。
- **部分与通配投影**：`select()` / `returning()` 按结果列名映射。只选部分列时，未选择的字段保持 unset；含 `db_selection::star(...)` 时，通配未返回的字段保持 unset，额外列留在 raw rows。映射类型中声明的具名项是必需列。`get_many` / `get_first` 即使零行也检查必需列缺失和映射列重名，校验通过才返回空行集 / `std::nullopt`。

#### 5.3.3 软删除枚举、概念与 `struct db_find_options final`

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

#### 5.3.4 `template <typename entity_type, typename executor_type = db_executor> class db_repository final`

通常从执行器或左值事务调用 `repository<E>()`。也可用 `explicit db_repository(const executor_type& executor) noexcept` 直接绑定 `db_executor`、`db_cached_executor` 或 `db_transaction_operations`，不接受擦除了执行器类型的 `db_statement_runner`。

**Builder 工厂**

| 声明 | 说明 |
| --- | --- |
| `db_query_builder<entity_type, executor_type> query_builder(std::string_view alias = {}) const` | 读 Builder，`SELECT` 全部实体列；空别名取去掉 schema 前缀的表名 |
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
| `task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const db_find_options& options = {}) const` | 当前页与忽略分页/排序/锁的总数 |
| `task<db_page<entity_type>> page(std::uint64_t page_number, std::uint64_t page_size, db_find_options options = {}) const` | 用指定页码和页大小查询实体并统计总数，见 5.3.1 |
| `task<std::uint64_t> count(const db_find_options& options = {}) const` | 计数 |
| `task<bool> exists(const db_find_options& options = {}) const` | `SELECT EXISTS(...)` |

**写入**

| 声明 | 说明 |
| --- | --- |
| `task<db_exec_result> insert(const entity_type& entity) const` | `INSERT`：可写且已设置的列；unset 写 `DEFAULT`，null 写 `NULL` |
| `task<db_exec_result> insert(std::span<const entity_type> entities) const` | 多行 `INSERT`；列为任一实体设置过的可写列并集，缺失字段补 `DEFAULT` |
| `task<db_exec_result> upsert(const entity_type& entity, borrowed_text conflict_target, db_conflict_update update = {}) const` | 单列目标，第三个参数只接受更新内容，不能重复指定目标。默认更新已插入且不在目标中的非主键、非自增可写列。另有 `std::span<const entity_type>` 批量重载 |
| `task<db_exec_result> upsert(const entity_type& entity, argument_list<borrowed_text> conflict_target, db_conflict_update update = {}) const` | 多列目标，列名和列表均不得为空。另有 `std::span<const entity_type>` 批量重载 |
| `task<db_exec_result> upsert(const entity_type& entity, const db_conflict_options& options) const` | 显式选择 `db_do_update`、`db_do_nothing` 或 `db_any_unique_key`。MariaDB 也接受无谓词、无更新条件的列目标，列用于推导更新范围，实际仍按任一唯一键匹配。另有 `std::span<const entity_type>` 批量重载。**批量 `upsert` 置值一致性校验**：全部 3 个批量重载在执行更新且 `update_columns_` 为空时，要求批次内所有实体在每个未被 `update_set_` 覆盖的自动更新列上的 `is_set` 状态一致，否则同步抛 `std::invalid_argument`（防止部分未置值行将既有列覆写为 `DEFAULT`/`NULL`） |
| `task<db_exec_result> update(const entity_type& entity) const` | 按全部主键（及实体声明的所有 `version_ = true` 乐观锁版本列，`WHERE ... AND <version> = $...`）执行脏字段增量 `UPDATE`（仅更新已变脏的可写非键非版本列并应用生命周期盖章 `version = version + 1`）；实体无主键、任一主键或 `version_` 列未设置／为 `null` 时抛 `std::invalid_argument`；无任何变脏的可写非键列时直接短路返回 `0` 影响行而不访问数据库（版本失配时返回 `affected_rows() == 0`） |
| `task<db_exec_result> update(const db_predicate& predicate, const entity_type& changes) const` | 按条件写入 `changes` 中已变脏的可写列（经 `update_builder().set(changes)`）；无脏列且实体无盖章列抛 `std::invalid_argument` |
| `task<db_exec_result> update(const db_predicate& predicate, argument_list<db_assignment> changes) const` | 按条件执行赋值列表；空列表抛 `std::invalid_argument` |
| `task<db_exec_result> delete_by(const db_predicate& predicate) const` | 硬删除；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> remove(const entity_type& entity) const` | 按全部主键硬删除；主键未设置或为 null，或实体无主键时抛 `std::invalid_argument` |
| `task<db_exec_result> soft_delete(const db_predicate& predicate) const requires db_soft_deletable_entity<entity_type>` | `SET delete_date = now()`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> restore(const db_predicate& predicate) const requires db_soft_deletable_entity<entity_type>` | `SET delete_date = NULL`；空条件抛 `std::invalid_argument` |
| `task<db_exec_result> truncate() const` | 按驱动执行显式 `TRUNCATE TABLE` 清空表 |

`db_conflict_options`、`db_assignment` 见 [`"ruvia/db_query.h"`](#api-db-query-h)；`db_exec_result` 见 [`"ruvia/db_result.h"`](#api-db-executor-h)。

#### 5.3.5 `template <typename entity_type, typename executor_type = db_executor> class db_query_builder final`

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
| `template <fixed_string... paths> db_query_builder& with(db_relation_reference<entity_type, paths>...)` | 接受 `Entity::relation<"a.b">()` 关系引用的 Select-IN 批预加载重载 |
| `db_query_builder& with_relations(argument_list<std::string_view> paths)` | 按运行期路径列表登记 Select-IN 批预加载。整批成功后生效；路径无效抛 `std::invalid_argument`，保留原有计划，不登记有效前缀。 |

**CTE 与组合**

| 声明 | 说明 |
| --- | --- |
| `template <typename source_type> requires { source.query() } -> const db_query& db_query_builder& with(std::string_view name, const source_type& source, const db_cte_options& options = {})` | 以任意有 `query()` 的源（读/写 Builder 或 `pg_query`）定义 CTE |
| `db_query_builder& with(std::string_view name, const db_query& source_value, const db_cte_options& options = {})` | 以 `db_query` 定义 CTE；含写入时禁止关系预加载 |
| `db_query_builder& with(std::string_view name, const db_values_builder& values)` | `VALUES` CTE（带列名；`[NOT] MATERIALIZED` 见 [`pg_query_builder::with`](#api-db-pg-h)） |
| `template <typename source, typename source_executor> db_query_builder& combine(db_set_operation operation, const db_query_builder<source, source_executor>& source_value)` | `UNION` / `UNION ALL` / `INTERSECT` / `EXCEPT`（两侧均不可预加载）；分组与排序规则见 [4.3.1](#api-db-query-h) |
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

#### 5.3.6 `template <typename entity_type> class db_write_query_builder final`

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

## 6. Redis、RediSearch ORM 与 Redis Session

本章覆盖 Redis 客户端（配置叶子头、纯同步值与命令选项叶子头、连接池、类型化命令表、pipeline/事务、阻塞读、Streams、独立客户端与宿主绑定）、Pub/Sub 独占订阅会话、纯同步 RediSearch HASH 实体与谓词叶子头、RediSearch 索引与仓储 ORM，以及 Redis Session 存储中间件。全部 7 个头（`"ruvia/redis_executor.h"`、`"ruvia/redis_value.h"`、`"ruvia/redis_subscription.h"`、`"ruvia/redis_entity.h"`、`"ruvia/redis_repository.h"`、`"ruvia/redis_config.h"`、`"ruvia/redis_session.h"`）均仅在 `RUVIA_ENABLE_REDIS` 下安装；`ruvia::db` 以 `PUBLIC` 方式传播该宏。
注册入口为 `host.install(ruvia::use_redis(...))`（见 [6.1.8](#api-redis-executor-h)），请求/Worker 内取句柄为 [`ruvia::redis(host)`](#api-redis-executor-h)，独立客户端借给 `router` / `test_app` 为 `target.install(ruvia::bind_redis(alias, client))`（见 [6.1.8](#api-redis-executor-h)），Redis 会话后端见 [`"ruvia/redis_session.h"`](#api-redis-session-h)（通用会话契约见 [`"ruvia/session.h"`](ruvia-web.md#api-session-h)）；共享的 `backend_error_code`、`conversion_error`、`order_direction`、`query_row_count`、`entity_rows` 定义于 [`"ruvia/entity_storage.h"`](#api-entity-storage-h)。

<a id="api-redis-executor-h"></a>

### 6.1 `"ruvia/redis_executor.h"` —— Redis 客户端、命令表、批处理与宿主绑定

源码：[../ruvia-db/include/ruvia/redis_executor.h](../ruvia-db/include/ruvia/redis_executor.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（整头受 `#ifdef RUVIA_ENABLE_REDIS` 保护，公开包含 [`"ruvia/redis_config.h"`](#api-redis-config-h) 与 [`"ruvia/redis_value.h"`](#api-redis-value-h)；仅前向声明 `redis_subscription`，非 Pub/Sub 调用方无需解析 [`"ruvia/redis_subscription.h"`](#api-redis-subscription-h)）。
示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 6.1.1 定位要点

- **两层连接池与共享自动流水线**：每个 worker 每个别名维护 `pool_size_per_worker_` 条常规连接（同 Worker 并发普通命令在符合条件时经有界自动流水线共享池化连接、FIFO 派发回复并静默吸收中间取消成员的孤儿回复；显式 `pipeline()`、`multi()` `MULTI/EXEC` 批次与 `in_watched_transaction()` 乐观锁事务各自独占一条常规池连接租约）与 `blocking_pool_size_per_worker_` 条按需建连的阻塞连接；阻塞命令只走阻塞池，不占用常规连接。
- **唯一命令表**：类型化命令只声明于 `redis_command_set<surface_type>`；`redis_executor` 与 `redis_watch_session` 继承后逐条 `co_await` 并解码，`redis_pipeline` / `redis_transaction` 与 `redis_watch_queue` 继承后入队并返回自身。
- **执行器专有**：`command<T>`（原始命令与无中间树直通流式解码，另亦提供于 `redis_watch_session`）、`in_watched_transaction`、`blpop`、`brpop`、`xread`、`xread_group`、`pipeline`、`multi`、`subscription`、`repository`、`with_options`、`worker` 只在 `redis_executor` 上；阻塞读与订阅不进入批处理。
- **参数所有权**：每个命令入口在返回前把全部参数编码进操作或批处理自有存储；`std::string_view` / span 只需活过调用本身。
- **发送存储**：单条预编码命令（含订阅命令）直接移交连接写缓冲；写出完成后按水位回收。
- **结果自有**：类型化结果使用标准字符串与容器，独立于句柄、客户端与回复缓冲；唯一例外是 `redis_pubsub_event` 的文本，借用订阅的当前回复。
- **能力作用域**：`redis_executor`、`redis_pipeline`、`redis_transaction`、`redis_watch_session`、`redis_subscription`、`redis_repository` 都是绑定 worker 与专属操作作用域的能力；作用域结束后再使用（含对逃逸冷任务 `co_await`）确定性抛 `std::logic_error`。
- **常量性与值类别约束**：执行器的全部池化命令、原始命令、阻塞命令与工厂均可经 `const` 句柄调用；`redis_pipeline` / `redis_transaction`、`redis_watch_session` 与 `redis_watch_queue` 的命令入口为可变成员（`const` 实例不可调用），且不可移动的 `redis_watch_session` 与 `redis_watch_queue` 仅提供可变左值 `& RUVIA_LIFETIMEBOUND` 命令重载（不支持右值调用）。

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
app.install(ruvia::use_redis(ruvia::redis_registration_config{.config_ = config}));                    // 别名 "default"
app.install(ruvia::use_redis(ruvia::redis_registration_config{.alias_ = "cache", .config_ = config})); // 命名别名

// 处理函数内：
auto value = co_await ruvia::redis(c).get("user:42");                 // std::optional<std::string>
auto hits = co_await ruvia::redis(c, "cache").incr("hits");           // std::int64_t
co_await ruvia::redis(c).with_options({.timeout_ = std::chrono::seconds(2)}).ping();
```

- **取句柄**：`ruvia::redis(host)` / `ruvia::redis(host, alias)` 接受任意 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 宿主（`context`、`upgraded_context`、`request_stream`、`web_worker_context`、`worker_capability_runtime`）；别名未注册抛 `redis_error(not_configured)`。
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

- **建连预算**：`connect(options)` 在调用处拥有选项，返回 lazy、单次启动、worker 亲和的任务；相对预算从被等待时开始，覆盖全部常规连接的 DNS、凭据／默认 CA 准备、TCP/TLS、`AUTH`、`HELLO`（若配置 `protocol_version_`）与 `SELECT`；配置超时仍生效。构造／注册不读取凭据；成功后复用不可变 TLS 快照，已启动准备须 join 后才返回超时／取消，详见 [11.1](ruvia-web.md#api-client-transport-config-h)。
- **就绪前置**：`executor()` 须在绑定事件循环上、`connect()` 完成后调用，否则抛 `std::logic_error`。
- **默认取消**：`executor()` 返回的句柄不带操作选项，但以客户端生命周期令牌作为默认取消，因此无限阻塞与订阅无需额外令牌；`with_options()` 提供的令牌会替换它，客户端关闭仍独立取消全部池与订阅。
- **停止与回收**：`request_stop()` 立即、非阻塞、线程安全，socket I/O 只在绑定循环上执行；在绑定循环上 `co_await shutdown()` 取消并等待全部已启动操作与能力作用域退休。
- **结果寿命**：命令结果可跨客户端退休与销毁保存；`redis_pubsub_event` 文本除外。
- **借给路由与测试**：`target.install(ruvia::bind_redis(alias, client))`（见 [6.1.8](#api-redis-executor-h)）把同 worker 的独立客户端按别名借给独立 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h)；客户端须活过并晚于宿主关闭。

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

#### 6.1.3 依赖叶子头与执行器概念

- 连接配置 `redis_config` 定义于叶子头 [`"ruvia/redis_config.h"`](#api-redis-config-h)（本头包含之），完整字段与校验规则见 [6.6](#api-redis-config-h)。
- 命令选项、脚本、结果与回复值类型（`redis_block_wait`、`redis_set_*`、`redis_scan_*`、`redis_stream_*`、`redis_ttl`、`redis_key_value`、`redis_scored_value`、`redis_error`、`redis_value`、`redis_script`、`redis_compiled_command`、`redis_argument*`）定义于纯同步叶子头 [`"ruvia/redis_value.h"`](#api-redis-value-h)（本头包含之），完整接口见 [6.2](#api-redis-value-h)。
- Pub/Sub 会话 `redis_subscription` 与事件类型定义于 [`"ruvia/redis_subscription.h"`](#api-redis-subscription-h)（本头仅前向声明 `class redis_subscription;`，使用 `subscription()` 时显式包含该头），完整接口见 [6.3](#api-redis-subscription-h)。

**执行器概念与回调结果别名**：

| 概念 / 类型别名 | 约束定义与支持类型 |
| --- | --- |
| `template <typename t_type> concept redis_direct_unpackable` | `command<T>()` 直通流式解包目标约束，精确支持 6 大类拥有型目标：<br>1. `void`；<br>2. 拥有型标量：`bool`、非 `bool`/非字符整数、`float` / `double`、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`（显式排除 `redis_value`、`std::string_view`、`borrowed_text`）；<br>3. 二元组与带分值项：`std::pair<K, V>`（两侧为上述标量或 `std::optional<标量>`）、`redis_key_value`、`redis_scored_value`；<br>4. 连续数组 `std::vector<E>`：`E` 为上述标量、`std::optional<标量>` 或二元组/带分值项（如 `std::vector<std::string>`、`std::vector<std::optional<std::string>>`）；<br>5. 关联映射（支持 `.clear()` 与 `.emplace(k, v)`）：`key_type` 为拥有型标量、`mapped_type` 为标量或 `std::optional<标量>`；<br>6. 顶层 `std::optional<inner>`（`inner` 为上述任一非 `void` 类型） |
| `template <typename fn_type> concept redis_watched_callback`<br>`template <redis_watched_callback fn_type> using redis_watched_result_t` | `std::move_constructible<fn_type> && std::invocable<fn_type&, redis_watch_session&>` 且返回 `task<R>`；`redis_watched_result_t<fn_type>` 在 `R = void` 时为 `bool`，否则为 `std::optional<R>` |

#### 6.1.4 类型化命令表 `redis_command_set<surface_type>`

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
| `reply<redis_set_result> set(std::string_view key, std::string_view value, redis_set_options options = {})` | `SET`，选项见 [6.2.1](#api-redis-value-h) |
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

#### 6.1.5 批处理 `redis_pipeline` / `redis_transaction` 与乐观锁事务 `redis_watch_session`

批处理仅以公开类型别名 `redis_pipeline` 与 `redis_transaction` 暴露（底层共享模板与模式枚举位于 `ruvia::detail` 私有命名空间）；两者分别由 `redis_executor::pipeline()` / `multi()` 创建，继承创建句柄的 `operation_options` 与请求取消，类型化命令见 6.1.4。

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
| `task<std::vector<redis_value>> exec() &&` | 同步消费 batch 后返回 lazy 任务；按入队顺序返回原始回复；错误语义见 6.1.2 |
| `template <typename... results_type> task<std::tuple<redis_batch_slot_t<results_type>...>> exec_as() &&` | 同步校验命令条数与各槽位静态类型键（`redis_batch_slot_t<T>` 将 `void` 映射为 `std::monostate`，`redis_value` 保留任意槽位未解码），执行后按入队顺序以零闭包分配函数指针逐槽解码返回 `std::tuple`；条数或类型不匹配立即抛 `std::invalid_argument` 且保留原 batch |
| `template <typename result_type> task<std::vector<redis_batch_slot_t<result_type>>> exec_each() &&` | 同构批次类型化执行与解码（`void` 命令产出 `std::vector<std::monostate>`）；槽位类型不匹配抛 `std::invalid_argument` 且保留原 batch |

- **消费后不可用**：`exec()` / `exec_as()` / `exec_each()` 成功消费之后（或能力过期后）再追加命令或再次执行抛 `std::logic_error`。

**`class redis_watch_queue final : public redis_command_set<redis_watch_queue>`** —— 乐观锁事务的 `MULTI ... EXEC` 写命令队列（由 `redis_watch_session::queue()` 借出；不可拷贝、不可移动；仅提供可变左值 `&` 命令重载；事务作用域结束后失效，再入队抛 `std::logic_error`）。

| 声明 | 说明 |
| --- | --- |
| `redis_watch_queue& command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND` | 追加原始命令到 `MULTI ... EXEC` 队列；阻塞、连接状态或屏障命令抛 `std::invalid_argument`（`initializer_list` 左值重载 `= delete`） |
| `template <typename... args_type> requires redis_argument_pack<args_type...> redis_watch_queue& command(args_type&&... args) & RUVIA_LIFETIMEBOUND` | 可变参数追加原始命令 |
| `bool empty() const noexcept` / `std::size_t size() const noexcept` | 查询已排队写入命令数 |

**`class redis_watch_session final : public redis_command_set<redis_watch_session>`** —— 传给 `redis_executor::in_watched_transaction()` 回调的连接亲和乐观锁事务句柄（不可拷贝、不可移动；仅提供可变左值 `&` 命令重载；回调退出后失效）。直接在其上调用的类型化命令（6.1.4）与 `command<T>()` 在 `WATCH` 绑定的独占连接上立即执行并绑定会话专属 `capability_scope`（同事务并发发起多条在途命令或回调退出后等待逃逸冷任务均抛 `std::logic_error`）；经 `queue()` 排队的命令在回调正常返回后原子执行于 `MULTI ... EXEC`。

| 声明 | 说明 |
| --- | --- |
| `redis_watch_queue& queue() & noexcept RUVIA_LIFETIMEBOUND` | 获取待在 `MULTI ... EXEC` 中提交的写命令队列 |
| `template <typename result_type = redis_value> requires(std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) task<result_type> command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND` | 在 `WATCH` 绑定的独占连接上立即执行原始命令（支持直通流式解码；`initializer_list` 左值重载 `= delete`） |
| `template <typename result_type = redis_value, typename... args_type> requires((std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>) task<result_type> command(args_type&&... args) & RUVIA_LIFETIMEBOUND` | 可变参数形式（同样约束 `redis_direct_unpackable`） |

#### 6.1.6 执行器 `redis_executor`

`class redis_executor final : public redis_command_set<redis_executor>` —— 请求或独立客户端作用域内对 Redis 连接池的视图（类比 sqlx 的 Executor）；类型化命令见 6.1.4。

| 声明 | 说明 |
| --- | --- |
| `redis_executor(const redis_executor& other) noexcept` | 拷贝出同作用域的新句柄（登记新能力）；未声明移动构造，移动即拷贝 |
| `redis_executor& operator=(const redis_executor&) = delete` | 不可赋值 |
| `redis_executor with_options(operation_options options) const` | 派生句柄：其策略作用于每条类型化命令并被 `pipeline()` / `multi()` / `in_watched_transaction()` / `subscription()` 继承；空令牌继承，提供的令牌替换用户取消；超时只能收紧；不能替换请求取消 |
| `const worker_ref& worker() const& RUVIA_LIFETIMEBOUND` | 借用所属 worker（[`worker_ref`](ruvia-core.md#api-worker-ref-h)）；能力过期后抛 `std::logic_error` |
| `const worker_ref& worker() const&& = delete` | 禁止从临时句柄借用 |
| `template <typename result_type = redis_value> requires(std::same_as<result_type, redis_value> \|\| redis_direct_unpackable<result_type>) task<result_type> command(std::span<const std::string_view> args) const` | 原始池化命令；拒绝规则见 6.1.2，阻塞命令自动走阻塞池；`result_type != redis_value` 时直通流式解包（不构造中间 `redis_value` 树，错误回复抛 `redis_error(command_failed)`，形状不符抛 `redis_error(protocol_error)`，标量文本语法非法或数值越界抛 `conversion_error`） |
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
| `template <typename entity_type> redis_repository<entity_type> repository(const redis_search_mapping& mapping RUVIA_LIFETIMEBOUND) const` | 借用 `mapping` 的 ORM repository（见 [6.5](#api-redis-repository-h)）；mapping 须活过 repository；为其他实体创建的 mapping 抛 `std::invalid_argument` |
| `template <typename entity_type> redis_repository<entity_type> repository(redis_search_mapping&& mapping) const = delete` / `repository(const redis_search_mapping&& mapping) const = delete` | 拒绝临时 mapping，防止悬空借用 |
| `template <typename entity_type> redis_repository<entity_type> repository() const` | 使用实体的无索引共享默认映射，只适合按主键读写 |

#### 6.1.7 独立客户端 `redis_client`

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

#### 6.1.8 宿主安装器与自由函数（`redis_installer` / `borrowed_redis_installer` / `use_redis` / `clear_redis` / `bind_redis` / `redis`）

| 声明 | 说明 |
| --- | --- |
| `class redis_installer final` | `void operator()(worker_capability_catalog&) const` 可直接配置独立目录；`void operator()(application&) &&` / `void operator()(test_app&) &&` 仅右值可调用；`void operator&() const = delete` |
| `class borrowed_redis_installer final` | 公开借用安装器（仅右值 `operator()(router&) &&` / `operator()(test_app&) &&` 可调用，取地址 `operator&() const = delete`） |
| `redis_installer use_redis(redis_registration_config config) noexcept`<br>`redis_installer use_redis(redis_config config) noexcept`<br>`redis_installer clear_redis() noexcept` | 通过 `host.install(ruvia::use_redis(...))` 在独立能力目录、停机态 [`application`](ruvia-web.md#api-app-h) 或 [`test_app`](ruvia-web.md#api-test-app-h) 上注册 Worker 本地 Redis 连接池，经 `host.install(ruvia::clear_redis())` 清空已注册的全部 Redis 别名；注册别名由安装器借用至安装时，之后由宿主持有副本 |
| `borrowed_redis_installer bind_redis(borrowed_text alias, const redis_client& client RUVIA_LIFETIMEBOUND) noexcept` | 通过 `target.install(ruvia::bind_redis(alias, client))` 将同 Worker 的独立 `redis_client` 按别名借用给 [`router`](ruvia-web.md#api-router-h) 或 [`test_app`](ruvia-web.md#api-test-app-h)；安装器借用别名至安装时，宿主随后持有别名副本；`borrowed_text` 编译期拒绝右值临时 `std::string`，右值 `const redis_client&&` 重载 `= delete`；客户端须晚于宿主关闭 |
| `template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host)`<br>`template <typename host_type> redis_executor redis(const worker_services_access<host_type>& host, std::string_view alias)` | 从 [`worker_services_access`](ruvia-web.md#api-worker-services-h) 左值宿主 获取当前 Worker 本地 `redis_executor`（默认别名 `"default"`）；右值宿主重载 `= delete` |

<a id="api-redis-value-h"></a>

### 6.2 `"ruvia/redis_value.h"` —— Redis 同步值、命令选项、脚本与错误叶子头

源码：[../ruvia-db/include/ruvia/redis_value.h](../ruvia-db/include/ruvia/redis_value.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，不引入 `task.h`、`worker_ref.h`、`capability_scope.h`、`stop_token.h` 或 `redis_executor.h`；[`"ruvia/redis_executor.h"`](#api-redis-executor-h)、[`"ruvia/redis_subscription.h"`](#api-redis-subscription-h) 与 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 均公开包含本头）。

#### 6.2.1 命令选项与参数概念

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

#### 6.2.2 结果、回复、脚本与错误类型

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

**`class redis_script final`**：不可变的拥有型 Lua 源码，构造时一次计算 SHA-1；隐式复制共享同一不可变存储，冷操作各自持有脚本所有权。执行入口为 [6.1.6](#api-redis-executor-h) 的 `redis_executor::eval_script`。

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

### 6.3 `"ruvia/redis_subscription.h"` —— Redis Pub/Sub 独占订阅会话

源码：[../ruvia-db/include/ruvia/redis_subscription.h](../ruvia-db/include/ruvia/redis_subscription.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不反向依赖 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)；创建会话仍经 `redis_executor::subscription()`）。
示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 6.3.1 定位与使用指引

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

#### 6.3.2 Pub/Sub 事件类型与 `redis_subscription`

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

### 6.4 `"ruvia/redis_entity.h"` —— RediSearch HASH 实体、列、谓词与排序叶子头

源码：[../ruvia-db/include/ruvia/redis_entity.h](../ruvia-db/include/ruvia/redis_entity.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（纯同步叶子头，公开包含 [`"ruvia/entity_storage.h"`](#api-entity-storage-h) 与 [`"ruvia/redis_value.h"`](#api-redis-value-h)，不引入 `redis_executor.h`、`task.h`、`worker_ref.h` 或 `capability_scope.h`；实体头仅需包含本头，仓储与索引操作再包含 [`"ruvia/redis_repository.h"`](#api-redis-repository-h)）。
示例：[../examples/redis_orm.cpp](../examples/redis_orm.cpp)。

#### 6.4.1 实体宿主与宏

**`RUVIA_REDIS_COLUMN(name, value_type, ...)`** —— 展开为 `::ruvia::redis_column<::ruvia::fixed_string{#name}, value_type [, options]>`；`name` 为不加引号的标识符（字符串化为列名），可选第三参数是 `redis_column_options` 常量表达式。

**`template <typename derived_type, fixed_string prefix, typename... columns> class redis_entity_base : public entity_owner<derived_type, entity_value_storage<columns...>>`** —— Redis 实体的零开销 CRTP 宿主；`struct name final : redis_entity_base<name, "prefix", columns...> {};` 即满足 `redis_entity`，可直接用于 `redis_search_mapping::create` 与 `redis_repository`。值与脏位接口（`get` / `take` / `set` / `set_null` / `reset` / `is_set` / `is_loaded` / `is_null` / `has_value` / `is_dirty` / `is_column_dirty` / `mark_dirty` / `clear_dirty`）、`clone()`、`column_index` / `column_name` 与 `columns_type` 继承自 [`entity_owner`](#api-entity-storage-h)；`set` 检查整数范围与有限浮点溢出，整数列不隐式接受浮点，失败时保留原值、状态与脏位。

| 成员 | 说明 |
| --- | --- |
| `using redis_entity_type = derived_type` | Redis 实体标识（`redis_entity` 概念检查用） |
| `static constexpr std::string_view key_prefix() noexcept` | `prefix` 原文 |
| `template <fixed_string field_name> static constexpr redis_field_reference<derived_type, field_name> column() noexcept` | 类型安全字段引用，用于谓词与排序 |

**`RUVIA_REDIS_ENTITY(name, key_prefix, ...)`** —— 展开为 `struct name final : ::ruvia::redis_entity_base<name, ::ruvia::fixed_string{key_prefix}, __VA_ARGS__> {}`（不含末尾分号），`key_prefix` 为字符串字面量，可变参数为一个或多个 `RUVIA_REDIS_COLUMN(...)`。

- **组合约束**（编译期）：每个列参数必须是 `redis_column` 描述符；恰好一个主键列；列名唯一；列类型须为 Redis 标量。
- **运行期约束**（`redis_search_mapping::create` 时）：前缀非空且不含 NUL；列名不得以 `__ruvia_` 开头。
- **放置位置与分号**：在命名空间作用域使用，调用处统一写尾随 `;`（与 `RUVIA_DB_ENTITY` / `RUVIA_MODEL` 一致，零 `-Wextra-semi` 警告）。
- **所有权**：实体禁止拷贝（`= delete`），提供移动构造、移动赋值与 `clone() const`；行集合为 [`entity_rows<Entity>`](#api-entity-storage-h)。

**公开概念（`redis_entity` / `redis_predicate_argument`）**：

| 概念 | 约束定义与语义 |
| --- | --- |
| `template <typename entity> concept redis_entity` | 具备 `columns_type`、`redis_entity_type`（等于自身无 cvref 类型）及可转 `std::string_view` 的 `entity::key_prefix()`，且 `columns_type` 全为 `redis_column`；即 `redis_entity_base` 派生宿主（含 `RUVIA_REDIS_ENTITY`） |
| `template <typename value_type> concept redis_predicate_argument` | 能构造 Redis 谓词字面量的类型：`std::nullptr_t`、`std::string_view`、`const char*`（空指针抛 `std::invalid_argument`）、`std::string`、`ruvia::model_string`、`ruvia::model_bytes`、`byte_view`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符整数与浮点 |


#### 6.4.2 列描述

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

- **允许的值类型**（`static_assert`）：`std::string`、[`ruvia::model_string`](ruvia-web.md#api-model-scalars-h)、`ruvia::model_bytes`、`uuid`、`decimal`、`civil_date`、`utc_seconds` / `utc_milliseconds` / `utc_microseconds`、`RUVIA_ENUM`、`bool`、非字符类整数、`float`、`double`。
- **主键约束**（`static_assert`）：主键列须为字符串、`uuid`、`RUVIA_ENUM` 或整数且不可空。
- **线上编码**：`bool` 存 `"1"` / `"0"`；整数为十进制；浮点以 `max_digits10` 有效位通用格式编码，非有限值抛 `std::invalid_argument`；`uuid` / `decimal` / 日期时间戳 / `RUVIA_ENUM` 以规范文本编码，`ruvia::model_bytes` 原样存储二进制安全字节。

#### 6.4.3 谓词与排序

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

**`template <typename entity_type, fixed_string name> class redis_field_reference final`** —— 由 `Entity::column<"name">()` 取得；`entity_type` 须为 `redis_entity` 实体、`name` 须为其列（`static_assert`）。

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

### 6.5 `"ruvia/redis_repository.h"` —— RediSearch 映射、索引与 `redis_repository<T>`

源码：[../ruvia-db/include/ruvia/redis_repository.h](../ruvia-db/include/ruvia/redis_repository.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/redis_entity.h"`](#api-redis-entity-h) 与 [`"ruvia/redis_executor.h"`](#api-redis-executor-h)）。
示例：[../examples/redis_orm.cpp](../examples/redis_orm.cpp)。

#### 6.5.1 定位要点

- `repository.key_prefix()` 返回映射前缀的借用视图，仅可通过左值调用；能力失效时抛 `std::logic_error`。它与实体类型的静态 `key_prefix()` 不同。

- **存储布局与零额外元数据字段**：HASH 键为 `<转义前缀>:<主键>`。前缀中每个 `:` 编为 `%3A`，每个 `%` 编为 `%25`，只在末尾附加一个分隔符 `:`；主键字节原样保留。各实体的 HASH 命名空间互不包含，按主键操作与 RediSearch 的 `PREFIX` 使用同一前缀；不额外写入实体类型或列存在性标记字段（空值查询由 RediSearch `INDEXMISSING` + `ismissing(@...)` 与 NUMERIC `-@col:[-inf +inf]` 原生支持）。索引名为 `<原始前缀>:idx`。
- **TAG 精确匹配与独立排序别名**：HASH 始终保留原始列值供读取与 `RETURN <col>` 投影返回原字节。由于 RediSearch 对 TAG token 存在 4096 字节截断、按逗号拆分、裁剪空白与 NUL 截断限制，ORM 写入（含无索引映射）为可建 TAG 索引的列原子维护 2000 字节分块十六进制影子字段 `__ruvia_tag_<列名>`（首块 `x<hex>[z]`、后续块 `p<pos>x<hex>[z]`，逗号分隔；空串编码为 `x`；null 则删除影子字段；实体列名禁止以 `__ruvia_` 开头）。当 TAG 索引配置 `sortable_ = true` 时，`FT.CREATE` 另声明 `<列名> AS __ruvia_sort_<列名> TAG SORTABLE NOINDEX`，`SORTBY` 使用 `__ruvia_sort_<列名>`，从而保证 `RETURN <列名>` 始终返回未规范化的原始字节。外部直接对 HASH 执行 `HSET` / `HDEL` 不会维护影子字段，单独 `create_index()` 也不会补写影子字段；请统一经 repository 的写入方法更新实体。
- **前缀单一来源**：前缀只来自实体宿主（`redis_entity_base` / `RUVIA_REDIS_ENTITY`）；`redis_repository_config` 只描述索引列。
- **映射复用**：启动期以 `redis_search_mapping::create<Entity>(config)` 构建一次并长期持有，请求内 `ruvia::redis(c).repository<Entity>(mapping)` 借用；不需要连接即可编译查询。
- **显式建索引**：获取 repository 从不建索引；`create_index()` 须显式调用（通常启动时一次），已存在时由 Redis 报错。
- **脚本写入**：`insert` / `upsert` / `update` / 删除由原子 Lua 脚本执行，先发 `EVALSHA`，收到 `NOSCRIPT` 后在同一操作超时与取消边界内以 `EVAL` 正文重试；脚本先校验后写入。
- **分页**：FT.SEARCH 总是分页；`find()` / `find_and_count()` 未设 `limit_` 时返回 `offset_` 之后 `redis_find_default_limit`（100）条。见 [FT.SEARCH](https://redis.io/docs/latest/commands/ft.search/)。
- **数值精度**：RediSearch NUMERIC 字段是 double；谓词字面量与写入 NUMERIC 索引列的值必须有限且绝对值不超过 2^53−1（`9007199254740991`），否则抛 `std::invalid_argument`。写入和查询都先将 `float` 精确提升为 `double`，不窄化 `double`。

#### 6.5.2 使用指引

```cpp
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_repository.h"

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
            {.column_ = "bio", .kind_ = ruvia::redis_index_kind::text},
        },
    });
    return mapping;
}

auto repo = ruvia::redis(c).repository<cached_user>(cached_user_mapping());
co_await repo.create_index();                                   // 启动时一次

cached_user user;
user.set<"id">("42").set<"role">("admin").set<"score">(90).set_null<"bio">();
co_await repo.insert(user, {.ttl_ = std::chrono::minutes(10)});

// 过滤、TEXT 全文谓词与列投影（FT.SEARCH RETURN）
const std::array<ruvia::borrowed_text, 2> projection{"id", "role"};
auto rows = co_await repo.find({
    .select_ = projection,
    .where_ = (cached_user::column<"role">() == "admin")
        && (cached_user::column<"score">() >= 80)
        && cached_user::column<"bio">().starts_with("eng"),
    .order_ = cached_user::column<"score">().desc(),
    .limit_ = 20,
});

// 按主键直读（HGETALL）与按列投影直读（HMGET）
auto one = co_await repo.find_by_id("42");
auto brief = co_await repo.find_by_id("42", {"role", "score"});

// 脏追踪增量更新：解码后实体为干净态，仅改动的列进入写脚本
if (one) {
    one->set<"score">(95);
    co_await repo.update(*one);
}
```

- **主键直达与列投影**：`find_by_id(id)` 直接走 `HGETALL`，`find_by_id(id, select_fields)` 与带 `select_` 的主键直达 `find_first` 走 `HMGET`（内部自动补取主键校验归属，未选中列保持 unset）；带 `select_` 的 `find` / `find_and_count` 生成 `FT.SEARCH ... RETURN <n> <fields...>`。`find_first` / `exists` 在无 `order_` / `offset_` / `limit_` 且 `where_` 恰为 `主键 == 字面量` 时同样不经索引直达。`update_by_id`、`delete_by_id`、`expire_by_id`、`ttl_by_id`、`find_by_id` 直接接收满足 `redis_primary_key_id` 的主键值（主键列支持 `std::string`、`ruvia::model_string`、`uuid`、`RUVIA_ENUM` 与有符号/无符号原生整数）：**字符串主键 ID 二进制安全，允许包含内嵌 NUL 字节**，仅拒绝空字符串 `""` 或空指针 `const char* == nullptr`（抛 `std::invalid_argument`，注意实体前缀 `key_prefix` 仍禁止含 NUL）；**整数主键 ID 按 `!std::in_range<pk_value_type>(id)` 在 `pk_value_type` 全范围（上下界）校验**，任何越界整数均同步抛 `std::invalid_argument`。
- **默认映射**：`repository<Entity>()` 使用无索引的共享映射，只适合按主键读写；在其上查询未索引列抛 `std::invalid_argument`，`create_index()` 抛 `std::invalid_argument`。
- **离线编译**：`mapping.compile_find(options)` / `compile_create_index()` / `compile_drop_index()` 产出 `redis_compiled_command`，可交 `redis_executor::command(std::move(command))` 执行，或用 `arguments()` / `take_arguments()` 交给其他驱动。

```cpp
auto command = cached_user_mapping().compile_find({.where_ = cached_user::column<"role">() == "admin"});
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

#### 6.5.3 查询、索引与写入配置及主键概念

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
| `kind_` | `redis_index_kind` | `redis_index_kind::tag` | 索引种类；须与列类型相容（见 6.5.2） |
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
| `ttl_` | `std::optional<timeout_duration>` | `{}` | 写入后 `PEXPIRE`（向上取整至毫秒）；须为正且不超过 2^53−1 毫秒，且不可与 `persist_` 同用，否则抛 `std::invalid_argument` |
| `persist_` | `bool` | `false` | 写入后 `PERSIST` 清除 TTL |

**`redis_write_result`**

| 声明 | 说明 |
| --- | --- |
| `explicit constexpr redis_write_result(std::uint64_t affected_entities) noexcept` | 构造 |
| `constexpr std::uint64_t affected_entities() const noexcept` | 受影响实体数（0 或 1，见 6.5.2 写入语义） |

#### 6.5.4 `redis_search_mapping`

已校验、拥有型的实体索引配置；不需要连接、worker、`context` 或 `application`。

| 声明 | 说明 |
| --- | --- |
| `template <typename entity_type> requires redis_entity<entity_type> static redis_search_mapping create(const redis_repository_config& config = {})` | 约束：`entity_type` 满足 `redis_entity`（`redis_entity_base` 派生宿主，含 `RUVIA_REDIS_ENTITY`）。校验前缀与索引列（未知列、重复列、非安全标识符、种类与列类型不符、列名以 `__ruvia_` 开头）并抛 `std::invalid_argument` |
| `redis_search_mapping(const redis_search_mapping& other)` | 拷贝构造（深拷贝） |
| `redis_search_mapping& operator=(const redis_search_mapping& other)` | 拷贝赋值（深拷贝） |
| `redis_search_mapping(redis_search_mapping&&) noexcept = default` | 移动；被移出的 mapping 再使用抛 `std::logic_error` |
| `redis_search_mapping& operator=(redis_search_mapping&& other) noexcept` | 移动赋值（交换内容） |
| `redis_compiled_command compile_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows) const` | 编译 `FT.SEARCH <prefix>:idx <query> LIMIT … [RETURN n fields…] [SORTBY col\|__ruvia_sort_<col> ASC\|DESC] DIALECT 2`；谓词/排序/投影误用抛 `std::invalid_argument` |
| `redis_compiled_command compile_create_index() const` | 编译 `FT.CREATE <prefix>:idx ON HASH PREFIX 1 <转义前缀>: SCHEMA …`，TAG 列在 `__ruvia_tag_<col>` 上建 `TAG CASESENSITIVE INDEXMISSING`（`sortable_ = true` 另追加 `<col> AS __ruvia_sort_<col> TAG SORTABLE NOINDEX`），TEXT 含 `INDEXMISSING`；没有索引列抛 `std::invalid_argument` |
| `redis_compiled_command compile_drop_index() const` | 编译 `FT.DROPINDEX <prefix>:idx`；只删除索引，从不删除文档 |

- **参数寿命**：编译结果独立拥有全部参数字节，不借用配置、谓词或 mapping。
- **Redis Search 兼容性**：`FT.CREATE` 可能把后一个 HASH 字段名当作前一列的选项（例如 Redis 8.10.3 中的 `sortable`）。需要建索引的实体列应避开 `SCHEMA` 字段选项名；`AS` 别名不能消除原始字段名的歧义。

#### 6.5.5 `redis_repository<entity_type>`

由 `redis_executor::repository<Entity>(mapping)` / `repository<Entity>()` 创建（见 [6.1.6](#api-redis-executor-h)）；`entity_type` 须满足 `redis_entity`（`static_assert`）。repository 绑定所属 worker 的操作作用域并借用 mapping；作用域结束后调用抛 `std::logic_error`。全部操作方法为 `const`，返回 lazy `task`，失败语义同 [6.1.2 错误模型](#api-redis-executor-h)。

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
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<std::optional<entity_type>> find_by_id(const id_type& id) const` | 按主键值 `HGETALL` 直读实体（无需索引，兼容 RESP2 数组与 RESP3 映射回复） |
| `template <typename id_type> requires redis_primary_key_id<id_type, pk_value_type> task<std::optional<entity_type>> find_by_id(const id_type& id, argument_list<std::string_view> select_fields) const` | 按主键值 `HMGET` 列投影直读实体（未选中列保持 unset，自动校验主键归属） |
| `task<entity_rows<entity_type>> find(const redis_find_options& options = {}) const` | 一页实体（`rows` 模式，支持 `select_` 列投影，兼容 RESP2 与 RESP3 搜索回复） |
| `task<std::optional<entity_type>> find_first(const redis_find_options& options = {}) const` | 首个匹配；主键直达时走 `HGETALL`（或带 `select_` 时走 `HMGET`），否则 `first` 模式 |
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

### 6.6 `"ruvia/redis_config.h"` —— Redis 连接池配置叶子头

源码：[../ruvia-db/include/ruvia/redis_config.h](../ruvia-db/include/ruvia/redis_config.h)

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
| `tls_` | [`client_tls_config`](ruvia-web.md#api-client-transport-config-h) | `{}` | TLS 必须验证服务端身份；显式明文用 `disabled`，`insecure_skip_verify` 在配置时抛 `std::invalid_argument` |
| `database_` | `std::uint32_t` | `0` | 逻辑库编号；非零时在 `AUTH` 与可选 `HELLO` 之后发送 `SELECT` |
| `pool_size_per_worker_` | `positive_size` | `4` | 每 worker 常规连接数（强类型保证 `>= 1`）；普通命令符合条件时通过有界自动流水线共享池连接，显式 `pipeline()`、`multi()` 与 `in_watched_transaction()` 各自独占一条池连接租约 |
| `blocking_pool_size_per_worker_` | `std::size_t` | `1` | 每 worker 阻塞池连接数（同别名下独立、懒建连；设为 `0` 时禁用阻塞池，阻塞命令返回 `backend_error_code::not_configured`） |
| `connect_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 一个截止期统一覆盖 DNS、凭据／默认 CA 准备、TCP/TLS 建立、`AUTH`、`HELLO` 与 `SELECT`；`std::nullopt` 关闭 |
| `command_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(5)` | 常规池上整条逻辑命令或整个 pipeline（写出与全部回复读取）的总期限，不按 I/O 等待重启；启动命令取两者较早者；阻塞池不继承；`std::nullopt` 关闭 |
| `acquire_timeout_` | `std::optional<timeout_duration>` | `std::chrono::seconds(1)` | 获取连接槽的期限；`std::nullopt` 关闭 |
| `max_reply_bytes_` | `std::optional<positive_size>` | `64 * 1024 * 1024` | 单个回复字节上限；`std::nullopt` 关闭；强类型保证配置值 `>= 1` |
| `max_array_depth_` | `positive_size` | `64` | 回复数组嵌套深度上限；强类型保证 `>= 1` |
| `tcp_` | [`client_tcp_config`](ruvia-web.md#api-client-transport-config-h) | `{.keep_alive_ = tcp_keep_alive_policy::system_default}` | TCP 选项 |
| `subscription_ping_interval_` | `std::optional<timeout_duration>` | `std::chrono::seconds(30)` | 订阅连接在 `read()` 等待期间的空闲探活间隔（语义见 [6.3.1 Pub/Sub](#api-redis-subscription-h)）；`std::nullopt` 关闭；配置值必须大于零 |
| `protocol_version_` | `std::optional<redis_protocol_version>` | `std::nullopt` | 可选建连阶段在 `AUTH` 之后、`SELECT` 之前经 `HELLO 2` / `HELLO 3` 协商 RESP 版本（严格校验属于 `{resp2, resp3}`）；未设置时不发送 `HELLO` |

- **校验时机**：构造 `redis_client` 或注册别名时校验；端口为零、池大小/字节上限/深度为零（`positive_size` 构造处拦截）、配置的超时/探活间隔非正或非法 `protocol_version_` 枚举值均抛 `std::invalid_argument`。
- **超时类型**：`timeout_duration` 见 [`"ruvia/timeout_duration.h"`](ruvia-core.md#api-timeout-duration-h)。

**`struct redis_registration_config final`**（传给 `host.install(ruvia::use_redis(config))`）

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `alias_` | `borrowed_text` | `"default"` | 连接池别名 |
| `config_` | `redis_config` | `{}` | 连接池配置 |

<a id="api-redis-session-h"></a>

### 6.7 `"ruvia/redis_session.h"` —— Redis Session 存储与中间件

源码：[../ruvia-db/include/ruvia/redis_session.h](../ruvia-db/include/ruvia/redis_session.h)
编译门槛：仅 `RUVIA_ENABLE_REDIS`（公开包含 [`"ruvia/session.h"`](ruvia-web.md#api-session-h)）。
示例：[../examples/redis_core.cpp](../examples/redis_core.cpp)。

#### 6.7.1 定位要点

- **职责分离**：[`"ruvia/session.h"`](ruvia-web.md#api-session-h) 不含任何 Redis 依赖，仅提供通用 `session_store`、`run_session` 与 `session_middleware`；本头提供开箱即用的 Redis 后端工厂 `make_redis_session_store` 与按需解析 Worker Redis 能力的 `redis_session_middleware`。
- **per-worker 绑定与不可变拷贝安全**：`redis_session_middleware` 无默认构造（强制显式传入含有效签名密钥的 `redis_session_config`），自身持不可变配置且支持拷贝构造、`const` `invoke`，内部通过 `run_session` 在每个请求上按需调用 `ruvia::redis(c, config.redis_alias_)` 解析当前 Worker 本地 Redis 连接池，适用于路由修饰器、`application::use<redis_session_middleware>(config)` / `use_at<redis_session_middleware>(scope, config)` 与 `router::use<redis_session_middleware>(config)`。

```cpp
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"

class session_controller final {
public:
    RUVIA_ROUTES_BEGIN(session_controller)
    RUVIA_GET("/session", read);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
        co_return c.text(ruvia::session(c).payload());
    }
};

// 启动前挂载（显式传入非空签名密钥）：
app.use_at<ruvia::redis_session_middleware>(
    {.prefix_ = "/session"},
    ruvia::redis_session_config{.session_ = {.secret_ = session_secret}});
```

#### 6.7.2 配置、工厂与中间件

**`struct redis_session_config final`**

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `redis_alias_` | `std::string` | `"default"` | Worker 本地 Redis 连接池别名 |
| `key_prefix_` | `std::string` | `"sess:"` | Redis 键前缀（不得为空） |
| `session_` | [`session_config`](ruvia-web.md#api-session-h) | `{}` | Cookie 名称、HMAC 签名密钥（必填）、TTL、安全属性、并发冲突策略等通用会话配置 |

**工厂函数与 `class redis_session_middleware final`**

| 声明 | 说明 |
| --- | --- |
| `std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix = "sess:")` | 创建借用所属 Worker `redis` 能力的内置 Redis `session_store`；`key_prefix` 为空抛 `std::invalid_argument`，`redis` 能力过期后调用存储方法抛 `std::logic_error` |
| `explicit redis_session_middleware(const redis_session_config& config)` | 唯一公开配置构造（无无参默认构造）；同步校验 `key_prefix_` 与 `session_`（空 `secret_` 等非法配置抛 `std::invalid_argument`） |
| `redis_session_middleware(const redis_session_middleware&) = default` | 可拷贝构造（配置字段全 `const`）；拷贝赋值与移动赋值均 `= delete` |
| `task<void> invoke(context& c, next& next) const` | 加载/提交服务端会话状态并继续中间件链 |

---

