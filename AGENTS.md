# AGENTS.md

默认使用中文沟通与编写文档，路径、命令、代码与标识符保留原文。
本文件仅定义全局**工程准则**、**设计规范**、**架构与 C++ 工程规范**、**C++20 特性与生命周期规范**及**运行时与协议契约**，不作记事本。`README.md` 面向使用者提供最短接入入口，`doc/` 维护公开 API 手册与构建接入详情，机械代码风格（缩进、Include 分组、错误返回值拼写与 `snake_case` 命名）统一遵守 `STYLE.md`。

---

## 1. 工程准则与模块演进

### 研发与决策准则

- **改动纪律**：修改前检查 `git status`，保留已有改动（无关改动导致失败时保留现场并如实报告），不擅自回退、覆盖或夹带无关修改。
- **自主决策**：上下文与现有契约可推导时直接执行，仅在存在实质性歧义或重大权衡时问一个必要问题。
- **优先级准则**：正确性与并发安全第一，其次长期可维护性，最后是经实测证明的性能。
- **少即是多（Less is More）**：能删则删、能简则简，至少两个真实调用方共享才提取抽象；严禁预设扩展点、单用法泛型/策略层、无状态包装或将同步/非事务操作伪装成异步/事务。
- **遵循标准与借鉴权威**：严格遵守现行 RFC（HTTP 参照 RFC 9110–9114，QUIC 参照 RFC 9000，TLS 1.3 参照 RFC 9846）及勘误，区分 MUST/SHOULD/MAY 与收发/代理义务（不把发送方限制当接收方拒绝规则、不以主观“更严格”代替标准），优先借鉴 Pingora 等权威项目成熟机制。
- **统一实现与纯粹契约**：同类能力、协议语义与状态机全局共用唯一入口与单一主链，服务端与客户端、跨层与多协议路径统一复用底层原语，严禁维护平行分叉；不为缩小 diff 塞入兼容开关，内部代码、协议、存储与缓存保持当前唯一契约，不引入无外部标准依据的内部版本号或代次后缀。
- **语义化命名与注释**：名称直接反映对象、职责与动作（禁用 `Manager`、`Helper`、`Processor`、`Util`、`Data`、`handle` 等泛称），注释仅解释意图、不变量、所有权边界与 RFC 条款。

### 模块组织与文件演进

- **文件职责**：源码、公开头、内部头、测试与示例按子模块和功能边界组织，一个文件承载一个内聚职责；四个 target（`ruvia-core` / `ruvia-http` / `ruvia-web` / 可选 `ruvia-db`）同一尺度，不设行数阈值，以高内聚、低耦合、依赖单向、改动局部为判断依据，巨型单文件与碎片化小文件同等违规。
- **名实相符与默认保持**：文件名覆盖其主职责即可，附属同域辅助、私有类型与少量配套声明不算越界；名实冲突时优先改名，其次才拆分。拆分须同时满足“命中拆分信号、拆后各文件可独立修改与验证、消除真实依赖传染或无关改动扩散”，任一不满足或存在争议时保持原状，优先改名或补注释说明范围。
- **拆分信号与下限**：仅当同时承载两个以上可独立演进的协议角色/状态机/依赖集合、被至少两个不同子模块复用且宿主因此把无关依赖传染给使用方、或常规改动必须跨越无关区域时，按客户端/服务端、策略/机制、编解码/驱动等稳定领域边界切分（仅被同一子模块使用或只是体量偏大均不构成信号）。拆出的文件须是完整的类型族、状态机或编解码单元；只含少量常量、单个辅助函数或几条声明的内容并入最近内聚宿主，头文件与实现文件不要求一一配对（一个头可由同子模块多个实现文件实现）。
- **合并规则与内部头下沉**：仅含同一状态机零散阶段、共享同一组私有不变量、总是共同修改且无法独立验证的文件必须合并，严禁为“一类一文件”“一函数一文件”或压低行数保留无意义壳文件；共享声明仅在至少两个实现文件真实复用时下沉至单一职责内部头。
- **公开契约演进与迁移闭环**：公开头是用户的入口契约，仅当使用方被迫引入大量无关依赖时才拆且优先拆出原头真实依赖的叶子头，未经允许不改变公开契约，迁移公开符号须经用户确认；公开 API 优先保持稳定，统一与重构须由真实使用困难、契约冲突或具体缺陷驱动，不为形式整齐破坏兼容性。拆分、合并或改名必须一次迁移全部符号、调用方、测试、文档与显式构建清单，删除旧文件、旧入口、转发层和重复实现，严禁以兼容垫片、编号后缀或并行新旧路径完成过渡。

---

## 2. 设计规范（宿主、多态与 API 契约）

### 宿主架构与组件扩展

