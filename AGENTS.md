# Ruvia 开发指南

适用于整个仓库。默认用中文沟通和写文档；路径、命令、代码与标识符保留原文。决策顺序：正确性与并发安全、可维护性、实测性能。

## 1. 开始改动

1. 先看 `git status --short --branch`。保留他人的暂存、未暂存及未跟踪文件；一次只解决一个问题。
2. 找到所属库，先读相关公开头、调用方和已有测试。入门见 [README.md](README.md)，构建选项见[构建手册](doc/README.md)，命名、排版、Include 顺序和错误类型见 [STYLE.md](STYLE.md)。
3. 沿用现有实现路径。客户端和服务端复用协议原语；有两处真实用法才抽象，不为假想需求加策略层、兼容开关或平行状态机。
4. 实现可从契约推导时直接做；改公开契约或迁移公开符号前先确认。获准后一次迁完调用方、测试、文档与构建清单，不留兼容别名。

## 2. 选择改动位置

| 改什么 | 所属库与手册 | 依赖边界 |
| --- | --- | --- |
| 协程、Worker、队列、租约、阻塞卸载 | [`ruvia-core`](doc/ruvia-core.md) | 不含 HTTP 或 Web 语义 |
| 线格式、协议状态机、Model、编码 | [`ruvia-http`](doc/ruvia-http.md) | 只做 Sans-I/O 计算，不依赖 `core`、Asio、时钟、OpenSSL 或 mimalloc |
| 路由、中间件、socket、TLS/QUIC 驱动 | [`ruvia-web`](doc/ruvia-web.md) | 复用 `core` 与 `http`，不引入 DB/Redis 依赖或宏 |
| 可选 SQL、ORM、Redis 及其宿主集成 | [`ruvia-db`](doc/ruvia-db.md) | 依赖 `web`，通过 `.install(...)` 安装，不能反向依赖 |

- 公开原语放在各库 `include/ruvia/*.h` 的扁平 `namespace ruvia`；不因仓内调用少而收回。库内实现放 `src/`，跨库私有声明放 `internal/` 的 `ruvia::detail`。
- `ruvia::app()` 是进程单例。`http_server`、`http_server_group`、`test_app` 在调用方循环运行；共享 `server_config` 和 `dispatch_configuration<host_type>`，不另建一套宿主配置。
- `final` 控制器用 `RUVIA_ROUTES_*` 自动注册；Model/实体用宏注册编译期 Schema。不得改为手工挂载，也不依赖跨翻译单元动态初始化顺序。
- 静态查表、命名转换、Schema/SQL 校验放编译期；启动时校验配置、去重并封存路由。运行时改已封存配置抛 `std::logic_error`；动态索引后台生成不可变快照，在请求之间切换。

## 3. C++20、前置条件与错误