- **分层下沉与全量公开可组合**：底层能力下沉至对应 target 且不反向绑定顶层宿主、注册机制或预设流程；底层原语与协议/运行时构件全部作为公开 API 暴露，允许下游与第三方库按需选用、替换和自由组合，不得仅因仓内调用方少或粒度偏细而收回私有；顶层框架在底层原语之上提供声明式便捷封装。
- **单例生产宿主与独立驱动并存**：生产宿主 `application` 固定为进程全局单例（`ruvia::app()`，严禁移除单例或改为公开多实例构造）并独占管理 Worker 群；独立宿主（`http_server`、`http_server_group`、`test_app`）运行于调用方事件循环，与 `application` 共用同一套 `server_config` 校验与请求分发契约。
- **零开销 CRTP 混入与零侵入安装器**：跨宿主（`application`、`test_app`、`router`）共享公开配置表面与静态多态固定采用零开销 CRTP（如 `dispatch_configuration<host_type>`，非模板成员下沉库内实现并显式实例化），严禁移除、替换为虚继承或退化为手工重复包装；可选能力（如 `ruvia-db` 的 `use_db` / `use_redis`）统一经 `.install(installer)` 与 `worker_capability_extension` 零侵入挂载至宿主。
- **声明式宏注册与静态初始化安全**：`final` 控制器固定经路由宏（`RUVIA_ROUTES_*` 等）自动静态注册封存，模型、枚举与存储实体固定支持声明式宏注册编译期 Schema（宏作为 `model_base`、`db_entity_base`、`db_projection_base`、`redis_entity_base` 等公开编译期描述符原语之上的薄语法层，共享唯一 Schema 与校验引擎），严禁废除宏机制或改为手工挂载；注册器不得依赖另一翻译单元的动态初始化已完成（见[非局部变量的动态初始化](https://timsong-cpp.github.io/cppwp/n4861/basic.start.dynamic)），路由优先级与冲突检测在启动封存时按路由规则确定性排序并报错，绝不取决于链接顺序。
- **三阶段职责前移与不可变快照**：编译期完成静态查表、命名转换与 Schema/SQL 校验；启动期完成配置原子校验、能力别名去重、路由编译与预分配并单向封存为只读（运行态违规改配置抛 `std::logic_error`）；运行期动态索引（如静态目录刷新、TLS 证书更新）在后台全量构建不可变新快照并在请求间隙无锁原子切换。

### 多态选型、强类型与接口契约

| 场景类别 | 优先机制 | 核心约束 |
| :--- | :--- | :--- |
| 业务类、控制器、强类型、配置聚合 | 具体值类型 / `final` 类 | 默认标 `final`，拒绝深层继承 |
| 编译期多态、静态接口混入 | `concept` 约束 + CRTP | 优先值语义与纯数据聚合，按需显式实例化公共成员 |
| 封闭有限状态或结果分支 | `std::variant` | 结果类型在构造期固定类别并 `= delete` 赋值，部分失败同时携带错误码与有效进度 |
| 同步非拥有回调参数 | `function_ref<Sig>` | 双指针零分配，禁止留存右值临时可调用对象 |
| 独占留存回调、跨 Worker 工厂 | `move_only_function<Sig>` / `std::function` | 独占留存用栈内 SBO `move_only_function`；仅跨多 Worker 重复调用的工厂允许 `std::function` |
| 开放运行期存储与后端插件 | 纯虚接口基类（如 `session_store`、`db_query_cache_store`） | 仅用于真实运行期可插拔扩展边界，禁止滥用于内部模块解耦 |

- **配置聚合与单向链式构型**：多参数配置定义为带合理成员默认值的 `final` 纯数据聚合体并整块原子校验；配置项中 `std::optional<T>` 专用于表达“关闭该策略/未配置”；宿主链式 setter 限定左值（`&` + `RUVIA_LIFETIMEBOUND`）并 `= delete` 右值重载；支持 `nullptr` 清除的处理器在宿主释放守卫后再析构旧目标以允许重入。
- **强类型域包装与信任边界双入口**：端口、状态码、关闭码、超时时长等协议与系统标量采用强类型包装（如 `checked_integer`、`timeout_duration`）且禁止隐式退化回原始标量，仅在原生接口或格式化边界显式 `.value()` 解包；信任边界的受检转换与解析是唯一允许双入口的操作——本地严格入口采用抛异常构造（默认 `explicit`），线面容错入口采用 `noexcept` 静态 `try_from_value` / `try_parse`（返回 `std::optional`），其余操作严禁提供抛异常/不抛异常双变体或重复的具名抛异常工厂。
- **借用、提取与接管三分离**：容器与消息严格分离左值只读借用（`value() &` / `view() const&`，删除右值重载）、右值提取（`take_value() &&`）与右值零拷贝接管（`std::same_as<T>` 精确约束防隐式拷贝）；唯一字段查找显式返回 `absent / found / repeated` 三态。
- **线性令牌、三态流与两阶段事务变更**：流控信用、槽位池租约与一次性推进句柄（`one_shot_completion` / `one_shot_receiver`）以移动唯一、析构自动归还或校验的线性类型建模；有状态流处理器维护 `active / finished / failed` 三态，仅经显式 `reset()` 复用内存；多步变更遵循 **Prepare-Commit-Cancel**（准备阶段在候选副本完成校验、预留容量与回滚检查点，不得改变可观察业务状态，`const` 限定本身不保证无副作用；全部通过后再 `noexcept` 提交，失败完整回滚）。

---

## 3. 架构分层与 C++ 工程规范

```mermaid
flowchart TB
    subgraph db ["ruvia-db (target ruvia::db) — 可选数据访问与存储层"]
        d_sql["SQL 连接池 / 事务 / 迁移 / 跨方言 AST & DDL / pg_* 方言 / 关系型 ORM / 查询缓存"]
        d_redis["Redis 连接池 / RediSearch ORM / redis_session_middleware / .install(...) 宿主接入"]
    end
    subgraph web ["ruvia-web (target ruvia::web) — 纯 Web 应用框架与异步 I/O 驱动（零 DB/Redis 依赖与宏）"]
        w_app["路由 / 中间件 / 请求绑定 / Session 抽象 / 限流 / 静态文件"]
        w_io["服务端与客户端网络驱动 / TLS & QUIC Crypto (OpenSSL 3.0+) / JWT"]
    end
    subgraph core ["ruvia-core (target ruvia::core) — 独立运行时底座"]
        c_rt["协程 task / standalone Asio 事件循环 / 单一 steady_timer 最小堆 / stop_token"]
        c_pool["有界通道 / pool_lease_scheduler / blocking_pool / mimalloc 线程堆回收"]
    end
    subgraph http ["ruvia-http (target ruvia::http) — 纯 Sans-I/O 协议引擎"]
        h_proto["HTTP/1.x / HTTP/2 / HTTP/3 / HPACK / QPACK / QUIC / Model & JSON / 内容编码 / Multipart / Range / Cookie / WebSocket / Capsule"]
    end

    db -->|"PUBLIC 链接，.install(...) 零侵入接入"| web
    web -->|"消费纯值协议计划驱动异步读写与超时"| http
    web -->|"复用事件循环、协程与租约调度"| core
```

### 分层依赖与 Sans-I/O 边界

- **单向无环依赖**：四个 target 公开符号统一位于扁平 `namespace ruvia`；`ruvia-http` 不依赖 `core`、Asio、socket、定时器、OpenSSL 或 mimalloc；`ruvia-core` 不含任何 HTTP/Web、TLS、压缩或数据后端语义；`ruvia-web` 零数据库 / Redis 依赖且不含任何 DB / Redis 条件宏；可选第四层 `ruvia-db` 仅依赖 `ruvia::web` 公开契约与按需启用的 PostgreSQL / MariaDB / hiredis 驱动。
- **Sans-I/O 协议解耦**：`ruvia-http` 仅在计算期借用输入视图，产出只含纯值状态与区间的协议计划，不触碰异步 I/O、时钟或系统句柄；`ruvia-web` 消费纯值协议计划驱动读写与超时。
- **句柄复用与防 TOCTOU**：静态文件构造期全量内存索引并校验 `device / inode / mtime`，驱动层直接复用构帧阶段已打开并验证身份的原生文件句柄（内联小文件写出前二次校验身份，阻塞池预读复制独立 `fd`）。

### 头文件、编译防火墙与链接闭包

- **目录隔离与防重入**：头文件统一使用 `#pragma once`；各 target 公开头统一置于单层 `include/ruvia/*.h`（安装至 `${CMAKE_INSTALL_INCLUDEDIR}/ruvia/`），公开 API（非 `detail` 符号）与 `src/` 内部头严格隔离；跨库非公开原语仅置于根 `internal/`（如 `fnv1a.h`，置于 `ruvia::detail`，不安装、不导出）。
- **自包含公开头与编译防火墙**：公开头必须自包含（不依赖 PCH 即可在独立 C++20 翻译单元编译）并保持最小 `#include` 集合；指针/引用成员与不透明状态块（`detail::*_state`）优先前置声明，第三方 C 协议与驱动头（`nghttp2`、`ngtcp2`、`nghttp3`、`libpq`、`mysql`、`hiredis` 等）下沉至 `src/`；组件私有 `src/pch.h` 仅加速库内部 `.cpp` 编译，`.inl` 分片必须自包含所需头；严禁在头文件或全局作用域使用 `using namespace`。
- **跨翻译单元一致性（ODR）与宏卫生**：头内非模板函数与变量须标 `inline` 或 `constexpr`，`.cpp` 私有实现收入匿名命名空间（GCC 协程测试夹具类型除外，见 `STYLE.md`）；改变公开类型布局、模板或 `inline` 定义的配置宏（如 `ASIO_*`、`RUVIA_ENABLE_*`、MSVC `_WIN32_WINNT`）须由导出的 CMake target 或安装配置头以 `PUBLIC` 统一提供，不能只对库自身生效或由调用方局部改写（见[单一定义规则（ODR）](https://timsong-cpp.github.io/cppwp/n4861/basic.def.odr)）；公开宏统一 `RUVIA_` 前缀、标准 `__VA_OPT__` 及完全限定名 `::ruvia::` 防名称遮蔽。
- **显式构建清单与静态链接闭包**：CMake 严禁使用 `file(GLOB)` / `file(GLOB_RECURSE)`，所有源文件、安装公开头、测试与示例路径一律显式写死并与特性开关同源裁剪；`ruvia_find_package` 构建期查找与 `ruviaConfig.cmake` 安装态 `find_dependency` 同源生成防漂移；静态库中的控制器须经 `ruvia_link_controllers`（`WHOLE_ARCHIVE` / `OBJECT_LIBRARY`）链接防静态注册目标文件被链接器丢弃；非 Windows 下 `ruvia-core` 以 `WHOLE_ARCHIVE` 链接静态 `mimalloc-static`（启用 Sanitizer 时自动退回普通链接让位拦截器），Windows 统一采用 MSVC 静态运行时（`MultiThreaded`）与 mimalloc。

### 跨平台、工具链与 C 互操作规范

- **编译器基线与平台可移植性**：锁定标准 C++20（`CMAKE_CXX_EXTENSIONS=OFF`），同时兼容 Linux（GCC / Clang，glibc 与 musl）与 Windows x64（MSVC，`/utf-8`、`/Zc:preprocessor`、`/permissive-`）；标准库 `min` / `max` 调用统一加括号（如 `(std::max)(a, b)`）防 Windows 宏污染；ASCII 字符分类与大小写转换前统一转为 `unsigned char` 防有符号 `char` 负值 UB。
- **零警告与 LTO 基线**：库代码须在 `-Wall -Wextra -Wpedantic`（GCC 含 `-Wshadow=local`）及 MSVC `/W4` 配合 `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON` 与 CI Release LTO/LTCG 下零警告通过；不依赖结构体紧凑无填充布局或假设 MSVC 下 `[[no_unique_address]]` 缩小 `sizeof`，不以大范围 `#pragma` 压制真实缺陷告警。
- **C 接口与原生系统边界**：传入 `std::memcpy`、`std::memcmp` 及 `std::string_view(const char*)` 前，即使长度为 0 也须确保指针非空合法；C 资源句柄经 RAII 或自定义 deleter 立即接管；系统调用或 Winsock/Win32 API 失败后紧邻调用点立即读取 `errno` / `WSAGetLastError()` / `GetLastError()` 并转为 `std::error_code`。

---

## 4. C++20 特性、生命周期与异常规范

### C++20 特性使用规范

| 特性域 | 推荐与准入用法 | 禁止与受限边界 |
| :--- | :--- | :--- |
| **Concepts 与泛型** | 具名 `concept` / `requires` 替代 `enable_if`；`requires` 与条件 `noexcept` 检查函数体真实求值表达式（含实参 cv/ref、值类别与转换）；同时支持 `T` 与 `void` 的泛型任务通过统一 `result()` 接口保持单一主模板 | 禁把“表达式能编译”等同满足语义要求（如排序比较器须构成严格弱序）；禁无约束转发构造劫持拷贝/移动（须排除 `std::same_as<std::remove_cvref_t<U>, Self>`） |
| **协程（`<coroutine>`）** | 仅真实异步挂起操作返回 `task<T>`；入口仅透传同类型任务时直接 `return` 省去外层协程帧（须确认内层不借用其参数或局部对象，且副作用、异常时机和取消边界不变） | 纯计算、解析与校验默认同步，不为统一返回类型包装成 `task`；`co_await` 不自动卸载阻塞调用（Worker 上阻塞操作改用异步 I/O 或显式交给 `blocking_pool`）；禁依赖协程帧分配消除或假设编译器必调用帧分配器 |
| **常量求值与 NTTP** | 编译期与运行期双栖查表/校验用 `constexpr`（可配合 `std::is_constant_evaluated()` 分流运行期 `memcpy` 字宽加速与编译期标量路径）；仅限编译期求值的字面量、命名转换与 Schema/SQL 校验用 `consteval` 及类类型 NTTP（`fixed_string`）；需避免动态初始化的静态或线程存储期变量用 `constinit` | 禁将运行期也可能调用的函数标为 `consteval`；注意 `constinit` 不使变量只读 |
| **视图与范围** | 只读连续序列优先 `std::string_view`（文本）与 `byte_view` / `std::span<const T>`（二进制/数组）；序列操作优先带投影的 `std::ranges` 算法 | 可留存的 `borrowed_text` / `borrowed_span` 拒绝临时拥有型容器与 `std::initializer_list`（仅同步消费参数可接受）；热路径避免多层惰性 `std::views` 管道制造隐藏拷贝或重复求值 |
| **比较、聚合与枚举** | 值类型优先默认或友元定义 `operator==` 与 `operator<=>`（显式返回 `std::strong_ordering` 等序类别）；多字段选项聚合采用成员默认值配合指定初始化器 `{.field_ = ...}`；枚举统一用显式底层类型的 `enum class` | 禁残缺手工重载比较运算符；禁无作用域裸 `enum` |
| **属性标注** | 值查询、纯计算、工厂、`try_*`、错误结果与等待物统一标 `[[nodiscard]]`；借用宿主/参数内部存储的返回标 `RUVIA_LIFETIMEBOUND`；泛型空状态成员可用 `[[no_unique_address]]`；极端冷热分支经实测确认后标 `[[likely]]` / `[[unlikely]]` | `RUVIA_LIFETIMEBOUND` 只辅助诊断（删除复制和移动也不能阻止纯右值直接构造返回对象或成员），不能代替所有权约束；禁依赖 `[[no_unique_address]]` 在 MSVC 上缩小对象尺寸 |
| **显式禁用特性** | 封闭多态用 `std::variant` 或静态分派；协议与文本解析手写单遍状态机；类型别名统一 `using`；类型转换显式写 `static_cast` / `std::bit_cast` | 禁用 C++20 Modules、编译器语言扩展、业务路径 RTTI（`dynamic_cast`；`typeid` 仅限异常归并诊断）、`std::pmr`、`<regex>`、库内 `<iostream>`、旧式 `typedef`、C 风格强转、VLA / `alloca` |

### 标准判据、所有权与对象生命周期

- **C++20 判据与行业指南**：语言与标准库契约以 ISO/IEC 14882:2020 及适用缺陷修正为准（[C++20 工作草案](https://timsong-cpp.github.io/cppwp/n4861/)便于按条款名检索），审查时区分未定义行为、未指定行为、实现定义行为和项目约定（依赖扩展或 ABI 时写明支持条件并隔离实现）。所有权与并发参考 [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines)，容器失效参考 [SEI CERT CTR51-CPP](https://wiki.sei.cmu.edu/confluence/display/cplusplus/CTR51-CPP.+Use+valid+references%2C+pointers%2C+and+iterators+to+reference+elements+of+a+container)，可读性参考 [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html)（不引入其禁用异常策略）。
- **特殊成员与资源立即接管**：成员类型已能表达复制、移动与销毁语义时交给编译器生成（Rule of Zero）；显式定义或删除某项操作时一并核对其余特殊成员是否符合契约。取得资源后、下一次可能失败的操作前立即交给拥有者（标准容器、智能指针或锁守卫已能表达所有权时直接使用，不再包一层；支持移动的自定义独占句柄移后源对象不再负责释放）。
- **RAII 边界、宿主地址固定与守卫作用域**：对象构造完成即进入合法可用态，中途失败逆序精确回滚；持有在途 I/O 的宿主禁止拷贝与移动，可移动句柄直接绑定至地址稳定的独立状态块。守卫仅用于配对获取释放或恢复已建立的不变量，不为普通顺序代码增设析构回调；需要调用方确认成功的 `commit`、`flush`、`join` 显式执行并返回结果或抛错，不把成功路径藏在析构中。守卫词法作用域须与受保护操作一致，线程互斥锁在可能挂起的 `co_await` 前释放，必须跨挂起持有的操作租约由执行协程持有至完成或取消清理结束。
- **智能指针、引用与热路径零分配**：非热路径独占所有权与 C 句柄统一采用 `std::unique_ptr`（含自定义 deleter）或 RAII 封装，杜绝裸 `new` / `delete`（侵入式引用计数、无锁原子交接、协程帧前缀与 SBO 底层原语除外）；`std::shared_ptr` 仅限跨异步端点共享控制/状态块、`std::shared_ptr<const T>` 不可变快照与可插拔多态存储，严禁将非拥有观察指针改为 `std::shared_ptr` / `std::weak_ptr`。热路径优先栈上/内嵌存储与内联槽位减少堆分配；不可空且不可重绑定的借用成员与参数优先使用引用（`T&` / `const T&`），仅在可空、可移动置空、宿主失效解绑、可赋值值句柄、侵入式链表或 C API 边界保留裸指针（禁用 `std::optional<std::reference_wrapper<T>>`）。
- **借用期限与防取址诊断**：返回或保存 `span`、`string_view`、迭代器时须明确底层拥有者与失效操作；`borrowed_range` 不保证底层存储仍在，容器扩容或擦除后按失效规则重取借用。返回宿主借用的访问器限定左值并删除右值重载；仅供当前 `co_await` 消费的等待物删除一元 `operator&` 以拦截误写 `&obj`（这不阻止 `std::addressof` 或引用逃逸，不能代替作用域约束）。
- **冷协程所有权与协程闭包**：成员协程不会延长 `*this` 寿命，引用参数也不会变成拥有者，可留存冷任务须在返回前取得所需所有权或绑定宿主操作域，不能等到协程体首次运行时才绑定；可能挂起的协程 lambda 不从短命闭包读取捕获（即使捕获是按值的），优先改为按值接参的具名协程，保留捕获时闭包须活到最后一次访问。
- **移动、转发与实参求值顺序**：仅需要保留调用者值类别的转发参数才用 `std::forward<T>`，不在同一执行路径重复消费同一参数；符合 NRVO 条件的局部对象按值返回写 `return value;` 而非 `return std::move(value);`；禁止在一次调用中既按值移走对象又从另一实参读取其移前状态（因参数初始化顺序未指定，应先保存长度等状态再 `std::move`）。
- **对象生存期、联合体与外部表示**：大小和对齐满足要求不等于目标对象已开始生存；C 接口需要 `T[]` 时优先用 `std::vector<T>` 或 `std::array<T, N>`，SBO 原位构造或搬迁后保存新构造返回的对象指针，不从首字节地址强转还原。调用联合体成员的非静态成员函数前该成员必须处于生存期内，容器原位替换不得先销毁元素再用可能抛出的构造留下仍计入 `size()` 的空槽。`std::is_trivially_copyable_v<T>` 为真不等于可把 `T` 的内存直接写入协议、持久化记录或跨平台缓存键，须按字段规定宽度、字节序与编码序列化且不写入填充字节；`std::bit_cast` 不负责格式转换，`memcmp` 不能代替一般对象的值比较。
- **防重入摘除、自别名与准入优先**：重置包装器先用 `std::exchange` 置空指针再析构目标；触发可能销毁宿主自身的终结回调前将状态快照至栈局部（调用后禁访 `this`），成员按析构反序声明（最先解链的取消注册放末位）。输入可能借用目标存储时先在独立缓冲构造再替换，嵌套结构移动赋值前检测自包含；同一数组内位置优先用索引或偏移（跨对象用 `std::uintptr_t` 作字节距离判断依赖平坦地址映射，非 C++20 可移植保证）。调用非平凡构造或工厂前先栈上快照宿主句柄，有界投递先取准入槽位再同步调工厂，被拒时通过返回结构完整退回未消费负载。

### 数值转换、单调时钟与流式解析

- **原始域受检数值转换**：跨边界整数在窄化或转无符号前于原始域校验（`std::in_range` 须满足源/目标整数类型要求）；浮点窄化拒绝越界时在转换前比较原值与目标上下界（不以转换后 `isfinite` 代替），保留浮点原始字面量精度；位掩码单项查询校验 2 的幂。
- **饱和算术与单调时钟**：时长与容量采用饱和运算或减法比较（`limit - used < delta`），正延迟向低精度超时转换一律向上取整（ceil），超时与限流统一使用 `steady_clock`。
- **具名控制流与单遍断点续扫**：避免深层回调或 lambda 嵌套，复杂分支与多阶段异步流程提取为具名函数或协程；入口单遍完成词法与转义扫描（禁“预扫描再二次遍历”或“格式化再解析”），跨行列表零分配流式折叠，增量解析在 `need_input` 分支保存偏移防 $O(N^2)$ 重扫，未转义切片零拷贝借用、按需 Copy-on-Unescape。

### 错误分流与异常规范

| 场景类别 | 处理机制 | 典型边界 |
| :--- | :--- | :--- |
| 常规控制流、背压与推进状态 | 状态枚举 / 进度结果 | 循环结束、元素未找到、队列满、背压、流 EOF、通道关闭 |
| 不可信外部输入错误 | 值语义返回（`std::optional` / 状态枚举 / `tl::expected<T, E>` / 多分支 `std::variant`） | 协议解析失败、格式非法、字段校验错误、线面配额超限 |
| 低频异常故障 | 抛出异常（`std::invalid_argument` / `std::logic_error` / `std::system_error` / 专用异常 / `std::bad_alloc`） | 本地参数或配置非法、时序/亲和违约、文件/网络/后端故障、内存分配或入站缓冲预算超限 |
| 不可恢复生命周期违约 | `std::terminate()` | 析构已启动未完成 `task` 或仍有活跃子任务的 `task_scope`、移动已启动等待物、违反 `noexcept` |

- **仅用于异常场景**：异常仅用于超出当前函数正常控制范围且低频的错误，严禁将异常用作常规控制流；返回错误值的接口不得吞并或转码 `std::bad_alloc`。
- **在能处理故障的层捕获**：能恢复、补充调用方需要的上下文或履行边界契约时才捕获；否则让异常传播。中间层不为记录同一故障而逐层捕获重抛，也不把异常转成与正常结果无法区分的空值。
- **跨边界禁止穿透**：动态库/DLL 导出接口与 C 回调边界（OpenSSL、`nghttp2`、`ngtcp2`、`nghttp3`、数据库与 Redis C 驱动等）严禁直接向外抛出 C++ 异常，须在边界内捕获并转为错误码、置毒状态或失败上报，避免跨运行时 ABI 崩溃。
- **按值抛出、按 `const&` 捕获**：统一按值抛出、按 `const&` 捕获（防对象切片并支持绑定临时对象）；原样重抛使用 `throw;` 或 `std::rethrow_exception`，保留原始动态类型。
- **继承标准异常体系**：自定义异常必须继承 `std::exception`（优先 `std::runtime_error`、`std::logic_error` 或携带 `std::error_code` 的 `std::system_error`）并提供清晰 `what()`；严禁抛出裸整数、字符串字面量等非 `std::exception` 类型。
- **审慎使用 `catch (...)`**：仅在线程/事件循环入口、连接或请求分发顶层、`std::exception_ptr` 跨边界转递及 C 回调边界用于兜底清理、翻译或经 `report_unhandled_failure` 上报；严禁无差别静默吞异常掩盖缺陷，也不得吞并取消或停机信号。
- **同步清理与析构不抛**：同步资源由 RAII 在栈展开时释放；项目要求析构不向外抛出，清理失败在内部处理或上报。未显式标注的析构函数也可能因基类或成员的析构而成为潜在抛出函数。
- **明确异常安全级别**：所有操作至少满足**基本异常保证**（无资源泄漏、对象保持有效合法状态）；关键状态变更通过两阶段事务提交（见 §2）实现**强异常保证**（失败完整回滚）；不可事务回滚的外部协议状态机（如 `nghttp2`、`nghttp3`、HPACK 动态表）失败后必须置毒直至显式 `reset()` 或断连。
- **`noexcept` 以实际操作为准**：析构、资源释放及停止回调不得向外抛出；移动、`swap` 和泛型包装仅在所调用操作不会抛出时承诺 `noexcept`，必要时使用条件 `noexcept`。异常逸出非抛出函数会调用 `std::terminate()`，不得依赖此前已完成栈展开。禁用旧式 `throw(...)` 动态异常规范。

---

## 5. 内存资源与预算

```mermaid
flowchart BT
    subgraph req ["请求与连接级治理（零额外池层）"]
        containers["标准拥有型容器与协程帧<br/>(std::string / std::vector / task frame)"]
        budget["inbound_buffer_account & inbound_buffer_budget<br/>单连接级 + Worker 级两级实时入站字节上限"]
    end
    allocator["mimalloc-static (全局接管)<br/>线程堆 / 尺寸类 / 页管理 / 空闲块复用 / collect_thread_heap()"]

    containers -->|"直接分配与释放"| allocator
    budget -.->|"实时配额守卫（超限抛 std::bad_alloc -> 503）"| containers
```

- **零额外池层**：不设 `std::pmr` 包装层、请求单调 Arena、`mi_heap_t`、Worker 级资源、尺寸类、空闲块或协程帧缓存，不设隐式 `thread_local` 业务池，Asio 小块与 awaitable 帧缓存统一关闭；分配器策略仅用 mimalloc 默认值与构建选项表达。
- **最短内存生命周期**：异步入口返回前完成输入拥有化，构造冷任务后、进入 I/O 挂起前立即释放临时源容器；空结果或零长消息不分配数据块、不占配额。
- **栈上 SBO 与缓冲水位线**：高频短数据与小回调采用栈上 SBO；长连接缓冲按水位线保留小容量、超限归还大块并在空闲周期触发 `trim`；流式缓冲 `consume()` 仅推游标，待已消费前缀覆盖存活后缀时才 $O(1)$ 摊销前移压缩；留存的入站首部与正文缓冲字节统一纳入 `inbound_buffer_account` / `inbound_buffer_budget` 两级实时配额守卫。
- **双轨超时与防预分配 DoS**：连接超时区分基于最后 I/O 的“阶段无活动超时”与不可被慢速涓流刷新的“绝对阶段完成截止期”，流式读取以 `std::nullopt` 为唯一 EOF 且单次操作独立计截止期；外部声明长度或行列数在预留容量前强制受上界与初始窗口底线（如 64 KiB）约束并按实际到达字节几何扩容，严禁按外部声明一次性预分配；嵌套配额“只紧不松”，多级限流独立叠加。

---

## 6. 并发运行时、连接池与生命周期

```mermaid
flowchart LR
    subgraph listener ["平台监听接入"]
        posix["POSIX: SO_REUSEPORT<br/>Worker 直接 Accept"]
        win["Windows: 独立 Acceptor Worker (SO_EXCLUSIVEADDRUSE)<br/>接收裸 SOCKET 派发至业务 Worker 首次绑 IOCP"]
    end
    subgraph worker ["Share-Nothing 同构 Worker (独占 Asio 事件循环)"]
        conn["连接全生命周期亲和<br/>(TCP / TLS / HTTP / 定时器)"]
        b_queue["有界业务准入队列<br/>(2x 预分配节点)"]
        c_lane["独立控制与恢复通道<br/>(取消 / defer_cleanup / defer_resume)"]
        l_pool["Worker-Local 连接池<br/>(DB / Redis)"]
    end
    b_pool["常驻有界线程池 (blocking_pool)"]

    posix --> conn
    win --> conn
    b_queue --> conn
    c_lane -->|"不受业务队列满阻塞"| conn
    conn --> l_pool
    conn <-->|"显式卸载 CPU/阻塞任务"| b_pool
```

- **Share-Nothing 与跨线程边界**：`core` 独占线程与事件循环生命周期；跨线程与 `blocking_pool` 仅传独立所有权数据或不可变快照。
- **原子发布**：共享非原子数据须能指出写入与读取之间的 happens-before 关系。`memory_order_relaxed` 可用于不发布其他数据的计数；通过原子标志交接负载时，注明配对的同步操作，不能把“标志本身原子”当作负载已同步。
- **锁外执行与防栈递归**：互斥锁内仅交换指针或整链摘取，**用户回调执行、对象移动与析构严格在互斥锁外进行**；同线程移交与唤醒统一延迟至下一轮事件循环防栈递归。
- **结构化惰性协程**：`ruvia::task<T>` 固定为 8 字节指针大小（`sizeof(void*)`），仅允许右值 `co_await`。冷任务移至最终宿主才标运行态，挂起与完成竞争由 `suspend_race_state` 原子裁决，交付回调前先回收协程帧。被放弃的 `root_task` 将未消费异常路由至 failure sink。作用域与投递闭包挂载防重入及析构守卫。
- **子任务启动**：串行操作直接 `co_await`。需要独立启动并由同一宿主收尾的子任务使用 `task_scope`，退出前 `co_await join()`。
- **宿主操作绑定**：宿主签发的冷任务或借用句柄可留存至后续调用时，用 `operation_scope` 统一跟踪。封闭准入时立即清理冷任务，在途操作退出后再使借用句柄失效。`attach()` 挂接任务控制块并返回同一 `task<T>`；不得依赖编译器实际调用协程帧分配器。内部链路能保证操作在宿主结束前完成且借用不逃逸时，省去该层挂接。
- **异步收尾**：正常退出、异常和取消共用宿主协程的收尾路径。先停止接纳新操作并按需请求取消，再等待已启动任务退出及其租约和借用句柄清理，最后释放宿主资源。`operation_scope::close_and_join()` 封闭准入并等待清理，取消由宿主发出。严禁在析构函数内阻塞 Worker 等待在途操作结束。
- **多源取消与等待槽唤醒**：`stop_group` 跨线程取消经持有可分离指针与 `operation_id / generation` 的轻量代理投递；等待槽在持锁期间完成结果转移、置零代际解链与唤醒。
- **连接池流水线与脏连接淘汰**：连接池预分配槽位；共享流水线遇更早独占请求或队首放弃（`stalled`）时停止并入防饥饿，无进展超时跨读者交接连续计量，非读者取消由后续读者静默吸收孤儿结果；**任何超时、取消、I/O 异常、半关闭或未捕获退出必须在释放租约前立即关闭并淘汰底层连接**。
- **两阶段启动**：`start()`（绑定监听端点，拒绝重复端点）$\rightarrow$ `serve()`（全员 barrier 后发起 accept）。
- **直接断连停机**：不设连接排空等待阶段，按 `停止接入`（取消 pending accept）$\rightarrow$ `直接断开全部连接` $\rightarrow$ `先停 I/O 再 Join 后台操作` 推进；`join()` 前校验调用线程不属于目标 worker 集合防自等待死锁，停机清理钩子严禁抛异常。

---

## 7. 安全、协议与 Web 核心契约

```mermaid
sequenceDiagram
    participant C as 客户端
    participant IO as 网络驱动与准入 (ruvia-web)
    participant P as 协议状态机 (ruvia-http)
    participant M as 中间件链
    participant H as Controller / 业务与数据层

    C->>IO: 原始字节流 (TCP TLS / QUIC)
    IO->>P: 输入视图
    P-->>IO: 解析结果与协议计划
    IO->>M: Context (请求与连接元数据视图)
    M->>H: 路由分发
    H-->>M: 填充响应元数据 (builder options -> policy -> edit_response)
    M-->>IO: 响应提交与流式控制
    IO->>P: 生成响应帧计划与流控裁剪
    P-->>C: 写出帧与文件数据
```

### 安全与健壮性

- **歧义拒绝（Fail-Closed）**：无根路径、点段逃逸、空字节、二次百分比编码及非 `http(s)` 目标直接拒绝；连接无法承载目标 origin 返回 `421`；跨源重定向自动剥离认证凭据、非目标源 Cookie 及无正文方法的请求体。
- **配置完整性与隔离**：严格区分“未配置（`std::nullopt`）”与“配置非法或已执行迁移被篡改（立即抛异常阻断）”；缓存键完整隔离资源、表示、协议与身份维度。
- **代理与跨源安全**：转发首部仅在可信代理下从右向左逆序取首个不可信跳；Auto-HTTPS 308 附加 `Cache-Control: private`；CORS 拒绝多值 `Origin` 并追加 `Vary`。
- **TLS 安全基线**：强制 SAN 校验（禁 CN 与明文降级），限制单连接最大发出记录数（RFC 9846 §5.5），相邻周期轮换并擦除 Ticket 密钥。
- **UTF-8、脱敏与异常上报**：对外文本与路径统一合法 UTF-8（Windows 严格宽化与 `FormatMessageW` 转换），对外报错与日志严格脱敏，敏感凭据常量时间比对；未捕获后台异常经带限流与等价合并的 `report_unhandled_failure` 上报，阻塞池满统一映射为 `503`。

### 协议核心

- **HTTP/1.x 分帧与语义**：强制绑定 `Host` 至 `target.authority_`，裸 `LF` 即拒，`chunked` 必消费终止零块，同时收 `Upgrade` 与 `100-continue` 先发 `100`；客户端交换状态与请求存储寿命解耦，非 `HEAD` 的 `205` 消费分帧但不产出正文，未声明长度的 `HEAD` 响应省略 `Content-Length`。
- **内容编码、Range 与 Cookie**：传输解压逆序级联零内部暂存，内容编码限制层数与中间块上限（Zstd 锁定 8 MiB 窗口），应用编码自动弱化强 `ETag` 并合并 `Vary`；`Range` 单遍原地归并，多段 `Range` 遇已编码表示回退完整表示；`Set-Cookie` 按 `(name, domain, path, partitioned)` 四元键原地去重。
- **HTTP/2 流控与防洪（RFC 9113）**：`DATA` 先预留容量再扣窗口，丢弃帧立即归还窗口，移除流时 `flush_window_debt` 防连接窗口萎缩；内置 `PING / SETTINGS`、Rapid-Reset 净差值（防 CVE-2023-44487）、畸形流与空闲流优先级防洪预算；入站正文采用双缓冲队列，未决流租约登记至定长账本随流控确认解锁。
- **HPACK 状态同步**：由 `nghttp2` 统一维护动态表与编解码状态（HTTP/2 连接复用 `nghttp2` 会话，独立 `hpack_decoder` / `hpack_encoder` 封装其 inflater/deflater）；回调拒收时继续解完当前首部块以保持动态表同步，压缩错误或分配失败置毒直至 `reset()`，敏感首部（`authorization`、`proxy-authorization`、`cookie`、`set-cookie`）标 `never-indexed`。
- **HTTP/3 与 QUIC（RFC 9000 / RFC 9114）**：`ruvia-http` 封装 `nghttp3` / `ngtcp2` 状态机，`ruvia-web` 通过公开 QUIC TLS 适配原语（`http3_quic_tls_session` 及 `install_http3_quic_*_crypto_callbacks` / `configure_http3_*_tls_context`）驱动服务端与客户端的 Retry 地址验证、无状态重置、连接迁移与 0-RTT 重放防线（非安全方法拒绝早期数据）；多路复用流与 HTTP/2 共享连接终止、流唤醒与流控信用回收契约。
- **全双工会话（WebSocket / SSE / Capsule）**：服务端路由与出站客户端共享底层 `websocket_session` 与 `duplex_byte_transport` 主链；读、写、心跳与关闭保持单向线性通道互斥（读活跃驱动心跳超时，写超期独立判定失活），任一方向出错或关闭协同唤醒排空另一方向；WebSocket 写通道仅在完整消息边界间轮询控制帧，`permessage-deflate` 禁用单帧压缩时绕过字典更新；`CONNECT-UDP`（RFC 9298）强制 `Capsule-Protocol: ?1`，未知 Capsule 零缓冲流式跳过。

### Web 与数据访问

- **控制器与中间件**：`final` 中间件三态 `next` 强制 single-shot，`use_at` 按归一化完整路径段匹配；`controller`、中间件与 `use_worker_state` 保持 per-worker。
- **响应提交与流式关联**：HSTS 仅限 `https`，`session` 在响应头 commit 时轮换 ID；一旦提交流式或升级输出，下游异常必须重抛并关闭连接。
- **Model Schema 与 ORM**：字段必填、可选、可空、默认值与清空语义正交独立；ORM 与直接查询路线独立，映射结果递归拥有数据，分页关联加载经根主键子查询复用外层 `WITH`。
- **数据库驱动与事务**：严禁持有数据库事务或锁等待远程网络 I/O；建连前异步预解析地址（PG 生成平行 `host / hostaddr`），MariaDB 含参语句全走原生 `MYSQL_STMT` 二进制协议（可缓存语句首次命中即缓存，不可缓存语句执行后立即关闭），PG 与无参语句“二次命中才 prepare”并按代际 LRU 淘汰；PG `PQflush` 期间同步 `PQconsumeInput` 防死锁，MariaDB 禁 `LOCAL INFILE` 并释放 >64 KiB 宽列缓冲；事务内独占连接且禁读写共享查询缓存，流式结果在四个出口精确归还连接一次，迁移限单语句且只追加。
- **Redis 与查询缓存（`RUVIAQC`）**：常规池支持共享连接自动流水线合并并与阻塞池物理隔离，ORM Lua 写前先校验类型与必填字段；`RUVIAQC` 查询缓存对八元组算 SHA-256、保留标量类型编码并按形状分键失效（取消或停机立即上抛）。

---

## 8. 文档与验证交付规范

- **目录与单一事实**：文档采用正式编号章节与清晰目录层级，同一事实只维护一处，跨章节与跨文件零重复。
- **图表优先**：架构分层、拓扑关系、状态流转、选型矩阵与核心主链优先以 Mermaid 图或表格呈现，正文绝不复述图表已表达的结构。
- **精炼单点成条**：只保留核心设计与硬性约束，不写冗长铺垫或修复流水账；长句拆分为“加粗主题词头 + 精炼短句”的独立小点，一点一事。
- **文档边界**：`README.md` 只作使用入口（定位、四库职责与 CMake target、最短快速开始、示例导航与许可证）；`doc/` 维护公开 API 手册与构建/选项/接入说明；`STYLE.md` 维护机械格式、Include 顺序、错误返回具体形状与命名规则。仅在影响对应受众时同步更新。

| 验证维度 | 规范与门槛 |
| :--- | :--- |
| **本地构建与 E2E** | 复用根 `build/`，本地构建不开启 LTO，按影响范围并行构建（`cmake --build build --config Debug -j <cores>`）、运行单测并走通真实 E2E 改动路径 |
| **公开头独立编译** | 每个变更的安装头单独编译：使用下游可见的 target 配置，在一个 C++20 翻译单元中只包含该头，不借助项目 PCH。条件 API 覆盖受影响且受支持的特性开关组合。 |
| **临时验证产物** | 严禁占用 `/tmp`（防内存文件系统 OOM）；临时源码、smoke 程序、日志与中间产物统一置于根 `build/` 下，验证后立即清理 |
| **C++ 合规审查** | 报告标准误用时给出触发条件、相应条款或库前置条件及可观察后果。按风险选用编译期断言、ASan/UBSan 或并发路径的 TSan；检查通过不证明所有执行均有定义。 |
| **代码格式与 CI 门槛** | LF 行尾，C++ 源码经 `clang-format --dry-run --Werror` 检查；仅 CI 开启 LTO，Linux Musl（`clang-cross`）与 Windows MSVC（`x64-windows-static`）均以 C++20、`Release`、`-DCMAKE_COMPILE_WARNING_AS_ERROR=ON` 全功能通过全部测试 |
| **纯文档与性能实测** | 纯文档改动只做文档校验；性能结论必须在专用主机同条件交错实测，微基准不代表端到端吞吐 |

- **交付与推送闭环**：Git 提交身份统一使用仓库所属 Git 用户，提交信息使用简短英文；每轮修改验证后仅提交并推送本任务改动（不强推、不擅自操作 Tag/Release），推送后不等待 CI 完成（未取结果时标注“CI 未核对”）。

### 测试准入（白名单）

- **准入前提**：只经公开 API 断言使用方可观察的契约；保持确定性与内存隔离；未列入下表的测试一律不得新增。
- **单一覆盖**：同一契约只在其所属最低层保留一处；取值枚举仅在对应独立分支或 RFC 条款时各留一例。

| 允许类别 | 范围与门槛 |
| :--- | :--- |
| **协议单元测试**（`ruvia-http`） | RFC 条款边界、状态转换、错误语义、线面配额、置毒与 `reset()`、借用期限 |
| **运行时单元测试**（`ruvia-core`） | 调度、取消、超时、所有权交接；生命周期改动覆盖成功、异常、取消与内存回收 |
| **驱动 E2E**（`ruvia-web`） | 真实 socket / TLS / QUIC 走通集成路径：每条驱动路径一个端到端用例加驱动特有故障路径，不复测协议层已覆盖的解析与分帧细则 |
| **真实后端测试**（`ruvia-db`） | SQL、迁移与 Redis 在真实后端验证（含回滚）；方言走不同代码路径时才分别覆盖 |
| **缺陷回归** | 缺陷先复现后验证，并以公开 API 回归固定 |
| **编译期契约断言** | 仅限已文档化契约：借用类型拒绝临时对象、删除右值访问器、结果类型禁止赋值、`task` 大小、路由签名约束、规定的 `noexcept` |
| **专用进程测试** | 进程单例宿主隔离、分配失败置毒、安装包查找等无法共享二进制的场景 |

- **明令禁止**：内部实现、源码文本、单纯转发或接线、mock 回声、同义反复、偶然默认值、仅断言不抛异常或长度增长、跨层或跨文件重复、固定可变细节的类型断言（访问器精确 `decltype`、`is_trivially_copyable`、偶然重载的可构造性）。