- **信任边界校验一次。** 例如，报文中的索引先按实际长度校验；内部函数收到调用方已保证合法的索引或有效指针，直接使用，不再判空、查界或返回假默认值。若 `nullptr` 本身表示清除或缺省，它是业务分支，不是冗余检查。
- **让类型表达契约。** 优先具体 `final` 值类型、RAII 和 Rule of Zero。非空且不重绑用引用；观察指针不改成 `shared_ptr`。共享所有权限于跨异步状态、不可变快照和可插拔存储。资源在下一步可能失败前交给拥有者。
- **区分进度、失败与违约。** 等待输入或背压是正常状态；不可信数据错误返回值；配置错误和分配失败抛异常；无法安全收尾的生命周期违约终止。仅在能恢复、补必要上下文或履行边界契约时捕获；不逐层加 `try`/`catch`，不吞取消、停机或 `bad_alloc`。异常不得穿过 C 回调或 DLL 边界。
- **异常安全靠提交顺序。** 多步变更先准备候选和预留资源，再以不抛操作提交。不可回滚的编解码状态失败后置毒，直到 `reset()` 或断连。析构、释放、停止回调不外抛；`commit`、`flush`、`join` 显式执行。`noexcept` 依据实际表达式，不修饰可能分配失败的路径。
- **值、视图、接管分开。** 标量用强类型，不隐式退化；借用访问器限左值，右值接管用 `take_value() &&`。`optional` 的缺省不等于输入非法。封闭结果用不可赋值的 `variant`；信用、租约与一次性交付句柄只可移动。同步借用回调用 `function_ref`，独占留存用 `move_only_function`，纯虚接口限真实存储插件。
- **使用可移植的 C++20。** 用 `concept`/`requires` 约束实际操作；不用 Modules、编译器扩展、业务 `dynamic_cast`、`<regex>`、库内 `<iostream>` 或 C 风格强转。整数窄化先在原始域验范围；线格式按字段、端序与编码读写，不复制对象布局。合规判断按 [C++20 草案](https://timsong-cpp.github.io/cppwp/n4861/) 给出前置条件与后果，不把实现约定说成标准保证。
- 按职责命名，不用 `Manager`、`Helper`、`Processor`、`Util`、`Data` 或 `handle` 掩盖动作。注释解释所有权、不变量、协议条款或不明显的原因，不复述代码。不按行数拆文件；只有分开独立职责能消除真实依赖时才拆。

## 4. 生命周期、并发与资源上限

- 返回或保存 `span`、`string_view`、迭代器时说明拥有者与失效点。可留存借用拒绝临时容器；成员协程不延长 `*this` 或引用参数的寿命。冷任务逃逸前拥有化或绑定 `operation_scope`；挂起协程不读短命 lambda 捕获，改用按值接参的具名协程。
- 重置包装先 `std::exchange` 置空再析构；终结回调前快照所需状态，调用后不访 `this`。输入可能借用目标时先准备独立值，不在同一调用中既移动对象又读它的移前状态。原位构造以实际对象生存期为准，不把已对齐存储当活对象。
- Worker 独占循环与连接；跨线程只传独立所有权或不可变快照。没有共享可变状态不加锁；确需同步时明确 happens-before。锁内只换指针、摘链，锁外移动、析构、回调；可能挂起的 `co_await` 前释放互斥锁，租约则由执行协程持有至清理结束。
- `task<T>` 保持指针大小，仅右值可等待。纯计算同步；透传同型任务且借用、异常、取消语义不变时直接 `return`。阻塞工作交 `blocking_pool`；`co_await` 本身不卸载。子任务用 `task_scope` 并显式 `join()`，留存操作用 `operation_scope::attach()`。
- 队列满不能阻塞取消与恢复；拒绝投递退回完整负载，跨线程取消按 `operation_id/generation` 匹配。同线程唤醒推迟到下一轮循环。启动顺序为 `start()` 绑端、barrier、`serve()`；停机先停接入、断连接，再停 I/O 并 `join()`，不得在 Worker 析构中阻塞或自等。
- 连接池保障独占请求不被流水线饿死；无进展超时跨读者连续计量。超时、取消、I/O 异常、半关闭或未捕获退出时，先关断淘汰，再还租。
- 分配统一走静态 mimalloc；禁额外 `pmr`、Arena、线程缓存池及 Asio 小块/帧缓存。入站首部与正文同时计入连接和 Worker 预算；外部声明长度不能触发一次性预分配，按到达量有界增长。空消息零分配；区分无活动与绝对截止期，使用 `steady_clock`。

## 5. 改协议、驱动或存储时

先查所属库手册和适用 RFC（HTTP 9110–9114、QUIC 9000、TLS 1.3 9846 及勘误）。分清发送方、接收方、代理以及 MUST/SHOULD/MAY，不把发送限制当拒收条件。

- **HTTP：** HTTP/1.x 保持 `Host` 与目标 authority 一致，按消息分帧消费到边界。HTTP/2 `DATA` 预留后扣窗，丢弃或移流仍归还信用；HPACK 拒收也解完当前块以同步动态表，敏感头不索引。HTTP/3/QUIC 不让不安全方法进入 0-RTT。流式解析在 `need_input` 时保留偏移，不重扫前缀。
- **代理与 TLS：** 只在可信代理边界解释转发头，从右向左找首个不可信跳。阻止路径逃逸和二次编码；origin 失配返 `421`，跨源重定向剥凭据。TLS 校验 SAN，不回退 CN 或降级；凭据常量时间比较，日志脱敏。静态文件使用校验过的句柄，避免按路径重开。
- **Web：** 控制器、中间件和 Worker 状态保持 per-worker；`next` 只消费一次。流式响应或升级已提交后，下游失败断连，不写第二份响应。WebSocket、SSE、Capsule 复用全双工传输与收尾契约。
- **DB：** 不持事务或锁等待无关远程 I/O。事务独占连接并绕过查询缓存；流式查询所有出口恰好还租一次。MariaDB 含参查询用 `MYSQL_STMT`；PostgreSQL 写缓冲待刷新时也要消费输入。迁移单语句只追加；Redis 阻塞池与常规流水线隔离，缓存键隔离资源、表示、协议和身份。

## 6. 构建与验证

从仓库根目录运行。需要 CMake 3.28+、C++20 编译器和已引导的 `VCPKG_ROOT`；依赖按 [vcpkg.json](vcpkg.json) 和功能开关选择。复用 `build/` 的工具链与开关，本地不开 LTO。以下是 Linux 单配置 Debug 的首次配置及单目标验证示例：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DRUVIA_BUILD_TESTS=ON
cmake --build build --config Debug --target ruvia_core_unit_tests --parallel
ctest --test-dir build -C Debug -R '^ruvia_core_unit_tests$' --no-tests=error --output-on-failure
```

按改动从 [tests/CMakeLists.txt](tests/CMakeLists.txt) 选择已注册的目标；多配置生成器保持 `--config` 与 `-C` 一致。DB/Redis 测试需启用对应驱动并使用真实后端。临时产物放 `build/`，验证后清理，不占 `/tmp`。

| 改动 | 合格的验证 |
| --- | --- |
| 仅文档 | 校验 Markdown、本地链接及引用的命令或目标；不编译 C++ |
| 协议或运行时 | 在所属最低层经公开 API 断言可观察结果。协议测 RFC 边界、配额、状态与错误；生命周期改动覆盖成功、异常、取消和资源回收 |
| Web 或 DB 驱动 | Web 每驱动保留一个真实 socket/TLS/QUIC 端到端用例及特有故障；SQL、迁移和 Redis 用真实后端，事务覆盖回滚 |
| 公开头或构建开关 | 用下游 target 在无 PCH 的独立 C++20 翻译单元编译；覆盖受影响的开关与安装包查找 |
| 安全或性能 | 并发/内存问题按风险选 TSan、ASan/UBSan；性能结论用专用机同条件交错实测，微基准不代替端到端吞吐 |

- **测试准入：** 缺陷先复现，再留公开契约回归。同一契约仅测一次；编译期断言限已文档化契约，专用进程限确需隔离的场景。不测私有实现、源码文本、接线、mock 回声、偶然类型或默认值；不以「没抛错」「长度变大」代替结果断言。
- **构建边界：** 安装头与 `.inl` 自包含，第三方 C 头留在 `src/`。CMake 显式列文件，不用 `GLOB`；源码、安装头和依赖按同一开关裁剪。影响公开布局、模板或 `inline` 的宏由 target `PUBLIC` 导出；静态库控制器用 `ruvia_link_controllers` 防剥离。
- **平台门槛：** Linux GCC/Clang（glibc/musl）与 Windows x64 MSVC 静态 CRT 均须支持。改过的 C++ 文件过 `clang-format --dry-run --Werror`，使用 LF；不通过关闭告警换取绿灯。[CI](.github/workflows/build.yml) 验证 musl 与 MSVC Release LTO/LTCG。

## 7. 交付

公开行为改变时更新对应手册或示例；不要在本文件记工作日志。验证后用仓库账户和简短英文提交，仅推送本任务的改动，不强推、不擅动 Tag 或 Release。交付时列出实际运行的检查与结果；推送后不等待 CI，未取结果写「CI 未核对」。
